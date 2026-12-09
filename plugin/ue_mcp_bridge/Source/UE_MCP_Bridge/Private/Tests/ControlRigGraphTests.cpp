// Coverage for the Control Rig graph and hierarchy handlers (phase 2, task 8
// of the Monolith port plan). The rig is an in-memory UControlRigBlueprint
// under /Game/__UEMCPTest/, built the way the engine's own constructor does
// it: NewObject runs UControlRigBlueprint's constructor, which creates the
// Hierarchy subobject and, because the class is the blueprint class itself,
// the RigVM client with its default "RigVMModel" graph. Nothing is saved and
// cleanup marks the package garbage with the dirty flag cleared (Global
// Constraints). Helper names here are unique across the test suite: the
// module builds as a unity build and anonymous namespaces merge.

#if WITH_DEV_AUTOMATION_TESTS

#include "HandlerRegistry.h"
#include "Handlers/AnimationHandlers.h"
#include "Tests/SequencerTestFixture.h"
#include "Misc/AutomationTest.h"

#include "AssetRegistry/AssetRegistryModule.h"
#include "ControlRigBlueprint.h"
#include "UObject/Package.h"

namespace
{
	// Run a handler and unwrap the object response, or nullptr when the
	// response is missing or not an object.
	TSharedPtr<FJsonObject> RunControlRigGraphHandler(
		FMCPHandlerRegistry& Registry, const TCHAR* Method, const TSharedPtr<FJsonObject>& Request)
	{
		const TSharedPtr<FJsonValue> Response = Registry.ExecuteHandler(Method, Request);
		if (Response.IsValid() && Response->Type == EJson::Object)
		{
			return Response->AsObject();
		}
		return nullptr;
	}

	TSharedPtr<FJsonObject> MakeControlRigRequest(const FString& AssetPath)
	{
		auto Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("assetPath"), AssetPath);
		return Request;
	}

	/** An empty Control Rig in memory at /Game/__UEMCPTest/<Name>: no bones,
	 *  no controls, an empty but editable RigVM graph. The caller owns
	 *  cleanup: pass it to CleanupTestObjects. */
	UControlRigBlueprint* CreateTestControlRig(const FString& Name)
	{
		const FString PackagePath = FString::Printf(TEXT("/Game/__UEMCPTest/%s"), *Name);
		UPackage* Package = CreatePackage(*PackagePath);
		if (!Package)
		{
			return nullptr;
		}
		UControlRigBlueprint* Rig = NewObject<UControlRigBlueprint>(
			Package, UControlRigBlueprint::StaticClass(), *Name, RF_Public | RF_Standalone);
		if (!Rig)
		{
			return nullptr;
		}
		FAssetRegistryModule::AssetCreated(Rig);
		return Rig;
	}

	/** The 'success' flag of a handler response. */
	bool ControlRigResponseSucceeded(const TSharedPtr<FJsonObject>& Response)
	{
		if (!Response.IsValid())
		{
			return false;
		}
		bool bSuccess = false;
		Response->TryGetBoolField(TEXT("success"), bSuccess);
		return bSuccess;
	}
}

