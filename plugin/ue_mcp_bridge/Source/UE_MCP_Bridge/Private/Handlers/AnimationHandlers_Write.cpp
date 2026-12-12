// Portions adapted from Monolith (MIT, github.com/tumourlove/monolith).
//
// Write handlers for the animation category. The bodies are ported from
// Monolith's MonolithAnimationActions.cpp and keep its Handle* names and
// field sets;
// the Monolith result convert became MCPSuccess/MCPError, parameter and
// response field names are camelCased to the bridge convention, every write
// runs inside an FScopedTransaction with the package marked dirty (no save),
// and each response carries the affected state re-read through the matching
// read handler instead of an echo of the parameters.

#include "AnimationHandlers.h"
#include "HandlerRegistry.h"
#include "HandlerUtils.h"

#include "ScopedTransaction.h"

#include "Animation/AnimSequence.h"
#include "Animation/AnimSequenceBase.h"
#include "Animation/AnimCurveTypes.h"
#include "Animation/AnimData/CurveIdentifier.h"
#include "Animation/AnimData/IAnimationDataController.h"
#include "Animation/AnimData/IAnimationDataModel.h"
#include "Animation/AnimNotifies/AnimNotify.h"
#include "Animation/Skeleton.h"
#include "AnimationBlueprintLibrary.h"
// AnimationCore is on Engine's public include path (Engine.build.cs), and the
// index type is header-only, so no Build.cs change is needed for it.
#include "BoneIndices.h"
#include "Curves/RichCurve.h"

namespace
{
	/** Merge a read handler's response into a write result: every field of
	 *  the re-read state lands on the result (the "success" flag stays the
	 *  result's own), so the answer carries the state read back after the
	 *  write rather than the parameters that were sent. */
	void MCPAnimWriteMergeState(TSharedPtr<FJsonObject>& Result, const TSharedPtr<FJsonValue>& State)
	{
		if (!State.IsValid() || State->Type != EJson::Object)
		{
			return;
		}
		const TSharedPtr<FJsonObject> StateObj = State->AsObject();
		for (const auto& Field : StateObj->Values)
		{
			if (Field.Key == TEXT("success"))
			{
				continue;
			}
			Result->SetField(Field.Key, Field.Value);
		}
	}

	/** Interp mode name to ERichCurveInterpMode, the Monolith SetCurveKeys
	 *  mapping: unknown strings default to cubic (uniquely named for the
	 *  unity build). */
	ERichCurveInterpMode MCPAnimWriteStringToInterpMode(const FString& Str)
	{
		if (Str.Equals(TEXT("constant"), ESearchCase::IgnoreCase)) return RCIM_Constant;
		if (Str.Equals(TEXT("linear"), ESearchCase::IgnoreCase))   return RCIM_Linear;
		return RCIM_Cubic;
	}

	/** Parse a [[x,y,z], ...] array; false when any entry is not three
	 *  numbers (Monolith skipped malformed entries silently - dropping a key
	 *  unnoticed would corrupt the track, so the handlers answer an error). */
	bool MCPAnimWriteReadVec3Array(const TArray<TSharedPtr<FJsonValue>>& Arr, TArray<FVector>& Out)
	{
		for (const TSharedPtr<FJsonValue>& Val : Arr)
		{
			const TArray<TSharedPtr<FJsonValue>>* Inner = nullptr;
			if (!Val.IsValid() || !Val->TryGetArray(Inner) || !Inner || Inner->Num() < 3
				|| (*Inner)[0]->Type != EJson::Number
				|| (*Inner)[1]->Type != EJson::Number
				|| (*Inner)[2]->Type != EJson::Number)
			{
				return false;
			}
			Out.Add(FVector((*Inner)[0]->AsNumber(), (*Inner)[1]->AsNumber(), (*Inner)[2]->AsNumber()));
		}
		return true;
	}

