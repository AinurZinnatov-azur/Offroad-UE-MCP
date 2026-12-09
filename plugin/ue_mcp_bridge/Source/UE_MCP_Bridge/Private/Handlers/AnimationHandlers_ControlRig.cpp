// Portions adapted from Monolith (MIT, github.com/tumourlove/monolith).
//
// Control Rig graph and hierarchy handlers for the animation category. The
// two reads come from MonolithAnimationActions.cpp (HandleGetControlRigInfo,
// HandleGetControlRigVariables) and the graph edits from
// MonolithControlRigWriteActions.cpp. The Handle* names and the Monolith
// field sets are kept, camelCased to the bridge convention, and the Monolith
// result convert became MCPSuccess/MCPError.
//
// Two UE 5.5 fixes over the Monolith sources:
//   - Monolith includes ControlRigBlueprintLegacy.h; 5.5 carries the class in
//     ControlRigBlueprint.h (ControlRigDeveloper/Public).
//   - Monolith reaches the RigVM client through
//     static_cast<IRigVMAssetInterface*>(CRB). That interface does not exist
//     in 5.5 (no RigVMAsset.h under RigVM/Public), and the cast is not needed:
//     UControlRigBlueprint derives from URigVMBlueprint, whose public API
//     already exposes GetRigVMClient(), GetDefaultModel(), GetAllModels() and
//     GetOrCreateController(). The calls go straight through the blueprint.
//
// get_control_rig_graph answers two shapes: without
// nodeName it is the node list {name, type, pinCount} paginated by
// maxResults/offset, with nodeName it is the pin list of that one node
// {name, direction, cppType, default, linkedTo[]}. Every write opens an
// FScopedTransaction, marks the package dirty (no save) and answers with the
// state re-read after the write.
//
// The controller reports a failed lookup through FScriptExceptionHandler,
// whose handler calls ensureAlwaysMsgf (CoreMisc.cpp:381-393) and therefore
// fails an automation test on any Error line. Every path that could reach one
// resolves the struct or the pin first and returns MCPError instead.

#include "AnimationHandlers.h"
#include "HandlerRegistry.h"
#include "HandlerUtils.h"

#include "ScopedTransaction.h"

#include "ControlRigBlueprint.h"
#include "RigVMBlueprint.h"
#include "RigVMTypeUtils.h"
#include "RigVMModel/RigVMClient.h"
#include "RigVMModel/RigVMController.h"
#include "RigVMModel/RigVMGraph.h"
#include "RigVMModel/RigVMLink.h"
#include "RigVMModel/RigVMNode.h"
#include "RigVMModel/RigVMPin.h"
#include "RigVMModel/Nodes/RigVMUnitNode.h"
#include "Rigs/RigHierarchy.h"
#include "Rigs/RigHierarchyDefines.h"
#include "Rigs/RigHierarchyElements.h"

namespace
{
	/** Windowed list response, the pagination the asset.list contract
	 *  established (Global Constraints): totalMatched + offset + hasMore +
	 *  nextOffset; only the requested slice goes into the payload. Same
	 *  contract as AnimationHandlers_Read.cpp's MCPAnimSetPagedArray, named
	 *  apart for the unity build. */
	void MCPAnimCRSetPagedArray(
		TSharedPtr<FJsonObject> Result,
		const TCHAR* FieldName,
		const TArray<TSharedPtr<FJsonValue>>& All,
		int32 Offset,
		int32 MaxResults)
	{
		const int32 Total = All.Num();
		const int32 End = FMath::Min(Offset + MaxResults, Total);
		TArray<TSharedPtr<FJsonValue>> Page;
		for (int32 Index = Offset; Index < End; ++Index)
		{
			Page.Add(All[Index]);
		}
		Result->SetArrayField(FieldName, Page);
		Result->SetNumberField(TEXT("totalMatched"), Total);
		Result->SetNumberField(TEXT("offset"), Offset);
		const bool bHasMore = End < Total;
		Result->SetBoolField(TEXT("hasMore"), bHasMore);
		if (bHasMore)
		{
			Result->SetNumberField(TEXT("nextOffset"), End);
		}
	}

	UControlRigBlueprint* MCPAnimCRLoadBlueprint(const FString& AssetPath, FString& OutError)
	{
		UControlRigBlueprint* CRB = LoadAssetByPath<UControlRigBlueprint>(AssetPath);
		if (!CRB)
		{
			OutError = FString::Printf(TEXT("ControlRigBlueprint not found: %s"), *AssetPath);
		}
		return CRB;
	}

	/** The root graph when GraphName is empty, otherwise the model with that
	 *  name across the blueprint's models (Monolith's
	 *  GetGraphFromBlueprint, without the IRigVMAssetInterface cast). */
	URigVMGraph* MCPAnimCRResolveGraph(UControlRigBlueprint* CRB, const FString& GraphName, FString& OutError)
	{
		if (GraphName.IsEmpty())
		{
			URigVMGraph* Graph = CRB->GetDefaultModel();
			if (!Graph)
			{
				OutError = TEXT("Control Rig has no default graph");
			}
			return Graph;
		}

		FRigVMClient* Client = CRB->GetRigVMClient();
		if (!Client)
		{
			OutError = TEXT("Failed to get the RigVM client of this Control Rig");
			return nullptr;
		}

		TArray<URigVMGraph*> AllGraphs = Client->GetAllModels(/*bIncludeFunctionLibrary=*/true, /*bRecursive=*/true);
		for (URigVMGraph* Candidate : AllGraphs)
		{
			if (Candidate && Candidate->GetName() == GraphName)
			{
				return Candidate;
			}
		}

		FString Available;
		for (URigVMGraph* Candidate : AllGraphs)
		{
			if (!Candidate) continue;
			if (!Available.IsEmpty()) Available += TEXT(", ");
			Available += Candidate->GetName();
		}
		OutError = FString::Printf(TEXT("Graph not found: %s. Graphs of this Control Rig: %s"),
			*GraphName, Available.IsEmpty() ? TEXT("(none)") : *Available);
		return nullptr;
	}

