// Coverage for the level spatial-query actions: nearest_actors, overlap_query,
// multi_line_trace, measure_distance, get_actors_in_volume and the
// get_actors_by_class tag/wildcard filters + pagination.
//
// Every one of these is a read-only query, so each test builds a fixture of
// cubes at hand-picked points, dispatches the action against a fresh registry
// and compares the response to what the fixture implies. The cubes carry the
// engine Cube mesh on purpose: traces and overlaps read the physics scene,
// and a mesh-less StaticMeshActor has no collision body to find there.
//
// The open map contributes geometry of its own, so assertions over hit lists
// and overlap sets filter down to the fixture's labels (or its unique
// "UEMCPSpatial" tag) before comparing: an unrelated actor sitting in the ray
// path must not decide pass or fail.
//
// Actors are spawned into the editor world and destroyed in every exit path;
// nothing touches disk.

#if WITH_DEV_AUTOMATION_TESTS

#include "Handlers/LevelHandlers.h"
#include "Handlers/VolumeHelpers_Internal.h"
#include "HandlerRegistry.h"
#include "HandlerUtils.h"
#include "MaterialTestFixture.h"
#include "Misc/AutomationTest.h"
#include "Editor.h"
#include "Engine/World.h"
#include "Engine/StaticMeshActor.h"
#include "Engine/BlockingVolume.h"
#include "Engine/StaticMesh.h"
#include "GameFramework/Actor.h"
#include "EngineUtils.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include <limits>

namespace LevelSpatialTest
{
	constexpr const TCHAR* FixtureTag = TEXT("UEMCPSpatial");

	inline UWorld* EditorWorld()
	{
		return GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
	}

	inline TSharedPtr<FJsonObject> MakeVec3(double X, double Y, double Z)
	{
		TSharedPtr<FJsonObject> Obj = MakeShared<FJsonObject>();
		Obj->SetNumberField(TEXT("x"), X);
		Obj->SetNumberField(TEXT("y"), Y);
		Obj->SetNumberField(TEXT("z"), Z);
		return Obj;
	}

	// Spawn a StaticMeshActor carrying the engine Cube (100 cm box) so traces
	// and overlaps see a real collision body, tagged for exact fixture
	// queries. Returns nullptr when the world or the mesh is unavailable.
	inline AStaticMeshActor* SpawnCube(UWorld* World, const FString& Label, const FVector& Location)
	{
		if (!World)
		{
			return nullptr;
		}
		UStaticMesh* Mesh = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
		if (!Mesh)
		{
			return nullptr;
		}
		AStaticMeshActor* Actor = World->SpawnActor<AStaticMeshActor>(
			AStaticMeshActor::StaticClass(), FTransform(FRotator::ZeroRotator, Location));
		if (!Actor)
		{
			return nullptr;
		}
		Actor->SetActorLabel(Label);
		Actor->GetStaticMeshComponent()->SetStaticMesh(Mesh);
		Actor->Tags.Add(FName(FixtureTag));
		return Actor;
	}

	// The five cubes along +X this file's tests query: A at 1000 units from
	// the origin through E at 5000, each a 100 cm body on the ray axis.
	// BaseZ lifts the row for the trace test: a ray running at pivot height
	// along y=z=0 grazes the open map's ground the whole way, and a sweep that
	// starts inside the ground never reaches the cubes.
	inline TArray<AStaticMeshActor*> SpawnCubeRow(UWorld* World, double BaseZ = 0.0)
	{
		TArray<AStaticMeshActor*> Cubes;
		const TCHAR* Suffixes[] = { TEXT("A"), TEXT("B"), TEXT("C"), TEXT("D"), TEXT("E") };
		for (int32 Index = 0; Index < 5; ++Index)
		{
			if (AStaticMeshActor* Cube = SpawnCube(World,
				FString::Printf(TEXT("PlaceSpaCube%s"), Suffixes[Index]),
				FVector(1000.0 * (Index + 1), 0.0, BaseZ)))
			{
				Cubes.Add(Cube);
			}
		}
		return Cubes;
	}

	// Destroy the spawned cubes and sweep any same-prefixed leftovers from an
	// earlier test that bailed out mid-way.
	inline void DestroyCubes(UWorld* World)
	{
		for (TActorIterator<AStaticMeshActor> It(World); It; ++It)
		{
			if (It->GetActorLabel().StartsWith(TEXT("PlaceSpaCube")))
			{
				It->Destroy();
			}
		}
	}

	// Labels of the actors[] entries a list action returned. Empty when the
	// response lacks the field, which a failing handler does.
	inline TArray<FString> EntryLabels(const TSharedPtr<FJsonObject>& Response, const TCHAR* Field)
	{
		TArray<FString> Out;
		const TArray<TSharedPtr<FJsonValue>>* Arr = nullptr;
		if (!Response.IsValid() || !Response->TryGetArrayField(Field, Arr) || !Arr)
		{
			return Out;
		}
		for (const TSharedPtr<FJsonValue>& Value : *Arr)
		{
			const TSharedPtr<FJsonObject> Entry =
				Value.IsValid() && Value->Type == EJson::Object ? Value->AsObject() : nullptr;
			FString Label;
			if (Entry.IsValid() && Entry->TryGetStringField(TEXT("label"), Label))
			{
				Out.Add(Label);
			}
		}
		return Out;
	}

	// The fixture's labels among a response's actor entries, in response order.
	inline TArray<FString> FixtureLabels(const TSharedPtr<FJsonObject>& Response)
	{
		TArray<FString> All = EntryLabels(Response, TEXT("actors"));
		TArray<FString> Ours;
		for (const FString& Label : All)
		{
			if (Label.StartsWith(TEXT("PlaceSpaCube")))
			{
				Ours.Add(Label);
			}
		}
		return Ours;
	}

