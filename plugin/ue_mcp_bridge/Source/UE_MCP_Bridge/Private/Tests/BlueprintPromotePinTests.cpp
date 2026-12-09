// Coverage for the blueprint promote_pin_to_variable action:
//
//   promote an input pin - a member variable of the pin's type is added and a
//                          VariableGet node is wired into the pin; the stored
//                          variable, the created node and the re-read pins all
//                          come back in the response, and the blueprint still
//                          compiles without errors
//   exec / array pins    - refused with the variable count unchanged
//
// The PrintString fixture node goes through the shipped add_node handler like
// the task-4/5 tests. The array-variable Get used for the container refusal is
// placed directly: MakePinType has no array form, so add_variable cannot build
// that fixture variable.

#if WITH_DEV_AUTOMATION_TESTS

#include "BlueprintTestFixture.h"
#include "HandlerRegistry.h"
#include "Handlers/BlueprintHandlers.h"
#include "Misc/AutomationTest.h"
#include "Engine/Blueprint.h"
#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphPin.h"
#include "EdGraphSchema_K2.h"
#include "K2Node_VariableGet.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/CompilerResultsLog.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"

using MaterialTestActions::RunAction;
using MaterialTestActions::SuccessFlag;

namespace
{
	// Request carrying the Blueprint path. File-local and uniquely named: the
	// pin test TU owns BPinsRequest and a second definition would merge into
	// one unity blob.
	TSharedPtr<FJsonObject> BPromRequest(const TCHAR* PathField, const FString& BPPath)
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(PathField, BPPath);
		return Request;
	}

	// Place a node through the shipped add_node handler; returns its guid
	// (empty on failure - the caller's TestTrue reports the placement miss).
	FString BPromPlaceNode(FAutomationTestBase* Test, FMCPHandlerRegistry& Registry,
		const FString& BPPath, const TCHAR* NodeClass, TSharedPtr<FJsonObject> NodeParams)
	{
		TSharedPtr<FJsonObject> Request = BPromRequest(TEXT("path"), BPPath);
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

	UEdGraphNode* BPromNodeByGuid(UBlueprint* Blueprint, const FString& NodeId)
	{
		FGuid Guid;
		if (!Blueprint || !FGuid::Parse(NodeId, Guid))
		{
			return nullptr;
		}
		TArray<UEdGraph*> AllGraphs;
		Blueprint->GetAllGraphs(AllGraphs);
		for (UEdGraph* Graph : AllGraphs)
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

	FString BPromRowString(const TSharedPtr<FJsonObject>& Obj, const TCHAR* Field)
	{
		FString Value;
		return Obj.IsValid() && Obj->TryGetStringField(Field, Value) ? Value : FString();
	}

	// The {name, ..., linked} row for one pin of the response's `pins` array;
	// null when the name is absent from the array.
	const TSharedPtr<FJsonObject>* BPromRow(const TSharedPtr<FJsonObject>& Response, const FString& PinName)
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
				&& BPromRowString(*Row, TEXT("name")) == PinName)
			{
				return Row;
			}
		}
		return nullptr;
	}
}

// ---------------------------------------------------------------------------
// UE.MCP.Blueprint.PromotePin.ToVariable
// ---------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FBlueprintPromotePinToVariableTest,
	"UE.MCP.Blueprint.PromotePin.ToVariable",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FBlueprintPromotePinToVariableTest::RunTest(const FString& Parameters)
{
	UBlueprint* Blueprint = BlueprintSearchFixture::CreateTestBlueprint(TEXT("BP_PromoteToVariable"));
	TestNotNull(TEXT("fixture blueprint created"), Blueprint);
	if (!Blueprint)
	{
		return true;
	}

	FMCPHandlerRegistry Registry;
	FBlueprintHandlers::RegisterHandlers(Registry);
	const FString BPPath = Blueprint->GetPathName();

	// PrintString via the shipped handler: its InString (string) input pin is
	// the promotion target, with no producers so the wiring assertion is exact.
	const FString PrintNodeId = BPromPlaceNode(this, Registry, BPPath, TEXT("CallFunction"),
		[&]()
		{
			TSharedPtr<FJsonObject> Params = MakeShared<FJsonObject>();
			Params->SetStringField(TEXT("functionName"), TEXT("PrintString"));
			Params->SetStringField(TEXT("className"), TEXT("/Script/Engine.KismetSystemLibrary"));
			return Params;
		}());
	TestFalse(TEXT("fixture PrintString placed"), PrintNodeId.IsEmpty());
	UEdGraphNode* PrintNode = BPromNodeByGuid(Blueprint, PrintNodeId);
	TestNotNull(TEXT("fixture PrintString node found"), PrintNode);
	if (!PrintNode)
	{
		BlueprintSearchFixture::CleanupTestBlueprint(Blueprint);
		return true;
	}
	const int32 VarsBefore = Blueprint->NewVariables.Num();

	{
		TSharedPtr<FJsonObject> Request = BPromRequest(TEXT("blueprintPath"), BPPath);
		Request->SetStringField(TEXT("graphName"), TEXT("EventGraph"));
		Request->SetStringField(TEXT("nodeId"), PrintNodeId);
		Request->SetStringField(TEXT("pinName"), TEXT("InString"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("promote_pin_to_variable"), Request);
		if (Result)
		{
			TestTrue(TEXT("promote_pin_to_variable succeeds"), SuccessFlag(Result));
			const TSharedPtr<FJsonObject>* Variable = nullptr;
			TestTrue(TEXT("response carries the variable object"),
				Result->TryGetObjectField(TEXT("variable"), Variable) && Variable->IsValid());
			if (Variable && Variable->IsValid())
			{
				// The pin had no explicit variableName, so the variable takes
				// the pin's name, and the reported type is the pin's.
				TestEqual(TEXT("variable name defaults to the pin name"),
					BPromRowString(*Variable, TEXT("name")), FString(TEXT("InString")));
				TestEqual(TEXT("variable type is the pin's type"),
					BPromRowString(*Variable, TEXT("type")), FString(TEXT("string")));
			}

			// The variable is stored on the blueprint, as a string.
			bool bStoredString = false;
			for (const FBPVariableDescription& Var : Blueprint->NewVariables)
			{
				if (Var.VarName == FName(TEXT("InString")))
				{
					bStoredString = Var.VarType.PinCategory == UEdGraphSchema_K2::PC_String;
				}
			}
			TestTrue(TEXT("blueprint stores an InString string variable"), bStoredString);
			TestEqual(TEXT("exactly one variable added"), Blueprint->NewVariables.Num(), VarsBefore + 1);

			// The created node is a VariableGet of the new variable.
			FString CreatedNodeId;
			TestTrue(TEXT("response carries createdNodeId"),
				Result->TryGetStringField(TEXT("createdNodeId"), CreatedNodeId) && !CreatedNodeId.IsEmpty());
			UEdGraphNode* CreatedNode = BPromNodeByGuid(Blueprint, CreatedNodeId);
			const UK2Node_VariableGet* GetNode = Cast<UK2Node_VariableGet>(CreatedNode);
			TestNotNull(TEXT("created node is a VariableGet"), GetNode);
			if (GetNode)
			{
				TestEqual(TEXT("get node references the new variable"),
					GetNode->VariableReference.GetMemberName().ToString(), FString(TEXT("InString")));
			}

			// The Get node's output feeds the promoted pin.
			if (UEdGraphPin* InString = PrintNode->FindPin(TEXT("InString"), EGPD_Input))
			{
				bool bFedByGet = false;
				for (const UEdGraphPin* Link : InString->LinkedTo)
				{
					bFedByGet |= Link && Link->GetOwningNode() == CreatedNode && Link->Direction == EGPD_Output;
				}
				TestTrue(TEXT("InString is fed by the new get node"), bFedByGet);
			}
			else
			{
				AddError(TEXT("fixture InString pin vanished"));
			}

			// The response re-reads the node's pins: InString now linked.
			if (const TSharedPtr<FJsonObject>* Row = BPromRow(Result, TEXT("InString")))
			{
				bool bLinked = false;
				TestTrue(TEXT("re-read pins show InString linked"),
					(*Row)->TryGetBoolField(TEXT("linked"), bLinked) && bLinked);
			}
			else
			{
				AddError(TEXT("response pins are missing the InString row"));
			}

			// Review focus: the blueprint still compiles without errors.
			FCompilerResultsLog CompileResults;
			FKismetEditorUtilities::CompileBlueprint(Blueprint, EBlueprintCompileOptions::None, &CompileResults);
			int32 ErrorCount = 0;
			for (const TSharedRef<FTokenizedMessage>& Message : CompileResults.Messages)
			{
				if (Message->GetSeverity() == EMessageSeverity::Error)
				{
					++ErrorCount;
				}
			}
			TestEqual(TEXT("blueprint compiles without errors"), ErrorCount, 0);
		}
	}

	BlueprintSearchFixture::CleanupTestBlueprint(Blueprint);
	return true;
}

// ---------------------------------------------------------------------------
// UE.MCP.Blueprint.PromotePin.Rejects
// ---------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FBlueprintPromotePinRejectsTest,
	"UE.MCP.Blueprint.PromotePin.Rejects",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FBlueprintPromotePinRejectsTest::RunTest(const FString& Parameters)
{
	UBlueprint* Blueprint = BlueprintSearchFixture::CreateTestBlueprint(TEXT("BP_PromoteReject"));
	TestNotNull(TEXT("fixture blueprint created"), Blueprint);
	if (!Blueprint)
	{
		return true;
	}

	FMCPHandlerRegistry Registry;
	FBlueprintHandlers::RegisterHandlers(Registry);
	const FString BPPath = Blueprint->GetPathName();

	const FString PrintNodeId = BPromPlaceNode(this, Registry, BPPath, TEXT("CallFunction"),
		[&]()
		{
			TSharedPtr<FJsonObject> Params = MakeShared<FJsonObject>();
			Params->SetStringField(TEXT("functionName"), TEXT("PrintString"));
			Params->SetStringField(TEXT("className"), TEXT("/Script/Engine.KismetSystemLibrary"));
			return Params;
		}());
	TestFalse(TEXT("fixture PrintString placed"), PrintNodeId.IsEmpty());
	UEdGraphNode* PrintNode = BPromNodeByGuid(Blueprint, PrintNodeId);
	TestNotNull(TEXT("fixture PrintString node found"), PrintNode);

	// The container fixture: an int-array variable and a Get reading it, both
	// placed directly (see the file comment for why add_variable cannot).
	FEdGraphPinType ArrayType;
	ArrayType.PinCategory = UEdGraphSchema_K2::PC_Int;
	ArrayType.ContainerType = EPinContainerType::Array;
	TestTrue(TEXT("fixture array variable added"),
		FBlueprintEditorUtils::AddMemberVariable(Blueprint, TEXT("Nums"), ArrayType));

	UEdGraph* EventGraph = Blueprint->UbergraphPages.Num() > 0 ? Blueprint->UbergraphPages[0] : nullptr;
	TestNotNull(TEXT("fixture event graph"), EventGraph);
	if (!PrintNode || !EventGraph)
	{
		BlueprintSearchFixture::CleanupTestBlueprint(Blueprint);
		return true;
	}
	UK2Node_VariableGet* NumsGet = NewObject<UK2Node_VariableGet>(EventGraph);
	NumsGet->VariableReference.SetSelfMember(TEXT("Nums"));
	EventGraph->AddNode(NumsGet, false, false);
	NumsGet->CreateNewGuid();
	NumsGet->AllocateDefaultPins();
	NumsGet->PostPlacedNewNode();
	EventGraph->NotifyGraphChanged();
	const FString NumsGetId = NumsGet->NodeGuid.ToString();

	// Pin names are located by shape, not hardcoded: the exec input on the
	// PrintString call and the array output on the Get.
	FString ExecPinName;
	for (const UEdGraphPin* Candidate : PrintNode->Pins)
	{
		if (Candidate && Candidate->Direction == EGPD_Input
			&& Candidate->PinType.PinCategory == UEdGraphSchema_K2::PC_Exec)
		{
			ExecPinName = Candidate->PinName.ToString();
			break;
		}
	}
	FString ArrayPinName;
	for (const UEdGraphPin* Candidate : NumsGet->Pins)
	{
		if (Candidate && Candidate->Direction == EGPD_Output
			&& Candidate->PinType.ContainerType == EPinContainerType::Array)
		{
			ArrayPinName = Candidate->PinName.ToString();
			break;
		}
	}
	TestFalse(TEXT("fixture exec pin present"), ExecPinName.IsEmpty());
	TestFalse(TEXT("fixture array pin present"), ArrayPinName.IsEmpty());

	const int32 VarsBefore = Blueprint->NewVariables.Num();

	// Review focus: the exec pin is refused and no variable is added.
	{
		TSharedPtr<FJsonObject> Request = BPromRequest(TEXT("blueprintPath"), BPPath);
		Request->SetStringField(TEXT("graphName"), TEXT("EventGraph"));
		Request->SetStringField(TEXT("nodeId"), PrintNodeId);
		Request->SetStringField(TEXT("pinName"), ExecPinName);
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("promote_pin_to_variable"), Request);
		if (Result)
		{
			TestFalse(TEXT("exec pin promotion fails"), SuccessFlag(Result));
			FString Error;
			TestTrue(TEXT("exec refusal names the category"),
				Result->TryGetStringField(TEXT("error"), Error) && Error.Contains(TEXT("exec")));
		}
	}

	// Review focus: a container pin is refused and no variable is added.
	{
		TSharedPtr<FJsonObject> Request = BPromRequest(TEXT("blueprintPath"), BPPath);
		Request->SetStringField(TEXT("graphName"), TEXT("EventGraph"));
		Request->SetStringField(TEXT("nodeId"), NumsGetId);
		Request->SetStringField(TEXT("pinName"), ArrayPinName);
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("promote_pin_to_variable"), Request);
		if (Result)
		{
			TestFalse(TEXT("array pin promotion fails"), SuccessFlag(Result));
			FString Error;
			TestTrue(TEXT("container refusal names the container"),
				Result->TryGetStringField(TEXT("error"), Error) && Error.Contains(TEXT("ontainer")));
		}
	}

	TestEqual(TEXT("refused promotions add no variable"), Blueprint->NewVariables.Num(), VarsBefore);

	BlueprintSearchFixture::CleanupTestBlueprint(Blueprint);
	return true;
}

#endif