	URigVMController* MCPAnimCRResolveController(
		UControlRigBlueprint* CRB, URigVMGraph* Graph, FString& OutError)
	{
		URigVMController* Controller = CRB->GetOrCreateController(Graph);
		if (!Controller)
		{
			OutError = TEXT("Failed to get or create the RigVM controller of this graph");
		}
		return Controller;
	}

	FString MCPAnimCRPinDirectionToString(ERigVMPinDirection Direction)
	{
		switch (Direction)
		{
		case ERigVMPinDirection::Input:   return TEXT("Input");
		case ERigVMPinDirection::Output:  return TEXT("Output");
		case ERigVMPinDirection::IO:      return TEXT("IO");
		case ERigVMPinDirection::Visible: return TEXT("Visible");
		case ERigVMPinDirection::Hidden:  return TEXT("Hidden");
		default:                          return TEXT("Unknown");
		}
	}

	/** One pin in the response shape: {name, direction, cppType, default,
	 *  linkedTo[]}, plus the pin path the write actions take and the sub-pins
	 *  of a struct pin. */
	TSharedPtr<FJsonObject> MCPAnimCRSerializePin(URigVMPin* Pin)
	{
		auto PinObj = MakeShared<FJsonObject>();
		PinObj->SetStringField(TEXT("name"), Pin->GetName());
		PinObj->SetStringField(TEXT("direction"), MCPAnimCRPinDirectionToString(Pin->GetDirection()));
		PinObj->SetStringField(TEXT("cppType"), Pin->GetCPPType());
		PinObj->SetStringField(TEXT("default"), Pin->GetDefaultValue());
		PinObj->SetStringField(TEXT("pinPath"), Pin->GetPinPath());

		TArray<TSharedPtr<FJsonValue>> LinkedTo;
		for (URigVMLink* Link : Pin->GetLinks())
		{
			if (!Link) continue;
			URigVMPin* OtherPin = (Link->GetSourcePin() == Pin) ? Link->GetTargetPin() : Link->GetSourcePin();
			if (OtherPin)
			{
				LinkedTo.Add(MakeShared<FJsonValueString>(OtherPin->GetPinPath()));
			}
		}
		PinObj->SetArrayField(TEXT("linkedTo"), LinkedTo);

		const TArray<URigVMPin*>& SubPins = Pin->GetSubPins();
		if (SubPins.Num() > 0)
		{
			TArray<TSharedPtr<FJsonValue>> SubArr;
			for (URigVMPin* SubPin : SubPins)
			{
				if (SubPin)
				{
					SubArr.Add(MakeShared<FJsonValueObject>(MCPAnimCRSerializePin(SubPin)));
				}
			}
			PinObj->SetArrayField(TEXT("subPins"), SubArr);
		}

		return PinObj;
	}

	/** A unit node is named after its script struct, anything else after its
	 *  node class (Monolith reported both as node_class + struct_name). */
	FString MCPAnimCRNodeTypeName(URigVMNode* Node)
	{
		if (const URigVMUnitNode* UnitNode = Cast<URigVMUnitNode>(Node))
		{
			if (UScriptStruct* Struct = UnitNode->GetScriptStruct())
			{
				return Struct->GetName();
			}
		}
		return Node->GetClass()->GetName();
	}

	/** JSON scalar to the UE text import format SetPinDefaultValue expects.
	 *  Arrays and objects have no scalar form here and are rejected by the
	 *  caller rather than silently written as an empty string. */
	bool MCPAnimCRValueToText(const TSharedPtr<FJsonValue>& Value, FString& OutText)
	{
		if (!Value.IsValid())
		{
			return false;
		}
		switch (Value->Type)
		{
		case EJson::String:  OutText = Value->AsString(); return true;
		case EJson::Number:  OutText = FString::SanitizeFloat(Value->AsNumber()); return true;
		case EJson::Boolean: OutText = Value->AsBool() ? TEXT("true") : TEXT("false"); return true;
		default:             return false;
		}
	}
}

