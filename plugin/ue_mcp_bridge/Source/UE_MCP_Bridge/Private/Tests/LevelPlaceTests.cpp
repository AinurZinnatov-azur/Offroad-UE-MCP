// Coverage for the level placement actions: duplicate_actor, align_actors and
// randomize_transforms.
//
// duplicate_actor goes through the editor's own duplicate path with the whole
// attached hierarchy handed over explicitly (the engine alone only copies the
// actors it is given), so the copies keep the source's class, land in the
// source's level and stay attached to each other.
// align_actors and randomize_transforms only move pivot locations, so the
// assertions read the world back after every write rather than trusting the
// response. randomize_transforms draws from one seeded FRandomStream, which is
// what makes "same seed twice, same transforms" a hard assertion instead of a
// statistical one.
//
// Actors are spawned into the editor world with unique labels and destroyed in
// every exit path; nothing touches disk.

#if WITH_DEV_AUTOMATION_TESTS

#include "Handlers/LevelHandlers.h"
#include "HandlerRegistry.h"
#include "HandlerUtils.h"
#include "MaterialTestFixture.h"
#include "Misc/AutomationTest.h"
#include "Editor.h"
#include "Engine/World.h"
#include "Engine/StaticMeshActor.h"
#include "GameFramework/Actor.h"
#include "EngineUtils.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"

namespace LevelPlaceTest
{
	inline UWorld* EditorWorld()
	{
		return GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
	}

	inline AStaticMeshActor* SpawnCube(UWorld* World, const FString& Label, const FVector& Location)
	{
		if (!World)
		{
			return nullptr;
		}
		AStaticMeshActor* Actor = World->SpawnActor<AStaticMeshActor>(
			AStaticMeshActor::StaticClass(), FTransform(FRotator::ZeroRotator, Location));
		if (Actor)
		{
			Actor->SetActorLabel(Label);
		}
		return Actor;
	}

	inline FVector Vec3Field(const TSharedPtr<FJsonObject>& Response, const TCHAR* Field)
	{
		const TSharedPtr<FJsonObject>* Obj = nullptr;
		FVector Out = FVector::ZeroVector;
		if (Response.IsValid() && Response->TryGetObjectField(Field, Obj) && Obj && Obj->IsValid())
		{
			(*Obj)->TryGetNumberField(TEXT("x"), Out.X);
			(*Obj)->TryGetNumberField(TEXT("y"), Out.Y);
			(*Obj)->TryGetNumberField(TEXT("z"), Out.Z);
		}
		return Out;
	}

	inline double RotYawField(const TSharedPtr<FJsonObject>& Response, const TCHAR* Field)
	{
		const TSharedPtr<FJsonObject>* Obj = nullptr;
		double Yaw = 0.0;
		if (Response.IsValid() && Response->TryGetObjectField(Field, Obj) && Obj && Obj->IsValid())
		{
			(*Obj)->TryGetNumberField(TEXT("yaw"), Yaw);
		}
		return Yaw;
	}

	// Response entry for one actor inside the actors[] array the placement
	// actions return. Empty label means the entry was missing or malformed.
	struct FEntry
	{
		FString Label;
		FVector Location = FVector::ZeroVector;
		double Yaw = 0.0;
		FVector Scale = FVector::ZeroVector;
	};

	inline TArray<FEntry> ActorEntries(const TSharedPtr<FJsonObject>& Response)
	{
		TArray<FEntry> Out;
		const TArray<TSharedPtr<FJsonValue>>* Arr = nullptr;
		if (!Response.IsValid() || !Response->TryGetArrayField(TEXT("actors"), Arr) || !Arr)
		{
			return Out;
		}
		for (const TSharedPtr<FJsonValue>& Value : *Arr)
		{
			if (!Value.IsValid() || Value->Type != EJson::Object)
			{
				continue;
			}
			const TSharedPtr<FJsonObject> Entry = Value->AsObject();
			FEntry Parsed;
			Entry->TryGetStringField(TEXT("label"), Parsed.Label);
			Parsed.Location = Vec3Field(Entry, TEXT("location"));
			Parsed.Yaw = RotYawField(Entry, TEXT("rotation"));
			Parsed.Scale = Vec3Field(Entry, TEXT("scale"));
			Out.Add(Parsed);
		}
		return Out;
	}

