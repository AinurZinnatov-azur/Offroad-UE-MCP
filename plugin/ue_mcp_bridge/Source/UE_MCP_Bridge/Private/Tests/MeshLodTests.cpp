// Coverage for the static mesh LOD actions: auto_generate_lods,
// set_lod_screen_sizes, copy_lod and get_lod_section_slots.
//
// The invariant every write action is held to: a LOD the operation does not
// target keeps its exact geometry attributes. That is checked two ways -
// counts and settings on the built mesh (render vertex and triangle counts,
// render UV-channel count, the whole LOD0 FMeshBuildSettings struct via its
// own equality operator, NeverStream) and byte-exact vertex color / UV
// equality of the LOD0 mesh description through compare_meshes'
// compareAttributes mode. Simplification runs with UV-seam splits and
// collapses disabled, so the auto-generate fixture is a generated icosphere
// with one shared UV island and a collapse-friendly topology (see
// CreateTestMeshIcosphere for why neither a quad grid nor engine-authored
// shapes can descend a seam-preserving simplifier).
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
#include "StaticMeshResources.h"

namespace MeshLodTest
{
	// LOD0 counts, build settings and screen size must all read exactly as
	// they did before the operation. The snapshot struct itself and the
	// attribute comparison live in MeshTestFixture.h - both the LOD and the
	// geometry test files use them, and a unity blob must see one definition.
	inline void AssertLod0Unchanged(FAutomationTestBase* Test, const MeshInspectFixture::FLod0Snapshot& Before, const UStaticMesh* Mesh, const FString& Context)
	{
		const MeshInspectFixture::FLod0Snapshot After = MeshInspectFixture::SnapshotLod0(Mesh);
		Test->TestTrue(FString::Printf(TEXT("%s: LOD0 snapshot taken both times"), *Context),
			Before.bValid && After.bValid);
		if (!Before.bValid || !After.bValid)
		{
			return;
		}
		Test->TestEqual(FString::Printf(TEXT("%s: LOD0 render vertex count unchanged"), *Context),
			After.RenderVertices, Before.RenderVertices);
		Test->TestEqual(FString::Printf(TEXT("%s: LOD0 render triangle count unchanged"), *Context),
			After.RenderTriangles, Before.RenderTriangles);
		Test->TestEqual(FString::Printf(TEXT("%s: LOD0 render UV channel count unchanged"), *Context),
			After.RenderUvChannels, Before.RenderUvChannels);
		Test->TestFalse(FString::Printf(TEXT("%s: LOD0 build settings unchanged (every field)"), *Context),
			After.BuildSettings != Before.BuildSettings);
		Test->TestEqual(FString::Printf(TEXT("%s: NeverStream unchanged"), *Context),
			After.bNeverStream, Before.bNeverStream);
	}

	inline TSharedPtr<FJsonObject> MakePathRequest(const FString& AssetPath)
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("assetPath"), AssetPath);
		return Request;
	}

	// Triangle count of one LOD from a get_mesh_lods-style response body.
	inline int32 LodTriangles(FAutomationTestBase* Test, const TSharedPtr<FJsonObject>& Response, int32 LodIndex, const FString& Context)
	{
		const TArray<TSharedPtr<FJsonValue>> Lods = MaterialTestActions::ArrayField(Response, TEXT("lods"));
		if (!Test->TestTrue(FString::Printf(TEXT("%s: LOD %d present in readback"), *Context, LodIndex),
			Lods.IsValidIndex(LodIndex) && Lods[LodIndex]->Type == EJson::Object))
		{
			return -1;
		}
		double Triangles = -1;
		Test->TestTrue(FString::Printf(TEXT("%s: LOD %d triangle field present"), *Context, LodIndex),
			Lods[LodIndex]->AsObject()->TryGetNumberField(TEXT("triangles"), Triangles));
		return static_cast<int32>(Triangles);
	}

	inline int32 ResponseLodCount(const TSharedPtr<FJsonObject>& Response)
	{
		return MaterialTestActions::NumberField(Response, TEXT("lodCount"));
	}

	// The triangle count the handler reports for generated LOD <Index>,
	// straight from its response (pre-build, post-simplify).
	inline int32 GeneratedTrianglesAt(const TSharedPtr<FJsonObject>& Response, int32 Index)
	{
		const TArray<TSharedPtr<FJsonValue>> Counts = MaterialTestActions::ArrayField(Response, TEXT("generatedTriangles"));
		return Counts.IsValidIndex(Index) ? static_cast<int32>(Counts[Index]->AsNumber()) : -1;
	}
}