	// Labels of the actors a trace hit, in response order. Trace hits expose
	// "actorLabel" (the EmitHitFields schema), unlike actor lists whose
	// entries use "label".
	inline TArray<FString> HitLabels(const TSharedPtr<FJsonObject>& Response)
	{
		TArray<FString> Ours;
		const TArray<TSharedPtr<FJsonValue>>* Arr = nullptr;
		if (!Response.IsValid() || !Response->TryGetArrayField(TEXT("hits"), Arr) || !Arr)
		{
			return Ours;
		}
		for (const TSharedPtr<FJsonValue>& Value : *Arr)
		{
			const TSharedPtr<FJsonObject> Entry =
				Value.IsValid() && Value->Type == EJson::Object ? Value->AsObject() : nullptr;
			FString Label;
			if (Entry.IsValid() && Entry->TryGetStringField(TEXT("actorLabel"), Label) &&
				Label.StartsWith(TEXT("PlaceSpaCube")))
			{
				Ours.Add(Label);
			}
		}
		return Ours;
	}

	// The "distance" number on the actors[] entry named Label; NaN when the
	// entry or the field is missing.
	inline double EntryDistance(const TSharedPtr<FJsonObject>& Response, const FString& Label)
	{
		const TArray<TSharedPtr<FJsonValue>>* Arr = nullptr;
		if (!Response.IsValid() || !Response->TryGetArrayField(TEXT("actors"), Arr) || !Arr)
		{
			return std::numeric_limits<double>::quiet_NaN();
		}
		for (const TSharedPtr<FJsonValue>& Value : *Arr)
		{
			const TSharedPtr<FJsonObject> Entry =
				Value.IsValid() && Value->Type == EJson::Object ? Value->AsObject() : nullptr;
			FString EntryLabel;
			double Distance = 0.0;
			if (Entry.IsValid() && Entry->TryGetStringField(TEXT("label"), EntryLabel) &&
				EntryLabel == Label && Entry->TryGetNumberField(TEXT("distance"), Distance))
			{
				return Distance;
			}
		}
		return std::numeric_limits<double>::quiet_NaN();
	}

	inline bool BoolField(const TSharedPtr<FJsonObject>& Response, const TCHAR* Field)
	{
		bool Value = false;
		return Response.IsValid() && Response->TryGetBoolField(Field, Value) && Value;
	}

	inline double DoubleField(const TSharedPtr<FJsonObject>& Response, const TCHAR* Field)
	{
		double Value = 0.0;
		return Response.IsValid() && Response->TryGetNumberField(Field, Value) ? Value : 0.0;
	}

	// The five fixture labels in distance order from the origin: A at 1000
	// units through E at 5000.
	inline const TCHAR* const* CubeSuffixes()
	{
		static const TCHAR* Suffixes[] = { TEXT("A"), TEXT("B"), TEXT("C"), TEXT("D"), TEXT("E") };
		return Suffixes;
	}
}

