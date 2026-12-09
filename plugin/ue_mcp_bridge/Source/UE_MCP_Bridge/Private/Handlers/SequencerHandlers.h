#pragma once

#include "CoreMinimal.h"
#include "Dom/JsonValue.h"
#include "Dom/JsonObject.h"

class ULevelSequence;
class UControlRig;

class FSequencerHandlers
{
public:
	// Register all sequencer handlers
	static void RegisterHandlers(class FMCPHandlerRegistry& Registry);

	/** Resolve the sequence binding (possessable) for an actor in the editor
	 *  world, and optionally for one of its components as a child possessable.
	 *  With bCreate the binding is created when missing (wrapped in a
	 *  transaction); with bCreate=false a miss is an error in OutError and an
	 *  invalid guid is returned. Shared by the binding, Control Rig and bake
	 *  actions (phase 2 of the Monolith port plan). */
	static FGuid ResolveBinding(
		ULevelSequence* Sequence,
		const FString& ActorLabel,
		const FString& ComponentName,
		bool bCreate,
		FString& OutError);

	/** Resolve a sequence binding by its display name - what
	 *  UMovieScene::GetObjectDisplayName answers (a rename override first,
	 *  then the spawnable's/possessable's name), the name Sequencer shows in
	 *  the binding column and dump_sequence reports - so a binding with no
	 *  actor in the level is addressable: an old-style spawnable and a 5.5
	 *  custom binding (MovieSceneSpawnableActorBinding) both answer it. Not
	 *  FMovieSceneBinding::GetName(), which on a 5.5 custom binding carries
	 *  the actor template's name. Only top-level bindings are searched, never
	 *  a child component binding. There is no fallback between the two ways
	 *  of naming a binding: actorLabel is never matched here and bindingName
	 *  never among actors. A miss lists up to 20 available binding names,
	 *  several bindings sharing the name answer as ambiguous with their count
	 *  (phase 2, task 10). */
	static FGuid ResolveBindingByName(
		ULevelSequence* Sequence,
		const FString& BindingName,
		FString& OutError);

	/** Read the actorLabel/bindingName pair of a request and check the
	 *  combination. bRequireOne: exactly one of the two has to be given, which
	 *  is what the write actions want; otherwise at most one, which is what
	 *  list_control_rig_controls wants. Both strings come back empty when
	 *  absent. A bad combination is false with OutError set. */
	static bool ReadBindingTargetParams(
		const TSharedPtr<FJsonObject>& Params,
		bool bRequireOne,
		FString& OutActorLabel,
		FString& OutBindingName,
		FString& OutError);

	/** The Control Rig of one sequence binding, addressed by guid instead of
	 *  by an actor in the level (the way the Control Rig editor resolves
	 *  them, GetControlRigs). An invalid BindingGuid returns the sequence's
	 *  first rig. TargetKind and TargetName only name the target in the
	 *  error text ('Actor' / 'Binding' and the label or binding name); a
	 *  binding without a Control Rig track is an error in OutError and a
	 *  nullptr result. */
	static UControlRig* FindSequenceControlRigForBinding(
		ULevelSequence* Sequence,
		const FGuid& BindingGuid,
		const FString& TargetKind,
		const FString& TargetName,
		FString& OutError);

private:
	// Handler implementations
	static TSharedPtr<FJsonValue> CreateLevelSequence(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> AddSequenceBinding(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ReadSequenceInfo(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> AddTrack(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> SequenceControl(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> SetPlaybackRange(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> AddSection(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> SetKeyframes(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> AddControlRigTrack(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ListControlRigControls(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> SetControlRigKeys(const TSharedPtr<FJsonObject>& Params);
	// Bake and read back a baked pose (phase 2, task 4).
	// Defined in SequencerHandlers_Bake.cpp.
	static TSharedPtr<FJsonValue> BakeSequenceToAnim(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> GetAnimPose(const TSharedPtr<FJsonObject>& Params);
	// The compact sequence dump (phase 2, task 5). Defined in SequencerHandlers_Dump.cpp.
	static TSharedPtr<FJsonValue> DumpSequence(const TSharedPtr<FJsonObject>& Params);
};
