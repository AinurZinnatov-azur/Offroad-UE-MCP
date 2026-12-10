// Coverage for get_mesh_vertex_colors and the attribute-level half of
// compare_meshes (compareAttributes=true): per-channel vertex color
// statistics and the byte-exact vertex color / UV comparison of two meshes.
//
// Every expected value is recomputed in the test from the fixture mesh's own
// description, so the handler is checked against the same bytes it reads, and
// the comparison cases use fixture meshes whose painted colors are known up
// front. Fixture meshes live in an in-memory /Game/__UEMCPTest/ package and
// are cleaned up without a save.

#if WITH_DEV_AUTOMATION_TESTS

#include "Handlers/AssetHandlers.h"
#include "HandlerRegistry.h"
#include "HandlerUtils.h"
#include "MeshTestFixture.h"
#include "Misc/AutomationTest.h"
#include "Engine/StaticMesh.h"
#include "MeshDescription.h"
#include "StaticMeshAttributes.h"

namespace
{
	TSharedPtr<FJsonObject> MakeVertexColorRequest(const FString& AssetPath)
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("assetPath"), AssetPath);
		return Request;
	}

	// The histogram covers [0,1] in 16 buckets: floor(value * 16), with 1.0
	// landing in the last bucket. Recomputed here so the histogram is checked
	// against an independent implementation, not the handler's own output.
	int32 VertexColorHistogramBucket(float Value)
	{
		return FMath::Clamp(FMath::FloorToInt32(Value * 16.0f), 0, 15);
	}

	// GetElementIDs is a bit-array view without indexing, so tests that need
	// a count or a second access pass collect the IDs once up front.
	TArray<FVertexInstanceID> CollectVertexInstanceIDs(const FMeshDescription& Description)
	{
		TArray<FVertexInstanceID> IDs;
		for (const FVertexInstanceID ID : Description.VertexInstances().GetElementIDs())
		{
			IDs.Add(ID);
		}
		return IDs;
	}
}

