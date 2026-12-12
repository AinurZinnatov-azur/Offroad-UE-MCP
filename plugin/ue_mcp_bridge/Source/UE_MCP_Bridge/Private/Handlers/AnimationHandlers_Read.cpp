// Portions adapted from Monolith (MIT, github.com/tumourlove/monolith).
//
// Read handlers for the animation category. The bodies are ported from
// Monolith's MonolithAnimationActions.cpp and keep its Handle* names and
// field sets;
// the Monolith result convert became MCPSuccess/MCPError, parameter and
// response field names are camelCased to the bridge convention, and the
// unbounded lists carry the shared pagination contract (maxResults/offset
// in, totalMatched/offset/hasMore/nextOffset out).

#include "AnimationHandlers.h"
#include "HandlerRegistry.h"
#include "HandlerUtils.h"

#include "Animation/AnimSequence.h"
#include "Animation/AnimSequenceBase.h"
#include "Animation/AnimCurveTypes.h"
#include "Animation/AnimData/IAnimationDataModel.h"
#include "Animation/AnimData/CurveIdentifier.h"
#include "Animation/AnimNotifies/AnimNotify.h"
#include "Animation/AnimNotifies/AnimNotifyState.h"
#include "Animation/Skeleton.h"
#include "Curves/RichCurve.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/SkeletalMeshSocket.h"

namespace
{
	/** Windowed list response, the pagination the asset.list contract
	 *  established: totalMatched + offset + hasMore +
	 *  nextOffset; only the requested slice goes into the payload. */
	void MCPAnimSetPagedArray(
		TSharedPtr<FJsonObject> Result,
		const TCHAR* FieldName,
		const TArray<TSharedPtr<FJsonValue>>& All,
		int32 Offset,
		int32 MaxResults)
	{
		const int32 Total = All.Num();
		const int32 End = FMath::Min(Offset + MaxResults, Total);
		TArray<TSharedPtr<FJsonValue>> Page;
		for (int32 Index = Offset; Index < End; ++Index)
		{
			Page.Add(All[Index]);
		}
		Result->SetArrayField(FieldName, Page);
		Result->SetNumberField(TEXT("totalMatched"), Total);
		Result->SetNumberField(TEXT("offset"), Offset);
		const bool bHasMore = End < Total;
		Result->SetBoolField(TEXT("hasMore"), bHasMore);
		if (bHasMore)
		{
			Result->SetNumberField(TEXT("nextOffset"), End);
		}
	}

	/** Interpolation mode name for a float curve key (Monolith's
	 *  InterpModeToString; uniquely named for the unity build). */
	FString MCPAnimInterpModeToString(ERichCurveInterpMode Mode)
	{
		switch (Mode)
		{
		case RCIM_Constant: return TEXT("constant");
		case RCIM_Linear:   return TEXT("linear");
		case RCIM_Cubic:    return TEXT("cubic");
		default:            return TEXT("unknown");
		}
	}
}

