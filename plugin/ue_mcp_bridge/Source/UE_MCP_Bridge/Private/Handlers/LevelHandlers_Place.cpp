// Portions adapted from Monolith (MIT, github.com/tumourlove/monolith).
// Level placement actions: duplicate_actor, align_actors, randomize_transforms.
// Translation-unit partition of FLevelHandlers - registration stays in
// LevelHandlers.cpp::RegisterHandlers.

#include "LevelHandlers.h"
#include "HandlerRegistry.h"
#include "HandlerUtils.h"
#include "Editor.h"
#include "Subsystems/EditorActorSubsystem.h"
#include "ScopedTransaction.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "EngineUtils.h"
#include "Math/RandomStream.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"

namespace
{
	// [min, max] numeric pair under Params[Field]. An absent field is fine and
	// leaves the channel untouched (defaults pass through unchanged); a present
	// but malformed field is an error, so a bad request never half-applies.
	bool PlaceParseRangePair(const TSharedPtr<FJsonObject>& Params, const TCHAR* Field,
		double& OutMin, double& OutMax, FString& OutError)
	{
		OutMin = 0.0;
		OutMax = 0.0;
		if (!Params->HasField(Field))
		{
			return true;
		}
		const TArray<TSharedPtr<FJsonValue>>* Arr = nullptr;
		if (!Params->TryGetArrayField(Field, Arr) || !Arr || Arr->Num() != 2)
		{
			OutError = FString::Printf(TEXT("Parameter '%s' must be a [min, max] array of two numbers"), Field);
			return false;
		}
		double Values[2] = { 0.0, 0.0 };
		for (int32 Index = 0; Index < 2; ++Index)
		{
			if (!(*Arr)[Index].IsValid() || (*Arr)[Index]->Type != EJson::Number)
			{
				OutError = FString::Printf(TEXT("Parameter '%s' must be a [min, max] array of two numbers"), Field);
				return false;
			}
			Values[Index] = (*Arr)[Index]->AsNumber();
		}
		if (Values[0] > Values[1])
		{
			OutError = FString::Printf(TEXT("Parameter '%s' needs min <= max, got [%g, %g]"), Field, Values[0], Values[1]);
			return false;
		}
		OutMin = Values[0];
		OutMax = Values[1];
		return true;
	}
}