// Painted fixture: the reported stats (min/max/mean and every histogram
// bucket) must match a recomputation over the mesh description.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMeshVertexColorStatsTest,
	"UE.MCP.Mesh.VertexColor.Stats",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMeshVertexColorStatsTest::RunTest(const FString& Parameters)
{
	const FString Name = TEXT("MeshVertexColorStatsCube");
	UStaticMesh* Mesh = MeshInspectFixture::CreateTestMesh(Name, /*bPaintVertexColors*/ true);
	TestNotNull(TEXT("fixture mesh created"), Mesh);
	if (!Mesh)
	{
		return true;
	}

	FMCPHandlerRegistry Registry;
	FAssetHandlers::RegisterHandlers(Registry);

	const TSharedPtr<FJsonObject> Response = MaterialTestActions::RunAction(
		this, Registry, TEXT("get_mesh_vertex_colors"), MakeVertexColorRequest(Mesh->GetPathName()));
	if (!Response)
	{
		MeshInspectFixture::CleanupTestMesh(Mesh);
		return true;
	}
	TestTrue(TEXT("get_mesh_vertex_colors succeeds"), MaterialTestActions::SuccessFlag(Response));
	TestTrue(TEXT("painted mesh reports vertex colors"), Response->GetBoolField(TEXT("hasVertexColors")));

	FMeshDescription* Description = Mesh->GetMeshDescription(0);
	TestNotNull(TEXT("fixture mesh has a LOD0 description"), Description);
	if (!Description)
	{
		MeshInspectFixture::CleanupTestMesh(Mesh);
		return true;
	}
	FStaticMeshAttributes Attributes(*Description);
	TVertexInstanceAttributesConstRef<FVector4f> Colors = Attributes.GetVertexInstanceColors();
	const TArray<FVertexInstanceID> InstanceIDs = CollectVertexInstanceIDs(*Description);
	TestTrue(TEXT("color stream present on the fixture description"),
		Colors.IsValid() && Colors.GetNumElements() == InstanceIDs.Num() && InstanceIDs.Num() > 0);
	if (!Colors.IsValid() || InstanceIDs.Num() == 0)
	{
		MeshInspectFixture::CleanupTestMesh(Mesh);
		return true;
	}

	struct FExpectedChannel
	{
		float Min = FLT_MAX;
		float Max = -FLT_MAX;
		double Sum = 0.0;
		int32 Buckets[16] = {};
	};
	FExpectedChannel Expected[4];
	for (const FVertexInstanceID InstanceID : InstanceIDs)
	{
		const FVector4f Color = Colors[InstanceID];
		const float Components[4] = { Color.X, Color.Y, Color.Z, Color.W };
		for (int32 Channel = 0; Channel < 4; ++Channel)
		{
			FExpectedChannel& E = Expected[Channel];
			E.Min = FMath::Min(E.Min, Components[Channel]);
			E.Max = FMath::Max(E.Max, Components[Channel]);
			E.Sum += Components[Channel];
			++E.Buckets[VertexColorHistogramBucket(Components[Channel])];
		}
	}

	TestEqual(TEXT("vertexInstances matches the description"),
		MaterialTestActions::NumberField(Response, TEXT("vertexInstances")), InstanceIDs.Num());

	const TSharedPtr<FJsonObject>* Channels = nullptr;
	TestTrue(TEXT("channels object present"),
		Response->TryGetObjectField(TEXT("channels"), Channels) && Channels != nullptr);
	if (Channels)
	{
		const TCHAR* ChannelNames[4] = { TEXT("r"), TEXT("g"), TEXT("b"), TEXT("a") };
		for (int32 Channel = 0; Channel < 4; ++Channel)
		{
			const TSharedPtr<FJsonObject>* ChannelStats = nullptr;
			TestTrue(FString::Printf(TEXT("%s channel stats present"), ChannelNames[Channel]),
				(*Channels)->TryGetObjectField(ChannelNames[Channel], ChannelStats) && ChannelStats != nullptr);
			if (!ChannelStats)
			{
				continue;
			}

			TestTrue(FString::Printf(TEXT("%s min matches the description"), ChannelNames[Channel]),
				FMath::IsNearlyEqual((*ChannelStats)->GetNumberField(TEXT("min")),
					static_cast<double>(Expected[Channel].Min), 1e-6));
			TestTrue(FString::Printf(TEXT("%s max matches the description"), ChannelNames[Channel]),
				FMath::IsNearlyEqual((*ChannelStats)->GetNumberField(TEXT("max")),
					static_cast<double>(Expected[Channel].Max), 1e-6));
			TestTrue(FString::Printf(TEXT("%s mean matches the description"), ChannelNames[Channel]),
				FMath::IsNearlyEqual((*ChannelStats)->GetNumberField(TEXT("mean")),
					Expected[Channel].Sum / InstanceIDs.Num(), 1e-6));

			const TArray<TSharedPtr<FJsonValue>> Histogram = (*ChannelStats)->GetArrayField(TEXT("histogram"));
			TestEqual(FString::Printf(TEXT("%s histogram has 16 buckets"), ChannelNames[Channel]),
				Histogram.Num(), 16);
			for (int32 Bucket = 0; Bucket < FMath::Min(Histogram.Num(), 16); ++Bucket)
			{
				TestEqual(FString::Printf(TEXT("%s bucket %d matches the description"), ChannelNames[Channel], Bucket),
					static_cast<int32>(Histogram[Bucket]->AsNumber()), Expected[Channel].Buckets[Bucket]);
			}
		}

		// A non-empty histogram covers every colored instance: the counts of
		// one channel must add up to the reported instance total.
		const TSharedPtr<FJsonObject>* RedStats = nullptr;
		if ((*Channels)->TryGetObjectField(TEXT("r"), RedStats) && RedStats)
		{
			int32 HistogramTotal = 0;
			for (const TSharedPtr<FJsonValue>& Bucket : (*RedStats)->GetArrayField(TEXT("histogram")))
			{
				HistogramTotal += static_cast<int32>(Bucket->AsNumber());
			}
			TestEqual(TEXT("red histogram covers every instance"), HistogramTotal, InstanceIDs.Num());
		}
	}

	MeshInspectFixture::CleanupTestMesh(Mesh);
	return true;
}