void FAnimationHandlers::RegisterHandlers(FMCPHandlerRegistry& Registry)
{
	// A TS action name equal to the bridge name would collide:
	// `get_sequence_info` is already the sequencer's sequence-dump action
	// (SequencerHandlers.cpp) and the registry is a flat map: a second
	// registration would silently replace the first. The animation action
	// keeps its TS name (animation get_sequence_info) and takes a distinct
	// bridge name instead.
	Registry.RegisterHandler(TEXT("get_anim_sequence_info"), &HandleGetSequenceInfo);
	Registry.RegisterHandler(TEXT("get_sequence_notifies"), &HandleGetSequenceNotifies);
	Registry.RegisterHandler(TEXT("get_sequence_curves"), &HandleGetSequenceCurves);
	Registry.RegisterHandler(TEXT("get_curve_keys"), &HandleGetCurveKeys);
	Registry.RegisterHandler(TEXT("list_bone_tracks"), &HandleListBoneTracks);
	Registry.RegisterHandler(TEXT("get_bone_track_keys"), &HandleGetBoneTrackKeys);
	Registry.RegisterHandler(TEXT("get_skeleton_info"), &HandleGetSkeletonInfo);
	Registry.RegisterHandler(TEXT("get_skeleton_sockets"), &HandleGetSkeletonSockets);
	// The write actions; the implementations live in AnimationHandlers_Write.cpp.
	Registry.RegisterHandler(TEXT("add_notify"), &HandleAddNotify);
	Registry.RegisterHandler(TEXT("remove_notify"), &HandleRemoveNotify);
	Registry.RegisterHandler(TEXT("add_curve"), &HandleAddCurve);
	Registry.RegisterHandler(TEXT("set_curve_keys"), &HandleSetCurveKeys);
	Registry.RegisterHandler(TEXT("remove_curve"), &HandleRemoveCurve);
	Registry.RegisterHandler(TEXT("set_bone_track_keys"), &HandleSetBoneTrackKeys);
	Registry.RegisterHandler(TEXT("copy_bone_pose_between_sequences"), &HandleCopyBonePoseBetweenSequences);
	// The Control Rig graph and hierarchy actions; the implementations live
	// in AnimationHandlers_ControlRig.cpp.
	Registry.RegisterHandler(TEXT("get_control_rig_info"), &HandleGetControlRigInfo);
	Registry.RegisterHandler(TEXT("get_control_rig_variables"), &HandleGetControlRigVariables);
	Registry.RegisterHandler(TEXT("get_control_rig_graph"), &HandleGetControlRigGraph);
	Registry.RegisterHandler(TEXT("add_control_rig_node"), &HandleAddControlRigNode);
	Registry.RegisterHandler(TEXT("remove_control_rig_node"), &HandleRemoveControlRigNode);
	Registry.RegisterHandler(TEXT("set_control_rig_pin_default"), &HandleSetControlRigPinDefault);
	Registry.RegisterHandler(TEXT("connect_control_rig_pins"), &HandleConnectControlRigPins);
	Registry.RegisterHandler(TEXT("break_control_rig_link"), &HandleBreakControlRigLink);
}

// get_sequence_info (bridge: get_anim_sequence_info) -- AnimSequence
// metadata. Params: assetPath.
TSharedPtr<FJsonValue> FAnimationHandlers::HandleGetSequenceInfo(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireString(Params, TEXT("assetPath"), AssetPath)) return Err;

	UAnimSequence* Seq = LoadAssetByPath<UAnimSequence>(AssetPath);
	if (!Seq)
	{
		return MCPError(FString::Printf(TEXT("AnimSequence not found: %s"), *AssetPath));
	}

	auto Root = MCPSuccess();
	Root->SetStringField(TEXT("assetPath"), AssetPath);

	USkeleton* Skel = Seq->GetSkeleton();
	Root->SetStringField(TEXT("skeleton"), Skel ? Skel->GetPathName() : TEXT("None"));

	Root->SetNumberField(TEXT("duration"), Seq->GetPlayLength());

	const IAnimationDataModel* DataModel = Seq->GetDataModel();
	if (DataModel)
	{
		Root->SetNumberField(TEXT("numFrames"), DataModel->GetNumberOfFrames());
		Root->SetNumberField(TEXT("numKeys"), DataModel->GetNumberOfKeys());
	}

	const FFrameRate SampleRate = Seq->GetSamplingFrameRate();
	Root->SetNumberField(TEXT("sampleRate"), SampleRate.AsDecimal());
	Root->SetStringField(
		TEXT("frameRate"), FString::Printf(TEXT("%d/%d"), SampleRate.Numerator, SampleRate.Denominator));

	Root->SetBoolField(TEXT("hasRootMotion"), Seq->bEnableRootMotion);
	Root->SetBoolField(TEXT("forceRootLock"), Seq->bForceRootLock);

	FString RootMotionLockStr;
	switch (Seq->RootMotionRootLock.GetValue())
	{
	case ERootMotionRootLock::RefPose: RootMotionLockStr = TEXT("RefPose"); break;
	case ERootMotionRootLock::AnimFirstFrame: RootMotionLockStr = TEXT("AnimFirstFrame"); break;
	case ERootMotionRootLock::Zero: RootMotionLockStr = TEXT("Zero"); break;
	default: RootMotionLockStr = TEXT("Unknown"); break;
	}
	Root->SetStringField(TEXT("rootMotionLock"), RootMotionLockStr);

	FString AdditiveStr;
	switch (Seq->AdditiveAnimType.GetValue())
	{
	case EAdditiveAnimationType::AAT_None: AdditiveStr = TEXT("None"); break;
	case EAdditiveAnimationType::AAT_LocalSpaceBase: AdditiveStr = TEXT("LocalSpaceBase"); break;
	case EAdditiveAnimationType::AAT_RotationOffsetMeshSpace: AdditiveStr = TEXT("RotationOffsetMeshSpace"); break;
	default: AdditiveStr = TEXT("Unknown"); break;
	}
	Root->SetStringField(TEXT("additiveType"), AdditiveStr);

	Root->SetStringField(
		TEXT("interpolation"),
		Seq->Interpolation == EAnimInterpolationType::Linear ? TEXT("Linear") : TEXT("Step"));

	Root->SetNumberField(TEXT("rateScale"), Seq->RateScale);
	Root->SetBoolField(TEXT("isLooping"), Seq->bLoop);

	// Compression scheme - Monolith reports a constant placeholder; the data
	// model does not expose the compression settings.
	Root->SetStringField(TEXT("compressionScheme"), TEXT("Default"));

	return MCPResult(Root);
}

