// Coverage for the blueprint pin-structure actions:
//
//   split_pin     - split one struct (Vector) input pin into its member pins
//   recombine_pin - collapse a split pin back to the original
//   add_pin       - grow a node that supports pin addition (Sequence)
//   remove_pin    - remove one of those pins again
//
// Negative cases per the plan's review focus: splitting a non-struct pin and
// removing a pin on a node without pin-removal support must fail with the
// node's pins untouched.
//
// The Make Transform fixture node is placed directly - the shipped add_node
// cannot set K2Node_MakeStruct.StructType; Sequence and PrintString go through
// the shipped add_node handler like the task-4 tests. The split target is
// located by its declared type (a struct-FVector input pin), not by a
// hardcoded name: FTransform's reflected members are Rotation/Translation/
// Scale3D, and the plan's "Location" is the editor display label.

#if WITH_DEV_AUTOMATION_TESTS

#include "BlueprintTestFixture.h"
#include "HandlerRegistry.h"
#include "Handlers/BlueprintHandlers.h"
#include "Misc/AutomationTest.h"
#include "Engine/Blueprint.h"
#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphPin.h"
#include "EdGraphSchema_K2.h"
#include "K2Node_MakeStruct.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"

using MaterialTestActions::RunAction;
using MaterialTestActions::SuccessFlag;
using MaterialTestActions::NumberField;
using MaterialTestActions::ArrayField;

namespace
{
	// Request carrying the Blueprint path. File-local and uniquely named: the
	// search test TU owns BPPathRequest and a second definition would merge
	// into one unity blob.
	TSharedPtr<FJsonObject> BPinsRequest(const TCHAR* PathField, const FString& BPPath)
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(PathField, BPPath);
		return Request;
	}

	// Place a node through the shipped add_node handler; returns its guid
	// (empty on failure - the caller's TestTrue reports the placement miss).
	FString BPinsPlaceNode(FAutomationTestBase* Test, FMCPHandlerRegistry& Registry,
		const FString& BPPath, const TCHAR* NodeClass, TSharedPtr<FJsonObject> NodeParams)
	{
		TSharedPtr<FJsonObject> Request = BPinsRequest(TEXT("path"), BPPath);
		Request->SetStringField(TEXT("graphName"), TEXT("EventGraph"));
		Request->SetStringField(TEXT("nodeClass"), NodeClass);
		if (NodeParams.IsValid())
		{
			Request->SetObjectField(TEXT("nodeParams"), NodeParams);
		}
		const TSharedPtr<FJsonObject> Result = RunAction(Test, Registry, TEXT("add_node"), Request);
		FString NodeId;
		return (Result.IsValid() && SuccessFlag(Result) && Result->TryGetStringField(TEXT("nodeId"), NodeId))
			? NodeId
			: FString();
	}

	// Place a Make Transform node directly in the EventGraph - add_node cannot
	// configure K2Node_MakeStruct.StructType. Mirrors the add_node handler's
	// placement order (AddNode -> CreateNewGuid -> AllocateDefaultPins ->
	// PostPlacedNewNode) minus compile/save. Returns false (after the caller's
	// null test) if the graph or node is missing.
	bool BPinsPlaceMakeTransform(UBlueprint* Blueprint, FString& OutNodeId)
	{
		OutNodeId.Reset();
		if (!Blueprint || Blueprint->UbergraphPages.Num() == 0)
		{
			return false;
		}
		UEdGraph* EventGraph = Blueprint->UbergraphPages[0];
		UK2Node_MakeStruct* MakeTransform = NewObject<UK2Node_MakeStruct>(EventGraph);
		if (!MakeTransform)
		{
			return false;
		}
		MakeTransform->StructType = TBaseStructure<FTransform>::Get();
		EventGraph->Modify();
		EventGraph->AddNode(MakeTransform, false, false);
		MakeTransform->CreateNewGuid();
		MakeTransform->AllocateDefaultPins();
		MakeTransform->PostPlacedNewNode();
		MakeTransform->ReconstructNode();
		EventGraph->NotifyGraphChanged();
		FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);
		OutNodeId = MakeTransform->NodeGuid.ToString();
		return true;
	}

	UEdGraphNode* BPinsNodeByGuid(UBlueprint* Blueprint, const FString& NodeId)
	{
		FGuid Guid;
		if (!Blueprint || !FGuid::Parse(NodeId, Guid))
		{
			return nullptr;
		}
		for (UEdGraph* Graph : Blueprint->UbergraphPages)
		{
			if (!Graph)
			{
				continue;
			}
			for (UEdGraphNode* Node : Graph->Nodes)
			{
				if (Node && Node->NodeGuid == Guid)
				{
					return Node;
				}
			}
		}
		return nullptr;
	}

	// Non-hidden pin names, the same view the actions' `pins` array reports.
	TArray<FString> BPinsPinNames(UEdGraphNode* Node)
	{
		TArray<FString> Names;
		if (Node)
		{
			for (const UEdGraphPin* Pin : Node->Pins)
			{
				if (Pin && !Pin->bHidden)
				{
					Names.Add(Pin->PinName.ToString());
				}
			}
		}
		return Names;
	}

	// First input pin of struct-FVector type (the splittable "Location" the
	// plan means). Empty when absent.
	FString BPinsVectorInputPinName(UEdGraphNode* Node)
	{
		if (!Node)
		{
			return FString();
		}
		for (const UEdGraphPin* Pin : Node->Pins)
		{
			if (Pin && Pin->Direction == EGPD_Input
				&& Pin->PinType.PinCategory == UEdGraphSchema_K2::PC_Struct
				&& Pin->PinType.PinSubCategoryObject == TBaseStructure<FVector>::Get())
			{
				return Pin->PinName.ToString();
			}
		}
		return FString();
	}

	FString BPinsRowString(const TSharedPtr<FJsonObject>& Obj, const TCHAR* Field)
	{
		FString Value;
		return Obj.IsValid() && Obj->TryGetStringField(Field, Value) ? Value : FString();
	}

	// The {name, direction, type, linked} row for one pin of the response's
	// `pins` array; null when the name is absent from the array.
	const TSharedPtr<FJsonObject>* BPinsRow(const TSharedPtr<FJsonObject>& Response, const FString& PinName)
	{
		const TArray<TSharedPtr<FJsonValue>>* Pins = nullptr;
		if (!Response.IsValid() || !Response->TryGetArrayField(TEXT("pins"), Pins))
		{
			return nullptr;
		}
		for (const TSharedPtr<FJsonValue>& Value : *Pins)
		{
			const TSharedPtr<FJsonObject>* Row = nullptr;
			if (Value.IsValid() && Value->TryGetObject(Row) && Row->IsValid()
				&& BPinsRowString(*Row, TEXT("name")) == PinName)
			{
				return Row;
			}
		}
		return nullptr;
	}
}