// nearest_actors: with the fixture tag narrowing the query to the cube row,
// the response is exactly the five cubes sorted by distance from the query
// point, each carrying its pivot distance; maxResults truncates the nearest
// end and reports hasMore; the radius cuts the row by pivot distance.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FLevelSpatialNearestTest,
	"UE.MCP.Level.Spatial.Nearest",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FLevelSpatialNearestTest::RunTest(const FString& Parameters)
{
	UWorld* World = LevelSpatialTest::EditorWorld();
	TestNotNull(TEXT("editor world available"), World);
	if (!World)
	{
		return true;
	}

	FMCPHandlerRegistry Registry;
	FLevelHandlers::RegisterHandlers(Registry);

	const TArray<AStaticMeshActor*> Cubes = LevelSpatialTest::SpawnCubeRow(World);
	if (Cubes.Num() != 5)
	{
		AddError(FString::Printf(TEXT("fixture: spawned %d of 5 cubes"), Cubes.Num()));
		LevelSpatialTest::DestroyCubes(World);
		return true;
	}

	auto Nearest = [this, &Registry](const TSharedPtr<FJsonObject>& Extra)
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetObjectField(TEXT("location"), LevelSpatialTest::MakeVec3(0, 0, 0));
		Request->SetNumberField(TEXT("radius"), 20000.0);
		Request->SetStringField(TEXT("tag"), TEXT("UEMCPSpatial"));
		for (const TPair<FString, TSharedPtr<FJsonValue>>& Pair : Extra->Values)
		{
			Request->SetField(Pair.Key, Pair.Value);
		}
		return MaterialTestActions::RunAction(this, Registry, TEXT("nearest_actors"), Request);
	};

	// A missing location is rejected, not silently treated as the origin.
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetNumberField(TEXT("radius"), 20000.0);
		const TSharedPtr<FJsonObject> Resp =
			MaterialTestActions::RunAction(this, Registry, TEXT("nearest_actors"), Request);
		TestTrue(TEXT("a request without a location is an error"),
			Resp.IsValid() && !MaterialTestActions::SuccessFlag(Resp));
	}

	// The full row, ordered by distance: A first (1000 units) through E
	// (5000), each entry carrying that distance.
	const TSharedPtr<FJsonObject> Full = Nearest(MakeShared<FJsonObject>());
	if (Full.IsValid() && MaterialTestActions::SuccessFlag(Full))
	{
		const TArray<FString> Ours = LevelSpatialTest::FixtureLabels(Full);
		TestEqual(TEXT("all five fixture cubes came back"), Ours.Num(), 5);
		for (int32 Index = 0; Index < 5; ++Index)
		{
			const FString Expected =
				FString::Printf(TEXT("PlaceSpaCube%s"), LevelSpatialTest::CubeSuffixes()[Index]);
			if (Ours.Num() == 5)
			{
				TestEqual(FString::Printf(TEXT("rank %d is the cube %d00 units out"), Index + 1, (Index + 1)),
					Ours[Index], Expected);
			}
			TestTrue(FString::Printf(TEXT("%s reports its pivot distance %d00"), *Expected, Index + 1),
				FMath::IsNearlyEqual(LevelSpatialTest::EntryDistance(Full, Expected),
					1000.0 * (Index + 1), 1e-3));
		}
		TestEqual(TEXT("total counts the tag matches"), MaterialTestActions::NumberField(Full, TEXT("total")), 5);
		TestFalse(TEXT("the full row leaves nothing behind"),
			LevelSpatialTest::BoolField(Full, TEXT("hasMore")));
	}
	else
	{
		AddError(TEXT("nearest_actors failed on the fixture row"));
	}

	// maxResults=2 keeps the two nearest cubes and reports the rest.
	{
		TSharedPtr<FJsonObject> Extra = MakeShared<FJsonObject>();
		Extra->SetNumberField(TEXT("maxResults"), 2);
		const TSharedPtr<FJsonObject> Resp = Nearest(Extra);
		if (Resp.IsValid() && MaterialTestActions::SuccessFlag(Resp))
		{
			const TArray<FString> Ours = LevelSpatialTest::FixtureLabels(Resp);
			TestEqual(TEXT("maxResults=2 returns two fixture cubes"), Ours.Num(), 2);
			if (Ours.Num() == 2)
			{
				TestEqual(TEXT("the first kept cube is the nearest"), Ours[0], TEXT("PlaceSpaCubeA"));
				TestEqual(TEXT("the second kept cube is the second nearest"), Ours[1], TEXT("PlaceSpaCubeB"));
			}
			TestEqual(TEXT("total still counts all matches"),
				MaterialTestActions::NumberField(Resp, TEXT("total")), 5);
			TestTrue(TEXT("truncating to maxResults=2 reports hasMore"),
				LevelSpatialTest::BoolField(Resp, TEXT("hasMore")));
		}
		else
		{
			AddError(TEXT("nearest_actors maxResults=2 failed"));
		}
	}

	// A tight radius cuts the row to the two cubes inside it.
	{
		TSharedPtr<FJsonObject> Extra = MakeShared<FJsonObject>();
		Extra->SetNumberField(TEXT("radius"), 2500.0);
		const TSharedPtr<FJsonObject> Resp = Nearest(Extra);
		if (Resp.IsValid() && MaterialTestActions::SuccessFlag(Resp))
		{
			const TArray<FString> Ours = LevelSpatialTest::FixtureLabels(Resp);
			TestEqual(TEXT("radius 2500 keeps exactly A and B"), Ours.Num(), 2);
			if (Ours.Num() == 2)
			{
				TestEqual(TEXT("the radius keeps A first"), Ours[0], TEXT("PlaceSpaCubeA"));
				TestEqual(TEXT("the radius keeps B second"), Ours[1], TEXT("PlaceSpaCubeB"));
			}
			TestEqual(TEXT("total counts only the radius matches"),
				MaterialTestActions::NumberField(Resp, TEXT("total")), 2);
			TestFalse(TEXT("a complete result reports no hasMore"),
				LevelSpatialTest::BoolField(Resp, TEXT("hasMore")));
		}
		else
		{
			AddError(TEXT("nearest_actors radius=2500 failed"));
		}
	}

	// classFilter resolves like get_actors_by_class: the cubes are
	// StaticMeshActors, so the class keeps them and the tag keeps the rest of
	// the map out.
	{
		TSharedPtr<FJsonObject> Extra = MakeShared<FJsonObject>();
		Extra->SetStringField(TEXT("classFilter"), TEXT("StaticMeshActor"));
		const TSharedPtr<FJsonObject> Resp = Nearest(Extra);
		if (Resp.IsValid() && MaterialTestActions::SuccessFlag(Resp))
		{
			TestEqual(TEXT("classFilter keeps all five tagged cubes"),
				LevelSpatialTest::FixtureLabels(Resp).Num(), 5);
		}
		else
		{
			AddError(TEXT("nearest_actors with classFilter failed"));
		}
	}

	LevelSpatialTest::DestroyCubes(World);
	return true;
}

