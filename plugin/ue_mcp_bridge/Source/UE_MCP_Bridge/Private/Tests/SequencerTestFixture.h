// Shared fixture for the UE.MCP.Editor.Sequencer.* automation tests. Engine
// content only, no Offroad assets: the
// skeletal mesh is the engine's own /Engine/EngineMeshes/SkeletalCube, and
// every package is created in memory under /Game/__UEMCPTest/. Nothing is
// saved to disk. CleanupTestObjects marks packages garbage with the dirty flag
// cleared instead of calling ObjectTools::ForceDeleteObjects, which crashes the
// editor on unsaved assets.
//
// Functions are inline in a named namespace: the module builds as a unity
// build, so anonymous-namespace helpers in a header shared by two .cpp files
// would collide when both land in the same blob.

#pragma once

#include "CoreMinimal.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "Editor.h"
#include "Engine/SkeletalMesh.h"
#include "LevelSequence.h"
#include "MovieScene.h"
#include "Animation/AnimSequence.h"
#include "Animation/AnimCurveTypes.h"
#include "Animation/AnimData/CurveIdentifier.h"
#include "Animation/AnimData/IAnimationDataController.h"
#include "Animation/Skeleton.h"
#include "Animation/SkeletalMeshActor.h"
#include "Components/SkeletalMeshComponent.h"
#include "Curves/RichCurve.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"

namespace UEMCPTest
{
	/** Create an in-memory Level Sequence at /Game/__UEMCPTest/<Name>,
	 *  initialized with a 30 fps display rate. Registered with the asset
	 *  registry (as the production create handler does) so both LoadObject and
	 *  UEditorAssetLibrary::LoadAsset find it. The caller owns cleanup: pass
	 *  the sequence to CleanupTestObjects. */
	inline ULevelSequence* CreateTestSequence(const FString& Name)
	{
		const FString PackagePath = FString::Printf(TEXT("/Game/__UEMCPTest/%s"), *Name);
		UPackage* Package = CreatePackage(*PackagePath);
		if (!Package)
		{
			return nullptr;
		}
		ULevelSequence* Sequence = NewObject<ULevelSequence>(
			Package, ULevelSequence::StaticClass(), *Name, RF_Public | RF_Standalone);
		if (!Sequence)
		{
			return nullptr;
		}
		Sequence->Initialize();
		// Initialize() reads the display rate from a CVar; pin it so tests that
		// reason in frames are not at the mercy of editor settings.
		if (UMovieScene* MovieScene = Sequence->GetMovieScene())
		{
			MovieScene->SetDisplayRate(FFrameRate(30, 1));
		}
		FAssetRegistryModule::AssetCreated(Sequence);
		return Sequence;
	}