// get_control_rig_info -- the Control Rig hierarchy: every element with its
// type and first parent, plus the per-type counts. Params: assetPath,
// elementType? ('bone'|'control'|'null'|'curve'|'all'), maxResults? = 50,
// offset?.
TSharedPtr<FJsonValue> FAnimationHandlers::HandleGetControlRigInfo(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireString(Params, TEXT("assetPath"), AssetPath)) return Err;
	const int32 Offset = FMath::Max(0, OptionalInt(Params, TEXT("offset"), 0));
	const int32 MaxResults = FMath::Clamp(OptionalInt(Params, TEXT("maxResults"), 50), 1, 5000);

	FString Error;
	UControlRigBlueprint* CRB = MCPAnimCRLoadBlueprint(AssetPath, Error);
	if (!CRB)
	{
		return MCPError(Error);
	}

	URigHierarchy* Hierarchy = CRB->GetHierarchy();
	if (!Hierarchy)
	{
		return MCPError(TEXT("ControlRigBlueprint has no hierarchy"));
	}

	FString Filter;
	Params->TryGetStringField(TEXT("elementType"), Filter);
	Filter.ToLowerInline();
	const bool bHasFilter = !Filter.IsEmpty() && Filter != TEXT("all");

	auto TypeMatchesFilter = [&](ERigElementType Type) -> bool
	{
		if (!bHasFilter) return true;
		if (Filter == TEXT("bone"))    return Type == ERigElementType::Bone;
		if (Filter == TEXT("control")) return Type == ERigElementType::Control;
		if (Filter == TEXT("null"))    return Type == ERigElementType::Null;
		if (Filter == TEXT("curve"))   return Type == ERigElementType::Curve;
		return true;
	};

	const TArray<FRigElementKey> AllKeys = Hierarchy->GetAllKeys();

	TArray<TSharedPtr<FJsonValue>> Elements;
	int32 BoneCount = 0, ControlCount = 0, NullCount = 0, CurveCount = 0, OtherCount = 0;
	for (const FRigElementKey& Key : AllKeys)
	{
		if (!TypeMatchesFilter(Key.Type)) continue;

		switch (Key.Type)
		{
		case ERigElementType::Bone:    ++BoneCount;    break;
		case ERigElementType::Control: ++ControlCount; break;
		case ERigElementType::Null:    ++NullCount;    break;
		case ERigElementType::Curve:   ++CurveCount;   break;
		default:                       ++OtherCount;   break;
		}

		auto Element = MakeShared<FJsonObject>();
		Element->SetStringField(TEXT("name"), Key.Name.ToString());
		Element->SetStringField(TEXT("type"),
			StaticEnum<ERigElementType>()->GetNameStringByValue(static_cast<int64>(Key.Type)));
		const FRigElementKey ParentKey = Hierarchy->GetFirstParent(Key);
		Element->SetStringField(TEXT("parent"), ParentKey.IsValid() ? ParentKey.Name.ToString() : TEXT(""));

		// Control-specific info (Monolith's field set).
		if (Key.Type == ERigElementType::Control)
		{
			if (FRigControlElement* ControlElement = Hierarchy->Find<FRigControlElement>(Key))
			{
				Element->SetStringField(TEXT("controlType"), StaticEnum<ERigControlType>()->GetNameStringByValue(
					static_cast<int64>(ControlElement->Settings.ControlType)));
				Element->SetBoolField(TEXT("animatable"), ControlElement->Settings.IsAnimatable());
				Element->SetStringField(TEXT("displayName"),
					ControlElement->Settings.DisplayName.IsNone()
						? Key.Name.ToString()
						: ControlElement->Settings.DisplayName.ToString());
			}
		}

		Elements.Add(MakeShared<FJsonValueObject>(Element));
	}

	auto Result = MCPSuccess();
	Result->SetStringField(TEXT("assetPath"), AssetPath);
	Result->SetStringField(TEXT("elementType"), bHasFilter ? Filter : TEXT("all"));

	auto Counts = MakeShared<FJsonObject>();
	Counts->SetNumberField(TEXT("bones"), BoneCount);
	Counts->SetNumberField(TEXT("controls"), ControlCount);
	Counts->SetNumberField(TEXT("nulls"), NullCount);
	Counts->SetNumberField(TEXT("curves"), CurveCount);
	Counts->SetNumberField(TEXT("other"), OtherCount);
	Result->SetObjectField(TEXT("counts"), Counts);

	MCPAnimCRSetPagedArray(Result, TEXT("elements"), Elements, Offset, MaxResults);
	return MCPResult(Result);
}

