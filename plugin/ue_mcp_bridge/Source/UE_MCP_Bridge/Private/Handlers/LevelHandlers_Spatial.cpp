// Portions adapted from Monolith (MIT, github.com/tumourlove/monolith).
// Level spatial queries: multi_line_trace, overlap_query, nearest_actors,
// get_actors_in_volume, measure_distance. All read-only world queries; every
// list response is paged with the shared 100-default / 500-max limits.
// Translation-unit partition of FLevelHandlers - registration stays in
// LevelHandlers.cpp::RegisterHandlers.

#include "LevelHandlers.h"
#include "HandlerRegistry.h"
#include "HandlerUtils.h"
#include "LevelTraceHelpers_Internal.h"
#include "Editor.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "GameFramework/Actor.h"
#include "Components/PrimitiveComponent.h"
#include "CollisionQueryParams.h"
#include "CollisionShape.h"
#include "Engine/EngineTypes.h"
#include "Engine/OverlapResult.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"

namespace
{
	// The ignoreActors grammar shared with line_trace: labels; unknown labels
	// are skipped rather than failing the query (a stale label in a caller's
	// ignore list should not erase the answer to "what does this ray hit").
	void SpatialAddIgnoredActors(const TSharedPtr<FJsonObject>& Params, UWorld* World,
		FCollisionQueryParams& Query)
	{
		const TArray<TSharedPtr<FJsonValue>>* IgnoreArr = nullptr;
		if (!Params->TryGetArrayField(TEXT("ignoreActors"), IgnoreArr) || !IgnoreArr) return;
		for (const TSharedPtr<FJsonValue>& V : *IgnoreArr)
		{
			FString Label;
			if (!V.IsValid() || !V->TryGetString(Label)) continue;
			if (AActor* A = FindActorByLabel(World, Label)) Query.AddIgnoredActor(A);
		}
	}

	// Optional collision channel with the same resolution and error text as
	// line_trace, so callers can switch a query between actions without
	// learning a second grammar. Returns false only on an unknown channel.
	bool SpatialResolveChannel(const TSharedPtr<FJsonObject>& Params,
		ECollisionChannel DefaultChannel, ECollisionChannel& OutChannel, FString& OutResolvedName)
	{
		OutChannel = DefaultChannel;
		OutResolvedName = UEnum::GetDisplayValueAsText(DefaultChannel).ToString();
		const FString Requested = OptionalString(Params, TEXT("channel"));
		if (Requested.IsEmpty()) return true;
		return UEMCPTrace::ResolveTraceChannel(Requested, OutChannel, OutResolvedName);
	}

	FString SpatialUnknownChannelError(const FString& Requested)
	{
		return FString::Printf(
			TEXT("Unknown collision channel '%s'. Available channels: %s"),
			*Requested, *UEMCPTrace::DescribeTraceChannels());
	}

	// Slice Matches[Offset .. Offset+Limit) and stamp the shared pagination
	// fields onto Result. Entries were built by the caller (their shape is
	// action-specific); this only applies the window.
	void SpatialStampPage(TSharedPtr<FJsonObject> Result, const TArray<TSharedPtr<FJsonValue>>& All,
		int32 Offset, int32 Limit)
	{
		TArray<TSharedPtr<FJsonValue>> Page = All;
		const int32 Begin = FMath::Clamp(Offset, 0, Page.Num());
		if (Begin > 0) Page.RemoveAt(0, Begin);
		if (Page.Num() > Limit) Page.RemoveAt(Limit, Page.Num() - Limit);
		Result->SetArrayField(TEXT("actors"), Page);
		Result->SetNumberField(TEXT("count"), Page.Num());
		Result->SetNumberField(TEXT("total"), All.Num());
		Result->SetBoolField(TEXT("hasMore"), Offset + Page.Num() < All.Num());
	}
}