// get_sequence_notifies -- the sequence's notify events.
// Params: assetPath, maxResults? = 30, offset?.
TSharedPtr<FJsonValue> FAnimationHandlers::HandleGetSequenceNotifies(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireString(Params, TEXT("assetPath"), AssetPath)) return Err;
	const int32 Offset = FMath::Max(0, OptionalInt(Params, TEXT("offset"), 0));
	const int32 MaxResults = FMath::Clamp(OptionalInt(Params, TEXT("maxResults"), 30), 1, 5000);

	UAnimSequenceBase* Seq = LoadAssetByPath<UAnimSequenceBase>(AssetPath);
	if (!Seq)
	{
		return MCPError(FString::Printf(TEXT("Animation asset not found: %s"), *AssetPath));
	}

	auto Root = MCPSuccess();
	Root->SetStringField(TEXT("assetPath"), AssetPath);

	TArray<TSharedPtr<FJsonValue>> NotifiesArr;
	for (int32 i = 0; i < Seq->Notifies.Num(); ++i)
	{
		const FAnimNotifyEvent& Event = Seq->Notifies[i];
		TSharedPtr<FJsonObject> NotifyObj = MakeShared<FJsonObject>();

		NotifyObj->SetNumberField(TEXT("index"), i);
		NotifyObj->SetStringField(TEXT("name"), Event.NotifyName.ToString());
		NotifyObj->SetNumberField(TEXT("time"), Event.GetTime());
		NotifyObj->SetNumberField(TEXT("duration"), Event.GetDuration());
		NotifyObj->SetNumberField(TEXT("triggerTimeOffset"), Event.TriggerTimeOffset);
		NotifyObj->SetStringField(
			TEXT("notifyClass"), Event.Notify ? Event.Notify->GetClass()->GetName() : TEXT(""));
		NotifyObj->SetStringField(
			TEXT("stateClass"), Event.NotifyStateClass ? Event.NotifyStateClass->GetClass()->GetName() : TEXT(""));
		NotifyObj->SetNumberField(TEXT("trackIndex"), Event.TrackIndex);

		// Get track name if valid
		FString TrackName;
		if (Seq->AnimNotifyTracks.IsValidIndex(Event.TrackIndex))
		{
			TrackName = Seq->AnimNotifyTracks[Event.TrackIndex].TrackName.ToString();
		}
		NotifyObj->SetStringField(TEXT("trackName"), TrackName);
		NotifyObj->SetBoolField(TEXT("isState"), Event.NotifyStateClass != nullptr);

		NotifiesArr.Add(MakeShared<FJsonValueObject>(NotifyObj));
	}

	Root->SetNumberField(TEXT("count"), NotifiesArr.Num());
	MCPAnimSetPagedArray(Root, TEXT("notifies"), NotifiesArr, Offset, MaxResults);
	return MCPResult(Root);
}

