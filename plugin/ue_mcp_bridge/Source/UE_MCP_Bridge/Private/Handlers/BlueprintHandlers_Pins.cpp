// Portions adapted from Monolith (MIT, github.com/tumourlove/monolith).

// Pin-structure edits on blueprint graph
// nodes - split_pin / recombine_pin (struct member pins), add_pin / remove_pin
// (nodes whose pin count the editor lets you grow and shrink).
//
// Portions adapted from Monolith (MIT, github.com/tumourlove/monolith).

#include "Handlers/BlueprintHandlers.h"
#include "Handlers/BlueprintHandlers_Internal.h"
#include "HandlerUtils.h"

#include "Engine/Blueprint.h"
#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphNode.h"
#include "EdGraph/EdGraphPin.h"
#include "EdGraphSchema_K2.h"
#include "K2Node_AddPinInterface.h"
#include "K2Node_ExecutionSequence.h"
#include "K2Node_Select.h"
#include "K2Node_Switch.h"
#include "K2Node_VariableGet.h"
#include "K2Node_VariableSet.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Internationalization/Text.h"
#include "ScopedTransaction.h"

// ---------------------------------------------------------------------------
// Shared helpers (declared in BlueprintHandlers_Internal.h)
// ---------------------------------------------------------------------------

// Monolith's grammar. Deliberately not DiffHandlers.cpp's PinTypeToShortString:
// that one optimizes for diff-stable variable-type tokens, this one for
// readable type names in pin rows and miss errors.
FString PinTypeToString(const FEdGraphPinType& PinType)
{
	if (PinType.PinCategory == UEdGraphSchema_K2::PC_Exec)
	{
		return TEXT("exec");
	}
	if (PinType.PinCategory == UEdGraphSchema_K2::PC_Boolean)
	{
		return TEXT("bool");
	}
	if (PinType.PinCategory == UEdGraphSchema_K2::PC_Int)
	{
		return TEXT("int");
	}
	if (PinType.PinCategory == UEdGraphSchema_K2::PC_Int64)
	{
		return TEXT("int64");
	}
	if (PinType.PinCategory == UEdGraphSchema_K2::PC_Real)
	{
		return PinType.PinSubCategory == TEXT("double") ? TEXT("double") : TEXT("float");
	}
	if (PinType.PinCategory == UEdGraphSchema_K2::PC_String)
	{
		return TEXT("string");
	}
	if (PinType.PinCategory == UEdGraphSchema_K2::PC_Name)
	{
		return TEXT("name");
	}
	if (PinType.PinCategory == UEdGraphSchema_K2::PC_Text)
	{
		return TEXT("text");
	}
	if (PinType.PinCategory == UEdGraphSchema_K2::PC_Byte)
	{
		// Enum-typed pins ARE byte-category pins with the UEnum as the
		// subcategory object (schema convention) - report them as enums so
		// round-tripping through the "enum:<Name>" form works.
		if (Cast<UEnum>(PinType.PinSubCategoryObject.Get()))
		{
			return TEXT("enum:") + PinType.PinSubCategoryObject->GetName();
		}
		return TEXT("byte");
	}
	if (PinType.PinCategory == UEdGraphSchema_K2::PC_Object
		|| PinType.PinCategory == UEdGraphSchema_K2::PC_Class
		|| PinType.PinCategory == UEdGraphSchema_K2::PC_SoftObject
		|| PinType.PinCategory == UEdGraphSchema_K2::PC_SoftClass
		|| PinType.PinCategory == UEdGraphSchema_K2::PC_Interface)
	{
		FString TypeName = PinType.PinCategory.ToString();
		if (PinType.PinSubCategoryObject.IsValid())
		{
			TypeName += TEXT(":") + PinType.PinSubCategoryObject->GetName();
		}
		return TypeName;
	}
	if (PinType.PinCategory == UEdGraphSchema_K2::PC_Struct)
	{
		if (PinType.PinSubCategoryObject.IsValid())
		{
			return TEXT("struct:") + PinType.PinSubCategoryObject->GetName();
		}
		return TEXT("struct");
	}
	// PC_Enum never survives into a real pin (the schema rewrites it to
	// PC_Byte), but a picker-sourced FEdGraphPinType can still carry it.
	if (PinType.PinCategory == UEdGraphSchema_K2::PC_Enum)
	{
		if (PinType.PinSubCategoryObject.IsValid())
		{
			return TEXT("enum:") + PinType.PinSubCategoryObject->GetName();
		}
		return TEXT("enum");
	}
	if (PinType.PinCategory == UEdGraphSchema_K2::PC_Wildcard)
	{
		return TEXT("wildcard");
	}
	if (PinType.PinCategory == UEdGraphSchema_K2::PC_Delegate)
	{
		return TEXT("delegate");
	}
	if (PinType.PinCategory == UEdGraphSchema_K2::PC_MCDelegate)
	{
		return TEXT("multicast_delegate");
	}
	return PinType.PinCategory.ToString();
}