	/** Parse a [[x,y,z,w], ...] array (quaternion components, the order the
	 *  bone track read action reports); false on a malformed entry. */
	bool MCPAnimWriteReadQuatArray(const TArray<TSharedPtr<FJsonValue>>& Arr, TArray<FQuat>& Out)
	{
		for (const TSharedPtr<FJsonValue>& Val : Arr)
		{
			const TArray<TSharedPtr<FJsonValue>>* Inner = nullptr;
			if (!Val.IsValid() || !Val->TryGetArray(Inner) || !Inner || Inner->Num() < 4
				|| (*Inner)[0]->Type != EJson::Number
				|| (*Inner)[1]->Type != EJson::Number
				|| (*Inner)[2]->Type != EJson::Number
				|| (*Inner)[3]->Type != EJson::Number)
			{
				return false;
			}
			Out.Add(FQuat((*Inner)[0]->AsNumber(), (*Inner)[1]->AsNumber(), (*Inner)[2]->AsNumber(), (*Inner)[3]->AsNumber()));
		}
		return true;
	}
}

// add_notify -- add a point notify to an animation asset.
// Params: assetPath, notifyClass (e.g. AnimNotify_PlaySound, or the bare name
// with the AnimNotify_ prefix added), time (trigger time in seconds),
// trackName? = "1" (the track is created when missing).
TSharedPtr<FJsonValue> FAnimationHandlers::HandleAddNotify(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireString(Params, TEXT("assetPath"), AssetPath)) return Err;
	FString NotifyClassName;
	if (auto Err = RequireString(Params, TEXT("notifyClass"), NotifyClassName)) return Err;

	double Time = 0.0;
	if (!Params->TryGetNumberField(TEXT("time"), Time))
	{
		return MCPError(TEXT("Missing required parameter 'time'"));
	}
	const FString TrackName = OptionalString(Params, TEXT("trackName"), TEXT("1"));

	UAnimSequenceBase* Seq = LoadAssetByPath<UAnimSequenceBase>(AssetPath);
	if (!Seq)
	{
		return MCPError(FString::Printf(TEXT("Animation asset not found: %s"), *AssetPath));
	}

	if (Time < 0.0 || Time > Seq->GetPlayLength())
	{
		return MCPError(FString::Printf(TEXT("Time %.3f out of range [0, %.3f]"), Time, Seq->GetPlayLength()));
	}

	UClass* NotifyClass = FindFirstObject<UClass>(*NotifyClassName, EFindFirstObjectOptions::NativeFirst);
	if (!NotifyClass)
	{
		NotifyClass = FindFirstObject<UClass>(
			*FString::Printf(TEXT("AnimNotify_%s"), *NotifyClassName), EFindFirstObjectOptions::NativeFirst);
	}
	if (!NotifyClass || !NotifyClass->IsChildOf(UAnimNotify::StaticClass()))
	{
		return MCPError(FString::Printf(
			TEXT("Notify class not found or not a UAnimNotify subclass: %s"), *NotifyClassName));
	}

	FScopedTransaction Transaction(NSLOCTEXT("UEMCPBridge", "AnimAddNotify", "Animation: add notify"));
	Seq->Modify();

	UAnimNotify* NewNotify = NewObject<UAnimNotify>(Seq, NotifyClass, NAME_None, RF_Transactional);
	if (!NewNotify)
	{
		return MCPError(TEXT("Failed to create notify instance"));
	}

	// AddAnimationNotifyEventObject only warns and skips when the notify
	// track does not exist (AnimationBlueprintLibrary.cpp), so the track is
	// created first, the way the engine's own add expects it to be there.
	const FName TrackFName(*TrackName);
	bool bTrackExists = false;
	for (const FAnimNotifyTrack& Track : Seq->AnimNotifyTracks)
	{
		if (Track.TrackName == TrackFName)
		{
			bTrackExists = true;
			break;
		}
	}
	if (!bTrackExists)
	{
		UAnimationBlueprintLibrary::AddAnimationNotifyTrack(Seq, TrackFName);
	}

	const int32 CountBefore = Seq->Notifies.Num();
	UAnimationBlueprintLibrary::AddAnimationNotifyEventObject(Seq, static_cast<float>(Time), NewNotify, TrackFName);
	if (Seq->Notifies.Num() == CountBefore)
	{
		return MCPError(TEXT("Failed to add notify event"));
	}

	// The object-based engine add leaves the event name empty; the class-based
	// one (AddAnimationNotifyEvent) names it after the notify class, which is
	// what makes the notify readable back, so do the same.
	FAnimNotifyEvent& NewEvent = Seq->Notifies.Last();
	NewEvent.NotifyName = FName(*NewNotify->GetNotifyName());

	Seq->MarkPackageDirty();

	auto Root = MCPSuccess();
	Root->SetStringField(TEXT("assetPath"), AssetPath);
	Root->SetNumberField(TEXT("index"), Seq->Notifies.Num() - 1);
	Root->SetStringField(TEXT("notifyClass"), NotifyClass->GetName());
	Root->SetNumberField(TEXT("time"), Time);
	Root->SetStringField(TEXT("trackName"), TrackName);

	// The updated notify list, read back through the read action.
	TSharedPtr<FJsonObject> ReadRequest = MakeShared<FJsonObject>();
	ReadRequest->SetStringField(TEXT("assetPath"), AssetPath);
	MCPAnimWriteMergeState(Root, HandleGetSequenceNotifies(ReadRequest));
	return MCPResult(Root);
}

