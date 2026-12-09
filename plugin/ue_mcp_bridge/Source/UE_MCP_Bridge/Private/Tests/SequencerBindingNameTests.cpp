// Coverage for addressing a sequence binding by name (phase 2, task 10):
// list_control_rig_controls, set_control_rig_keys and bake_sequence_to_anim
// take bindingName next to actorLabel, so a binding whose object only exists
// while the sequence plays is reachable. The name matched is the binding's
// display name, UMovieScene::GetObjectDisplayName - the name dump_sequence
// reports and Sequencer shows.
//
// The fixture is an old-style spawnable rather than a 5.5 custom binding for
// one reason: UMovieScene::AddSpawnable (MovieScene.h:375, implemented at
// MovieScene.cpp:275) creates the spawnable and its FMovieSceneBinding in a
// single call, with no Sequencer open and no asset factory, while a custom
// binding additionally needs a possessable and
// FMovieSceneBindingReferences::AddBinding (MovieSceneBindingReferences.h:137).
// Both kinds answer the same UMovieScene::GetObjectDisplayName that
// FSequencerHandlers::ResolveBindingByName matches bindingName against: a
// display-name override first, then the spawnable's/possessable's name. The
// last round gives the fixture an override, which is how the name a binding
// carries diverges from what Sequencer shows on a real custom binding, whose
// FMovieSceneBinding::GetName() is the actor template's name.
//
// The spawn track is added by hand, copying what the engine does for a custom
// spawnable binding (UMovieSceneSpawnableBindingBase::SetupDefaults,
// MovieSceneSpawnableBinding.cpp:187-202): a UMovieSceneSpawnTrack with one
// section whose bool channel defaults to true. That section is not optional
// for the bake - USequencerToolsFunctionLibrary::ExportAnimSequence only forces
// the pre-export evaluation, and therefore the spawn, when
// FSpawnableRestoreState.bWasChanged is true (SequencerTools.cpp:357-366), and
// that flag is set only when the binding has a spawn track with sections
// (MovieSceneToolHelpers.cpp:4107-4122). Without it the export finds no
// skeletal mesh and answers false.
//
// The rig is a Control Rig Blueprint with one control, built the way
// ControlRigGraphTests.cpp builds it: the binding's object is spawned at bake
// time, so nothing in the level can carry a rig bound to it.
//
// Helper names here are unique across the test suite: the module builds as a
// unity build and anonymous namespaces merge.

#if WITH_DEV_AUTOMATION_TESTS

#include "HandlerRegistry.h"
#include "Handlers/SequencerHandlers.h"
#include "Tests/SequencerTestFixture.h"
#include "Misc/AutomationTest.h"

#include "LevelSequence.h"
#include "MovieScene.h"
#include "MovieSceneTrack.h"
#include "MovieSceneCommonHelpers.h"
#include "MovieSceneBindingProxy.h"
#include "Tracks/MovieSceneCameraCutTrack.h"
#include "Tracks/MovieSceneSpawnTrack.h"
#include "Sections/MovieSceneCameraCutSection.h"
#include "Sections/MovieSceneSpawnSection.h"
#include "ControlRig.h"
#include "ControlRigBlueprint.h"
#include "ControlRigBlueprintFactory.h"
#include "ControlRigSequencerEditorLibrary.h"
#include "Rigs/RigHierarchyController.h"
#include "Rigs/RigHierarchyElements.h"
#include "Sequencer/MovieSceneControlRigParameterTrack.h"
#include "Animation/SkeletalMeshActor.h"
#include "Components/SkeletalMeshComponent.h"
#include "Engine/SkeletalMesh.h"
#include "GameFramework/Actor.h"

namespace
{
	// The name the fixture gives the spawnable binding, and the control in its
	// rig. Both are quoted in the assertions below.
	const TCHAR* BindingNameTestBinding = TEXT("UEMCP_BNBinding");
	const TCHAR* BindingNameTestControl = TEXT("BNControl");