// The node's non-hidden pins re-read after every pin write (Global
// Constraints): the caller sees the post-write state without a second call.
TArray<TSharedPtr<FJsonValue>> BPNodePinArray(const UEdGraphNode* Node)
{
	TArray<TSharedPtr<FJsonValue>> Rows;
	if (!Node)
	{
		return Rows;
	}
	for (const UEdGraphPin* Pin : Node->Pins)
	{
		if (!Pin || Pin->bHidden)
		{
			continue;
		}
		bool bLinked = false;
		for (const UEdGraphPin* Link : Pin->LinkedTo)
		{
			if (Link)
			{
				bLinked = true;
				break;
			}
		}
		TSharedPtr<FJsonObject> Row = MakeShared<FJsonObject>();
		Row->SetStringField(TEXT("name"), Pin->PinName.ToString());
		Row->SetStringField(TEXT("direction"), Pin->Direction == EGPD_Input ? TEXT("input") : TEXT("output"));
		Row->SetStringField(TEXT("type"), PinTypeToString(Pin->PinType));
		Row->SetBoolField(TEXT("linked"), bLinked);
		Rows.Add(MakeShared<FJsonValueObject>(Row));
	}
	return Rows;
}

// Resolve the pin action's target node. Empty GraphName searches every graph
// of the blueprint (node guids are unique across them); a named graph errors
// precisely when the graph or the node is missing.
UEdGraphNode* FBlueprintHandlers::ResolveNodeForEdit(UBlueprint* Blueprint, const FString& GraphName, const FString& NodeId, FString& OutError)
{
	OutError.Reset();
	if (GraphName.IsEmpty())
	{
		TArray<UEdGraph*> AllGraphs;
		Blueprint->GetAllGraphs(AllGraphs);
		for (UEdGraph* Graph : AllGraphs)
		{
			if (UEdGraphNode* Node = FindNodeByGuidOrName(Graph, NodeId))
			{
				return Node;
			}
		}
		OutError = FString::Printf(TEXT("Node not found: %s (searched all graphs of %s)"), *NodeId, *Blueprint->GetPathName());
		return nullptr;
	}
	UEdGraph* Graph = FindGraph(Blueprint, GraphName);
	if (!Graph)
	{
		OutError = FString::Printf(TEXT("Graph not found: %s"), *GraphName);
		return nullptr;
	}
	UEdGraphNode* Node = FindNodeByGuidOrName(Graph, NodeId);
	if (!Node)
	{
		OutError = FString::Printf(TEXT("Node not found: %s in graph %s"), *NodeId, *GraphName);
	}
	return Node;
}

// Parameter preamble shared by all four actions: blueprintPath (assetPath
// accepted), nodeId (nodeName accepted), optional graphName. The per-handler
// pinName/count parsing stays in each body because only some actions take it.

