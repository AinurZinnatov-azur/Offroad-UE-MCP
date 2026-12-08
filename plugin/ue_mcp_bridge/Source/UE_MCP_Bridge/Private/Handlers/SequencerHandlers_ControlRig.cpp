// add_control_rig_track, list_control_rig_controls and the FindSequence-
// ControlRig helper they share (phase 2, task 2 of the Monolith port plan).
//
// The track is created through the engine's own
// UControlRigSequencerEditorLibrary::FindOrCreateControlRigTrack so binding,
// track and Control Rig come out the same shape the UI produces. That call
// creates the rig with an EMPTY object binding (ControlRigSequencerEditor-
// Library.cpp:258), which leaves an FK rig with zero controls - the rig
// builds its controls from the bound skeletal mesh component
// (FKControlRig.cpp:280-299). The handler binds the actor afterwards, the
// same way the editor's own bake and evaluation paths do
// (ControlRigSequencerEditorLibrary.cpp:1271-1278,
// MovieSceneControlRigParameterTemplate.cpp:1255-1270), so the track works
// and the response reports the controls the rig really has.
//
// The sequence does NOT need to be open in Sequencer: FindOrCreateControlRig-
// Track guards every UI notification behind SharedSequencer.IsValid()
// (ControlRigSequencerEditorLibrary.cpp:266,287), and GetSequencerFromAsset
// is null-safe (UObjectBaseUtility.cpp:36,57). Two side effects remain and
// are noted in the report: an error log when no sequence is open
// (ControlRigSequencerEditorLibrary.cpp:200) and an unconditional activation
// of the Control Rig editor mode (:296-306).

#include "SequencerHandlers.h"

#include "HandlerUtils.h"

#include "ScopedTransaction.h"
#include "Editor.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "Components/SkeletalMeshComponent.h"
#include "LevelSequence.h"
#include "MovieScene.h"
#include "MovieSceneTrack.h"
#include "MovieSceneBindingProxy.h"
#include "ControlRig.h"
#include "ControlRigBlueprint.h"
#include "ControlRigObjectBinding.h"
#include "ControlRigSequencerEditorLibrary.h"
#include "IControlRigObjectBinding.h"
#include "Rigs/FKControlRig.h"
#include "Rigs/RigHierarchy.h"
#include "Rigs/RigHierarchyElements.h"
#include "Sequencer/MovieSceneControlRigParameterTrack.h"
#include "UObject/ReflectedTypeAccessors.h"

namespace
{
	// Resolve the controlRigClass param: "FKControlRig" (case-insensitive)
	// selects the engine's FK rig, anything else is an object path to a Control
	// Rig Blueprint asset whose generated class the rig is created from
	// (UControlRigBlueprint::GetControlRigClass, ControlRigBlueprint.cpp:155).
	UClass* ResolveControlRigClass(const FString& ControlRigClassParam, FString& Err)
	{
		if (ControlRigClassParam.Equals(TEXT("FKControlRig"), ESearchCase::IgnoreCase))
		{
			return UFKControlRig::StaticClass();
		}
		UControlRigBlueprint* Blueprint = LoadAssetByPath<UControlRigBlueprint>(ControlRigClassParam);
		if (!Blueprint)
		{
			Err = FString::Printf(
				TEXT("'controlRigClass' '%s' is not 'FKControlRig' and no Control Rig Blueprint loaded from that path"),
				*ControlRigClassParam);
			return nullptr;
		}
		UClass* RigClass = Blueprint->GetControlRigClass();
		if (!RigClass || !RigClass->IsChildOf(UControlRig::StaticClass()))
		{
			Err = FString::Printf(
				TEXT("'%s' is not a Control Rig Blueprint (its generated class is not a UControlRig subclass)"),
				*ControlRigClassParam);
			return nullptr;
		}
		return RigClass;
	}
}

UControlRig* FSequencerHandlers::FindSequenceControlRig(
	ULevelSequence* Sequence,
	const FString& ActorLabel,
	FString& OutError)
{
	OutError.Reset();
	if (!Sequence)
	{
		OutError = TEXT("Sequence is null");
		return nullptr;
	}

	// The engine's own view of the sequence's rigs, same source the Control
	// Rig editor uses (ControlRigSequencerEditorLibrary.cpp:1183-1204).
	const TArray<FControlRigSequencerBindingProxy> Proxies =
		UControlRigSequencerEditorLibrary::GetControlRigs(Sequence);

	if (ActorLabel.IsEmpty())
	{
		for (const FControlRigSequencerBindingProxy& Proxy : Proxies)
		{
			if (Proxy.ControlRig)
			{
				return Proxy.ControlRig;
			}
		}
		OutError = TEXT("The sequence has no Control Rig tracks");
		return nullptr;
	}

	// The actor's binding; a miss is an error (bCreate=false), the same match
	// the other sequencer actions use.
	FString ResolveError;
	const FGuid BindingGuid = ResolveBinding(Sequence, ActorLabel, FString(), /*bCreate*/ false, ResolveError);
	if (!BindingGuid.IsValid())
	{
		OutError = ResolveError;
		return nullptr;
	}
	for (const FControlRigSequencerBindingProxy& Proxy : Proxies)
	{
		if (Proxy.ControlRig && Proxy.Proxy.BindingID == BindingGuid)
		{
			return Proxy.ControlRig;
		}
	}
	OutError = FString::Printf(
		TEXT("Actor '%s' has no Control Rig track in this sequence"), *ActorLabel);
	return nullptr;
}