	inline const FEntry* FindEntry(const TArray<FEntry>& Entries, const FString& Label)
	{
		for (const FEntry& Entry : Entries)
		{
			if (Entry.Label == Label)
			{
				return &Entry;
			}
		}
		return nullptr;
	}

	inline AActor* AttachedChildOf(UWorld* World, AActor* Parent)
	{
		if (!World || !Parent)
		{
			return nullptr;
		}
		for (TActorIterator<AActor> It(World); It; ++It)
		{
			if (*It != Parent && It->GetAttachParentActor() == Parent)
			{
				return *It;
			}
		}
		return nullptr;
	}
}

// duplicate_actor: the copy carries the source's class and the requested
// offset, the source does not move, and a copy without a requested label is
// still findable and usable. An unknown source label is an error.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FLevelPlaceDuplicateTest,
	"UE.MCP.Level.Place.Duplicate",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FLevelPlaceDuplicateTest::RunTest(const FString& Parameters)
{
	UWorld* World = LevelPlaceTest::EditorWorld();
	TestNotNull(TEXT("editor world available"), World);
	if (!World)
	{
		return true;
	}

	FMCPHandlerRegistry Registry;
	FLevelHandlers::RegisterHandlers(Registry);

	AStaticMeshActor* Source = LevelPlaceTest::SpawnCube(World, TEXT("PlaceDupSource"), FVector(100, 200, 300));
	TestNotNull(TEXT("source cube spawned"), Source);
	if (!Source)
	{
		return true;
	}

	// Unknown source: error, nothing spawned.
	TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
	Request->SetStringField(TEXT("actorLabel"), TEXT("PlaceDupGhost"));
	const TSharedPtr<FJsonObject> Missing = MaterialTestActions::RunAction(this, Registry, TEXT("duplicate_actor"), Request);
	TestTrue(TEXT("an unknown source label is an error"), Missing && !MaterialTestActions::SuccessFlag(Missing));

	// The real duplication: offset (100, 0, 0) and a requested label.
	Request = MakeShared<FJsonObject>();
	Request->SetStringField(TEXT("actorLabel"), TEXT("PlaceDupSource"));
	Request->SetObjectField(TEXT("offset"), []{
		TSharedPtr<FJsonObject> O = MakeShared<FJsonObject>();
		O->SetNumberField(TEXT("x"), 100.0);
		return O;
	}());
	Request->SetStringField(TEXT("newLabel"), TEXT("PlaceDupCopy"));
	const TSharedPtr<FJsonObject> Copied = MaterialTestActions::RunAction(this, Registry, TEXT("duplicate_actor"), Request);
	if (Copied && MaterialTestActions::SuccessFlag(Copied))
	{
		AActor* Copy = FindActorByLabel(World, TEXT("PlaceDupCopy"));
		TestNotNull(TEXT("the duplicate exists under the requested label"), Copy);
		if (Copy)
		{
			TestTrue(TEXT("the duplicate keeps the source's class"),
				Copy->GetClass() == Source->GetClass());
			TestTrue(TEXT("the duplicate sits at source + offset"),
				Copy->GetActorLocation().Equals(FVector(200, 200, 300), 1e-4));
			const FVector CopyLocation = LevelPlaceTest::Vec3Field(Copied, TEXT("location"));
			TestTrue(TEXT("the response reports the duplicate's fresh location"),
				CopyLocation.Equals(Copy->GetActorLocation(), 1e-4));
		}
		TestTrue(TEXT("the source did not move"),
			Source->GetActorLocation().Equals(FVector(100, 200, 300), 1e-4));
	}
	else
	{
		AddError(TEXT("duplicate_actor failed on the fixture cube"));
	}

	// Offset-less duplicate with no label request: lands on the source's spot
	// under an auto-generated label.
	Request = MakeShared<FJsonObject>();
	Request->SetStringField(TEXT("actorLabel"), TEXT("PlaceDupSource"));
	const TSharedPtr<FJsonObject> Plain = MaterialTestActions::RunAction(this, Registry, TEXT("duplicate_actor"), Request);
	if (Plain && MaterialTestActions::SuccessFlag(Plain))
	{
		FString AutoLabel;
		TestTrue(TEXT("the response names the duplicate"), Plain->TryGetStringField(TEXT("actorLabel"), AutoLabel));
		AActor* Copy = FindActorByLabel(World, AutoLabel);
		TestNotNull(TEXT("the auto-labeled duplicate exists"), Copy);
		if (Copy)
		{
			TestTrue(TEXT("the auto-labeled duplicate keeps the class"),
				Copy->GetClass() == Source->GetClass());
			TestTrue(TEXT("without an offset the duplicate sits on the source"),
				Copy->GetActorLocation().Equals(Source->GetActorLocation(), 1e-4));
			TestTrue(TEXT("the duplicate is not the source itself"), Copy != Source);
		}
	}
	else
	{
		AddError(TEXT("duplicate_actor without offset/newLabel failed on the fixture cube"));
	}

	Source->Destroy();
	if (AActor* Copy = FindActorByLabel(World, TEXT("PlaceDupCopy")))
	{
		Copy->Destroy();
	}
	// The auto-labeled copy: sweep whatever sits exactly on the source spot.
	for (TActorIterator<AStaticMeshActor> It(World); It; ++It)
	{
		if (*It != Source && It->GetActorLocation().Equals(FVector(100, 200, 300), 1e-4))
		{
			(*It)->Destroy();
		}
	}
	return true;
}