TSharedPtr<FJsonValue> FBlueprintHandlers::SplitPin(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireStringAlt(Params, TEXT("blueprintPath"), TEXT("assetPath"), AssetPath)) return Err;
	FString NodeId;
	if (auto Err = RequireStringAlt(Params, TEXT("nodeId"), TEXT("nodeName"), NodeId)) return Err;
	const FString GraphName = OptionalString(Params, TEXT("graphName"), TEXT(""));
	FString PinName;
	if (auto Err = RequireString(Params, TEXT("pinName"), PinName)) return Err;

	UBlueprint* Blueprint = LoadBlueprint(AssetPath);
	if (!Blueprint)
	{
		return MCPError(FString::Printf(TEXT("Blueprint not found: %s"), *AssetPath));
	}
	FString ResolveError;
	UEdGraphNode* Node = ResolveNodeForEdit(Blueprint, GraphName, NodeId, ResolveError);
	if (!Node)
	{
		return MCPError(ResolveError);
	}
	FString PinError;
	UEdGraphPin* Pin = FindPinForEdit(Node, PinName, PinError);
	if (!Pin)
	{
		return MCPError(PinError);
	}

	// Splitting an already-split parent again would duplicate its sub-pins.
	if (Pin->SubPins.Num() > 0)
	{
		return MCPError(FString::Printf(TEXT("Pin '%s' is already split. Use recombine_pin to undo."), *Pin->PinName.ToString()));
	}

	const UEdGraphSchema_K2* K2Schema = GetDefault<UEdGraphSchema_K2>();
	if (!K2Schema->CanSplitStructPin(*Pin))
	{
		return MCPError(FString::Printf(TEXT("Pin '%s' (type %s) cannot be split. Only non-container struct pins of a splittable struct can be split (UEdGraphSchema_K2::CanSplitStructPin)."),
			*Pin->PinName.ToString(), *PinTypeToString(Pin->PinType)));
	}

	const FName ParentName = Pin->PinName;
	FScopedTransaction Transaction(NSLOCTEXT("UEMCPBridge", "BlueprintSplitPin", "Blueprint: split pin"));
	Node->Modify();
	K2Schema->SplitPin(Pin);
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);

	// SplitPin keeps the parent pin (now hidden from the row view) and hangs
	// the member pins off its SubPins.
	TArray<TSharedPtr<FJsonValue>> SubPinNames;
	for (const UEdGraphPin* Sub : Pin->SubPins)
	{
		if (Sub)
		{
			SubPinNames.Add(MakeShared<FJsonValueString>(Sub->PinName.ToString()));
		}
	}

	auto Result = MCPSuccess();
	Result->SetStringField(TEXT("blueprintPath"), Blueprint->GetPathName());
	Result->SetStringField(TEXT("nodeId"), Node->NodeGuid.ToString());
	Result->SetStringField(TEXT("splitPin"), ParentName.ToString());
	Result->SetArrayField(TEXT("subPins"), SubPinNames);
	Result->SetArrayField(TEXT("pins"), BPNodePinArray(Node));
	return MCPResult(Result);
}