// add_control_rig_track -- add a Control Rig track to an actor's binding in a
// sequence. Idempotent per rig class: the same call twice answers existed=true
// and adds no second track.
// Params: sequencePath, actorLabel, controlRigClass ("FKControlRig" or a
// Control Rig Blueprint path).
TSharedPtr<FJsonValue> FSequencerHandlers::AddControlRigTrack(const TSharedPtr<FJsonObject>& Params)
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
	FString ControlRigClassParam;
	if (auto Err = RequireString(Params, TEXT("controlRigClass"), ControlRigClassParam)) return Err;

	FString ClassError;
	UClass* RigClass = ResolveControlRigClass(ControlRigClassParam, ClassError);
	if (!RigClass)
	{
		return MCPError(ClassError);
	}

	UWorld* World = GetEditorWorld();
	if (!World)
	{
		return MCPError(TEXT("No editor world available"));
	}
	AActor* Actor = FindActorByLabel(World, ActorLabel);
	if (!Actor)
	{
		return MCPError(FString::Printf(TEXT("Actor not found: %s"), *ActorLabel));
	}

	FScopedTransaction Transaction(NSLOCTEXT("UEMCPBridge", "SequencerAddControlRigTrack", "Sequencer: add Control Rig track"));

	// The actor's binding, created when missing (ResolveBinding wraps its own
	// creation in a transaction; nesting merges into this one).
	FString Err;
	const FGuid BindingGuid = ResolveBinding(Sequence, ActorLabel, FString(), /*bCreate*/ true, Err);
	if (!BindingGuid.IsValid())
	{
		return MCPError(Err);
	}

	// Engine semantics (ControlRigSequencerEditorLibrary.cpp:318-336): an
	// existing Control Rig track wins when its rig is of the requested class,
	// otherwise a fresh track and rig are created. Pre-check the same way so
	// the response answers existed without creating a duplicate.
	bool bExisted = false;
	UMovieSceneControlRigParameterTrack* RigTrack = nullptr;
	for (UMovieSceneTrack* Track : MovieScene->FindTracks(
		UMovieSceneControlRigParameterTrack::StaticClass(), BindingGuid))
	{
		UMovieSceneControlRigParameterTrack* Candidate =
			Cast<UMovieSceneControlRigParameterTrack>(Track);
		if (Candidate && Candidate->GetControlRig()
			&& Candidate->GetControlRig()->GetClass() == RigClass)
		{
			bExisted = true;
			RigTrack = Candidate;
			break;
		}
	}

	if (!bExisted)
	{
		const FMovieSceneBindingProxy Proxy(BindingGuid, Sequence);
		UMovieSceneTrack* NewTrack = UControlRigSequencerEditorLibrary::FindOrCreateControlRigTrack(
			World, Sequence, RigClass, Proxy, /*bIsLayeredControlRig*/ false);
		RigTrack = Cast<UMovieSceneControlRigParameterTrack>(NewTrack);
		if (!RigTrack)
		{
			return MCPError(TEXT("The Control Rig track could not be created"));
		}
	}

	// Bind the rig to the actor when its binding is empty, so the track works
	// and the control count below is real. A rig already bound to something
	// else is left alone.
	UControlRig* Rig = RigTrack->GetControlRig();
	bool bBound = false;
	if (Rig)
	{
		Rig->Modify();
		const TSharedPtr<IControlRigObjectBinding> Binding = Rig->GetObjectBinding();
		if (Binding.IsValid() && !Binding->GetBoundObject())
		{
			Binding->BindToObject(Actor);
			Rig->Initialize();
			Rig->RequestInit();
			if (USkeletalMeshComponent* SkeletalMeshComponent =
				Cast<USkeletalMeshComponent>(Binding->GetBoundObject()))
			{
				Rig->SetBoneInitialTransformsFromSkeletalMeshComponent(SkeletalMeshComponent, true);
			}
			Rig->Evaluate_AnyThread();
			bBound = true;
		}
	}

	// The state is read back from the live rig, not echoed from the params:
	// the controls the rig really has after the bind.
	int32 ControlCount = 0;
	if (Rig)
	{
		if (URigHierarchy* Hierarchy = Rig->GetHierarchy())
		{
			ControlCount = Hierarchy->GetControls().Num();
		}
	}

	auto Result = MCPSuccess();
	if (bExisted)
	{
		MCPSetExisted(Result);
	}
	else
	{
		MCPSetCreated(Result);
	}
	if (!bExisted || bBound)
	{
		Sequence->GetOutermost()->MarkPackageDirty();
	}
	Result->SetStringField(TEXT("sequencePath"), SequencePath);
	Result->SetStringField(TEXT("actorLabel"), ActorLabel);
	Result->SetStringField(TEXT("controlRigClass"), ControlRigClassParam);
	Result->SetStringField(TEXT("bindingId"), BindingGuid.ToString(EGuidFormats::Digits));
	Result->SetStringField(TEXT("trackName"), RigTrack->GetTrackName().ToString());
	Result->SetNumberField(TEXT("controlCount"), ControlCount);
	return MCPResult(Result);
}