// auto_generate_lods: three LODs from the generated grid fixture, the
// untouched LOD0 byte-identical in attributes and counts, and the parameter
// validation rejecting every malformed request without touching the mesh.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMeshLodAutoGenerateTest,
	"UE.MCP.Mesh.Lod.AutoGenerate",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMeshLodAutoGenerateTest::RunTest(const FString& Parameters)
{
	UStaticMesh* Mesh = MeshInspectFixture::CreateTestMeshIcosphere(TEXT("MeshLodAutoGenIcosphere"), /*bPaintVertexColors*/ true);
	TestNotNull(TEXT("fixture icosphere created"), Mesh);
	if (!Mesh)
	{
		return true;
	}
	UStaticMesh* Reference = DuplicateObject(Mesh, Mesh->GetOutermost(), TEXT("MeshLodAutoGenRef"));
	TestNotNull(TEXT("pristine reference duplicate created"), Reference);

	FMCPHandlerRegistry Registry;
	FAssetHandlers::RegisterHandlers(Registry);

	const MeshInspectFixture::FLod0Snapshot Before = MeshInspectFixture::SnapshotLod0(Mesh);
	TestTrue(TEXT("baseline snapshot valid"), Before.bValid);

	// Validation failures, all before any mutation: too few LODs, too many,
	// and reduction arrays whose length does not match the requested LODs.
	TSharedPtr<FJsonObject> Request;

	Request = MeshLodTest::MakePathRequest(Mesh->GetPathName());
	Request->SetNumberField(TEXT("lodCount"), 1);
	const TSharedPtr<FJsonObject> TooFew = MaterialTestActions::RunAction(this, Registry, TEXT("auto_generate_lods"), Request);
	TestTrue(TEXT("lodCount below 2 is rejected"), TooFew && !MaterialTestActions::SuccessFlag(TooFew));

	Request = MeshLodTest::MakePathRequest(Mesh->GetPathName());
	Request->SetNumberField(TEXT("lodCount"), 9);
	const TSharedPtr<FJsonObject> TooMany = MaterialTestActions::RunAction(this, Registry, TEXT("auto_generate_lods"), Request);
	TestTrue(TEXT("lodCount above 8 is rejected"), TooMany && !MaterialTestActions::SuccessFlag(TooMany));

	Request = MeshLodTest::MakePathRequest(Mesh->GetPathName());
	Request->SetNumberField(TEXT("lodCount"), 3);
	Request->SetArrayField(TEXT("keepFractions"), { MakeShared<FJsonValueNumber>(0.5) });
	const TSharedPtr<FJsonObject> ShortArray = MaterialTestActions::RunAction(this, Registry, TEXT("auto_generate_lods"), Request);
	TestTrue(TEXT("reduction array shorter than lodCount-1 is rejected"),
		ShortArray && !MaterialTestActions::SuccessFlag(ShortArray));

	Request = MeshLodTest::MakePathRequest(Mesh->GetPathName());
	Request->SetNumberField(TEXT("lodCount"), 2);
	Request->SetArrayField(TEXT("keepFractions"), { MakeShared<FJsonValueNumber>(0.5), MakeShared<FJsonValueNumber>(0.25) });
	const TSharedPtr<FJsonObject> LongArray = MaterialTestActions::RunAction(this, Registry, TEXT("auto_generate_lods"), Request);
	TestTrue(TEXT("reduction array longer than lodCount-1 is rejected"),
		LongArray && !MaterialTestActions::SuccessFlag(LongArray));

	// None of the rejected calls may have touched the mesh.
	TestEqual(TEXT("rejected calls leave the LOD count alone"), Mesh->GetNumSourceModels(), 1);
	MeshLodTest::AssertLod0Unchanged(this, Before, Mesh, TEXT("after rejected calls"));

	// The real generation: 3 LODs total.
	Request = MeshLodTest::MakePathRequest(Mesh->GetPathName());
	Request->SetNumberField(TEXT("lodCount"), 3);
	const TSharedPtr<FJsonObject> Generated = MaterialTestActions::RunAction(this, Registry, TEXT("auto_generate_lods"), Request);
	if (Generated && MaterialTestActions::SuccessFlag(Generated))
	{
		TestEqual(TEXT("response reports three LODs"),
			MeshLodTest::ResponseLodCount(Generated), 3);
		TestEqual(TEXT("mesh owns three LODs after generation"), Mesh->GetNumSourceModels(), 3);

		const TSharedPtr<FJsonObject> Readback = MaterialTestActions::RunAction(
			this, Registry, TEXT("get_mesh_lods"), MeshLodTest::MakePathRequest(Mesh->GetPathName()));
		TestTrue(TEXT("get_mesh_lods succeeds after generation"), Readback && MaterialTestActions::SuccessFlag(Readback));
		const int32 Lod0Tris = Readback ? MeshLodTest::LodTriangles(this, Readback, 0, TEXT("readback")) : -1;
		const int32 Lod1Tris = Readback ? MeshLodTest::LodTriangles(this, Readback, 1, TEXT("readback")) : -1;
		const int32 Lod2Tris = Readback ? MeshLodTest::LodTriangles(this, Readback, 2, TEXT("readback")) : -1;
		AddInfo(FString::Printf(TEXT("auto_generate_lods readback: base=%d generated=[%d, %d] built LOD0=%d LOD1=%d LOD2=%d"),
			MaterialTestActions::NumberField(Generated, TEXT("baseTriangles")),
			MeshLodTest::GeneratedTrianglesAt(Generated, 0),
			MeshLodTest::GeneratedTrianglesAt(Generated, 1),
			Lod0Tris, Lod1Tris, Lod2Tris));
		TestTrue(TEXT("LOD1 has fewer triangles than LOD0"), Lod0Tris > Lod1Tris && Lod1Tris > 0);
		TestTrue(TEXT("LOD2 has fewer triangles than LOD1"), Lod1Tris > Lod2Tris && Lod2Tris > 0);

		// The untouched LOD0: counts, settings, stream presence, and the
		// byte-exact vertex color / UV comparison against the pristine
		// duplicate taken before the operation.
		MeshLodTest::AssertLod0Unchanged(this, Before, Mesh, TEXT("after generation"));
		MeshInspectFixture::AssertAttributesEqual(this, Registry, Mesh, Reference, TEXT("after generation"));
	}
	else
	{
		AddError(TEXT("auto_generate_lods(lodCount=3) failed on the fixture sphere"));
	}

	MeshInspectFixture::CleanupTestMesh(Mesh);
	MeshInspectFixture::CleanupTestMesh(Reference);
	return true;
}

