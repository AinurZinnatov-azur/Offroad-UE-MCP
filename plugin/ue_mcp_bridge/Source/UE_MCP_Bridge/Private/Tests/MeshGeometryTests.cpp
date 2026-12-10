// Coverage for the geometry write actions: simplify_mesh, mirror_mesh and
// fill_mesh_holes.
//
// All three rewrite LOD0, so their invariant differs from the LOD actions':
// the targeted LOD's geometry changes by design, but its build plumbing must
// not - the render UV-channel count, the whole LOD0 FMeshBuildSettings
// struct, NeverStream and the authored screen size come out exactly as they
// went in. On the attributes: mirror keeps the vertex color and UV streams
// byte-identical (it moves positions and flips winding, it does not touch
// instance attributes), simplify keeps every remaining vertex's color inside
// the original color set (a simplifier that blends colors across a collapse
// is broken for painted meshes) and never grows the UV seam count, and a
// hole-free mesh passes through fill_mesh_holes byte-identical.
//
// Fixture meshes live in in-memory /Game/__UEMCPTest/ packages and are
// cleaned up without a save; attribute baselines are pristine duplicates of
// the fixture taken before the operation runs.

#if WITH_DEV_AUTOMATION_TESTS

#include "Handlers/AssetHandlers.h"
#include "HandlerRegistry.h"
#include "HandlerUtils.h"
#include "MeshTestFixture.h"
#include "Misc/AutomationTest.h"
#include "Engine/StaticMesh.h"
#include "MeshDescription.h"
#include "StaticMeshAttributes.h"
#include "StaticMeshResources.h"

namespace MeshGeometryTest
{
	// The build plumbing a LOD0-targeted geometry action must leave untouched
	// (counts move by design; these do not).
	inline void AssertLod0SettingsUnchanged(FAutomationTestBase* Test, const MeshInspectFixture::FLod0Snapshot& Before,
		const UStaticMesh* Mesh, const FString& Context)
	{
		const MeshInspectFixture::FLod0Snapshot After = MeshInspectFixture::SnapshotLod0(Mesh);
		Test->TestTrue(FString::Printf(TEXT("%s: LOD0 snapshot taken both times"), *Context),
			Before.bValid && After.bValid);
		if (!Before.bValid || !After.bValid)
		{
			return;
		}
		Test->TestEqual(FString::Printf(TEXT("%s: LOD0 render UV channel count unchanged"), *Context),
			After.RenderUvChannels, Before.RenderUvChannels);
		Test->TestFalse(FString::Printf(TEXT("%s: LOD0 build settings unchanged (every field)"), *Context),
			After.BuildSettings != Before.BuildSettings);
		Test->TestEqual(FString::Printf(TEXT("%s: NeverStream unchanged"), *Context),
			After.bNeverStream, Before.bNeverStream);
		Test->TestTrue(FString::Printf(TEXT("%s: LOD0 screen size unchanged"), *Context),
			FMath::IsNearlyEqual(After.ScreenSize, Before.ScreenSize, 1e-6));
	}

	// Distinct vertex instance colors of a description, at exact float values.
	inline TArray<FVector4f> DistinctVertexColors(FMeshDescription* Description)
	{
		TArray<FVector4f> Distinct;
		if (!Description)
		{
			return Distinct;
		}
		FStaticMeshAttributes Attributes(*Description);
		TVertexInstanceAttributesConstRef<FVector4f> Colors = Attributes.GetVertexInstanceColors();
		if (!Colors.IsValid())
		{
			return Distinct;
		}
		for (const FVertexInstanceID InstanceID : Description->VertexInstances().GetElementIDs())
		{
			Distinct.AddUnique(Colors[InstanceID]);
		}
		return Distinct;
	}

