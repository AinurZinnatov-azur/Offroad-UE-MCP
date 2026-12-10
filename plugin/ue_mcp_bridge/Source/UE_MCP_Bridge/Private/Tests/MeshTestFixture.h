// Shared fixture for the mesh inspection tests (UE.MCP.Mesh.Inspect.*).
//
// CreateTestMesh duplicates the engine cube into an in-memory
// /Game/__UEMCPTest/ package, so every assertion runs against known geometry
// and nothing is saved to disk. The duplicated mesh owns its mesh-description
// bulk data (the bulk-data object's outer is the mesh, so the duplication
// deep-copies it), which is what makes painting vertex colors safe: the
// description is unpacked and committed through the duplicate only, and the
// engine cube's source is never touched. A final Build(false) produces the
// render-data streams the read handlers go through.
//
// CleanupTestMesh marks the package garbage with its dirty flag cleared and
// removes any .uasset left over from an earlier run - a stale file makes the
// recreated package only partially loaded, which would break a later save.
//
// Every function is inline because the header is included by more than one
// test translation unit that can end up in one unity blob (repo rule: no
// file-local copies across files).

#pragma once

#if WITH_DEV_AUTOMATION_TESTS

#include "Engine/StaticMesh.h"
#include "HAL/FileManager.h"
#include "Misc/AutomationTest.h"
#include "Misc/PackageName.h"
#include "StaticMeshAttributes.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"

// The dispatch/response helpers (RunAction, SuccessFlag, NumberField,
// ArrayField) live in MaterialTestFixture.h - this file used to duplicate
// them, which the unity-collision audit rejects. Bring the header in so the
// test files can import the helpers unqualified.
#include "MaterialTestFixture.h"

namespace MeshInspectFixture
{
	// Duplicate the engine cube into /Game/__UEMCPTest/<Name> and build its
	// render data. With bPaintVertexColors, LOD0 vertex instances get a
	// deterministic color derived from their index (T rises with the index in
	// 8 steps). Returns nullptr (a null test is the caller's job) on any
	// failure.
	inline UStaticMesh* CreateTestMesh(const FString& Name, bool bPaintVertexColors)
	{
		const FString PackagePath = FString::Printf(TEXT("/Game/__UEMCPTest/%s"), *Name);
		const FString PackageFilename = FPackageName::LongPackageNameToFilename(PackagePath, FPackageName::GetAssetPackageExtension());
		if (IFileManager::Get().FileExists(*PackageFilename))
		{
			IFileManager::Get().Delete(*PackageFilename);
		}

		UStaticMesh* Source = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
		if (!Source)
		{
			return nullptr;
		}
		UPackage* Package = CreatePackage(*PackagePath);
		if (!Package)
		{
			return nullptr;
		}
		UStaticMesh* Mesh = DuplicateObject(Source, Package, FName(*Name));
		if (!Mesh)
		{
			return nullptr;
		}

		FMeshDescription* Description = Mesh->GetMeshDescription(0);
		if (!Description)
		{
			return nullptr;
		}
		if (bPaintVertexColors)
		{
			// The engine cube ships without a registered color attribute, and
			// the attributes ref of an unregistered attribute is empty:
			// assigning through it would dereference null. Registering first
			// fills every existing vertex instance with the engine's default
			// white; registering an attribute that already exists keeps its
			// values. The per-instance writes below overwrite the defaults.
			Description->VertexInstanceAttributes().RegisterAttribute<FVector4f>(
				MeshAttribute::VertexInstance::Color, 1,
				FVector4f(1.0f, 1.0f, 1.0f, 1.0f),
				EMeshAttributeFlags::Lerpable | EMeshAttributeFlags::Mandatory);
			FStaticMeshAttributes Attributes(*Description);
			TVertexInstanceAttributesRef<FVector4f> Colors = Attributes.GetVertexInstanceColors();
			for (const FVertexInstanceID InstanceID : Description->VertexInstances().GetElementIDs())
			{
				const float T = static_cast<float>(InstanceID.GetValue() % 8) / 7.0f;
				Colors[InstanceID] = FVector4f(T, 1.0f - T, 0.5f, 1.0f);
			}
		}
		Mesh->CommitMeshDescription(0);

		TArray<FText> BuildErrors;
		Mesh->Build(/*bInSilent*/ true, &BuildErrors);
		if (BuildErrors.Num() > 0)
		{
			return nullptr;
		}
		return Mesh;
	}

	// Same cleanup contract as the blueprint fixture: mark the package garbage
	// with its dirty flag cleared so the next GC unloads it without a save
	// prompt, and delete the on-disk file so the project's Content stays clean.
	inline void CleanupTestMesh(UStaticMesh* Mesh)
	{
		if (!Mesh)
		{
			return;
		}
		UPackage* Package = Mesh->GetPackage();
		if (!Package || Package->HasAnyFlags(RF_ClassDefaultObject))
		{
			return;
		}
		const FString PackageFilename = FPackageName::LongPackageNameToFilename(Package->GetName(), FPackageName::GetAssetPackageExtension());
		Package->SetDirtyFlag(false);
		Package->MarkAsGarbage();
		IFileManager::Get().Delete(*PackageFilename, false, false, true);
	}
}

#endif