// get_control_rig_variables -- the animatable controls of the hierarchy and
// the blueprint's member variables. Params: assetPath, maxResults? = 50,
// offset? (animatableControls only; blueprintVariables is short enough to
// stay unbounded, the Monolith field set).
TSharedPtr<FJsonValue> FAnimationHandlers::HandleGetControlRigVariables(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireString(Params, TEXT("assetPath"), AssetPath)) return Err;
	const int32 Offset = FMath::Max(0, OptionalInt(Params, TEXT("offset"), 0));
	const int32 MaxResults = FMath::Clamp(OptionalInt(Params, TEXT("maxResults"), 50), 1, 5000);

	FString Error;
	UControlRigBlueprint* CRB = MCPAnimCRLoadBlueprint(AssetPath, Error);
	if (!CRB)
	{
		return MCPError(Error);
	}

	// Part 1 -- animatable controls from the hierarchy.
	TArray<TSharedPtr<FJsonValue>> AnimatableControls;
	if (URigHierarchy* Hierarchy = CRB->GetHierarchy())
	{
		const TArray<FRigElementKey> AllKeys = Hierarchy->GetAllKeys();
		for (const FRigElementKey& Key : AllKeys)
		{
			if (Key.Type != ERigElementType::Control) continue;

			FRigControlElement* ControlElement = Hierarchy->Find<FRigControlElement>(Key);
			if (!ControlElement || !ControlElement->Settings.IsAnimatable()) continue;

			auto Control = MakeShared<FJsonObject>();
			Control->SetStringField(TEXT("name"), Key.Name.ToString());
			Control->SetStringField(TEXT("controlType"), StaticEnum<ERigControlType>()->GetNameStringByValue(
				static_cast<int64>(ControlElement->Settings.ControlType)));
			Control->SetStringField(TEXT("animationType"), StaticEnum<ERigControlAnimationType>()->GetNameStringByValue(
				static_cast<int64>(ControlElement->Settings.AnimationType)));
			Control->SetStringField(TEXT("displayName"),
				ControlElement->Settings.DisplayName.IsNone()
					? Key.Name.ToString()
					: ControlElement->Settings.DisplayName.ToString());
			const FRigElementKey ParentKey = Hierarchy->GetFirstParent(Key);
			Control->SetStringField(TEXT("parent"), ParentKey.IsValid() ? ParentKey.Name.ToString() : TEXT(""));

			AnimatableControls.Add(MakeShared<FJsonValueObject>(Control));
		}
	}

	// Part 2 -- blueprint variables (UBlueprint::NewVariables).
	TArray<TSharedPtr<FJsonValue>> BlueprintVariables;
	for (const FBPVariableDescription& Variable : CRB->NewVariables)
	{
		auto VariableObj = MakeShared<FJsonObject>();
		VariableObj->SetStringField(TEXT("name"), Variable.VarName.ToString());
		VariableObj->SetStringField(TEXT("type"), Variable.VarType.PinCategory.ToString());
		VariableObj->SetStringField(TEXT("defaultValue"), Variable.DefaultValue);
		VariableObj->SetStringField(TEXT("category"), Variable.Category.ToString());
		VariableObj->SetBoolField(TEXT("blueprintVisible"), (Variable.PropertyFlags & CPF_BlueprintVisible) != 0);
		BlueprintVariables.Add(MakeShared<FJsonValueObject>(VariableObj));
	}

	auto Result = MCPSuccess();
	Result->SetStringField(TEXT("assetPath"), AssetPath);
	Result->SetNumberField(TEXT("animatableControlCount"), AnimatableControls.Num());
	Result->SetArrayField(TEXT("blueprintVariables"), BlueprintVariables);
	Result->SetNumberField(TEXT("blueprintVariableCount"), BlueprintVariables.Num());
	MCPAnimCRSetPagedArray(Result, TEXT("animatableControls"), AnimatableControls, Offset, MaxResults);
	return MCPResult(Result);
}

// get_control_rig_graph -- the RigVM graph of a Control Rig. Without nodeName
// it is the node list, paginated; with nodeName it is the pins of that one
// node. Params: assetPath, graphName?, nodeName?, maxResults? = 50, offset?.
TSharedPtr<FJsonValue> FAnimationHandlers::HandleGetControlRigGraph(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireString(Params, TEXT("assetPath"), AssetPath)) return Err;
	const FString GraphName = OptionalString(Params, TEXT("graphName"));
	const FString NodeName = OptionalString(Params, TEXT("nodeName"));
	const int32 Offset = FMath::Max(0, OptionalInt(Params, TEXT("offset"), 0));
	const int32 MaxResults = FMath::Clamp(OptionalInt(Params, TEXT("maxResults"), 50), 1, 5000);

	FString Error;
	UControlRigBlueprint* CRB = MCPAnimCRLoadBlueprint(AssetPath, Error);
	if (!CRB)
	{
		return MCPError(Error);
	}

	URigVMGraph* Graph = MCPAnimCRResolveGraph(CRB, GraphName, Error);
	if (!Graph)
	{
		return MCPError(Error);
	}

	auto Result = MCPSuccess();
	Result->SetStringField(TEXT("assetPath"), AssetPath);
	Result->SetStringField(TEXT("graphName"), Graph->GetName());

	if (!NodeName.IsEmpty())
	{
		URigVMNode* Node = Graph->FindNodeByName(FName(*NodeName));
		if (!Node)
		{
			FString Available;
			for (URigVMNode* Candidate : Graph->GetNodes())
			{
				if (!Candidate) continue;
				if (!Available.IsEmpty()) Available += TEXT(", ");
				Available += Candidate->GetName();
			}
			return MCPError(FString::Printf(TEXT("Node '%s' not found in graph '%s'. Nodes of this graph: %s"),
				*NodeName, *Graph->GetName(), Available.IsEmpty() ? TEXT("(none)") : *Available));
		}

		Result->SetStringField(TEXT("nodeName"), Node->GetName());
		Result->SetStringField(TEXT("nodeType"), MCPAnimCRNodeTypeName(Node));

		TArray<TSharedPtr<FJsonValue>> Pins;
		for (URigVMPin* Pin : Node->GetPins())
		{
			if (!Pin) continue;
			Pins.Add(MakeShared<FJsonValueObject>(MCPAnimCRSerializePin(Pin)));
		}
		Result->SetNumberField(TEXT("pinCount"), Pins.Num());
		Result->SetArrayField(TEXT("pins"), Pins);
		return MCPResult(Result);
	}

	// The node list. Links are counted, not listed: get_control_rig_graph with
	// a nodeName reports every link of a pin through linkedTo[].
	TArray<TSharedPtr<FJsonValue>> Nodes;
	for (URigVMNode* Node : Graph->GetNodes())
	{
		if (!Node) continue;
		auto NodeObj = MakeShared<FJsonObject>();
		NodeObj->SetStringField(TEXT("name"), Node->GetName());
		NodeObj->SetStringField(TEXT("type"), MCPAnimCRNodeTypeName(Node));
		NodeObj->SetNumberField(TEXT("pinCount"), Node->GetPins().Num());
		Nodes.Add(MakeShared<FJsonValueObject>(NodeObj));
	}

	Result->SetNumberField(TEXT("nodeCount"), Nodes.Num());
	Result->SetNumberField(TEXT("linkCount"), Graph->GetLinks().Num());
	MCPAnimCRSetPagedArray(Result, TEXT("nodes"), Nodes, Offset, MaxResults);
	return MCPResult(Result);
}