TSharedPtr<FJsonValue> FBlueprintHandlers::RecombinePin(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireStringAlt(Params, TEXT("blueprintPath"), TEXT("assetPath"), AssetPath)) return Err;
	FString NodeId;
	if (auto Err = RequireStringAlt(Params, TEXT("nodeId"), TEXT("nodeName"), NodeId)) return Err;
	const FString GraphName = OptionalString(Params, TEXT("graphName"), TEXT(""));
	FString PinName;
	if (auto Err = RequireString(Params, TEXT("pinName"), PinName)) return Err;
	const bool bBreakLinks = OptionalBool(Params, TEXT("breakLinks"), false);

	UBlueprint* Blueprint = LoadBlueprint(AssetPath);
	if (!Blueprint)
	{
		return MCPError(FString::Printf(TEXT("Blueprint not found: %s"), *AssetPath));
	}
	FString ResolveError;
	UEdGraphNode* Node = ResolveNodeForEdit(Blueprint, GraphName, NodeId, ResolveError);
	if (!Node)
	{
		return MCPError(ResolveError);
	}
	FString PinError;
	UEdGraphPin* Pin = FindPinForEdit(Node, PinName, PinError);
	if (!Pin)
	{
		return MCPError(PinError);
	}

	// Accept the split parent (hidden after a split) or any of its sub-pins.
	UEdGraphPin* Parent = Pin->SubPins.Num() > 0 ? Pin : Pin->ParentPin;
	if (!Parent || Parent->SubPins.Num() == 0)
	{
		return MCPError(FString::Printf(TEXT("Pin '%s' is not a split struct pin or one of its sub-pins."), *Pin->PinName.ToString()));
	}
	const FName ParentName = Parent->PinName;
	const EEdGraphPinDirection ParentDir = Parent->Direction;

	// Recombining discards the sub-pins; the editor only offers it when none
	// of them is linked. breakLinks=true breaks those links first.
	TArray<UEdGraphPin*> Linked;
	TArray<UEdGraphPin*> ToExamine = Parent->SubPins;
	for (int32 Index = 0; Index < ToExamine.Num(); ++Index)
	{
		UEdGraphPin* Sub = ToExamine[Index];
		if (!Sub)
		{
			continue;
		}
		if (Sub->LinkedTo.Num() > 0)
		{
			Linked.Add(Sub);
		}
		ToExamine.Append(Sub->SubPins);
	}
	if (Linked.Num() > 0 && !bBreakLinks)
	{
		TArray<FString> Names;
		for (const UEdGraphPin* L : Linked)
		{
			Names.Add(L->PinName.ToString());
		}
		return MCPError(FString::Printf(TEXT("Cannot recombine '%s': sub-pins still linked (%s). Disconnect them or pass breakLinks=true."),
			*ParentName.ToString(), *FString::Join(Names, TEXT(", "))));
	}

	const UEdGraphSchema_K2* K2Schema = GetDefault<UEdGraphSchema_K2>();
	UEdGraphPin* First = Parent->SubPins[0];
	if (!K2Schema->CanRecombineStructPin(*First))
	{
		return MCPError(FString::Printf(TEXT("Pin '%s' cannot be recombined."), *ParentName.ToString()));
	}

	FScopedTransaction Transaction(NSLOCTEXT("UEMCPBridge", "BlueprintRecombinePin", "Blueprint: recombine pin"));
	Node->Modify();
	for (UEdGraphPin* L : Linked)
	{
		K2Schema->BreakPinLinks(*L, /*bSendsNodeNotification=*/true);
	}
	K2Schema->RecombinePin(First);
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);

	const UEdGraphPin* Restored = Node->FindPin(ParentName, ParentDir);
	auto Result = MCPSuccess();
	Result->SetStringField(TEXT("blueprintPath"), Blueprint->GetPathName());
	Result->SetStringField(TEXT("nodeId"), Node->NodeGuid.ToString());
	Result->SetStringField(TEXT("recombinedPin"), ParentName.ToString());
	Result->SetBoolField(TEXT("pinVisible"), Restored && !Restored->bHidden);
	Result->SetNumberField(TEXT("linksBroken"), Linked.Num());
	Result->SetArrayField(TEXT("pins"), BPNodePinArray(Node));
	return MCPResult(Result);
}

