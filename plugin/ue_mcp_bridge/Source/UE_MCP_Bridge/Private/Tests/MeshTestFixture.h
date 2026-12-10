// Shared fixture for the mesh automation tests (UE.MCP.Mesh.*).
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
#include "StaticMeshResources.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"

// The dispatch/response helpers (RunAction, SuccessFlag, NumberField,
// ArrayField) live in MaterialTestFixture.h - this file used to duplicate
// them, which the unity-collision audit rejects. Bring the header in so the
// test files can import the helpers unqualified.
#include "MaterialTestFixture.h"

namespace MeshInspectFixture
{
	// Delete any .uasset left over from an earlier run under
	// /Game/__UEMCPTest/<Name>; a stale file makes the recreated package only
	// partially loaded, which would break a later save.
	inline void DeleteStalePackageFile(const FString& PackagePath)
	{
		const FString PackageFilename = FPackageName::LongPackageNameToFilename(PackagePath, FPackageName::GetAssetPackageExtension());
		if (IFileManager::Get().FileExists(*PackageFilename))
		{
			IFileManager::Get().Delete(*PackageFilename);
		}
	}

	// Paint LOD0 vertex instances with a deterministic color derived from the
	// instance index (T rises with the index in 8 steps). The description
	// ships without a registered color attribute, and the attributes ref of
	// an unregistered attribute is empty: assigning through it would
	// dereference null. Registering first fills every existing vertex
	// instance with the engine's default white; registering an attribute
	// that already exists keeps its values. The per-instance writes below
	// overwrite the defaults.
	inline void PaintVertexColors(FMeshDescription* Description)
	{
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

	// Commit the LOD0 description and build render data, so read handlers
	// and snapshot assertions have streams to go through.
	inline bool CommitAndBuild(UStaticMesh* Mesh)
	{
		Mesh->CommitMeshDescription(0);
		TArray<FText> BuildErrors;
		Mesh->Build(/*bInSilent*/ true, &BuildErrors);
		return BuildErrors.Num() == 0;
	}

	// Duplicate an engine mesh into /Game/__UEMCPTest/<Name> and build its
	// render data. Tests pick the source geometry whose edge layout suits the
	// operation under test: every edge of the cube and the sphere sits on a
	// UV seam (each face owns its UV island), which a seam-preserving
	// simplifier is never allowed to collapse.
	//
	// With bPaintVertexColors, LOD0 vertex instances get a deterministic color
	// derived from their index (T rises with the index in 8 steps). Returns
	// nullptr (a null test is the caller's job) on any failure.
	inline UStaticMesh* CreateTestMeshFrom(const FString& SourceAssetPath, const FString& Name, bool bPaintVertexColors)
	{
		const FString PackagePath = FString::Printf(TEXT("/Game/__UEMCPTest/%s"), *Name);
		DeleteStalePackageFile(PackagePath);

		UStaticMesh* Source = LoadObject<UStaticMesh>(nullptr, *SourceAssetPath);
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
			PaintVertexColors(Description);
		}
		if (!CommitAndBuild(Mesh))
		{
			return nullptr;
		}
		return Mesh;
	}

	// Duplicate the engine cube into /Game/__UEMCPTest/<Name> and build its
	// render data.
	inline UStaticMesh* CreateTestMesh(const FString& Name, bool bPaintVertexColors)
	{
		return CreateTestMeshFrom(TEXT("/Engine/BasicShapes/Cube.Cube"), Name, bPaintVertexColors);
	}