// overlap_query: a shape catches exactly the fixture cubes its extents reach
// and none it does not, sphere/box/capsule agree on that, and every shape
// validation miss is an error rather than a silent query at a default shape.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FLevelSpatialOverlapTest,
	"UE.MCP.Level.Spatial.Overlap",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FLevelSpatialOverlapTest::RunTest(const FString& Parameters)
{
	UWorld* World = LevelSpatialTest::EditorWorld();
	TestNotNull(TEXT("editor world available"), World);
	if (!World)
	{
		return true;
	}

	FMCPHandlerRegistry Registry;
	FLevelHandlers::RegisterHandlers(Registry);

	const TArray<AStaticMeshActor*> Cubes = LevelSpatialTest::SpawnCubeRow(World);
	if (Cubes.Num() != 5)
	{
		AddError(FString::Printf(TEXT("fixture: spawned %d of 5 cubes"), Cubes.Num()));
		LevelSpatialTest::DestroyCubes(World);
		return true;
	}

	auto Overlap = [this, &Registry](TSharedPtr<FJsonObject> Location, const FString& Shape,
		TSharedPtr<FJsonObject> Extra)
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetObjectField(TEXT("location"), Location);
		Request->SetStringField(TEXT("shape"), Shape);
		for (const TPair<FString, TSharedPtr<FJsonValue>>& Pair : Extra->Values)
		{
			Request->SetField(Pair.Key, Pair.Value);
		}
		return MaterialTestActions::RunAction(this, Registry, TEXT("overlap_query"), Request);
	};

	auto CheckExactly = [this](const TSharedPtr<FJsonObject>& Resp, const FString& What,
		const TArray<FString>& Expected)
	{
		if (!Resp.IsValid() || !MaterialTestActions::SuccessFlag(Resp))
		{
			AddError(FString::Printf(TEXT("overlap_query %s failed"), *What));
			return;
		}
		const TArray<FString> Ours = LevelSpatialTest::FixtureLabels(Resp);
		TestEqual(FString::Printf(TEXT("%s: the fixture cubes caught"), *What), Ours, Expected);
	};

	// A tight sphere on A catches A and nothing else of the row.
	{
		TSharedPtr<FJsonObject> Extra = MakeShared<FJsonObject>();
		Extra->SetNumberField(TEXT("radius"), 60.0);
		const TSharedPtr<FJsonObject> Resp =
			Overlap(LevelSpatialTest::MakeVec3(1000, 0, 0), TEXT("sphere"), Extra);
		CheckExactly(Resp, TEXT("sphere on A"), { TEXT("PlaceSpaCubeA") });
		if (Resp.IsValid() && MaterialTestActions::SuccessFlag(Resp))
		{
			// The hit component names the cube's mesh component, so a caller
			// can go straight from the overlap to the component to edit.
			const TArray<TSharedPtr<FJsonValue>>* Arr = nullptr;
			TArray<FString> Components;
			if (Resp->TryGetArrayField(TEXT("actors"), Arr) && Arr)
			{
				for (const TSharedPtr<FJsonValue>& Value : *Arr)
				{
					const TSharedPtr<FJsonObject> Entry =
						Value.IsValid() && Value->Type == EJson::Object ? Value->AsObject() : nullptr;
					FString Component;
					if (Entry.IsValid() && Entry->TryGetStringField(TEXT("component"), Component) &&
						!Component.IsEmpty())
					{
						Components.Add(Component);
					}
				}
			}
			TestTrue(TEXT("entries name the overlapped component"), Components.Num() >= 1);
		}
	}

	// A sphere raised above the cube bodies catches none of the row.
	{
		TSharedPtr<FJsonObject> Extra = MakeShared<FJsonObject>();
		Extra->SetNumberField(TEXT("radius"), 60.0);
		CheckExactly(Overlap(LevelSpatialTest::MakeVec3(1500, 0, 300), TEXT("sphere"), Extra),
			TEXT("sphere above the cubes"), {});
	}

	// A box over A catches A only.
	{
		TSharedPtr<FJsonObject> Extra = MakeShared<FJsonObject>();
		Extra->SetObjectField(TEXT("extent"), LevelSpatialTest::MakeVec3(50, 50, 400));
		CheckExactly(Overlap(LevelSpatialTest::MakeVec3(1000, 0, 300), TEXT("box"), Extra),
			TEXT("box over A"), { TEXT("PlaceSpaCubeA") });
	}

	// A box parked between A and B catches none of the row.
	{
		TSharedPtr<FJsonObject> Extra = MakeShared<FJsonObject>();
		Extra->SetObjectField(TEXT("extent"), LevelSpatialTest::MakeVec3(50, 50, 400));
		CheckExactly(Overlap(LevelSpatialTest::MakeVec3(1600, 0, 0), TEXT("box"), Extra),
			TEXT("box between the cubes"), {});
	}

	// A capsule over A catches A only.
	{
		TSharedPtr<FJsonObject> Extra = MakeShared<FJsonObject>();
		Extra->SetNumberField(TEXT("radius"), 60.0);
		Extra->SetNumberField(TEXT("halfHeight"), 400.0);
		CheckExactly(Overlap(LevelSpatialTest::MakeVec3(1000, 0, 300), TEXT("capsule"), Extra),
			TEXT("capsule over A"), { TEXT("PlaceSpaCubeA") });
	}

	// Validation: every half-specified shape is an error.
	auto CheckError = [this](const TSharedPtr<FJsonObject>& Resp, const TCHAR* What)
	{
		TestTrue(What, Resp.IsValid() && !MaterialTestActions::SuccessFlag(Resp));
	};
	{
		TSharedPtr<FJsonObject> Extra = MakeShared<FJsonObject>();
		Extra->SetNumberField(TEXT("radius"), 60.0);
		CheckError(Overlap(LevelSpatialTest::MakeVec3(1000, 0, 0), TEXT("cylinder"), Extra),
			TEXT("an unknown shape is an error"));
	}
	{
		CheckError(Overlap(LevelSpatialTest::MakeVec3(1000, 0, 0), TEXT("sphere"), MakeShared<FJsonObject>()),
			TEXT("a sphere without a radius is an error"));
	}
	{
		CheckError(Overlap(LevelSpatialTest::MakeVec3(1000, 0, 0), TEXT("box"), MakeShared<FJsonObject>()),
			TEXT("a box without an extent is an error"));
	}
	{
		TSharedPtr<FJsonObject> Extra = MakeShared<FJsonObject>();
		Extra->SetNumberField(TEXT("radius"), 60.0);
		CheckError(Overlap(LevelSpatialTest::MakeVec3(1000, 0, 0), TEXT("capsule"), Extra),
			TEXT("a capsule without a halfHeight is an error"));
	}
	{
		CheckError(Overlap(nullptr, TEXT("sphere"), MakeShared<FJsonObject>()),
			TEXT("a request without a location is an error"));
	}

	LevelSpatialTest::DestroyCubes(World);
	return true;
}