// auto_generate_lods on a mesh that already has a LOD chain: the appended
// LODs continue it, so triangles and screen sizes keep descending past the
// last existing LOD instead of restarting from LOD0's budget.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMeshLodAutoGenerateExtendTest,
	"UE.MCP.Mesh.Lod.AutoGenerateExtend",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMeshLodAutoGenerateExtendTest::RunTest(const FString& Parameters)
{
	UStaticMesh* Mesh = MeshInspectFixture::CreateTestMeshIcosphere(TEXT("MeshLodExtendIcosphere"), /*bPaintVertexColors*/ true);
	TestNotNull(TEXT("fixture icosphere created"), Mesh);
	if (!Mesh)
	{
		return true;
	}

	FMCPHandlerRegistry Registry;
	FAssetHandlers::RegisterHandlers(Registry);

	TSharedPtr<FJsonObject> Request = MeshLodTest::MakePathRequest(Mesh->GetPathName());
	Request->SetNumberField(TEXT("lodCount"), 3);
	const TSharedPtr<FJsonObject> First = MaterialTestActions::RunAction(this, Registry, TEXT("auto_generate_lods"), Request);
	TestTrue(TEXT("the initial chain of three LODs is generated"), First && MaterialTestActions::SuccessFlag(First));

	Request = MeshLodTest::MakePathRequest(Mesh->GetPathName());
	Request->SetNumberField(TEXT("lodCount"), 4);
	const TSharedPtr<FJsonObject> Extended = MaterialTestActions::RunAction(this, Registry, TEXT("auto_generate_lods"), Request);
	TestTrue(TEXT("the chain is extended to four LODs"), Extended && MaterialTestActions::SuccessFlag(Extended));

	const TSharedPtr<FJsonObject> Readback = MaterialTestActions::RunAction(
		this, Registry, TEXT("get_mesh_lods"), MeshLodTest::MakePathRequest(Mesh->GetPathName()));
	const TArray<TSharedPtr<FJsonValue>> Lods = Readback ? MaterialTestActions::ArrayField(Readback, TEXT("lods")) : TArray<TSharedPtr<FJsonValue>>();
	if (TestEqual(TEXT("readback lists four LODs"), Lods.Num(), 4))
	{
		for (int32 LodIndex = 1; LodIndex < Lods.Num(); ++LodIndex)
		{
			const TSharedPtr<FJsonObject> Previous = Lods[LodIndex - 1]->AsObject();
			const TSharedPtr<FJsonObject> Current = Lods[LodIndex]->AsObject();
			TestTrue(FString::Printf(TEXT("LOD%d has fewer triangles than LOD%d"), LodIndex, LodIndex - 1),
				Current->GetNumberField(TEXT("triangles")) < Previous->GetNumberField(TEXT("triangles")));
			TestTrue(FString::Printf(TEXT("LOD%d switches in at a smaller screen size than LOD%d"), LodIndex, LodIndex - 1),
				Current->GetNumberField(TEXT("screenSize")) < Previous->GetNumberField(TEXT("screenSize")));
		}
	}

	MeshInspectFixture::CleanupTestMesh(Mesh);
	return true;
}

