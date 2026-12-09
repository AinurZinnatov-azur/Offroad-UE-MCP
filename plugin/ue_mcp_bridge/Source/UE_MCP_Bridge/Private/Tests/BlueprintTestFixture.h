// Shared fixture for the blueprint tests (UE.MCP.Blueprint.*).
//
// CreateTestBlueprint builds a BPTYPE_Normal Actor Blueprint entirely in
// memory under /Game/__UEMCPTest/ via FKismetEditorUtilities::CreateBlueprint.
// The variable and graph nodes are NOT built here: the test adds them through
// the shipped add_variable / add_node handlers, so the authoring surface under
// test stays the production one. Those two handlers compile and save the
// package, which writes the fixture .uasset under Content/__UEMCPTest/.
//
// CleanupTestBlueprint marks the package garbage with its dirty flag cleared
// so the next GC unloads it without a save prompt, and deletes the .uasset so
// the test project's Content stays clean.
//
// Every function is inline because the header is included by more than one
// test translation unit that can end up in one unity blob (repo rule: no
// file-local copies across files).

#pragma once

#if WITH_DEV_AUTOMATION_TESTS

#include "Engine/Blueprint.h"
#include "GameFramework/Actor.h"
#include "HAL/FileManager.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Misc/AutomationTest.h"
#include "Misc/PackageName.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"

// The dispatch/response helpers (RunAction, SuccessFlag, NumberField,
// ArrayField) live in MaterialTestFixture.h - this file used to duplicate
// them, which the unity-collision audit rejects. Bring the header in so the
// test files can import the helpers unqualified.
#include "MaterialTestFixture.h"

namespace BlueprintSearchFixture
{
	// Fresh in-memory Blueprint /Game/__UEMCPTest/<Name>. Returns nullptr (a
	// null test is the caller's job) if the package or the Blueprint fails.
	// CreateBlueprint checks the name is free in the package, so each test
	// case must use its own unique name.
	inline UBlueprint* CreateTestBlueprint(const FString& Name, UClass* Parent = AActor::StaticClass())
	{
		const FString PackagePath = FString::Printf(TEXT("/Game/__UEMCPTest/%s"), *Name);
		// The authoring handlers persist the fixture .uasset on every run. A
		// stale copy from a previous run leaves the recreated package flagged
		// only partially loaded, which makes the first save fatal ("cannot be
		// saved as it has only been partially loaded"), so evict it first.
		const FString PackageFilename = FPackageName::LongPackageNameToFilename(PackagePath, FPackageName::GetAssetPackageExtension());
		if (IFileManager::Get().FileExists(*PackageFilename))
		{
			IFileManager::Get().Delete(*PackageFilename);
		}
		UPackage* Package = CreatePackage(*PackagePath);
		if (!Package)
		{
			return nullptr;
		}
		return FKismetEditorUtilities::CreateBlueprint(Parent, Package, FName(*Name), BPTYPE_Normal);
	}

	inline void CleanupTestBlueprint(UBlueprint* Blueprint)
	{
		if (!Blueprint)
		{
			return;
		}
		UPackage* Package = Blueprint->GetPackage();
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