TSharedPtr<FJsonValue> FBlueprintHandlers::AddPin(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireStringAlt(Params, TEXT("blueprintPath"), TEXT("assetPath"), AssetPath)) return Err;
	FString NodeId;
	if (auto Err = RequireStringAlt(Params, TEXT("nodeId"), TEXT("nodeName"), NodeId)) return Err;
	const FString GraphName = OptionalString(Params, TEXT("graphName"), TEXT(""));
	const int32 Count = OptionalInt(Params, TEXT("count"), 1);
	if (Count < 1 || Count > 64)
	{
		return MCPError(FString::Printf(TEXT("count must be between 1 and 64 (got %d)"), Count));
	}

	UBlueprint* Blueprint = LoadBlueprint(AssetPath);
	if (!Blueprint)
	{
		return MCPError(FString::Printf(TEXT("Blueprint not found: %s"), *AssetPath));
	}
	FString ResolveError;
	UEdGraphNode* Node = ResolveNodeForEdit(Blueprint, GraphName, NodeId, ResolveError);
	if (!Node)
	{
		return MCPError(ResolveError);
	}

	const int32 PinsBefore = Node->Pins.Num();
	int32 Added = 0;
	FString StopReason;

	FScopedTransaction Transaction(NSLOCTEXT("UEMCPBridge", "BlueprintAddPin", "Blueprint: add pin"));
	if (UK2Node_Switch* SwitchNode = Cast<UK2Node_Switch>(Node))
	{
		if (!SwitchNode->SupportsAddPinButton())
		{
			return MCPError(TEXT("This switch node does not support adding pins (its cases come from its type, e.g. an enum)."));
		}
		SwitchNode->Modify();
		for (int32 Index = 0; Index < Count; ++Index)
		{
			const int32 Before = SwitchNode->Pins.Num();
			SwitchNode->AddPinToSwitchNode();
			if (SwitchNode->Pins.Num() == Before)
			{
				StopReason = TEXT("switch node produced no new case pin");
				break;
			}
			++Added;
		}
		// The editor reconstructs a switch after adding a case
		// (FBlueprintEditor::OnAddExecutionPin).
		SwitchNode->GetSchema()->ReconstructNode(*SwitchNode);
	}
	else if (IK2Node_AddPinInterface* AddPinNode = Cast<IK2Node_AddPinInterface>(Node))
	{
		Node->Modify();
		for (int32 Index = 0; Index < Count; ++Index)
		{
			if (!AddPinNode->CanAddPin())
			{
				StopReason = TEXT("node reports it cannot take more pins");
				break;
			}
			AddPinNode->AddInputPin();
			++Added;
		}
		Node->GetGraph()->NotifyNodeChanged(Node);
	}
	else
	{
		return MCPError(FString::Printf(TEXT("Node '%s' (%s) does not support adding pins. Supported: nodes implementing IK2Node_AddPinInterface (commutative math/boolean operators such as Multiply/Add/AND/OR, Append, Sequence, Select, Make Array/Set/Map, MultiGate/DoOnce MultiInput) and Switch on Int/String/Name."),
			*Node->GetName(), *Node->GetClass()->GetName()));
	}

	if (Added == 0)
	{
		return MCPError(FString::Printf(TEXT("No pin was added to '%s': %s"), *Node->GetName(), *StopReason));
	}

	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);

	auto Result = MCPSuccess();
	Result->SetStringField(TEXT("blueprintPath"), Blueprint->GetPathName());
	Result->SetStringField(TEXT("nodeId"), Node->NodeGuid.ToString());
	Result->SetNumberField(TEXT("pinsAdded"), Added);
	// pinCountDelta stays in the response: a node may add helper pins alongside
	// the requested one, and the caller should see the real movement.
	Result->SetNumberField(TEXT("pinCountDelta"), Node->Pins.Num() - PinsBefore);
	if (!StopReason.IsEmpty())
	{
		Result->SetStringField(TEXT("warning"), FString::Printf(TEXT("Stopped after %d of %d: %s"), Added, Count, *StopReason));
	}
	Result->SetArrayField(TEXT("pins"), BPNodePinArray(Node));
	return MCPResult(Result);
}