// get_sequence_curves -- the float and transform curves of the sequence.
// Params: assetPath, maxResults? = 100, offset?.
TSharedPtr<FJsonValue> FAnimationHandlers::HandleGetSequenceCurves(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireString(Params, TEXT("assetPath"), AssetPath)) return Err;
	const int32 Offset = FMath::Max(0, OptionalInt(Params, TEXT("offset"), 0));
	const int32 MaxResults = FMath::Clamp(OptionalInt(Params, TEXT("maxResults"), 100), 1, 5000);

	UAnimSequence* Seq = LoadAssetByPath<UAnimSequence>(AssetPath);
	if (!Seq)
	{
		return MCPError(FString::Printf(TEXT("AnimSequence not found: %s"), *AssetPath));
	}

	const IAnimationDataModel* DataModel = Seq->GetDataModel();
	if (!DataModel)
	{
		return MCPError(TEXT("No animation data model"));
	}

	auto Root = MCPSuccess();
	Root->SetStringField(TEXT("assetPath"), AssetPath);

	TArray<TSharedPtr<FJsonValue>> CurvesArr;

	const FAnimationCurveData& CurveData = DataModel->GetCurveData();

	// Float curves
	for (const FFloatCurve& Curve : CurveData.FloatCurves)
	{
		TSharedPtr<FJsonObject> CurveObj = MakeShared<FJsonObject>();
		CurveObj->SetStringField(TEXT("name"), Curve.GetName().ToString());
		CurveObj->SetStringField(TEXT("type"), TEXT("Float"));
		CurveObj->SetNumberField(TEXT("numKeys"), Curve.FloatCurve.GetNumKeys());
		CurvesArr.Add(MakeShared<FJsonValueObject>(CurveObj));
	}

	// Transform curves
	for (const FTransformCurve& Curve : CurveData.TransformCurves)
	{
		TSharedPtr<FJsonObject> CurveObj = MakeShared<FJsonObject>();
		CurveObj->SetStringField(TEXT("name"), Curve.GetName().ToString());
		CurveObj->SetStringField(TEXT("type"), TEXT("Transform"));
		CurveObj->SetNumberField(TEXT("numKeys"), 0); // Transform curves don't have a simple key count
		CurvesArr.Add(MakeShared<FJsonValueObject>(CurveObj));
	}

	Root->SetNumberField(TEXT("count"), CurvesArr.Num());
	MCPAnimSetPagedArray(Root, TEXT("curves"), CurvesArr, Offset, MaxResults);
	return MCPResult(Root);
}