// remove_notify -- remove a notify by index from an animation asset.
// Params: assetPath, notifyIndex (from get_sequence_notifies).
TSharedPtr<FJsonValue> FAnimationHandlers::HandleRemoveNotify(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireString(Params, TEXT("assetPath"), AssetPath)) return Err;

	int32 NotifyIndexValue = INDEX_NONE;
	if (!Params->TryGetNumberField(TEXT("notifyIndex"), NotifyIndexValue))
	{
		return MCPError(TEXT("Missing required parameter 'notifyIndex'"));
	}
	const int32 NotifyIndex = NotifyIndexValue;

	UAnimSequenceBase* Seq = LoadAssetByPath<UAnimSequenceBase>(AssetPath);
	if (!Seq)
	{
		return MCPError(FString::Printf(TEXT("Animation asset not found: %s"), *AssetPath));
	}

	if (!Seq->Notifies.IsValidIndex(NotifyIndex))
	{
		return MCPError(FString::Printf(TEXT("Invalid notify index: %d (total: %d)"), NotifyIndex, Seq->Notifies.Num()));
	}

	const FName RemovedName = Seq->Notifies[NotifyIndex].NotifyName;

	FScopedTransaction Transaction(NSLOCTEXT("UEMCPBridge", "AnimRemoveNotify", "Animation: remove notify"));
	Seq->Modify();

	Seq->Notifies.RemoveAt(NotifyIndex);
	Seq->RefreshCacheData();
	Seq->MarkPackageDirty();

	auto Root = MCPSuccess();
	Root->SetStringField(TEXT("assetPath"), AssetPath);
	Root->SetNumberField(TEXT("removedIndex"), NotifyIndex);
	Root->SetStringField(TEXT("removedName"), RemovedName.ToString());
	Root->SetNumberField(TEXT("remainingCount"), Seq->Notifies.Num());

	// The updated notify list, read back through the read action.
	TSharedPtr<FJsonObject> ReadRequest = MakeShared<FJsonObject>();
	ReadRequest->SetStringField(TEXT("assetPath"), AssetPath);
	MCPAnimWriteMergeState(Root, HandleGetSequenceNotifies(ReadRequest));
	return MCPResult(Root);
}

// add_curve -- add a float or transform curve to an AnimSequence.
// Params: assetPath, curveName, curveType? = "Float" ("Float" or "Transform").
TSharedPtr<FJsonValue> FAnimationHandlers::HandleAddCurve(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireString(Params, TEXT("assetPath"), AssetPath)) return Err;
	FString CurveName;
	if (auto Err = RequireString(Params, TEXT("curveName"), CurveName)) return Err;
	const FString CurveTypeStr = OptionalString(Params, TEXT("curveType"), TEXT("Float"));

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

	const ERawCurveTrackTypes CurveType = CurveTypeStr.Equals(TEXT("Transform"), ESearchCase::IgnoreCase)
		? ERawCurveTrackTypes::RCT_Transform
		: ERawCurveTrackTypes::RCT_Float;
	const FAnimationCurveIdentifier CurveId(FName(*CurveName), CurveType);

	// Checked here so the engine does not log its already-exists warning;
	// the Monolith behaviour is an error on a duplicate.
	if (DataModel->FindCurve(CurveId))
	{
		return MCPError(FString::Printf(TEXT("Curve '%s' already exists"), *CurveName));
	}

	FScopedTransaction Transaction(NSLOCTEXT("UEMCPBridge", "AnimAddCurve", "Animation: add curve"));
	Seq->Modify();

	IAnimationDataController& Controller = Seq->GetController();
	Controller.OpenBracket(FText::FromString(TEXT("Add Curve")));
	const bool bSuccess = Controller.AddCurve(CurveId);
	Controller.CloseBracket();

	if (!bSuccess)
	{
		return MCPError(FString::Printf(TEXT("Failed to add curve '%s'"), *CurveName));
	}

	Seq->MarkPackageDirty();

	auto Root = MCPSuccess();
	Root->SetStringField(TEXT("assetPath"), AssetPath);
	Root->SetStringField(TEXT("curveName"), CurveName);
	Root->SetStringField(TEXT("curveType"), CurveTypeStr);

	// The updated curve list, read back through the read action.
	TSharedPtr<FJsonObject> ReadRequest = MakeShared<FJsonObject>();
	ReadRequest->SetStringField(TEXT("assetPath"), AssetPath);
	MCPAnimWriteMergeState(Root, HandleGetSequenceCurves(ReadRequest));
	return MCPResult(Root);
}