// duplicate_actor - duplicate one actor (with any attached hierarchy) through
// the editor's own duplicate path: the copies keep the source's class and
// properties and are placed into the source's own level, so duplicating an
// actor that lives in a sub-level does not move the copies into the current
// level. Unlike the raw editor command this does not touch the selection.
TSharedPtr<FJsonValue> FLevelHandlers::DuplicateActor(const TSharedPtr<FJsonObject>& Params)
{
	FString ActorLabel;
	if (auto Err = RequireString(Params, TEXT("actorLabel"), ActorLabel)) return Err;
	REQUIRE_EDITOR_WORLD(World);

	AActor* Source = FindActorByLabel(World, ActorLabel);
	if (!Source)
	{
		return MCPError(FString::Printf(TEXT("Actor not found: %s"), *ActorLabel));
	}

	const FString NewLabel = OptionalString(Params, TEXT("newLabel"));
	if (!NewLabel.IsEmpty())
	{
		if (auto Existing = MCPCheckActorLabelExists(World, NewLabel, TEXT("error"), TEXT("Duplicate label")))
		{
			return Existing;
		}
	}

	const FVector Offset = OptionalVec3(Params, TEXT("offset"), FVector::ZeroVector);

	UEditorActorSubsystem* ActorSubsystem = GEditor ? GEditor->GetEditorSubsystem<UEditorActorSubsystem>() : nullptr;
	if (!ActorSubsystem)
	{
		return MCPError(TEXT("Editor actor subsystem not available"));
	}

	// The engine's duplicate path copies exactly the actors it is handed: an
	// attached child's Outer is its level rather than the parent, so it is
	// never swept up as an inner object of the export. Hand it the whole
	// attached hierarchy in one call instead; the paste importer re-maps the
	// copies' attach parents onto each other, and PasteActors offsets only the
	// root of each pasted hierarchy, so the copies keep their relative layout
	// and travel with the offset as one piece.
	TArray<AActor*> ToDuplicate;
	ToDuplicate.Add(Source);
	TArray<AActor*> SourceChildren;
	Source->GetAttachedActors(SourceChildren, /*bResetArray*/ true, /*bRecursivelyIncludeAttachedActors*/ true);
	ToDuplicate.Append(SourceChildren);

	// LevelOverride pins every copy to the source's level; the engine command
	// would otherwise paste into the world's current level.
	UEditorActorSubsystem::FActorDuplicateParameters DuplicateParams;
	DuplicateParams.LevelOverride = Source->GetLevel();

	// One undo step for the paste, the attach fixup and the relabel below.
	FScopedTransaction Transaction(FText::FromString(TEXT("Duplicate actor")));

	TArray<AActor*> NewActors = ActorSubsystem->DuplicateActors(ToDuplicate, World, Offset, DuplicateParams);
	if (NewActors.Num() == 0)
	{
		return MCPError(FString::Printf(TEXT("Failed to duplicate actor: %s"), *ActorLabel));
	}

	// The root of the pasted hierarchy: the copy whose attach parent is not
	// itself a copy. The source goes first in the export order, so the first
	// pasted actor normally is it; the scan only guards a re-ordering.
	AActor* Duplicate = nullptr;
	for (AActor* Candidate : NewActors)
	{
		AActor* AttachParent = Candidate->GetAttachParentActor();
		if (!AttachParent || !NewActors.Contains(AttachParent))
		{
			Duplicate = Candidate;
			break;
		}
	}
	if (!Duplicate)
	{
		Duplicate = NewActors[0];
	}

	// Attachment fixup: when the import resolved a copy's attach reference by
	// name it lands on the ORIGINAL counterpart instead of the pasted one,
	// and PasteActors then re-attaches it to the original after offsetting.
	// Move those onto the copy of their real parent; KeepWorld keeps the
	// offset the paste already applied.
	if (SourceChildren.Num() > 0 && NewActors.Num() == ToDuplicate.Num())
	{
		TMap<AActor*, AActor*> CopyOf;
		for (int32 Index = 0; Index < ToDuplicate.Num(); ++Index)
		{
			CopyOf.Add(ToDuplicate[Index], NewActors[Index]);
		}
		CopyOf.Add(Source, Duplicate);
		for (int32 Index = 1; Index < ToDuplicate.Num(); ++Index)
		{
			AActor* Copy = NewActors[Index];
			AActor* IntendedParent = CopyOf.FindRef(ToDuplicate[Index]->GetAttachParentActor());
			if (IntendedParent && Copy->GetAttachParentActor() != IntendedParent)
			{
				Copy->AttachToActor(IntendedParent, FAttachmentTransformRules::KeepWorldTransform);
			}
		}
	}

	if (!NewLabel.IsEmpty())
	{
		Duplicate->SetActorLabel(NewLabel);
	}

	const FString DuplicateLabel = Duplicate->GetActorLabel();

	auto Result = MCPSuccess();
	MCPSetCreated(Result);
	Result->SetStringField(TEXT("actorLabel"), DuplicateLabel);
	Result->SetStringField(TEXT("originalLabel"), Source->GetActorLabel());
	Result->SetStringField(TEXT("actorClass"), Duplicate->GetClass()->GetName());
	Result->SetObjectField(TEXT("location"), MCPVec3ToJsonObject(Duplicate->GetActorLocation()));
	Result->SetObjectField(TEXT("rotation"), MCPRotatorToJsonObject(Duplicate->GetActorRotation()));
	Result->SetObjectField(TEXT("scale"), MCPVec3ToJsonObject(Duplicate->GetActorScale3D()));

	// Copies of attached children, when the source carried a hierarchy. They
	// are separate actors the caller may want to address.
	TArray<TSharedPtr<FJsonValue>> ChildLabels;
	for (AActor* Copy : NewActors)
	{
		if (Copy != Duplicate)
		{
			ChildLabels.Add(MakeShared<FJsonValueString>(Copy->GetActorLabel()));
		}
	}
	if (ChildLabels.Num() > 0)
	{
		Result->SetArrayField(TEXT("children"), ChildLabels);
	}

	// Deleting the copy undoes the call; when children were duplicated they
	// are separate actors and need their own deletes.
	TSharedPtr<FJsonObject> Payload = MakeShared<FJsonObject>();
	Payload->SetStringField(TEXT("actorLabel"), DuplicateLabel);
	MCPSetRollback(Result, TEXT("delete_actor"), Payload);

	return MCPResult(Result);
}