// duplicate_actor with an attached child: the child is duplicated together
// with its parent and re-attached to the duplicate, at the child's world spot
// shifted by the same offset. The original pair stays intact.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FLevelPlaceDuplicateAttachedChildTest,
	"UE.MCP.Level.Place.DuplicateAttachedChild",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FLevelPlaceDuplicateAttachedChildTest::RunTest(const FString& Parameters)
{
	UWorld* World = LevelPlaceTest::EditorWorld();
	TestNotNull(TEXT("editor world available"), World);
	if (!World)
	{
		return true;
	}

	FMCPHandlerRegistry Registry;
	FLevelHandlers::RegisterHandlers(Registry);

	AStaticMeshActor* Parent = LevelPlaceTest::SpawnCube(World, TEXT("PlaceDupParent"), FVector(0, 0, 500));
	AStaticMeshActor* Child = LevelPlaceTest::SpawnCube(World, TEXT("PlaceDupChild"), FVector(50, 0, 500));
	TestNotNull(TEXT("parent cube spawned"), Parent);
	TestNotNull(TEXT("child cube spawned"), Child);
	if (!Parent || !Child)
	{
		if (Parent) Parent->Destroy();
		if (Child) Child->Destroy();
		return true;
	}

	// Attach through the existing action so the fixture uses the same path a
	// caller would.
	TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
	Request->SetStringField(TEXT("childLabel"), TEXT("PlaceDupChild"));
	Request->SetStringField(TEXT("parentLabel"), TEXT("PlaceDupParent"));
	const TSharedPtr<FJsonObject> Attached = MaterialTestActions::RunAction(this, Registry, TEXT("attach_actor"), Request);
	if (!Attached || !MaterialTestActions::SuccessFlag(Attached))
	{
		AddError(TEXT("attach_actor failed to set up the fixture"));
		Parent->Destroy();
		Child->Destroy();
		return true;
	}
	TestTrue(TEXT("fixture: the child is attached to the parent"),
		Child->GetAttachParentActor() == Parent);

	Request = MakeShared<FJsonObject>();
	Request->SetStringField(TEXT("actorLabel"), TEXT("PlaceDupParent"));
	Request->SetObjectField(TEXT("offset"), []{
		TSharedPtr<FJsonObject> O = MakeShared<FJsonObject>();
		O->SetNumberField(TEXT("x"), 200.0);
		return O;
	}());
	Request->SetStringField(TEXT("newLabel"), TEXT("PlaceDupParent2"));
	const TSharedPtr<FJsonObject> Copied = MaterialTestActions::RunAction(this, Registry, TEXT("duplicate_actor"), Request);
	if (Copied && MaterialTestActions::SuccessFlag(Copied))
	{
		AActor* ParentCopy = FindActorByLabel(World, TEXT("PlaceDupParent2"));
		TestNotNull(TEXT("the parent duplicate exists"), ParentCopy);
		if (ParentCopy)
		{
			TestTrue(TEXT("the parent duplicate keeps the class"),
				ParentCopy->GetClass() == Parent->GetClass());
			TestTrue(TEXT("the parent duplicate sits at parent + offset"),
				ParentCopy->GetActorLocation().Equals(FVector(200, 0, 500), 1e-4));

			AActor* ChildCopy = LevelPlaceTest::AttachedChildOf(World, ParentCopy);
			TestNotNull(TEXT("a child was duplicated and re-attached to the parent duplicate"), ChildCopy);
			if (ChildCopy)
			{
				TestTrue(TEXT("the duplicated child is a different actor than the original"),
					ChildCopy != Child);
				TestTrue(TEXT("the duplicated child keeps the child's class"),
					ChildCopy->GetClass() == Child->GetClass());
				TestTrue(TEXT("the duplicated child sits at child + offset"),
					ChildCopy->GetActorLocation().Equals(FVector(250, 0, 500), 1e-4));
			}
		}
		// The original pair is untouched.
		TestTrue(TEXT("the original child stays attached to the original parent"),
			Child->GetAttachParentActor() == Parent);
		TestTrue(TEXT("the original parent did not move"),
			Parent->GetActorLocation().Equals(FVector(0, 0, 500), 1e-4));
	}
	else
	{
		AddError(TEXT("duplicate_actor failed on the attached fixture"));
	}

	// Child first: destroying the parent would leave it dangling mid-cleanup.
	Child->Destroy();
	Parent->Destroy();
	if (AActor* ParentCopy = FindActorByLabel(World, TEXT("PlaceDupParent2")))
	{
		if (AActor* ChildCopy = LevelPlaceTest::AttachedChildOf(World, ParentCopy))
		{
			ChildCopy->Destroy();
		}
		ParentCopy->Destroy();
	}
	return true;
}

