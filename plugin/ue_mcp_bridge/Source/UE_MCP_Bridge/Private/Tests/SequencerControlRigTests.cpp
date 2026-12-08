// Coverage for add_control_rig_track and list_control_rig_controls
// (phase 2, task 2 of the Monolith port plan).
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
#include "Sequencer/MovieSceneControlRigParameterTrack.h"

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

#endif