TSharedPtr<FJsonValue> FBlueprintHandlers::RemovePin(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireStringAlt(Params, TEXT("blueprintPath"), TEXT("assetPath"), AssetPath)) return Err;
	FString NodeId;
	if (auto Err = RequireStringAlt(Params, TEXT("nodeId"), TEXT("nodeName"), NodeId)) return Err;
	const FString GraphName = OptionalString(Params, TEXT("graphName"), TEXT(""));

	UBlueprint* Blueprint = LoadBlueprint(AssetPath);
	if (!Blueprint)
	{
		return MCPError(FString::Printf(TEXT("Blueprint not found: %s"), *AssetPath));
	}
	FString ResolveError;
	UEdGraphNode* Node = ResolveNodeForEdit(Blueprint, GraphName, NodeId, ResolveError);
	if (!Node)
	{
		return MCPError(ResolveError);
	}

	const int32 PinsBefore = Node->Pins.Num();
	FString RemovedName;

	FScopedTransaction Transaction(NSLOCTEXT("UEMCPBridge", "BlueprintRemovePin", "Blueprint: remove pin"));
	if (UK2Node_Select* SelectNode = Cast<UK2Node_Select>(Node))
	{
		// Select removes its highest option pin; the editor offers no per-pin
		// removal.
		if (!SelectNode->CanRemoveOptionPinToNode())
		{
			return MCPError(TEXT("Select node cannot lose more option pins (minimum reached, or options are driven by an enum/bool index)."));
		}
		SelectNode->Modify();
		SelectNode->RemoveOptionPinToNode();
		RemovedName = TEXT("(last option)");
	}
	else
	{
		FString PinName;
		if (auto Err = RequireString(Params, TEXT("pinName"), PinName)) return Err;
		FString PinError;
		UEdGraphPin* Pin = FindPinForEdit(Node, PinName, PinError);
		if (!Pin)
		{
			return MCPError(PinError);
		}
		RemovedName = Pin->PinName.ToString();

		// Sequence before the interface: its RemovePinFromExecutionNode
		// renumbers the remaining then_N pins.
		if (UK2Node_ExecutionSequence* SeqNode = Cast<UK2Node_ExecutionSequence>(Node))
		{
			if (!SeqNode->CanRemoveExecutionPin())
			{
				return MCPError(TEXT("Sequence node must keep at least one output pin."));
			}
			SeqNode->Modify();
			Pin->Modify();
			SeqNode->RemovePinFromExecutionNode(Pin);
		}
		else if (UK2Node_Switch* SwitchNode = Cast<UK2Node_Switch>(Node))
		{
			if (!SwitchNode->CanRemoveExecutionPin(Pin))
			{
				return MCPError(FString::Printf(TEXT("Switch node cannot remove pin '%s' (default pin, last case, or type-driven case)."), *RemovedName));
			}
			SwitchNode->Modify();
			Pin->Modify();
			SwitchNode->RemovePinFromSwitchNode(Pin);
		}
		else if (IK2Node_AddPinInterface* AddPinNode = Cast<IK2Node_AddPinInterface>(Node))
		{
			if (!AddPinNode->CanRemovePin(Pin))
			{
				return MCPError(FString::Printf(TEXT("Node refuses to remove pin '%s' (minimum pin count reached, or it is not an added pin)."), *RemovedName));
			}
			Node->Modify();
			Pin->Modify();
			AddPinNode->RemoveInputPin(Pin);
		}
		else
		{
			return MCPError(FString::Printf(TEXT("Node '%s' (%s) does not support removing pins. Supported: IK2Node_AddPinInterface nodes, Sequence, Select and Switch nodes."),
				*Node->GetName(), *Node->GetClass()->GetName()));
		}
	}

	// Watchdog for node types whose remove call turns out to be a no-op.
	if (Node->Pins.Num() >= PinsBefore)
	{
		return MCPError(FString::Printf(TEXT("Node '%s' (%s) did not remove pin %s; this node type has no pin removal."),
			*Node->GetName(), *Node->GetClass()->GetName(), *RemovedName));
	}

	Node->GetGraph()->NotifyNodeChanged(Node);
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);

	auto Result = MCPSuccess();
	Result->SetStringField(TEXT("blueprintPath"), Blueprint->GetPathName());
	Result->SetStringField(TEXT("nodeId"), Node->NodeGuid.ToString());
	Result->SetStringField(TEXT("removedPin"), RemovedName);
	Result->SetArrayField(TEXT("pins"), BPNodePinArray(Node));
	return MCPResult(Result);
}

