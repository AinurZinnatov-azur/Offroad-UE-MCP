// bake_sequence_to_anim and get_anim_pose (phase 2, task 4 of the Monolith
// port plan).
//
// The bake goes through the engine's own scripting surface,
// USequencerToolsFunctionLibrary::ExportAnimSequence (SequencerTools.h:185):
// it creates its own ULevelSequencePlayer for the sequence in the given world
// (SequencerTools.cpp:352), evaluates the binding's tracks frame by frame over
// the sequence's playback range and records the skeletal mesh component into
// the target UAnimSequence - the same MovieSceneToolHelpers::ExportToAnim-
// Sequence path the Sequencer "Bake" menu runs. No Sequencer editor has to be
// open: nothing on this path touches the asset editor (the GetSequencerFromAsset
// error at ControlRigSequencerEditorLibrary.cpp:200 is not on it).
//
// The target asset is created here when animPath is missing - the recorder
// fills its skeleton and data (SequencerTools.cpp:372, and the engine's own
// Control Rig bake does the same with a transient NewObject<UAnimSequence>,
// ControlRigSequencerEditorLibrary.cpp:1190); an existing UAnimSequence is
// overwritten by the recording. get_anim_pose reads the recorded pose back
// through UAnimPoseExtensions, the same evaluation the animation editors use.

#include "SequencerHandlers.h"

#include "HandlerUtils.h"

#include "ScopedTransaction.h"
#include "Editor.h"
#include "Engine/World.h"
#include "LevelSequence.h"
#include "MovieSceneBindingProxy.h"
#include "Animation/AnimSequence.h"
#include "Animation/AnimSequenceBase.h"
#include "Animation/AnimData/IAnimationDataModel.h"
#include "AnimPose.h"
#include "AnimationBlueprintLibrary.h"
#include "Exporters/AnimSeqExportOption.h"
#include "SequencerTools.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "Misc/Paths.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"

// bake_sequence_to_anim -- export a sequence binding's evaluation into an
// AnimSequence over the sequence's playback range and report the frame count
// read back from the recorded asset.
// Params: sequencePath, actorLabel | bindingName (exactly one), animPath,
// recordInWorldSpace? (default false).
TSharedPtr<FJsonValue> FSequencerHandlers::BakeSequenceToAnim(const TSharedPtr<FJsonObject>& Params)
{
	FString SequencePath;
	if (auto Err = RequireString(Params, TEXT("sequencePath"), SequencePath)) return Err;
	// Exactly one of the two: bindingName reaches a binding that has no actor
	// in the level (a spawnable, or a 5.5 custom binding), which actorLabel
	// cannot - ResolveBinding looks the actor up in the level first.
	FString ActorLabel;
	FString BindingName;
	FString TargetError;
	if (!ReadBindingTargetParams(Params, /*bRequireOne*/ true, ActorLabel, BindingName, TargetError))
	{
		return MCPError(TargetError);
	}
	const bool bByLabel = !ActorLabel.IsEmpty();
	FString AnimPath;
	if (auto Err = RequireString(Params, TEXT("animPath"), AnimPath)) return Err;
	const bool bRecordInWorldSpace = OptionalBool(Params, TEXT("recordInWorldSpace"), false);

	UWorld* World = GetEditorWorld();
	if (!World)
	{
		return MCPError(TEXT("No editor world available"));
	}

	ULevelSequence* Sequence = LoadAssetByPath<ULevelSequence>(SequencePath);
	if (!Sequence)
	{
		return MCPError(FString::Printf(TEXT("LevelSequence not found: %s"), *SequencePath));
	}

	// The existing binding: the export records what the binding possesses, so
	// a missing binding is an error, not something to create. Nothing past
	// here needs the actor itself - the export spawns the binding's object
	// through its own ULevelSequencePlayer (SequencerTools.cpp:352) - so a
	// spawnable binding bakes the same way an actor binding does.
	FString Err;
	const FGuid BindingGuid = bByLabel
		? ResolveBinding(Sequence, ActorLabel, FString(), /*bCreate*/ false, Err)
		: ResolveBindingByName(Sequence, BindingName, Err);
	if (!BindingGuid.IsValid())
	{
		return MCPError(Err);
	}
	const FString TargetKind = bByLabel ? TEXT("actor") : TEXT("binding");
	const FString TargetName = bByLabel ? ActorLabel : BindingName;

	// The target asset: an existing AnimSequence is overwritten by the
	// recording; a missing one is created here. Any other asset class at the
	// path is refused up front instead of colliding with the package name.
	UAnimSequence* Anim = LoadAssetByPath<UAnimSequence>(AnimPath);
	bool bCreated = false;
	if (!Anim)
	{
		if (UObject* Existing = LoadAssetByPath<UObject>(AnimPath))
		{
			return MCPError(FString::Printf(
				TEXT("Asset at '%s' is a %s, not an AnimSequence"),
				*AnimPath, *Existing->GetClass()->GetName()));
		}

		// Package path + asset name out of animPath, the split the create
		// handlers use (object-name suffix included).
		FString PackagePath = AnimPath;
		FString AssetName;
		if (PackagePath.Contains(TEXT(".")))
		{
			FString PackageOnly;
			PackagePath.Split(TEXT("."), &PackageOnly, &AssetName, ESearchCase::CaseSensitive, ESearchDir::FromEnd);
			PackagePath = PackageOnly;
		}
		else
		{
			AssetName = FPaths::GetBaseFilename(PackagePath);
		}
		if (PackagePath.IsEmpty() || AssetName.IsEmpty())
		{
			return MCPError(FString::Printf(TEXT("Invalid 'animPath': %s"), *AnimPath));
		}

		UPackage* Package = CreatePackage(*PackagePath);
		if (!Package)
		{
			return MCPError(FString::Printf(TEXT("Failed to create package '%s' for the animation"), *PackagePath));
		}
		Anim = NewObject<UAnimSequence>(Package, UAnimSequence::StaticClass(), *AssetName, RF_Public | RF_Standalone);
		if (!Anim)
		{
			return MCPError(FString::Printf(TEXT("Failed to create AnimSequence '%s'"), *AnimPath));
		}
		FAssetRegistryModule::AssetCreated(Anim);
		bCreated = true;
	}

	UAnimSeqExportOption* ExportOptions = NewObject<UAnimSeqExportOption>(GetTransientPackage());
	if (!ExportOptions)
	{
		return MCPError(TEXT("Failed to create the animation export options"));
	}
	ExportOptions->bRecordInWorldSpace = bRecordInWorldSpace;

	FScopedTransaction Transaction(NSLOCTEXT("UEMCPBridge", "SequencerBakeToAnim", "Sequencer: bake sequence binding to AnimSequence"));

	const FMovieSceneBindingProxy BindingProxy(BindingGuid, Sequence);
	const bool bExported = USequencerToolsFunctionLibrary::ExportAnimSequence(
		World, Sequence, Anim, ExportOptions, BindingProxy, /*bCreateLink*/ false);
	if (!bExported)
	{
		return MCPError(FString::Printf(
			TEXT("The export failed for %s '%s' in '%s'; the binding must carry a skeletal mesh component"),
			*TargetKind, *TargetName, *SequencePath));
	}

	// The frame count is read back from the recorded asset, not computed from
	// the params (Global Constraints).
	int32 NumFrames = 0;
	UAnimationBlueprintLibrary::GetNumFrames(Anim, NumFrames);

	Anim->GetOutermost()->MarkPackageDirty();

	auto Result = MCPSuccess();
	if (bCreated)
	{
		MCPSetCreated(Result);
	}
	else
	{
		MCPSetExisted(Result);
	}
	Result->SetStringField(TEXT("sequencePath"), SequencePath);
	// Echo whichever of the two addressed the binding, not both: the caller
	// gets back what it asked for.
	if (bByLabel)
	{
		Result->SetStringField(TEXT("actorLabel"), ActorLabel);
	}
	else
	{
		Result->SetStringField(TEXT("bindingName"), BindingName);
	}
	Result->SetStringField(TEXT("animPath"), Anim->GetPathName());
	Result->SetNumberField(TEXT("numFrames"), NumFrames);
	return MCPResult(Result);
}