// set_curve_keys -- replace the keys of a float curve.
// Params: assetPath, curveName, keys: [{time, value, interp?}] with time in
// seconds and interp one of constant/linear/cubic (default cubic).
TSharedPtr<FJsonValue> FAnimationHandlers::HandleSetCurveKeys(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireString(Params, TEXT("assetPath"), AssetPath)) return Err;
	FString CurveName;
	if (auto Err = RequireString(Params, TEXT("curveName"), CurveName)) return Err;

	const TArray<TSharedPtr<FJsonValue>>* JsonKeys = nullptr;
	if (!Params->TryGetArrayField(TEXT("keys"), JsonKeys) || !JsonKeys)
	{
		return MCPError(TEXT("Missing required parameter 'keys'"));
	}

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
	if (!DataModel->FindCurve(CurveId))
	{
		return MCPError(FString::Printf(TEXT("Curve '%s' not found - add it first"), *CurveName));
	}

	TArray<FRichCurveKey> Keys;
	Keys.Reserve(JsonKeys->Num());
	for (const TSharedPtr<FJsonValue>& KeyVal : *JsonKeys)
	{
		const TSharedPtr<FJsonObject>* KeyObjPtr = nullptr;
		if (!KeyVal.IsValid() || !KeyVal->TryGetObject(KeyObjPtr) || !KeyObjPtr->IsValid())
		{
			return MCPError(TEXT("keys entries must be objects with time and value"));
		}
		const TSharedPtr<FJsonObject>& KeyObj = *KeyObjPtr;

		double Time = 0.0;
		double Value = 0.0;
		if (!KeyObj->TryGetNumberField(TEXT("time"), Time) || !KeyObj->TryGetNumberField(TEXT("value"), Value))
		{
			return MCPError(TEXT("key entries need numeric time and value fields"));
		}

		FRichCurveKey Key;
		Key.Time = static_cast<float>(Time);
		Key.Value = static_cast<float>(Value);
		FString Interp;
		Key.InterpMode = KeyObj->TryGetStringField(TEXT("interp"), Interp)
			? MCPAnimWriteStringToInterpMode(Interp)
			: RCIM_Cubic;
		Keys.Add(Key);
	}

	FScopedTransaction Transaction(NSLOCTEXT("UEMCPBridge", "AnimSetCurveKeys", "Animation: set curve keys"));
	Seq->Modify();

	IAnimationDataController& Controller = Seq->GetController();
	Controller.OpenBracket(FText::FromString(TEXT("Set Curve Keys")));
	const bool bSuccess = Controller.SetCurveKeys(CurveId, Keys);
	Controller.CloseBracket();

	if (!bSuccess)
	{
		return MCPError(FString::Printf(TEXT("Failed to set keys on curve '%s'"), *CurveName));
	}

	Seq->MarkPackageDirty();

	auto Root = MCPSuccess();
	Root->SetStringField(TEXT("assetPath"), AssetPath);
	Root->SetStringField(TEXT("curveName"), CurveName);
	Root->SetNumberField(TEXT("numKeys"), Keys.Num());

	// The keys as read back, through the read action.
	TSharedPtr<FJsonObject> ReadRequest = MakeShared<FJsonObject>();
	ReadRequest->SetStringField(TEXT("assetPath"), AssetPath);
	ReadRequest->SetStringField(TEXT("curveName"), CurveName);
	MCPAnimWriteMergeState(Root, HandleGetCurveKeys(ReadRequest));
	return MCPResult(Root);
}