// multi_line_trace: a ray through two cubes reports both of them, in ray
// order, with each hit's distance; maxResults truncates and reports hasMore;
// the direction+distance form lands on the same hits as an explicit end.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FLevelSpatialMultiTraceTest,
	"UE.MCP.Level.Spatial.MultiTrace",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FLevelSpatialMultiTraceTest::RunTest(const FString& Parameters)
{
	UWorld* World = LevelSpatialTest::EditorWorld();
	TestNotNull(TEXT("editor world available"), World);
	if (!World)
	{
		return true;
	}

	FMCPHandlerRegistry Registry;
	FLevelHandlers::RegisterHandlers(Registry);

	// The row is lifted to z=300: the trace rays run at pivot height through
	// the cube centers, clear of whatever ground the open map has at z=0.
	const TArray<AStaticMeshActor*> Cubes = LevelSpatialTest::SpawnCubeRow(World, 300.0);
	if (Cubes.Num() != 5)
	{
		AddError(FString::Printf(TEXT("fixture: spawned %d of 5 cubes"), Cubes.Num()));
		LevelSpatialTest::DestroyCubes(World);
		return true;
	}

	auto Trace = [this, &Registry](const TSharedPtr<FJsonObject>& Extra)
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetObjectField(TEXT("start"), LevelSpatialTest::MakeVec3(0, 0, 300));
		Request->SetObjectField(TEXT("end"), LevelSpatialTest::MakeVec3(2500, 0, 300));
		for (const TPair<FString, TSharedPtr<FJsonValue>>& Pair : Extra->Values)
		{
			Request->SetField(Pair.Key, Pair.Value);
		}
		return MaterialTestActions::RunAction(this, Registry, TEXT("multi_line_trace"), Request);
	};

	// The full ray: the fixture cubes on it are exactly A then B, and A's hit
	// is nearer than B's. Hits from the open map may interleave, so only the
	// fixture's subsequence is asserted.
	{
		const TSharedPtr<FJsonObject> Resp = Trace(MakeShared<FJsonObject>());
		if (Resp.IsValid() && MaterialTestActions::SuccessFlag(Resp))
		{
			const TArray<FString> Ours = LevelSpatialTest::HitLabels(Resp);
			TestEqual(TEXT("the ray through A and B hits exactly those two"), Ours.Num(), 2);
			if (Ours.Num() == 2)
			{
				TestEqual(TEXT("the first fixture hit is A"), Ours[0], TEXT("PlaceSpaCubeA"));
				TestEqual(TEXT("the second fixture hit is B"), Ours[1], TEXT("PlaceSpaCubeB"));
				// The distances sit on the hit entries themselves.
				const TArray<TSharedPtr<FJsonValue>>* Hits = nullptr;
				TArray<double> FixtureHitDistances;
				if (Resp->TryGetArrayField(TEXT("hits"), Hits) && Hits)
				{
					for (const TSharedPtr<FJsonValue>& Value : *Hits)
					{
						const TSharedPtr<FJsonObject> Entry =
							Value.IsValid() && Value->Type == EJson::Object ? Value->AsObject() : nullptr;
						FString Label;
						double Distance = 0.0;
						if (Entry.IsValid() && Entry->TryGetStringField(TEXT("actorLabel"), Label) &&
							Label.StartsWith(TEXT("PlaceSpaCube")) &&
							Entry->TryGetNumberField(TEXT("distance"), Distance))
						{
							FixtureHitDistances.Add(Distance);
						}
					}
				}
				TestEqual(TEXT("both fixture hits carry a distance"), FixtureHitDistances.Num(), 2);
				if (FixtureHitDistances.Num() == 2)
				{
					TestTrue(TEXT("A's hit is nearer than B's"),
						FixtureHitDistances[0] < FixtureHitDistances[1]);
				}
			}
			TestTrue(TEXT("count covers every hit along the ray"),
				MaterialTestActions::NumberField(Resp, TEXT("count")) >= 2);
			TestEqual(TEXT("total equals count on an untruncated trace"),
				MaterialTestActions::NumberField(Resp, TEXT("total")),
				MaterialTestActions::NumberField(Resp, TEXT("count")));
		}
		else
		{
			AddError(TEXT("multi_line_trace failed on the fixture row"));
		}
	}

	// maxResults=1 keeps the first hit along the ray and reports hasMore.
	{
		TSharedPtr<FJsonObject> Extra = MakeShared<FJsonObject>();
		Extra->SetNumberField(TEXT("maxResults"), 1);
		const TSharedPtr<FJsonObject> Resp = Trace(Extra);
		if (Resp.IsValid() && MaterialTestActions::SuccessFlag(Resp))
		{
			const TArray<TSharedPtr<FJsonValue>>* Hits = nullptr;
			TestTrue(TEXT("maxResults=1 returns one hit"),
				Resp->TryGetArrayField(TEXT("hits"), Hits) && Hits && Hits->Num() == 1);
			TestTrue(TEXT("total still counts every hit, fixture cubes included"),
				MaterialTestActions::NumberField(Resp, TEXT("total")) >= 2);
			TestTrue(TEXT("truncation reports hasMore"),
				LevelSpatialTest::BoolField(Resp, TEXT("hasMore")));
		}
		else
		{
			AddError(TEXT("multi_line_trace maxResults=1 failed"));
		}
	}

	// The direction+distance form is the same ray as the explicit end.
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetObjectField(TEXT("start"), LevelSpatialTest::MakeVec3(0, 0, 300));
		Request->SetObjectField(TEXT("direction"), LevelSpatialTest::MakeVec3(1, 0, 0));
		Request->SetNumberField(TEXT("distance"), 2500.0);
		const TSharedPtr<FJsonObject> Resp =
			MaterialTestActions::RunAction(this, Registry, TEXT("multi_line_trace"), Request);
		const TArray<FString> Ours = LevelSpatialTest::HitLabels(Resp);
		TestEqual(TEXT("the direction form hits the same two cubes"), Ours.Num(), 2);
	}

	// An unresolvable channel is an error, like line_trace.
	{
		TSharedPtr<FJsonObject> Extra = MakeShared<FJsonObject>();
		Extra->SetStringField(TEXT("channel"), TEXT("NoSuchChannel"));
		const TSharedPtr<FJsonObject> Resp = Trace(Extra);
		TestTrue(TEXT("an unknown channel is an error"),
			Resp.IsValid() && !MaterialTestActions::SuccessFlag(Resp));
	}

	LevelSpatialTest::DestroyCubes(World);
	return true;
}