	// The last round: the display name given to the binding on top of the name
	// its FMovieSceneBinding carries (UMovieScene::SetObjectDisplayName), and
	// the camera binding's own name and display name.
	const TCHAR* BindingNameTestDisplayName = TEXT("UEMCP_BNDisplayName");
	const TCHAR* BindingNameTestCameraBinding = TEXT("UEMCP_BNCamera");
	const TCHAR* BindingNameTestCameraDisplayName = TEXT("UEMCP_BNCamDisp");

	// Run a handler and unwrap the object response, or nullptr when the
	// response is missing or not an object.
	TSharedPtr<FJsonObject> RunBindingNameHandler(
		FMCPHandlerRegistry& Registry, const TCHAR* Method, const TSharedPtr<FJsonObject>& Request)
	{
		const TSharedPtr<FJsonValue> Response = Registry.ExecuteHandler(Method, Request);
		if (Response.IsValid() && Response->Type == EJson::Object)
		{
			return Response->AsObject();
		}
		return nullptr;
	}

	// The 'success' flag of a handler response; false when there is none.
	bool BindingNameSucceeded(const TSharedPtr<FJsonObject>& Response)
	{
		if (!Response.IsValid())
		{
			return false;
		}
		bool bSuccess = false;
		Response->TryGetBoolField(TEXT("success"), bSuccess);
		return bSuccess;
	}

	// The names of a {name, ...} list, in order.
	TArray<FString> BindingNameListNames(const TSharedPtr<FJsonObject>& Response, const TCHAR* ListField)
	{
		TArray<FString> Names;
		const TArray<TSharedPtr<FJsonValue>>* List = nullptr;
		if (!Response.IsValid() || !Response->TryGetArrayField(ListField, List))
		{
			return Names;
		}
		for (const TSharedPtr<FJsonValue>& Item : *List)
		{
			const TSharedPtr<FJsonObject>* Entry = nullptr;
			if (!Item->TryGetObject(Entry) || !Entry->IsValid())
			{
				continue;
			}
			FString Name;
			if ((*Entry)->TryGetStringField(TEXT("name"), Name))
			{
				Names.Add(Name);
			}
		}
		return Names;
	}

	// The 'name' of the dump_sequence binding entry carrying this guid, empty
	// when the dump has no such entry.
	FString BindingNameDumpBindingName(const TSharedPtr<FJsonObject>& Response, const FGuid& Guid)
	{
		const TArray<TSharedPtr<FJsonValue>>* Bindings = nullptr;
		if (!Response.IsValid() || !Response->TryGetArrayField(TEXT("bindings"), Bindings))
		{
			return FString();
		}
		for (const TSharedPtr<FJsonValue>& Item : *Bindings)
		{
			const TSharedPtr<FJsonObject>* Entry = nullptr;
			if (!Item->TryGetObject(Entry) || !Entry->IsValid())
			{
				continue;
			}
			FString EntryGuid;
			FString EntryName;
			if ((*Entry)->TryGetStringField(TEXT("guid"), EntryGuid) && EntryGuid == Guid.ToString()
				&& (*Entry)->TryGetStringField(TEXT("name"), EntryName))
			{
				return EntryName;
			}
		}
		return FString();
	}

	// A request carrying sequencePath plus a binding target: an actor label, a
	// binding name, or neither. Passing nullptr leaves that side out.
	TSharedPtr<FJsonObject> MakeBindingNameRequest(
		const FString& SequencePath, const TCHAR* ActorLabel, const TCHAR* NameBinding)
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("sequencePath"), SequencePath);
		if (ActorLabel)
		{
			Request->SetStringField(TEXT("actorLabel"), ActorLabel);
		}
		if (NameBinding)
		{
			Request->SetStringField(TEXT("bindingName"), NameBinding);
		}
		return Request;
	}

	// One {frame, value} key for a Float control.
	TSharedPtr<FJsonObject> MakeBindingNameScalarKey(double Frame, double Value)
	{
		TSharedPtr<FJsonObject> KeyObject = MakeShared<FJsonObject>();
		KeyObject->SetNumberField(TEXT("frame"), Frame);
		KeyObject->SetNumberField(TEXT("value"), Value);
		return KeyObject;
	}
}