// remove_curve -- remove a curve from an AnimSequence.
// Params: assetPath, curveName, curveType? = "Float" ("Float" or "Transform").
TSharedPtr<FJsonValue> FAnimationHandlers::HandleRemoveCurve(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireString(Params, TEXT("assetPath"), AssetPath)) return Err;
	FString CurveName;
	if (auto Err = RequireString(Params, TEXT("curveName"), CurveName)) return Err;
	const FString CurveTypeStr = OptionalString(Params, TEXT("curveType"), TEXT("Float"));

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

	const ERawCurveTrackTypes CurveType = CurveTypeStr.Equals(TEXT("Transform"), ESearchCase::IgnoreCase)
		? ERawCurveTrackTypes::RCT_Transform
		: ERawCurveTrackTypes::RCT_Float;
	const FAnimationCurveIdentifier CurveId(FName(*CurveName), CurveType);

	if (!DataModel->FindCurve(CurveId))
	{
		return MCPError(FString::Printf(TEXT("Curve '%s' not found"), *CurveName));
	}

	FScopedTransaction Transaction(NSLOCTEXT("UEMCPBridge", "AnimRemoveCurve", "Animation: remove curve"));
	Seq->Modify();

	IAnimationDataController& Controller = Seq->GetController();
	Controller.OpenBracket(FText::FromString(TEXT("Remove Curve")));
	const bool bSuccess = Controller.RemoveCurve(CurveId);
	Controller.CloseBracket();

	if (!bSuccess)
	{
		return MCPError(FString::Printf(TEXT("Failed to remove curve '%s'"), *CurveName));
	}

	Seq->MarkPackageDirty();

	auto Root = MCPSuccess();
	Root->SetStringField(TEXT("assetPath"), AssetPath);
	Root->SetStringField(TEXT("curveName"), CurveName);
	Root->SetBoolField(TEXT("removed"), true);

	// The updated curve list, read back through the read action.
	TSharedPtr<FJsonObject> ReadRequest = MakeShared<FJsonObject>();
	ReadRequest->SetStringField(TEXT("assetPath"), AssetPath);
	MCPAnimWriteMergeState(Root, HandleGetSequenceCurves(ReadRequest));
	return MCPResult(Root);
}