	// LOD0 triangle count from the built render data, -1 when absent.
	inline int32 RenderTriangles(const UStaticMesh* Mesh)
	{
		const FStaticMeshRenderData* RenderData = Mesh ? Mesh->GetRenderData() : nullptr;
		return (RenderData && RenderData->LODResources.Num() > 0)
			? RenderData->LODResources[0].GetNumTriangles() : -1;
	}

	// Seam vertices of UV channel 0 through get_mesh_uvs - the description
	// seam count the geometry responses do not carry. -1 when unavailable.
	inline int32 Uv0Seams(FAutomationTestBase* Test, FMCPHandlerRegistry& Registry, UStaticMesh* Mesh)
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("assetPath"), Mesh->GetPathName());
		const TSharedPtr<FJsonObject> Response = MaterialTestActions::RunAction(Test, Registry, TEXT("get_mesh_uvs"), Request);
		if (!Response || !MaterialTestActions::SuccessFlag(Response))
		{
			return -1;
		}
		const TArray<TSharedPtr<FJsonValue>> Channels = MaterialTestActions::ArrayField(Response, TEXT("channels"));
		double Seams = -1;
		if (Channels.Num() > 0 && Channels[0]->Type == EJson::Object)
		{
			Channels[0]->AsObject()->TryGetNumberField(TEXT("seams"), Seams);
		}
		return static_cast<int32>(Seams);
	}

	// LOD0 bounds through get_mesh_bounds (render data, so post-rebuild),
	// false with the failure recorded when the action fails.
	inline bool GetBounds(FAutomationTestBase* Test, FMCPHandlerRegistry& Registry, UStaticMesh* Mesh, FBox& OutBox)
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("assetPath"), Mesh->GetPathName());
		const TSharedPtr<FJsonObject> Response = MaterialTestActions::RunAction(Test, Registry, TEXT("get_mesh_bounds"), Request);
		if (!Response || !MaterialTestActions::SuccessFlag(Response))
		{
			return false;
		}
		const TSharedPtr<FJsonObject>* MinObj = nullptr;
		const TSharedPtr<FJsonObject>* MaxObj = nullptr;
		if (!Response->TryGetObjectField(TEXT("min"), MinObj) || !MinObj ||
			!Response->TryGetObjectField(TEXT("max"), MaxObj) || !MaxObj)
		{
			return false;
		}
		double X = 0.0, Y = 0.0, Z = 0.0;
		(*MinObj)->TryGetNumberField(TEXT("x"), X); (*MinObj)->TryGetNumberField(TEXT("y"), Y); (*MinObj)->TryGetNumberField(TEXT("z"), Z);
		OutBox.Min = FVector(X, Y, Z);
		(*MaxObj)->TryGetNumberField(TEXT("x"), X); (*MaxObj)->TryGetNumberField(TEXT("y"), Y); (*MaxObj)->TryGetNumberField(TEXT("z"), Z);
		OutBox.Max = FVector(X, Y, Z);
		return true;
	}

	inline TSharedPtr<FJsonObject> MakeMeshRequest(const FString& AssetPath)
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("assetPath"), AssetPath);
		return Request;
	}
}