	// A generated icosphere (level-3 subdivided icosahedron, 1280 triangles)
	// with one shared UV island: spherical UVs wrap once along a single
	// meridian, every other edge is interior, and the uniform icosahedron
	// lattice keeps every edge within the edge-collapse link condition, so a
	// seam-preserving simplifier can descend far past half. Engine-authored
	// shapes are no good for this at all: the cube and the sphere carry a UV
	// island per face, which makes every edge a seam and freezes the
	// simplifier completely. The icosphere description replaces the
	// duplicated cube shell's LOD0 description wholesale, so package cleanup
	// and build settings plumbing stay shared with CreateTestMeshFrom.
	inline UStaticMesh* CreateTestMeshIcosphere(const FString& Name, bool bPaintVertexColors)
	{
		const FString PackagePath = FString::Printf(TEXT("/Game/__UEMCPTest/%s"), *Name);
		DeleteStalePackageFile(PackagePath);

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

		// Icosahedron: golden-ratio rectangle corners, 20 faces, outward
		// counter-clockwise winding.
		constexpr float Golden = 1.6180339887f;
		const FVector3f BaseVertices[12] = {
			FVector3f(-1, Golden, 0), FVector3f(1, Golden, 0), FVector3f(-1, -Golden, 0), FVector3f(1, -Golden, 0),
			FVector3f(0, -1, Golden), FVector3f(0, 1, Golden), FVector3f(0, -1, -Golden), FVector3f(0, 1, -Golden),
			FVector3f(Golden, 0, -1), FVector3f(Golden, 0, 1), FVector3f(-Golden, 0, -1), FVector3f(-Golden, 0, 1)
		};
		static constexpr int32 BaseFaces[20][3] = {
			{0, 11, 5}, {0, 5, 1}, {0, 1, 7}, {0, 7, 10}, {0, 10, 11},
			{1, 5, 9}, {5, 11, 4}, {11, 10, 2}, {10, 7, 6}, {7, 1, 8},
			{3, 9, 4}, {3, 4, 2}, {3, 2, 6}, {3, 6, 8}, {3, 8, 9},
			{4, 9, 5}, {2, 4, 11}, {6, 2, 10}, {8, 6, 7}, {9, 8, 1}
		};
		TArray<FVector3f> Positions;
		Positions.Reserve(12);
		for (const FVector3f& Base : BaseVertices)
		{
			Positions.Add(Base.GetSafeNormal());
		}
		TArray<int32> Faces;
		Faces.Reserve(60);
		for (const auto& Face : BaseFaces)
		{
			Faces.Append({ Face[0], Face[1], Face[2] });
		}

		// Subdivide three times: every triangle splits into four by its edge
		// midpoints, each midpoint projected back onto the unit sphere.
		for (int32 Level = 0; Level < 3; ++Level)
		{
			TArray<int32> NewFaces;
			NewFaces.Reserve(Faces.Num() * 4);
			TMap<uint64, int32> Midpoints;
			const auto MidpointOf = [&](int32 A, int32 B) -> int32
			{
				const uint64 Key = (static_cast<uint64>(FMath::Min(A, B)) << 32) | static_cast<uint32>(FMath::Max(A, B));
				if (const int32* Found = Midpoints.Find(Key))
				{
					return *Found;
				}
				const int32 NewIndex = Positions.Num();
				Positions.Add((Positions[A] + Positions[B]).GetSafeNormal());
				Midpoints.Add(Key, NewIndex);
				return NewIndex;
			};
			for (int32 FaceStart = 0; FaceStart < Faces.Num(); FaceStart += 3)
			{
				const int32 A = Faces[FaceStart];
				const int32 B = Faces[FaceStart + 1];
				const int32 C = Faces[FaceStart + 2];
				const int32 AB = MidpointOf(A, B);
				const int32 BC = MidpointOf(B, C);
				const int32 CA = MidpointOf(C, A);
				NewFaces.Append({ A, AB, CA });
				NewFaces.Append({ AB, B, BC });
				NewFaces.Append({ CA, BC, C });
				NewFaces.Append({ AB, BC, CA });
			}
			Faces = MoveTemp(NewFaces);
		}

		FMeshDescription Sphere;
		FStaticMeshAttributes SphereAttrs(Sphere);
		SphereAttrs.Register();
		constexpr float Radius = 50.0f;
		TArray<FVertexInstanceID> Instances;
		Instances.Reserve(Positions.Num());
		for (int32 Index = 0; Index < Positions.Num(); ++Index)
		{
			const FVector3f Unit = Positions[Index];
			const FVertexID Vertex = Sphere.CreateVertex();
			SphereAttrs.GetVertexPositions()[Vertex] = Unit * Radius;
			const FVertexInstanceID Instance = Sphere.CreateVertexInstance(Vertex);
			// Spherical UVs: u wraps once along a meridian (the only seam),
			// v spans pole to pole. No vertex sits exactly on a pole, so no
			// pinch point exists.
			const float U = FMath::Atan2(Unit.Y, Unit.X) / (2.0f * static_cast<float>(PI)) + 0.5f;
			const float V = static_cast<float>(FMath::Acos(FMath::Clamp(Unit.Z, -1.0, 1.0))) / static_cast<float>(PI);
			SphereAttrs.GetVertexInstanceUVs().Set(Instance, 0, FVector2f(U, V));
			SphereAttrs.GetVertexInstanceNormals()[Instance] = Unit;
			Instances.Add(Instance);
		}
		const FPolygonGroupID Group = Sphere.CreatePolygonGroup();
		for (int32 FaceStart = 0; FaceStart < Faces.Num(); FaceStart += 3)
		{
			Sphere.CreatePolygon(Group, { Instances[Faces[FaceStart]], Instances[Faces[FaceStart + 1]], Instances[Faces[FaceStart + 2]] });
		}
		*Description = MoveTemp(Sphere);

		if (bPaintVertexColors)
		{
			PaintVertexColors(Description);
		}
		if (!CommitAndBuild(Mesh))
		{
			return nullptr;
		}
		return Mesh;
	}