// align_actors - move the pivots of two or more actors onto a common value
// along one axis (min/max/center) or re-space them evenly across the span
// they already cover (distribute; the two extremes stay pinned). Every label
// resolves before anything moves, so a list with one miss cannot half-align
// the actors that did match. The other two axes are never touched.
TSharedPtr<FJsonValue> FLevelHandlers::AlignActors(const TSharedPtr<FJsonObject>& Params)
{
	const TArray<TSharedPtr<FJsonValue>>* LabelsArr = nullptr;
	if (!Params->TryGetArrayField(TEXT("actorLabels"), LabelsArr) || !LabelsArr || LabelsArr->Num() < 2)
	{
		return MCPError(TEXT("Parameter 'actorLabels' must list at least two actors to align"));
	}

	const FString AxisStr = OptionalString(Params, TEXT("axis")).ToUpper();
	int32 AxisIndex = -1;
	if (AxisStr == TEXT("X")) AxisIndex = 0;
	else if (AxisStr == TEXT("Y")) AxisIndex = 1;
	else if (AxisStr == TEXT("Z")) AxisIndex = 2;
	else
	{
		return MCPError(FString::Printf(TEXT("Parameter 'axis' must be X, Y or Z, got '%s'"), *AxisStr));
	}

	const FString ModeStr = OptionalString(Params, TEXT("mode")).ToLower();
	if (ModeStr != TEXT("min") && ModeStr != TEXT("max") && ModeStr != TEXT("center") && ModeStr != TEXT("distribute"))
	{
		return MCPError(FString::Printf(TEXT("Parameter 'mode' must be min, max, center or distribute, got '%s'"), *ModeStr));
	}

	REQUIRE_EDITOR_WORLD(World);

	TArray<AActor*> Actors;
	Actors.Reserve(LabelsArr->Num());
	for (const TSharedPtr<FJsonValue>& Value : *LabelsArr)
	{
		const FString Label = Value.IsValid() ? Value->AsString() : FString();
		AActor* Actor = FindActorByLabel(World, Label);
		if (!Actor)
		{
			return MCPError(FString::Printf(TEXT("Actor not found: %s"), *Label));
		}
		Actors.Add(Actor);
	}

	auto GetAxisValue = [AxisIndex](const FVector& V)
	{
		return AxisIndex == 0 ? V.X : (AxisIndex == 1 ? V.Y : V.Z);
	};
	auto SetAxisValue = [AxisIndex](FVector& V, double Value)
	{
		if (AxisIndex == 0) V.X = Value;
		else if (AxisIndex == 1) V.Y = Value;
		else V.Z = Value;
	};

	double MinVal = TNumericLimits<double>::Max();
	double MaxVal = TNumericLimits<double>::Lowest();
	double Sum = 0.0;
	for (const AActor* Actor : Actors)
	{
		const double Value = GetAxisValue(Actor->GetActorLocation());
		MinVal = FMath::Min(MinVal, Value);
		MaxVal = FMath::Max(MaxVal, Value);
		Sum += Value;
	}

	FScopedTransaction Transaction(FText::FromString(TEXT("Align actors")));

	TArray<TSharedPtr<FJsonValue>> ActorResults;
	if (ModeStr == TEXT("distribute"))
	{
		// Sort by the current axis value and re-space evenly between the two
		// extremes, so the visual order never shuffles.
		struct FSortedActor
		{
			AActor* Actor = nullptr;
			double AxisValue = 0.0;
		};
		TArray<FSortedActor> Sorted;
		Sorted.Reserve(Actors.Num());
		for (AActor* Actor : Actors)
		{
			Sorted.Add({Actor, GetAxisValue(Actor->GetActorLocation())});
		}
		Sorted.Sort([](const FSortedActor& Lhs, const FSortedActor& Rhs) { return Lhs.AxisValue < Rhs.AxisValue; });

		const int32 Count = Sorted.Num();
		for (int32 Index = 0; Index < Count; ++Index)
		{
			AActor* Actor = Sorted[Index].Actor;
			Actor->Modify();
			FVector Location = Actor->GetActorLocation();
			SetAxisValue(Location, Count > 1 ? MinVal + (MaxVal - MinVal) * Index / (Count - 1) : MinVal);
			Actor->SetActorLocation(Location);

			TSharedPtr<FJsonObject> Entry = MakeShared<FJsonObject>();
			Entry->SetStringField(TEXT("label"), Actor->GetActorLabel());
			Entry->SetObjectField(TEXT("location"), MCPVec3ToJsonObject(Actor->GetActorLocation()));
			ActorResults.Add(MakeShared<FJsonValueObject>(Entry));
		}
	}
	else
	{
		const double Target = ModeStr == TEXT("min") ? MinVal : ModeStr == TEXT("max") ? MaxVal : Sum / Actors.Num();
		for (AActor* Actor : Actors)
		{
			Actor->Modify();
			FVector Location = Actor->GetActorLocation();
			SetAxisValue(Location, Target);
			Actor->SetActorLocation(Location);

			TSharedPtr<FJsonObject> Entry = MakeShared<FJsonObject>();
			Entry->SetStringField(TEXT("label"), Actor->GetActorLabel());
			Entry->SetObjectField(TEXT("location"), MCPVec3ToJsonObject(Actor->GetActorLocation()));
			ActorResults.Add(MakeShared<FJsonValueObject>(Entry));
		}
	}

	auto Result = MCPSuccess();
	MCPSetUpdated(Result);
	Result->SetStringField(TEXT("axis"), AxisStr);
	Result->SetStringField(TEXT("mode"), ModeStr);
	Result->SetNumberField(TEXT("aligned"), ActorResults.Num());
	Result->SetArrayField(TEXT("actors"), ActorResults);
	return MCPResult(Result);
}