// measure_distance: point-to-point matches the test's own arithmetic (both
// the euclidean distance and its horizontal/vertical splits), an actor label
// endpoint resolves to that actor's pivot, and a label that matches nothing
// is an error rather than a distance from the origin.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FLevelSpatialDistanceTest,
	"UE.MCP.Level.Spatial.Distance",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FLevelSpatialDistanceTest::RunTest(const FString& Parameters)
{
	UWorld* World = LevelSpatialTest::EditorWorld();
	TestNotNull(TEXT("editor world available"), World);
	if (!World)
	{
		return true;
	}

	FMCPHandlerRegistry Registry;
	FLevelHandlers::RegisterHandlers(Registry);

	const TArray<AStaticMeshActor*> Cubes = LevelSpatialTest::SpawnCubeRow(World);
	if (Cubes.Num() != 5)
	{
		AddError(FString::Printf(TEXT("fixture: spawned %d of 5 cubes"), Cubes.Num()));
		LevelSpatialTest::DestroyCubes(World);
		return true;
	}

	// Point to point with clean numbers: (0,0,0) -> (300,400,1200) is 1300
	// overall, 500 along the ground and 1200 of it climb.
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetField(TEXT("a"), MakeShared<FJsonValueObject>(LevelSpatialTest::MakeVec3(0, 0, 0)));
		Request->SetField(TEXT("b"), MakeShared<FJsonValueObject>(LevelSpatialTest::MakeVec3(300, 400, 1200)));
		const TSharedPtr<FJsonObject> Resp =
			MaterialTestActions::RunAction(this, Registry, TEXT("measure_distance"), Request);
		if (Resp.IsValid() && MaterialTestActions::SuccessFlag(Resp))
		{
			TestTrue(TEXT("the euclidean distance matches the arithmetic"),
				FMath::IsNearlyEqual(LevelSpatialTest::DoubleField(Resp, TEXT("distance")), 1300.0, 1e-4));
			TestTrue(TEXT("the horizontal distance matches"),
				FMath::IsNearlyEqual(LevelSpatialTest::DoubleField(Resp, TEXT("horizontalDistance")), 500.0, 1e-4));
			TestTrue(TEXT("the height difference matches"),
				FMath::IsNearlyEqual(LevelSpatialTest::DoubleField(Resp, TEXT("heightDifference")), 1200.0, 1e-4));
		}
		else
		{
			AddError(TEXT("measure_distance failed between two points"));
		}
	}

	// An actor endpoint resolves to its pivot: A sits at (1000,0,0), so the
	// distance to (2000,0,0) is exactly 1000.
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("a"), TEXT("PlaceSpaCubeA"));
		Request->SetField(TEXT("b"), MakeShared<FJsonValueObject>(LevelSpatialTest::MakeVec3(2000, 0, 0)));
		const TSharedPtr<FJsonObject> Resp =
			MaterialTestActions::RunAction(this, Registry, TEXT("measure_distance"), Request);
		if (Resp.IsValid() && MaterialTestActions::SuccessFlag(Resp))
		{
			TestTrue(TEXT("an actor endpoint resolves to its pivot"),
				FMath::IsNearlyEqual(LevelSpatialTest::DoubleField(Resp, TEXT("distance")), 1000.0, 1e-4));
		}
		else
		{
			AddError(TEXT("measure_distance failed between an actor and a point"));
		}
	}

	// Validation.
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("a"), TEXT("PlaceSpaGhost"));
		Request->SetField(TEXT("b"), MakeShared<FJsonValueObject>(LevelSpatialTest::MakeVec3(1, 2, 3)));
		const TSharedPtr<FJsonObject> Resp =
			MaterialTestActions::RunAction(this, Registry, TEXT("measure_distance"), Request);
		TestTrue(TEXT("an unknown label endpoint is an error"),
			Resp.IsValid() && !MaterialTestActions::SuccessFlag(Resp));
	}
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetNumberField(TEXT("a"), 5.0);
		Request->SetField(TEXT("b"), MakeShared<FJsonValueObject>(LevelSpatialTest::MakeVec3(1, 2, 3)));
		const TSharedPtr<FJsonObject> Resp =
			MaterialTestActions::RunAction(this, Registry, TEXT("measure_distance"), Request);
		TestTrue(TEXT("an endpoint that is neither label nor vector is an error"),
			Resp.IsValid() && !MaterialTestActions::SuccessFlag(Resp));
	}

	LevelSpatialTest::DestroyCubes(World);
	return true;
}