// get_curve_keys -- the keys of one float curve. Params: assetPath, curveName,
// startFrame?, endFrame? (inclusive display-frame window; keys fall inside it
// when round(key time * sampling rate) is between the two; without the window
// every key is returned, the Monolith behaviour).
TSharedPtr<FJsonValue> FAnimationHandlers::HandleGetCurveKeys(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireString(Params, TEXT("assetPath"), AssetPath)) return Err;
	FString CurveName;
	if (auto Err = RequireString(Params, TEXT("curveName"), CurveName)) return Err;
	double StartFrameValue = 0.0;
	double EndFrameValue = 0.0;
	const bool bHasStartFrame = Params->TryGetNumberField(TEXT("startFrame"), StartFrameValue);
	const bool bHasEndFrame = Params->TryGetNumberField(TEXT("endFrame"), EndFrameValue);

	UAnimSequence* Seq = LoadAssetByPath<UAnimSequence>(AssetPath);
	if (!Seq)
	{
		return MCPError(FString::Printf(TEXT("AnimSequence not found: %s"), *AssetPath));
	}

	const IAnimationDataModel* DataModel = Seq->GetDataModel();
	if (!DataModel)
	{
		return MCPError(TEXT("No animation data model"));
	}

	const FAnimationCurveIdentifier CurveId(FName(*CurveName), ERawCurveTrackTypes::RCT_Float);
	const FAnimCurveBase* CurveBase = DataModel->FindCurve(CurveId);
	if (!CurveBase)
	{
		return MCPError(FString::Printf(TEXT("Curve '%s' not found"), *CurveName));
	}

	const FFloatCurve* FloatCurve = static_cast<const FFloatCurve*>(CurveBase);
	const TArray<FRichCurveKey>& Keys = FloatCurve->FloatCurve.GetConstRefOfKeys();

	// Window in display frames: absent bounds keep every key (the sentinels
	// compare true for any frame number).
	const double FramesPerSecond = Seq->GetSamplingFrameRate().AsDecimal();
	const int32 StartFrame = bHasStartFrame ? FMath::RoundToInt(static_cast<float>(StartFrameValue)) : INDEX_NONE;
	const int32 EndFrame = bHasEndFrame ? FMath::RoundToInt(static_cast<float>(EndFrameValue)) : MAX_int32;

	TArray<FRichCurveKey> WindowedKeys;
	WindowedKeys.Reserve(Keys.Num());
	for (const FRichCurveKey& Key : Keys)
	{
		const int32 KeyFrame =
			FMath::RoundToInt(static_cast<float>(static_cast<double>(Key.Time) * FramesPerSecond));
		if (KeyFrame < StartFrame || KeyFrame > EndFrame)
		{
			continue;
		}
		WindowedKeys.Add(Key);
	}

	TArray<TSharedPtr<FJsonValue>> KeysArray;
	for (const FRichCurveKey& Key : WindowedKeys)
	{
		TSharedPtr<FJsonObject> KeyObj = MakeShared<FJsonObject>();
		KeyObj->SetNumberField(TEXT("time"), Key.Time);
		KeyObj->SetNumberField(TEXT("value"), Key.Value);
		KeyObj->SetStringField(TEXT("interpMode"), MCPAnimInterpModeToString(Key.InterpMode));
		KeysArray.Add(MakeShared<FJsonValueObject>(KeyObj));
	}

	// --- Monolith T3-4: monotonic + sign summary flags over the key VALUES
	// (in time order) of the returned keys.
	// monotonic: "increasing" (non-decreasing), "decreasing" (non-increasing), "constant"
	//   (all equal), "none" (mixed) or "empty"/"single" for degenerate key counts.
	// sign: "positive" (all > 0), "negative" (all < 0), "zero" (all == 0),
	//   "non_negative" (>= 0 with at least one 0), "non_positive" (<= 0 with at least one 0),
	//   "mixed" (both signs present), or "empty". Keys are already authored in time order
	//   (FRichCurve stores keys time-sorted); no re-sort needed.
	FString Monotonic;
	FString Sign;
	if (WindowedKeys.Num() == 0)
	{
		Monotonic = TEXT("empty");
		Sign = TEXT("empty");
	}
	else
	{
		bool bNonDecreasing = true;
		bool bNonIncreasing = true;
		bool bAnyPositive = false;
		bool bAnyNegative = false;
		bool bAnyZero = false;
		for (int32 i = 0; i < WindowedKeys.Num(); ++i)
		{
			const float V = WindowedKeys[i].Value;
			if (V > 0.0f)      bAnyPositive = true;
			else if (V < 0.0f) bAnyNegative = true;
			else               bAnyZero = true;

			if (i > 0)
			{
				const float Prev = WindowedKeys[i - 1].Value;
				if (V < Prev) bNonDecreasing = false;
				if (V > Prev) bNonIncreasing = false;
			}
		}

		if (WindowedKeys.Num() == 1)
		{
			Monotonic = TEXT("single");
		}
		else if (bNonDecreasing && bNonIncreasing)
		{
			Monotonic = TEXT("constant");
		}
		else if (bNonDecreasing)
		{
			Monotonic = TEXT("increasing");
		}
		else if (bNonIncreasing)
		{
			Monotonic = TEXT("decreasing");
		}
		else
		{
			Monotonic = TEXT("none");
		}

		if (bAnyPositive && bAnyNegative)       Sign = TEXT("mixed");
		else if (bAnyPositive && bAnyZero)       Sign = TEXT("non_negative");
		else if (bAnyNegative && bAnyZero)       Sign = TEXT("non_positive");
		else if (bAnyPositive)                   Sign = TEXT("positive");
		else if (bAnyNegative)                   Sign = TEXT("negative");
		else                                     Sign = TEXT("zero");
	}

	auto Root = MCPSuccess();
	Root->SetStringField(TEXT("curveName"), CurveName);
	Root->SetNumberField(TEXT("numKeys"), WindowedKeys.Num());
	Root->SetArrayField(TEXT("keys"), KeysArray);
	Root->SetStringField(TEXT("monotonic"), Monotonic);
	Root->SetStringField(TEXT("sign"), Sign);
	return MCPResult(Root);
}