// multi_line_trace - everything a ray passes through, nearest first. Same ray
// grammar as line_trace (end, or direction+distance) plus the same channel and
// traceComplex semantics, so moving from "does this ray hit anything" to
// "everything this ray passes through" changes only the action name.
//
// A sweep terminates at the first body that blocks it, so one trace cannot see
// past a blocking hit. The traversal therefore re-traces past every hit with
// that hit's actor ignored, collecting one hit per pass; requested
// ignoreActors stay ignored throughout. Successive passes can only find hits
// farther along the ray, so the collection arrives distance-ordered. The pass
// cap is the list hard cap plus one, so total stays exact up to the cap and
// hasMore stays true past it.
TSharedPtr<FJsonValue> FLevelHandlers::MultiLineTrace(const TSharedPtr<FJsonObject>& Params)
{
	REQUIRE_EDITOR_WORLD(World);

	const FVector Start = OptionalVec3(Params, TEXT("start"));
	FVector End;
	if (Params->HasField(TEXT("end")))
	{
		End = OptionalVec3(Params, TEXT("end"));
	}
	else if (Params->HasField(TEXT("direction")))
	{
		FVector Dir = OptionalVec3(Params, TEXT("direction"));
		if (!Dir.Normalize())
		{
			return MCPError(TEXT("'direction' must be a non-zero vector"));
		}
		End = Start + Dir * OptionalNumber(Params, TEXT("distance"), 200000.0);
	}
	else
	{
		return MCPError(TEXT("Pass either 'end' (Vec3) or 'direction' (Vec3) + 'distance?'"));
	}

	const bool bTraceComplex = OptionalBool(Params, TEXT("traceComplex"), false);
	ECollisionChannel Channel = ECC_Visibility;
	FString ChannelName;
	const FString RequestedChannel = OptionalString(Params, TEXT("channel"));
	if (!SpatialResolveChannel(Params, ECC_Visibility, Channel, ChannelName))
	{
		return MCPError(SpatialUnknownChannelError(RequestedChannel));
	}

	int32 Limit = MCPPaging::DefaultLimit;
	if (auto Err = MCPOptionalLimit(Params, TEXT("maxResults"), Limit)) return Err;

	FCollisionQueryParams Query(SCENE_QUERY_STAT(MCPMultiLineTrace), bTraceComplex);
	Query.bReturnPhysicalMaterial = true;
	Query.bReturnFaceIndex = bTraceComplex;
	SpatialAddIgnoredActors(Params, World, Query);

	// One hit per pass; the hit actor is ignored for the rest of the traversal.
	// A hit with no actor (rare world geometry) cannot be ignored, so the
	// traversal stops there rather than loop.
	constexpr int32 MaxPasses = MCPPaging::MaxLimit + 1;
	TArray<FHitResult> Hits;
	for (int32 Pass = 0; Pass < MaxPasses; ++Pass)
	{
		FHitResult Hit;
		if (!World->LineTraceSingleByChannel(Hit, Start, End, Channel, Query))
		{
			break;
		}
		Hits.Add(Hit);
		AActor* HitActor = Hit.GetActor();
		if (!HitActor)
		{
			break;
		}
		Query.AddIgnoredActor(HitActor);
	}

	TArray<TSharedPtr<FJsonValue>> All;
	for (const FHitResult& Hit : Hits)
	{
		TSharedPtr<FJsonObject> Entry = MakeShared<FJsonObject>();
		UEMCPTrace::EmitHitFields(Entry, Hit);
		All.Add(MakeShared<FJsonValueObject>(Entry));
	}

	TArray<TSharedPtr<FJsonValue>> Page = All;
	if (Page.Num() > Limit) Page.RemoveAt(Limit, Page.Num() - Limit);

	auto Result = MCPSuccess();
	Result->SetBoolField(TEXT("hit"), All.Num() > 0);
	Result->SetObjectField(TEXT("start"), MCPVec3ToJsonObject(Start));
	Result->SetObjectField(TEXT("end"), MCPVec3ToJsonObject(End));
	Result->SetBoolField(TEXT("traceComplex"), bTraceComplex);
	Result->SetStringField(TEXT("channel"), ChannelName);
	Result->SetArrayField(TEXT("hits"), Page);
	Result->SetNumberField(TEXT("count"), Page.Num());
	Result->SetNumberField(TEXT("total"), All.Num());
	Result->SetBoolField(TEXT("hasMore"), Page.Num() < All.Num());
	return MCPResult(Result);
}

