// Coverage for add_control_rig_track, list_control_rig_controls and
// set_control_rig_keys (phase 2, tasks 2-3 of the Monolith port plan).
//
// The fixture (SequencerTestFixture.h) builds everything in memory under
// /Game/__UEMCPTest/ from the engine's own SkeletalCube mesh - its skeleton
// carries Bone01/Bone02, so an FK rig bound to it gets one control per bone;
// nothing is saved, and cleanup marks packages garbage with the dirty flag
// cleared (Global Constraints). Helper names here are unique across the test
// suite: the module builds as a unity build and anonymous namespaces merge
// (SequencerBindingTests.cpp already defines RunSequencerHandler,
// ResponseHasTrueFlag and MakeBindingRequest).

#if WITH_DEV_AUTOMATION_TESTS

#include "HandlerRegistry.h"
#include "Handlers/SequencerHandlers.h"
#include "Tests/SequencerTestFixture.h"
#include "Misc/AutomationTest.h"
#include "LevelSequence.h"
#include "MovieScene.h"
#include "MovieSceneTrack.h"
#include "ControlRig.h"
#include "Sequencer/MovieSceneControlRigParameterTrack.h"
#include "Sequencer/MovieSceneControlRigParameterSection.h"

namespace
{
	// Run a handler and unwrap the object response, or nullptr when the
	// response is missing or not an object.
	TSharedPtr<FJsonObject> RunControlRigHandler(
		FMCPHandlerRegistry& Registry, const TCHAR* Method, const TSharedPtr<FJsonObject>& Request)
	{
		const TSharedPtr<FJsonValue> Response = Registry.ExecuteHandler(Method, Request);
		if (Response.IsValid() && Response->Type == EJson::Object)
		{
			return Response->AsObject();
		}
		return nullptr;
	}