// list_bone_tracks -- the bone track names of the sequence.
// Params: assetPath, maxResults? = 100, offset?.
TSharedPtr<FJsonValue> FAnimationHandlers::HandleListBoneTracks(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireString(Params, TEXT("assetPath"), AssetPath)) return Err;
	const int32 Offset = FMath::Max(0, OptionalInt(Params, TEXT("offset"), 0));
	const int32 MaxResults = FMath::Clamp(OptionalInt(Params, TEXT("maxResults"), 100), 1, 5000);

	UAnimSequence* Seq = LoadAssetByPath<UAnimSequence>(AssetPath);
	if (!Seq)
	{
		return MCPError(FString::Printf(TEXT("AnimSequence not found: %s"), *AssetPath));
	}

	const IAnimationDataModel* DataModel = Seq->GetDataModel();
	if (!DataModel)
	{
		return MCPError(TEXT("No animation data model"));
	}

	TArray<FName> BoneNames;
	DataModel->GetBoneTrackNames(BoneNames);

	auto Root = MCPSuccess();
	Root->SetNumberField(TEXT("count"), BoneNames.Num());
	TArray<TSharedPtr<FJsonValue>> NameArr;
	for (const FName& N : BoneNames)
	{
		NameArr.Add(MakeShared<FJsonValueString>(N.ToString()));
	}
	MCPAnimSetPagedArray(Root, TEXT("boneNames"), NameArr, Offset, MaxResults);
	return MCPResult(Root);
}

// get_bone_track_keys -- the transforms of one bone track over a frame window.
// Params: assetPath, boneName, startFrame? = 0, endFrame? = -1 (to the last
// key). The window is inclusive; the Monolith logic is kept as-is - the
// editor model stores bone tracks dense (one transform per frame), so the
// window indexes frames.
TSharedPtr<FJsonValue> FAnimationHandlers::HandleGetBoneTrackKeys(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireString(Params, TEXT("assetPath"), AssetPath)) return Err;
	FString BoneName;
	if (auto Err = RequireString(Params, TEXT("boneName"), BoneName)) return Err;
	int32 StartFrame = 0;
	int32 EndFrame = -1;

	double TempVal;
	if (Params->TryGetNumberField(TEXT("startFrame"), TempVal))
		StartFrame = static_cast<int32>(TempVal);
	if (Params->TryGetNumberField(TEXT("endFrame"), TempVal))
		EndFrame = static_cast<int32>(TempVal);

	UAnimSequence* Seq = LoadAssetByPath<UAnimSequence>(AssetPath);
	if (!Seq)
	{
		return MCPError(FString::Printf(TEXT("AnimSequence not found: %s"), *AssetPath));
	}

	const IAnimationDataModel* DataModel = Seq->GetDataModel();
	if (!DataModel)
	{
		return MCPError(TEXT("No animation data model"));
	}

	const FName BoneFName(*BoneName);
	if (!DataModel->IsValidBoneTrackName(BoneFName))
	{
		return MCPError(FString::Printf(TEXT("Bone track not found: %s"), *BoneName));
	}

	// Use non-deprecated API: evaluate the bone track at every keyframe via
	// GetBoneTrackTransforms. Works regardless of underlying compressed storage.
	TArray<FTransform> AllTransforms;
	DataModel->GetBoneTrackTransforms(BoneFName, AllTransforms);
	const int32 MaxKeys = AllTransforms.Num();

	if (EndFrame < 0 || EndFrame >= MaxKeys)
		EndFrame = MaxKeys - 1;
	if (StartFrame < 0) StartFrame = 0;
	if (MaxKeys == 0)
		return MCPError(FString::Printf(TEXT("Bone track has no keys: %s"), *BoneName));
	if (StartFrame > EndFrame)
		return MCPError(FString::Printf(TEXT("startFrame (%d) > endFrame (%d)"), StartFrame, EndFrame));

	auto Root = MCPSuccess();
	Root->SetStringField(TEXT("boneName"), BoneName);
	Root->SetNumberField(TEXT("numKeys"), MaxKeys);
	// Explicit windows are also used for write verification.
	if (!Params->HasField(TEXT("endFrame")) || Params->HasField(TEXT("pageSize")))
	{
		const int32 PageSize = OptionalInt(Params, TEXT("pageSize"), 20);
		if (PageSize < 1 || PageSize > 256) return MCPError(TEXT("pageSize must be in [1,256]"));
		if (EndFrame - StartFrame >= PageSize)
		{
			EndFrame = StartFrame + PageSize - 1;
			Root->SetNumberField(TEXT("nextFrame"), EndFrame + 1);
		}
	}
	Root->SetNumberField(TEXT("startFrame"), StartFrame);
	Root->SetNumberField(TEXT("endFrame"), EndFrame);

	TArray<TSharedPtr<FJsonValue>> PosArr;
	TArray<TSharedPtr<FJsonValue>> RotArr;
	TArray<TSharedPtr<FJsonValue>> ScaleArr;
	for (int32 i = StartFrame; i <= EndFrame; ++i)
	{
		const FTransform& Xf = AllTransforms[i];
		const FVector& Pos = Xf.GetLocation();
		const FQuat& Rot = Xf.GetRotation();
		const FVector& Scl = Xf.GetScale3D();

		TArray<TSharedPtr<FJsonValue>> P;
		P.Add(MakeShared<FJsonValueNumber>(Pos.X));
		P.Add(MakeShared<FJsonValueNumber>(Pos.Y));
		P.Add(MakeShared<FJsonValueNumber>(Pos.Z));
		PosArr.Add(MakeShared<FJsonValueArray>(P));

		TArray<TSharedPtr<FJsonValue>> Q;
		Q.Add(MakeShared<FJsonValueNumber>(Rot.X));
		Q.Add(MakeShared<FJsonValueNumber>(Rot.Y));
		Q.Add(MakeShared<FJsonValueNumber>(Rot.Z));
		Q.Add(MakeShared<FJsonValueNumber>(Rot.W));
		RotArr.Add(MakeShared<FJsonValueArray>(Q));

		TArray<TSharedPtr<FJsonValue>> S;
		S.Add(MakeShared<FJsonValueNumber>(Scl.X));
		S.Add(MakeShared<FJsonValueNumber>(Scl.Y));
		S.Add(MakeShared<FJsonValueNumber>(Scl.Z));
		ScaleArr.Add(MakeShared<FJsonValueArray>(S));
	}
	Root->SetArrayField(TEXT("positions"), PosArr);
	Root->SetArrayField(TEXT("rotations"), RotArr);
	Root->SetArrayField(TEXT("scales"), ScaleArr);

	return MCPResult(Root);
}

