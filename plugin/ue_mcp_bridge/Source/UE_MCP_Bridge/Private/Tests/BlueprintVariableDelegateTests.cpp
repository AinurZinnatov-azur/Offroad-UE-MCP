// Coverage for the blueprint variable-type and delegate-event actions
// (plan 2026-12-09 phase 3, task 7):
//
//   set_variable_type      - retype a member variable through the shared
//                            MakePinType grammar; the response and the stored
//                            FBPVariableDescription both report the new type,
//                            and a blueprint whose Get/Set nodes reference the
//                            variable still compiles without errors
//   add_event_for_delegate - create a custom event carrying the delegate's
//                            signature parameters and bind it to the node's
//                            delegate pin; a node without a delegate pin is a
//                            miss
//
// Both run against the in-memory fixture (BlueprintTestFixture.h). The
// AddDelegate node for AActor::OnDestroyed goes through the shipped add_node
// handler, the same authoring surface the live tier uses.

#if WITH_DEV_AUTOMATION_TESTS

#include "BlueprintTestFixture.h"
#include "HandlerRegistry.h"
#include "Handlers/BlueprintHandlers.h"
#include "Misc/AutomationTest.h"
#include "Engine/Blueprint.h"
#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphPin.h"
#include "EdGraphSchema_K2.h"
#include "K2Node_AddDelegate.h"
#include "K2Node_CustomEvent.h"
#include "K2Node_Event.h"
#include "Kismet2/CompilerResultsLog.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"

using MaterialTestActions::RunAction;
using MaterialTestActions::SuccessFlag;

namespace
{
	// Request carrying the Blueprint path. File-local and uniquely named: the
	// variable/delegate test TU owns BVarDelRequest and a second definition
	// would merge into one unity blob.
	TSharedPtr<FJsonObject> BVarDelRequest(const TCHAR* PathField, const FString& BPPath)
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(PathField, BPPath);
		return Request;
	}

	// Place a node through the shipped add_node handler; returns its guid
	// (empty on failure - the caller's TestTrue reports the placement miss).
	FString BVarDelPlaceNode(FAutomationTestBase* Test, FMCPHandlerRegistry& Registry,
		const FString& BPPath, const TCHAR* NodeClass, TSharedPtr<FJsonObject> NodeParams)
	{
		TSharedPtr<FJsonObject> Request = BVarDelRequest(TEXT("path"), BPPath);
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

	UEdGraphNode* BVarDelNodeByGuid(UBlueprint* Blueprint, const FString& NodeId)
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

	FString BVarDelString(const TSharedPtr<FJsonObject>& Obj, const TCHAR* Field)
	{
		FString Value;
		return Obj.IsValid() && Obj->TryGetStringField(Field, Value) ? Value : FString();
	}

	// Error count from a full blueprint compile, severity Error only - the
	// review-focus assertion is "compiles without errors", not "no warnings".
	int32 BVarDelCompileErrors(UBlueprint* Blueprint)
	{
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
		return ErrorCount;
	}
}