	TSharedPtr<FJsonObject> MakeControlRigAddRequest(const FString& SequencePath, const FString& ActorLabel)
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("sequencePath"), SequencePath);
		Request->SetStringField(TEXT("actorLabel"), ActorLabel);
		Request->SetStringField(TEXT("controlRigClass"), TEXT("FKControlRig"));
		return Request;
	}

	TSharedPtr<FJsonObject> MakeControlRigListRequest(const FString& SequencePath)
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("sequencePath"), SequencePath);
		return Request;
	}

	// One {frame, value} key for a transform control: location [0,0,LocationZ]
	// and a zero rotation. scale is left out (the handler defaults it to one).
	TSharedPtr<FJsonObject> MakeControlRigTransformKey(double Frame, double LocationZ)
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

	TSharedPtr<FJsonObject> MakeControlRigKeysRequest(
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

	// The first section of the actor's binding's Control Rig track - the same
	// section set_control_rig_keys keys into. No Sequencer editor involved.
	UMovieSceneControlRigParameterSection* FindTestControlRigSection(
		ULevelSequence* Sequence, const FString& ActorLabel)
	{
		FString Error;
		const FGuid BindingGuid = FSequencerHandlers::ResolveBinding(
			Sequence, ActorLabel, FString(), /*bCreate*/ false, Error);
		if (!BindingGuid.IsValid())
		{
			return nullptr;
		}
		UMovieScene* MovieScene = Sequence->GetMovieScene();
		if (!MovieScene)
		{
			return nullptr;
		}
		for (UMovieSceneTrack* Track : MovieScene->FindTracks(
			UMovieSceneControlRigParameterTrack::StaticClass(), BindingGuid))
		{
			auto* RigTrack = Cast<UMovieSceneControlRigParameterTrack>(Track);
			if (!RigTrack)
			{
				continue;
			}
			const TArray<UMovieSceneSection*>& Sections = RigTrack->GetAllSections();
			if (Sections.Num() > 0)
			{
				return Cast<UMovieSceneControlRigParameterSection>(Sections[0]);
			}
		}
		return nullptr;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FSequencerControlRigTrackTest,
	"UE.MCP.Editor.Sequencer.ControlRigTrack",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FSequencerControlRigTrackTest::RunTest(const FString& Parameters)
{
	ULevelSequence* Sequence = UEMCPTest::CreateTestSequence(TEXT("Seq_ControlRig"));
	TestNotNull(TEXT("test sequence created"), Sequence);
	ASkeletalMeshActor* Actor = UEMCPTest::SpawnSkeletalCube(TEXT("UEMCP_CRCube"));
	TestNotNull(TEXT("test skeletal cube spawned"), Actor);
	if (!Sequence || !Actor)
	{
		UEMCPTest::CleanupTestObjects({ Sequence, Actor });
		return true;
	}

	FMCPHandlerRegistry Registry;
	FSequencerHandlers::RegisterHandlers(Registry);

	UMovieScene* MovieScene = Sequence->GetMovieScene();
	TestNotNull(TEXT("test sequence has a movie scene"), MovieScene);
	if (!MovieScene)
	{
		UEMCPTest::CleanupTestObjects({ Sequence, Actor });
		return true;
	}

	// Round 1: add the FK Control Rig track. The binding is created on demand,
	// the rig is bound to the cube's skeletal mesh component, and the response
	// reports the controls the rig really has.
	//
	// The sequence is not open in Sequencer, so the engine logs an error while
	// looking for its editor (ControlRigSequencerEditorLibrary.cpp:200). The
	// track is still created, every UI call is guarded, so expect that error
	// rather than letting the expected log fail the test.
	AddExpectedError(
		TEXT("Can not open Sequencer for the LevelSequence"),
		EAutomationExpectedErrorFlags::Contains, /*Occurrences*/ 0);
	const TSharedPtr<FJsonObject> First = RunControlRigHandler(
		Registry, TEXT("add_control_rig_track"),
		MakeControlRigAddRequest(Sequence->GetPathName(), TEXT("UEMCP_CRCube")));
	TestTrue(TEXT("first add returns an object"), First.IsValid());
	int32 ControlCount = 0;
	if (First.IsValid())
	{
		bool bSuccess = false;
		First->TryGetBoolField(TEXT("success"), bSuccess);
		TestTrue(TEXT("first add succeeds"), bSuccess);
		if (bSuccess)
		{
			// existed defaults to true so a missing field fails the check.
			bool bExisted = true;
			First->TryGetBoolField(TEXT("existed"), bExisted);
			TestFalse(TEXT("first add is not marked existed"), bExisted);
			FString TrackName;
			TestTrue(
				TEXT("first add reports a track name"),
				First->TryGetStringField(TEXT("trackName"), TrackName) && !TrackName.IsEmpty());
			double ControlCountValue = 0;
			TestTrue(
				TEXT("first add reports a control count"),
				First->TryGetNumberField(TEXT("controlCount"), ControlCountValue));
			ControlCount = static_cast<int32>(ControlCountValue);
			TestTrue(TEXT("the FK rig has controls"), ControlCount > 0);
		}
	}

	// The actor's binding exists and carries exactly one Control Rig track.
	FString ResolveError;
	const FGuid BindingGuid = FSequencerHandlers::ResolveBinding(
		Sequence, TEXT("UEMCP_CRCube"), TEXT(""), /*bCreate*/ false, ResolveError);
	TestTrue(TEXT("actor binding resolves"), BindingGuid.IsValid());
	if (BindingGuid.IsValid())
	{
		const TArray<UMovieSceneTrack*> RigTracks = MovieScene->FindTracks(
			UMovieSceneControlRigParameterTrack::StaticClass(), BindingGuid, NAME_None);
		TestEqual(TEXT("binding carries one Control Rig track"), RigTracks.Num(), 1);
	}

	// Round 2: the same call again answers existed and adds no second track
	// (Review Focus).
	const TSharedPtr<FJsonObject> Second = RunControlRigHandler(
		Registry, TEXT("add_control_rig_track"),
		MakeControlRigAddRequest(Sequence->GetPathName(), TEXT("UEMCP_CRCube")));
	TestTrue(TEXT("repeat add returns an object"), Second.IsValid());
	if (Second.IsValid())
	{
		bool bSuccess = false;
		Second->TryGetBoolField(TEXT("success"), bSuccess);
		TestTrue(TEXT("repeat add succeeds"), bSuccess);
		// existed defaults to false so a missing field fails the check.
		bool bExisted = false;
		Second->TryGetBoolField(TEXT("existed"), bExisted);
		TestTrue(TEXT("repeat add is marked existed"), bExisted);
	}
	if (BindingGuid.IsValid())
	{
		const TArray<UMovieSceneTrack*> RigTracks = MovieScene->FindTracks(
			UMovieSceneControlRigParameterTrack::StaticClass(), BindingGuid, NAME_None);
		TestEqual(TEXT("repeat add did not grow the tracks"), RigTracks.Num(), 1);
	}

	// Round 3: list the controls - totalMatched is the count the add reported,
	// and every entry carries a name and a type.
	const TSharedPtr<FJsonObject> Listed = RunControlRigHandler(
		Registry, TEXT("list_control_rig_controls"),
		MakeControlRigListRequest(Sequence->GetPathName()));
	TestTrue(TEXT("list returns an object"), Listed.IsValid());
	if (Listed.IsValid())
	{
		bool bSuccess = false;
		Listed->TryGetBoolField(TEXT("success"), bSuccess);
		TestTrue(TEXT("list succeeds"), bSuccess);
		double TotalMatched = 0;
		TestTrue(
			TEXT("list reports totalMatched"),
			Listed->TryGetNumberField(TEXT("totalMatched"), TotalMatched));
		TestEqual(
			TEXT("list totalMatched equals the added control count"),
			static_cast<int32>(TotalMatched), ControlCount);
		const TArray<TSharedPtr<FJsonValue>>* Controls = nullptr;
		TestTrue(TEXT("list carries a controls array"), Listed->TryGetArrayField(TEXT("controls"), Controls));
		if (Controls)
		{
			TestEqual(TEXT("list returns every control"), Controls->Num(), ControlCount);
			for (const TSharedPtr<FJsonValue>& Value : *Controls)
			{
				const TSharedPtr<FJsonObject>* Item = nullptr;
				TestTrue(TEXT("control entry is an object"), Value->TryGetObject(Item) && Item->IsValid());
				if (Item && Item->IsValid())
				{
					FString Name;
					FString Type;
					TestTrue(
						TEXT("control entry has a name"),
						(*Item)->TryGetStringField(TEXT("name"), Name) && !Name.IsEmpty());
					TestTrue(
						TEXT("control entry has a type"),
						(*Item)->TryGetStringField(TEXT("type"), Type) && !Type.IsEmpty());
				}
			}
		}
	}

	// Round 4: maxResults=1 pages a single control; hasMore and nextOffset say
	// whether the walk continues (Global Constraints pagination).
	TSharedPtr<FJsonObject> PageRequest = MakeControlRigListRequest(Sequence->GetPathName());
	PageRequest->SetNumberField(TEXT("maxResults"), 1);
	const TSharedPtr<FJsonObject> Page = RunControlRigHandler(
		Registry, TEXT("list_control_rig_controls"), PageRequest);
	TestTrue(TEXT("page returns an object"), Page.IsValid());
	if (Page.IsValid())
	{
		bool bSuccess = false;
		Page->TryGetBoolField(TEXT("success"), bSuccess);
		TestTrue(TEXT("page succeeds"), bSuccess);
		const TArray<TSharedPtr<FJsonValue>>* PageControls = nullptr;
		TestTrue(TEXT("page carries a controls array"), Page->TryGetArrayField(TEXT("controls"), PageControls));
		if (PageControls)
		{
			TestEqual(TEXT("page returns exactly one control"), PageControls->Num(), 1);
		}
		// hasMore says whether the walk continues: true exactly when more
		// controls remain past this one (ControlCount > 1).
		const bool bExpectedHasMore = ControlCount > 1;
		bool bHasMore = !bExpectedHasMore;
		Page->TryGetBoolField(TEXT("hasMore"), bHasMore);
		TestEqual(TEXT("hasMore matches controlCount > 1"), bHasMore, bExpectedHasMore);
		if (bExpectedHasMore)
		{
			double NextOffset = 0;
			TestTrue(TEXT("page reports nextOffset"), Page->TryGetNumberField(TEXT("nextOffset"), NextOffset));
			TestEqual(TEXT("nextOffset is 1"), static_cast<int32>(NextOffset), 1);
		}
	}

	UEMCPTest::CleanupTestObjects({ Sequence, Actor });
	return true;
}

// set_control_rig_keys (phase 2, task 3): key a Control Rig control at frames
// and read the keyed values back. An FK rig on the cube exposes EulerTransform
// controls; the test keys the first transform control at frame 0 and frame 30
// and checks the read-back, then checks that an unknown control name and a
// wrong-typed value (a float into a transform control) both answer failure and
// leave the sequence untouched (Review Focus).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FSequencerControlRigKeysTest,
	"UE.MCP.Editor.Sequencer.ControlRigKeys",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FSequencerControlRigKeysTest::RunTest(const FString& Parameters)
{
	ULevelSequence* Sequence = UEMCPTest::CreateTestSequence(TEXT("Seq_ControlRigKeys"));
	ASkeletalMeshActor* Actor = UEMCPTest::SpawnSkeletalCube(TEXT("UEMCP_CRKeysCube"));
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

	// An FK Control Rig track on the cube (the task 2 setup). Keying needs the
	// track to exist so the section has somewhere to put the key. The sequence
	// is not open in Sequencer here either, so the engine logs the same "Can
	// not open Sequencer" error while the track is added.
	AddExpectedError(
		TEXT("Can not open Sequencer for the LevelSequence"),
		EAutomationExpectedErrorFlags::Contains, /*Occurrences*/ 0);
	const TSharedPtr<FJsonObject> Added = RunControlRigHandler(
		Registry, TEXT("add_control_rig_track"), MakeControlRigAddRequest(SequencePath, ActorLabel));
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

	// The first transform control the FK rig exposes. FK bones become
	// EulerTransform controls, so this is normally an EulerTransform.
	FString ControlName;
	FString ControlType;
	const TSharedPtr<FJsonObject> Listed = RunControlRigHandler(
		Registry, TEXT("list_control_rig_controls"), MakeControlRigListRequest(SequencePath));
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
					ControlType = Type;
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

	// Key the control at frame 0 (location z 0) and frame 30 (location z 50).
	// The response reads each value back through the section's Evaluate, so
	// frame 30 must report z ~ 50 and frame 0 z ~ 0 (Global Constraints: the
	// response carries the state after the write, not the params).
	{
		TArray<TSharedPtr<FJsonValue>> Keys;
		Keys.Add(MakeShared<FJsonValueObject>(MakeControlRigTransformKey(0.0, 0.0)));
		Keys.Add(MakeShared<FJsonValueObject>(MakeControlRigTransformKey(30.0, 50.0)));
		const TSharedPtr<FJsonObject> Response = RunControlRigHandler(
			Registry, TEXT("set_control_rig_keys"), MakeControlRigKeysRequest(SequencePath, ActorLabel, ControlName, Keys));
		TestTrue(TEXT("set_control_rig_keys returns an object"), Response.IsValid());
		if (Response.IsValid())
		{
			bool bSuccess = false;
			Response->TryGetBoolField(TEXT("success"), bSuccess);
			// On failure, carry the handler's error text in the test message so the
			// next run shows the cause without re-running by hand.
			FString Detail;
			if (!bSuccess)
			{
				FString ErrorText;
				Response->TryGetStringField(TEXT("error"), ErrorText);
				if (!ErrorText.IsEmpty())
				{
					Detail = FString::Printf(TEXT(" (%s)"), *ErrorText);
				}
			}
			TestTrue(FString::Printf(TEXT("set_control_rig_keys succeeds%s"), *Detail), bSuccess);

			const TArray<TSharedPtr<FJsonValue>>* ResponseKeys = nullptr;
			TestTrue(TEXT("response carries a keys array"), Response->TryGetArrayField(TEXT("keys"), ResponseKeys));
			double Frame0Z = -1.0;
			double Frame30Z = -1.0;
			bool bFoundFrame0 = false;
			bool bFoundFrame30 = false;
			if (ResponseKeys)
			{
				for (const TSharedPtr<FJsonValue>& Item : *ResponseKeys)
				{
					const TSharedPtr<FJsonObject>* Entry = nullptr;
					if (!Item->TryGetObject(Entry) || !Entry->IsValid())
					{
						continue;
					}
					double Frame = 0;
					(*Entry)->TryGetNumberField(TEXT("frame"), Frame);
					const TSharedPtr<FJsonValue> Value = (*Entry)->TryGetField(TEXT("value"));
					const TSharedPtr<FJsonObject>* ValueObject = nullptr;
					if (!Value.IsValid() || !Value->TryGetObject(ValueObject) || !ValueObject->IsValid())
					{
						continue;
					}
					const TArray<TSharedPtr<FJsonValue>>* Location = nullptr;
					if (!(*ValueObject)->TryGetArrayField(TEXT("location"), Location) || Location->Num() != 3)
					{
						continue;
					}
					double Z = 0;
					if ((*Location)[2].IsValid() && (*Location)[2]->TryGetNumber(Z))
					{
						if (FMath::IsNearlyZero(Frame)) { Frame0Z = Z; bFoundFrame0 = true; }
						else if (FMath::IsNearlyEqual(Frame, 30.0)) { Frame30Z = Z; bFoundFrame30 = true; }
					}
				}
			}
			TestTrue(TEXT("read-back has frame 0"), bFoundFrame0);
			TestTrue(TEXT("read-back has frame 30"), bFoundFrame30);
			TestTrue(TEXT("frame 30 location z ~ 50"), FMath::IsNearlyEqual(Frame30Z, 50.0, 0.01));
			TestTrue(TEXT("frame 0 location z ~ 0"), FMath::IsNearlyZero(Frame0Z, 0.01));
		}
	}

	// An unknown control name answers failure (the handler adds a suggestNames
	// hint to the message; the test only checks the failure).
	{
		TArray<TSharedPtr<FJsonValue>> Keys;
		Keys.Add(MakeShared<FJsonValueObject>(MakeControlRigTransformKey(0.0, 0.0)));
		const TSharedPtr<FJsonObject> Response = RunControlRigHandler(
			Registry, TEXT("set_control_rig_keys"), MakeControlRigKeysRequest(SequencePath, ActorLabel, TEXT("nope"), Keys));
		TestTrue(TEXT("unknown control returns an object"), Response.IsValid());
		if (Response.IsValid())
		{
			bool bSuccess = true;
			Response->TryGetBoolField(TEXT("success"), bSuccess);
			TestFalse(TEXT("unknown control name fails"), bSuccess);
		}
	}

	// A float value into the transform control is a type error: failure, and no
	// key is set (the handler validates every key before writing any).
	{
		TSharedPtr<FJsonObject> BadKey = MakeShared<FJsonObject>();
		BadKey->SetNumberField(TEXT("frame"), 0.0);
		BadKey->SetNumberField(TEXT("value"), 1.0);
		TArray<TSharedPtr<FJsonValue>> Keys;
		Keys.Add(MakeShared<FJsonValueObject>(BadKey));
		const TSharedPtr<FJsonObject> Response = RunControlRigHandler(
			Registry, TEXT("set_control_rig_keys"), MakeControlRigKeysRequest(SequencePath, ActorLabel, ControlName, Keys));
		TestTrue(TEXT("wrong-typed value returns an object"), Response.IsValid());
		if (Response.IsValid())
		{
			bool bSuccess = true;
			Response->TryGetBoolField(TEXT("success"), bSuccess);
			TestFalse(TEXT("float value into transform control fails"), bSuccess);
		}
	}

	// Re-read frame 0 through the section's Evaluate: the failed write above
	// left the keyed value untouched (location z still ~ 0, not 1.0). Frame 0
	// is frame 0 at any rate, so no display/tick conversion is needed here.
	{
		UMovieSceneControlRigParameterSection* Section = FindTestControlRigSection(Sequence, ActorLabel);
		TestTrue(TEXT("the binding carries the control rig section"), Section != nullptr);
		if (Section)
		{
			const FFrameTime Frame0(FFrameNumber(0));
			const FName ControlFName(*ControlName);
			FVector Location = FVector::ZeroVector;
			bool bEvaluated = false;
			if (ControlType == TEXT("EulerTransform") || ControlType == TEXT("Transform") || ControlType == TEXT("TransformNoScale"))
			{
				const TOptional<FEulerTransform> Value = Section->EvaluateTransformParameter(Frame0, ControlFName);
				bEvaluated = Value.IsSet();
				if (bEvaluated)
				{
					Location = Value.GetValue().Location;
				}
			}
			else
			{
				const TOptional<FVector> Value = Section->EvaluateVectorParameter(Frame0, ControlFName);
				bEvaluated = Value.IsSet();
				if (bEvaluated)
				{
					Location = Value.GetValue();
				}
			}
			TestTrue(TEXT("frame 0 evaluates from the section"), bEvaluated);
			TestTrue(TEXT("frame 0 unchanged after the failed write (location z ~ 0)"),
				FMath::IsNearlyZero(Location.Z, 0.01));
		}
	}

	UEMCPTest::CleanupTestObjects({ Sequence, Actor });
	return true;
}

#endif