// set_bone_track_keys -- replace the keys of one bone track. The engine
// controller stores the keys on consecutive frames 0..N-1, so the three
// arrays carry one entry per frame and must hold the same, non-zero count.
// Params: assetPath, boneName, positions [[x,y,z],...], rotations
// [[x,y,z,w],...] (quaternion), scales [[x,y,z],...].
TSharedPtr<FJsonValue> FAnimationHandlers::HandleSetBoneTrackKeys(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireString(Params, TEXT("assetPath"), AssetPath)) return Err;
	FString BoneName;
	if (auto Err = RequireString(Params, TEXT("boneName"), BoneName)) return Err;

	const TArray<TSharedPtr<FJsonValue>>* PositionsArr = nullptr;
	const TArray<TSharedPtr<FJsonValue>>* RotationsArr = nullptr;
	const TArray<TSharedPtr<FJsonValue>>* ScalesArr = nullptr;
	if (!Params->TryGetArrayField(TEXT("positions"), PositionsArr) || !PositionsArr
		|| !Params->TryGetArrayField(TEXT("rotations"), RotationsArr) || !RotationsArr
		|| !Params->TryGetArrayField(TEXT("scales"), ScalesArr) || !ScalesArr)
	{
		return MCPError(TEXT("Missing required parameters 'positions', 'rotations' and 'scales'"));
	}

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

	// The bone has to be a real skeleton bone: the controller logs an engine
	// error for an unknown one (AnimSequencerController.cpp InsertBoneTrack),
	// which fails an automation test, so the name is checked here first.
	USkeleton* Skeleton = Seq->GetSkeleton();
	if (!Skeleton || Skeleton->GetReferenceSkeleton().FindBoneIndex(FName(*BoneName)) == INDEX_NONE)
	{
		return MCPError(FString::Printf(TEXT("Bone not found in skeleton: %s"), *BoneName));
	}

	TArray<FVector> Positions;
	TArray<FQuat> Rotations;
	TArray<FVector> Scales;
	if (!MCPAnimWriteReadVec3Array(*PositionsArr, Positions)
		|| !MCPAnimWriteReadQuatArray(*RotationsArr, Rotations)
		|| !MCPAnimWriteReadVec3Array(*ScalesArr, Scales))
	{
		return MCPError(TEXT("positions/scales need [x,y,z] entries, rotations a [x,y,z,w] entry"));
	}

	// The engine controller reports an engine error on non-uniform or empty
	// key data (AnimSequencerController.cpp SetBoneTrackKeys), so the arrays
	// are validated here and the call gets the uniform shape it expects.
	const int32 NumKeys = Positions.Num();
	if (NumKeys == 0 || Rotations.Num() != NumKeys || Scales.Num() != NumKeys)
	{
		return MCPError(FString::Printf(
			TEXT("positions, rotations and scales must hold the same non-zero number of keys (got %d, %d, %d)"),
			Positions.Num(), Rotations.Num(), Scales.Num()));
	}

	FScopedTransaction Transaction(NSLOCTEXT("UEMCPBridge", "AnimSetBoneTrackKeys", "Animation: set bone track keys"));
	Seq->Modify();

	// The controller calls happen inside a bracket: notified outside one, they
	// queue DDC compression that asserts on the model mid-edit (the note in
	// SequencerTestFixture.h's CreateTestAnimSequence).
	IAnimationDataController& Controller = Seq->GetController();
	Controller.OpenBracket(FText::FromString(TEXT("Set Bone Track Keys")));

	// AddBoneCurve is not idempotent in the 5.5 controller - it warns on an
	// existing track - so it only runs for a bone without a track yet.
	if (!DataModel->IsValidBoneTrackName(FName(*BoneName)) && !Controller.AddBoneCurve(FName(*BoneName)))
	{
		Controller.CloseBracket();
		return MCPError(FString::Printf(TEXT("Failed to add bone track '%s'"), *BoneName));
	}

	const bool bSuccess = Controller.SetBoneTrackKeys(FName(*BoneName), Positions, Rotations, Scales);
	Controller.CloseBracket();

	if (!bSuccess)
	{
		return MCPError(FString::Printf(TEXT("Failed to set keys on bone track '%s'"), *BoneName));
	}

	Seq->MarkPackageDirty();

	auto Root = MCPSuccess();
	Root->SetStringField(TEXT("assetPath"), AssetPath);
	Root->SetStringField(TEXT("boneName"), BoneName);
	Root->SetNumberField(TEXT("numKeys"), NumKeys);

	// The written frames read back through the read action.
	TSharedPtr<FJsonObject> ReadRequest = MakeShared<FJsonObject>();
	ReadRequest->SetStringField(TEXT("assetPath"), AssetPath);
	ReadRequest->SetStringField(TEXT("boneName"), BoneName);
	ReadRequest->SetNumberField(TEXT("startFrame"), 0);
	ReadRequest->SetNumberField(TEXT("endFrame"), NumKeys - 1);
	MCPAnimWriteMergeState(Root, HandleGetBoneTrackKeys(ReadRequest));
	// The read action reports numKeys as the whole track's key count; the
	// arrays above cover the written window, so the written count wins here
	// and stays consistent with them.
	Root->SetNumberField(TEXT("numKeys"), NumKeys);
	return MCPResult(Root);
}