// get_skeleton_info -- the reference skeleton's bones and virtual bones.
// Params: assetPath, maxResults? = 50, offset? (bones only; virtualBones is
// short enough to stay unbounded, the Monolith field set).
TSharedPtr<FJsonValue> FAnimationHandlers::HandleGetSkeletonInfo(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireString(Params, TEXT("assetPath"), AssetPath)) return Err;
	const int32 Offset = FMath::Max(0, OptionalInt(Params, TEXT("offset"), 0));
	const int32 MaxResults = FMath::Clamp(OptionalInt(Params, TEXT("maxResults"), 50), 1, 5000);

	USkeleton* Skeleton = LoadAssetByPath<USkeleton>(AssetPath);
	if (!Skeleton)
	{
		return MCPError(FString::Printf(TEXT("Skeleton not found: %s"), *AssetPath));
	}

	const FReferenceSkeleton& RefSkel = Skeleton->GetReferenceSkeleton();
	const int32 BoneCount = RefSkel.GetNum();

	auto Root = MCPSuccess();
	Root->SetStringField(TEXT("assetPath"), AssetPath);
	Root->SetNumberField(TEXT("boneCount"), BoneCount);

	TArray<TSharedPtr<FJsonValue>> BonesArr;
	for (int32 i = 0; i < BoneCount; ++i)
	{
		TSharedPtr<FJsonObject> BoneObj = MakeShared<FJsonObject>();
		BoneObj->SetNumberField(TEXT("index"), i);
		BoneObj->SetStringField(TEXT("name"), RefSkel.GetBoneName(i).ToString());
		BoneObj->SetNumberField(TEXT("parentIndex"), RefSkel.GetParentIndex(i));
		if (RefSkel.GetParentIndex(i) != INDEX_NONE)
			BoneObj->SetStringField(TEXT("parentName"), RefSkel.GetBoneName(RefSkel.GetParentIndex(i)).ToString());
		BonesArr.Add(MakeShared<FJsonValueObject>(BoneObj));
	}

	const TArray<FVirtualBone>& VBones = Skeleton->GetVirtualBones();
	TArray<TSharedPtr<FJsonValue>> VBonesArr;
	for (const FVirtualBone& VB : VBones)
	{
		TSharedPtr<FJsonObject> VBObj = MakeShared<FJsonObject>();
		VBObj->SetStringField(TEXT("name"), VB.VirtualBoneName.ToString());
		VBObj->SetStringField(TEXT("source"), VB.SourceBoneName.ToString());
		VBObj->SetStringField(TEXT("target"), VB.TargetBoneName.ToString());
		VBonesArr.Add(MakeShared<FJsonValueObject>(VBObj));
	}
	Root->SetArrayField(TEXT("virtualBones"), VBonesArr);

	MCPAnimSetPagedArray(Root, TEXT("bones"), BonesArr, Offset, MaxResults);
	return MCPResult(Root);
}