// get_actors_in_volume: a box or a volume actor lists exactly the fixture
// cubes its bounds reach, the volume actor itself never lists, and a request
// naming no region (or an unknown volume) is an error.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FLevelSpatialVolumeTest,
	"UE.MCP.Level.Spatial.Volume",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FLevelSpatialVolumeTest::RunTest(const FString& Parameters)
{
	UWorld* World = LevelSpatialTest::EditorWorld();
	TestNotNull(TEXT("editor world available"), World);
	if (!World)
	{
		return true;
	}

	FMCPHandlerRegistry Registry;
	FLevelHandlers::RegisterHandlers(Registry);

	const TArray<AStaticMeshActor*> Cubes = LevelSpatialTest::SpawnCubeRow(World);
	if (Cubes.Num() != 5)
	{
		AddError(FString::Printf(TEXT("fixture: spawned %d of 5 cubes"), Cubes.Num()));
		LevelSpatialTest::DestroyCubes(World);
		return true;
	}

	// A box spanning A and B only.
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		TSharedPtr<FJsonObject> Box = MakeShared<FJsonObject>();
		Box->SetObjectField(TEXT("min"), LevelSpatialTest::MakeVec3(500, -200, -200));
		Box->SetObjectField(TEXT("max"), LevelSpatialTest::MakeVec3(2500, 200, 200));
		Request->SetObjectField(TEXT("box"), Box);
		Request->SetNumberField(TEXT("maxResults"), 500);
		const TSharedPtr<FJsonObject> Resp =
			MaterialTestActions::RunAction(this, Registry, TEXT("get_actors_in_volume"), Request);
		if (Resp.IsValid() && MaterialTestActions::SuccessFlag(Resp))
		{
			const TArray<FString> Ours = LevelSpatialTest::FixtureLabels(Resp);
			TestTrue(TEXT("the box holds A"), Ours.Contains(TEXT("PlaceSpaCubeA")));
			TestTrue(TEXT("the box holds B"), Ours.Contains(TEXT("PlaceSpaCubeB")));
			TestFalse(TEXT("the box does not reach C"), Ours.Contains(TEXT("PlaceSpaCubeC")));
			TestFalse(TEXT("the box does not reach D"), Ours.Contains(TEXT("PlaceSpaCubeD")));
			TestFalse(TEXT("the box does not reach E"), Ours.Contains(TEXT("PlaceSpaCubeE")));
		}
		else
		{
			AddError(TEXT("get_actors_in_volume with a box failed"));
		}
	}

	// A volume actor: a blocking volume over B only. The volume itself and the
	// rest of the row stay out.
	ABlockingVolume* Volume = nullptr;
	{
		Volume = World->SpawnActor<ABlockingVolume>(
			ABlockingVolume::StaticClass(), FTransform(FRotator::ZeroRotator, FVector(1750, 0, 0)));
		TestNotNull(TEXT("blocking volume spawned"), Volume);
		if (Volume)
		{
			Volume->SetActorLabel(TEXT("PlaceSpaVolume"));
			UEMCP::BuildVolumeAsCube(World, Volume, FVector(500, 500, 500));
			TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
			Request->SetStringField(TEXT("volumeLabel"), TEXT("PlaceSpaVolume"));
			Request->SetNumberField(TEXT("maxResults"), 500);
			const TSharedPtr<FJsonObject> Resp =
				MaterialTestActions::RunAction(this, Registry, TEXT("get_actors_in_volume"), Request);
			if (Resp.IsValid() && MaterialTestActions::SuccessFlag(Resp))
			{
				const TArray<FString> Ours = LevelSpatialTest::FixtureLabels(Resp);
				TestEqual(TEXT("the volume holds exactly B"), Ours, TArray<FString>{ TEXT("PlaceSpaCubeB") });
				TestTrue(TEXT("the volume never lists itself"),
					!LevelSpatialTest::EntryLabels(Resp, TEXT("actors")).Contains(TEXT("PlaceSpaVolume")));
			}
			else
			{
				AddError(TEXT("get_actors_in_volume with a volume label failed"));
			}
		}
	}

	// Validation.
	{
		const TSharedPtr<FJsonObject> Resp = MaterialTestActions::RunAction(this, Registry,
			TEXT("get_actors_in_volume"), MakeShared<FJsonObject>());
		TestTrue(TEXT("a request naming no region is an error"),
			Resp.IsValid() && !MaterialTestActions::SuccessFlag(Resp));
	}
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("volumeLabel"), TEXT("PlaceSpaGhost"));
		const TSharedPtr<FJsonObject> Resp =
			MaterialTestActions::RunAction(this, Registry, TEXT("get_actors_in_volume"), Request);
		TestTrue(TEXT("an unknown volume label is an error"),
			Resp.IsValid() && !MaterialTestActions::SuccessFlag(Resp));
	}
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		TSharedPtr<FJsonObject> Box = MakeShared<FJsonObject>();
		Box->SetObjectField(TEXT("min"), LevelSpatialTest::MakeVec3(0, 0, 0));
		Request->SetObjectField(TEXT("box"), Box);
		const TSharedPtr<FJsonObject> Resp =
			MaterialTestActions::RunAction(this, Registry, TEXT("get_actors_in_volume"), Request);
		TestTrue(TEXT("a box without max is an error"),
			Resp.IsValid() && !MaterialTestActions::SuccessFlag(Resp));
	}
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		TSharedPtr<FJsonObject> Box = MakeShared<FJsonObject>();
		Box->SetObjectField(TEXT("min"), LevelSpatialTest::MakeVec3(2500, 0, 0));
		Box->SetObjectField(TEXT("max"), LevelSpatialTest::MakeVec3(500, 0, 0));
		Request->SetObjectField(TEXT("box"), Box);
		const TSharedPtr<FJsonObject> Resp =
			MaterialTestActions::RunAction(this, Registry, TEXT("get_actors_in_volume"), Request);
		TestTrue(TEXT("an inverted box is an error"),
			Resp.IsValid() && !MaterialTestActions::SuccessFlag(Resp));
	}

	if (Volume)
	{
		Volume->Destroy();
	}
	LevelSpatialTest::DestroyCubes(World);
	return true;
}