// simplify_mesh: the icosphere descends from 1280 triangles to the requested
// budget without growing UV seams or inventing vertex colors, and every
// malformed request is rejected before the mesh moves.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMeshGeometrySimplifyTest,
	"UE.MCP.Mesh.Geometry.Simplify",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMeshGeometrySimplifyTest::RunTest(const FString& Parameters)
{
	UStaticMesh* Mesh = MeshInspectFixture::CreateTestMeshIcosphere(TEXT("MeshGeoSimplifyIcosphere"), /*bPaintVertexColors*/ true);
	TestNotNull(TEXT("fixture icosphere created"), Mesh);
	if (!Mesh)
	{
		return true;
	}
	UStaticMesh* Reference = DuplicateObject(Mesh, Mesh->GetOutermost(), TEXT("MeshGeoSimplifyRef"));
	TestNotNull(TEXT("pristine reference duplicate created"), Reference);

	FMCPHandlerRegistry Registry;
	FAssetHandlers::RegisterHandlers(Registry);

	const MeshInspectFixture::FLod0Snapshot Before = MeshInspectFixture::SnapshotLod0(Mesh);
	TestTrue(TEXT("baseline snapshot valid"), Before.bValid);
	const TArray<FVector4f> OriginalColors = MeshGeometryTest::DistinctVertexColors(Mesh->GetMeshDescription(0));
	const int32 SeamsBefore = MeshGeometryTest::Uv0Seams(this, Registry, Mesh);
	TestTrue(TEXT("baseline carries painted colors"), OriginalColors.Num() > 0);
	TestTrue(TEXT("baseline seam count readable"), SeamsBefore >= 0);
	const int32 TrisBefore = MeshGeometryTest::RenderTriangles(Mesh);
	TestTrue(TEXT("baseline has triangles"), TrisBefore > 0);

	// Malformed requests, all rejected before any mutation: no target at all,
	// both targets at once, an out-of-range LOD, a budget above the current
	// triangle count and one below the simplifier's four-triangle floor.
	TSharedPtr<FJsonObject> Request;

	Request = MeshGeometryTest::MakeMeshRequest(Mesh->GetPathName());
	const TSharedPtr<FJsonObject> NoTarget = MaterialTestActions::RunAction(this, Registry, TEXT("simplify_mesh"), Request);
	TestTrue(TEXT("a call with neither targetTriangles nor targetPercent is rejected"),
		NoTarget && !MaterialTestActions::SuccessFlag(NoTarget));

	Request = MeshGeometryTest::MakeMeshRequest(Mesh->GetPathName());
	Request->SetNumberField(TEXT("targetTriangles"), 320);
	Request->SetNumberField(TEXT("targetPercent"), 25);
	const TSharedPtr<FJsonObject> BothTargets = MaterialTestActions::RunAction(this, Registry, TEXT("simplify_mesh"), Request);
	TestTrue(TEXT("a call with both targets is rejected"), BothTargets && !MaterialTestActions::SuccessFlag(BothTargets));

	Request = MeshGeometryTest::MakeMeshRequest(Mesh->GetPathName());
	Request->SetNumberField(TEXT("targetTriangles"), 320);
	Request->SetNumberField(TEXT("lod"), 5);
	const TSharedPtr<FJsonObject> BadLod = MaterialTestActions::RunAction(this, Registry, TEXT("simplify_mesh"), Request);
	TestTrue(TEXT("an out-of-range LOD is rejected"), BadLod && !MaterialTestActions::SuccessFlag(BadLod));

	Request = MeshGeometryTest::MakeMeshRequest(Mesh->GetPathName());
	Request->SetNumberField(TEXT("targetTriangles"), 999999);
	const TSharedPtr<FJsonObject> TooBig = MaterialTestActions::RunAction(this, Registry, TEXT("simplify_mesh"), Request);
	TestTrue(TEXT("a budget above the current triangle count is rejected"), TooBig && !MaterialTestActions::SuccessFlag(TooBig));

	Request = MeshGeometryTest::MakeMeshRequest(Mesh->GetPathName());
	Request->SetNumberField(TEXT("targetTriangles"), 2);
	const TSharedPtr<FJsonObject> TooSmall = MaterialTestActions::RunAction(this, Registry, TEXT("simplify_mesh"), Request);
	TestTrue(TEXT("a budget below four triangles is rejected"), TooSmall && !MaterialTestActions::SuccessFlag(TooSmall));

	// None of the rejected calls may have touched the mesh.
	TestEqual(TEXT("rejected calls leave the triangle count alone"),
		MeshGeometryTest::RenderTriangles(Mesh), TrisBefore);
	MeshGeometryTest::AssertLod0SettingsUnchanged(this, Before, Mesh, TEXT("after rejected calls"));
	MeshInspectFixture::AssertAttributesEqual(this, Registry, Mesh, Reference, TEXT("after rejected calls"));

	// The real reduction: 1280 triangles down to a 320-triangle budget.
	Request = MeshGeometryTest::MakeMeshRequest(Mesh->GetPathName());
	Request->SetNumberField(TEXT("targetTriangles"), 320);
	const TSharedPtr<FJsonObject> Simplified = MaterialTestActions::RunAction(this, Registry, TEXT("simplify_mesh"), Request);
	if (Simplified && MaterialTestActions::SuccessFlag(Simplified))
	{
		const int32 ReportedBefore = MaterialTestActions::NumberField(Simplified, TEXT("trianglesBefore"));
		const int32 ReportedAfter = MaterialTestActions::NumberField(Simplified, TEXT("trianglesAfter"));
		AddInfo(FString::Printf(TEXT("simplify_mesh: target=320 reported before=%d after=%d render=%d"),
			ReportedBefore, ReportedAfter, MeshGeometryTest::RenderTriangles(Mesh)));
		TestEqual(TEXT("the response reports the pre-simplify triangle count"), ReportedBefore, TrisBefore);
		TestTrue(TEXT("the LOD has fewer triangles than before"),
			ReportedAfter > 0 && ReportedAfter < TrisBefore);
		TestTrue(TEXT("the target budget was respected"), ReportedAfter <= 320 + 64);

		// The render data carries what the response promised.
		TestEqual(TEXT("render triangles match the response"),
			MeshGeometryTest::RenderTriangles(Mesh), ReportedAfter);

		// Seams: a seam-preserving simplifier never adds seam vertices.
		const int32 SeamsAfter = MeshGeometryTest::Uv0Seams(this, Registry, Mesh);
		TestTrue(TEXT("UV seams did not grow"), SeamsAfter >= 0 && SeamsAfter <= SeamsBefore);

		// Vertex colors: every remaining instance keeps a color from the
		// original set, at exact float values.
		const TArray<FVector4f> RemainingColors = MeshGeometryTest::DistinctVertexColors(Mesh->GetMeshDescription(0));
		TestTrue(TEXT("the simplified LOD still carries colors"), RemainingColors.Num() > 0);
		for (const FVector4f& Color : RemainingColors)
		{
			TestTrue(FString::Printf(TEXT("remaining color (%.4f, %.4f, %.4f, %.4f) is from the original set"),
				Color.X, Color.Y, Color.Z, Color.W), OriginalColors.Contains(Color));
		}

		// The response re-reads the mesh: the LOD table and the vertex color
		// summary must be present and consistent.
		const TSharedPtr<FJsonObject>* VcSummary = nullptr;
		TestTrue(TEXT("the response carries the vertex color summary"),
			Simplified->TryGetObjectField(TEXT("vertexColors"), VcSummary) && VcSummary != nullptr);
		TestTrue(TEXT("the rewritten LOD still reports painted colors"),
			VcSummary && VcSummary->Get()->GetBoolField(TEXT("hasVertexColors")));
		TestTrue(TEXT("the response carries the re-read LOD table"),
			MaterialTestActions::ArrayField(Simplified, TEXT("lods")).Num() > 0);

		// The build plumbing of the rewritten LOD0 did not move.
		MeshGeometryTest::AssertLod0SettingsUnchanged(this, Before, Mesh, TEXT("after simplify"));
	}
	else
	{
		AddError(TEXT("simplify_mesh(targetTriangles=320) failed on the fixture sphere"));
	}

	MeshInspectFixture::CleanupTestMesh(Mesh);
	MeshInspectFixture::CleanupTestMesh(Reference);
	return true;
}