// align_actors: center sets every pivot to the mean along the axis, min/max
// collapse to the respective extreme, distribute re-spaces the pivots evenly
// across the span. Validation failures (bad mode, bad axis, a missing label)
// must be rejected before any actor moves, and the other axes never move.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FLevelPlaceAlignTest,
	"UE.MCP.Level.Place.Align",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FLevelPlaceAlignTest::RunTest(const FString& Parameters)
{
	UWorld* World = LevelPlaceTest::EditorWorld();
	TestNotNull(TEXT("editor world available"), World);
	if (!World)
	{
		return true;
	}

	FMCPHandlerRegistry Registry;
	FLevelHandlers::RegisterHandlers(Registry);

	AStaticMeshActor* A = LevelPlaceTest::SpawnCube(World, TEXT("PlaceAlignA"), FVector(100, 10, 1));
	AStaticMeshActor* B = LevelPlaceTest::SpawnCube(World, TEXT("PlaceAlignB"), FVector(300, 10, 1));
	AStaticMeshActor* C = LevelPlaceTest::SpawnCube(World, TEXT("PlaceAlignC"), FVector(500, 10, 1));
	TestNotNull(TEXT("actor A spawned"), A);
	TestNotNull(TEXT("actor B spawned"), B);
	TestNotNull(TEXT("actor C spawned"), C);
	if (!A || !B || !C)
	{
		if (A) A->Destroy();
		if (B) B->Destroy();
		if (C) C->Destroy();
		return true;
	}

	auto ResetX = [A, B, C](double X0, double X1, double X2)
	{
		A->SetActorLocation(FVector(X0, 10, 1));
		B->SetActorLocation(FVector(X1, 10, 1));
		C->SetActorLocation(FVector(X2, 10, 1));
	};

	auto AlignRequest = [this, &Registry](const TArray<FString>& Labels, const FString& Mode, const FString& Axis)
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		TArray<TSharedPtr<FJsonValue>> JsonLabels;
		for (const FString& Label : Labels)
		{
			JsonLabels.Add(MakeShared<FJsonValueString>(Label));
		}
		Request->SetArrayField(TEXT("actorLabels"), JsonLabels);
		Request->SetStringField(TEXT("mode"), Mode);
		Request->SetStringField(TEXT("axis"), Axis);
		return MaterialTestActions::RunAction(this, Registry, TEXT("align_actors"), Request);
	};

	// Validation first: every rejected request must leave the pivots alone.
	ResetX(100, 300, 500);
	TestTrue(TEXT("an unknown mode is an error"),
		[&]{ const auto R = AlignRequest({TEXT("PlaceAlignA"), TEXT("PlaceAlignB")}, TEXT("middle"), TEXT("x")); return R && !MaterialTestActions::SuccessFlag(R); }());
	TestTrue(TEXT("an unknown axis is an error"),
		[&]{ const auto R = AlignRequest({TEXT("PlaceAlignA"), TEXT("PlaceAlignB")}, TEXT("center"), TEXT("w")); return R && !MaterialTestActions::SuccessFlag(R); }());
	TestTrue(TEXT("a single actor cannot be aligned"),
		[&]{ const auto R = AlignRequest({TEXT("PlaceAlignA")}, TEXT("center"), TEXT("x")); return R && !MaterialTestActions::SuccessFlag(R); }());

	// A missing label must fail the whole request before anything moves.
	const auto MissingList = AlignRequest({TEXT("PlaceAlignA"), TEXT("PlaceAlignB"), TEXT("PlaceAlignGhost")}, TEXT("center"), TEXT("x"));
	TestTrue(TEXT("a missing label in the list is an error"),
		MissingList && !MaterialTestActions::SuccessFlag(MissingList));
	TestTrue(TEXT("a rejected align left A alone"), A->GetActorLocation().Equals(FVector(100, 10, 1), 1e-4));
	TestTrue(TEXT("a rejected align left B alone"), B->GetActorLocation().Equals(FVector(300, 10, 1), 1e-4));

	// center: every pivot lands on the mean X (300), Y and Z untouched.
	const auto Centered = AlignRequest({TEXT("PlaceAlignA"), TEXT("PlaceAlignB"), TEXT("PlaceAlignC")}, TEXT("center"), TEXT("X"));
	if (Centered && MaterialTestActions::SuccessFlag(Centered))
	{
		TestTrue(TEXT("center put A on the mean"), A->GetActorLocation().Equals(FVector(300, 10, 1), 1e-4));
		TestTrue(TEXT("center put B on the mean"), B->GetActorLocation().Equals(FVector(300, 10, 1), 1e-4));
		TestTrue(TEXT("center put C on the mean"), C->GetActorLocation().Equals(FVector(300, 10, 1), 1e-4));
		TestEqual(TEXT("the response counts the aligned actors"),
			MaterialTestActions::NumberField(Centered, TEXT("aligned")), 3);
		const TArray<LevelPlaceTest::FEntry> Entries = LevelPlaceTest::ActorEntries(Centered);
		const LevelPlaceTest::FEntry* EntryA = LevelPlaceTest::FindEntry(Entries, TEXT("PlaceAlignA"));
		TestNotNull(TEXT("the response carries A's entry"), EntryA);
		if (EntryA)
		{
			TestTrue(TEXT("the response reports A's fresh location"),
				EntryA->Location.Equals(A->GetActorLocation(), 1e-4));
		}
	}
	else
	{
		AddError(TEXT("align_actors center failed"));
	}

	ResetX(100, 300, 500);
	const auto Minned = AlignRequest({TEXT("PlaceAlignA"), TEXT("PlaceAlignB"), TEXT("PlaceAlignC")}, TEXT("min"), TEXT("x"));
	TestTrue(TEXT("min align succeeds"), Minned && MaterialTestActions::SuccessFlag(Minned));
	TestTrue(TEXT("min put A on the minimum"), A->GetActorLocation().Equals(FVector(100, 10, 1), 1e-4));
	TestTrue(TEXT("min put B on the minimum"), B->GetActorLocation().Equals(FVector(100, 10, 1), 1e-4));
	TestTrue(TEXT("min put C on the minimum"), C->GetActorLocation().Equals(FVector(100, 10, 1), 1e-4));

	ResetX(100, 300, 500);
	const auto Maxed = AlignRequest({TEXT("PlaceAlignA"), TEXT("PlaceAlignB"), TEXT("PlaceAlignC")}, TEXT("max"), TEXT("x"));
	TestTrue(TEXT("max align succeeds"), Maxed && MaterialTestActions::SuccessFlag(Maxed));
	TestTrue(TEXT("max put A on the maximum"), A->GetActorLocation().Equals(FVector(500, 10, 1), 1e-4));
	TestTrue(TEXT("max put C on the maximum"), C->GetActorLocation().Equals(FVector(500, 10, 1), 1e-4));

	// distribute: the ends stay pinned, the middle actor takes the midpoint.
	ResetX(0, 100, 400);
	const auto Distributed = AlignRequest({TEXT("PlaceAlignA"), TEXT("PlaceAlignB"), TEXT("PlaceAlignC")}, TEXT("distribute"), TEXT("x"));
	if (Distributed && MaterialTestActions::SuccessFlag(Distributed))
	{
		TestTrue(TEXT("distribute kept A on the start"), A->GetActorLocation().Equals(FVector(0, 10, 1), 1e-4));
		TestTrue(TEXT("distribute spaced B evenly"), B->GetActorLocation().Equals(FVector(200, 10, 1), 1e-4));
		TestTrue(TEXT("distribute kept C on the end"), C->GetActorLocation().Equals(FVector(400, 10, 1), 1e-4));
	}
	else
	{
		AddError(TEXT("align_actors distribute failed"));
	}

	A->Destroy();
	B->Destroy();
	C->Destroy();
	return true;
}