// get_actors_by_class filters and pagination: the fixture tag narrows the
// class matches to the cube row, pages are disjoint windows of one stable
// order with total/hasMore describing the whole set, and the label wildcard
// reaches the same five cubes without the tag.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FLevelSpatialByClassPaginationTest,
	"UE.MCP.Level.Spatial.ByClassPagination",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FLevelSpatialByClassPaginationTest::RunTest(const FString& Parameters)
{
	UWorld* World = LevelSpatialTest::EditorWorld();
	TestNotNull(TEXT("editor world available"), World);
	if (!World)
	{
		return true;
	}

	FMCPHandlerRegistry Registry;
	FLevelHandlers::RegisterHandlers(Registry);

	const TArray<AStaticMeshActor*> Cubes = LevelSpatialTest::SpawnCubeRow(World);
	if (Cubes.Num() != 5)
	{
		AddError(FString::Printf(TEXT("fixture: spawned %d of 5 cubes"), Cubes.Num()));
		LevelSpatialTest::DestroyCubes(World);
		return true;
	}

	auto ByClass = [this, &Registry](const TSharedPtr<FJsonObject>& Extra)
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("className"), TEXT("StaticMeshActor"));
		Request->SetStringField(TEXT("tag"), TEXT("UEMCPSpatial"));
		for (const TPair<FString, TSharedPtr<FJsonValue>>& Pair : Extra->Values)
		{
			Request->SetField(Pair.Key, Pair.Value);
		}
		return MaterialTestActions::RunAction(this, Registry, TEXT("get_actors_by_class"), Request);
	};

	// Page 1: two entries, five matches total, more behind them.
	TArray<FString> PageOne;
	{
		TSharedPtr<FJsonObject> Extra = MakeShared<FJsonObject>();
		Extra->SetNumberField(TEXT("maxResults"), 2);
		const TSharedPtr<FJsonObject> Resp = ByClass(Extra);
		if (Resp.IsValid() && MaterialTestActions::SuccessFlag(Resp))
		{
			PageOne = LevelSpatialTest::FixtureLabels(Resp);
			TestEqual(TEXT("page one holds two fixture cubes"), PageOne.Num(), 2);
			TestEqual(TEXT("total counts all five matches"),
				MaterialTestActions::NumberField(Resp, TEXT("total")), 5);
			TestTrue(TEXT("a truncated page reports hasMore"),
				LevelSpatialTest::BoolField(Resp, TEXT("hasMore")));
		}
		else
		{
			AddError(TEXT("get_actors_by_class page one failed"));
		}
	}

	// Page 2 (offset 2): two more, disjoint from page one, still more behind.
	TArray<FString> PageTwo;
	{
		TSharedPtr<FJsonObject> Extra = MakeShared<FJsonObject>();
		Extra->SetNumberField(TEXT("maxResults"), 2);
		Extra->SetNumberField(TEXT("offset"), 2);
		const TSharedPtr<FJsonObject> Resp = ByClass(Extra);
		if (Resp.IsValid() && MaterialTestActions::SuccessFlag(Resp))
		{
			PageTwo = LevelSpatialTest::FixtureLabels(Resp);
			TestEqual(TEXT("page two holds two fixture cubes"), PageTwo.Num(), 2);
			TestEqual(TEXT("total is unchanged across pages"),
				MaterialTestActions::NumberField(Resp, TEXT("total")), 5);
			TestTrue(TEXT("one match still sits behind page two"),
				LevelSpatialTest::BoolField(Resp, TEXT("hasMore")));
			int32 Overlap = 0;
			for (const FString& Label : PageTwo)
			{
				Overlap += PageOne.Contains(Label) ? 1 : 0;
			}
			TestEqual(TEXT("the pages are disjoint"), Overlap, 0);
		}
		else
		{
			AddError(TEXT("get_actors_by_class page two failed"));
		}
	}

	// The tail: offset 4 carries the last match and no hasMore.
	{
		TSharedPtr<FJsonObject> Extra = MakeShared<FJsonObject>();
		Extra->SetNumberField(TEXT("maxResults"), 2);
		Extra->SetNumberField(TEXT("offset"), 4);
		const TSharedPtr<FJsonObject> Resp = ByClass(Extra);
		if (Resp.IsValid() && MaterialTestActions::SuccessFlag(Resp))
		{
			const TArray<FString> Ours = LevelSpatialTest::FixtureLabels(Resp);
			TestEqual(TEXT("the tail page holds the last match"), Ours.Num(), 1);
			TestEqual(TEXT("total still counts five"),
				MaterialTestActions::NumberField(Resp, TEXT("total")), 5);
			TestFalse(TEXT("the tail reports no hasMore"),
				LevelSpatialTest::BoolField(Resp, TEXT("hasMore")));
			// Three pages of 2+2+1 are five distinct cubes: the windows cover
			// the set without repeating it.
			TArray<FString> All = PageOne;
			All.Append(PageTwo);
			All.Append(Ours);
			TArray<FString> Unique;
			for (const FString& Label : All)
			{
				Unique.AddUnique(Label);
			}
			TestEqual(TEXT("the three pages cover five distinct cubes"), Unique.Num(), 5);
		}
		else
		{
			AddError(TEXT("get_actors_by_class tail page failed"));
		}
	}

	// The label wildcard reaches the same five cubes without the tag, and
	// nothing more.
	{
		TSharedPtr<FJsonObject> Extra = MakeShared<FJsonObject>();
		Extra->RemoveField(TEXT("tag")); // wildcard alone must isolate the row
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("className"), TEXT("StaticMeshActor"));
		Request->SetStringField(TEXT("labelFilter"), TEXT("PlaceSpaCube*"));
		Request->SetNumberField(TEXT("maxResults"), 100);
		const TSharedPtr<FJsonObject> Resp =
			MaterialTestActions::RunAction(this, Registry, TEXT("get_actors_by_class"), Request);
		if (Resp.IsValid() && MaterialTestActions::SuccessFlag(Resp))
		{
			const TArray<FString> Ours = LevelSpatialTest::FixtureLabels(Resp);
			TestEqual(TEXT("the label wildcard isolates the row"), Ours.Num(), 5);
			TestEqual(TEXT("the wildcard total is the row"),
				MaterialTestActions::NumberField(Resp, TEXT("total")), 5);
			TestFalse(TEXT("a complete wildcard page reports no hasMore"),
				LevelSpatialTest::BoolField(Resp, TEXT("hasMore")));
		}
		else
		{
			AddError(TEXT("get_actors_by_class labelFilter failed"));
		}
	}

	// Without any filter the open map's own StaticMeshActors join in, so the
	// total is at least the fixture row.
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("className"), TEXT("StaticMeshActor"));
		Request->SetNumberField(TEXT("maxResults"), 500);
		const TSharedPtr<FJsonObject> Resp =
			MaterialTestActions::RunAction(this, Registry, TEXT("get_actors_by_class"), Request);
		if (Resp.IsValid() && MaterialTestActions::SuccessFlag(Resp))
		{
			TestTrue(TEXT("the unfiltered total is at least the row"),
				MaterialTestActions::NumberField(Resp, TEXT("total")) >= 5);
		}
		else
		{
			AddError(TEXT("get_actors_by_class unfiltered failed"));
		}
	}

	LevelSpatialTest::DestroyCubes(World);
	return true;
}

#endif