// mirror_mesh: mirroring across X reflects the bounds, keeps the triangle
// count and leaves the vertex color / UV streams byte-identical; an unknown
// axis is rejected without touching the mesh.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMeshGeometryMirrorTest,
	"UE.MCP.Mesh.Geometry.Mirror",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMeshGeometryMirrorTest::RunTest(const FString& Parameters)
{
	UStaticMesh* Mesh = MeshInspectFixture::CreateTestMesh(TEXT("MeshGeoMirrorCube"), /*bPaintVertexColors*/ true);
	TestNotNull(TEXT("fixture mesh created"), Mesh);
	if (!Mesh)
	{
		return true;
	}

	// The engine cube is symmetric, so a mirrored bounds check against it
	// proves nothing. Shift the geometry +30 on X and +20 on Y first: bounds
	// become [-20, 80] and [-30, 70], and a mirrored mesh must read
	// [-80, -20] and [-70, 30] on the respective axis.
	TestTrue(TEXT("fixture offset applied"), MeshInspectFixture::OffsetMeshPositions(Mesh, FVector3f(30.0f, 20.0f, 0.0f)));
	const int32 TrisBefore = MeshGeometryTest::RenderTriangles(Mesh);
	TestTrue(TEXT("offset fixture has triangles"), TrisBefore > 0);

	UStaticMesh* Reference = DuplicateObject(Mesh, Mesh->GetOutermost(), TEXT("MeshGeoMirrorRef"));
	TestNotNull(TEXT("pristine reference duplicate created"), Reference);

	FMCPHandlerRegistry Registry;
	FAssetHandlers::RegisterHandlers(Registry);

	const MeshInspectFixture::FLod0Snapshot Before = MeshInspectFixture::SnapshotLod0(Mesh);
	TestTrue(TEXT("baseline snapshot valid"), Before.bValid);
	FBox BoundsBefore;
	TestTrue(TEXT("baseline bounds readable"), MeshGeometryTest::GetBounds(this, Registry, Mesh, BoundsBefore));

	// Unknown axis: rejected, mesh untouched.
	TSharedPtr<FJsonObject> Request = MeshGeometryTest::MakeMeshRequest(Mesh->GetPathName());
	Request->SetStringField(TEXT("axis"), TEXT("q"));
	const TSharedPtr<FJsonObject> BadAxis = MaterialTestActions::RunAction(this, Registry, TEXT("mirror_mesh"), Request);
	TestTrue(TEXT("an unknown axis is rejected"), BadAxis && !MaterialTestActions::SuccessFlag(BadAxis));
	MeshGeometryTest::AssertLod0SettingsUnchanged(this, Before, Mesh, TEXT("after rejected axis"));
	MeshInspectFixture::AssertAttributesEqual(this, Registry, Mesh, Reference, TEXT("after rejected axis"));

	// Mirror across X.
	Request = MeshGeometryTest::MakeMeshRequest(Mesh->GetPathName());
	Request->SetStringField(TEXT("axis"), TEXT("x"));
	const TSharedPtr<FJsonObject> Mirrored = MaterialTestActions::RunAction(this, Registry, TEXT("mirror_mesh"), Request);
	FBox BoundsAfter;
	if (Mirrored && MaterialTestActions::SuccessFlag(Mirrored))
	{
		TestTrue(TEXT("post-mirror bounds readable"), MeshGeometryTest::GetBounds(this, Registry, Mesh, BoundsAfter));
		TestTrue(TEXT("the X bounds are reflected (min)"),
			FMath::IsNearlyEqual(BoundsAfter.Min.X, -BoundsBefore.Max.X, 1e-2));
		TestTrue(TEXT("the X bounds are reflected (max)"),
			FMath::IsNearlyEqual(BoundsAfter.Max.X, -BoundsBefore.Min.X, 1e-2));
		TestTrue(TEXT("the Y bounds did not move"),
			FMath::IsNearlyEqual(BoundsAfter.Min.Y, BoundsBefore.Min.Y, 1e-2) &&
			FMath::IsNearlyEqual(BoundsAfter.Max.Y, BoundsBefore.Max.Y, 1e-2));
		TestTrue(TEXT("the Z bounds did not move"),
			FMath::IsNearlyEqual(BoundsAfter.Min.Z, BoundsBefore.Min.Z, 1e-2) &&
			FMath::IsNearlyEqual(BoundsAfter.Max.Z, BoundsBefore.Max.Z, 1e-2));
		TestEqual(TEXT("the triangle count did not change"),
			MeshGeometryTest::RenderTriangles(Mesh), TrisBefore);

		// Vertex colors and UVs travel untouched: the mirror never writes to
		// the instance attribute streams.
		MeshInspectFixture::AssertAttributesEqual(this, Registry, Mesh, Reference, TEXT("after X mirror"));
		MeshGeometryTest::AssertLod0SettingsUnchanged(this, Before, Mesh, TEXT("after X mirror"));
		TestTrue(TEXT("the response carries the re-read LOD table"),
			MaterialTestActions::ArrayField(Mirrored, TEXT("lods")).Num() > 0);
		const TSharedPtr<FJsonObject>* MirrorVc = nullptr;
		TestTrue(TEXT("the response reports the mesh's vertex colors"),
			Mirrored->TryGetObjectField(TEXT("vertexColors"), MirrorVc) && MirrorVc != nullptr &&
			MirrorVc->Get()->GetBoolField(TEXT("hasVertexColors")));
	}
	else
	{
		AddError(TEXT("mirror_mesh(axis=x) failed on the offset fixture cube"));
	}

	// Mirror across Y as well: the reflection follows the requested axis
	// (BoundsAfter is the post-X-mirror, pre-Y-mirror reference), the other
	// axis keeps the first mirror's reflection, and the attribute streams are
	// still byte-identical after both mirrors.
	Request = MeshGeometryTest::MakeMeshRequest(Mesh->GetPathName());
	Request->SetStringField(TEXT("axis"), TEXT("y"));
	const TSharedPtr<FJsonObject> MirroredY = MaterialTestActions::RunAction(this, Registry, TEXT("mirror_mesh"), Request);
	if (MirroredY && MaterialTestActions::SuccessFlag(MirroredY))
	{
		FBox BoundsY;
		TestTrue(TEXT("post-Y-mirror bounds readable"), MeshGeometryTest::GetBounds(this, Registry, Mesh, BoundsY));
		TestTrue(TEXT("the Y bounds are reflected"),
			FMath::IsNearlyEqual(BoundsY.Min.Y, -BoundsAfter.Max.Y, 1e-2) &&
			FMath::IsNearlyEqual(BoundsY.Max.Y, -BoundsAfter.Min.Y, 1e-2));
		TestTrue(TEXT("the X bounds keep the first mirror's reflection"),
			FMath::IsNearlyEqual(BoundsY.Min.X, BoundsAfter.Min.X, 1e-2) &&
			FMath::IsNearlyEqual(BoundsY.Max.X, BoundsAfter.Max.X, 1e-2));
		TestEqual(TEXT("the triangle count survived the second mirror"),
			MeshGeometryTest::RenderTriangles(Mesh), TrisBefore);
		MeshInspectFixture::AssertAttributesEqual(this, Registry, Mesh, Reference, TEXT("after Y mirror"));
	}
	else
	{
		AddError(TEXT("mirror_mesh(axis=y) failed on the offset fixture cube"));
	}

	MeshInspectFixture::CleanupTestMesh(Mesh);
	MeshInspectFixture::CleanupTestMesh(Reference);
	return true;
}