// list_control_rig_controls -- the controls of the sequence's Control Rigs.
// Params: sequencePath, actorLabel?, nameFilter?, maxResults? = 100, offset?.
TSharedPtr<FJsonValue> FSequencerHandlers::ListControlRigControls(const TSharedPtr<FJsonObject>& Params)
{
	FString SequencePath;
	if (auto Err = RequireString(Params, TEXT("sequencePath"), SequencePath)) return Err;
	ULevelSequence* Sequence = LoadAssetByPath<ULevelSequence>(SequencePath);
	if (!Sequence)
	{
		return MCPError(FString::Printf(TEXT("LevelSequence not found: %s"), *SequencePath));
	}
	const FString ActorLabel = OptionalString(Params, TEXT("actorLabel"));
	const FString NameFilter = OptionalString(Params, TEXT("nameFilter"));
	const int32 Offset = FMath::Max(0, OptionalInt(Params, TEXT("offset"), 0));
	const int32 MaxResults = FMath::Clamp(OptionalInt(Params, TEXT("maxResults"), 100), 1, 5000);

	// The rigs behind the sequence (GetControlRigs), narrowed to the actor's
	// rig when actorLabel is given - a miss there is an error, not an empty
	// list (the actor exists but has no Control Rig track).
	TArray<UControlRig*> Rigs;
	if (!ActorLabel.IsEmpty())
	{
		FString FindError;
		UControlRig* Rig = FindSequenceControlRig(Sequence, ActorLabel, FindError);
		if (!Rig)
		{
			return MCPError(FindError);
		}
		Rigs.Add(Rig);
	}
	else
	{
		for (const FControlRigSequencerBindingProxy& Proxy :
			UControlRigSequencerEditorLibrary::GetControlRigs(Sequence))
		{
			if (Proxy.ControlRig)
			{
				Rigs.Add(Proxy.ControlRig);
			}
		}
	}

	// Flatten the controls of every rig in binding order, each {name, type};
	// type is the ERigControlType name, the same string-to-enum style
	// MaterialHandlers uses for blend modes.
	TArray<TSharedRef<FJsonObject>> Entries;
	const UEnum* ControlTypeEnum = StaticEnum<ERigControlType>();
	for (UControlRig* Rig : Rigs)
	{
		URigHierarchy* Hierarchy = Rig->GetHierarchy();
		if (!Hierarchy)
		{
			continue;
		}
		for (FRigControlElement* Element : Hierarchy->GetControls())
		{
			if (!Element)
			{
				continue;
			}
			const FString Name = Element->GetFName().ToString();
			if (!NameFilter.IsEmpty()
				&& !Name.Contains(NameFilter, ESearchCase::IgnoreCase))
			{
				continue;
			}
			TSharedRef<FJsonObject> Entry = MakeShared<FJsonObject>();
			Entry->SetStringField(TEXT("name"), Name);
			Entry->SetStringField(
				TEXT("type"),
				ControlTypeEnum->GetNameStringByValue(
					static_cast<int64>(Element->Settings.ControlType)));
			Entries.Add(Entry);
		}
	}

	// Windowed response, the pagination asset.list (#790) established:
	// totalMatched + offset + hasMore + nextOffset; only the requested slice
	// is in the payload.
	auto Result = MCPSuccess();
	const int32 Total = Entries.Num();
	const int32 End = FMath::Min(Offset + MaxResults, Total);
	TArray<TSharedPtr<FJsonValue>> Page;
	for (int32 Index = Offset; Index < End; ++Index)
	{
		Page.Add(Entries[Index]);
	}
	Result->SetArrayField(TEXT("controls"), Page);
	Result->SetStringField(TEXT("sequencePath"), SequencePath);
	Result->SetNumberField(TEXT("totalMatched"), Total);
	Result->SetNumberField(TEXT("offset"), Offset);
	const bool bHasMore = End < Total;
	Result->SetBoolField(TEXT("hasMore"), bHasMore);
	if (bHasMore)
	{
		Result->SetNumberField(TEXT("nextOffset"), End);
	}
	Result->SetNumberField(TEXT("rigCount"), Rigs.Num());
	return MCPResult(Result);
}