TSharedPtr<FJsonValue> FBlueprintHandlers::PromotePinToVariable(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireStringAlt(Params, TEXT("blueprintPath"), TEXT("assetPath"), AssetPath)) return Err;
	FString NodeId;
	if (auto Err = RequireStringAlt(Params, TEXT("nodeId"), TEXT("nodeName"), NodeId)) return Err;
	const FString GraphName = OptionalString(Params, TEXT("graphName"), TEXT(""));
	FString PinName;
	if (auto Err = RequireString(Params, TEXT("pinName"), PinName)) return Err;
	const FString RequestedName = OptionalString(Params, TEXT("variableName"), TEXT(""));

	UBlueprint* Blueprint = LoadBlueprint(AssetPath);
	if (!Blueprint)
	{
		return MCPError(FString::Printf(TEXT("Blueprint not found: %s"), *AssetPath));
	}
	FString ResolveError;
	UEdGraphNode* Node = ResolveNodeForEdit(Blueprint, GraphName, NodeId, ResolveError);
	if (!Node)
	{
		return MCPError(ResolveError);
	}
	FString PinError;
	UEdGraphPin* Pin = FindPinForEdit(Node, PinName, PinError);
	if (!Pin)
	{
		return MCPError(PinError);
	}

	// Our own refusals (exec, wildcard, container), each with its own reason, then the editor's own
	// gate (UEdGraphSchema_K2::CanPromotePinToVariable) for the cases we
	// leave to the engine: delegate pins, types illegal as blueprint
	// variables, macro/function-library blueprints, non-connectable pins.
	if (Pin->PinType.PinCategory == UEdGraphSchema_K2::PC_Exec)
	{
		return MCPError(FString::Printf(TEXT("Cannot promote the execution (exec) pin '%s' to a variable."), *Pin->PinName.ToString()));
	}
	if (Pin->PinType.PinCategory == UEdGraphSchema_K2::PC_Wildcard)
	{
		return MCPError(FString::Printf(TEXT("Cannot promote the wildcard pin '%s' to a variable; resolve its type first."), *Pin->PinName.ToString()));
	}
	if (Pin->PinType.ContainerType != EPinContainerType::None)
	{
		return MCPError(FString::Printf(TEXT("Pin '%s' is a container (Array/Set/Map); promote_pin_to_variable refuses containers. Add the variable and wire it manually."), *Pin->PinName.ToString()));
	}
	const UEdGraphSchema_K2* K2Schema = GetDefault<UEdGraphSchema_K2>();
	if (!K2Schema->CanPromotePinToVariable(*Pin, /*bToMemberVariable=*/true))
	{
		return MCPError(FString::Printf(TEXT("Pin '%s' (type %s) cannot be promoted to a variable: delegate pins, types illegal as Blueprint variables, macro/function-library blueprints and non-connectable pins are refused."),
			*Pin->PinName.ToString(), *PinTypeToString(Pin->PinType)));
	}

	// Naming: an explicit name that collides is the caller's typo and errors
	// (Monolith parity); the pin-derived default follows the editor and takes
	// a numeric suffix instead of failing.
	FName VarName;
	if (!RequestedName.IsEmpty())
	{
		bool bTaken = false;
		for (const FBPVariableDescription& Existing : Blueprint->NewVariables)
		{
			if (Existing.VarName == FName(*RequestedName))
			{
				bTaken = true;
				break;
			}
		}
		if (bTaken)
		{
			TArray<FString> Names;
			for (const FBPVariableDescription& Existing : Blueprint->NewVariables)
			{
				if (Names.Num() >= 20)
				{
					break;
				}
				Names.Add(Existing.VarName.ToString());
			}
			return MCPError(FString::Printf(TEXT("A variable named '%s' already exists in this Blueprint (variables: %s). Pass a unique variableName."),
				*RequestedName, *FString::Join(Names, TEXT(", "))));
		}
		VarName = FName(*RequestedName);
	}
	else
	{
		VarName = FBlueprintEditorUtils::FindUniqueKismetName(Blueprint, Pin->PinName.ToString());
	}

	UEdGraph* Graph = Node->GetGraph();
	if (!Graph)
	{
		return MCPError(FString::Printf(TEXT("Node '%s' has no hosting graph."), *NodeId));
	}

	const EEdGraphPinDirection PinDir = Pin->Direction;
	const FEdGraphPinType VarType = Pin->PinType;
	const FString PinDefault = Pin->GetDefaultAsString();

	FScopedTransaction Transaction(NSLOCTEXT("UEMCPBridge", "BlueprintPromotePin", "Blueprint: promote pin to variable"));
	Blueprint->Modify();
	Graph->Modify();
	Node->Modify();

	if (!FBlueprintEditorUtils::AddMemberVariable(Blueprint, VarName, VarType, PinDefault))
	{
		return MCPError(FString::Printf(TEXT("Failed to add variable '%s' to the Blueprint."), *VarName.ToString()));
	}

	// Adding the variable can regenerate pins; re-find like the editor's
	// FBlueprintEditor::DoPromoteToVariable does.
	Pin = Node->FindPin(FName(*PinName), PinDir);
	if (!Pin)
	{
		return MCPError(FString::Printf(TEXT("Variable '%s' was added, but pin '%s' could not be found again on node '%s' to wire it."),
			*VarName.ToString(), *PinName, *NodeId));
	}

	// The editor's mapping (FBlueprintEditor::DoPromoteToVariable): an input
	// pin promotes to a Get node wired into it, an output pin to a Set node
	// reading it. Monolith has the two swapped; FBlueprintEditor::DoPromoteToVariable agrees
	// on this direction.
	UK2Node_Variable* VarNode = nullptr;
	if (PinDir == EGPD_Input)
	{
		UK2Node_VariableGet* GetNode = NewObject<UK2Node_VariableGet>(Graph);
		GetNode->VariableReference.SetSelfMember(VarName);
		GetNode->NodePosX = Node->NodePosX - 200;
		GetNode->NodePosY = Node->NodePosY;
		Graph->AddNode(GetNode, false, false);
		GetNode->CreateNewGuid();
		// AllocateDefaultPins MUST run BEFORE PostPlacedNewNode (see AddNode, #627).
		GetNode->AllocateDefaultPins();
		GetNode->PostPlacedNewNode();
		VarNode = GetNode;
	}
	else
	{
		UK2Node_VariableSet* SetNode = NewObject<UK2Node_VariableSet>(Graph);
		SetNode->VariableReference.SetSelfMember(VarName);
		SetNode->NodePosX = Node->NodePosX + 200;
		SetNode->NodePosY = Node->NodePosY;
		Graph->AddNode(SetNode, false, false);
		SetNode->CreateNewGuid();
		SetNode->AllocateDefaultPins();
		SetNode->PostPlacedNewNode();
		VarNode = SetNode;
	}

	// The variable node's data pin: the value output on a Get, the value input
	// on a Set - the first non-exec pin in that direction.
	UEdGraphPin* DataPin = nullptr;
	for (UEdGraphPin* Candidate : VarNode->Pins)
	{
		if (Candidate && Candidate->PinType.PinCategory != UEdGraphSchema_K2::PC_Exec
			&& Candidate->Direction == (PinDir == EGPD_Input ? EGPD_Output : EGPD_Input))
		{
			DataPin = Candidate;
			break;
		}
	}
	if (!DataPin)
	{
		return MCPError(FString::Printf(TEXT("The variable node for '%s' has no %s data pin to wire."),
			*VarName.ToString(), PinDir == EGPD_Input ? TEXT("output") : TEXT("input")));
	}

	// Connecting into an already-fed input breaks the old producer links
	// inside the schema (CONNECT_RESPONSE_BREAK_OTHERS), the same outcome as
	// the editor's autowire; an output pin keeps its consumers and just feeds
	// the new Set.
	const int32 ProducersBefore = Pin->LinkedTo.Num();
	bool bConnected = false;
	if (PinDir == EGPD_Input)
	{
		bConnected = K2Schema->TryCreateConnection(DataPin, Pin);
	}
	else
	{
		bConnected = K2Schema->TryCreateConnection(Pin, DataPin);
	}
	if (!bConnected)
	{
		return MCPError(FString::Printf(TEXT("Could not wire the %s node for variable '%s' into pin '%s' (pin type %s vs variable type %s)."),
			PinDir == EGPD_Input ? TEXT("Get") : TEXT("Set"),
			*VarName.ToString(), *Pin->PinName.ToString(),
			*PinTypeToString(Pin->PinType), *PinTypeToString(DataPin->PinType)));
	}

	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);

	// Re-read as stored (Global Constraints): the variable description comes
	// back from the blueprint, not from the request.
	FString StoredType;
	for (const FBPVariableDescription& Var : Blueprint->NewVariables)
	{
		if (Var.VarName == VarName)
		{
			StoredType = PinTypeToString(Var.VarType);
			break;
		}
	}

	TSharedPtr<FJsonObject> Variable = MakeShared<FJsonObject>();
	Variable->SetStringField(TEXT("name"), VarName.ToString());
	Variable->SetStringField(TEXT("type"), StoredType);

	auto Result = MCPSuccess();
	Result->SetStringField(TEXT("blueprintPath"), Blueprint->GetPathName());
	Result->SetObjectField(TEXT("variable"), Variable);
	Result->SetStringField(TEXT("createdNodeId"), VarNode->NodeGuid.ToString());
	Result->SetStringField(TEXT("graph"), Graph->GetName());
	Result->SetStringField(TEXT("pinDirection"), PinDir == EGPD_Input ? TEXT("input") : TEXT("output"));
	Result->SetNumberField(TEXT("connectionsMade"), 1);
	Result->SetNumberField(TEXT("linksBroken"), PinDir == EGPD_Input ? ProducersBefore : 0);
	Result->SetArrayField(TEXT("pins"), BPNodePinArray(Node));
	return MCPResult(Result);
}