// fill_mesh_holes: a watertight cube passes through unchanged (hole-free
// input is a reported no-op, not a rebuild), and a cube with an opened face
// comes back closed with its original triangle count.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMeshGeometryFillHolesTest,
	"UE.MCP.Mesh.Geometry.FillHoles",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMeshGeometryFillHolesTest::RunTest(const FString& Parameters)
{
	UStaticMesh* Mesh = MeshInspectFixture::CreateTestMesh(TEXT("MeshGeoFillHolesCube"), /*bPaintVertexColors*/ true);
	TestNotNull(TEXT("fixture mesh created"), Mesh);
	if (!Mesh)
	{
		return true;
	}
	UStaticMesh* Reference = DuplicateObject(Mesh, Mesh->GetOutermost(), TEXT("MeshGeoFillHolesRef"));
	TestNotNull(TEXT("pristine reference duplicate created"), Reference);

	FMCPHandlerRegistry Registry;
	FAssetHandlers::RegisterHandlers(Registry);

	const MeshInspectFixture::FLod0Snapshot Before = MeshInspectFixture::SnapshotLod0(Mesh);
	TestTrue(TEXT("baseline snapshot valid"), Before.bValid);
	const int32 TrisBefore = MeshGeometryTest::RenderTriangles(Mesh);
	TestTrue(TEXT("baseline has triangles"), TrisBefore > 0);

	// Hole-free input: the fill is a no-op and the mesh must be byte-identical.
	TSharedPtr<FJsonObject> Request = MeshGeometryTest::MakeMeshRequest(Mesh->GetPathName());
	const TSharedPtr<FJsonObject> NoHoles = MaterialTestActions::RunAction(this, Registry, TEXT("fill_mesh_holes"), Request);
	if (NoHoles && MaterialTestActions::SuccessFlag(NoHoles))
	{
		TestEqual(TEXT("a hole-free mesh reports zero filled holes"),
			MaterialTestActions::NumberField(NoHoles, TEXT("holesFilled")), 0);
		TestEqual(TEXT("a hole-free fill leaves the triangle count alone"),
			MeshGeometryTest::RenderTriangles(Mesh), TrisBefore);
		MeshInspectFixture::AssertAttributesEqual(this, Registry, Mesh, Reference, TEXT("after hole-free fill"));
		MeshGeometryTest::AssertLod0SettingsUnchanged(this, Before, Mesh, TEXT("after hole-free fill"));
	}
	else
	{
		AddError(TEXT("fill_mesh_holes failed on the hole-free fixture cube"));
	}

	// Open one face, then close it again: one hole filled, the triangle count
	// restored. The patch geometry carries default (unpainted) colors by
	// nature of hole filling, so the byte-equality check is only for the
	// no-op case above.
	TestTrue(TEXT("a polygon was deleted to open the mesh"),
		MeshInspectFixture::DeleteFirstPolygon(Mesh));
	const int32 HoledTris = MeshGeometryTest::RenderTriangles(Mesh);
	TestTrue(TEXT("the opened mesh lost triangles"), HoledTris > 0 && HoledTris < TrisBefore);

	Request = MeshGeometryTest::MakeMeshRequest(Mesh->GetPathName());
	const TSharedPtr<FJsonObject> Filled = MaterialTestActions::RunAction(this, Registry, TEXT("fill_mesh_holes"), Request);
	if (Filled && MaterialTestActions::SuccessFlag(Filled))
	{
		TestEqual(TEXT("the opened mesh reports exactly one filled hole"),
			MaterialTestActions::NumberField(Filled, TEXT("holesFilled")), 1);
		TestEqual(TEXT("the fill restores the original triangle count"),
			MeshGeometryTest::RenderTriangles(Mesh), TrisBefore);
		TestTrue(TEXT("the response reports the vertex color summary"),
			Filled->HasField(TEXT("vertexColors")));
		TestTrue(TEXT("the response carries the re-read LOD table"),
			MaterialTestActions::ArrayField(Filled, TEXT("lods")).Num() > 0);
	}
	else
	{
		AddError(TEXT("fill_mesh_holes failed on the opened fixture cube"));
	}

	MeshInspectFixture::CleanupTestMesh(Mesh);
	MeshInspectFixture::CleanupTestMesh(Reference);
	return true;
}

#endif