// get_skeleton_sockets -- the sockets of a skeleton asset or, when the path
// resolves to neither, of a skeletal mesh. Params: assetPath, maxResults? = 50,
// offset?.
TSharedPtr<FJsonValue> FAnimationHandlers::HandleGetSkeletonSockets(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireString(Params, TEXT("assetPath"), AssetPath)) return Err;
	const int32 Offset = FMath::Max(0, OptionalInt(Params, TEXT("offset"), 0));
	const int32 MaxResults = FMath::Clamp(OptionalInt(Params, TEXT("maxResults"), 50), 1, 5000);

	// Try skeleton first, then skeletal mesh
	TArray<USkeletalMeshSocket*> SocketList;
	FString SourceType;

	USkeleton* Skeleton = LoadAssetByPath<USkeleton>(AssetPath);
	if (Skeleton)
	{
		SocketList = Skeleton->Sockets;
		SourceType = TEXT("Skeleton");
	}
	else
	{
		USkeletalMesh* Mesh = LoadAssetByPath<USkeletalMesh>(AssetPath);
		if (!Mesh)
		{
			return MCPError(FString::Printf(TEXT("Skeleton or SkeletalMesh not found: %s"), *AssetPath));
		}

		for (int32 i = 0; i < Mesh->NumSockets(); ++i)
		{
			if (USkeletalMeshSocket* Sock = Mesh->GetSocketByIndex(i))
				SocketList.Add(Sock);
		}
		SourceType = TEXT("SkeletalMesh");
	}

	auto Root = MCPSuccess();
	Root->SetStringField(TEXT("assetPath"), AssetPath);
	Root->SetStringField(TEXT("sourceType"), SourceType);

	TArray<TSharedPtr<FJsonValue>> SocketsArr;
	for (USkeletalMeshSocket* Sock : SocketList)
	{
		if (!Sock) continue;
		TSharedPtr<FJsonObject> SockObj = MakeShared<FJsonObject>();
		SockObj->SetStringField(TEXT("name"), Sock->SocketName.ToString());
		SockObj->SetStringField(TEXT("bone"), Sock->BoneName.ToString());

		TArray<TSharedPtr<FJsonValue>> LocArr;
		LocArr.Add(MakeShared<FJsonValueNumber>(Sock->RelativeLocation.X));
		LocArr.Add(MakeShared<FJsonValueNumber>(Sock->RelativeLocation.Y));
		LocArr.Add(MakeShared<FJsonValueNumber>(Sock->RelativeLocation.Z));
		SockObj->SetArrayField(TEXT("location"), LocArr);

		TArray<TSharedPtr<FJsonValue>> RotArr;
		RotArr.Add(MakeShared<FJsonValueNumber>(Sock->RelativeRotation.Pitch));
		RotArr.Add(MakeShared<FJsonValueNumber>(Sock->RelativeRotation.Yaw));
		RotArr.Add(MakeShared<FJsonValueNumber>(Sock->RelativeRotation.Roll));
		SockObj->SetArrayField(TEXT("rotation"), RotArr);

		TArray<TSharedPtr<FJsonValue>> ScaleArr;
		ScaleArr.Add(MakeShared<FJsonValueNumber>(Sock->RelativeScale.X));
		ScaleArr.Add(MakeShared<FJsonValueNumber>(Sock->RelativeScale.Y));
		ScaleArr.Add(MakeShared<FJsonValueNumber>(Sock->RelativeScale.Z));
		SockObj->SetArrayField(TEXT("scale"), ScaleArr);

		SocketsArr.Add(MakeShared<FJsonValueObject>(SockObj));
	}

	Root->SetNumberField(TEXT("count"), SocketsArr.Num());
	MCPAnimSetPagedArray(Root, TEXT("sockets"), SocketsArr, Offset, MaxResults);
	return MCPResult(Root);
}