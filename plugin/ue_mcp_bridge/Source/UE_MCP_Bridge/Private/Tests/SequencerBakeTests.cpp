// Coverage for bake_sequence_to_anim and get_anim_pose (phase 2, task 4 of
// the Monolith port plan).
//
// The fixture (SequencerTestFixture.h) builds everything in memory under
// /Game/__UEMCPTest/ from the engine's own SkeletalCube mesh - its skeleton
// carries Bone01/Bone02, so an FK rig bound to it gets one control per bone;
// nothing is saved, and cleanup marks packages garbage with the dirty flag
// cleared (Global Constraints). Helper names here are unique across the test
// suite: the module builds as a unity build and anonymous namespaces merge
// (SequencerControlRigTests.cpp already defines RunControlRigHandler and
// friends).

#if WITH_DEV_AUTOMATION_TESTS

#include "HandlerRegistry.h"
#include "Handlers/SequencerHandlers.h"
#include "Tests/SequencerTestFixture.h"
#include "Misc/AutomationTest.h"
#include "LevelSequence.h"
#include "MovieScene.h"
#include "Rigs/FKControlRig.h"
#include "Animation/AnimSequence.h"

namespace
{
	// Run a handler and unwrap the object response, or nullptr when the
	// response is missing or not an object.
	TSharedPtr<FJsonObject> RunBakeHandler(
		FMCPHandlerRegistry& Registry, const TCHAR* Method, const TSharedPtr<FJsonObject>& Request)
	{
		const TSharedPtr<FJsonValue> Response = Registry.ExecuteHandler(Method, Request);
		if (Response.IsValid() && Response->Type == EJson::Object)
		{
			return Response->AsObject();
		}
		return nullptr;
	}

	TSharedPtr<FJsonObject> MakeBakeAddRequest(const FString& SequencePath, const FString& ActorLabel)
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("sequencePath"), SequencePath);
		Request->SetStringField(TEXT("actorLabel"), ActorLabel);
		Request->SetStringField(TEXT("controlRigClass"), TEXT("FKControlRig"));
		return Request;
	}

	TSharedPtr<FJsonObject> MakeBakeListRequest(const FString& SequencePath)
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("sequencePath"), SequencePath);
		return Request;
	}

	// One {frame, value} key for a transform control: location [0,0,LocationZ]
	// and a zero rotation - the same shape the task 3 test keys with.
	TSharedPtr<FJsonObject> MakeBakeTransformKey(double Frame, double LocationZ)
	{
		TSharedPtr<FJsonObject> KeyObject = MakeShared<FJsonObject>();
		KeyObject->SetNumberField(TEXT("frame"), Frame);
		TSharedPtr<FJsonObject> Value = MakeShared<FJsonObject>();
		Value->SetArrayField(TEXT("location"), {
			MakeShared<FJsonValueNumber>(0.0),
			MakeShared<FJsonValueNumber>(0.0),
			MakeShared<FJsonValueNumber>(LocationZ),
		});
		Value->SetArrayField(TEXT("rotation"), {
			MakeShared<FJsonValueNumber>(0.0),
			MakeShared<FJsonValueNumber>(0.0),
			MakeShared<FJsonValueNumber>(0.0),
		});
		KeyObject->SetObjectField(TEXT("value"), Value);
		return KeyObject;
	}

	TSharedPtr<FJsonObject> MakeBakeKeysRequest(
		const FString& SequencePath, const FString& ActorLabel, const FString& ControlName,
		const TArray<TSharedPtr<FJsonValue>>& Keys)
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("sequencePath"), SequencePath);
		Request->SetStringField(TEXT("actorLabel"), ActorLabel);
		Request->SetStringField(TEXT("controlName"), ControlName);
		Request->SetArrayField(TEXT("keys"), Keys);
		return Request;
	}

	TSharedPtr<FJsonObject> MakeBakeRequest(
		const FString& SequencePath, const FString& ActorLabel, const FString& AnimPath)
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("sequencePath"), SequencePath);
		Request->SetStringField(TEXT("actorLabel"), ActorLabel);
		Request->SetStringField(TEXT("animPath"), AnimPath);
		return Request;
	}

	TSharedPtr<FJsonObject> MakePoseRequest(
		const FString& AnimPath, double Frame, const TArray<FString>& Bones)
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("animPath"), AnimPath);
		Request->SetNumberField(TEXT("frame"), Frame);
		TArray<TSharedPtr<FJsonValue>> BoneValues;
		for (const FString& Bone : Bones)
		{
			BoneValues.Add(MakeShared<FJsonValueString>(Bone));
		}
		Request->SetArrayField(TEXT("bones"), BoneValues);
		return Request;
	}
}