// ---------------------------------------------------------------------------
// UE.MCP.Blueprint.Pins.SplitRecombine
// ---------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FBlueprintPinsSplitRecombineTest,
	"UE.MCP.Blueprint.Pins.SplitRecombine",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FBlueprintPinsSplitRecombineTest::RunTest(const FString& Parameters)
{
	UBlueprint* Blueprint = BlueprintSearchFixture::CreateTestBlueprint(TEXT("BP_PinSplitRecombine"));
	TestNotNull(TEXT("fixture blueprint created"), Blueprint);
	if (!Blueprint)
	{
		return true;
	}

	FMCPHandlerRegistry Registry;
	FBlueprintHandlers::RegisterHandlers(Registry);
	const FString BPPath = Blueprint->GetPathName();

	// PrintString via the shipped handler: its InString (string) pin is the
	// non-struct split target for the negative case.
	const FString PrintNodeId = BPinsPlaceNode(this, Registry, BPPath, TEXT("CallFunction"),
		[&]()
		{
			TSharedPtr<FJsonObject> Params = MakeShared<FJsonObject>();
			Params->SetStringField(TEXT("functionName"), TEXT("PrintString"));
			Params->SetStringField(TEXT("className"), TEXT("/Script/Engine.KismetSystemLibrary"));
			return Params;
		}());
	TestFalse(TEXT("fixture PrintString placed"), PrintNodeId.IsEmpty());

	FString MakeNodeId;
	TestTrue(TEXT("fixture Make Transform placed"), BPinsPlaceMakeTransform(Blueprint, MakeNodeId));
	UEdGraphNode* MakeNode = BPinsNodeByGuid(Blueprint, MakeNodeId);
	TestNotNull(TEXT("fixture Make Transform node found"), MakeNode);

	const FString VectorPinName = BPinsVectorInputPinName(MakeNode);
	TestFalse(TEXT("fixture Vector input pin present"), VectorPinName.IsEmpty());
	UEdGraphNode* PrintNode = BPinsNodeByGuid(Blueprint, PrintNodeId);
	TestNotNull(TEXT("fixture PrintString node found"), PrintNode);
	if (!MakeNode || VectorPinName.IsEmpty() || !PrintNode)
	{
		BlueprintSearchFixture::CleanupTestBlueprint(Blueprint);
		return true;
	}

	// Split the Vector input: sub-pins <pin>_X/_Y/_Z appear, the parent pin is
	// hidden away from the reported view, and every row carries the documented
	// fields.
	{
		TSharedPtr<FJsonObject> Request = BPinsRequest(TEXT("blueprintPath"), BPPath);
		Request->SetStringField(TEXT("graphName"), TEXT("EventGraph"));
		Request->SetStringField(TEXT("nodeId"), MakeNodeId);
		Request->SetStringField(TEXT("pinName"), VectorPinName);
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("split_pin"), Request);
		if (Result)
		{
			TestTrue(TEXT("split_pin succeeds"), SuccessFlag(Result));
			TestEqual(TEXT("split_pin reports the parent"), BPinsRowString(Result, TEXT("splitPin")), VectorPinName);
			TestEqual(TEXT("split_pin sub-pin count"), ArrayField(Result, TEXT("subPins")).Num(), 3);
			const TArray<TSharedPtr<FJsonValue>> Pins = ArrayField(Result, TEXT("pins"));
			bool bHasX = false;
			bool bHasY = false;
			bool bHasZ = false;
			bool bHasParent = false;
			for (const TSharedPtr<FJsonValue>& Value : Pins)
			{
				const TSharedPtr<FJsonObject>* Row = nullptr;
				if (!Value.IsValid() || !Value->TryGetObject(Row) || !Row->IsValid())
				{
					AddError(TEXT("pin row is not an object"));
					continue;
				}
				const FString Name = BPinsRowString(*Row, TEXT("name"));
				bHasX |= Name == VectorPinName + TEXT("_X");
				bHasY |= Name == VectorPinName + TEXT("_Y");
				bHasZ |= Name == VectorPinName + TEXT("_Z");
				bHasParent |= Name == VectorPinName;
			}
			TestTrue(TEXT("split shows <pin>_X"), bHasX);
			TestTrue(TEXT("split shows <pin>_Y"), bHasY);
			TestTrue(TEXT("split shows <pin>_Z"), bHasZ);
			TestFalse(TEXT("split hides the parent pin"), bHasParent);
			if (const TSharedPtr<FJsonObject>* Row = BPinsRow(Result, VectorPinName + TEXT("_X")))
			{
				bool bLinked = true;
				// A split Vector's members are scalar pins (double X/Y/Z in a
				// double-precision engine), not smaller vectors - that is what
				// splitting buys the caller.
				const FString SubType = BPinsRowString(*Row, TEXT("type"));
				TestEqual(TEXT("sub-pin direction"), BPinsRowString(*Row, TEXT("direction")), FString(TEXT("input")));
				TestTrue(TEXT("sub-pin type is a scalar (double/float)"),
					SubType == TEXT("double") || SubType == TEXT("float"));
				const bool bGotLinked = (*Row)->TryGetBoolField(TEXT("linked"), bLinked);
				TestFalse(TEXT("unlinked sub-pin reports linked false"), bGotLinked && bLinked);
			}
			else
			{
				AddError(TEXT("split response missing the _X row"));
			}
		}
	}

	// Splitting an already-split pin is refused, pins untouched.
	{
		const TArray<FString> Before = BPinsPinNames(MakeNode);
		TSharedPtr<FJsonObject> Request = BPinsRequest(TEXT("blueprintPath"), BPPath);
		Request->SetStringField(TEXT("graphName"), TEXT("EventGraph"));
		Request->SetStringField(TEXT("nodeId"), MakeNodeId);
		Request->SetStringField(TEXT("pinName"), VectorPinName);
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("split_pin"), Request);
		if (Result)
		{
			TestFalse(TEXT("re-split fails"), SuccessFlag(Result));
			TestTrue(TEXT("re-split leaves pins untouched"), BPinsPinNames(MakeNode) == Before);
		}
	}

	// Recombine through a sub-pin restores the original view.
	{
		TSharedPtr<FJsonObject> Request = BPinsRequest(TEXT("blueprintPath"), BPPath);
		Request->SetStringField(TEXT("graphName"), TEXT("EventGraph"));
		Request->SetStringField(TEXT("nodeId"), MakeNodeId);
		Request->SetStringField(TEXT("pinName"), VectorPinName + TEXT("_X"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("recombine_pin"), Request);
		if (Result)
		{
			TestTrue(TEXT("recombine_pin succeeds"), SuccessFlag(Result));
			TestEqual(TEXT("recombine reports the parent"), BPinsRowString(Result, TEXT("recombinedPin")), VectorPinName);
			const TArray<TSharedPtr<FJsonValue>> Pins = ArrayField(Result, TEXT("pins"));
			bool bHasParent = false;
			bool bHasSub = false;
			for (const TSharedPtr<FJsonValue>& Value : Pins)
			{
				const TSharedPtr<FJsonObject>* Row = nullptr;
				if (!Value.IsValid() || !Value->TryGetObject(Row) || !Row->IsValid())
				{
					continue;
				}
				const FString Name = BPinsRowString(*Row, TEXT("name"));
				bHasParent |= Name == VectorPinName;
				bHasSub |= Name.StartsWith(VectorPinName + TEXT("_"));
			}
			TestTrue(TEXT("recombine restores the parent pin"), bHasParent);
			TestFalse(TEXT("recombine clears the sub-pins"), bHasSub);
		}
	}

	// Recombine on a never-split pin is refused, pins untouched.
	{
		const TArray<FString> Before = BPinsPinNames(MakeNode);
		TSharedPtr<FJsonObject> Request = BPinsRequest(TEXT("blueprintPath"), BPPath);
		Request->SetStringField(TEXT("graphName"), TEXT("EventGraph"));
		Request->SetStringField(TEXT("nodeId"), MakeNodeId);
		Request->SetStringField(TEXT("pinName"), TEXT("Rotation"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("recombine_pin"), Request);
		if (Result)
		{
			TestFalse(TEXT("recombine on a whole pin fails"), SuccessFlag(Result));
			TestTrue(TEXT("failed recombine leaves pins untouched"), BPinsPinNames(MakeNode) == Before);
		}
	}

	// Review focus: splitting a non-struct pin fails and the node's pins do
	// not change.
	{
		const TArray<FString> Before = BPinsPinNames(PrintNode);
		TSharedPtr<FJsonObject> Request = BPinsRequest(TEXT("blueprintPath"), BPPath);
		Request->SetStringField(TEXT("graphName"), TEXT("EventGraph"));
		Request->SetStringField(TEXT("nodeId"), PrintNodeId);
		Request->SetStringField(TEXT("pinName"), TEXT("InString"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("split_pin"), Request);
		if (Result)
		{
			TestFalse(TEXT("split of a non-struct pin fails"), SuccessFlag(Result));
			TestTrue(TEXT("failed split leaves pins untouched"), BPinsPinNames(PrintNode) == Before);
		}
	}

	// Miss contract: an unknown pin names what was searched and lists the
	// available pins.
	{
		TSharedPtr<FJsonObject> Request = BPinsRequest(TEXT("blueprintPath"), BPPath);
		Request->SetStringField(TEXT("graphName"), TEXT("EventGraph"));
		Request->SetStringField(TEXT("nodeId"), PrintNodeId);
		Request->SetStringField(TEXT("pinName"), TEXT("NoSuchPin"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("split_pin"), Request);
		if (Result)
		{
			TestFalse(TEXT("unknown pin fails"), SuccessFlag(Result));
			FString Error;
			TestTrue(TEXT("miss lists available pins"),
				Result->TryGetStringField(TEXT("error"), Error) && Error.Contains(TEXT("InString")));
		}
	}

	BlueprintSearchFixture::CleanupTestBlueprint(Blueprint);
	return true;
}

// ---------------------------------------------------------------------------
// UE.MCP.Blueprint.Pins.AddRemove
// ---------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FBlueprintPinsAddRemoveTest,
	"UE.MCP.Blueprint.Pins.AddRemove",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FBlueprintPinsAddRemoveTest::RunTest(const FString& Parameters)
{
	UBlueprint* Blueprint = BlueprintSearchFixture::CreateTestBlueprint(TEXT("BP_PinAddRemove"));
	TestNotNull(TEXT("fixture blueprint created"), Blueprint);
	if (!Blueprint)
	{
		return true;
	}

	FMCPHandlerRegistry Registry;
	FBlueprintHandlers::RegisterHandlers(Registry);
	const FString BPPath = Blueprint->GetPathName();

	const FString SeqNodeId = BPinsPlaceNode(this, Registry, BPPath, TEXT("Sequence"), nullptr);
	TestFalse(TEXT("fixture Sequence placed"), SeqNodeId.IsEmpty());
	const FString PrintNodeId = BPinsPlaceNode(this, Registry, BPPath, TEXT("CallFunction"),
		[&]()
		{
			TSharedPtr<FJsonObject> Params = MakeShared<FJsonObject>();
			Params->SetStringField(TEXT("functionName"), TEXT("PrintString"));
			Params->SetStringField(TEXT("className"), TEXT("/Script/Engine.KismetSystemLibrary"));
			return Params;
		}());
	TestFalse(TEXT("fixture PrintString placed"), PrintNodeId.IsEmpty());

	UEdGraphNode* SeqNode = BPinsNodeByGuid(Blueprint, SeqNodeId);
	UEdGraphNode* PrintNode = BPinsNodeByGuid(Blueprint, PrintNodeId);
	TestNotNull(TEXT("fixture Sequence node found"), SeqNode);
	TestNotNull(TEXT("fixture PrintString node found"), PrintNode);
	if (!SeqNode || !PrintNode)
	{
		BlueprintSearchFixture::CleanupTestBlueprint(Blueprint);
		return true;
	}

	// add_pin on the Sequence grows a new exec output ("then_2" after the
	// default then_0/then_1; plan Step 1).
	{
		TSharedPtr<FJsonObject> Request = BPinsRequest(TEXT("blueprintPath"), BPPath);
		Request->SetStringField(TEXT("graphName"), TEXT("EventGraph"));
		Request->SetStringField(TEXT("nodeId"), SeqNodeId);
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("add_pin"), Request);
		if (Result)
		{
			TestTrue(TEXT("add_pin succeeds"), SuccessFlag(Result));
			TestEqual(TEXT("add_pin added one"), NumberField(Result, TEXT("pinsAdded")), 1);
			if (const TSharedPtr<FJsonObject>* Row = BPinsRow(Result, TEXT("then_2")))
			{
				bool bLinked = true;
				TestEqual(TEXT("new pin direction"), BPinsRowString(*Row, TEXT("direction")), FString(TEXT("output")));
				TestEqual(TEXT("new pin type"), BPinsRowString(*Row, TEXT("type")), FString(TEXT("exec")));
				const bool bGotLinked = (*Row)->TryGetBoolField(TEXT("linked"), bLinked);
				TestFalse(TEXT("new pin unlinked"), bGotLinked && bLinked);
			}
			else
			{
				AddError(TEXT("add_pin response missing the then_2 row"));
			}
		}
	}

	// remove_pin takes that pin away again; the defaults stay.
	{
		TSharedPtr<FJsonObject> Request = BPinsRequest(TEXT("blueprintPath"), BPPath);
		Request->SetStringField(TEXT("graphName"), TEXT("EventGraph"));
		Request->SetStringField(TEXT("nodeId"), SeqNodeId);
		Request->SetStringField(TEXT("pinName"), TEXT("then_2"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("remove_pin"), Request);
		if (Result)
		{
			TestTrue(TEXT("remove_pin succeeds"), SuccessFlag(Result));
			TestEqual(TEXT("remove_pin reports the pin"), BPinsRowString(Result, TEXT("removedPin")), FString(TEXT("then_2")));
			const TArray<TSharedPtr<FJsonValue>> Pins = ArrayField(Result, TEXT("pins"));
			bool bHasThen2 = false;
			bool bHasThen0 = false;
			bool bHasThen1 = false;
			for (const TSharedPtr<FJsonValue>& Value : Pins)
			{
				const TSharedPtr<FJsonObject>* Row = nullptr;
				if (!Value.IsValid() || !Value->TryGetObject(Row) || !Row->IsValid())
				{
					continue;
				}
				const FString Name = BPinsRowString(*Row, TEXT("name"));
				bHasThen2 |= Name == TEXT("then_2");
				bHasThen0 |= Name == TEXT("then_0");
				bHasThen1 |= Name == TEXT("then_1");
			}
			TestFalse(TEXT("removed pin gone"), bHasThen2);
			TestTrue(TEXT("default then_0 stays"), bHasThen0);
			TestTrue(TEXT("default then_1 stays"), bHasThen1);
		}
	}

	// Review focus: remove on a node without pin-removal support fails and
	// the node's pins do not change.
	{
		const TArray<FString> Before = BPinsPinNames(PrintNode);
		TSharedPtr<FJsonObject> Request = BPinsRequest(TEXT("blueprintPath"), BPPath);
		Request->SetStringField(TEXT("graphName"), TEXT("EventGraph"));
		Request->SetStringField(TEXT("nodeId"), PrintNodeId);
		Request->SetStringField(TEXT("pinName"), TEXT("InString"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("remove_pin"), Request);
		if (Result)
		{
			TestFalse(TEXT("remove on an unsupported node fails"), SuccessFlag(Result));
			TestTrue(TEXT("failed remove leaves pins untouched"), BPinsPinNames(PrintNode) == Before);
		}
	}

	// add_pin on the same unsupported node is refused too.
	{
		TSharedPtr<FJsonObject> Request = BPinsRequest(TEXT("blueprintPath"), BPPath);
		Request->SetStringField(TEXT("graphName"), TEXT("EventGraph"));
		Request->SetStringField(TEXT("nodeId"), PrintNodeId);
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("add_pin"), Request);
		if (Result)
		{
			TestFalse(TEXT("add_pin on an unsupported node fails"), SuccessFlag(Result));
		}
	}

	// Miss contract and validation errors.
	{
		TSharedPtr<FJsonObject> Request = BPinsRequest(TEXT("blueprintPath"), BPPath);
		Request->SetStringField(TEXT("graphName"), TEXT("EventGraph"));
		Request->SetStringField(TEXT("nodeId"), SeqNodeId);
		Request->SetStringField(TEXT("pinName"), TEXT("NoSuchPin"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("remove_pin"), Request);
		if (Result)
		{
			TestFalse(TEXT("unknown pin fails"), SuccessFlag(Result));
			FString Error;
			TestTrue(TEXT("miss lists available pins"),
				Result->TryGetStringField(TEXT("error"), Error) && Error.Contains(TEXT("then_0")));
		}
	}
	{
		TSharedPtr<FJsonObject> Request = BPinsRequest(TEXT("blueprintPath"), BPPath);
		Request->SetStringField(TEXT("graphName"), TEXT("EventGraph"));
		Request->SetStringField(TEXT("nodeId"), SeqNodeId);
		Request->SetNumberField(TEXT("count"), 0);
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("add_pin"), Request);
		if (Result)
		{
			TestFalse(TEXT("count below 1 fails"), SuccessFlag(Result));
		}
	}
	{
		TSharedPtr<FJsonObject> Request = BPinsRequest(TEXT("blueprintPath"), BPPath);
		Request->SetStringField(TEXT("graphName"), TEXT("EventGraph"));
		Request->SetStringField(TEXT("pinName"), TEXT("then_0"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("remove_pin"), Request);
		if (Result)
		{
			TestFalse(TEXT("missing nodeId fails"), SuccessFlag(Result));
		}
	}

	BlueprintSearchFixture::CleanupTestBlueprint(Blueprint);
	return true;
}

#endif
