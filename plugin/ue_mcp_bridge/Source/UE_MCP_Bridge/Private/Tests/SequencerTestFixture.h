// Shared fixture for the UE.MCP.Editor.Sequencer.* automation tests (phase 2
// of the Monolith port plan). Engine content only, no Offroad assets: the
// skeletal mesh is the engine's own /Engine/EngineMeshes/SkeletalCube, and
// every package is created in memory under /Game/__UEMCPTest/. Nothing is
// saved to disk. CleanupTestObjects marks packages garbage with the dirty flag
// cleared instead of calling ObjectTools::ForceDeleteObjects, which crashes the
// editor on unsaved assets (Global Constraints).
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
#include "Animation/SkeletalMeshActor.h"
#include "Components/SkeletalMeshComponent.h"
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