// bake_sequence_to_anim + get_anim_pose (phase 2, task 4): an FK Control Rig
// track on the cube, the root bone's control keyed at frames 0 and 30 (the
// task 3 setup), the playback range 0-30, then the binding baked into a new
// AnimSequence and the pose read back out of it.
//
// The bake runs through USequencerToolsFunctionLibrary::ExportAnimSequence,
// which creates its own ULevelSequencePlayer for the sequence
// (SequencerTools.cpp:352) - no open Sequencer is needed. The only expected
// engine error is the "Can not open Sequencer" log the track creation emits
// (ControlRigSequencerEditorLibrary.cpp:200), same as the task 2/3 tests.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FSequencerBakeToAnimTest,
	"UE.MCP.Editor.Sequencer.BakeToAnim",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FSequencerBakeToAnimTest::RunTest(const FString& Parameters)
{
	ULevelSequence* Sequence = UEMCPTest::CreateTestSequence(TEXT("Seq_Bake"));
	ASkeletalMeshActor* Actor = UEMCPTest::SpawnSkeletalCube(TEXT("UEMCP_BakeCube"));
	TestNotNull(TEXT("test sequence created"), Sequence);
	TestNotNull(TEXT("test skeletal cube spawned"), Actor);
	if (!Sequence || !Actor)
	{
		UEMCPTest::CleanupTestObjects({ Sequence, Actor });
		return true;
	}
	const FString SequencePath = Sequence->GetPathName();
	const FString ActorLabel = Actor->GetActorLabel();

	FMCPHandlerRegistry Registry;
	FSequencerHandlers::RegisterHandlers(Registry);

	UMovieScene* MovieScene = Sequence->GetMovieScene();
	TestNotNull(TEXT("test sequence has a movie scene"), MovieScene);
	if (!MovieScene)
	{
		UEMCPTest::CleanupTestObjects({ Sequence, Actor });
		return true;
	}

	// The bake runs over the sequence's playback range: 0-30 display frames.
	// SetPlaybackRange takes tick-resolution frames (60000/s here), so the 30
	// display frames convert through the sequence's own rates - the same
	// TransformTime conversion the key handlers use (Global Constraints).
	// Passing 30 raw ticks would make the range half a millisecond and the
	// bake would record fewer than 30 frames.
	const FFrameNumber EndTick = FFrameRate::TransformTime(
		FFrameTime(30), MovieScene->GetDisplayRate(), MovieScene->GetTickResolution()).RoundToFrame();
	MovieScene->SetPlaybackRange(TRange<FFrameNumber>(FFrameNumber(0), EndTick));

	// An FK Control Rig track on the cube (the task 2 setup).
	AddExpectedError(
		TEXT("Can not open Sequencer for the LevelSequence"),
		EAutomationExpectedErrorFlags::Contains, /*Occurrences*/ 0);
	const TSharedPtr<FJsonObject> Added = RunBakeHandler(
		Registry, TEXT("add_control_rig_track"), MakeBakeAddRequest(SequencePath, ActorLabel));
	TestTrue(TEXT("add_control_rig_track returns an object"), Added.IsValid());
	if (!Added.IsValid())
	{
		UEMCPTest::CleanupTestObjects({ Sequence, Actor });
		return true;
	}
	{
		bool bSuccess = false;
		Added->TryGetBoolField(TEXT("success"), bSuccess);
		TestTrue(TEXT("add_control_rig_track succeeds"), bSuccess);
		if (!bSuccess)
		{
			UEMCPTest::CleanupTestObjects({ Sequence, Actor });
			return true;
		}
	}

	// The first transform control the FK rig exposes - the root bone's control
	// (the rig's hierarchy follows the skeleton, root first).
	FString ControlName;
	const TSharedPtr<FJsonObject> Listed = RunBakeHandler(
		Registry, TEXT("list_control_rig_controls"), MakeBakeListRequest(SequencePath));
	TestTrue(TEXT("list_control_rig_controls returns an object"), Listed.IsValid());
	if (Listed.IsValid())
	{
		const TArray<TSharedPtr<FJsonValue>>* Controls = nullptr;
		Listed->TryGetArrayField(TEXT("controls"), Controls);
		if (Controls)
		{
			for (const TSharedPtr<FJsonValue>& Item : *Controls)
			{
				const TSharedPtr<FJsonObject>* Entry = nullptr;
				if (!Item->TryGetObject(Entry) || !Entry->IsValid())
				{
					continue;
				}
				FString Type;
				(*Entry)->TryGetStringField(TEXT("type"), Type);
				if (Type == TEXT("Transform") || Type == TEXT("EulerTransform") || Type == TEXT("TransformNoScale"))
				{
					(*Entry)->TryGetStringField(TEXT("name"), ControlName);
					break;
				}
			}
		}
	}
	TestTrue(TEXT("FK rig exposes a transform control"), !ControlName.IsEmpty());
	if (ControlName.IsEmpty())
	{
		UEMCPTest::CleanupTestObjects({ Sequence, Actor });
		return true;
	}

	// The baked animation records bones, not controls: the FK rig names each
	// control <bone>_CONTROL, and GetControlTargetName is the rig's own
	// control-to-bone mapping (FKControlRig.cpp:67-104 - the same call the rig
	// editor's outliner makes to find a control's bone, SControlRigOutliner-
	// .cpp:621). The pose is requested by that bone name, not by the control.
	const FString BoneName = UFKControlRig::GetControlTargetName(
		FName(*ControlName), ERigElementType::Bone).ToString();
	TestFalse(TEXT("the control maps to a bone"), BoneName.IsEmpty());
	if (BoneName.IsEmpty())
	{
		UEMCPTest::CleanupTestObjects({ Sequence, Actor });
		return true;
	}

	// Key the control at frame 0 (location z 0) and frame 30 (location z 50) -
	// the task 3 setup.
	{
		TArray<TSharedPtr<FJsonValue>> Keys;
		Keys.Add(MakeShared<FJsonValueObject>(MakeBakeTransformKey(0.0, 0.0)));
		Keys.Add(MakeShared<FJsonValueObject>(MakeBakeTransformKey(30.0, 50.0)));
		const TSharedPtr<FJsonObject> Response = RunBakeHandler(
			Registry, TEXT("set_control_rig_keys"),
			MakeBakeKeysRequest(SequencePath, ActorLabel, ControlName, Keys));
		TestTrue(TEXT("set_control_rig_keys returns an object"), Response.IsValid());
		if (Response.IsValid())
		{
			bool bSuccess = false;
			Response->TryGetBoolField(TEXT("success"), bSuccess);
			TestTrue(TEXT("set_control_rig_keys succeeds"), bSuccess);
			if (!bSuccess)
			{
				UEMCPTest::CleanupTestObjects({ Sequence, Actor });
				return true;
			}
		}
	}

	// Bake the binding into a new AnimSequence. The export creates its own
	// player for the sequence (SequencerTools.cpp:352) - no open Sequencer and
	// no extra world setup beyond the cube. created == true, and numFrames is
	// read back from the recorded asset: the 0-30 range at 30 fps records 31
	// keys, so 30 frames.
	const FString AnimPath = TEXT("/Game/__UEMCPTest/A_Bake");
	UAnimSequence* BakedAnim = nullptr;
	{
		const TSharedPtr<FJsonObject> Baked = RunBakeHandler(
			Registry, TEXT("bake_sequence_to_anim"), MakeBakeRequest(SequencePath, ActorLabel, AnimPath));
		TestTrue(TEXT("bake_sequence_to_anim returns an object"), Baked.IsValid());
		if (Baked.IsValid())
		{
			bool bSuccess = false;
			Baked->TryGetBoolField(TEXT("success"), bSuccess);
			// On failure, carry the handler's error text in the test message so the
			// next run shows the cause without re-running by hand.
			FString Detail;
			if (!bSuccess)
			{
				FString ErrorText;
				Baked->TryGetStringField(TEXT("error"), ErrorText);
				if (!ErrorText.IsEmpty())
				{
					Detail = FString::Printf(TEXT(" (%s)"), *ErrorText);
				}
			}
			TestTrue(FString::Printf(TEXT("bake succeeds%s"), *Detail), bSuccess);
			if (!bSuccess)
			{
				UEMCPTest::CleanupTestObjects({ Sequence, Actor });
				return true;
			}
			bool bCreated = false;
			Baked->TryGetBoolField(TEXT("created"), bCreated);
			TestTrue(TEXT("bake reports created"), bCreated);
			double NumFrames = 0;
			Baked->TryGetNumberField(TEXT("numFrames"), NumFrames);
			TestTrue(TEXT("bake numFrames >= 30"), NumFrames >= 30.0);
			FString ReturnedAnimPath;
			Baked->TryGetStringField(TEXT("animPath"), ReturnedAnimPath);
			if (!ReturnedAnimPath.IsEmpty())
			{
				BakedAnim = LoadObject<UAnimSequence>(nullptr, *ReturnedAnimPath);
			}
		}
	}

	// Read the baked pose back at frame 30: the root bone's control was keyed
	// to location z 50 there, and the recording is in local space (the
	// default). The FK rig carries the keyed control-local z into the bone's
	// local y (see the check below), so the bone's local y is 50 within the
	// plan's 0.5 tolerance.
	{
		const TSharedPtr<FJsonObject> Pose = RunBakeHandler(
			Registry, TEXT("get_anim_pose"), MakePoseRequest(AnimPath, 30.0, { BoneName }));
		TestTrue(TEXT("get_anim_pose returns an object"), Pose.IsValid());
		if (Pose.IsValid())
		{
			bool bSuccess = false;
			Pose->TryGetBoolField(TEXT("success"), bSuccess);
			TestTrue(TEXT("get_anim_pose succeeds"), bSuccess);
			const TArray<TSharedPtr<FJsonValue>>* Bones = nullptr;
			TestTrue(TEXT("pose carries a bones array"), Pose->TryGetArrayField(TEXT("bones"), Bones));
			if (Bones)
			{
				TestEqual(TEXT("pose returns exactly the requested bone"), Bones->Num(), 1);
				if (Bones->Num() == 1)
				{
					const TSharedPtr<FJsonObject>* Entry = nullptr;
					if ((*Bones)[0]->TryGetObject(Entry) && Entry->IsValid())
					{
						FString Bone;
						TestTrue(
							TEXT("entry reports the bone name"),
							(*Entry)->TryGetStringField(TEXT("bone"), Bone));
						TestEqual(TEXT("entry bone matches the request"), Bone, BoneName);
						const TArray<TSharedPtr<FJsonValue>>* Location = nullptr;
						TestTrue(
							TEXT("entry has a 3-element location"),
							(*Entry)->TryGetArrayField(TEXT("location"), Location) && Location->Num() == 3);
						double Y = 0.0;
						if (Location && Location->Num() == 3 && (*Location)[1].IsValid())
						{
							(*Location)[1]->TryGetNumber(Y);
						}
						// The FK rig composes each bone's local transform from its
						// control as controlLocal * controlOffset (FKControlRig.cpp:
						// 131-136, Replace mode), and this bone's control offset
						// carries the keyed control-local z into the bone's local y:
						// the recorded local position at frame 30 is (0, 50, 0), so
						// the keyed 50 is read back from Y, not Z. The message carries
						// the actual value so a miss is diagnosable without re-running.
						TestTrue(
							FString::Printf(
								TEXT("frame 30 bone location y ~ 50 (tolerance 0.5, got %.2f)"), Y),
							FMath::IsNearlyEqual(Y, 50.0, 0.5));
						const TArray<TSharedPtr<FJsonValue>>* Rotation = nullptr;
						TestTrue(
							TEXT("entry has a 3-element rotation"),
							(*Entry)->TryGetArrayField(TEXT("rotation"), Rotation) && Rotation->Num() == 3);
						const TArray<TSharedPtr<FJsonValue>>* Scale = nullptr;
						TestTrue(
							TEXT("entry has a 3-element scale"),
							(*Entry)->TryGetArrayField(TEXT("scale"), Scale) && Scale->Num() == 3);
					}
				}
				double TotalMatched = -1;
				Pose->TryGetNumberField(TEXT("totalMatched"), TotalMatched);
				TestEqual(TEXT("totalMatched is 1"), static_cast<int32>(TotalMatched), 1);
			}
		}
	}

	// A bone name that is not in the animation is filtered out, not an error:
	// an empty list and totalMatched == 0.
	{
		const TSharedPtr<FJsonObject> Pose = RunBakeHandler(
			Registry, TEXT("get_anim_pose"), MakePoseRequest(AnimPath, 30.0, { TEXT("nope") }));
		TestTrue(TEXT("unknown-bone pose returns an object"), Pose.IsValid());
		if (Pose.IsValid())
		{
			bool bSuccess = true;
			Pose->TryGetBoolField(TEXT("success"), bSuccess);
			TestTrue(TEXT("unknown bone name does not fail the call"), bSuccess);
			const TArray<TSharedPtr<FJsonValue>>* Bones = nullptr;
			TestTrue(
				TEXT("unknown-bone pose carries a bones array"),
				Pose->TryGetArrayField(TEXT("bones"), Bones));
			if (Bones)
			{
				TestEqual(TEXT("unknown bone name matches nothing"), Bones->Num(), 0);
			}
			double TotalMatched = -1;
			Pose->TryGetNumberField(TEXT("totalMatched"), TotalMatched);
			TestEqual(TEXT("totalMatched is 0"), static_cast<int32>(TotalMatched), 0);
		}
	}

	UEMCPTest::CleanupTestObjects({ Sequence, Actor, BakedAnim });
	return true;
}

#endif