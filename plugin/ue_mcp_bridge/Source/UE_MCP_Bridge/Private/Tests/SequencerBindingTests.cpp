// Coverage for add_sequence_binding and the animationPath parameter of
// add_sequence_section (phase 2, task 1 of the Monolith port plan).
//
// The fixture (SequencerTestFixture.h) builds everything in memory under
// /Game/__UEMCPTest/ from the engine's own SkeletalCube mesh; nothing is
// saved and cleanup marks packages garbage with the dirty flag cleared
// (Global Constraints). Helper names here are unique across the test suite:
// the module builds as a unity build and anonymous namespaces merge.

#if WITH_DEV_AUTOMATION_TESTS

#include "HandlerRegistry.h"
#include "Handlers/SequencerHandlers.h"
#include "Tests/SequencerTestFixture.h"
#include "Misc/AutomationTest.h"
#include "Animation/AnimSequence.h"
#include "Animation/AnimSequenceBase.h"
#include "Components/SkeletalMeshComponent.h"
#include "Engine/SkeletalMesh.h"
#include "LevelSequence.h"
#include "MovieScene.h"
#include "Sections/MovieSceneSkeletalAnimationSection.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"

namespace
{
	// Run a handler and unwrap the object response, or nullptr when the
	// response is missing or not an object.
	TSharedPtr<FJsonObject> RunSequencerHandler(
		FMCPHandlerRegistry& Registry, const TCHAR* Method, const TSharedPtr<FJsonObject>& Request)
	{
		const TSharedPtr<FJsonValue> Response = Registry.ExecuteHandler(Method, Request);
		if (Response.IsValid() && Response->Type == EJson::Object)
		{
			return Response->AsObject();
		}
		return nullptr;
	}

	// True when the response carries the given boolean flag as true. A missing
	// field counts as not-true; TryGetBoolField avoids the warning GetBoolField
	// logs for a field that was never set.
	bool ResponseHasTrueFlag(const TSharedPtr<FJsonObject>& Obj, const TCHAR* Field)
	{
		bool bValue = false;
		return Obj->TryGetBoolField(Field, bValue) && bValue;
	}

	TSharedPtr<FJsonObject> MakeBindingRequest(const FString& SequencePath, const FString& ActorLabel)
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("sequencePath"), SequencePath);
		Request->SetStringField(TEXT("actorLabel"), ActorLabel);
		return Request;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FSequencerAddBindingTest,
	"UE.MCP.Editor.Sequencer.AddBinding",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FSequencerAddBindingTest::RunTest(const FString& Parameters)
{
	ULevelSequence* Sequence = UEMCPTest::CreateTestSequence(TEXT("Seq_AddBinding"));
	TestNotNull(TEXT("test sequence created"), Sequence);
	ASkeletalMeshActor* Actor = UEMCPTest::SpawnSkeletalCube(TEXT("UEMCP_BindCube"));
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

	// The component name comes off the actor's component, as the plan says.
	USkeletalMeshComponent* MeshComponent = Actor->FindComponentByClass<USkeletalMeshComponent>();
	TestNotNull(TEXT("skeletal cube has a skeletal mesh component"), MeshComponent);
	if (!MeshComponent)
	{
		UEMCPTest::CleanupTestObjects({ Sequence, Actor });
		return true;
	}

	// Round 1: bind the actor. A possessable appears, the response says
	// created, and the guid addresses it.
	const TSharedPtr<FJsonObject> First = RunSequencerHandler(
		Registry, TEXT("add_sequence_binding"), MakeBindingRequest(Sequence->GetPathName(), TEXT("UEMCP_BindCube")));
	TestTrue(TEXT("first bind returns an object"), First.IsValid());
	FGuid ActorGuid;
	if (First.IsValid())
	{
		TestTrue(TEXT("first bind succeeds"), First->GetBoolField(TEXT("success")));
		TestFalse(TEXT("first bind is not marked existed"), ResponseHasTrueFlag(First, TEXT("existed")));
		const FString GuidString = First->GetStringField(TEXT("guid"));
		TestTrue(TEXT("first bind guid parses"), FGuid::Parse(GuidString, ActorGuid));
		TestTrue(TEXT("first bind guid is valid"), ActorGuid.IsValid());
		TestNotNull(TEXT("first bind possessable exists"), MovieScene->FindPossessable(ActorGuid));
		TestEqual(TEXT("first bind reports the actor label"), First->GetStringField(TEXT("name")), FString(TEXT("UEMCP_BindCube")));
	}
	const int32 CountAfterFirst = MovieScene->GetPossessableCount();
	TestEqual(TEXT("first bind added exactly one possessable"), CountAfterFirst, 1);

	// Round 2: the same call again answers existed with the same guid, and no
	// second possessable appears (Review Focus).
	const TSharedPtr<FJsonObject> Second = RunSequencerHandler(
		Registry, TEXT("add_sequence_binding"), MakeBindingRequest(Sequence->GetPathName(), TEXT("UEMCP_BindCube")));
	TestTrue(TEXT("repeat bind returns an object"), Second.IsValid());
	if (Second.IsValid())
	{
		TestTrue(TEXT("repeat bind succeeds"), Second->GetBoolField(TEXT("success")));
		TestTrue(TEXT("repeat bind is marked existed"), ResponseHasTrueFlag(Second, TEXT("existed")));
		TestTrue(TEXT("repeat bind keeps the same guid"), Second->GetStringField(TEXT("guid")) == ActorGuid.ToString());
	}
	TestEqual(TEXT("repeat bind did not grow the possessables"), MovieScene->GetPossessableCount(), CountAfterFirst);

	// Round 3: a component binding is a child possessable under the actor's.
	TSharedPtr<FJsonObject> ComponentRequest = MakeBindingRequest(Sequence->GetPathName(), TEXT("UEMCP_BindCube"));
	ComponentRequest->SetStringField(TEXT("componentName"), MeshComponent->GetName());
	const TSharedPtr<FJsonObject> WithComponent = RunSequencerHandler(
		Registry, TEXT("add_sequence_binding"), ComponentRequest);
	TestTrue(TEXT("component bind returns an object"), WithComponent.IsValid());
	if (WithComponent.IsValid())
	{
		TestTrue(TEXT("component bind succeeds"), WithComponent->GetBoolField(TEXT("success")));
		const FString ComponentGuidString = WithComponent->GetStringField(TEXT("guid"));
		FGuid ComponentGuid;
		TestTrue(TEXT("component bind guid parses"), FGuid::Parse(ComponentGuidString, ComponentGuid));
		TestNotNull(TEXT("component bind possessable exists"), MovieScene->FindPossessable(ComponentGuid));
		TestTrue(
			TEXT("component binding's parent is the actor binding"),
			WithComponent->GetStringField(TEXT("parentGuid")) == ActorGuid.ToString());
		const FMovieScenePossessable* ComponentPossessable = MovieScene->FindPossessable(ComponentGuid);
		TestTrue(TEXT("possessable parent matches the response"), ComponentPossessable && ComponentPossessable->GetParent() == ActorGuid);
	}
	TestEqual(TEXT("component bind added one more possessable"), MovieScene->GetPossessableCount(), CountAfterFirst + 1);

	// Round 4: a label that matches no actor fails and names what was searched
	// (Review Focus).
	const TSharedPtr<FJsonObject> Missing = RunSequencerHandler(
		Registry, TEXT("add_sequence_binding"), MakeBindingRequest(Sequence->GetPathName(), TEXT("UEMCP_NoSuchCube")));
	TestTrue(TEXT("missing actor bind returns an object"), Missing.IsValid());
	if (Missing.IsValid())
	{
		TestFalse(TEXT("missing actor bind is unsuccessful"), Missing->GetBoolField(TEXT("success")));
		TestTrue(
			TEXT("missing actor error names the searched label"),
			Missing->GetStringField(TEXT("error")).Contains(TEXT("UEMCP_NoSuchCube")));
	}
	TestEqual(TEXT("missing actor bind added no possessable"), MovieScene->GetPossessableCount(), CountAfterFirst + 1);

	// Round 5: a component the actor does not have fails and names it, and
	// creates nothing - not even the actor's binding (Review Focus). The second
	// cube has no binding yet, so any possessable appearing would prove the
	// half-created state the handler must not leave behind.
	ASkeletalMeshActor* SecondActor = UEMCPTest::SpawnSkeletalCube(TEXT("UEMCP_BindCube2"));
	TestNotNull(TEXT("second skeletal cube spawned"), SecondActor);
	if (SecondActor)
	{
		TSharedPtr<FJsonObject> BadComponentRequest = MakeBindingRequest(Sequence->GetPathName(), TEXT("UEMCP_BindCube2"));
		BadComponentRequest->SetStringField(TEXT("componentName"), TEXT("NoSuchComponent"));
		const TSharedPtr<FJsonObject> BadComponent = RunSequencerHandler(
			Registry, TEXT("add_sequence_binding"), BadComponentRequest);
		TestTrue(TEXT("missing component bind returns an object"), BadComponent.IsValid());
		if (BadComponent.IsValid())
		{
			TestFalse(TEXT("missing component bind is unsuccessful"), BadComponent->GetBoolField(TEXT("success")));
			TestTrue(
				TEXT("missing component error names the searched component"),
				BadComponent->GetStringField(TEXT("error")).Contains(TEXT("NoSuchComponent")));
		}
		TestEqual(TEXT("missing component bind created no possessable"), MovieScene->GetPossessableCount(), CountAfterFirst + 1);
	}

	UEMCPTest::CleanupTestObjects({ Sequence, Actor, SecondActor });
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FSequencerSkeletalAnimSectionTest,
	"UE.MCP.Editor.Sequencer.SkeletalAnimSection",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FSequencerSkeletalAnimSectionTest::RunTest(const FString& Parameters)
{
	ULevelSequence* Sequence = UEMCPTest::CreateTestSequence(TEXT("Seq_SkeletalAnim"));
	TestNotNull(TEXT("test sequence created"), Sequence);
	ASkeletalMeshActor* Actor = UEMCPTest::SpawnSkeletalCube(TEXT("UEMCP_AnimCube"));
	TestNotNull(TEXT("test skeletal cube spawned"), Actor);
	if (!Sequence || !Actor)
	{
		UEMCPTest::CleanupTestObjects({ Sequence, Actor });
		return true;
	}

	FMCPHandlerRegistry Registry;
	FSequencerHandlers::RegisterHandlers(Registry);

	// Bind the cube and give the binding a SkeletalAnimation track.
	const TSharedPtr<FJsonObject> Bound = RunSequencerHandler(
		Registry, TEXT("add_sequence_binding"), MakeBindingRequest(Sequence->GetPathName(), TEXT("UEMCP_AnimCube")));
	TestTrue(TEXT("bind succeeds"), Bound.IsValid() && Bound->GetBoolField(TEXT("success")));

	TSharedPtr<FJsonObject> TrackRequest = MakeShared<FJsonObject>();
	TrackRequest->SetStringField(TEXT("assetPath"), Sequence->GetPathName());
	TrackRequest->SetStringField(TEXT("trackType"), TEXT("SkeletalAnimation"));
	TrackRequest->SetStringField(TEXT("actorLabel"), TEXT("UEMCP_AnimCube"));
	const TSharedPtr<FJsonObject> TrackAdded = RunSequencerHandler(
		Registry, TEXT("add_sequence_track"), TrackRequest);
	TestTrue(TEXT("track add succeeds"), TrackAdded.IsValid() && TrackAdded->GetBoolField(TEXT("success")));

	// An in-memory AnimSequence under the SkeletalCube's skeleton - any
	// animation will do, the handler only stores the reference.
	UAnimSequence* Animation = nullptr;
	USkeletalMeshComponent* MeshComponent = Actor->FindComponentByClass<USkeletalMeshComponent>();
	USkeleton* Skeleton = MeshComponent && MeshComponent->GetSkeletalMeshAsset()
		? MeshComponent->GetSkeletalMeshAsset()->GetSkeleton()
		: nullptr;
	if (Skeleton)
	{
		UPackage* AnimPackage = CreatePackage(TEXT("/Game/__UEMCPTest/A_SkeletalAnim"));
		if (AnimPackage)
		{
			Animation = NewObject<UAnimSequence>(
				AnimPackage, UAnimSequence::StaticClass(), TEXT("A_SkeletalAnim"), RF_Public | RF_Standalone);
			if (Animation)
			{
				Animation->SetSkeleton(Skeleton);
			}
		}
	}
	TestNotNull(TEXT("test animation created"), Animation);
	if (!Animation)
	{
		UEMCPTest::CleanupTestObjects({ Sequence, Actor });
		return true;
	}

	// add_sequence_section with animationPath: the section plays the
	// animation, and the response reports the path read back from the section.
	TSharedPtr<FJsonObject> SectionRequest = MakeShared<FJsonObject>();
	SectionRequest->SetStringField(TEXT("sequencePath"), Sequence->GetPathName());
	SectionRequest->SetStringField(TEXT("trackType"), TEXT("SkeletalAnimation"));
	SectionRequest->SetStringField(TEXT("actorLabel"), TEXT("UEMCP_AnimCube"));
	SectionRequest->SetStringField(TEXT("animationPath"), Animation->GetPathName());
	const TSharedPtr<FJsonObject> SectionAdded = RunSequencerHandler(
		Registry, TEXT("add_sequence_section"), SectionRequest);
	TestTrue(TEXT("section add returns an object"), SectionAdded.IsValid());
	if (SectionAdded.IsValid())
	{
		TestTrue(TEXT("section add succeeds"), SectionAdded->GetBoolField(TEXT("success")));
		TestEqual(
			TEXT("section response reports the animation path read back"),
			SectionAdded->GetStringField(TEXT("animationPath")),
			Animation->GetPathName());
	}

	// The section really carries the animation.
	UMovieScene* MovieScene = Sequence->GetMovieScene();
	bool bSectionHasAnimation = false;
	if (MovieScene)
	{
		for (int32 i = 0; i < MovieScene->GetPossessableCount(); ++i)
		{
			const FMovieScenePossessable& Possessable = MovieScene->GetPossessable(i);
			const FMovieSceneBinding* Binding = MovieScene->FindBinding(Possessable.GetGuid());
			if (!Binding)
			{
				continue;
			}
			for (UMovieSceneTrack* Track : Binding->GetTracks())
			{
				if (!Track)
				{
					continue;
				}
				for (UMovieSceneSection* Section : Track->GetAllSections())
				{
					if (UMovieSceneSkeletalAnimationSection* AnimSection = Cast<UMovieSceneSkeletalAnimationSection>(Section))
					{
						if (AnimSection->Params.Animation == Animation)
						{
							bSectionHasAnimation = true;
						}
					}
				}
			}
		}
	}
	TestTrue(TEXT("the created skeletal section carries the animation"), bSectionHasAnimation);

	UEMCPTest::CleanupTestObjects({ Sequence, Actor, Animation });
	return true;
}

#endif