// randomize_transforms: one seed reproduces the exact same scatter, a
// different seed does not, the ranges bound what is drawn, a bare call is a
// no-op, and malformed ranges are rejected before anything moves.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FLevelPlaceRandomizeTest,
	"UE.MCP.Level.Place.Randomize",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FLevelPlaceRandomizeTest::RunTest(const FString& Parameters)
{
	UWorld* World = LevelPlaceTest::EditorWorld();
	TestNotNull(TEXT("editor world available"), World);
	if (!World)
	{
		return true;
	}

	FMCPHandlerRegistry Registry;
	FLevelHandlers::RegisterHandlers(Registry);

	const FVector OriginalLocation(100, 100, 0);
	AStaticMeshActor* A = LevelPlaceTest::SpawnCube(World, TEXT("PlaceRndA"), OriginalLocation);
	AStaticMeshActor* B = LevelPlaceTest::SpawnCube(World, TEXT("PlaceRndB"), OriginalLocation);
	AStaticMeshActor* C = LevelPlaceTest::SpawnCube(World, TEXT("PlaceRndC"), OriginalLocation);
	TestNotNull(TEXT("actor A spawned"), A);
	TestNotNull(TEXT("actor B spawned"), B);
	TestNotNull(TEXT("actor C spawned"), C);
	if (!A || !B || !C)
	{
		if (A) A->Destroy();
		if (B) B->Destroy();
		if (C) C->Destroy();
		return true;
	}

	auto Reset = [A, B, C, OriginalLocation]()
	{
		for (AStaticMeshActor* Actor : { A, B, C })
		{
			Actor->SetActorTransform(FTransform(FRotator::ZeroRotator, OriginalLocation, FVector::OneVector));
		}
	};

	auto RandomizeRequest = [this, &Registry](double Seed, const TArray<double>& LocationRange,
		const TArray<double>& RotationRange, const TArray<double>& ScaleRange)
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		TArray<TSharedPtr<FJsonValue>> JsonLabels;
		for (const FString& Label : { TEXT("PlaceRndA"), TEXT("PlaceRndB"), TEXT("PlaceRndC") })
		{
			JsonLabels.Add(MakeShared<FJsonValueString>(Label));
		}
		Request->SetArrayField(TEXT("actorLabels"), JsonLabels);
		if (Seed >= 0)
		{
			Request->SetNumberField(TEXT("seed"), Seed);
		}
		// A present-but-malformed range must still be sent as-is: the handler
		// has to see the field to reject it.
		auto SetRange = [Request](const TCHAR* Field, const TArray<double>& Range)
		{
			TArray<TSharedPtr<FJsonValue>> Values;
			for (double Value : Range)
			{
				Values.Add(MakeShared<FJsonValueNumber>(Value));
			}
			Request->SetArrayField(Field, Values);
		};
		if (LocationRange.Num() > 0)
		{
			SetRange(TEXT("locationRange"), LocationRange);
		}
		if (RotationRange.Num() > 0)
		{
			SetRange(TEXT("rotationRange"), RotationRange);
		}
		if (ScaleRange.Num() > 0)
		{
			SetRange(TEXT("scaleRange"), ScaleRange);
		}
		return MaterialTestActions::RunAction(this, Registry, TEXT("randomize_transforms"), Request);
	};

	// Malformed ranges are rejected before any actor moves.
	Reset();
	const auto ShortRange = RandomizeRequest(42, {10}, {0, 360}, {1, 2});
	TestTrue(TEXT("a one-element location range is an error"),
		ShortRange && !MaterialTestActions::SuccessFlag(ShortRange));
	const auto InvertedRange = RandomizeRequest(42, {10, 50}, {50, 10}, {1, 2});
	TestTrue(TEXT("an inverted rotation range is an error"),
		InvertedRange && !MaterialTestActions::SuccessFlag(InvertedRange));
	TestTrue(TEXT("rejected requests left A alone"), A->GetActorLocation().Equals(OriginalLocation, 1e-4));
	TestTrue(TEXT("rejected requests left B alone"), B->GetActorLocation().Equals(OriginalLocation, 1e-4));

	// Bare call: no ranges, nothing changes, but the action still succeeds.
	Reset();
	const auto Bare = RandomizeRequest(42, {}, {}, {});
	TestTrue(TEXT("a bare call succeeds"), Bare && MaterialTestActions::SuccessFlag(Bare));
	TestTrue(TEXT("a bare call left A where it was"), A->GetActorLocation().Equals(OriginalLocation, 1e-4));
	TestTrue(TEXT("a bare call left A unrotated"),
		A->GetActorRotation().Equals(FRotator::ZeroRotator, 1e-4));
	TestTrue(TEXT("a bare call left A unscaled"),
		A->GetActorScale3D().Equals(FVector::OneVector, 1e-4));

	// The seeded scatter: XY offsets bounded by the location range, yaw inside
	// the rotation range, uniform scale inside the scale range, Z untouched.
	Reset();
	const auto First = RandomizeRequest(42, {10, 50}, {0, 360}, {0.5, 2.0});
	if (First && MaterialTestActions::SuccessFlag(First))
	{
		TestEqual(TEXT("the response echoes the seed"),
			MaterialTestActions::NumberField(First, TEXT("seed")), 42);
		const TArray<LevelPlaceTest::FEntry> Entries = LevelPlaceTest::ActorEntries(First);
		TestEqual(TEXT("the response carries one entry per actor"), Entries.Num(), 3);
		for (AStaticMeshActor* Actor : { A, B, C })
		{
			const LevelPlaceTest::FEntry* Entry = LevelPlaceTest::FindEntry(Entries, Actor->GetActorLabel());
			TestNotNull(FString::Printf(TEXT("the response carries %s's entry"), *Actor->GetActorLabel()), Entry);
			if (!Entry)
			{
				continue;
			}
			const FVector Offset = Entry->Location - OriginalLocation;
			const double OffsetMagnitude = FMath::Sqrt(Offset.X * Offset.X + Offset.Y * Offset.Y);
			TestTrue(FString::Printf(TEXT("%s: the XY offset magnitude stays inside the location range"), *Actor->GetActorLabel()),
				OffsetMagnitude >= 10.0 - 1e-3 && OffsetMagnitude <= 50.0 + 1e-3);
			TestTrue(FString::Printf(TEXT("%s: Z never moves"), *Actor->GetActorLabel()),
				FMath::IsNearlyEqual(Entry->Location.Z, OriginalLocation.Z, 1e-4));
			TestTrue(FString::Printf(TEXT("%s: the scale stays uniform"), *Actor->GetActorLabel()),
				FMath::IsNearlyEqual(Entry->Scale.X, Entry->Scale.Y, 1e-4) &&
				FMath::IsNearlyEqual(Entry->Scale.Y, Entry->Scale.Z, 1e-4));
			TestTrue(FString::Printf(TEXT("%s: the scale stays inside the scale range"), *Actor->GetActorLabel()),
				Entry->Scale.X >= 0.5 - 1e-3 && Entry->Scale.X <= 2.0 + 1e-3);
			// The response must report what the world now holds, not what was
			// merely requested.
			TestTrue(FString::Printf(TEXT("%s: the response reports the fresh location"), *Actor->GetActorLabel()),
				Entry->Location.Equals(Actor->GetActorLocation(), 1e-4));
			TestTrue(FString::Printf(TEXT("%s: the response reports the fresh yaw"), *Actor->GetActorLabel()),
				FMath::IsNearlyEqual(Entry->Yaw, Actor->GetActorRotation().Yaw, 1e-3));
			TestTrue(FString::Printf(TEXT("%s: the response reports the fresh scale"), *Actor->GetActorLabel()),
				Entry->Scale.Equals(Actor->GetActorScale3D(), 1e-4));
		}

		// The rotation range spans the full circle and the engine normalizes
		// stored yaw through a quaternion, so a draw past 180 reads back as a
		// negative angle; a correct scatter is any yaw that is not the
		// fixture's zero.
		bool bAnyYawApplied = false;
		for (AStaticMeshActor* Actor : { A, B, C })
		{
			bAnyYawApplied = bAnyYawApplied || !FMath::IsNearlyZero(Actor->GetActorRotation().Yaw, 1e-3);
		}
		TestTrue(TEXT("the seeded call rotated at least one actor"), bAnyYawApplied);

		// Same seed after a reset: byte-identical scatter.
		Reset();
		const auto Second = RandomizeRequest(42, {10, 50}, {0, 360}, {0.5, 2.0});
		TestTrue(TEXT("the second seeded call succeeds"), Second && MaterialTestActions::SuccessFlag(Second));
		const TArray<LevelPlaceTest::FEntry> SecondEntries = LevelPlaceTest::ActorEntries(Second);
		for (AStaticMeshActor* Actor : { A, B, C })
		{
			const LevelPlaceTest::FEntry* FirstEntry = LevelPlaceTest::FindEntry(Entries, Actor->GetActorLabel());
			const LevelPlaceTest::FEntry* SecondEntry = LevelPlaceTest::FindEntry(SecondEntries, Actor->GetActorLabel());
			if (!FirstEntry || !SecondEntry)
			{
				continue;
			}
			TestTrue(FString::Printf(TEXT("%s: the same seed reproduces the same location"), *Actor->GetActorLabel()),
				FirstEntry->Location.Equals(SecondEntry->Location, 1e-4));
			TestTrue(FString::Printf(TEXT("%s: the same seed reproduces the same yaw"), *Actor->GetActorLabel()),
				FMath::IsNearlyEqual(FirstEntry->Yaw, SecondEntry->Yaw, 1e-4));
			TestTrue(FString::Printf(TEXT("%s: the same seed reproduces the same scale"), *Actor->GetActorLabel()),
				FirstEntry->Scale.Equals(SecondEntry->Scale, 1e-4));
		}

		// A different seed: the scatter must actually differ.
		Reset();
		const auto Other = RandomizeRequest(7, {10, 50}, {0, 360}, {0.5, 2.0});
		TestTrue(TEXT("a different seed succeeds"), Other && MaterialTestActions::SuccessFlag(Other));
		const TArray<LevelPlaceTest::FEntry> OtherEntries = LevelPlaceTest::ActorEntries(Other);
		bool bAnyDifferent = false;
		for (AStaticMeshActor* Actor : { A, B, C })
		{
			const LevelPlaceTest::FEntry* FirstEntry = LevelPlaceTest::FindEntry(Entries, Actor->GetActorLabel());
			const LevelPlaceTest::FEntry* OtherEntry = LevelPlaceTest::FindEntry(OtherEntries, Actor->GetActorLabel());
			if (FirstEntry && OtherEntry &&
				(!FirstEntry->Location.Equals(OtherEntry->Location, 1e-3) ||
				 !FMath::IsNearlyEqual(FirstEntry->Yaw, OtherEntry->Yaw, 1e-3)))
			{
				bAnyDifferent = true;
			}
		}
		TestTrue(TEXT("a different seed produces a different scatter"), bAnyDifferent);
	}
	else
	{
		AddError(TEXT("randomize_transforms with all ranges failed"));
	}

	A->Destroy();
	B->Destroy();
	C->Destroy();
	return true;
}

#endif