	/** Create an in-memory AnimSequence at /Game/__UEMCPTest/<Name> bound to
	 *  the engine SkeletalCube's skeleton. Authored through
	 *  IAnimationDataController - the same
	 *  interface the read handlers go through - at 30 fps: NumFrames frames of
	 *  root bone transforms (index 0 of the reference skeleton, zero position
	 *  / identity rotation / unit scale on every frame) plus one float curve
	 *  "TestCurve" with two keys (value 1 at frame 0, value 2 at the last
	 *  frame). The caller owns cleanup: pass the sequence to
	 *  CleanupTestObjects. */
	inline UAnimSequence* CreateTestAnimSequence(const FString& Name, int32 NumFrames)
	{
		const FString PackagePath = FString::Printf(TEXT("/Game/__UEMCPTest/%s"), *Name);
		UPackage* Package = CreatePackage(*PackagePath);
		if (!Package)
		{
			return nullptr;
		}
		UAnimSequence* Sequence = NewObject<UAnimSequence>(
			Package, UAnimSequence::StaticClass(), *Name, RF_Public | RF_Standalone);
		if (!Sequence)
		{
			return nullptr;
		}
		USkeletalMesh* Mesh = LoadObject<USkeletalMesh>(
			nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube"));
		USkeleton* Skeleton = Mesh ? Mesh->GetSkeleton() : nullptr;
		if (!Skeleton)
		{
			return nullptr;
		}
		Sequence->SetSkeleton(Skeleton);

		// AddBoneCurve validates the bone against the skeleton's reference
		// skeleton and logs an engine error on a miss (which fails an
		// automation test), so the keyed track has to carry a real bone name:
		// index 0 of the reference skeleton is the root.
		const FReferenceSkeleton& RefSkel = Skeleton->GetReferenceSkeleton();
		if (RefSkel.GetNum() <= 0 || NumFrames < 1)
		{
			return nullptr;
		}
		const FName RootBoneName = RefSkel.GetBoneName(0);

		IAnimationDataController& Controller = Sequence->GetController();
		// Authoring happens inside a bracket, exactly like the engine's own
		// UAnimSequence::PopulateModel (AnimSequence.cpp:4259-4323). Each
		// controller call notifies outside a bracket, and UAnimSequenceBase
		// answers those by queueing DDC compression (HandleTrackDataChanged ->
		// BeginCacheDerivedDataForCurrentPlatform), whose worker thread evaluates
		// the Control Rig against a half-built model and asserts on the stale
		// IsControlActive array (FKControlRig.cpp:125). Inside a bracket the
		// notify collector suppresses that queuing, and the model refreshes the
		// rig's active-control array on the bracket-internal notifies instead.
		Controller.OpenBracket(
			FText::FromString(TEXT("CreateTestAnimSequence")), /*bShouldTransact*/ false);
		// The editor's data model for a UAnimSequence is the Sequencer-based
		// UAnimationSequencerDataModel (AnimationData plugin), whose controller
		// works against a MovieScene with one Control Rig track. InitializeModel
		// builds that MovieScene - the engine's own UAnimSequenceFactory calls
		// it the same way (AnimSequenceFactory.cpp:76) - and every controller
		// call below dereferences it, so it has to come first.
		Controller.InitializeModel();
		// No transactions: the fixture builds a throwaway in-memory asset and
		// the tests run headless.
		Controller.SetFrameRate(FFrameRate(30, 1), /*bShouldTransact*/ false);
		Controller.SetNumberOfFrames(FFrameNumber(NumFrames), /*bShouldTransact*/ false);

		// The editor model stores bone tracks dense, one key per frame (key
		// index == frame number), so NumFrames + 1 entries cover frames
		// 0..NumFrames: zero position, identity rotation, unit scale.
		const int32 NumKeys = NumFrames + 1;
		TArray<FVector> Positions;
		Positions.SetNum(NumKeys);
		for (FVector& P : Positions) { P = FVector::ZeroVector; }
		TArray<FQuat> Rotations;
		Rotations.SetNum(NumKeys);
		for (FQuat& Q : Rotations) { Q = FQuat::Identity; }
		TArray<FVector> Scales;
		Scales.SetNum(NumKeys);
		for (FVector& S : Scales) { S = FVector::OneVector; }
		Controller.AddBoneCurve(RootBoneName, /*bShouldTransact*/ false);
		Controller.SetBoneTrackKeys(
			RootBoneName, Positions, Rotations, Scales, /*bShouldTransact*/ false);

		// One float curve with two keys: value 1 at frame 0, value 2 at the
		// last frame (its time in seconds through the sampling rate).
		const FAnimationCurveIdentifier TestCurveId(
			FName(TEXT("TestCurve")), ERawCurveTrackTypes::RCT_Float);
		Controller.AddCurve(TestCurveId, /*CurveFlags*/ 0x00000004, /*bShouldTransact*/ false);
		const TArray<FRichCurveKey> CurveKeys = {
			FRichCurveKey(0.0f, 1.0f),
			FRichCurveKey(
				static_cast<float>(Sequence->GetSamplingFrameRate().AsSeconds(FFrameTime(NumFrames))), 2.0f),
		};
		Controller.SetCurveKeys(TestCurveId, CurveKeys, /*bShouldTransact*/ false);

		// Mark the model populated, as the engine's factory does: the model
		// rebuilds the Control Rig section's channel proxy on this notification,
		// which is what makes the keyed values readable back.
		Controller.NotifyPopulated();
		Controller.CloseBracket(/*bShouldTransact*/ false);

		// Finish the initial ACL build before the test edits these same tracks.
		Sequence->CacheDerivedDataForCurrentPlatform();
		FAssetRegistryModule::AssetCreated(Sequence);
		return Sequence;
	}

	/** Spawn an ASkeletalMeshActor carrying the engine SkeletalCube mesh into
	 *  the editor world and give it the editor label. The component is the
	 *  actor's root SkeletalMeshComponent0 (created by the actor constructor).
	 *  Returns nullptr when there is no editor world or the mesh does not
	 *  load. The caller owns cleanup: pass the actor to CleanupTestObjects. */
	inline ASkeletalMeshActor* SpawnSkeletalCube(const FString& Label)
	{
		UWorld* World = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
		if (!World)
		{
			return nullptr;
		}
		USkeletalMesh* Mesh = LoadObject<USkeletalMesh>(
			nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube"));
		if (!Mesh)
		{
			return nullptr;
		}
		ASkeletalMeshActor* Actor = World->SpawnActor<ASkeletalMeshActor>(
			ASkeletalMeshActor::StaticClass(), FVector::ZeroVector, FRotator::ZeroRotator);
		if (!Actor)
		{
			return nullptr;
		}
		Actor->SetActorLabel(Label);
		if (USkeletalMeshComponent* MeshComponent = Actor->FindComponentByClass<USkeletalMeshComponent>())
		{
			MeshComponent->SetSkeletalMesh(Mesh);
		}
		return Actor;
	}

	/** Clean up objects the fixture (or a test) created. Actors are destroyed;
	 *  every other object's package, when it lives under /Game/__UEMCPTest/,
	 *  is marked garbage with the dirty flag cleared so the next GC unloads it
	 *  without a save prompt. Null, already-destroyed and already-garbage
	 *  entries are skipped. */
	inline void CleanupTestObjects(const TArray<UObject*>& Objects)
	{
		for (UObject* Object : Objects)
		{
			if (!Object)
			{
				continue;
			}
			if (AActor* Actor = Cast<AActor>(Object))
			{
				if (!Actor->IsActorBeingDestroyed())
				{
					Actor->Destroy();
				}
				continue;
			}
			UPackage* Package = Object->GetPackage();
			if (!Package || Package->HasAnyFlags(RF_ClassDefaultObject) || Package->HasAnyFlags(RF_MirroredGarbage))
			{
				continue;
			}
			if (Package->GetName().StartsWith(TEXT("/Game/__UEMCPTest")))
			{
				Package->SetDirtyFlag(false);
				Package->MarkAsGarbage();
			}
		}
	}
}