// copy_bone_pose_between_sequences -- read the evaluated pose of bones from a
// source AnimSequence at a time and write it to a destination AnimSequence as
// keys (Monolith: fixes a partial pose on a target anim without touching its
// other bones).
// Params: sourcePath, destPath, boneNames [..], sourceTime? = 0 (seconds on
// the source), applyToAllDestFrames? = true (write the pose to every dest
// frame, or just frame 0 when false).
TSharedPtr<FJsonValue> FAnimationHandlers::HandleCopyBonePoseBetweenSequences(const TSharedPtr<FJsonObject>& Params)
{
	FString SourcePath;
	if (auto Err = RequireString(Params, TEXT("sourcePath"), SourcePath)) return Err;
	FString DestPath;
	if (auto Err = RequireString(Params, TEXT("destPath"), DestPath)) return Err;

	const TArray<TSharedPtr<FJsonValue>>* BoneNamesArr = nullptr;
	if (!Params->TryGetArrayField(TEXT("boneNames"), BoneNamesArr) || !BoneNamesArr || BoneNamesArr->Num() == 0)
	{
		return MCPError(TEXT("Missing or empty required parameter 'boneNames'"));
	}

	const double SourceTime = OptionalNumber(Params, TEXT("sourceTime"), 0.0);
	const bool bApplyToAllFrames = OptionalBool(Params, TEXT("applyToAllDestFrames"), true);

	UAnimSequence* SourceSeq = LoadAssetByPath<UAnimSequence>(SourcePath);
	if (!SourceSeq)
	{
		return MCPError(FString::Printf(TEXT("Source AnimSequence not found: %s"), *SourcePath));
	}
	UAnimSequence* DestSeq = LoadAssetByPath<UAnimSequence>(DestPath);
	if (!DestSeq)
	{
		return MCPError(FString::Printf(TEXT("Dest AnimSequence not found: %s"), *DestPath));
	}

	if (SourceSeq == DestSeq)
	{
		return MCPError(TEXT("Source and destination sequences must be different"));
	}
	for (int32 Index = 0; Index < BoneNamesArr->Num(); ++Index)
	{
		const auto& Value = (*BoneNamesArr)[Index];
		if (!Value || Value->Type != EJson::String)
		{
			return MCPError(FString::Printf(TEXT("boneNames[%d] is not a string"), Index));
		}
	}

	// Clamp SourceTime to the source sequence's playable range. Out-of-range
	// values (negative, or beyond GetPlayLength()) produce undefined sampling
	// in UAnimSequence::GetBoneTransform - clamp-and-report keeps callers
	// productive without surprising silent extrapolation (Monolith).
	const double OriginalSourceTime = SourceTime;
	const double SourcePlayLength = static_cast<double>(SourceSeq->GetPlayLength());
	const double ClampedSourceTime = FMath::Clamp(SourceTime, 0.0, SourcePlayLength);
	const bool bSourceTimeClamped = !FMath::IsNearlyEqual(ClampedSourceTime, OriginalSourceTime);

	USkeleton* SourceSkel = SourceSeq->GetSkeleton();
	USkeleton* DestSkel = DestSeq->GetSkeleton();
	if (!SourceSkel || !DestSkel)
	{
		return MCPError(TEXT("Source or destination has no skeleton assigned"));
	}

	const IAnimationDataModel* DestDataModel = DestSeq->GetDataModel();
	if (!DestDataModel)
	{
		return MCPError(TEXT("Destination has no animation data model"));
	}

	// NumberOfFrames + 1 = number of keys (0..NumberOfFrames inclusive).
	const int32 DestNumKeys = FMath::Max(1, DestDataModel->GetNumberOfFrames() + 1);
	const int32 KeysToWrite = bApplyToAllFrames ? DestNumKeys : 1;

	FScopedTransaction Transaction(NSLOCTEXT("UEMCPBridge", "AnimCopyBonePose", "Animation: copy bone pose between sequences"));
	DestSeq->Modify();

	IAnimationDataController& Controller = DestSeq->GetController();
	Controller.OpenBracket(FText::FromString(TEXT("Copy Bone Pose Between Sequences")));

	TArray<FString> CopiedBones;
	TArray<TSharedPtr<FJsonValue>> SkippedJson;

	const FReferenceSkeleton& SourceRefSkel = SourceSkel->GetReferenceSkeleton();
	const FReferenceSkeleton& DestRefSkel = DestSkel->GetReferenceSkeleton();

	for (int32 Idx = 0; Idx < BoneNamesArr->Num(); ++Idx)
	{
		const TSharedPtr<FJsonValue>& Val = (*BoneNamesArr)[Idx];
		const FString BoneNameStr = Val->AsString();
		const FName BoneName(*BoneNameStr);

		const int32 SourceBoneIdx = SourceRefSkel.FindBoneIndex(BoneName);
		const int32 DestBoneIdx = DestRefSkel.FindBoneIndex(BoneName);

		if (SourceBoneIdx == INDEX_NONE || DestBoneIdx == INDEX_NONE)
		{
			TSharedPtr<FJsonObject> Skip = MakeShared<FJsonObject>();
			Skip->SetStringField(TEXT("boneName"), BoneNameStr);
			Skip->SetStringField(TEXT("reason"),
				SourceBoneIdx == INDEX_NONE ? TEXT("not in source skeleton") : TEXT("not in dest skeleton"));
			SkippedJson.Add(MakeShared<FJsonValueObject>(Skip));
			continue;
		}

		// Evaluate the source bone transform at the clamped time. In the
		// editor this reads the source's data model; a bone without a track
		// there evaluates to identity (Monolith's comment claims a ref-pose
		// fallback, which the 5.5 editor model does not do).
		FTransform BoneXform = FTransform::Identity;
		SourceSeq->GetBoneTransform(BoneXform, FSkeletonPoseBoneIndex(SourceBoneIdx), ClampedSourceTime, /*bUseRawData=*/true);

		// SetBoneTrackKeys replaces every channel, including constant channels.
		// Preserve the evaluated pose at all untouched frames.
		const bool bExisting = DestDataModel->IsValidBoneTrackName(BoneName);
		TArray<FTransform> Previous;
		if (!bApplyToAllFrames && bExisting)
		{
			DestDataModel->GetBoneTrackTransforms(BoneName, Previous);
			if (Previous.Num() != DestNumKeys && Previous.Num() != 1)
			{
				Controller.CloseBracket();
				return MCPError(FString::Printf(TEXT("Cannot preserve incomplete track '%s'"), *BoneNameStr));
			}
		}
		TArray<FVector> Positions, Scales;
		TArray<FQuat> Rotations;
		for (int32 Frame = 0; Frame < DestNumKeys; ++Frame)
		{
			const FTransform& Pose = Frame < KeysToWrite ? BoneXform :
				(Previous.IsEmpty() ? FTransform::Identity : Previous[Previous.Num() == 1 ? 0 : Frame]);
			Positions.Add(Pose.GetLocation());
			Rotations.Add(Pose.GetRotation());
			Scales.Add(Pose.GetScale3D());
		}
		if ((!bExisting && !Controller.AddBoneCurve(BoneName)) ||
			!Controller.SetBoneTrackKeys(BoneName, Positions, Rotations, Scales))
		{
			Controller.CloseBracket();
			return MCPError(FString::Printf(TEXT("Failed to write bone '%s'. Undo to revert this operation."), *BoneNameStr));
		}
		CopiedBones.Add(BoneNameStr);
	}

	Controller.CloseBracket();
	DestSeq->MarkPackageDirty();

	auto Root = MCPSuccess();
	Root->SetStringField(TEXT("sourcePath"), SourcePath);
	Root->SetStringField(TEXT("destPath"), DestPath);
	Root->SetNumberField(TEXT("sourceTime"), ClampedSourceTime);
	if (bSourceTimeClamped)
	{
		Root->SetNumberField(TEXT("originalSourceTime"), OriginalSourceTime);
		Root->SetNumberField(TEXT("clampedSourceTime"), ClampedSourceTime);
	}
	Root->SetBoolField(TEXT("applyToAllDestFrames"), bApplyToAllFrames);
	Root->SetNumberField(TEXT("keysWrittenPerBone"), KeysToWrite);

	TArray<TSharedPtr<FJsonValue>> CopiedJson;
	for (const FString& B : CopiedBones)
	{
		CopiedJson.Add(MakeShared<FJsonValueString>(B));
	}
	Root->SetArrayField(TEXT("copiedBones"), CopiedJson);
	Root->SetArrayField(TEXT("skippedBones"), SkippedJson);

	// The copied bones' dest tracks read back through the read action, over
	// the frames that were written.
	TArray<TSharedPtr<FJsonValue>> BoneTracks;
	for (const FString& BoneNameStr : CopiedBones)
	{
		TSharedPtr<FJsonObject> ReadRequest = MakeShared<FJsonObject>();
		ReadRequest->SetStringField(TEXT("assetPath"), DestPath);
		ReadRequest->SetStringField(TEXT("boneName"), BoneNameStr);
		ReadRequest->SetNumberField(TEXT("startFrame"), 0);
		ReadRequest->SetNumberField(TEXT("endFrame"), KeysToWrite - 1);
		const TSharedPtr<FJsonValue> TrackState = HandleGetBoneTrackKeys(ReadRequest);
		bool bSuccess = false;
		if (!TrackState || TrackState->Type != EJson::Object ||
			!TrackState->AsObject()->TryGetBoolField(TEXT("success"), bSuccess) || !bSuccess)
		{
			return MCPError(FString::Printf(TEXT("Readback failed after writing '%s'"), *BoneNameStr));
		}
		TrackState->AsObject()->Values.Remove(TEXT("success"));
		BoneTracks.Add(TrackState);
	}
	Root->SetArrayField(TEXT("boneTracks"), BoneTracks);

	return MCPResult(Root);
}