// add_control_rig_node -- add a rig unit node to the root graph of a Control
// Rig. Params: assetPath, structPath, nodeName?, positionX? = 0,
// positionY? = 0, methodName? = "Execute", pinDefaults? ({pinName: value}),
// graphName?.
TSharedPtr<FJsonValue> FAnimationHandlers::HandleAddControlRigNode(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireString(Params, TEXT("assetPath"), AssetPath)) return Err;
	FString StructPath;
	if (auto Err = RequireString(Params, TEXT("structPath"), StructPath)) return Err;

	const double PositionX = OptionalNumber(Params, TEXT("positionX"), 0.0);
	const double PositionY = OptionalNumber(Params, TEXT("positionY"), 0.0);
	const FString NodeName = OptionalString(Params, TEXT("nodeName"));
	const FString MethodName = OptionalString(Params, TEXT("methodName"), TEXT("Execute"));
	const FString GraphName = OptionalString(Params, TEXT("graphName"));

	FString Error;
	UControlRigBlueprint* CRB = MCPAnimCRLoadBlueprint(AssetPath, Error);
	if (!CRB)
	{
		return MCPError(Error);
	}

	URigVMGraph* Graph = MCPAnimCRResolveGraph(CRB, GraphName, Error);
	if (!Graph)
	{
		return MCPError(Error);
	}

	// Resolve the struct first: an unresolvable path makes the controller
	// ReportErrorf, which fails the test run on the resulting Error line.
	UScriptStruct* Struct = RigVMTypeUtils::FindObjectFromCPPTypeObjectPath<UScriptStruct>(StructPath);
	if (!Struct)
	{
		return MCPError(FString::Printf(
			TEXT("Struct path does not resolve: %s. Use an object path such as /Script/ControlRig.RigUnit_SetTransform."),
			*StructPath));
	}

	URigVMController* Controller = MCPAnimCRResolveController(CRB, Graph, Error);
	if (!Controller)
	{
		return MCPError(Error);
	}

	FScopedTransaction Transaction(NSLOCTEXT(
		"UEMCPBridge", "AnimAddControlRigNode", "Animation: add Control Rig node"));
	CRB->Modify();

	URigVMUnitNode* NewNode = Controller->AddUnitNodeFromStructPath(
		StructPath,
		FName(*MethodName),
		FVector2D(PositionX, PositionY),
		NodeName,
		/*bSetupUndoRedo=*/true,
		/*bPrintPythonCommand=*/false);

	if (!NewNode)
	{
		return MCPError(FString::Printf(TEXT("Failed to add a unit node from struct path: %s"), *StructPath));
	}

	// Pin defaults. A pin that is not there is collected instead of aborting:
	// the node itself is already written and the caller sees what did not take.
	const TSharedPtr<FJsonObject>* PinDefaults = nullptr;
	TArray<TSharedPtr<FJsonValue>> FailedPinDefaults;
	if (Params->TryGetObjectField(TEXT("pinDefaults"), PinDefaults) && PinDefaults && (*PinDefaults)->Values.Num() > 0)
	{
		for (const auto& KeyValue : (*PinDefaults)->Values)
		{
			const FString PinPath = FString::Printf(TEXT("%s.%s"), *NewNode->GetName(), *KeyValue.Key);

			FString Value;
			if (!MCPAnimCRValueToText(KeyValue.Value, Value))
			{
				auto Failed = MakeShared<FJsonObject>();
				Failed->SetStringField(TEXT("pinPath"), PinPath);
				Failed->SetStringField(TEXT("reason"), TEXT("value must be a string, a number or a boolean"));
				FailedPinDefaults.Add(MakeShared<FJsonValueObject>(Failed));
				continue;
			}

			// Same guard as above: SetPinDefaultValue reports a missing pin
			// through the script exception handler. The reason follows whether
			// the pin is there, not the JSON type of the value: a pin that
			// exists and still refuses the text was rejected, a pin that is
			// absent was never found.
			URigVMPin* AddedPin = Graph->FindPin(PinPath);
			const bool bDefaultSet = AddedPin
				&& Controller->SetPinDefaultValue(PinPath, Value, /*bResizeArrays=*/true, /*bSetupUndoRedo=*/true);
			if (!bDefaultSet)
			{
				auto Failed = MakeShared<FJsonObject>();
				Failed->SetStringField(TEXT("pinPath"), PinPath);
				Failed->SetStringField(TEXT("reason"),
					AddedPin
						? TEXT("the pin rejected this text-import value")
						: TEXT("pin not found on the new node"));
				FailedPinDefaults.Add(MakeShared<FJsonValueObject>(Failed));
			}
		}
	}

	CRB->RequestRigVMInit();
	CRB->MarkPackageDirty();

	// The response carries the node as it is now, not the parameters.
	auto Result = MCPSuccess();
	Result->SetStringField(TEXT("assetPath"), AssetPath);
	Result->SetStringField(TEXT("graphName"), Graph->GetName());
	Result->SetStringField(TEXT("nodeName"), NewNode->GetName());
	Result->SetStringField(TEXT("nodePath"), NewNode->GetNodePath());
	Result->SetStringField(TEXT("structPath"), Struct->GetPathName());
	Result->SetStringField(TEXT("structName"), Struct->GetName());

	auto Position = MakeShared<FJsonObject>();
	const FVector2D NodePosition = NewNode->GetPosition();
	Position->SetNumberField(TEXT("x"), NodePosition.X);
	Position->SetNumberField(TEXT("y"), NodePosition.Y);
	Result->SetObjectField(TEXT("position"), Position);

	TArray<TSharedPtr<FJsonValue>> Pins;
	for (URigVMPin* Pin : NewNode->GetPins())
	{
		if (!Pin) continue;
		Pins.Add(MakeShared<FJsonValueObject>(MCPAnimCRSerializePin(Pin)));
	}
	Result->SetNumberField(TEXT("pinCount"), Pins.Num());
	Result->SetArrayField(TEXT("pins"), Pins);
	if (FailedPinDefaults.Num() > 0)
	{
		Result->SetArrayField(TEXT("failedPinDefaults"), FailedPinDefaults);
	}
	return MCPResult(Result);
}