// A sequence whose only binding is a spawnable with no actor in the level: the
// three Control Rig / bake actions reach it by bindingName, list the control,
// key it at frames 0 and 30, bake it into an AnimSequence of at least 30
// frames, and answer the three ways of naming the target badly.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FSequencerBindingNameTest,
	"UE.MCP.Editor.Sequencer.BindingName",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FSequencerBindingNameTest::RunTest(const FString& Parameters)
{
	ULevelSequence* Sequence = UEMCPTest::CreateTestSequence(TEXT("Seq_BindingName"));
	TestNotNull(TEXT("test sequence created"), Sequence);
	ASkeletalMeshActor* SourceCube = UEMCPTest::SpawnSkeletalCube(TEXT("UEMCP_BNSource"));
	TestNotNull(TEXT("source skeletal cube spawned"), SourceCube);
	if (!Sequence || !SourceCube)
	{
		UEMCPTest::CleanupTestObjects({ Sequence, SourceCube });
		return true;
	}

	UMovieScene* MovieScene = Sequence->GetMovieScene();
	TestNotNull(TEXT("test sequence has a movie scene"), MovieScene);
	if (!MovieScene)
	{
		UEMCPTest::CleanupTestObjects({ Sequence, SourceCube });
		return true;
	}

	FMCPHandlerRegistry Registry;
	FSequencerHandlers::RegisterHandlers(Registry);
	const FString SequencePath = Sequence->GetPathName();

	// The spawnable's template is a copy of a real actor through the engine's
	// own helper (MovieSceneHelpers::MakeSpawnableTemplateFromInstance,
	// MovieSceneCommonHelpers.cpp:639-676), and the source actor is destroyed
	// right after: from there on the binding has no actor in the level, which
	// is what bindingName is for.
	UObject* SpawnTemplate = MovieSceneHelpers::MakeSpawnableTemplateFromInstance(
		*SourceCube, MovieScene, FName(TEXT("UEMCP_BNSpawnTemplate")));
	TestNotNull(TEXT("spawnable template created"), SpawnTemplate);
	if (!SpawnTemplate)
	{
		UEMCPTest::CleanupTestObjects({ Sequence, SourceCube });
		return true;
	}
	if (AActor* TemplateActor = Cast<AActor>(SpawnTemplate))
	{
		// The export needs a skeletal mesh component with a mesh and a skeleton
		// on the spawned object (SequencerTools.cpp:312-337), and the spawn copies
		// the template's properties into it (LevelSequenceActorSpawner.cpp:144-158).
		USkeletalMeshComponent* TemplateMesh = TemplateActor->FindComponentByClass<USkeletalMeshComponent>();
		TestNotNull(TEXT("the template carries a skeletal mesh component"), TemplateMesh);
		if (TemplateMesh && !TemplateMesh->GetSkeletalMeshAsset())
		{
			// The copy did not bring the mesh across; put it back by hand so the
			// binding still bakes, and say so.
			TemplateMesh->SetSkeletalMesh(LoadObject<USkeletalMesh>(
				nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube")));
			AddWarning(TEXT("the spawnable template copy carried no skeletal mesh; it was set by hand"));
		}
	}

	const FGuid BindingGuid = MovieScene->AddSpawnable(BindingNameTestBinding, *SpawnTemplate);
	TestTrue(TEXT("spawnable binding created"), BindingGuid.IsValid());

	// The spawn track a custom spawnable binding gets from the engine
	// (MovieSceneSpawnableBinding.cpp:187-202): one section, bool channel true.
	UMovieSceneSpawnTrack* SpawnTrack = Cast<UMovieSceneSpawnTrack>(
		MovieScene->AddTrack(UMovieSceneSpawnTrack::StaticClass(), BindingGuid));
	TestNotNull(TEXT("spawn track created on the binding"), SpawnTrack);
	if (SpawnTrack)
	{
		UMovieSceneSpawnSection* SpawnSection =
			Cast<UMovieSceneSpawnSection>(SpawnTrack->CreateNewSection());
		TestNotNull(TEXT("spawn section created"), SpawnSection);
		if (SpawnSection)
		{
			SpawnSection->SetRange(TRange<FFrameNumber>::All());
			SpawnTrack->AddSection(*SpawnSection);
			SpawnTrack->SetObjectId(BindingGuid);
		}
	}

	// The rig: a Control Rig Blueprint with one Float control, and the Control
	// Rig track the engine puts on the binding. The sequence is not open in
	// Sequencer, so the engine logs an error while looking for its editor
	// (ControlRigSequencerEditorLibrary.cpp:200); the track is still created, so
	// expect that error rather than letting it fail the test.
	AddExpectedError(
		TEXT("Can not open Sequencer for the LevelSequence"),
		EAutomationExpectedErrorFlags::Contains, /*Occurrences*/ 0);
	UControlRigBlueprint* RigBlueprint = UControlRigBlueprintFactory::CreateNewControlRigAsset(
		TEXT("/Game/__UEMCPTest/CR_BindingName_T10"), /*bModularRig=*/false);
	TestNotNull(TEXT("Control Rig blueprint created"), RigBlueprint);
	if (RigBlueprint)
	{
		URigHierarchyController* HierarchyController = RigBlueprint->GetHierarchyController();
		TestNotNull(TEXT("hierarchy controller exists"), HierarchyController);
		if (HierarchyController)
		{
			FRigControlSettings Settings;
			Settings.ControlType = ERigControlType::Float;
			Settings.AnimationType = ERigControlAnimationType::AnimationControl;
			Settings.DisplayName = FName(BindingNameTestControl);
			const FRigElementKey ControlKey = HierarchyController->AddControl(
				FName(BindingNameTestControl),
				FRigElementKey(),
				Settings,
				Settings.GetIdentityValue(),
				FTransform::Identity,
				FTransform::Identity,
				/*bSetupUndo=*/false,
				/*bPrintPythonCommand=*/false);
			TestTrue(TEXT("the test control was added to the blueprint hierarchy"), ControlKey.IsValid());
		}

		UClass* RigClass = RigBlueprint->GetControlRigClass();
		TestNotNull(TEXT("the Control Rig blueprint has a generated class"), RigClass);
		if (RigClass)
		{
			const FMovieSceneBindingProxy BindingProxy(BindingGuid, Sequence);
			UMovieSceneTrack* RigTrack = UControlRigSequencerEditorLibrary::FindOrCreateControlRigTrack(
				SourceCube->GetWorld(), Sequence, RigClass, BindingProxy, /*bIsLayeredControlRig*/ false);
			TestNotNull(TEXT("Control Rig track created on the spawnable binding"), RigTrack);
		}
	}

	// The actor is gone from here on.
	SourceCube->Destroy();

	// The playback range the bake records over, 30 display frames. The bake
	// reads the frame count back from the recorded asset, so the range is what
	// decides it (Global Constraints).
	const FFrameNumber EndTick = FFrameRate::TransformTime(
		FFrameTime(30), MovieScene->GetDisplayRate(), MovieScene->GetTickResolution()).RoundToFrame();
	MovieScene->SetPlaybackRange(TRange<FFrameNumber>(FFrameNumber(0), EndTick));

	// Round 1: list the controls of the binding by name. The control is the one
	// the blueprint hierarchy carries.
	{
		const TSharedPtr<FJsonObject> Listed = RunBindingNameHandler(
			Registry, TEXT("list_control_rig_controls"),
			MakeBindingNameRequest(SequencePath, nullptr, BindingNameTestBinding));
		TestTrue(TEXT("list by bindingName returns an object"), Listed.IsValid());
		TestTrue(TEXT("list by bindingName succeeds"), BindingNameSucceeded(Listed));
		const TArray<FString> ControlNames = BindingNameListNames(Listed, TEXT("controls"));
		const bool bSeesControl = ControlNames.Contains(FString(BindingNameTestControl));
		if (!bSeesControl)
		{
			AddWarning(FString::Printf(
				TEXT("list by bindingName saw: %s"), *FString::Join(ControlNames, TEXT(", "))));
		}
		TestTrue(TEXT("list by bindingName sees the rig's control"), bSeesControl);
	}

	// Round 2: key the control at frames 0 and 30 through the binding name, and
	// read the values back.
	{
		TArray<TSharedPtr<FJsonValue>> Keys;
		Keys.Add(MakeShared<FJsonValueObject>(MakeBindingNameScalarKey(0.0, 0.0)));
		Keys.Add(MakeShared<FJsonValueObject>(MakeBindingNameScalarKey(30.0, 50.0)));
		TSharedPtr<FJsonObject> Request =
			MakeBindingNameRequest(SequencePath, nullptr, BindingNameTestBinding);
		Request->SetStringField(TEXT("controlName"), BindingNameTestControl);
		Request->SetArrayField(TEXT("keys"), Keys);
		const TSharedPtr<FJsonObject> Response =
			RunBindingNameHandler(Registry, TEXT("set_control_rig_keys"), Request);
		TestTrue(TEXT("set_control_rig_keys returns an object"), Response.IsValid());
		FString Detail;
		if (!BindingNameSucceeded(Response) && Response.IsValid())
		{
			FString ErrorText;
			Response->TryGetStringField(TEXT("error"), ErrorText);
			if (!ErrorText.IsEmpty())
			{
				Detail = FString::Printf(TEXT(" (%s)"), *ErrorText);
			}
		}
		TestTrue(FString::Printf(TEXT("set_control_rig_keys by bindingName succeeds%s"), *Detail),
			BindingNameSucceeded(Response));

		if (BindingNameSucceeded(Response))
		{
			const TArray<TSharedPtr<FJsonValue>>* ResponseKeys = nullptr;
			TestTrue(TEXT("response carries a keys array"), Response->TryGetArrayField(TEXT("keys"), ResponseKeys));
			if (ResponseKeys && ResponseKeys->Num() == 2)
			{
				double Frame0 = -1.0;
				double Value0 = -1.0;
				double Frame30 = -1.0;
				double Value30 = -1.0;
				const TSharedPtr<FJsonObject>* FirstKey = nullptr;
				const TSharedPtr<FJsonObject>* LastKey = nullptr;
				const bool bFirst = (*ResponseKeys)[0]->TryGetObject(FirstKey) && FirstKey->IsValid();
				const bool bLast = (*ResponseKeys)[1]->TryGetObject(LastKey) && LastKey->IsValid();
				if (bFirst)
				{
					(*FirstKey)->TryGetNumberField(TEXT("frame"), Frame0);
					(*FirstKey)->TryGetNumberField(TEXT("value"), Value0);
				}
				if (bLast)
				{
					(*LastKey)->TryGetNumberField(TEXT("frame"), Frame30);
					(*LastKey)->TryGetNumberField(TEXT("value"), Value30);
				}
				TestTrue(TEXT("the first key came back at frame 0"), FMath::IsNearlyEqual(Frame0, 0.0));
				TestTrue(TEXT("the first key read back 0"), FMath::IsNearlyEqual(Value0, 0.0, 0.01));
				TestTrue(TEXT("the last key came back at frame 30"), FMath::IsNearlyEqual(Frame30, 30.0));
				TestTrue(TEXT("the last key read back 50"), FMath::IsNearlyEqual(Value30, 50.0, 0.01));
			}
			else
			{
				AddWarning(TEXT("set_control_rig_keys answered no keys to read back"));
			}
		}
	}

	// Round 3: bake the binding into an AnimSequence. The object is not in the
	// level; the export spawns it through its own player.
	{
		TSharedPtr<FJsonObject> Request =
			MakeBindingNameRequest(SequencePath, nullptr, BindingNameTestBinding);
		Request->SetStringField(TEXT("animPath"), TEXT("/Game/__UEMCPTest/Anim_BindingName_T10"));
		const TSharedPtr<FJsonObject> Response =
			RunBindingNameHandler(Registry, TEXT("bake_sequence_to_anim"), Request);
		TestTrue(TEXT("bake_sequence_to_anim returns an object"), Response.IsValid());
		FString Detail;
		if (!BindingNameSucceeded(Response) && Response.IsValid())
		{
			FString ErrorText;
			Response->TryGetStringField(TEXT("error"), ErrorText);
			if (!ErrorText.IsEmpty())
			{
				Detail = FString::Printf(TEXT(" (%s)"), *ErrorText);
			}
		}
		TestTrue(FString::Printf(TEXT("bake_sequence_to_anim by bindingName succeeds%s"), *Detail),
			BindingNameSucceeded(Response));

		if (BindingNameSucceeded(Response))
		{
			double NumFrames = -1.0;
			Response->TryGetNumberField(TEXT("numFrames"), NumFrames);
			TestTrue(FString::Printf(TEXT("the baked animation has at least 30 frames (got %.0f)"), NumFrames),
				NumFrames >= 30.0);
			FString BoundName;
			const bool bEchoesBindingName =
				Response->TryGetStringField(TEXT("bindingName"), BoundName)
				&& BoundName == FString(BindingNameTestBinding);
			TestTrue(TEXT("the response echoes the bindingName it baked"), bEchoesBindingName);
		}
	}

	// Round 4a: a binding name that does not exist. The error has to name what
	// does exist, so the caller can pick again.
	{
		const TSharedPtr<FJsonObject> Response = RunBindingNameHandler(
			Registry, TEXT("list_control_rig_controls"),
			MakeBindingNameRequest(SequencePath, nullptr, TEXT("UEMCP_NoSuchBinding")));
		TestTrue(TEXT("an unknown bindingName returns an object"), Response.IsValid());
		TestFalse(TEXT("an unknown bindingName fails"), BindingNameSucceeded(Response));
		FString ErrorText;
		if (Response.IsValid())
		{
			Response->TryGetStringField(TEXT("error"), ErrorText);
		}
		TestTrue(
			FString::Printf(TEXT("the error lists the bindings that do exist: %s"), *ErrorText),
			ErrorText.Contains(FString(BindingNameTestBinding)));
	}

	// Round 4b: an actor label and a binding name together.
	{
		const TSharedPtr<FJsonObject> Response = RunBindingNameHandler(
			Registry, TEXT("list_control_rig_controls"),
			MakeBindingNameRequest(SequencePath, TEXT("UEMCP_BNSource"), BindingNameTestBinding));
		TestFalse(TEXT("actorLabel together with bindingName fails"), BindingNameSucceeded(Response));
	}

	// Round 4c: the two write actions want exactly one of them.
	{
		TArray<TSharedPtr<FJsonValue>> Keys;
		Keys.Add(MakeShared<FJsonValueObject>(MakeBindingNameScalarKey(0.0, 0.0)));
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("sequencePath"), SequencePath);
		Request->SetStringField(TEXT("controlName"), BindingNameTestControl);
		Request->SetArrayField(TEXT("keys"), Keys);
		const TSharedPtr<FJsonObject> KeysResponse =
			RunBindingNameHandler(Registry, TEXT("set_control_rig_keys"), Request);
		TestFalse(TEXT("set_control_rig_keys with neither target fails"), BindingNameSucceeded(KeysResponse));

		TSharedPtr<FJsonObject> BakeRequest = MakeShared<FJsonObject>();
		BakeRequest->SetStringField(TEXT("sequencePath"), SequencePath);
		BakeRequest->SetStringField(TEXT("animPath"), TEXT("/Game/__UEMCPTest/Anim_BindingName_Neither"));
		const TSharedPtr<FJsonObject> BakeResponse =
			RunBindingNameHandler(Registry, TEXT("bake_sequence_to_anim"), BakeRequest);
		TestFalse(TEXT("bake_sequence_to_anim with neither target fails"), BindingNameSucceeded(BakeResponse));
	}

	// Round 5: the binding is given a display name that differs from the name
	// its FMovieSceneBinding carries - UMovieScene::SetObjectDisplayName
	// (MovieScene.h:916) writes the ObjectsToDisplayNames override that
	// GetObjectDisplayName reads first (MovieScene.cpp:497-522), the same map
	// a Sequencer rename writes (ObjectBindingModel.cpp:398). This is the
	// discrepancy a copied driver sequence showed: Sequencer, Python's
	// binding.get_display_name() and dump_sequence named the bindings
	// AS_Driver_*, while the resolvers compared FMovieSceneBinding::GetName()
	// and missed them. Rounds 1-4 ran before the override and cover the
	// fallback: with no override the display name is the spawnable's name.
	MovieScene->SetObjectDisplayName(BindingGuid, FText::FromString(FString(BindingNameTestDisplayName)));

	// 5a: list the controls by the display name.
	{
		const TSharedPtr<FJsonObject> Listed = RunBindingNameHandler(
			Registry, TEXT("list_control_rig_controls"),
			MakeBindingNameRequest(SequencePath, nullptr, BindingNameTestDisplayName));
		TestTrue(TEXT("list by the display name succeeds"), BindingNameSucceeded(Listed));
		const TArray<FString> ControlNames = BindingNameListNames(Listed, TEXT("controls"));
		TestTrue(
			TEXT("list by the display name sees the rig's control"),
			ControlNames.Contains(FString(BindingNameTestControl)));
	}

	// 5b: the name the binding carries on its FMovieSceneBinding stops
	// addressing it - the display name is the one name matched, with no
	// fallback to the binding's own name.
	{
		const TSharedPtr<FJsonObject> Response = RunBindingNameHandler(
			Registry, TEXT("list_control_rig_controls"),
			MakeBindingNameRequest(SequencePath, nullptr, BindingNameTestBinding));
		TestFalse(
			TEXT("the binding's own name stops addressing it once renamed"),
			BindingNameSucceeded(Response));
	}

	// 5c: key the control by the display name.
	{
		TArray<TSharedPtr<FJsonValue>> Keys;
		Keys.Add(MakeShared<FJsonValueObject>(MakeBindingNameScalarKey(0.0, 0.0)));
		TSharedPtr<FJsonObject> Request =
			MakeBindingNameRequest(SequencePath, nullptr, BindingNameTestDisplayName);
		Request->SetStringField(TEXT("controlName"), BindingNameTestControl);
		Request->SetArrayField(TEXT("keys"), Keys);
		const TSharedPtr<FJsonObject> Response =
			RunBindingNameHandler(Registry, TEXT("set_control_rig_keys"), Request);
		TestTrue(TEXT("set_control_rig_keys by the display name succeeds"), BindingNameSucceeded(Response));
	}

	// 5d: bake by the display name.
	{
		TSharedPtr<FJsonObject> Request =
			MakeBindingNameRequest(SequencePath, nullptr, BindingNameTestDisplayName);
		Request->SetStringField(TEXT("animPath"), TEXT("/Game/__UEMCPTest/Anim_BindingName_T10Disp"));
		const TSharedPtr<FJsonObject> Response =
			RunBindingNameHandler(Registry, TEXT("bake_sequence_to_anim"), Request);
		TestTrue(TEXT("bake_sequence_to_anim by the display name succeeds"), BindingNameSucceeded(Response));
		if (BindingNameSucceeded(Response))
		{
			FString BoundName;
			TestTrue(
				TEXT("the response echoes the display name it baked"),
				Response->TryGetStringField(TEXT("bindingName"), BoundName)
					&& BoundName == FString(BindingNameTestDisplayName));
		}
	}

	// 5e: a miss lists the display name now.
	{
		const TSharedPtr<FJsonObject> Response = RunBindingNameHandler(
			Registry, TEXT("list_control_rig_controls"),
			MakeBindingNameRequest(SequencePath, nullptr, TEXT("UEMCP_NoSuchBinding")));
		TestFalse(TEXT("an unknown bindingName still fails"), BindingNameSucceeded(Response));
		FString ErrorText;
		if (Response.IsValid())
		{
			Response->TryGetStringField(TEXT("error"), ErrorText);
		}
		TestTrue(
			FString::Printf(TEXT("the error lists the display name: %s"), *ErrorText),
			ErrorText.Contains(FString(BindingNameTestDisplayName)));
	}

	// 5f: dump_sequence names the binding and the camera of a cut by the
	// display name. The camera binding is a bare possessable: the dump reads
	// its display name and UMovieSceneCameraCutSection stores the guid, so no
	// camera actor is needed (the dump test binds a real one for its own ends).
	{
		const FGuid CameraGuid = MovieScene->AddPossessable(BindingNameTestCameraBinding, AActor::StaticClass());
		TestTrue(TEXT("camera possessable created"), CameraGuid.IsValid());
		MovieScene->SetObjectDisplayName(CameraGuid, FText::FromString(FString(BindingNameTestCameraDisplayName)));

		UMovieSceneTrack* CameraCutTrack = MovieScene->AddCameraCutTrack(UMovieSceneCameraCutTrack::StaticClass());
		TestNotNull(TEXT("camera cut track added to the sequence"), CameraCutTrack);
		if (CameraCutTrack && CameraGuid.IsValid())
		{
			UMovieSceneCameraCutSection* CutSection =
				Cast<UMovieSceneCameraCutSection>(CameraCutTrack->CreateNewSection());
			if (CutSection)
			{
				CutSection->SetCameraGuid(CameraGuid);
				CameraCutTrack->AddSection(*CutSection);
				CutSection->SetRange(TRange<FFrameNumber>(FFrameNumber(0), EndTick));
			}
		}

		TSharedPtr<FJsonObject> DumpRequest = MakeShared<FJsonObject>();
		DumpRequest->SetStringField(TEXT("sequencePath"), SequencePath);
		const TSharedPtr<FJsonObject> Dump = RunBindingNameHandler(Registry, TEXT("dump_sequence"), DumpRequest);
		TestTrue(TEXT("dump returns an object"), Dump.IsValid());
		TestTrue(TEXT("dump succeeds"), BindingNameSucceeded(Dump));
		TestEqual(
			TEXT("the dump names the binding by its display name"),
			BindingNameDumpBindingName(Dump, BindingGuid), FString(BindingNameTestDisplayName));
		TestEqual(
			TEXT("the dump names the camera binding by its display name"),
			BindingNameDumpBindingName(Dump, CameraGuid), FString(BindingNameTestCameraDisplayName));

		const TArray<TSharedPtr<FJsonValue>>* Shots = nullptr;
		if (Dump.IsValid() && Dump->TryGetArrayField(TEXT("shots"), Shots) && Shots->Num() == 1)
		{
			FString Camera;
			const TSharedPtr<FJsonObject>* Shot = nullptr;
			if ((*Shots)[0]->TryGetObject(Shot) && Shot->IsValid())
			{
				(*Shot)->TryGetStringField(TEXT("camera"), Camera);
			}
			TestEqual(
				TEXT("the shot names its camera by the display name"),
				Camera, FString(BindingNameTestCameraDisplayName));
		}
		else
		{
			AddWarning(TEXT("the dump did not report exactly one shot for the camera cut"));
		}
	}

	UEMCPTest::CleanupTestObjects({ Sequence, SourceCube, RigBlueprint });
	return true;
}

#endif