// ---------------------------------------------------------------------------
// UE.MCP.Blueprint.VariableDelegate.SetType
// ---------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FBlueprintVarDelSetTypeTest,
	"UE.MCP.Blueprint.VariableDelegate.SetType",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FBlueprintVarDelSetTypeTest::RunTest(const FString& Parameters)
{
	UBlueprint* Blueprint = BlueprintSearchFixture::CreateTestBlueprint(TEXT("BP_VarSetType"));
	TestNotNull(TEXT("fixture blueprint created"), Blueprint);
	if (!Blueprint)
	{
		return true;
	}

	FMCPHandlerRegistry Registry;
	FBlueprintHandlers::RegisterHandlers(Registry);
	const FString BPPath = Blueprint->GetPathName();

	// Fixture content via the shipped handlers: float variable Health with one
	// Get and one Set in EventGraph - exactly the "variable used by nodes"
	// case from the plan's review focus.
	{
		TSharedPtr<FJsonObject> Request = BVarDelRequest(TEXT("path"), BPPath);
		Request->SetStringField(TEXT("name"), TEXT("Health"));
		Request->SetStringField(TEXT("type"), TEXT("float"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("add_variable"), Request);
		TestTrue(TEXT("fixture add_variable succeeds"), Result.IsValid() && SuccessFlag(Result));
	}
	{
		TSharedPtr<FJsonObject> NodeParams = MakeShared<FJsonObject>();
		NodeParams->SetStringField(TEXT("variableName"), TEXT("Health"));
		TestTrue(TEXT("fixture GetVar placed"),
			!BVarDelPlaceNode(this, Registry, BPPath, TEXT("GetVar"), NodeParams).IsEmpty());
	}
	{
		TSharedPtr<FJsonObject> NodeParams = MakeShared<FJsonObject>();
		NodeParams->SetStringField(TEXT("variableName"), TEXT("Health"));
		TestTrue(TEXT("fixture SetVar placed"),
			!BVarDelPlaceNode(this, Registry, BPPath, TEXT("SetVar"), NodeParams).IsEmpty());
	}

	// float -> int: the response reports the re-read type and the stored
	// FBPVariableDescription carries PC_Int.
	{
		TSharedPtr<FJsonObject> Request = BVarDelRequest(TEXT("blueprintPath"), BPPath);
		Request->SetStringField(TEXT("variableName"), TEXT("Health"));
		Request->SetStringField(TEXT("type"), TEXT("int"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("set_variable_type"), Request);
		if (Result)
		{
			TestTrue(TEXT("set_variable_type succeeds"), SuccessFlag(Result));
			TestEqual(TEXT("response name"), BVarDelString(Result, TEXT("name")), FString(TEXT("Health")));
			TestEqual(TEXT("response type is re-read as int"),
				BVarDelString(Result, TEXT("type")), FString(TEXT("int")));

			bool bStoredInt = false;
			for (const FBPVariableDescription& Var : Blueprint->NewVariables)
			{
				if (Var.VarName == FName(TEXT("Health")))
				{
					bStoredInt = Var.VarType.PinCategory == UEdGraphSchema_K2::PC_Int;
				}
			}
			TestTrue(TEXT("NewVariables stores Health as PC_Int"), bStoredInt);

			// Review focus: the Get/Set nodes referencing the variable survive
			// the retyping and the blueprint compiles without errors.
			TestEqual(TEXT("blueprint compiles without errors"), BVarDelCompileErrors(Blueprint), 0);
		}
	}

	// Unknown type: refused, and the stored type is untouched.
	{
		TSharedPtr<FJsonObject> Request = BVarDelRequest(TEXT("blueprintPath"), BPPath);
		Request->SetStringField(TEXT("variableName"), TEXT("Health"));
		Request->SetStringField(TEXT("type"), TEXT("bogusType"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("set_variable_type"), Request);
		if (Result)
		{
			TestFalse(TEXT("unknown type fails"), SuccessFlag(Result));
			FString Error;
			TestTrue(TEXT("unknown type error names the type"),
				Result->TryGetStringField(TEXT("error"), Error) && Error.Contains(TEXT("bogusType")));
		}
		bool bStillInt = false;
		for (const FBPVariableDescription& Var : Blueprint->NewVariables)
		{
			if (Var.VarName == FName(TEXT("Health")))
			{
				bStillInt = Var.VarType.PinCategory == UEdGraphSchema_K2::PC_Int;
			}
		}
		TestTrue(TEXT("failed retype leaves the variable int"), bStillInt);
	}

	// Unknown variable: a miss naming what was searched and listing the
	// available variables (Global Constraints).
	{
		TSharedPtr<FJsonObject> Request = BVarDelRequest(TEXT("blueprintPath"), BPPath);
		Request->SetStringField(TEXT("variableName"), TEXT("NotAVariable"));
		Request->SetStringField(TEXT("type"), TEXT("string"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("set_variable_type"), Request);
		if (Result)
		{
			TestFalse(TEXT("unknown variable fails"), SuccessFlag(Result));
			FString Error;
			TestTrue(TEXT("unknown variable error lists Health"),
				Result->TryGetStringField(TEXT("error"), Error) && Error.Contains(TEXT("Health")));
		}
	}

	BlueprintSearchFixture::CleanupTestBlueprint(Blueprint);
	return true;
}

// ---------------------------------------------------------------------------
// UE.MCP.Blueprint.VariableDelegate.Event
// ---------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FBlueprintVarDelEventTest,
	"UE.MCP.Blueprint.VariableDelegate.Event",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FBlueprintVarDelEventTest::RunTest(const FString& Parameters)
{
	UBlueprint* Blueprint = BlueprintSearchFixture::CreateTestBlueprint(TEXT("BP_VarDelegate"));
	TestNotNull(TEXT("fixture blueprint created"), Blueprint);
	if (!Blueprint)
	{
		return true;
	}

	FMCPHandlerRegistry Registry;
	FBlueprintHandlers::RegisterHandlers(Registry);
	const FString BPPath = Blueprint->GetPathName();

	// AddDelegate node bound to AActor::OnDestroyed through the shipped
	// add_node handler; its "Delegate" input pin is the event's target.
	const FString DelegateNodeId = BVarDelPlaceNode(this, Registry, BPPath, TEXT("K2Node_AddDelegate"),
		[&]()
		{
			TSharedPtr<FJsonObject> Params = MakeShared<FJsonObject>();
			Params->SetStringField(TEXT("delegateName"), TEXT("OnDestroyed"));
			Params->SetStringField(TEXT("ownerClass"), TEXT("/Script/Engine.Actor"));
			return Params;
		}());
	TestFalse(TEXT("fixture AddDelegate placed"), DelegateNodeId.IsEmpty());
	UEdGraphNode* DelegateNode = BVarDelNodeByGuid(Blueprint, DelegateNodeId);
	TestNotNull(TEXT("fixture AddDelegate node found"), DelegateNode);
	if (!DelegateNode)
	{
		BlueprintSearchFixture::CleanupTestBlueprint(Blueprint);
		return true;
	}

	// The event is created, carries the signature parameters, and is bound to
	// the delegate pin (plan Step 1).
	{
		TSharedPtr<FJsonObject> Request = BVarDelRequest(TEXT("blueprintPath"), BPPath);
		Request->SetStringField(TEXT("graphName"), TEXT("EventGraph"));
		Request->SetStringField(TEXT("nodeId"), DelegateNodeId);
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("add_event_for_delegate"), Request);
		if (Result)
		{
			TestTrue(TEXT("add_event_for_delegate succeeds"), SuccessFlag(Result));

			FString EventNodeId;
			TestTrue(TEXT("response carries eventNodeId"),
				Result->TryGetStringField(TEXT("eventNodeId"), EventNodeId) && !EventNodeId.IsEmpty());
			const FString EventName = BVarDelString(Result, TEXT("eventName"));
			TestFalse(TEXT("response carries a non-empty eventName"), EventName.IsEmpty());
			bool bConnected = false;
			TestTrue(TEXT("response reports connected"),
				Result->TryGetBoolField(TEXT("connected"), bConnected) && bConnected);

			// The created node is a CustomEvent stored under the reported
			// name, carrying the signature's parameter.
			UEdGraphNode* EventNode = BVarDelNodeByGuid(Blueprint, EventNodeId);
			UK2Node_CustomEvent* CustomEvent = Cast<UK2Node_CustomEvent>(EventNode);
			TestNotNull(TEXT("created node is a UK2Node_CustomEvent"), CustomEvent);
			if (CustomEvent)
			{
				TestEqual(TEXT("event stores the reported function name"),
					CustomEvent->CustomFunctionName.ToString(), EventName);
				bool bHasDestroyedActor = false;
				for (const UEdGraphPin* Pin : CustomEvent->Pins)
				{
					if (Pin && Pin->Direction == EGPD_Output
						&& Pin->PinType.PinCategory != UEdGraphSchema_K2::PC_Exec
						&& Pin->PinType.PinCategory != UEdGraphSchema_K2::PC_Delegate
						&& Pin->PinName.ToString() == TEXT("DestroyedActor"))
					{
						bHasDestroyedActor = true;
					}
				}
				TestTrue(TEXT("event carries the DestroyedActor parameter"), bHasDestroyedActor);
			}

			// The AddDelegate node's delegate pin is wired to the event's
			// delegate output.
			if (UK2Node_AddDelegate* AddDelegateNode = Cast<UK2Node_AddDelegate>(DelegateNode))
			{
				if (UEdGraphPin* DelegatePin = AddDelegateNode->GetDelegatePin())
				{
					bool bLinkedToEvent = false;
					for (const UEdGraphPin* Link : DelegatePin->LinkedTo)
					{
						bLinkedToEvent |= Link && Link->GetOwningNode() == EventNode;
					}
					TestTrue(TEXT("delegate pin is linked to the new event"), bLinkedToEvent);
				}
				else
				{
					AddError(TEXT("fixture AddDelegate has no delegate pin"));
				}
			}

			// The bound event/add-delegate pair compiles without errors.
			TestEqual(TEXT("blueprint compiles without errors"), BVarDelCompileErrors(Blueprint), 0);
		}
	}

	// A node without a delegate pin: without pinName the action cannot know
	// which pin to bind, so it refuses; with pinName it refuses the
	// non-delegate pin (plan Step 1: "node without a delegate pin -> error").
	{
		const FString PrintNodeId = BVarDelPlaceNode(this, Registry, BPPath, TEXT("CallFunction"),
			[&]()
			{
				TSharedPtr<FJsonObject> Params = MakeShared<FJsonObject>();
				Params->SetStringField(TEXT("functionName"), TEXT("PrintString"));
				Params->SetStringField(TEXT("className"), TEXT("/Script/Engine.KismetSystemLibrary"));
				return Params;
			}());
		TestFalse(TEXT("fixture PrintString placed"), PrintNodeId.IsEmpty());
		if (!PrintNodeId.IsEmpty())
		{
			TSharedPtr<FJsonObject> Request = BVarDelRequest(TEXT("blueprintPath"), BPPath);
			Request->SetStringField(TEXT("graphName"), TEXT("EventGraph"));
			Request->SetStringField(TEXT("nodeId"), PrintNodeId);
			const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("add_event_for_delegate"), Request);
			if (Result)
			{
				TestFalse(TEXT("no delegate pin fails"), SuccessFlag(Result));
				FString Error;
				// The refusal names what was searched and lists the available
				// input pins (Global Constraints miss contract).
				TestTrue(TEXT("refusal says the node is not a delegate node"),
					Result->TryGetStringField(TEXT("error"), Error) && Error.Contains(TEXT("not a delegate node")));
				TestTrue(TEXT("refusal lists the input pins"),
					Error.Contains(TEXT("Input pins")));
			}
		}
		{
			TSharedPtr<FJsonObject> Request = BVarDelRequest(TEXT("blueprintPath"), BPPath);
			Request->SetStringField(TEXT("graphName"), TEXT("EventGraph"));
			Request->SetStringField(TEXT("nodeId"), PrintNodeId);
			Request->SetStringField(TEXT("pinName"), TEXT("InString"));
			const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("add_event_for_delegate"), Request);
			if (Result)
			{
				TestFalse(TEXT("non-delegate pin fails"), SuccessFlag(Result));
				FString Error;
				TestTrue(TEXT("refusal says the pin is not a delegate"),
					Result->TryGetStringField(TEXT("error"), Error) && Error.Contains(TEXT("delegate")));
			}
		}
	}

	// Missing node id: a miss that names what was searched.
	{
		TSharedPtr<FJsonObject> Request = BVarDelRequest(TEXT("blueprintPath"), BPPath);
		Request->SetStringField(TEXT("graphName"), TEXT("EventGraph"));
		Request->SetStringField(TEXT("nodeId"), TEXT("00000000-0000-0000-0000-000000000000"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("add_event_for_delegate"), Request);
		if (Result)
		{
			TestFalse(TEXT("missing node fails"), SuccessFlag(Result));
		}
	}

	BlueprintSearchFixture::CleanupTestBlueprint(Blueprint);
	return true;
}

#endif
