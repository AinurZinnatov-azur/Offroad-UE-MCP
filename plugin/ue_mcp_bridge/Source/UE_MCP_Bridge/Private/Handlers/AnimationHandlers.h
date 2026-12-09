#pragma once

#include "CoreMinimal.h"
#include "Dom/JsonValue.h"
#include "Dom/JsonObject.h"

/** Read and write handlers for the animation category (phase 2 of the
 *  Monolith port plan). Reads (task 6): AnimSequence metadata, notifies,
 *  curves and their keys, bone tracks, skeleton info and sockets. Writes
 *  (task 7): notifies, curves and their keys, bone track keys, and copying
 *  a bone pose between two sequences. Bodies ported from Monolith's
 *  MonolithAnimationActions.cpp with the same Handle* names; the responses
 *  keep the Monolith field sets, camelCased to the bridge convention, with
 *  Global Constraints pagination added to the unbounded lists; every write
 *  carries the affected state re-read after the write.
 *  Reads defined in AnimationHandlers_Read.cpp, writes in
 *  AnimationHandlers_Write.cpp, the Control Rig graph and hierarchy of task 8
 *  in AnimationHandlers_ControlRig.cpp; all register through
 *  RegisterHandlers. */
class FAnimationHandlers
{
public:
	// Register all animation handlers
	static void RegisterHandlers(class FMCPHandlerRegistry& Registry);

private:
	// Read handler implementations
	static TSharedPtr<FJsonValue> HandleGetSequenceInfo(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> HandleGetSequenceNotifies(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> HandleGetSequenceCurves(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> HandleGetCurveKeys(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> HandleListBoneTracks(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> HandleGetBoneTrackKeys(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> HandleGetSkeletonInfo(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> HandleGetSkeletonSockets(const TSharedPtr<FJsonObject>& Params);

	// Write handler implementations
	static TSharedPtr<FJsonValue> HandleAddNotify(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> HandleRemoveNotify(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> HandleAddCurve(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> HandleSetCurveKeys(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> HandleRemoveCurve(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> HandleSetBoneTrackKeys(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> HandleCopyBonePoseBetweenSequences(const TSharedPtr<FJsonObject>& Params);

	// Control Rig graph and hierarchy implementations (task 8), in
	// AnimationHandlers_ControlRig.cpp
	static TSharedPtr<FJsonValue> HandleGetControlRigInfo(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> HandleGetControlRigVariables(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> HandleGetControlRigGraph(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> HandleAddControlRigNode(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> HandleRemoveControlRigNode(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> HandleSetControlRigPinDefault(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> HandleConnectControlRigPins(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> HandleBreakControlRigLink(const TSharedPtr<FJsonObject>& Params);
};