// Unpainted fixture: no vertex colors is a reported fact (hasVertexColors
// false), not an error.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMeshVertexColorUnpaintedTest,
	"UE.MCP.Mesh.VertexColor.Unpainted",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMeshVertexColorUnpaintedTest::RunTest(const FString& Parameters)
{
	const FString Name = TEXT("MeshVertexColorUnpaintedCube");
	UStaticMesh* Mesh = MeshInspectFixture::CreateTestMesh(Name, /*bPaintVertexColors*/ false);
	TestNotNull(TEXT("fixture mesh created"), Mesh);
	if (!Mesh)
	{
		return true;
	}

	FMCPHandlerRegistry Registry;
	FAssetHandlers::RegisterHandlers(Registry);

	const TSharedPtr<FJsonObject> Response = MaterialTestActions::RunAction(
		this, Registry, TEXT("get_mesh_vertex_colors"), MakeVertexColorRequest(Mesh->GetPathName()));
	if (!Response)
	{
		MeshInspectFixture::CleanupTestMesh(Mesh);
		return true;
	}
	TestTrue(TEXT("get_mesh_vertex_colors succeeds"), MaterialTestActions::SuccessFlag(Response));
	TestFalse(TEXT("unpainted mesh reports no vertex colors"), Response->GetBoolField(TEXT("hasVertexColors")));
	TestEqual(TEXT("unpainted mesh reports no colored instances"),
		MaterialTestActions::NumberField(Response, TEXT("vertexInstances")), 0);

	MeshInspectFixture::CleanupTestMesh(Mesh);
	return true;
}

// Two independently painted fixtures carry identical bytes: the attribute
// comparison must report equal vertex colors, equal UVs and zero differences.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMeshVertexColorCompareEqualTest,
	"UE.MCP.Mesh.VertexColor.CompareEqual",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMeshVertexColorCompareEqualTest::RunTest(const FString& Parameters)
{
	const FString NameA = TEXT("MeshVertexColorCompareA");
	const FString NameB = TEXT("MeshVertexColorCompareB");
	UStaticMesh* MeshA = MeshInspectFixture::CreateTestMesh(NameA, /*bPaintVertexColors*/ true);
	UStaticMesh* MeshB = MeshInspectFixture::CreateTestMesh(NameB, /*bPaintVertexColors*/ true);
	TestNotNull(TEXT("fixture mesh A created"), MeshA);
	TestNotNull(TEXT("fixture mesh B created"), MeshB);
	if (!MeshA || !MeshB)
	{
		MeshInspectFixture::CleanupTestMesh(MeshA);
		MeshInspectFixture::CleanupTestMesh(MeshB);
		return true;
	}

	FMCPHandlerRegistry Registry;
	FAssetHandlers::RegisterHandlers(Registry);

	TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
	Request->SetStringField(TEXT("assetPathA"), MeshA->GetPathName());
	Request->SetStringField(TEXT("assetPathB"), MeshB->GetPathName());
	Request->SetBoolField(TEXT("compareAttributes"), true);
	const TSharedPtr<FJsonObject> Response = MaterialTestActions::RunAction(
		this, Registry, TEXT("compare_meshes"), Request);
	if (Response)
	{
		TestTrue(TEXT("attribute comparison succeeds"), MaterialTestActions::SuccessFlag(Response));
		TestTrue(TEXT("identical meshes report equal vertex colors"),
			Response->GetBoolField(TEXT("vertexColorsEqual")));
		TestTrue(TEXT("identical meshes report equal UVs"), Response->GetBoolField(TEXT("uvsEqual")));
		TestTrue(TEXT("identical meshes report equal overall"), Response->GetBoolField(TEXT("equal")));

		const TSharedPtr<FJsonObject>* Attributes = nullptr;
		TestTrue(TEXT("attributes object present"),
			Response->TryGetObjectField(TEXT("attributes"), Attributes) && Attributes != nullptr);
		if (Attributes)
		{
			const TSharedPtr<FJsonObject>* VertexColors = nullptr;
			TestTrue(TEXT("vertexColors section present"),
				(*Attributes)->TryGetObjectField(TEXT("vertexColors"), VertexColors) && VertexColors != nullptr);
			if (VertexColors)
			{
				TestEqual(TEXT("no vertex color differences"),
					static_cast<int32>((*VertexColors)->GetNumberField(TEXT("differences"))), 0);
			}
			const TSharedPtr<FJsonObject>* Uvs = nullptr;
			TestTrue(TEXT("uvs section present"),
				(*Attributes)->TryGetObjectField(TEXT("uvs"), Uvs) && Uvs != nullptr);
			if (Uvs)
			{
				TestEqual(TEXT("no UV differences"),
					static_cast<int32>((*Uvs)->GetNumberField(TEXT("elementDifferences"))), 0);
			}
		}
	}

	MeshInspectFixture::CleanupTestMesh(MeshA);
	MeshInspectFixture::CleanupTestMesh(MeshB);
	return true;
}