// auto_generate_lods on a mesh the seam-preserving simplifier cannot reduce
// (the fixture cube: every face is its own UV island) fails without writing,
// rather than appending LODs as heavy as the one before them.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMeshLodAutoGenerateFloorTest,
	"UE.MCP.Mesh.Lod.AutoGenerateFloor",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMeshLodAutoGenerateFloorTest::RunTest(const FString& Parameters)
{
	UStaticMesh* Mesh = MeshInspectFixture::CreateTestMesh(TEXT("MeshLodFloorCube"), /*bPaintVertexColors*/ true);
	TestNotNull(TEXT("fixture cube created"), Mesh);
	if (!Mesh)
	{
		return true;
	}

	FMCPHandlerRegistry Registry;
	FAssetHandlers::RegisterHandlers(Registry);

	const MeshInspectFixture::FLod0Snapshot Before = MeshInspectFixture::SnapshotLod0(Mesh);
	TSharedPtr<FJsonObject> Request = MeshLodTest::MakePathRequest(Mesh->GetPathName());
	Request->SetNumberField(TEXT("lodCount"), 2);
	const TSharedPtr<FJsonObject> Response = MaterialTestActions::RunAction(this, Registry, TEXT("auto_generate_lods"), Request);
	TestTrue(TEXT("a LOD the simplifier cannot make lighter is rejected"),
		Response && !MaterialTestActions::SuccessFlag(Response));
	TestEqual(TEXT("the rejected call leaves the LOD count alone"), Mesh->GetNumSourceModels(), 1);
	MeshLodTest::AssertLod0Unchanged(this, Before, Mesh, TEXT("after the floored call"));

	MeshInspectFixture::CleanupTestMesh(Mesh);
	return true;
}

// set_lod_screen_sizes: values round-trip through the source model and the
// render data; a wrong element count is rejected before the mesh changes.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMeshLodScreenSizesTest,
	"UE.MCP.Mesh.Lod.ScreenSizes",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMeshLodScreenSizesTest::RunTest(const FString& Parameters)
{
	UStaticMesh* Mesh = MeshInspectFixture::CreateTestMesh(TEXT("MeshLodScreenSizesCube"), /*bPaintVertexColors*/ true);
	TestNotNull(TEXT("fixture mesh created"), Mesh);
	if (!Mesh)
	{
		return true;
	}
	UStaticMesh* Reference = DuplicateObject(Mesh, Mesh->GetOutermost(), TEXT("MeshLodScreenSizesRef"));
	TestNotNull(TEXT("pristine reference duplicate created"), Reference);

	FMCPHandlerRegistry Registry;
	FAssetHandlers::RegisterHandlers(Registry);

	const MeshInspectFixture::FLod0Snapshot Before = MeshInspectFixture::SnapshotLod0(Mesh);
	TestTrue(TEXT("baseline snapshot valid"), Before.bValid);

	// Wrong count: one LOD, two values - rejected, mesh untouched.
	TSharedPtr<FJsonObject> Request = MeshLodTest::MakePathRequest(Mesh->GetPathName());
	Request->SetArrayField(TEXT("screenSizes"), { MakeShared<FJsonValueNumber>(1.0), MakeShared<FJsonValueNumber>(0.5) });
	const TSharedPtr<FJsonObject> WrongCount = MaterialTestActions::RunAction(this, Registry, TEXT("set_lod_screen_sizes"), Request);
	TestTrue(TEXT("a value count that does not match the LOD count is rejected"),
		WrongCount && !MaterialTestActions::SuccessFlag(WrongCount));
	TestEqual(TEXT("rejected screen sizes leave the LOD count alone"), Mesh->GetNumSourceModels(), 1);
	TestTrue(TEXT("rejected screen sizes leave the authored size alone"),
		FMath::IsNearlyEqual(Mesh->GetSourceModel(0).ScreenSize.Default, Before.ScreenSize, 1e-6));
	MeshLodTest::AssertLod0Unchanged(this, Before, Mesh, TEXT("after rejected screen sizes"));

	// One value for the single LOD: written to the source model and readable
	// back through get_mesh_lods.
	Request = MeshLodTest::MakePathRequest(Mesh->GetPathName());
	Request->SetArrayField(TEXT("screenSizes"), { MakeShared<FJsonValueNumber>(0.7) });
	const TSharedPtr<FJsonObject> Set = MaterialTestActions::RunAction(this, Registry, TEXT("set_lod_screen_sizes"), Request);
	if (Set && MaterialTestActions::SuccessFlag(Set))
	{
		TestTrue(TEXT("the authored screen size survives on the source model"),
			FMath::IsNearlyEqual(Mesh->GetSourceModel(0).ScreenSize.Default, 0.7f, 1e-6));

		const TSharedPtr<FJsonObject> Readback = MaterialTestActions::RunAction(
			this, Registry, TEXT("get_mesh_lods"), MeshLodTest::MakePathRequest(Mesh->GetPathName()));
		TestTrue(TEXT("get_mesh_lods succeeds after the screen size write"),
			Readback && MaterialTestActions::SuccessFlag(Readback));
		if (Readback && MaterialTestActions::SuccessFlag(Readback))
		{
			const TArray<TSharedPtr<FJsonValue>> Lods = MaterialTestActions::ArrayField(Readback, TEXT("lods"));
			double ReportedSize = -1.0;
			if (TestTrue(TEXT("readback carries LOD0"),
				Lods.Num() > 0 && Lods[0]->Type == EJson::Object))
			{
				TestTrue(TEXT("readback carries the screen size"),
					Lods[0]->AsObject()->TryGetNumberField(TEXT("screenSize"), ReportedSize));
				TestTrue(TEXT("readback shows the new screen size"),
					FMath::IsNearlyEqual(ReportedSize, 0.7, 1e-6));
			}
		}

		// Geometry attributes are not part of a screen size write.
		MeshLodTest::AssertLod0Unchanged(this, Before, Mesh, TEXT("after screen size write"));
		MeshInspectFixture::AssertAttributesEqual(this, Registry, Mesh, Reference, TEXT("after screen size write"));
	}
	else
	{
		AddError(TEXT("set_lod_screen_sizes failed on the fixture cube"));
	}

	MeshInspectFixture::CleanupTestMesh(Mesh);
	MeshInspectFixture::CleanupTestMesh(Reference);
	return true;
}

// copy_lod: LOD0 of a painted source lands as a new LOD on an unpainted
// target, while the target's own LOD0 stays byte-identical.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMeshLodCopyTest,
	"UE.MCP.Mesh.Lod.Copy",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMeshLodCopyTest::RunTest(const FString& Parameters)
{
	UStaticMesh* Source = MeshInspectFixture::CreateTestMesh(TEXT("MeshLodCopySource"), /*bPaintVertexColors*/ true);
	UStaticMesh* Target = MeshInspectFixture::CreateTestMesh(TEXT("MeshLodCopyTarget"), /*bPaintVertexColors*/ false);
	TestNotNull(TEXT("source fixture created"), Source);
	TestNotNull(TEXT("target fixture created"), Target);
	if (!Source || !Target)
	{
		MeshInspectFixture::CleanupTestMesh(Source);
		MeshInspectFixture::CleanupTestMesh(Target);
		return true;
	}
	UStaticMesh* Reference = DuplicateObject(Target, Target->GetOutermost(), TEXT("MeshLodCopyTargetRef"));
	TestNotNull(TEXT("pristine target reference created"), Reference);

	FMCPHandlerRegistry Registry;
	FAssetHandlers::RegisterHandlers(Registry);

	const MeshInspectFixture::FLod0Snapshot Before = MeshInspectFixture::SnapshotLod0(Target);
	TestTrue(TEXT("baseline snapshot valid"), Before.bValid);
	const int32 SourceLod0Tris = Source->GetRenderData() && Source->GetRenderData()->LODResources.Num() > 0
		? Source->GetRenderData()->LODResources[0].GetNumTriangles() : -1;
	TestTrue(TEXT("source LOD0 has triangles to copy"), SourceLod0Tris > 0);

	// Out-of-range source LOD: rejected, target untouched.
	TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
	Request->SetStringField(TEXT("sourcePath"), Source->GetPathName());
	Request->SetStringField(TEXT("targetPath"), Target->GetPathName());
	Request->SetNumberField(TEXT("lod"), 5);
	const TSharedPtr<FJsonObject> BadLod = MaterialTestActions::RunAction(this, Registry, TEXT("copy_lod"), Request);
	TestTrue(TEXT("an out-of-range source LOD is rejected"), BadLod && !MaterialTestActions::SuccessFlag(BadLod));
	TestEqual(TEXT("a rejected copy leaves the target LOD count alone"), Target->GetNumSourceModels(), 1);

	// The copy itself: appended after the target's existing LOD0.
	Request = MakeShared<FJsonObject>();
	Request->SetStringField(TEXT("sourcePath"), Source->GetPathName());
	Request->SetStringField(TEXT("targetPath"), Target->GetPathName());
	Request->SetNumberField(TEXT("lod"), 0);
	const TSharedPtr<FJsonObject> Copied = MaterialTestActions::RunAction(this, Registry, TEXT("copy_lod"), Request);
	if (Copied && MaterialTestActions::SuccessFlag(Copied))
	{
		TestEqual(TEXT("target owns two LODs after the copy"), Target->GetNumSourceModels(), 2);
		auto Self = MakeShared<FJsonObject>();
		Self->SetStringField(TEXT("sourcePath"), Target->GetPathName());
		Self->SetStringField(TEXT("targetPath"), Target->GetPathName());
		Self->SetNumberField(TEXT("targetLod"), 1);
		const auto Rejected = MaterialTestActions::RunAction(this, Registry, TEXT("copy_lod"), Self);
		TestTrue(TEXT("copy within one mesh is rejected"), Rejected && !MaterialTestActions::SuccessFlag(Rejected));
		Self->SetNumberField(TEXT("targetLod"), 0);
		const auto SameSlot = MaterialTestActions::RunAction(this, Registry, TEXT("copy_lod"), Self);
		TestTrue(TEXT("same slot is rejected"), SameSlot && !MaterialTestActions::SuccessFlag(SameSlot));

		const TSharedPtr<FJsonObject> Readback = MaterialTestActions::RunAction(
			this, Registry, TEXT("get_mesh_lods"), MeshLodTest::MakePathRequest(Target->GetPathName()));
		TestTrue(TEXT("get_mesh_lods succeeds on the target after the copy"),
			Readback && MaterialTestActions::SuccessFlag(Readback));
		if (Readback && MaterialTestActions::SuccessFlag(Readback))
		{
			const int32 CopiedTris = MeshLodTest::LodTriangles(this, Readback, 1, TEXT("target readback"));
			TestEqual(TEXT("the new LOD carries the source LOD0 triangle count"), CopiedTris, SourceLod0Tris);
		}

		// The copied LOD inherits the source LOD0 build settings.
		TestTrue(TEXT("the new LOD inherits the source build settings"),
			!(Target->GetSourceModel(1).BuildSettings != Source->GetSourceModel(0).BuildSettings));

		// The target's own LOD0 must not have moved.
		MeshLodTest::AssertLod0Unchanged(this, Before, Target, TEXT("after copy"));
		MeshInspectFixture::AssertAttributesEqual(this, Registry, Target, Reference, TEXT("after copy"));
	}
	else
	{
		AddError(TEXT("copy_lod failed between the fixture cubes"));
	}

	MeshInspectFixture::CleanupTestMesh(Source);
	MeshInspectFixture::CleanupTestMesh(Target);
	MeshInspectFixture::CleanupTestMesh(Reference);
	return true;
}

// get_lod_section_slots: every LOD lists its sections with material indices,
// and an unknown asset is an error, not an empty answer.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMeshLodSectionSlotsTest,
	"UE.MCP.Mesh.Lod.SectionSlots",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMeshLodSectionSlotsTest::RunTest(const FString& Parameters)
{
	UStaticMesh* Mesh = MeshInspectFixture::CreateTestMesh(TEXT("MeshLodSectionSlotsCube"), /*bPaintVertexColors*/ false);
	TestNotNull(TEXT("fixture mesh created"), Mesh);
	if (!Mesh)
	{
		return true;
	}

	FMCPHandlerRegistry Registry;
	FAssetHandlers::RegisterHandlers(Registry);

	const TSharedPtr<FJsonObject> Response = MaterialTestActions::RunAction(
		this, Registry, TEXT("get_lod_section_slots"), MeshLodTest::MakePathRequest(Mesh->GetPathName()));
	if (Response && MaterialTestActions::SuccessFlag(Response))
	{
		TestEqual(TEXT("the single-LOD cube reports one LOD"),
			MeshLodTest::ResponseLodCount(Response), 1);

		const TArray<TSharedPtr<FJsonValue>> Lods = MaterialTestActions::ArrayField(Response, TEXT("lods"));
		if (TestTrue(TEXT("readback carries the LOD entry"),
			Lods.Num() > 0 && Lods[0]->Type == EJson::Object))
		{
			const TArray<TSharedPtr<FJsonValue>> Sections =
				MaterialTestActions::ArrayField(Lods[0]->AsObject(), TEXT("sections"));
			TestEqual(TEXT("the cube LOD has one section"), Sections.Num(), 1);
			if (Sections.Num() > 0 && Sections[0]->Type == EJson::Object)
			{
				TestEqual(TEXT("the section points at material slot 0"),
					MaterialTestActions::NumberField(Sections[0]->AsObject(), TEXT("materialIndex")), 0);
			}
		}
	}
	else
	{
		AddError(TEXT("get_lod_section_slots failed on the fixture cube"));
	}

	const TSharedPtr<FJsonObject> Missing = MaterialTestActions::RunAction(
		this, Registry, TEXT("get_lod_section_slots"),
		MeshLodTest::MakePathRequest(TEXT("/Game/__UEMCPTest/MeshLodSectionSlotsMissing")));
	TestTrue(TEXT("a missing asset is an error"), Missing && !MaterialTestActions::SuccessFlag(Missing));

	MeshInspectFixture::CleanupTestMesh(Mesh);
	return true;
}

#endif