	// Everything a LOD write must leave untouched on a LOD it does not target:
	// counts, the render UV-channel count, the whole LOD0 FMeshBuildSettings
	// struct (its own equality operator compares every field), NeverStream and
	// the authored screen size. Shared by the LOD and geometry test files.
	struct FLod0Snapshot
	{
		int32 RenderVertices = 0;
		int32 RenderTriangles = 0;
		int32 RenderUvChannels = 0;
		FMeshBuildSettings BuildSettings;
		bool bNeverStream = false;
		float ScreenSize = 0.0f;
		bool bValid = false;
	};

	inline FLod0Snapshot SnapshotLod0(const UStaticMesh* Mesh)
	{
		FLod0Snapshot Snapshot;
		if (!Mesh)
		{
			return Snapshot;
		}
		const FStaticMeshRenderData* RenderData = Mesh->GetRenderData();
		if (!RenderData || RenderData->LODResources.Num() == 0 || Mesh->GetNumSourceModels() == 0)
		{
			return Snapshot;
		}
		const FStaticMeshLODResources& Lod = RenderData->LODResources[0];
		Snapshot.RenderVertices = Lod.GetNumVertices();
		Snapshot.RenderTriangles = Lod.GetNumTriangles();
		Snapshot.RenderUvChannels = Lod.VertexBuffers.StaticMeshVertexBuffer.GetNumTexCoords();
		Snapshot.BuildSettings = Mesh->GetSourceModel(0).BuildSettings;
		Snapshot.bNeverStream = Mesh->NeverStream != 0;
		Snapshot.ScreenSize = Mesh->GetSourceModel(0).ScreenSize.Default;
		Snapshot.bValid = true;
		return Snapshot;
	}

	// Runs compare_meshes with compareAttributes=true and asserts the byte
	// exact LOD0 vertex color / UV equality of Mesh against its pristine
	// duplicate. Returns false (with the failure already recorded) so callers
	// can bail out before drawing conclusions from a broken baseline.
	inline bool AssertAttributesEqual(FAutomationTestBase* Test, FMCPHandlerRegistry& Registry,
		UStaticMesh* Mesh, UStaticMesh* Reference, const FString& Context)
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("assetPathA"), Mesh->GetPathName());
		Request->SetStringField(TEXT("assetPathB"), Reference->GetPathName());
		Request->SetBoolField(TEXT("compareAttributes"), true);
		const TSharedPtr<FJsonObject> Response = MaterialTestActions::RunAction(
			Test, Registry, TEXT("compare_meshes"), Request);
		if (!Response)
		{
			return false;
		}
		Test->TestTrue(FString::Printf(TEXT("%s: attribute comparison succeeds"), *Context),
			MaterialTestActions::SuccessFlag(Response));
		Test->TestTrue(FString::Printf(TEXT("%s: LOD0 vertex colors are byte-identical"), *Context),
			Response->GetBoolField(TEXT("vertexColorsEqual")));
		Test->TestTrue(FString::Printf(TEXT("%s: LOD0 UVs are byte-identical"), *Context),
			Response->GetBoolField(TEXT("uvsEqual")));
		return MaterialTestActions::SuccessFlag(Response)
			&& Response->GetBoolField(TEXT("vertexColorsEqual"))
			&& Response->GetBoolField(TEXT("uvsEqual"));
	}

	// Translate every LOD0 vertex position by Delta and rebuild the render
	// data, so a test can turn the symmetric engine shapes into an asymmetric
	// fixture whose mirrored bounds are actually observable.
	inline bool OffsetMeshPositions(UStaticMesh* Mesh, const FVector3f& Delta)
	{
		FMeshDescription* Description = Mesh ? Mesh->GetMeshDescription(0) : nullptr;
		if (!Description)
		{
			return false;
		}
		FStaticMeshAttributes Attributes(*Description);
		TVertexAttributesRef<FVector3f> Positions = Attributes.GetVertexPositions();
		for (const FVertexID VertexID : Description->Vertices().GetElementIDs())
		{
			Positions[VertexID] += Delta;
		}
		return CommitAndBuild(Mesh);
	}

	// Delete LOD0's first polygon (leaving an open boundary loop where it
	// used to be) and rebuild the render data, the hole-fill fixture.
	inline bool DeleteFirstPolygon(UStaticMesh* Mesh)
	{
		FMeshDescription* Description = Mesh ? Mesh->GetMeshDescription(0) : nullptr;
		if (!Description)
		{
			return false;
		}
		TArray<FPolygonID> PolygonIDs;
		for (const FPolygonID PolygonID : Description->Polygons().GetElementIDs())
		{
			PolygonIDs.Add(PolygonID);
		}
		if (PolygonIDs.Num() == 0)
		{
			return false;
		}
		Description->DeletePolygon(PolygonIDs[0]);
		return CommitAndBuild(Mesh);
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
