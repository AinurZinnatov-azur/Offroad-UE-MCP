#pragma once

#include "CoreMinimal.h"
#include "Dom/JsonValue.h"
#include "Dom/JsonObject.h"

/** Read handlers for the animation category (phase 2, task 6 of the Monolith
 *  port plan): AnimSequence metadata, notifies, curves and their keys, bone
 *  tracks, skeleton info and sockets. Bodies ported from Monolith's
 *  MonolithAnimationActions.cpp with the same Handle* names; the responses
 *  keep the Monolith field sets, camelCased to the bridge convention, with
 *  Global Constraints pagination added to the unbounded lists.
 *  Defined in AnimationHandlers_Read.cpp. */
class FAnimationHandlers
{
public:
	// Register all animation handlers
	static void RegisterHandlers(class FMCPHandlerRegistry& Registry);

private:
	// Handler implementations
	static TSharedPtr<FJsonValue> HandleGetSequenceInfo(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> HandleGetSequenceNotifies(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> HandleGetSequenceCurves(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> HandleGetCurveKeys(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> HandleListBoneTracks(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> HandleGetBoneTrackKeys(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> HandleGetSkeletonInfo(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> HandleGetSkeletonSockets(const TSharedPtr<FJsonObject>& Params);
};