// get_anim_pose -- the bone poses of an animation at one frame, each
// {bone, location, rotation, scale}. The pose is evaluated with
// UAnimPoseExtensions::GetAnimPoseAtFrame and read per bone with GetBonePose
// in the requested space.
// Params: animPath, frame, bones? (default every bone track), space?
// ("local"|"world", default local), maxResults? (default 50), offset?.
TSharedPtr<FJsonValue> FSequencerHandlers::GetAnimPose(const TSharedPtr<FJsonObject>& Params)
{
	FString AnimPath;
	if (auto Err = RequireString(Params, TEXT("animPath"), AnimPath)) return Err;
	UAnimSequenceBase* Anim = LoadAssetByPath<UAnimSequenceBase>(AnimPath);
	if (!Anim)
	{
		return MCPError(FString::Printf(TEXT("Animation not found: %s"), *AnimPath));
	}

	double FrameValue = 0.0;
	if (!Params->TryGetNumberField(TEXT("frame"), FrameValue))
	{
		return MCPError(TEXT("Missing 'frame' parameter"));
	}
	const int32 Frame = FMath::RoundToInt32(FrameValue);
	if (Frame < 0)
	{
		return MCPError(TEXT("'frame' must not be negative"));
	}

	const FString SpaceParam = OptionalString(Params, TEXT("space"), TEXT("local"));
	EAnimPoseSpaces Space = EAnimPoseSpaces::Local;
	if (SpaceParam.Equals(TEXT("world"), ESearchCase::IgnoreCase))
	{
		Space = EAnimPoseSpaces::World;
	}
	else if (!SpaceParam.Equals(TEXT("local"), ESearchCase::IgnoreCase))
	{
		return MCPError(FString::Printf(TEXT("Unknown space '%s'. Use local or world."), *SpaceParam));
	}

	const int32 Offset = FMath::Max(0, OptionalInt(Params, TEXT("offset"), 0));
	const int32 MaxResults = FMath::Clamp(OptionalInt(Params, TEXT("maxResults"), 50), 1, 5000);

	// The bone universe: the animation's own bone tracks. A requested name
	// without a track is left out - the response reports what matched, and a
	// miss is not an error (bones:["nope"] answers an empty list).
	IAnimationDataModel* DataModel = Anim->GetDataModel();
	if (!DataModel)
	{
		return MCPError(FString::Printf(TEXT("'%s' has no animation data model"), *AnimPath));
	}
	TArray<FName> BoneTrackNames;
	DataModel->GetBoneTrackNames(BoneTrackNames);

	const TSharedPtr<FJsonValue> BonesField = Params->TryGetField(TEXT("bones"));
	if (BonesField.IsValid() && BonesField->Type != EJson::Array)
	{
		return MCPError(TEXT("'bones' must be an array of bone names"));
	}

	TArray<FName> Matched;
	if (BonesField.IsValid())
	{
		const TArray<TSharedPtr<FJsonValue>>* RequestedBones = nullptr;
		BonesField->TryGetArray(RequestedBones);
		if (RequestedBones)
		{
			for (const TSharedPtr<FJsonValue>& BoneValue : *RequestedBones)
			{
				FString BoneName;
				if (BoneValue.IsValid() && BoneValue->TryGetString(BoneName))
				{
					const FName BoneFName(*BoneName);
					if (BoneTrackNames.Contains(BoneFName) && !Matched.Contains(BoneFName))
					{
						Matched.Add(BoneFName);
					}
				}
			}
		}
	}
	else
	{
		Matched = BoneTrackNames;
	}

	// Windowed response, the pagination asset.list (#790) established. An
	// empty match answers without evaluating anything.
	auto Result = MCPSuccess();
	const int32 Total = Matched.Num();
	const int32 End = FMath::Min(Offset + MaxResults, Total);

	TArray<TSharedPtr<FJsonValue>> Bones;
	if (End > Offset)
	{
		// The pose evaluation ensure()s on a time outside the sequence, so the
		// frame is checked first and answered as a clean error.
		const float Time = DataModel->GetFrameRate().AsSeconds(Frame);
		bool bValidTime = false;
		UAnimationBlueprintLibrary::IsValidTime(Anim, Time, bValidTime);
		if (!bValidTime)
		{
			return MCPError(FString::Printf(
				TEXT("Frame %d is outside '%s' (play length %.3f s)"),
				Frame, *AnimPath, Anim->GetPlayLength()));
		}

		FAnimPoseEvaluationOptions EvaluationOptions;
		FAnimPose Pose;
		UAnimPoseExtensions::GetAnimPoseAtFrame(Anim, Frame, EvaluationOptions, Pose);
		if (!Pose.IsValid())
		{
			return MCPError(FString::Printf(
				TEXT("The pose of '%s' at frame %d could not be evaluated"), *AnimPath, Frame));
		}

		for (int32 Index = Offset; Index < End; ++Index)
		{
			const FTransform& BoneTransform =
				UAnimPoseExtensions::GetBonePose(Pose, Matched[Index], Space);
			const FVector Location = BoneTransform.GetLocation();
			const FVector Scale = BoneTransform.GetScale3D();
			const FRotator Rotator = BoneTransform.Rotator();
			TSharedRef<FJsonObject> Entry = MakeShared<FJsonObject>();
			Entry->SetStringField(TEXT("bone"), Matched[Index].ToString());
			Entry->SetArrayField(TEXT("location"), {
				MakeShared<FJsonValueNumber>(Location.X),
				MakeShared<FJsonValueNumber>(Location.Y),
				MakeShared<FJsonValueNumber>(Location.Z),
			});
			// [roll, pitch, yaw], the order the plan's pose spec uses.
			Entry->SetArrayField(TEXT("rotation"), {
				MakeShared<FJsonValueNumber>(Rotator.Roll),
				MakeShared<FJsonValueNumber>(Rotator.Pitch),
				MakeShared<FJsonValueNumber>(Rotator.Yaw),
			});
			Entry->SetArrayField(TEXT("scale"), {
				MakeShared<FJsonValueNumber>(Scale.X),
				MakeShared<FJsonValueNumber>(Scale.Y),
				MakeShared<FJsonValueNumber>(Scale.Z),
			});
			Bones.Add(MakeShared<FJsonValueObject>(Entry));
		}
	}

	Result->SetArrayField(TEXT("bones"), Bones);
	Result->SetStringField(TEXT("animPath"), Anim->GetPathName());
	Result->SetNumberField(TEXT("frame"), Frame);
	Result->SetStringField(TEXT("space"), Space == EAnimPoseSpaces::World ? TEXT("world") : TEXT("local"));
	Result->SetNumberField(TEXT("totalMatched"), Total);
	Result->SetNumberField(TEXT("offset"), Offset);
	const bool bHasMore = End < Total;
	Result->SetBoolField(TEXT("hasMore"), bHasMore);
	if (bHasMore)
	{
		Result->SetNumberField(TEXT("nextOffset"), End);
	}
	return MCPResult(Result);
}