// remove_control_rig_node -- remove a node and its links from a graph.
// Params: assetPath, nodeName, graphName?.
TSharedPtr<FJsonValue> FAnimationHandlers::HandleRemoveControlRigNode(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireString(Params, TEXT("assetPath"), AssetPath)) return Err;
	FString NodeName;
	if (auto Err = RequireString(Params, TEXT("nodeName"), NodeName)) return Err;
	const FString GraphName = OptionalString(Params, TEXT("graphName"));

	FString Error;
	UControlRigBlueprint* CRB = MCPAnimCRLoadBlueprint(AssetPath, Error);
	if (!CRB)
	{
		return MCPError(Error);
	}

	URigVMGraph* Graph = MCPAnimCRResolveGraph(CRB, GraphName, Error);
	if (!Graph)
	{
		return MCPError(Error);
	}

	URigVMNode* Node = Graph->FindNodeByName(FName(*NodeName));
	if (!Node)
	{
		return MCPError(FString::Printf(
			TEXT("Node '%s' not found in graph '%s'. List the nodes with get_control_rig_graph."),
			*NodeName, *Graph->GetName()));
	}

	int32 RemovedLinkCount = 0;
	for (URigVMLink* Link : Graph->GetLinks())
	{
		if (Link && (Link->GetSourceNode() == Node || Link->GetTargetNode() == Node))
		{
			++RemovedLinkCount;
		}
	}

	URigVMController* Controller = MCPAnimCRResolveController(CRB, Graph, Error);
	if (!Controller)
	{
		return MCPError(Error);
	}

	FScopedTransaction Transaction(NSLOCTEXT(
		"UEMCPBridge", "AnimRemoveControlRigNode", "Animation: remove Control Rig node"));
	CRB->Modify();

	if (!Controller->RemoveNodeByName(FName(*NodeName), /*bSetupUndoRedo=*/true, /*bPrintPythonCommand=*/false))
	{
		return MCPError(FString::Printf(
			TEXT("RemoveNodeByName failed for '%s' (the node may be locked or non-removable)."), *NodeName));
	}

	CRB->RequestRigVMInit();
	CRB->MarkPackageDirty();

	auto Result = MCPSuccess();
	Result->SetStringField(TEXT("assetPath"), AssetPath);
	Result->SetStringField(TEXT("graphName"), Graph->GetName());
	Result->SetStringField(TEXT("removedNode"), NodeName);
	Result->SetNumberField(TEXT("removedLinkCount"), RemovedLinkCount);
	// Read back after the write.
	Result->SetNumberField(TEXT("nodeCount"), Graph->GetNodes().Num());
	Result->SetNumberField(TEXT("linkCount"), Graph->GetLinks().Num());
	Result->SetBoolField(TEXT("nodeExists"), Graph->FindNodeByName(FName(*NodeName)) != nullptr);
	return MCPResult(Result);
}