// overlap_query - actors whose collision body reaches into a sphere, box or
// capsule at a world point. Overlaps answer "what is here" the way traces
// answer "what is along this ray": the shape is caller-chosen, and the query
// runs on simple collision.
// An actor with several overlapping primitives reports once, naming one of
// its reached components.
TSharedPtr<FJsonValue> FLevelHandlers::OverlapQuery(const TSharedPtr<FJsonObject>& Params)
{
	REQUIRE_EDITOR_WORLD(World);

	FVector Location;
	if (auto Err = RequireVec3(Params, TEXT("location"), Location)) return Err;

	const FString Shape = OptionalString(Params, TEXT("shape"), TEXT("sphere")).ToLower();
	FCollisionShape Collision;
	if (Shape == TEXT("sphere"))
	{
		double Radius = 0.0;
		if (!Params->TryGetNumberField(TEXT("radius"), Radius) || Radius <= 0.0)
		{
			return MCPError(TEXT("shape 'sphere' requires a positive 'radius' in cm"));
		}
		Collision = FCollisionShape::MakeSphere(static_cast<float>(Radius));
	}
	else if (Shape == TEXT("box"))
	{
		const TSharedPtr<FJsonObject>* ExtentObj = nullptr;
		FVector Extent = FVector::ZeroVector;
		if (!Params->TryGetObjectField(TEXT("extent"), ExtentObj) || !ExtentObj || !ExtentObj->IsValid() ||
			!ReadVec3Fields(*ExtentObj, Extent) || Extent.IsZero())
		{
			return MCPError(TEXT("shape 'box' requires 'extent' as {x,y,z} half-extents in cm"));
		}
		Collision = FCollisionShape::MakeBox(Extent);
	}
	else if (Shape == TEXT("capsule"))
	{
		double Radius = 0.0;
		double HalfHeight = 0.0;
		if (!Params->TryGetNumberField(TEXT("radius"), Radius) || Radius <= 0.0 ||
			!Params->TryGetNumberField(TEXT("halfHeight"), HalfHeight) || HalfHeight <= 0.0)
		{
			return MCPError(TEXT("shape 'capsule' requires positive 'radius' and 'halfHeight' in cm"));
		}
		Collision = FCollisionShape::MakeCapsule(static_cast<float>(Radius), static_cast<float>(HalfHeight));
	}
	else
	{
		return MCPError(FString::Printf(
			TEXT("Parameter 'shape' must be sphere, box or capsule, got '%s'"), *Shape));
	}

	// Overlaps default to WorldStatic (level geometry) rather than Visibility
	// (editor picking): a caller asking what occupies a point is usually
	// asking about the static scene.
	ECollisionChannel Channel = ECC_WorldStatic;
	FString ChannelName;
	const FString RequestedChannel = OptionalString(Params, TEXT("channel"));
	if (!SpatialResolveChannel(Params, ECC_WorldStatic, Channel, ChannelName))
	{
		return MCPError(SpatialUnknownChannelError(RequestedChannel));
	}

	FCollisionQueryParams Query(SCENE_QUERY_STAT(MCPOverlapQuery), /*bTraceComplex*/ false);
	SpatialAddIgnoredActors(Params, World, Query);

	TArray<FOverlapResult> Overlaps;
	World->OverlapMultiByChannel(Overlaps, Location, FQuat::Identity, Channel, Collision, Query);

	// One entry per actor. OverlapMulti reports per component, so a cube whose
	// mesh and collision both register would otherwise list twice.
	TSet<AActor*> SeenActors;
	TArray<TSharedPtr<FJsonValue>> All;
	for (const FOverlapResult& Overlap : Overlaps)
	{
		AActor* Actor = Overlap.GetActor();
		if (!Actor || SeenActors.Contains(Actor)) continue;
		SeenActors.Add(Actor);

		TSharedPtr<FJsonObject> Entry = MakeShared<FJsonObject>();
		Entry->SetStringField(TEXT("label"), Actor->GetActorLabel());
		Entry->SetStringField(TEXT("class"), Actor->GetClass()->GetName());
		if (UPrimitiveComponent* Comp = Overlap.GetComponent())
		{
			Entry->SetStringField(TEXT("component"), Comp->GetName());
			Entry->SetStringField(TEXT("componentClass"), Comp->GetClass()->GetName());
		}
		Entry->SetObjectField(TEXT("location"), MCPVec3ToJsonObject(Actor->GetActorLocation()));
		Entry->SetNumberField(TEXT("distance"), FVector::Dist(Location, Actor->GetActorLocation()));
		All.Add(MakeShared<FJsonValueObject>(Entry));
	}

	int32 Limit = MCPPaging::DefaultLimit;
	if (auto Err = MCPOptionalLimit(Params, TEXT("maxResults"), Limit)) return Err;
	int32 Offset = 0;
	if (auto Err = MCPOptionalOffset(Params, TEXT("offset"), Offset)) return Err;

	auto Result = MCPSuccess();
	Result->SetStringField(TEXT("shape"), Shape);
	Result->SetObjectField(TEXT("location"), MCPVec3ToJsonObject(Location));
	Result->SetStringField(TEXT("channel"), ChannelName);
	SpatialStampPage(Result, All, Offset, Limit);
	return MCPResult(Result);
}