// A copy with exactly one edited vertex color: the comparison must report a
// vertex color mismatch with a single differing element and untouched UVs.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMeshVertexColorCompareEditedTest,
	"UE.MCP.Mesh.VertexColor.CompareEdited",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMeshVertexColorCompareEditedTest::RunTest(const FString& Parameters)
{
	const FString Name = TEXT("MeshVertexColorEditedCube");
	UStaticMesh* MeshA = MeshInspectFixture::CreateTestMesh(Name, /*bPaintVertexColors*/ true);
	TestNotNull(TEXT("fixture mesh created"), MeshA);
	if (!MeshA)
	{
		return true;
	}
	UStaticMesh* MeshCopy = DuplicateObject(MeshA, MeshA->GetOutermost(), TEXT("MeshVertexColorEditedCopy"));
	TestNotNull(TEXT("mesh copy created"), MeshCopy);
	if (!MeshCopy)
	{
		MeshInspectFixture::CleanupTestMesh(MeshA);
		return true;
	}

	// Rewrite one vertex instance color. The replacement never matches a
	// painted color (painted colors have G = 1 - R, and 0.25/0.5 breaks that),
	// so exactly one element differs afterwards.
	FMeshDescription* CopyDescription = MeshCopy->GetMeshDescription(0);
	TestNotNull(TEXT("copy has a LOD0 description"), CopyDescription);
	if (CopyDescription)
	{
		FStaticMeshAttributes CopyAttributes(*CopyDescription);
		TVertexInstanceAttributesRef<FVector4f> CopyColors = CopyAttributes.GetVertexInstanceColors();
		const TArray<FVertexInstanceID> InstanceIDs = CollectVertexInstanceIDs(*CopyDescription);
		TestTrue(TEXT("copy has colored instances to edit"),
			CopyColors.IsValid() && InstanceIDs.Num() >= 2);
		if (CopyColors.IsValid() && InstanceIDs.Num() >= 2)
		{
			const FVertexInstanceID Target = InstanceIDs[1];
			const FVector4f OldColor = CopyColors[Target];
			const FVector4f NewColor(0.5f, 0.25f, 0.5f, 1.0f);
			TestTrue(TEXT("replacement color differs from the painted one"), OldColor != NewColor);
			CopyColors[Target] = NewColor;
			MeshCopy->CommitMeshDescription(0);
		}
	}

	FMCPHandlerRegistry Registry;
	FAssetHandlers::RegisterHandlers(Registry);

	TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
	Request->SetStringField(TEXT("assetPathA"), MeshA->GetPathName());
	Request->SetStringField(TEXT("assetPathB"), MeshCopy->GetPathName());
	Request->SetBoolField(TEXT("compareAttributes"), true);
	const TSharedPtr<FJsonObject> Response = MaterialTestActions::RunAction(
		this, Registry, TEXT("compare_meshes"), Request);
	if (Response)
	{
		TestTrue(TEXT("attribute comparison succeeds"), MaterialTestActions::SuccessFlag(Response));
		TestFalse(TEXT("edited copy reports unequal vertex colors"),
			Response->GetBoolField(TEXT("vertexColorsEqual")));
		TestFalse(TEXT("edited copy reports unequal overall"), Response->GetBoolField(TEXT("equal")));
		TestTrue(TEXT("UVs are untouched by the color edit"), Response->GetBoolField(TEXT("uvsEqual")));

		const TSharedPtr<FJsonObject>* Attributes = nullptr;
		TestTrue(TEXT("attributes object present"),
			Response->TryGetObjectField(TEXT("attributes"), Attributes) && Attributes != nullptr);
		if (Attributes)
		{
			const TSharedPtr<FJsonObject>* VertexColors = nullptr;
			TestTrue(TEXT("vertexColors section present"),
				(*Attributes)->TryGetObjectField(TEXT("vertexColors"), VertexColors) && VertexColors != nullptr);
			if (VertexColors)
			{
				TestEqual(TEXT("exactly one edited color is reported"),
					static_cast<int32>((*VertexColors)->GetNumberField(TEXT("differences"))), 1);
				TestTrue(TEXT("vertex color comparison was element-wise"),
					(*VertexColors)->GetBoolField(TEXT("comparable")));
			}
		}
	}

	MeshInspectFixture::CleanupTestMesh(MeshA);
	return true;
}