// randomize_transforms - deterministically scatter actors: each actor gets a
// random XY offset magnitude, an additive yaw and a uniform scale factor,
// drawn in actor-list order from one seeded FRandomStream, so the same seed
// reproduces the same scatter exactly (which is what makes seed-sweeps
// reproducible). Every range is optional; a channel without a range is left
// untouched rather than surprise-randomized.
TSharedPtr<FJsonValue> FLevelHandlers::RandomizeTransforms(const TSharedPtr<FJsonObject>& Params)
{
	const TArray<TSharedPtr<FJsonValue>>* LabelsArr = nullptr;
	if (!Params->TryGetArrayField(TEXT("actorLabels"), LabelsArr) || !LabelsArr || LabelsArr->Num() == 0)
	{
		return MCPError(TEXT("Parameter 'actorLabels' must list the actors to scatter"));
	}

	double OffsetMin = 0.0, OffsetMax = 0.0;
	double YawMin = 0.0, YawMax = 0.0;
	double ScaleMin = 1.0, ScaleMax = 1.0;
	const bool bScatterLocation = Params->HasField(TEXT("locationRange"));
	const bool bScatterYaw = Params->HasField(TEXT("rotationRange"));
	const bool bScatterScale = Params->HasField(TEXT("scaleRange"));
	FString RangeError;
	if (!PlaceParseRangePair(Params, TEXT("locationRange"), OffsetMin, OffsetMax, RangeError))
	{
		return MCPError(RangeError);
	}
	if (!PlaceParseRangePair(Params, TEXT("rotationRange"), YawMin, YawMax, RangeError))
	{
		return MCPError(RangeError);
	}
	if (!PlaceParseRangePair(Params, TEXT("scaleRange"), ScaleMin, ScaleMax, RangeError))
	{
		return MCPError(RangeError);
	}

	// Clamp as double first: a seed beyond the int32 range must saturate, not
	// wrap into an unrelated value.
	double SeedValue = 0.0;
	Params->TryGetNumberField(TEXT("seed"), SeedValue);
	const int32 Seed = static_cast<int32>(FMath::Clamp(SeedValue,
		static_cast<double>(TNumericLimits<int32>::Lowest()), static_cast<double>(TNumericLimits<int32>::Max())));

	REQUIRE_EDITOR_WORLD(World);

	TArray<AActor*> Actors;
	Actors.Reserve(LabelsArr->Num());
	for (const TSharedPtr<FJsonValue>& Value : *LabelsArr)
	{
		const FString Label = Value.IsValid() ? Value->AsString() : FString();
		AActor* Actor = FindActorByLabel(World, Label);
		if (!Actor)
		{
			return MCPError(FString::Printf(TEXT("Actor not found: %s"), *Label));
		}
		Actors.Add(Actor);
	}

	FScopedTransaction Transaction(FText::FromString(TEXT("Randomize actor transforms")));
	FRandomStream Random(Seed);

	TArray<TSharedPtr<FJsonValue>> ActorResults;
	for (AActor* Actor : Actors)
	{
		const FVector OriginalLocation = Actor->GetActorLocation();
		const FRotator OriginalRotation = Actor->GetActorRotation();
		const FVector OriginalScale = Actor->GetActorScale3D();
		Actor->Modify();

		// XY-plane offset: random magnitude from the range at a random angle.
		if (bScatterLocation)
		{
			const double Magnitude = Random.FRandRange(OffsetMin, OffsetMax);
			const double Angle = Random.FRandRange(0.0, 360.0);
			const FVector Offset(
				Magnitude * FMath::Cos(FMath::DegreesToRadians(Angle)),
				Magnitude * FMath::Sin(FMath::DegreesToRadians(Angle)),
				0.0);
			Actor->SetActorLocation(OriginalLocation + Offset);
		}

		if (bScatterYaw)
		{
			Actor->SetActorRotation(FRotator(
				OriginalRotation.Pitch,
				OriginalRotation.Yaw + Random.FRandRange(YawMin, YawMax),
				OriginalRotation.Roll));
		}

		if (bScatterScale)
		{
			Actor->SetActorScale3D(OriginalScale * Random.FRandRange(ScaleMin, ScaleMax));
		}

		// Report what the world holds now, not what was drawn.
		TSharedPtr<FJsonObject> Entry = MakeShared<FJsonObject>();
		Entry->SetStringField(TEXT("label"), Actor->GetActorLabel());
		Entry->SetObjectField(TEXT("location"), MCPVec3ToJsonObject(Actor->GetActorLocation()));
		Entry->SetObjectField(TEXT("rotation"), MCPRotatorToJsonObject(Actor->GetActorRotation()));
		Entry->SetObjectField(TEXT("scale"), MCPVec3ToJsonObject(Actor->GetActorScale3D()));
		ActorResults.Add(MakeShared<FJsonValueObject>(Entry));
	}

	auto Result = MCPSuccess();
	MCPSetUpdated(Result);
	Result->SetNumberField(TEXT("seed"), Seed);
	Result->SetNumberField(TEXT("modifiedCount"), ActorResults.Num());
	Result->SetArrayField(TEXT("actors"), ActorResults);
	return MCPResult(Result);
}