// nearest_actors - actors around a point, closest pivot first. Membership is
// decided by body overlap (a tall actor leans into the radius even when its
// pivot sits outside it) and the sort is by pivot distance, which is what a
// caller snapping to "the closest thing" places from.
TSharedPtr<FJsonValue> FLevelHandlers::NearestActors(const TSharedPtr<FJsonObject>& Params)
{
	REQUIRE_EDITOR_WORLD(World);

	FVector Location;
	if (auto Err = RequireVec3(Params, TEXT("location"), Location)) return Err;

	double RadiusValue = 5000.0;
	if (Params->HasField(TEXT("radius")) &&
		(!Params->TryGetNumberField(TEXT("radius"), RadiusValue) || RadiusValue <= 0.0))
	{
		return MCPError(TEXT("Parameter 'radius' must be a positive number in cm"));
	}
	const double Radius = FMath::Clamp(RadiusValue, 1.0, 10000000.0);

	// classFilter resolves exactly like get_actors_by_class: a short native
	// name, a /Script path or a Blueprint path for IsA matching, falling back
	// to substring matching when nothing resolves.
	const FString ClassFilter = OptionalString(Params, TEXT("classFilter"));
	UClass* TargetClass = nullptr;
	if (!ClassFilter.IsEmpty())
	{
		TargetClass = FindClassByShortName(ClassFilter);
		if (!TargetClass) TargetClass = LoadClass<UObject>(nullptr, *ClassFilter);
		if (!TargetClass) TargetClass = LoadObject<UClass>(nullptr, *ClassFilter);
		if (!TargetClass && !ClassFilter.EndsWith(TEXT("_C")) && ClassFilter.StartsWith(TEXT("/")))
		{
			TargetClass = LoadObject<UClass>(nullptr, *(ClassFilter + TEXT("_C")));
		}
	}
	const FString TagFilter = OptionalString(Params, TEXT("tag"));

	FCollisionObjectQueryParams ObjectParams(FCollisionObjectQueryParams::AllObjects);
	FCollisionShape Collision = FCollisionShape::MakeSphere(static_cast<float>(Radius));
	TArray<FOverlapResult> Overlaps;
	World->OverlapMultiByObjectType(Overlaps, Location, FQuat::Identity, ObjectParams, Collision);

	struct FNearestHit
	{
		AActor* Actor = nullptr;
		double Distance = 0.0;
	};
	TSet<AActor*> SeenActors;
	TArray<FNearestHit> Found;
	for (const FOverlapResult& Overlap : Overlaps)
	{
		AActor* Actor = Overlap.GetActor();
		if (!Actor || SeenActors.Contains(Actor)) continue;
		SeenActors.Add(Actor);
		if (TargetClass && !Actor->IsA(TargetClass)) continue;
		if (!TargetClass && !ClassFilter.IsEmpty() &&
			!Actor->GetClass()->GetName().Contains(ClassFilter)) continue;
		if (!TagFilter.IsEmpty() && !Actor->Tags.Contains(FName(*TagFilter))) continue;
		Found.Add({Actor, FVector::Dist(Location, Actor->GetActorLocation())});
	}
	Found.Sort([](const FNearestHit& A, const FNearestHit& B) { return A.Distance < B.Distance; });

	TArray<TSharedPtr<FJsonValue>> All;
	All.Reserve(Found.Num());
	for (const FNearestHit& Hit : Found)
	{
		TSharedPtr<FJsonObject> Entry = MakeShared<FJsonObject>();
		Entry->SetStringField(TEXT("label"), Hit.Actor->GetActorLabel());
		Entry->SetStringField(TEXT("class"), Hit.Actor->GetClass()->GetName());
		Entry->SetObjectField(TEXT("location"), MCPVec3ToJsonObject(Hit.Actor->GetActorLocation()));
		Entry->SetNumberField(TEXT("distance"), Hit.Distance);
		All.Add(MakeShared<FJsonValueObject>(Entry));
	}

	int32 Limit = MCPPaging::DefaultLimit;
	if (auto Err = MCPOptionalLimit(Params, TEXT("maxResults"), Limit)) return Err;
	int32 Offset = 0;
	if (auto Err = MCPOptionalOffset(Params, TEXT("offset"), Offset)) return Err;

	auto Result = MCPSuccess();
	Result->SetObjectField(TEXT("location"), MCPVec3ToJsonObject(Location));
	Result->SetNumberField(TEXT("radius"), Radius);
	SpatialStampPage(Result, All, Offset, Limit);
	if (!ClassFilter.IsEmpty() && !TargetClass)
	{
		Result->SetStringField(TEXT("note"),
			TEXT("classFilter did not resolve to a loaded UClass; fell back to name-substring matching."));
	}
	return MCPResult(Result);
}

// get_actors_in_volume - actors whose bounds reach into a region, named either
// as a volume actor (its bounds delimit the query) or as a {min,max} box.
// Bounds-of-bounds matching on purpose: it answers for volumes, lights and
// any other actor a component overlap would miss, and it never lists the
// queried volume itself. Actors without spatial presence (level scripts,
// info actors) report a zero box at the origin and are skipped.
TSharedPtr<FJsonValue> FLevelHandlers::GetActorsInVolume(const TSharedPtr<FJsonObject>& Params)
{
	REQUIRE_EDITOR_WORLD(World);

	FBox Region(ForceInit);
	AActor* VolumeActor = nullptr;
	if (Params->HasField(TEXT("volumeLabel")))
	{
		FString VolumeLabel;
		if (auto Err = RequireString(Params, TEXT("volumeLabel"), VolumeLabel)) return Err;
		VolumeActor = FindActorByLabel(World, VolumeLabel);
		if (!VolumeActor)
		{
			return MCPError(FString::Printf(TEXT("Actor not found: %s"), *VolumeLabel));
		}
		FVector Origin = FVector::ZeroVector;
		FVector Extent = FVector::ZeroVector;
		VolumeActor->GetActorBounds(/*bOnlyCollidingComponents*/ false, Origin, Extent);
		Region = FBox::BuildAABB(Origin, Extent);
	}
	else if (Params->HasField(TEXT("box")))
	{
		const TSharedPtr<FJsonObject>* BoxObj = nullptr;
		FVector Min = FVector::ZeroVector;
		FVector Max = FVector::ZeroVector;
		if (!Params->TryGetObjectField(TEXT("box"), BoxObj) || !BoxObj || !BoxObj->IsValid())
		{
			return MCPError(TEXT("Parameter 'box' must be an object with 'min' and 'max' {x,y,z} points"));
		}
		const TSharedPtr<FJsonObject>* MinObj = nullptr;
		const TSharedPtr<FJsonObject>* MaxObj = nullptr;
		if (!(*BoxObj)->TryGetObjectField(TEXT("min"), MinObj) || !MinObj || !MinObj->IsValid() || !ReadVec3Fields(*MinObj, Min) ||
			!(*BoxObj)->TryGetObjectField(TEXT("max"), MaxObj) || !MaxObj || !MaxObj->IsValid() || !ReadVec3Fields(*MaxObj, Max))
		{
			return MCPError(TEXT("Parameter 'box' needs both 'min' and 'max' as {x,y,z} points"));
		}
		if (Min.X > Max.X || Min.Y > Max.Y || Min.Z > Max.Z)
		{
			return MCPError(TEXT("Parameter 'box' must satisfy min <= max on every axis"));
		}
		Region = FBox(Min, Max);
	}
	else
	{
		return MCPError(TEXT("Pass 'volumeLabel' (a volume actor's label) or 'box' ({min,max}) to delimit the query"));
	}

	TArray<AActor*> Matches;
	for (TActorIterator<AActor> It(World); It; ++It)
	{
		AActor* Actor = *It;
		if (!Actor || Actor == VolumeActor) continue;
		FVector Origin = FVector::ZeroVector;
		FVector Extent = FVector::ZeroVector;
		Actor->GetActorBounds(/*bOnlyCollidingComponents*/ false, Origin, Extent);
		if (Extent.IsNearlyZero()) continue;
		if (!Region.Intersect(FBox::BuildAABB(Origin, Extent))) continue;
		Matches.Add(Actor);
	}

	TArray<TSharedPtr<FJsonValue>> All;
	All.Reserve(Matches.Num());
	for (AActor* Actor : Matches)
	{
		TSharedPtr<FJsonObject> Entry = MakeShared<FJsonObject>();
		Entry->SetStringField(TEXT("label"), Actor->GetActorLabel());
		Entry->SetStringField(TEXT("class"), Actor->GetClass()->GetName());
		Entry->SetObjectField(TEXT("location"), MCPVec3ToJsonObject(Actor->GetActorLocation()));
		All.Add(MakeShared<FJsonValueObject>(Entry));
	}

	int32 Limit = MCPPaging::DefaultLimit;
	if (auto Err = MCPOptionalLimit(Params, TEXT("maxResults"), Limit)) return Err;
	int32 Offset = 0;
	if (auto Err = MCPOptionalOffset(Params, TEXT("offset"), Offset)) return Err;

	auto Result = MCPSuccess();
	if (VolumeActor) Result->SetStringField(TEXT("volumeLabel"), VolumeActor->GetActorLabel());
	Result->SetObjectField(TEXT("min"), MCPVec3ToJsonObject(Region.Min));
	Result->SetObjectField(TEXT("max"), MCPVec3ToJsonObject(Region.Max));
	SpatialStampPage(Result, All, Offset, Limit);
	return MCPResult(Result);
}

