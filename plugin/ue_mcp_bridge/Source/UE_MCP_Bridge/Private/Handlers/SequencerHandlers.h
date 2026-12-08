#pragma once

#include "CoreMinimal.h"
#include "Dom/JsonValue.h"
#include "Dom/JsonObject.h"

class ULevelSequence;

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
};