// The plan's step-1 test. An in-memory Control Rig is created; when that is
// possible the graph is edited end to end (add a RigUnit_SetTransform node,
// see it in get_control_rig_graph, set a pin default and read it back, remove
// the node). When it is not, only the error paths are checked and the graph
// editing is left to task 9's live check, as the plan allows.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FControlRigGraphTest,
	"UE.MCP.Animation.ControlRigGraph",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FControlRigGraphTest::RunTest(const FString& Parameters)
{
	UControlRigBlueprint* Rig = CreateTestControlRig(TEXT("ControlRig_Graph"));
	const bool bRigCreated = Rig != nullptr;
	TestNotNull(TEXT("in-memory Control Rig blueprint created"), Rig);
	if (!Rig)
	{
		// The plan's fallback: the error paths still have to hold.
		FMCPHandlerRegistry ErrorRegistry;
		FAnimationHandlers::RegisterHandlers(ErrorRegistry);
		const TSharedPtr<FJsonObject> Missing = RunControlRigGraphHandler(
			ErrorRegistry, TEXT("get_control_rig_info"), MakeControlRigRequest(TEXT("/Game/__UEMCPTest/NoSuchRig")));
		TestTrue(TEXT("get_control_rig_info on a missing asset returns an object"), Missing.IsValid());
		TestFalse(TEXT("get_control_rig_info on a missing asset fails"), ControlRigResponseSucceeded(Missing));
		return true;
	}

	const FString RigPath = Rig->GetPathName();

	FMCPHandlerRegistry Registry;
	FAnimationHandlers::RegisterHandlers(Registry);

	// Error paths first, while the graph is still empty.
	{
		auto Missing = MakeControlRigRequest(TEXT("/Game/__UEMCPTest/NoSuchRig"));
		const TSharedPtr<FJsonObject> Info = RunControlRigGraphHandler(
			Registry, TEXT("get_control_rig_info"), Missing);
		TestTrue(TEXT("get_control_rig_info on a missing asset returns an object"), Info.IsValid());
		TestFalse(TEXT("get_control_rig_info on a missing asset fails"), ControlRigResponseSucceeded(Info));

		const TSharedPtr<FJsonObject> Variables = RunControlRigGraphHandler(
			Registry, TEXT("get_control_rig_variables"), Missing);
		TestFalse(TEXT("get_control_rig_variables on a missing asset fails"), ControlRigResponseSucceeded(Variables));

		auto NoNode = MakeControlRigRequest(RigPath);
		NoNode->SetStringField(TEXT("nodeName"), TEXT("NoSuchNode"));
		const TSharedPtr<FJsonObject> GraphMissingNode = RunControlRigGraphHandler(
			Registry, TEXT("get_control_rig_graph"), NoNode);
		TestFalse(TEXT("get_control_rig_graph with an unknown nodeName fails"),
			ControlRigResponseSucceeded(GraphMissingNode));
	}

	// An empty rig: the hierarchy answers with no elements and zero counts.
	{
		const TSharedPtr<FJsonObject> Info = RunControlRigGraphHandler(
			Registry, TEXT("get_control_rig_info"), MakeControlRigRequest(RigPath));
		TestTrue(TEXT("get_control_rig_info succeeds"), ControlRigResponseSucceeded(Info));
		if (Info.IsValid())
		{
			double TotalMatched = -1;
			Info->TryGetNumberField(TEXT("totalMatched"), TotalMatched);
			TestEqual(TEXT("an empty rig has no hierarchy elements"), static_cast<int32>(TotalMatched), 0);
		}

		const TSharedPtr<FJsonObject> Variables = RunControlRigGraphHandler(
			Registry, TEXT("get_control_rig_variables"), MakeControlRigRequest(RigPath));
		TestTrue(TEXT("get_control_rig_variables succeeds"), ControlRigResponseSucceeded(Variables));
		if (Variables.IsValid())
		{
			double AnimatableCount = -1;
			Variables->TryGetNumberField(TEXT("animatableControlCount"), AnimatableCount);
			TestEqual(TEXT("an empty rig has no animatable controls"), static_cast<int32>(AnimatableCount), 0);
		}
	}

	// The graph starts empty.
	{
		const TSharedPtr<FJsonObject> Graph = RunControlRigGraphHandler(
			Registry, TEXT("get_control_rig_graph"), MakeControlRigRequest(RigPath));
		TestTrue(TEXT("get_control_rig_graph succeeds"), ControlRigResponseSucceeded(Graph));
		if (Graph.IsValid())
		{
			FString GraphName;
			Graph->TryGetStringField(TEXT("graphName"), GraphName);
			TestEqual(TEXT("the default graph is the rig's RigVMModel"), GraphName, FString(TEXT("RigVMModel")));

			double NodeCount = -1;
			Graph->TryGetNumberField(TEXT("nodeCount"), NodeCount);
			TestEqual(TEXT("a new rig has no nodes"), static_cast<int32>(NodeCount), 0);
		}
	}

	// add_control_rig_node: a RigUnit_SetTransform unit node.
	auto AddRequest = MakeControlRigRequest(RigPath);
	AddRequest->SetStringField(TEXT("structPath"), TEXT("/Script/ControlRig.RigUnit_SetTransform"));
	AddRequest->SetStringField(TEXT("nodeName"), TEXT("TestSetTransform"));
	AddRequest->SetNumberField(TEXT("positionX"), 100.0);
	AddRequest->SetNumberField(TEXT("positionY"), -50.0);
	const TSharedPtr<FJsonObject> Added = RunControlRigGraphHandler(
		Registry, TEXT("add_control_rig_node"), AddRequest);
	TestTrue(TEXT("add_control_rig_node succeeds"), ControlRigResponseSucceeded(Added));

	FString AddedNodeName;
	if (Added.IsValid())
	{
		Added->TryGetStringField(TEXT("nodeName"), AddedNodeName);
		TestEqual(TEXT("the node keeps the requested name"), AddedNodeName, FString(TEXT("TestSetTransform")));

		const TArray<TSharedPtr<FJsonValue>>* Pins = nullptr;
		if (Added->TryGetArrayField(TEXT("pins"), Pins) && Pins)
		{
			// RigUnit_SetTransform carries Item, Space, bInitial, Value,
			// Weight and bPropagateToChildren.
			TestTrue(TEXT("the new node has pins"), Pins->Num() > 0);
		}
	}

	// get_control_rig_graph sees the node, and reports its pins.
	{
		auto Request = MakeControlRigRequest(RigPath);
		const TSharedPtr<FJsonObject> Graph = RunControlRigGraphHandler(
			Registry, TEXT("get_control_rig_graph"), Request);
		TestTrue(TEXT("get_control_rig_graph after the add succeeds"), ControlRigResponseSucceeded(Graph));
		if (Graph.IsValid())
		{
			double NodeCount = -1;
			Graph->TryGetNumberField(TEXT("nodeCount"), NodeCount);
			TestEqual(TEXT("the graph now has one node"), static_cast<int32>(NodeCount), 1);

			const TArray<TSharedPtr<FJsonValue>>* Nodes = nullptr;
			bool bFoundNode = false;
			if (Graph->TryGetArrayField(TEXT("nodes"), Nodes) && Nodes)
			{
				for (const TSharedPtr<FJsonValue>& Item : *Nodes)
				{
					const TSharedPtr<FJsonObject>* Entry = nullptr;
					if (!Item->TryGetObject(Entry) || !Entry->IsValid())
					{
						continue;
					}
					FString Name, Type;
					double PinCount = -1;
					(*Entry)->TryGetStringField(TEXT("name"), Name);
					(*Entry)->TryGetStringField(TEXT("type"), Type);
					(*Entry)->TryGetNumberField(TEXT("pinCount"), PinCount);
					if (Name == TEXT("TestSetTransform"))
					{
						bFoundNode = true;
						// A unit node is named after its script struct.
						TestEqual(TEXT("the node type is its script struct"), Type, FString(TEXT("RigUnit_SetTransform")));
						TestTrue(TEXT("the node reports its pin count"), PinCount > 0);
					}
				}
			}
			TestTrue(TEXT("get_control_rig_graph lists the new node"), bFoundNode);
		}

		auto PinsRequest = MakeControlRigRequest(RigPath);
		PinsRequest->SetStringField(TEXT("nodeName"), TEXT("TestSetTransform"));
		const TSharedPtr<FJsonObject> WithPins = RunControlRigGraphHandler(
			Registry, TEXT("get_control_rig_graph"), PinsRequest);
		TestTrue(TEXT("get_control_rig_graph with a nodeName succeeds"), ControlRigResponseSucceeded(WithPins));
		if (WithPins.IsValid())
		{
			const TArray<TSharedPtr<FJsonValue>>* Pins = nullptr;
			bool bFoundWeight = false;
			if (WithPins->TryGetArrayField(TEXT("pins"), Pins) && Pins)
			{
				for (const TSharedPtr<FJsonValue>& Item : *Pins)
				{
					const TSharedPtr<FJsonObject>* Entry = nullptr;
					if (!Item->TryGetObject(Entry) || !Entry->IsValid())
					{
						continue;
					}
					FString Name, Direction, CPPType, PinPath;
					const TArray<TSharedPtr<FJsonValue>>* LinkedTo = nullptr;
					(*Entry)->TryGetStringField(TEXT("name"), Name);
					(*Entry)->TryGetStringField(TEXT("direction"), Direction);
					(*Entry)->TryGetStringField(TEXT("cppType"), CPPType);
					(*Entry)->TryGetStringField(TEXT("pinPath"), PinPath);
					(*Entry)->TryGetArrayField(TEXT("linkedTo"), LinkedTo);
					if (Name == TEXT("Weight"))
					{
						bFoundWeight = true;
						TestEqual(TEXT("Weight is an input pin"), Direction, FString(TEXT("Input")));
						TestEqual(TEXT("Weight is a float"), CPPType, FString(TEXT("float")));
						TestEqual(TEXT("the pin path is node.pin"), PinPath, FString(TEXT("TestSetTransform.Weight")));
						TestTrue(TEXT("an unlinked pin reports no connections"), !LinkedTo || LinkedTo->Num() == 0);
					}
				}
			}
			TestTrue(TEXT("the node's pins carry Weight"), bFoundWeight);
		}
	}

	// set_control_rig_pin_default: the value reads back.
	{
		auto Request = MakeControlRigRequest(RigPath);
		Request->SetStringField(TEXT("pinPath"), TEXT("TestSetTransform.Weight"));
		Request->SetNumberField(TEXT("value"), 0.5);
		const TSharedPtr<FJsonObject> Set = RunControlRigGraphHandler(
			Registry, TEXT("set_control_rig_pin_default"), Request);
		TestTrue(TEXT("set_control_rig_pin_default succeeds"), ControlRigResponseSucceeded(Set));

		FString NewValue;
		if (Set.IsValid())
		{
			Set->TryGetStringField(TEXT("newValue"), NewValue);
		}
		// The pin default is stored as text; the exact formatting is the
		// engine's, so only the value itself is asserted.
		TestTrue(TEXT("the new pin default carries the written value"), NewValue.Contains(TEXT("0.5")));

		auto ReadBack = MakeControlRigRequest(RigPath);
		ReadBack->SetStringField(TEXT("nodeName"), TEXT("TestSetTransform"));
		const TSharedPtr<FJsonObject> Pins = RunControlRigGraphHandler(
			Registry, TEXT("get_control_rig_graph"), ReadBack);
		bool bReadBackValue = false;
		if (Pins.IsValid())
		{
			const TArray<TSharedPtr<FJsonValue>>* PinList = nullptr;
			if (Pins->TryGetArrayField(TEXT("pins"), PinList) && PinList)
			{
				for (const TSharedPtr<FJsonValue>& Item : *PinList)
				{
					const TSharedPtr<FJsonObject>* Entry = nullptr;
					if (!Item->TryGetObject(Entry) || !Entry->IsValid())
					{
						continue;
					}
					FString Name, Default;
					(*Entry)->TryGetStringField(TEXT("name"), Name);
					(*Entry)->TryGetStringField(TEXT("default"), Default);
					if (Name == TEXT("Weight") && Default.Contains(TEXT("0.5")))
					{
						bReadBackValue = true;
					}
				}
			}
		}
		TestTrue(TEXT("get_control_rig_graph reads the pin default back"), bReadBackValue);
	}

	// A missing pin is an error, not a silent no-op.
	{
		auto Request = MakeControlRigRequest(RigPath);
		Request->SetStringField(TEXT("pinPath"), TEXT("TestSetTransform.NoSuchPin"));
		Request->SetNumberField(TEXT("value"), 1.0);
		const TSharedPtr<FJsonObject> Set = RunControlRigGraphHandler(
			Registry, TEXT("set_control_rig_pin_default"), Request);
		TestFalse(TEXT("set_control_rig_pin_default on a missing pin fails"), ControlRigResponseSucceeded(Set));
	}

	// remove_control_rig_node: the node is gone.
	{
		auto Request = MakeControlRigRequest(RigPath);
		Request->SetStringField(TEXT("nodeName"), TEXT("TestSetTransform"));
		const TSharedPtr<FJsonObject> Removed = RunControlRigGraphHandler(
			Registry, TEXT("remove_control_rig_node"), Request);
		TestTrue(TEXT("remove_control_rig_node succeeds"), ControlRigResponseSucceeded(Removed));
		if (Removed.IsValid())
		{
			bool bNodeExists = true;
			Removed->TryGetBoolField(TEXT("nodeExists"), bNodeExists);
			TestFalse(TEXT("the removed node is gone"), bNodeExists);

			double NodeCount = -1;
			Removed->TryGetNumberField(TEXT("nodeCount"), NodeCount);
			TestEqual(TEXT("the graph is empty again"), static_cast<int32>(NodeCount), 0);
		}

		auto RequestAgain = MakeControlRigRequest(RigPath);
		RequestAgain->SetStringField(TEXT("nodeName"), TEXT("TestSetTransform"));
		const TSharedPtr<FJsonObject> RemoveAgain = RunControlRigGraphHandler(
			Registry, TEXT("remove_control_rig_node"), RequestAgain);
		TestFalse(TEXT("removing a node that is gone fails"), ControlRigResponseSucceeded(RemoveAgain));
	}

	UEMCPTest::CleanupTestObjects({ Rig });
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS