// Coverage for the Control Rig graph and hierarchy handlers. The rig is built
// by the engine's own factory (UControlRigBlueprintFactory::
// CreateNewControlRigAsset, ControlRigEditor), which creates the package in
// memory and marks it dirty without saving; the cleanup marks the package
// garbage (Global Constraints). One animatable control goes into the hierarchy
// through URigHierarchyController so the hierarchy reads have something to
// report, and the graph is edited end to end: a node added with a pin default,
// its pins read back, two pins linked and unlinked both by pin pair and by
// pin, the nodes removed, and the error paths answered before the engine ever
// sees a bad request. Helper names here are unique across the test suite: the
// module builds as a unity build and anonymous namespaces merge.

#if WITH_DEV_AUTOMATION_TESTS

#include "HandlerRegistry.h"
#include "Handlers/AnimationHandlers.h"
#include "Tests/SequencerTestFixture.h"
#include "Misc/AutomationTest.h"

#include "ControlRigBlueprint.h"
#include "ControlRigBlueprintFactory.h"
#include "Rigs/RigHierarchyController.h"
#include "Rigs/RigHierarchyElements.h"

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

	TSharedPtr<FJsonObject> MakeControlRigGraphRequest(const FString& AssetPath)
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("assetPath"), AssetPath);
		return Request;
	}

	// The 'success' flag of a handler response; false when there is none.
	bool ControlRigGraphSucceeded(const TSharedPtr<FJsonObject>& Response)
	{
		if (!Response.IsValid())
		{
			return false;
		}
		bool bSuccess = false;
		Response->TryGetBoolField(TEXT("success"), bSuccess);
		return bSuccess;
	}

	// The entry of a {name, ...} list whose name matches, or nullptr.
	const TSharedPtr<FJsonObject>* FindControlRigGraphListEntry(
		const TSharedPtr<FJsonObject>& Response, const TCHAR* ListField, const FString& Name)
	{
		const TArray<TSharedPtr<FJsonValue>>* List = nullptr;
		if (!Response->TryGetArrayField(ListField, List))
		{
			return nullptr;
		}
		for (const TSharedPtr<FJsonValue>& Item : *List)
		{
			const TSharedPtr<FJsonObject>* Entry = nullptr;
			if (!Item->TryGetObject(Entry) || !Entry->IsValid())
			{
				continue;
			}
			FString EntryName;
			if ((*Entry)->TryGetStringField(TEXT("name"), EntryName) && EntryName == Name)
			{
				return Entry;
			}
		}
		return nullptr;
	}

	// The {name, direction, cppType, default, linkedTo[]} pin of a pins
	// array whose name matches, or nullptr.
	const TSharedPtr<FJsonObject>* FindControlRigGraphPin(
		const TSharedPtr<FJsonObject>& Response, const FString& PinName)
	{
		return FindControlRigGraphListEntry(Response, TEXT("pins"), PinName);
	}

	// A string field parsed as a float, for comparing pin defaults without
	// depending on the engine's formatting.
	bool ControlRigGraphParseDefault(const TSharedPtr<FJsonObject>& Pin, double& Out)
	{
		FString Text;
		if (!Pin->TryGetStringField(TEXT("default"), Text))
		{
			return false;
		}
		Out = FCString::Atod(*Text);
		return true;
	}

	// A string-array field as a comma-joined string, for substring checks.
	FString ControlRigGraphJoinedList(const TSharedPtr<FJsonObject>& Response, const TCHAR* Field)
	{
		const TArray<TSharedPtr<FJsonValue>>* List = nullptr;
		FString Joined;
		if (Response->TryGetArrayField(Field, List) && List)
		{
			for (const TSharedPtr<FJsonValue>& Item : *List)
			{
				FString Path;
				if (Item->TryGetString(Path))
				{
					if (!Joined.IsEmpty())
					{
						Joined += TEXT(",");
					}
					Joined += Path;
				}
			}
		}
		return Joined;
	}
}

