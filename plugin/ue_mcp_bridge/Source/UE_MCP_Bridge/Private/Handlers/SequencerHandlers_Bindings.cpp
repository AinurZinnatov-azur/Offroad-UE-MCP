// add_sequence_binding and the ResolveBinding helper it shares with the
// Control Rig / bake actions (phase 2 of the Monolith port plan).
//
// A binding in a Level Sequence is a possessable on the sequence's
// MovieScene. An actor binding possesses the actor; a component binding is a
// child possessable under the actor's, created through
// FMovieScenePossessable::SetParent after UMovieScene::AddPossessable - the
// same shape Sequencer itself produces when a component is added to a binding.

#include "SequencerHandlers.h"
#include "HandlerUtils.h"

#include "ScopedTransaction.h"
#include "Editor.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "Components/ActorComponent.h"
#include "LevelSequence.h"
#include "MovieScene.h"
#include "MovieScenePossessable.h"

FGuid FSequencerHandlers::ResolveBinding(
	ULevelSequence* Sequence,
	const FString& ActorLabel,
	const FString& ComponentName,
	bool bCreate,
	FString& OutError)
{
	OutError.Reset();
	if (!Sequence)
	{
		OutError = TEXT("Sequence is null");
		return FGuid();
	}
	UMovieScene* MovieScene = Sequence->GetMovieScene();
	if (!MovieScene)
	{
		OutError = TEXT("Sequence has no MovieScene");
		return FGuid();
	}

	UWorld* World = GetEditorWorld();
	if (!World)
	{
		OutError = TEXT("No editor world available");
		return FGuid();
	}

	AActor* TargetActor = FindActorByLabel(World, ActorLabel);
	if (!TargetActor)
	{
		OutError = FString::Printf(TEXT("Actor not found: %s"), *ActorLabel);
		return FGuid();
	}

	// Resolve the component before creating anything: a miss must not leave
	// the actor's binding behind (Review Focus - "the binding is not created").
	UActorComponent* TargetComponent = nullptr;
	if (!ComponentName.IsEmpty())
	{
		TInlineComponentArray<UActorComponent*> Components(TargetActor);
		for (UActorComponent* Component : Components)
		{
			if (Component && Component->GetName() == ComponentName)
			{
				TargetComponent = Component;
				break;
			}
		}
		if (!TargetComponent)
		{
			OutError = FString::Printf(TEXT("Component not found: %s (on actor %s)"), *ComponentName, *ActorLabel);
			return FGuid();
		}
	}

	// The actor's possessable: an existing one whose name is the label or the
	// actor's internal name, the same match the other sequencer actions use.
	FGuid ActorGuid;
	bool bFoundActorBinding = false;
	for (int32 i = 0; i < MovieScene->GetPossessableCount(); ++i)
	{
		const FMovieScenePossessable& Possessable = MovieScene->GetPossessable(i);
		if (Possessable.GetName() == ActorLabel || Possessable.GetName() == TargetActor->GetName())
		{
			ActorGuid = Possessable.GetGuid();
			bFoundActorBinding = true;
			break;
		}
	}
	if (!bFoundActorBinding)
	{
		if (!bCreate)
		{
			OutError = FString::Printf(TEXT("Binding not found for actor: %s"), *ActorLabel);
			return FGuid();
		}
		FScopedTransaction Transaction(NSLOCTEXT("UEMCPBridge", "SequencerBindActor", "Sequencer: bind actor to sequence"));
		ActorGuid = MovieScene->AddPossessable(ActorLabel, TargetActor->GetClass());
		Sequence->BindPossessableObject(ActorGuid, *TargetActor, World);
	}

	if (ComponentName.IsEmpty())
	{
		return ActorGuid;
	}

	// The component's possessable, a child of the actor binding.
	FGuid ComponentGuid;
	bool bFoundComponentBinding = false;
	for (int32 i = 0; i < MovieScene->GetPossessableCount(); ++i)
	{
		const FMovieScenePossessable& Possessable = MovieScene->GetPossessable(i);
		if (Possessable.GetName() == ComponentName && Possessable.GetParent() == ActorGuid)
		{
			ComponentGuid = Possessable.GetGuid();
			bFoundComponentBinding = true;
			break;
		}
	}
	if (!bFoundComponentBinding)
	{
		if (!bCreate)
		{
			OutError = FString::Printf(TEXT("Component binding not found: %s (on actor %s)"), *ComponentName, *ActorLabel);
			return FGuid();
		}
		FScopedTransaction Transaction(NSLOCTEXT("UEMCPBridge", "SequencerBindComponent", "Sequencer: bind component to sequence"));
		ComponentGuid = MovieScene->AddPossessable(ComponentName, TargetComponent->GetClass());
		if (FMovieScenePossessable* ChildPossessable = MovieScene->FindPossessable(ComponentGuid))
		{
			ChildPossessable->SetParent(ActorGuid, MovieScene);
		}
		Sequence->BindPossessableObject(ComponentGuid, *TargetComponent, World);
	}
	return ComponentGuid;
}

// add_sequence_binding -- bind an actor (and optionally one of its
// components) into a sequence as a possessable. Idempotent: the same call
// twice answers existed=true with the same guid.
// Params: sequencePath, actorLabel, componentName?.
TSharedPtr<FJsonValue> FSequencerHandlers::AddSequenceBinding(const TSharedPtr<FJsonObject>& Params)
{
	FString SequencePath;
	if (auto Err = RequireString(Params, TEXT("sequencePath"), SequencePath)) return Err;
	ULevelSequence* Sequence = LoadAssetByPath<ULevelSequence>(SequencePath);
	if (!Sequence)
	{
		return MCPError(FString::Printf(TEXT("LevelSequence not found: %s"), *SequencePath));
	}
	UMovieScene* MovieScene = Sequence->GetMovieScene();
	if (!MovieScene)
	{
		return MCPError(TEXT("LevelSequence has no MovieScene"));
	}

	FString ActorLabel;
	if (auto Err = RequireString(Params, TEXT("actorLabel"), ActorLabel)) return Err;
	const FString ComponentName = OptionalString(Params, TEXT("componentName"));

	// Probe without creating first, so the response can tell "already bound"
	// from "just bound" without ResolveBinding reporting it - its signature is
	// shared with the later sequencer tasks.
	FString ProbeError;
	const FGuid ExistingGuid = ResolveBinding(Sequence, ActorLabel, ComponentName, /*bCreate*/ false, ProbeError);

	FString Err;
	const FGuid Guid = ExistingGuid.IsValid()
		? ExistingGuid
		: ResolveBinding(Sequence, ActorLabel, ComponentName, /*bCreate*/ true, Err);
	if (!Guid.IsValid())
	{
		return MCPError(Err);
	}

	// Read the state back from the MovieScene instead of echoing the params.
	const FMovieScenePossessable* Possessable = MovieScene->FindPossessable(Guid);
	if (!Possessable)
	{
		return MCPError(TEXT("Binding vanished after creation"));
	}

	auto Result = MCPSuccess();
	if (ExistingGuid.IsValid())
	{
		MCPSetExisted(Result);
	}
	else
	{
		MCPSetCreated(Result);
		Sequence->GetOutermost()->MarkPackageDirty();
	}
	Result->SetStringField(TEXT("guid"), Guid.ToString());
	Result->SetStringField(TEXT("name"), Possessable->GetName());
	if (Possessable->GetParent().IsValid())
	{
		Result->SetStringField(TEXT("parentGuid"), Possessable->GetParent().ToString());
	}
	return MCPResult(Result);
}