// set_control_rig_pin_default -- set the default value of an existing pin.
// The value uses the UE text import format: 1.5, true, (X=1,Y=2,Z=3),
// (Type=Bone,Name=\"root\"). Params: assetPath, pinPath, value, graphName?,
// resizeArrays? = true.
TSharedPtr<FJsonValue> FAnimationHandlers::HandleSetControlRigPinDefault(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireString(Params, TEXT("assetPath"), AssetPath)) return Err;
	FString PinPath;
	if (auto Err = RequireString(Params, TEXT("pinPath"), PinPath)) return Err;
	const TSharedPtr<FJsonValue> ValueField = Params->TryGetField(TEXT("value"));
	if (!ValueField.IsValid())
	{
		return MCPError(TEXT("Missing required parameter 'value' (string, number or boolean)"));
	}
	FString Value;
	if (!MCPAnimCRValueToText(ValueField, Value))
	{
		return MCPError(TEXT("'value' must be a string, a number or a boolean"));
	}
	const bool bResizeArrays = OptionalBool(Params, TEXT("resizeArrays"), true);
	const FString GraphName = OptionalString(Params, TEXT("graphName"));

	FString Error;
	UControlRigBlueprint* CRB = MCPAnimCRLoadBlueprint(AssetPath, Error);
	if (!CRB)
	{
		return MCPError(Error);
	}

	URigVMGraph* Graph = MCPAnimCRResolveGraph(CRB, GraphName, Error);
	if (!Graph)
	{
		return MCPError(Error);
	}

	URigVMPin* Pin = Graph->FindPin(PinPath);
	if (!Pin)
	{
		return MCPError(FString::Printf(
			TEXT("Pin not found: %s. Pin paths are NodeName.PinName, see the pinPath of get_control_rig_graph."),
			*PinPath));
	}

	const FString OldValue = Pin->GetDefaultValue();
	const FString PinType = Pin->GetCPPType();

	URigVMController* Controller = MCPAnimCRResolveController(CRB, Graph, Error);
	if (!Controller)
	{
		return MCPError(Error);
	}

	FScopedTransaction Transaction(NSLOCTEXT(
		"UEMCPBridge", "AnimSetControlRigPinDefault", "Animation: set Control Rig pin default"));
	CRB->Modify();

	if (!Controller->SetPinDefaultValue(
		PinPath, Value, bResizeArrays, /*bSetupUndoRedo=*/true, /*bMergeUndoAction=*/false, /*bPrintPythonCommand=*/false))
	{
		return MCPError(FString::Printf(
			TEXT("SetPinDefaultValue rejected '%s' for pin %s (type %s). Check the text-import format for that type."),
			*Value, *PinPath, *PinType));
	}

	CRB->RequestRigVMInit();
	CRB->MarkPackageDirty();

	// Re-resolve: resizing an array pin can rebuild its sub-pins.
	URigVMPin* After = Graph->FindPin(PinPath);

	auto Result = MCPSuccess();
	Result->SetStringField(TEXT("assetPath"), AssetPath);
	Result->SetStringField(TEXT("graphName"), Graph->GetName());
	Result->SetStringField(TEXT("pinPath"), PinPath);
	Result->SetStringField(TEXT("type"), PinType);
	Result->SetStringField(TEXT("oldValue"), OldValue);
	Result->SetStringField(TEXT("newValue"), After ? After->GetDefaultValue() : Value);
	if (After)
	{
		Result->SetObjectField(TEXT("pin"), MCPAnimCRSerializePin(After));
	}
	return MCPResult(Result);
}

// connect_control_rig_pins -- link two pins by their dot-notation paths
// (NodeName.PinName). Params: assetPath, sourcePin (output side), targetPin
// (input side), graphName?.
TSharedPtr<FJsonValue> FAnimationHandlers::HandleConnectControlRigPins(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireString(Params, TEXT("assetPath"), AssetPath)) return Err;
	FString SourcePin;
	if (auto Err = RequireString(Params, TEXT("sourcePin"), SourcePin)) return Err;
	FString TargetPin;
	if (auto Err = RequireString(Params, TEXT("targetPin"), TargetPin)) return Err;
	const FString GraphName = OptionalString(Params, TEXT("graphName"));

	FString Error;
	UControlRigBlueprint* CRB = MCPAnimCRLoadBlueprint(AssetPath, Error);
	if (!CRB)
	{
		return MCPError(Error);
	}

	URigVMGraph* Graph = MCPAnimCRResolveGraph(CRB, GraphName, Error);
	if (!Graph)
	{
		return MCPError(Error);
	}

	// Both pins resolved before the controller runs: AddLink reports a bad
	// path through the script exception handler.
	URigVMPin* Source = Graph->FindPin(SourcePin);
	URigVMPin* Target = Graph->FindPin(TargetPin);
	if (!Source || !Target)
	{
		return MCPError(FString::Printf(TEXT("Pin not found: %s"), Source ? *TargetPin : *SourcePin));
	}

	URigVMController* Controller = MCPAnimCRResolveController(CRB, Graph, Error);
	if (!Controller)
	{
		return MCPError(Error);
	}

	FScopedTransaction Transaction(NSLOCTEXT(
		"UEMCPBridge", "AnimConnectControlRigPins", "Animation: connect Control Rig pins"));
	CRB->Modify();

	if (!Controller->AddLink(
		SourcePin, TargetPin, /*bSetupUndoRedo=*/true, /*bPrintPythonCommand=*/false))
	{
		return MCPError(FString::Printf(
			TEXT("Failed to connect the pins %s -> %s (check the pin paths and the type compatibility)."),
			*SourcePin, *TargetPin));
	}

	CRB->RequestRigVMInit();
	CRB->MarkPackageDirty();

	// The response carries the link as it is now, not the parameters.
	auto Result = MCPSuccess();
	Result->SetStringField(TEXT("assetPath"), AssetPath);
	Result->SetStringField(TEXT("graphName"), Graph->GetName());
	Result->SetStringField(TEXT("sourcePin"), SourcePin);
	Result->SetStringField(TEXT("targetPin"), TargetPin);
	Result->SetBoolField(TEXT("connected"), Target->GetLinks().Num() > 0);
	Result->SetNumberField(TEXT("linkCount"), Graph->GetLinks().Num());

	TArray<TSharedPtr<FJsonValue>> LinkedTo;
	for (URigVMLink* Link : Target->GetLinks())
	{
		if (!Link) continue;
		URigVMPin* OtherPin = (Link->GetSourcePin() == Target) ? Link->GetTargetPin() : Link->GetSourcePin();
		if (OtherPin)
		{
			LinkedTo.Add(MakeShared<FJsonValueString>(OtherPin->GetPinPath()));
		}
	}
	Result->SetArrayField(TEXT("targetLinkedTo"), LinkedTo);
	return MCPResult(Result);
}

// break_control_rig_link -- break one link (sourcePin + targetPin) or every
// link of one pin (pin). Params: assetPath, sourcePin?, targetPin?, pin?,
// graphName?.
TSharedPtr<FJsonValue> FAnimationHandlers::HandleBreakControlRigLink(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireString(Params, TEXT("assetPath"), AssetPath)) return Err;
	const FString SourcePin = OptionalString(Params, TEXT("sourcePin"));
	const FString TargetPin = OptionalString(Params, TEXT("targetPin"));
	const FString SinglePin = OptionalString(Params, TEXT("pin"));
	const FString GraphName = OptionalString(Params, TEXT("graphName"));

	const bool bPairMode = !SourcePin.IsEmpty() && !TargetPin.IsEmpty();
	if (!bPairMode && SinglePin.IsEmpty())
	{
		return MCPError(TEXT("Provide sourcePin + targetPin to break one link, or pin to break every link on that pin"));
	}

	FString Error;
	UControlRigBlueprint* CRB = MCPAnimCRLoadBlueprint(AssetPath, Error);
	if (!CRB)
	{
		return MCPError(Error);
	}

	URigVMGraph* Graph = MCPAnimCRResolveGraph(CRB, GraphName, Error);
	if (!Graph)
	{
		return MCPError(Error);
	}

	TArray<TSharedPtr<FJsonValue>> BrokenLinks;
	URigVMController* Controller = nullptr;

	if (bPairMode)
	{
		URigVMPin* Source = Graph->FindPin(SourcePin);
		URigVMPin* Target = Graph->FindPin(TargetPin);
		if (!Source || !Target)
		{
			return MCPError(FString::Printf(TEXT("Pin not found: %s"), Source ? *TargetPin : *SourcePin));
		}
		if (!Source->IsLinkedTo(Target))
		{
			return MCPError(FString::Printf(TEXT("No link exists between %s and %s."), *SourcePin, *TargetPin));
		}

		Controller = MCPAnimCRResolveController(CRB, Graph, Error);
		if (!Controller)
		{
			return MCPError(Error);
		}

		FScopedTransaction Transaction(NSLOCTEXT(
			"UEMCPBridge", "AnimBreakControlRigLink", "Animation: break Control Rig link"));
		CRB->Modify();

		if (!Controller->BreakLink(SourcePin, TargetPin, /*bSetupUndoRedo=*/true, /*bPrintPythonCommand=*/false))
		{
			return MCPError(FString::Printf(
				TEXT("BreakLink failed: %s -> %s (the source has to be the output side)."), *SourcePin, *TargetPin));
		}

		auto Link = MakeShared<FJsonObject>();
		Link->SetStringField(TEXT("source"), SourcePin);
		Link->SetStringField(TEXT("target"), TargetPin);
		BrokenLinks.Add(MakeShared<FJsonValueObject>(Link));
	}
	else
	{
		URigVMPin* Pin = Graph->FindPin(SinglePin);
		if (!Pin)
		{
			return MCPError(FString::Printf(TEXT("Pin not found: %s"), *SinglePin));
		}

		const TArray<URigVMPin*> Sources = Pin->GetLinkedSourcePins();
		const TArray<URigVMPin*> Targets = Pin->GetLinkedTargetPins();
		if (Sources.Num() == 0 && Targets.Num() == 0)
		{
			return MCPError(FString::Printf(TEXT("Pin %s has no links."), *SinglePin));
		}

		// Record the paths before the links change under us.
		for (URigVMPin* Source : Sources)
		{
			auto Link = MakeShared<FJsonObject>();
			Link->SetStringField(TEXT("source"), Source ? Source->GetPinPath() : FString());
			Link->SetStringField(TEXT("target"), SinglePin);
			BrokenLinks.Add(MakeShared<FJsonValueObject>(Link));
		}
		for (URigVMPin* Target : Targets)
		{
			auto Link = MakeShared<FJsonObject>();
			Link->SetStringField(TEXT("source"), SinglePin);
			Link->SetStringField(TEXT("target"), Target ? Target->GetPinPath() : FString());
			BrokenLinks.Add(MakeShared<FJsonValueObject>(Link));
		}

		Controller = MCPAnimCRResolveController(CRB, Graph, Error);
		if (!Controller)
		{
			return MCPError(Error);
		}

		FScopedTransaction Transaction(NSLOCTEXT(
			"UEMCPBridge", "AnimBreakControlRigPinLinks", "Animation: break all Control Rig links of a pin"));
		CRB->Modify();

		// Links arriving at the pin (it acts as the input), then the links
		// leaving it (it acts as the output).
		if (Sources.Num() > 0)
		{
			Controller->BreakAllLinks(SinglePin, /*bAsInput=*/true, /*bSetupUndoRedo=*/true, /*bPrintPythonCommand=*/false);
		}
		if (Targets.Num() > 0)
		{
			Controller->BreakAllLinks(SinglePin, /*bAsInput=*/false, /*bSetupUndoRedo=*/true, /*bPrintPythonCommand=*/false);
		}
	}

	CRB->RequestRigVMInit();
	CRB->MarkPackageDirty();

	auto Result = MCPSuccess();
	Result->SetStringField(TEXT("assetPath"), AssetPath);
	Result->SetStringField(TEXT("graphName"), Graph->GetName());
	Result->SetArrayField(TEXT("brokenLinks"), BrokenLinks);
	// Read back after the write.
	Result->SetNumberField(TEXT("linkCount"), Graph->GetLinks().Num());
	return MCPResult(Result);
}