// On an in-memory Control Rig blueprint the handlers read an empty hierarchy
// and an empty graph, then report a control added through the hierarchy
// controller, add a RigUnit_SetTransform node with a pin default, report it
// and its pins, set and re-read a pin default, link and unlink two pins,
// remove the nodes, and answer errors for a missing asset, a missing node, a
// missing struct and a missing pin.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FControlRigGraphTest,
	"UE.MCP.Animation.ControlRigGraph",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FControlRigGraphTest::RunTest(const FString& Parameters)
{
	UControlRigBlueprint* CRB = UControlRigBlueprintFactory::CreateNewControlRigAsset(
		TEXT("/Game/__UEMCPTest/CRGraph_T8"), /*bModularRig=*/false);
	TestNotNull(TEXT("in-memory Control Rig blueprint created"), CRB);
	if (!CRB)
	{
		AddWarning(TEXT("Control Rig blueprint could not be created; graph checks skipped"));
		return true;
	}
	const FString CRBPath = CRB->GetPathName();

	FMCPHandlerRegistry Registry;
	FAnimationHandlers::RegisterHandlers(Registry);

	// A freshly created rig: an empty hierarchy and an empty default graph.
	{
		const TSharedPtr<FJsonObject> Info = RunControlRigGraphHandler(
			Registry, TEXT("get_control_rig_info"), MakeControlRigGraphRequest(CRBPath));
		TestTrue(TEXT("get_control_rig_info succeeds on a fresh rig"), ControlRigGraphSucceeded(Info));
		double TotalMatched = -1;
		if (Info.IsValid())
		{
			Info->TryGetNumberField(TEXT("totalMatched"), TotalMatched);
		}
		TestEqual(TEXT("a fresh rig has no hierarchy elements"), static_cast<int32>(TotalMatched), 0);

		const TSharedPtr<FJsonObject> Variables = RunControlRigGraphHandler(
			Registry, TEXT("get_control_rig_variables"), MakeControlRigGraphRequest(CRBPath));
		TestTrue(TEXT("get_control_rig_variables succeeds on a fresh rig"), ControlRigGraphSucceeded(Variables));
		double AnimatableCount = -1;
		if (Variables.IsValid())
		{
			Variables->TryGetNumberField(TEXT("animatableControlCount"), AnimatableCount);
		}
		TestEqual(TEXT("a fresh rig has no animatable controls"), static_cast<int32>(AnimatableCount), 0);

		const TSharedPtr<FJsonObject> Graph = RunControlRigGraphHandler(
			Registry, TEXT("get_control_rig_graph"), MakeControlRigGraphRequest(CRBPath));
		TestTrue(TEXT("get_control_rig_graph succeeds on a fresh rig"), ControlRigGraphSucceeded(Graph));
		if (Graph.IsValid())
		{
			FString GraphName;
			Graph->TryGetStringField(TEXT("graphName"), GraphName);
			TestFalse(TEXT("the response carries a graph name"), GraphName.IsEmpty());

			double NodeCount = -1;
			Graph->TryGetNumberField(TEXT("nodeCount"), NodeCount);
			TestEqual(TEXT("a fresh rig has no nodes"), static_cast<int32>(NodeCount), 0);
		}
	}

	// One animatable control in the hierarchy, through the engine's own
	// controller, so the hierarchy reads have something to report.
	{
		URigHierarchyController* HierarchyController = CRB->GetHierarchyController();
		TestNotNull(TEXT("hierarchy controller exists"), HierarchyController);
		if (HierarchyController)
		{
			FRigControlSettings Settings;
			Settings.ControlType = ERigControlType::Float;
			Settings.AnimationType = ERigControlAnimationType::AnimationControl;
			Settings.DisplayName = FName(TEXT("TestControl"));
			const FRigElementKey ControlKey = HierarchyController->AddControl(
				FName(TEXT("TestControl")),
				FRigElementKey(),
				Settings,
				Settings.GetIdentityValue(),
				FTransform::Identity,
				FTransform::Identity,
				/*bSetupUndo=*/false,
				/*bPrintPythonCommand=*/false);
			TestTrue(TEXT("test control added to the hierarchy"), ControlKey.IsValid());
		}
	}

	// get_control_rig_info: the hierarchy lists the test control with its
	// type and the pagination fields.
	{
		const TSharedPtr<FJsonObject> Info = RunControlRigGraphHandler(
			Registry, TEXT("get_control_rig_info"), MakeControlRigGraphRequest(CRBPath));
		TestTrue(TEXT("get_control_rig_info returns an object"), Info.IsValid());
		if (Info.IsValid())
		{
			TestTrue(TEXT("get_control_rig_info succeeds"), ControlRigGraphSucceeded(Info));
			double TotalMatched = -1;
			Info->TryGetNumberField(TEXT("totalMatched"), TotalMatched);
			TestTrue(TEXT("the hierarchy reports at least the test control"), TotalMatched >= 1.0);
			const TSharedPtr<FJsonObject>* Control =
				FindControlRigGraphListEntry(Info, TEXT("elements"), TEXT("TestControl"));
			TestTrue(TEXT("elements lists TestControl"), Control != nullptr);
			if (Control && Control->IsValid())
			{
				FString Type;
				(*Control)->TryGetStringField(TEXT("type"), Type);
				TestEqual(TEXT("TestControl is a Control element"), Type, FString(TEXT("Control")));
				FString ControlType;
				(*Control)->TryGetStringField(TEXT("controlType"), ControlType);
				TestEqual(TEXT("TestControl is a Float control"), ControlType, FString(TEXT("Float")));
			}
		}
	}

	// get_control_rig_variables: the animatable control shows up.
	{
		const TSharedPtr<FJsonObject> Variables = RunControlRigGraphHandler(
			Registry, TEXT("get_control_rig_variables"), MakeControlRigGraphRequest(CRBPath));
		TestTrue(TEXT("get_control_rig_variables returns an object"), Variables.IsValid());
		if (Variables.IsValid())
		{
			TestTrue(TEXT("get_control_rig_variables succeeds"), ControlRigGraphSucceeded(Variables));
			const TSharedPtr<FJsonObject>* Control = FindControlRigGraphListEntry(
				Variables, TEXT("animatableControls"), TEXT("TestControl"));
			TestTrue(TEXT("animatableControls lists TestControl"), Control != nullptr);
			double AnimatableCount = -1;
			Variables->TryGetNumberField(TEXT("animatableControlCount"), AnimatableCount);
			TestTrue(TEXT("animatableControlCount counts the control"), AnimatableCount >= 1.0);

			const TArray<TSharedPtr<FJsonValue>>* BlueprintVariables = nullptr;
			TestTrue(TEXT("the response carries a blueprintVariables array"),
				Variables->TryGetArrayField(TEXT("blueprintVariables"), BlueprintVariables));
		}
	}

	// add_control_rig_node: a RigUnit_SetTransform node with a pin default.
	FString SetXformName;
	{
		TSharedPtr<FJsonObject> Request = MakeControlRigGraphRequest(CRBPath);
		Request->SetStringField(TEXT("structPath"), TEXT("/Script/ControlRig.RigUnit_SetTransform"));
		Request->SetStringField(TEXT("nodeName"), TEXT("SetXform"));
		TSharedPtr<FJsonObject> PinDefaults = MakeShared<FJsonObject>();
		PinDefaults->SetNumberField(TEXT("Weight"), 0.25);
		Request->SetObjectField(TEXT("pinDefaults"), PinDefaults);
		const TSharedPtr<FJsonObject> Added =
			RunControlRigGraphHandler(Registry, TEXT("add_control_rig_node"), Request);
		TestTrue(TEXT("add_control_rig_node returns an object"), Added.IsValid());
		if (Added.IsValid())
		{
			TestTrue(TEXT("add_control_rig_node succeeds"), ControlRigGraphSucceeded(Added));
			Added->TryGetStringField(TEXT("nodeName"), SetXformName);
			TestEqual(TEXT("the new node keeps the requested name"), SetXformName, FString(TEXT("SetXform")));

			FString StructName;
			Added->TryGetStringField(TEXT("structName"), StructName);
			TestEqual(TEXT("the response names the script struct"), StructName, FString(TEXT("RigUnit_SetTransform")));

			const TSharedPtr<FJsonObject>* WeightPin = FindControlRigGraphPin(Added, TEXT("Weight"));
			TestTrue(TEXT("the new node's pins include Weight"), WeightPin != nullptr);
			if (WeightPin && WeightPin->IsValid())
			{
				FString Direction, PinPath;
				(*WeightPin)->TryGetStringField(TEXT("direction"), Direction);
				(*WeightPin)->TryGetStringField(TEXT("pinPath"), PinPath);
				TestEqual(TEXT("Weight is an input pin"), Direction, FString(TEXT("Input")));
				TestEqual(TEXT("the pin path is node.pin"), PinPath, FString(TEXT("SetXform.Weight")));

				double Weight = -1;
				TestTrue(TEXT("Weight has a readable default"),
					ControlRigGraphParseDefault(*WeightPin, Weight));
				TestTrue(TEXT("the pin default was applied at add time"),
					FMath::IsNearlyEqual(Weight, 0.25, 1e-3));
			}
		}
	}
	TestFalse(TEXT("the add response named the new node"), SetXformName.IsEmpty());

	// get_control_rig_graph without nodeName: the node list carries the new
	// node with its type and pin count.
	if (!SetXformName.IsEmpty())
	{
		const TSharedPtr<FJsonObject> Graph = RunControlRigGraphHandler(
			Registry, TEXT("get_control_rig_graph"), MakeControlRigGraphRequest(CRBPath));
		TestTrue(TEXT("get_control_rig_graph succeeds after the add"), ControlRigGraphSucceeded(Graph));
		if (Graph.IsValid())
		{
			double NodeCount = -1;
			Graph->TryGetNumberField(TEXT("nodeCount"), NodeCount);
			TestEqual(TEXT("the graph now has one node"), static_cast<int32>(NodeCount), 1);

			const TSharedPtr<FJsonObject>* Node =
				FindControlRigGraphListEntry(Graph, TEXT("nodes"), SetXformName);
			TestTrue(TEXT("the node list carries the new node"), Node != nullptr);
			if (Node && Node->IsValid())
			{
				FString Type;
				double PinCount = -1;
				(*Node)->TryGetStringField(TEXT("type"), Type);
				(*Node)->TryGetNumberField(TEXT("pinCount"), PinCount);
				// A unit node is named after its script struct.
				TestEqual(TEXT("the node type is its script struct"), Type, FString(TEXT("RigUnit_SetTransform")));
				TestTrue(TEXT("the node reports its pin count"), PinCount > 0);
			}
		}
	}

	// get_control_rig_graph with nodeName: the node is reported and its pins
	// answer in the pin shape the writes take.
	if (!SetXformName.IsEmpty())
	{
		TSharedPtr<FJsonObject> Request = MakeControlRigGraphRequest(CRBPath);
		Request->SetStringField(TEXT("nodeName"), SetXformName);
		const TSharedPtr<FJsonObject> Graph =
			RunControlRigGraphHandler(Registry, TEXT("get_control_rig_graph"), Request);
		TestTrue(TEXT("get_control_rig_graph(nodeName) returns an object"), Graph.IsValid());
		if (Graph.IsValid())
		{
			TestTrue(TEXT("get_control_rig_graph(nodeName) succeeds"), ControlRigGraphSucceeded(Graph));

			FString NodeName, NodeType;
			Graph->TryGetStringField(TEXT("nodeName"), NodeName);
			Graph->TryGetStringField(TEXT("nodeType"), NodeType);
			TestEqual(TEXT("the response names the node"), NodeName, SetXformName);
			// A unit node is reported after its script struct, not after its
			// node class.
			TestEqual(TEXT("the node type is its script struct"), NodeType, FString(TEXT("RigUnit_SetTransform")));

			const TSharedPtr<FJsonObject>* WeightPin = FindControlRigGraphPin(Graph, TEXT("Weight"));
			TestTrue(TEXT("the pins include Weight"), WeightPin != nullptr);
			if (WeightPin && WeightPin->IsValid())
			{
				FString CPPType;
				(*WeightPin)->TryGetStringField(TEXT("cppType"), CPPType);
				TestEqual(TEXT("Weight is a float pin"), CPPType, FString(TEXT("float")));
				double Weight = -1;
				TestTrue(TEXT("Weight default parses"), ControlRigGraphParseDefault(*WeightPin, Weight));
				TestTrue(TEXT("Weight default is 0.25"), FMath::IsNearlyEqual(Weight, 0.25, 1e-3));
			}
		}
	}

	// set_control_rig_pin_default: 0.75 lands on Weight and reads back.
	if (!SetXformName.IsEmpty())
	{
		const FString WeightPinPath = SetXformName + TEXT(".Weight");
		TSharedPtr<FJsonObject> Request = MakeControlRigGraphRequest(CRBPath);
		Request->SetStringField(TEXT("pinPath"), WeightPinPath);
		Request->SetNumberField(TEXT("value"), 0.75);
		const TSharedPtr<FJsonObject> Set =
			RunControlRigGraphHandler(Registry, TEXT("set_control_rig_pin_default"), Request);
		TestTrue(TEXT("set_control_rig_pin_default returns an object"), Set.IsValid());
		if (Set.IsValid())
		{
			TestTrue(TEXT("set_control_rig_pin_default succeeds"), ControlRigGraphSucceeded(Set));
			FString NewValue;
			Set->TryGetStringField(TEXT("newValue"), NewValue);
			TestTrue(TEXT("newValue reads back as 0.75"),
				FMath::IsNearlyEqual(FCString::Atod(*NewValue), 0.75, 1e-3));
		}

		// The graph re-read shows the new default.
		TSharedPtr<FJsonObject> GraphRequest = MakeControlRigGraphRequest(CRBPath);
		GraphRequest->SetStringField(TEXT("nodeName"), SetXformName);
		const TSharedPtr<FJsonObject> Graph =
			RunControlRigGraphHandler(Registry, TEXT("get_control_rig_graph"), GraphRequest);
		const TSharedPtr<FJsonObject>* WeightPin =
			Graph.IsValid() ? FindControlRigGraphPin(Graph, TEXT("Weight")) : nullptr;
		TestTrue(TEXT("the re-read carries the Weight pin"), WeightPin != nullptr);
		if (WeightPin && WeightPin->IsValid())
		{
			double Weight = -1;
			TestTrue(TEXT("Weight default parses"), ControlRigGraphParseDefault(*WeightPin, Weight));
			TestTrue(TEXT("Weight default is now 0.75"), FMath::IsNearlyEqual(Weight, 0.75, 1e-3));
		}
	}

	// connect_control_rig_pins / break_control_rig_link: a float output into
	// the Weight input, broken both by pin pair and by pin.
	FString GetFloatName;
	if (!SetXformName.IsEmpty())
	{
		TSharedPtr<FJsonObject> AddRequest = MakeControlRigGraphRequest(CRBPath);
		AddRequest->SetStringField(
			TEXT("structPath"), TEXT("/Script/ControlRig.RigUnit_GetControlFloat"));
		AddRequest->SetStringField(TEXT("nodeName"), TEXT("GetFloat"));
		const TSharedPtr<FJsonObject> Added =
			RunControlRigGraphHandler(Registry, TEXT("add_control_rig_node"), AddRequest);
		if (Added.IsValid())
		{
			Added->TryGetStringField(TEXT("nodeName"), GetFloatName);
		}
		TestFalse(TEXT("the second node was created"), GetFloatName.IsEmpty());
	}

	if (!SetXformName.IsEmpty() && !GetFloatName.IsEmpty())
	{
		const FString SourcePath = GetFloatName + TEXT(".FloatValue");
		const FString TargetPath = SetXformName + TEXT(".Weight");

		TSharedPtr<FJsonObject> ConnectRequest = MakeControlRigGraphRequest(CRBPath);
		ConnectRequest->SetStringField(TEXT("sourcePin"), SourcePath);
		ConnectRequest->SetStringField(TEXT("targetPin"), TargetPath);
		const TSharedPtr<FJsonObject> Connected = RunControlRigGraphHandler(
			Registry, TEXT("connect_control_rig_pins"), ConnectRequest);
		TestTrue(TEXT("connect_control_rig_pins returns an object"), Connected.IsValid());
		if (Connected.IsValid())
		{
			TestTrue(TEXT("connect_control_rig_pins succeeds"), ControlRigGraphSucceeded(Connected));
			bool bConnected = false;
			Connected->TryGetBoolField(TEXT("connected"), bConnected);
			TestTrue(TEXT("the response reports the link as connected"), bConnected);
			TestTrue(TEXT("the target reads back the source link"),
				ControlRigGraphJoinedList(Connected, TEXT("targetLinkedTo")).Contains(SourcePath));

			// The source side, read back through the node's pins: its output
			// now lists the input it feeds.
			TSharedPtr<FJsonObject> SourceRequest = MakeControlRigGraphRequest(CRBPath);
			SourceRequest->SetStringField(TEXT("nodeName"), GetFloatName);
			const TSharedPtr<FJsonObject> SourceGraph = RunControlRigGraphHandler(
				Registry, TEXT("get_control_rig_graph"), SourceRequest);
			const TSharedPtr<FJsonObject>* FloatValue = SourceGraph.IsValid()
				? FindControlRigGraphPin(SourceGraph, TEXT("FloatValue"))
				: nullptr;
			TestTrue(TEXT("the source node re-reads with its FloatValue pin"), FloatValue != nullptr);
			TestTrue(TEXT("the source pin reads back the target link"),
				FloatValue && FloatValue->IsValid() &&
				ControlRigGraphJoinedList(*FloatValue, TEXT("linkedTo")).Contains(TargetPath));
		}

		// Break by pin pair.
		TSharedPtr<FJsonObject> BreakRequest = MakeControlRigGraphRequest(CRBPath);
		BreakRequest->SetStringField(TEXT("sourcePin"), SourcePath);
		BreakRequest->SetStringField(TEXT("targetPin"), TargetPath);
		const TSharedPtr<FJsonObject> Broken = RunControlRigGraphHandler(
			Registry, TEXT("break_control_rig_link"), BreakRequest);
		TestTrue(TEXT("break_control_rig_link (pair) returns an object"), Broken.IsValid());
		if (Broken.IsValid())
		{
			TestTrue(TEXT("break_control_rig_link (pair) succeeds"), ControlRigGraphSucceeded(Broken));
			const TArray<TSharedPtr<FJsonValue>>* BrokenLinks = nullptr;
			TestTrue(TEXT("response carries a brokenLinks array"),
				Broken->TryGetArrayField(TEXT("brokenLinks"), BrokenLinks));
			TestEqual(TEXT("one link was broken"), BrokenLinks ? BrokenLinks->Num() : -1, 1);
			double LinkCount = -1;
			Broken->TryGetNumberField(TEXT("linkCount"), LinkCount);
			TestEqual(TEXT("the graph reads back without links"), static_cast<int32>(LinkCount), 0);
		}

		// Reconnect, then break by pin (the target side of the link).
		const TSharedPtr<FJsonObject> Reconnected = RunControlRigGraphHandler(
			Registry, TEXT("connect_control_rig_pins"), ConnectRequest);
		TestTrue(TEXT("the pins reconnect"), ControlRigGraphSucceeded(Reconnected));

		TSharedPtr<FJsonObject> PinBreakRequest = MakeControlRigGraphRequest(CRBPath);
		PinBreakRequest->SetStringField(TEXT("pin"), TargetPath);
		const TSharedPtr<FJsonObject> PinBroken = RunControlRigGraphHandler(
			Registry, TEXT("break_control_rig_link"), PinBreakRequest);
		TestTrue(TEXT("break_control_rig_link (pin) returns an object"), PinBroken.IsValid());
		if (PinBroken.IsValid())
		{
			TestTrue(TEXT("break_control_rig_link (pin) succeeds"), ControlRigGraphSucceeded(PinBroken));
			double LinkCount = -1;
			PinBroken->TryGetNumberField(TEXT("linkCount"), LinkCount);
			TestEqual(TEXT("the graph reads back without links"), static_cast<int32>(LinkCount), 0);
		}
	}

	// remove_control_rig_node: both nodes go, the graph reads back empty.
	if (!SetXformName.IsEmpty())
	{
		TSharedPtr<FJsonObject> Request = MakeControlRigGraphRequest(CRBPath);
		Request->SetStringField(TEXT("nodeName"), SetXformName);
		const TSharedPtr<FJsonObject> Removed = RunControlRigGraphHandler(
			Registry, TEXT("remove_control_rig_node"), Request);
		TestTrue(TEXT("remove_control_rig_node returns an object"), Removed.IsValid());
		if (Removed.IsValid())
		{
			TestTrue(TEXT("remove_control_rig_node succeeds"), ControlRigGraphSucceeded(Removed));
			bool bNodeExists = true;
			Removed->TryGetBoolField(TEXT("nodeExists"), bNodeExists);
			TestFalse(TEXT("the removed node is gone"), bNodeExists);

			double NodeCount = -1;
			Removed->TryGetNumberField(TEXT("nodeCount"), NodeCount);
			TestEqual(TEXT("only GetFloat is left"), static_cast<int32>(NodeCount), 1);
		}

		TSharedPtr<FJsonObject> RemoveAgain = MakeControlRigGraphRequest(CRBPath);
		RemoveAgain->SetStringField(TEXT("nodeName"), SetXformName);
		const TSharedPtr<FJsonObject> Repeated = RunControlRigGraphHandler(
			Registry, TEXT("remove_control_rig_node"), RemoveAgain);
		TestFalse(TEXT("removing a node that is gone fails"), ControlRigGraphSucceeded(Repeated));
	}
	if (!GetFloatName.IsEmpty())
	{
		TSharedPtr<FJsonObject> Request = MakeControlRigGraphRequest(CRBPath);
		Request->SetStringField(TEXT("nodeName"), GetFloatName);
		const TSharedPtr<FJsonObject> Removed = RunControlRigGraphHandler(
			Registry, TEXT("remove_control_rig_node"), Request);
		TestTrue(TEXT("remove_control_rig_node (GetFloat) returns an object"), Removed.IsValid());
		if (Removed.IsValid())
		{
			TestTrue(TEXT("remove_control_rig_node (GetFloat) succeeds"), ControlRigGraphSucceeded(Removed));
			double NodeCount = -1;
			Removed->TryGetNumberField(TEXT("nodeCount"), NodeCount);
			TestEqual(TEXT("the graph reads back empty"), static_cast<int32>(NodeCount), 0);
		}
	}

	// Error paths: missing asset, missing node, missing struct, missing pin.
	// All answered by the handlers before the engine sees the request.
	{
		const FString MissingAssetPath = TEXT("/Game/__UEMCPTest/CRGraph_T8_Missing");
		const TSharedPtr<FJsonObject> MissingInfo = RunControlRigGraphHandler(
			Registry, TEXT("get_control_rig_info"), MakeControlRigGraphRequest(MissingAssetPath));
		TestTrue(TEXT("get_control_rig_info on a missing asset answers an error"),
			MissingInfo.IsValid() && MissingInfo->HasField(TEXT("error")));
		TestFalse(TEXT("get_control_rig_info on a missing asset does not succeed"),
			ControlRigGraphSucceeded(MissingInfo));

		const TSharedPtr<FJsonObject> MissingVariables = RunControlRigGraphHandler(
			Registry, TEXT("get_control_rig_variables"), MakeControlRigGraphRequest(MissingAssetPath));
		TestTrue(TEXT("get_control_rig_variables on a missing asset answers an error"),
			MissingVariables.IsValid() && MissingVariables->HasField(TEXT("error")));
		TestFalse(TEXT("get_control_rig_variables on a missing asset does not succeed"),
			ControlRigGraphSucceeded(MissingVariables));

		const TSharedPtr<FJsonObject> MissingAsset = RunControlRigGraphHandler(
			Registry, TEXT("get_control_rig_graph"), MakeControlRigGraphRequest(MissingAssetPath));
		TestTrue(TEXT("a missing asset answers an error"),
			MissingAsset.IsValid() && MissingAsset->HasField(TEXT("error")));
		if (MissingAsset.IsValid())
		{
			FString Error;
			MissingAsset->TryGetStringField(TEXT("error"), Error);
			TestTrue(TEXT("the error names the missing asset"), Error.Contains(TEXT("CRGraph_T8_Missing")));
		}

		TSharedPtr<FJsonObject> MissingNode = MakeControlRigGraphRequest(CRBPath);
		MissingNode->SetStringField(TEXT("nodeName"), TEXT("NoSuchNode"));
		const TSharedPtr<FJsonObject> NodeResponse = RunControlRigGraphHandler(
			Registry, TEXT("get_control_rig_graph"), MissingNode);
		TestTrue(TEXT("a missing node answers an object"), NodeResponse.IsValid());
		if (NodeResponse.IsValid())
		{
			TestFalse(TEXT("a missing node does not succeed"), ControlRigGraphSucceeded(NodeResponse));
			FString Error;
			NodeResponse->TryGetStringField(TEXT("error"), Error);
			TestTrue(TEXT("the error names the missing node"), Error.Contains(TEXT("NoSuchNode")));
		}

		TSharedPtr<FJsonObject> MissingStruct = MakeControlRigGraphRequest(CRBPath);
		MissingStruct->SetStringField(
			TEXT("structPath"), TEXT("/Script/ControlRig.RigUnit_NoSuchUnit"));
		const TSharedPtr<FJsonObject> StructResponse = RunControlRigGraphHandler(
			Registry, TEXT("add_control_rig_node"), MissingStruct);
		TestTrue(TEXT("a missing struct answers an object"), StructResponse.IsValid());
		if (StructResponse.IsValid())
		{
			TestFalse(TEXT("a missing struct does not succeed"), ControlRigGraphSucceeded(StructResponse));
		}

		TSharedPtr<FJsonObject> MissingPin = MakeControlRigGraphRequest(CRBPath);
		MissingPin->SetStringField(TEXT("pinPath"), TEXT("NoSuchNode.NoSuchPin"));
		MissingPin->SetNumberField(TEXT("value"), 1.0);
		const TSharedPtr<FJsonObject> PinResponse = RunControlRigGraphHandler(
			Registry, TEXT("set_control_rig_pin_default"), MissingPin);
		TestTrue(TEXT("a missing pin answers an object"), PinResponse.IsValid());
		if (PinResponse.IsValid())
		{
			TestFalse(TEXT("a missing pin does not succeed"), ControlRigGraphSucceeded(PinResponse));
		}

		TSharedPtr<FJsonObject> MissingConnect = MakeControlRigGraphRequest(CRBPath);
		MissingConnect->SetStringField(TEXT("sourcePin"), TEXT("NoSuchNode.A"));
		MissingConnect->SetStringField(TEXT("targetPin"), TEXT("NoSuchNode.B"));
		const TSharedPtr<FJsonObject> ConnectResponse = RunControlRigGraphHandler(
			Registry, TEXT("connect_control_rig_pins"), MissingConnect);
		TestTrue(TEXT("a missing pin on connect answers an object"), ConnectResponse.IsValid());
		if (ConnectResponse.IsValid())
		{
			TestFalse(TEXT("a missing pin on connect does not succeed"), ControlRigGraphSucceeded(ConnectResponse));
		}
	}

	UEMCPTest::CleanupTestObjects({ CRB });
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS