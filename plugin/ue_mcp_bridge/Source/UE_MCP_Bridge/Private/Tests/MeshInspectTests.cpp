// Coverage for the static mesh inspection actions: get_mesh_lods,
// get_mesh_uvs, get_vertex_data, analyze_mesh_quality, compare_meshes.
//
// Every test drives the shipped handlers through the registry, against a
// fixture cube duplicated into an in-memory /Game/__UEMCPTest/ package, so
// each expected value is read from the same mesh the handler reads and no
// project content is touched. Nothing under /Game/__UEMCPTest/ is saved to
// disk.

#if WITH_DEV_AUTOMATION_TESTS

#include "Handlers/AssetHandlers.h"
#include "HandlerRegistry.h"
#include "HandlerUtils.h"
#include "MeshTestFixture.h"
#include "Misc/AutomationTest.h"
#include "Engine/StaticMesh.h"
#include "StaticMeshResources.h"

namespace
{
	TSharedPtr<FJsonObject> MakeMeshRequest(const FString& AssetPath)
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("assetPath"), AssetPath);
		return Request;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMeshInspectLodsTest,
	"UE.MCP.Mesh.Inspect.Lods",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMeshInspectLodsTest::RunTest(const FString& Parameters)
{
	const FString Name = TEXT("MeshInspectLodsCube");
	UStaticMesh* Mesh = MeshInspectFixture::CreateTestMesh(Name, /*bPaintVertexColors*/ false);
	TestNotNull(TEXT("fixture mesh created"), Mesh);
	if (!Mesh)
	{
		return true;
	}

	FMCPHandlerRegistry Registry;
	FAssetHandlers::RegisterHandlers(Registry);

	const TSharedPtr<FJsonObject> Response = MaterialTestActions::RunAction(
		this, Registry, TEXT("get_mesh_lods"), MakeMeshRequest(Mesh->GetPathName()));
	if (!Response)
	{
		MeshInspectFixture::CleanupTestMesh(Mesh);
		return true;
	}
	TestTrue(TEXT("get_mesh_lods succeeds"), MaterialTestActions::SuccessFlag(Response));
	TestEqual(TEXT("lodCount matches GetNumLODs"),
		MaterialTestActions::NumberField(Response, TEXT("lodCount")), Mesh->GetNumLODs());

	FStaticMeshRenderData* RenderData = Mesh->GetRenderData();
	TestNotNull(TEXT("fixture mesh has render data"), RenderData);
	if (RenderData && RenderData->LODResources.Num() > 0)
	{
		const TArray<TSharedPtr<FJsonValue>> Lods = MaterialTestActions::ArrayField(Response, TEXT("lods"));
		TestEqual(TEXT("one response entry per LOD resource"), Lods.Num(), RenderData->LODResources.Num());
		if (Lods.Num() > 0 && Lods[0].IsValid() && Lods[0]->Type == EJson::Object)
		{
			const TSharedPtr<FJsonObject> Lod0 = Lods[0]->AsObject();
			const FStaticMeshLODResources& LodResource = RenderData->LODResources[0];

			double ReportedTriangles = -1;
			TestTrue(TEXT("triangles field present"), Lod0->TryGetNumberField(TEXT("triangles"), ReportedTriangles));
			TestEqual(TEXT("LOD0 triangle count matches GetNumTriangles"),
				static_cast<int32>(ReportedTriangles), LodResource.GetNumTriangles());

			double ReportedVertices = -1;
			TestTrue(TEXT("vertices field present"), Lod0->TryGetNumberField(TEXT("vertices"), ReportedVertices));
			TestEqual(TEXT("LOD0 vertex count matches GetNumVertices"),
				static_cast<int32>(ReportedVertices), LodResource.GetNumVertices());

			double ReportedSections = -1;
			TestTrue(TEXT("sections field present"), Lod0->TryGetNumberField(TEXT("sections"), ReportedSections));
			TestEqual(TEXT("LOD0 section count matches Sections.Num()"),
				static_cast<int32>(ReportedSections), LodResource.Sections.Num());

			double ReportedScreenSize = -1;
			TestTrue(TEXT("screenSize field present"), Lod0->TryGetNumberField(TEXT("screenSize"), ReportedScreenSize));
			TestTrue(TEXT("screenSize is not negative"), ReportedScreenSize >= 0.0);
		}
	}

	MeshInspectFixture::CleanupTestMesh(Mesh);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMeshInspectUvsTest,
	"UE.MCP.Mesh.Inspect.Uvs",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMeshInspectUvsTest::RunTest(const FString& Parameters)
{
	const FString Name = TEXT("MeshInspectUvsCube");
	UStaticMesh* Mesh = MeshInspectFixture::CreateTestMesh(Name, /*bPaintVertexColors*/ false);
	TestNotNull(TEXT("fixture mesh created"), Mesh);
	if (!Mesh)
	{
		return true;
	}

	FMCPHandlerRegistry Registry;
	FAssetHandlers::RegisterHandlers(Registry);

	const TSharedPtr<FJsonObject> Response = MaterialTestActions::RunAction(
		this, Registry, TEXT("get_mesh_uvs"), MakeMeshRequest(Mesh->GetPathName()));
	if (!Response)
	{
		MeshInspectFixture::CleanupTestMesh(Mesh);
		return true;
	}
	TestTrue(TEXT("get_mesh_uvs succeeds"), MaterialTestActions::SuccessFlag(Response));

	int32 ExpectedChannels = 0;
	if (Mesh->GetRenderData() && Mesh->GetRenderData()->LODResources.Num() > 0)
	{
		ExpectedChannels = Mesh->GetRenderData()->LODResources[0].GetNumTexCoords();
	}
	TestEqual(TEXT("uvChannels matches GetNumTexCoords"),
		MaterialTestActions::NumberField(Response, TEXT("uvChannels")), ExpectedChannels);
	TestTrue(TEXT("cube has at least one UV channel"), ExpectedChannels >= 1);

	const TArray<TSharedPtr<FJsonValue>> Channels = MaterialTestActions::ArrayField(Response, TEXT("channels"));
	TestEqual(TEXT("one response entry per UV channel"), Channels.Num(), ExpectedChannels);
	if (Channels.Num() > 0 && Channels[0].IsValid() && Channels[0]->Type == EJson::Object)
	{
		const TSharedPtr<FJsonObject> Channel0 = Channels[0]->AsObject();
		TestTrue(TEXT("islands field present"), Channel0->HasField(TEXT("islands")));
		TestTrue(TEXT("cube channel 0 has at least one UV island"),
			Channel0->GetNumberField(TEXT("islands")) >= 1.0);
		TestTrue(TEXT("seams field present"), Channel0->HasField(TEXT("seams")));

		const TSharedPtr<FJsonObject>* Bounds = nullptr;
		TestTrue(TEXT("bounds object present"), Channel0->TryGetObjectField(TEXT("bounds"), Bounds) && Bounds != nullptr);
		if (Bounds)
		{
			TestTrue(TEXT("bounds min array present"), (*Bounds)->HasField(TEXT("min")));
			TestTrue(TEXT("bounds max array present"), (*Bounds)->HasField(TEXT("max")));
		}
	}

	MeshInspectFixture::CleanupTestMesh(Mesh);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMeshInspectVertexDataTest,
	"UE.MCP.Mesh.Inspect.VertexData",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMeshInspectVertexDataTest::RunTest(const FString& Parameters)
{
	const FString Name = TEXT("MeshInspectVertsCube");
	UStaticMesh* Mesh = MeshInspectFixture::CreateTestMesh(Name, /*bPaintVertexColors*/ false);
	TestNotNull(TEXT("fixture mesh created"), Mesh);
	if (!Mesh)
	{
		return true;
	}

	FMCPHandlerRegistry Registry;
	FAssetHandlers::RegisterHandlers(Registry);

	int32 TotalVertices = 0;
	FVector3f Vertex0Position = FVector3f::ZeroVector;
	FVector3f Vertex2Position = FVector3f::ZeroVector;
	if (Mesh->GetRenderData() && Mesh->GetRenderData()->LODResources.Num() > 0)
	{
		const FStaticMeshLODResources& LodResource = Mesh->GetRenderData()->LODResources[0];
		TotalVertices = LodResource.GetNumVertices();
		TestTrue(TEXT("fixture cube has vertices to paginate"), TotalVertices >= 4);
		Vertex0Position = LodResource.VertexBuffers.PositionVertexBuffer.VertexPosition(0);
		Vertex2Position = LodResource.VertexBuffers.PositionVertexBuffer.VertexPosition(2);
	}

	// Page positions must match the render-data positions at the same index,
	// which is what guarantees the offset arithmetic reads the right vertices.
	auto CheckPageFirstVertex = [this](const TSharedPtr<FJsonObject>& Response, const FVector3f& Expected)
	{
		const TArray<TSharedPtr<FJsonValue>> Vertices = MaterialTestActions::ArrayField(Response, TEXT("vertices"));
		if (!TestTrue(TEXT("page has a vertex"), Vertices.Num() > 0 && Vertices[0].IsValid() && Vertices[0]->Type == EJson::Object))
		{
			return;
		}
		const TArray<TSharedPtr<FJsonValue>> Position = Vertices[0]->AsObject()->GetArrayField(TEXT("position"));
		TestEqual(TEXT("position has 3 components"), Position.Num(), 3);
		if (Position.Num() == 3)
		{
			TestTrue(TEXT("first vertex position matches render data"),
				FMath::IsNearlyEqual(Position[0]->AsNumber(), static_cast<double>(Expected.X), 1e-3) &&
				FMath::IsNearlyEqual(Position[1]->AsNumber(), static_cast<double>(Expected.Y), 1e-3) &&
				FMath::IsNearlyEqual(Position[2]->AsNumber(), static_cast<double>(Expected.Z), 1e-3));
		}
	};

	auto RunVertexData = [this, &Registry, &Mesh](int32 MaxResults, int32 Offset) -> TSharedPtr<FJsonObject>
	{
		TSharedPtr<FJsonObject> Request = MakeMeshRequest(Mesh->GetPathName());
		Request->SetNumberField(TEXT("maxResults"), MaxResults);
		Request->SetNumberField(TEXT("offset"), Offset);
		return MaterialTestActions::RunAction(this, Registry, TEXT("get_vertex_data"), Request);
	};

	const TSharedPtr<FJsonObject> Page0 = RunVertexData(2, 0);
	if (Page0)
	{
		TestTrue(TEXT("page 0 succeeds"), MaterialTestActions::SuccessFlag(Page0));
		TestEqual(TEXT("page 0 count is maxResults"), MaterialTestActions::NumberField(Page0, TEXT("count")), 2);
		TestEqual(TEXT("page 0 totalVertices matches render data"),
			MaterialTestActions::NumberField(Page0, TEXT("totalVertices")), TotalVertices);
		TestTrue(TEXT("page 0 has more pages"), Page0->GetBoolField(TEXT("hasMore")));
		CheckPageFirstVertex(Page0, Vertex0Position);
	}

	const TSharedPtr<FJsonObject> Page1 = RunVertexData(2, 2);
	if (Page1)
	{
		TestTrue(TEXT("page 1 succeeds"), MaterialTestActions::SuccessFlag(Page1));
		TestEqual(TEXT("page 1 count is maxResults"), MaterialTestActions::NumberField(Page1, TEXT("count")), 2);
		CheckPageFirstVertex(Page1, Vertex2Position);
	}

	const TSharedPtr<FJsonObject> LastPage = RunVertexData(2, TotalVertices - 2);
	if (LastPage)
	{
		TestEqual(TEXT("last page count fills the tail"),
			MaterialTestActions::NumberField(LastPage, TEXT("count")), 2);
		TestFalse(TEXT("last page has no more pages"), LastPage->GetBoolField(TEXT("hasMore")));
	}

	const TSharedPtr<FJsonObject> PastEnd = RunVertexData(2, TotalVertices);
	if (PastEnd)
	{
		TestEqual(TEXT("offset past the end returns no vertices"),
			MaterialTestActions::NumberField(PastEnd, TEXT("count")), 0);
		TestFalse(TEXT("offset past the end has no more pages"), PastEnd->GetBoolField(TEXT("hasMore")));
	}

	// An oversized maxResults is clamped down to what the LOD actually has.
	const TSharedPtr<FJsonObject> Oversized = RunVertexData(100000, 0);
	if (Oversized)
	{
		TestEqual(TEXT("oversized maxResults clamps to the vertex count"),
			MaterialTestActions::NumberField(Oversized, TEXT("count")), TotalVertices);
	}

	MeshInspectFixture::CleanupTestMesh(Mesh);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMeshInspectQualityTest,
	"UE.MCP.Mesh.Inspect.Quality",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMeshInspectQualityTest::RunTest(const FString& Parameters)
{
	const FString Name = TEXT("MeshInspectQualityCube");
	UStaticMesh* Mesh = MeshInspectFixture::CreateTestMesh(Name, /*bPaintVertexColors*/ false);
	TestNotNull(TEXT("fixture mesh created"), Mesh);
	if (!Mesh)
	{
		return true;
	}

	FMCPHandlerRegistry Registry;
	FAssetHandlers::RegisterHandlers(Registry);

	const TSharedPtr<FJsonObject> Response = MaterialTestActions::RunAction(
		this, Registry, TEXT("analyze_mesh_quality"), MakeMeshRequest(Mesh->GetPathName()));
	if (!Response)
	{
		MeshInspectFixture::CleanupTestMesh(Mesh);
		return true;
	}
	TestTrue(TEXT("analyze_mesh_quality succeeds"), MaterialTestActions::SuccessFlag(Response));

	const TSharedPtr<FJsonObject>* Metrics = nullptr;
	TestTrue(TEXT("metrics object present"),
		Response->TryGetObjectField(TEXT("metrics"), Metrics) && Metrics != nullptr);
	if (Metrics)
	{
		int32 ExpectedTriangles = 0;
		if (Mesh->GetRenderData() && Mesh->GetRenderData()->LODResources.Num() > 0)
		{
			ExpectedTriangles = Mesh->GetRenderData()->LODResources[0].GetNumTriangles();
		}
		TestEqual(TEXT("metrics triangle count matches render data"),
			static_cast<int32>((*Metrics)->GetNumberField(TEXT("triangles"))), ExpectedTriangles);
		// The engine cube is watertight and manifold: no degenerate or
		// orphaned elements, no holes.
		TestEqual(TEXT("cube has no degenerate triangles"),
			static_cast<int32>((*Metrics)->GetNumberField(TEXT("degenerateTriangles"))), 0);
		TestEqual(TEXT("cube has no non-manifold edges"),
			static_cast<int32>((*Metrics)->GetNumberField(TEXT("nonManifoldEdges"))), 0);
		TestEqual(TEXT("cube has no loose vertices"),
			static_cast<int32>((*Metrics)->GetNumberField(TEXT("looseVertices"))), 0);
		TestEqual(TEXT("cube has no open border edges"),
			static_cast<int32>((*Metrics)->GetNumberField(TEXT("openBorderEdges"))), 0);
		// The unpainted cube has no color stream; that is a reported fact, not
		// an error.
		TestFalse(TEXT("unpainted cube reports no vertex colors"),
			(*Metrics)->GetBoolField(TEXT("hasVertexColors")));
	}

	double OverallScore = -1;
	TestTrue(TEXT("overallScore present"), Response->TryGetNumberField(TEXT("overallScore"), OverallScore));
	TestTrue(TEXT("overall score is a usable number"), OverallScore >= 0.0);
	TestTrue(TEXT("issues array present"), Response->HasField(TEXT("issues")));

	MeshInspectFixture::CleanupTestMesh(Mesh);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMeshInspectCompareTest,
	"UE.MCP.Mesh.Inspect.Compare",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMeshInspectCompareTest::RunTest(const FString& Parameters)
{
	const FString Name = TEXT("MeshInspectCompareCube");
	UStaticMesh* Mesh = MeshInspectFixture::CreateTestMesh(Name, /*bPaintVertexColors*/ false);
	TestNotNull(TEXT("fixture mesh created"), Mesh);
	if (!Mesh)
	{
		return true;
	}

	FMCPHandlerRegistry Registry;
	FAssetHandlers::RegisterHandlers(Registry);

	// A mesh against itself: every metric delta is zero.
	TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
	Request->SetStringField(TEXT("assetPathA"), Mesh->GetPathName());
	Request->SetStringField(TEXT("assetPathB"), Mesh->GetPathName());
	const TSharedPtr<FJsonObject> SelfResponse = MaterialTestActions::RunAction(
		this, Registry, TEXT("compare_meshes"), Request);
	if (SelfResponse)
	{
		TestTrue(TEXT("self comparison succeeds"), MaterialTestActions::SuccessFlag(SelfResponse));
		TestTrue(TEXT("self comparison reports equal"), SelfResponse->GetBoolField(TEXT("equal")));
		const TSharedPtr<FJsonObject>* Delta = nullptr;
		TestTrue(TEXT("delta object present"),
			SelfResponse->TryGetObjectField(TEXT("delta"), Delta) && Delta != nullptr);
		if (Delta)
		{
			const TSharedPtr<FJsonObject>* TrianglesDelta = nullptr;
			TestTrue(TEXT("triangles delta present"),
				(*Delta)->TryGetObjectField(TEXT("triangles"), TrianglesDelta) && TrianglesDelta != nullptr);
			if (TrianglesDelta)
			{
				TestEqual(TEXT("self triangle delta is zero"),
					static_cast<int32>((*TrianglesDelta)->GetNumberField(TEXT("delta"))), 0);
			}
		}
	}

	// Against another base mesh: the triangle delta is the exact difference
	// between the two LOD0 triangle counts.
	UStaticMesh* Sphere = LoadAssetByPath<UStaticMesh>(TEXT("/Engine/BasicShapes/Sphere.Sphere"));
	TestNotNull(TEXT("engine sphere available"), Sphere);
	if (Sphere && Mesh->GetRenderData() && Mesh->GetRenderData()->LODResources.Num() > 0
		&& Sphere->GetRenderData() && Sphere->GetRenderData()->LODResources.Num() > 0)
	{
		const int32 CubeTriangles = Mesh->GetRenderData()->LODResources[0].GetNumTriangles();
		const int32 SphereTriangles = Sphere->GetRenderData()->LODResources[0].GetNumTriangles();

		TSharedPtr<FJsonObject> SphereRequest = MakeShared<FJsonObject>();
		SphereRequest->SetStringField(TEXT("assetPathA"), Mesh->GetPathName());
		SphereRequest->SetStringField(TEXT("assetPathB"), Sphere->GetPathName());
		const TSharedPtr<FJsonObject> SphereResponse = MaterialTestActions::RunAction(
			this, Registry, TEXT("compare_meshes"), SphereRequest);
		if (SphereResponse)
		{
			TestTrue(TEXT("sphere comparison succeeds"), MaterialTestActions::SuccessFlag(SphereResponse));
			TestFalse(TEXT("different meshes are not equal"), SphereResponse->GetBoolField(TEXT("equal")));
			const TSharedPtr<FJsonObject>* Delta = nullptr;
			TestTrue(TEXT("sphere delta object present"),
				SphereResponse->TryGetObjectField(TEXT("delta"), Delta) && Delta != nullptr);
			if (Delta)
			{
				const TSharedPtr<FJsonObject>* TrianglesDelta = nullptr;
				TestTrue(TEXT("sphere triangles delta present"),
					(*Delta)->TryGetObjectField(TEXT("triangles"), TrianglesDelta) && TrianglesDelta != nullptr);
				if (TrianglesDelta)
				{
					TestEqual(TEXT("triangle delta is b minus a"),
						static_cast<int32>((*TrianglesDelta)->GetNumberField(TEXT("delta"))),
						SphereTriangles - CubeTriangles);
				}
			}
		}
	}

	MeshInspectFixture::CleanupTestMesh(Mesh);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMeshInspectMissingAssetTest,
	"UE.MCP.Mesh.Inspect.MissingAsset",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMeshInspectMissingAssetTest::RunTest(const FString& Parameters)
{
	const FString MissingPath = TEXT("/Game/__UEMCPTest/MeshInspectMissingMesh");
	// Loading a path with no backing file may surface an engine log; keep the
	// test result on the handler's own verdict either way.
	AddExpectedError(*MissingPath, EAutomationExpectedErrorFlags::Contains, /*Occurrences*/ 0);

	FMCPHandlerRegistry Registry;
	FAssetHandlers::RegisterHandlers(Registry);

	const TSharedPtr<FJsonObject> LodsResponse = MaterialTestActions::RunAction(
		this, Registry, TEXT("get_mesh_lods"), MakeMeshRequest(MissingPath));
	if (LodsResponse)
	{
		TestFalse(TEXT("get_mesh_lods fails on a missing asset"), MaterialTestActions::SuccessFlag(LodsResponse));
		TestTrue(TEXT("get_mesh_lods reports an error"), !LodsResponse->GetStringField(TEXT("error")).IsEmpty());
	}

	const TSharedPtr<FJsonObject> VertexResponse = MaterialTestActions::RunAction(
		this, Registry, TEXT("get_vertex_data"), MakeMeshRequest(MissingPath));
	if (VertexResponse)
	{
		TestFalse(TEXT("get_vertex_data fails on a missing asset"), MaterialTestActions::SuccessFlag(VertexResponse));
	}

	TSharedPtr<FJsonObject> CompareRequest = MakeShared<FJsonObject>();
	CompareRequest->SetStringField(TEXT("assetPathA"), MissingPath);
	CompareRequest->SetStringField(TEXT("assetPathB"), MissingPath);
	const TSharedPtr<FJsonObject> CompareResponse = MaterialTestActions::RunAction(
		this, Registry, TEXT("compare_meshes"), CompareRequest);
	if (CompareResponse)
	{
		TestFalse(TEXT("compare_meshes fails on missing assets"), MaterialTestActions::SuccessFlag(CompareResponse));
	}

	return true;
}

#endif