// measure_distance - the span between two endpoints, each an actor label or a
// {x,y,z} point. Reports the euclidean distance along with its horizontal
// (XY) and vertical (Z) splits, since level layout questions are usually
// about one of the two rather than the slant line.
TSharedPtr<FJsonValue> FLevelHandlers::MeasureDistance(const TSharedPtr<FJsonObject>& Params)
{
	REQUIRE_EDITOR_WORLD(World);

	const TSharedPtr<FJsonValue> AValue = Params->TryGetField(TEXT("a"));
	const TSharedPtr<FJsonValue> BValue = Params->TryGetField(TEXT("b"));
	if (!AValue.IsValid() || !BValue.IsValid())
	{
		return MCPError(TEXT("Pass 'a' and 'b' - each an actor label (string) or a {x,y,z} point"));
	}

	auto ResolveEndpoint = [World](const TSharedPtr<FJsonValue>& Value, FVector& OutPoint, FString& OutError) -> bool
	{
		if (Value->Type == EJson::String)
		{
			const FString Label = Value->AsString();
			AActor* Actor = FindActorByLabel(World, Label);
			if (!Actor)
			{
				OutError = FString::Printf(TEXT("Actor not found: %s"), *Label);
				return false;
			}
			OutPoint = Actor->GetActorLocation();
			return true;
		}
		if (Value->Type == EJson::Object)
		{
			if (!ReadVec3Fields(Value->AsObject(), OutPoint))
			{
				OutError = TEXT("Point endpoints must carry {x,y,z} fields");
				return false;
			}
			return true;
		}
		OutError = TEXT("Each endpoint must be an actor label (string) or a {x,y,z} point");
		return false;
	};

	FVector A = FVector::ZeroVector;
	FVector B = FVector::ZeroVector;
	FString Error;
	if (!ResolveEndpoint(AValue, A, Error)) return MCPError(Error);
	if (!ResolveEndpoint(BValue, B, Error)) return MCPError(Error);

	auto Result = MCPSuccess();
	Result->SetNumberField(TEXT("distance"), FVector::Dist(A, B));
	Result->SetNumberField(TEXT("horizontalDistance"), FVector::Dist2D(A, B));
	Result->SetNumberField(TEXT("heightDifference"), B.Z - A.Z);
	Result->SetObjectField(TEXT("aPoint"), MCPVec3ToJsonObject(A));
	Result->SetObjectField(TEXT("bPoint"), MCPVec3ToJsonObject(B));
	return MCPResult(Result);
}