// A painted mesh against an unpainted one. The engine cube's description
// carries an all-default (white) color attribute even when nothing was
// painted, so the two streams compare element-wise and every instance reads
// as different - the comparison must report unequal colors with that full
// count, while the UVs still compare equal.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMeshVertexColorComparePresenceMismatchTest,
	"UE.MCP.Mesh.VertexColor.ComparePresenceMismatch",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMeshVertexColorComparePresenceMismatchTest::RunTest(const FString& Parameters)
{
	const FString NamePainted = TEXT("MeshVertexColorMixedPainted");
	const FString NamePlain = TEXT("MeshVertexColorMixedPlain");
	UStaticMesh* Painted = MeshInspectFixture::CreateTestMesh(NamePainted, /*bPaintVertexColors*/ true);
	UStaticMesh* Plain = MeshInspectFixture::CreateTestMesh(NamePlain, /*bPaintVertexColors*/ false);
	TestNotNull(TEXT("painted fixture created"), Painted);
	TestNotNull(TEXT("unpainted fixture created"), Plain);
	if (!Painted || !Plain)
	{
		MeshInspectFixture::CleanupTestMesh(Painted);
		MeshInspectFixture::CleanupTestMesh(Plain);
		return true;
	}

	FMCPHandlerRegistry Registry;
	FAssetHandlers::RegisterHandlers(Registry);

	TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
	Request->SetStringField(TEXT("assetPathA"), Painted->GetPathName());
	Request->SetStringField(TEXT("assetPathB"), Plain->GetPathName());
	Request->SetBoolField(TEXT("compareAttributes"), true);
	const TSharedPtr<FJsonObject> Response = MaterialTestActions::RunAction(
		this, Registry, TEXT("compare_meshes"), Request);
	if (Response)
	{
		TestTrue(TEXT("attribute comparison succeeds"), MaterialTestActions::SuccessFlag(Response));
		TestFalse(TEXT("painted vs unpainted reports unequal vertex colors"),
			Response->GetBoolField(TEXT("vertexColorsEqual")));
		TestFalse(TEXT("painted vs unpainted reports unequal overall"), Response->GetBoolField(TEXT("equal")));
		TestTrue(TEXT("identical cube UVs still compare equal"), Response->GetBoolField(TEXT("uvsEqual")));

		const TSharedPtr<FJsonObject>* Attributes = nullptr;
		TestTrue(TEXT("attributes object present"),
			Response->TryGetObjectField(TEXT("attributes"), Attributes) && Attributes != nullptr);
		if (Attributes)
		{
			const TSharedPtr<FJsonObject>* VertexColors = nullptr;
			TestTrue(TEXT("vertexColors section present"),
				(*Attributes)->TryGetObjectField(TEXT("vertexColors"), VertexColors) && VertexColors != nullptr);
			if (VertexColors)
			{
				// Every painted color differs from the default white in the
				// blue component (0.5 vs 1.0), so the whole stream differs.
				const int32 Compared = static_cast<int32>((*Attributes)->GetNumberField(TEXT("vertexInstancesCompared")));
				TestTrue(TEXT("painted vs default stream compares element-wise"), Compared > 0);
				TestEqual(TEXT("painted vs default stream reports every instance as different"),
					static_cast<int32>((*VertexColors)->GetNumberField(TEXT("differences"))), Compared);
				TestTrue(TEXT("painted vs default stream is comparable"),
					(*VertexColors)->GetBoolField(TEXT("comparable")));
			}
		}
	}

	MeshInspectFixture::CleanupTestMesh(Painted);
	MeshInspectFixture::CleanupTestMesh(Plain);
	return true;
}

#endif
