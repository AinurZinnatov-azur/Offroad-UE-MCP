// add_control_rig_track, list_control_rig_controls and the FindSequence-
// ControlRig helper they share (phase 2, task 2 of the Monolith port plan).
//
// The track is created through the engine's own
// UControlRigSequencerEditorLibrary::FindOrCreateControlRigTrack so binding,
// track and Control Rig come out the same shape the UI produces. That call
// creates the rig with an EMPTY object binding (ControlRigSequencerEditor-
// Library.cpp:258), which leaves an FK rig with zero controls - the rig
// builds its controls from the bound skeletal mesh component
// (FKControlRig.cpp:280-299). The handler binds the actor afterwards, the
// same way the editor's own bake and evaluation paths do
// (ControlRigSequencerEditorLibrary.cpp:1271-1278,
// MovieSceneControlRigParameterTemplate.cpp:1255-1270), so the track works
// and the response reports the controls the rig really has.
//
// The sequence does NOT need to be open in Sequencer: FindOrCreateControlRig-
// Track guards every UI notification behind SharedSequencer.IsValid()
// (ControlRigSequencerEditorLibrary.cpp:266,287), and GetSequencerFromAsset
// is null-safe (UObjectBaseUtility.cpp:36,57). Two side effects remain and
// are noted in the report: an error log when no sequence is open
// (ControlRigSequencerEditorLibrary.cpp:200) and an unconditional activation
// of the Control Rig editor mode (:296-306).

#include "SequencerHandlers.h"

#include "HandlerUtils.h"

#include "ScopedTransaction.h"
#include "Editor.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "Components/SkeletalMeshComponent.h"
#include "LevelSequence.h"
#include "LevelSequenceEditorBlueprintLibrary.h"
#include "MovieScene.h"
#include "MovieSceneTrack.h"
#include "MovieSceneBindingProxy.h"
#include "ControlRig.h"
#include "ControlRigBlueprint.h"
#include "ControlRigObjectBinding.h"
#include "ControlRigSequencerEditorLibrary.h"
#include "IControlRigObjectBinding.h"
#include "Rigs/FKControlRig.h"
#include "Rigs/RigHierarchy.h"
#include "Rigs/RigHierarchyElements.h"
#include "Sequencer/MovieSceneControlRigParameterTrack.h"
#include "UObject/ReflectedTypeAccessors.h"

namespace
{
	// Resolve the controlRigClass param: "FKControlRig" (case-insensitive)
	// selects the engine's FK rig, anything else is an object path to a Control
	// Rig Blueprint asset whose generated class the rig is created from
	// (UControlRigBlueprint::GetControlRigClass, ControlRigBlueprint.cpp:155).
	UClass* ResolveControlRigClass(const FString& ControlRigClassParam, FString& Err)
	{
		if (ControlRigClassParam.Equals(TEXT("FKControlRig"), ESearchCase::IgnoreCase))
		{
			return UFKControlRig::StaticClass();
		}
		UControlRigBlueprint* Blueprint = LoadAssetByPath<UControlRigBlueprint>(ControlRigClassParam);
		if (!Blueprint)
		{
			Err = FString::Printf(
				TEXT("'controlRigClass' '%s' is not 'FKControlRig' and no Control Rig Blueprint loaded from that path"),
				*ControlRigClassParam);
			return nullptr;
		}
		UClass* RigClass = Blueprint->GetControlRigClass();
		if (!RigClass || !RigClass->IsChildOf(UControlRig::StaticClass()))
		{
			Err = FString::Printf(
				TEXT("'%s' is not a Control Rig Blueprint (its generated class is not a UControlRig subclass)"),
				*ControlRigClassParam);
			return nullptr;
		}
		return RigClass;
	}

	// ─── set_control_rig_keys helpers (phase 2, task 3) ────────────────

	// The ERigControlType name, the same string list_control_rig_controls
	// reports and set_control_rig_keys answers with.
	FString ControlRigControlTypeName(ERigControlType Type)
	{
		return StaticEnum<ERigControlType>()->GetNameStringByValue(static_cast<int64>(Type));
	}

	// One parsed key: the frame plus the value converted to the C++ type the
	// control expects. Only the member matching the control's type is read by
	// the writer; the transform members are all filled from one {location,
	// rotation, scale} parse so the three transform types share it.
	struct FControlRigKeyWrite
	{
		FFrameNumber Frame;
		bool bBool = false;
		float Float = 0.0f;
		int32 Integer = 0;
		FVector2D Vector2D = FVector2D::ZeroVector;
		FVector Vector = FVector::ZeroVector;
		FRotator Rotator = FRotator::ZeroRotator;
		FTransform Transform = FTransform::Identity;
		FEulerTransform EulerTransform = FEulerTransform();
		FTransformNoScale TransformNoScale;
	};

	// Read a JSON array of exactly Count numbers. Returns false and fills Err
	// when the value is not an array of that many numbers.
	bool ReadControlRigNumberArray(const TSharedPtr<FJsonValue>& Value, int32 Count, TArray<double>& Out, FString& Err)
	{
		const TArray<TSharedPtr<FJsonValue>>* Array = nullptr;
		if (Value->Type != EJson::Array || !Value->TryGetArray(Array))
		{
			Err = FString::Printf(TEXT("expects an array of %d numbers"), Count);
			return false;
		}
		if (Array->Num() != Count)
		{
			Err = FString::Printf(TEXT("expects an array of %d numbers, got %d"), Count, Array->Num());
			return false;
		}
		Out.SetNum(Count);
		for (int32 Index = 0; Index < Count; ++Index)
		{
			double Number = 0.0;
			const TSharedPtr<FJsonValue>& Element = (*Array)[Index];
			if (!Element.IsValid() || !Element->TryGetNumber(Number))
			{
				Err = FString::Printf(TEXT("expects an array of %d numbers, element %d is not a number"), Count, Index);
				return false;
			}
			Out[Index] = Number;
		}
		return true;
	}

	TArray<TSharedPtr<FJsonValue>> ControlRigVectorToJson(const FVector& Value)
	{
		return {
			MakeShared<FJsonValueNumber>(Value.X),
			MakeShared<FJsonValueNumber>(Value.Y),
			MakeShared<FJsonValueNumber>(Value.Z),
		};
	}

	// [roll, pitch, yaw], the order the plan's value spec uses.
	TArray<TSharedPtr<FJsonValue>> ControlRigRotatorToJson(const FRotator& Value)
	{
		return {
			MakeShared<FJsonValueNumber>(Value.Roll),
			MakeShared<FJsonValueNumber>(Value.Pitch),
			MakeShared<FJsonValueNumber>(Value.Yaw),
		};
	}

	TSharedPtr<FJsonObject> ControlRigTransformToJson(const FTransform& Value)
	{
		TSharedRef<FJsonObject> Object = MakeShared<FJsonObject>();
		Object->SetArrayField(TEXT("location"), ControlRigVectorToJson(Value.GetLocation()));
		Object->SetArrayField(TEXT("rotation"), ControlRigRotatorToJson(Value.GetRotation().Rotator()));
		Object->SetArrayField(TEXT("scale"), ControlRigVectorToJson(Value.GetScale3D()));
		return Object;
	}

	// Parse a {location:[x,y,z], rotation:[roll,pitch,yaw], scale?:[x,y,z]}
	// object. location is required; rotation defaults to zero and scale to
	// one. Fills every transform member so the writer can pick by control type.
	FString ParseControlRigTransformValue(const TSharedPtr<FJsonValue>& Value, FControlRigKeyWrite& Out)
	{
		const TSharedPtr<FJsonObject>* Object = nullptr;
		if (Value->Type != EJson::Object || !Value->TryGetObject(Object) || !Object->IsValid())
		{
			return TEXT("expects an object {location:[x,y,z], rotation:[roll,pitch,yaw], scale?:[x,y,z]}");
		}
		const TSharedPtr<FJsonObject>& Source = *Object;
		FString Err;

		const TSharedPtr<FJsonValue> LocationValue = Source->TryGetField(TEXT("location"));
		if (!LocationValue.IsValid())
		{
			return TEXT("transform value needs a 'location' array [x,y,z]");
		}
		TArray<double> Location;
		if (!ReadControlRigNumberArray(LocationValue, 3, Location, Err))
		{
			return Err;
		}

		FRotator Rotator = FRotator::ZeroRotator;
		const TSharedPtr<FJsonValue> RotationValue = Source->TryGetField(TEXT("rotation"));
		if (RotationValue.IsValid() && RotationValue->Type == EJson::Array)
		{
			TArray<double> Rotation;
			if (!ReadControlRigNumberArray(RotationValue, 3, Rotation, Err))
			{
				return Err;
			}
			Rotator.Roll = Rotation[0];
			Rotator.Pitch = Rotation[1];
			Rotator.Yaw = Rotation[2];
		}

		FVector Scale = FVector::OneVector;
		const TSharedPtr<FJsonValue> ScaleValue = Source->TryGetField(TEXT("scale"));
		if (ScaleValue.IsValid() && ScaleValue->Type == EJson::Array)
		{
			TArray<double> ScaleArray;
			if (!ReadControlRigNumberArray(ScaleValue, 3, ScaleArray, Err))
			{
				return Err;
			}
			Scale = FVector(ScaleArray[0], ScaleArray[1], ScaleArray[2]);
		}

		const FVector LocationVector(Location[0], Location[1], Location[2]);
		Out.Transform = FTransform(Rotator, LocationVector, Scale);
		Out.EulerTransform = FEulerTransform(LocationVector, Rotator, Scale);
		Out.TransformNoScale = FTransformNoScale(LocationVector, Rotator.Quaternion());
		return TEXT("");
	}

	// Parse one {frame, value} key object into Write, validating value against
	// the control's type. Returns an error message on a bad frame or a value of
	// the wrong type; nothing is written until every key has parsed (the
	// caller's two-pass), so a wrong type leaves the sequence untouched.
	FString ParseControlRigKeyValue(const TSharedPtr<FJsonObject>& KeyObject, ERigControlType Type, FControlRigKeyWrite& Out)
	{
		double FrameNumber = 0.0;
		if (!KeyObject->TryGetNumberField(TEXT("frame"), FrameNumber))
		{
			return TEXT("Each key needs a numeric 'frame'");
		}
		Out.Frame = FFrameNumber(FMath::RoundToInt32(FrameNumber));

		const TSharedPtr<FJsonValue> Value = KeyObject->TryGetField(TEXT("value"));
		if (!Value.IsValid())
		{
			return TEXT("Each key needs a 'value'");
		}

		FString Err;
		switch (Type)
		{
		case ERigControlType::Bool:
			if (Value->Type != EJson::Boolean) { return TEXT("control type Bool expects a boolean value"); }
			Out.bBool = Value->AsBool();
			return TEXT("");
		case ERigControlType::Float:
		case ERigControlType::ScaleFloat:
			if (Value->Type != EJson::Number) { return FString::Printf(TEXT("control type %s expects a number value"), *ControlRigControlTypeName(Type)); }
			Out.Float = static_cast<float>(Value->AsNumber());
			return TEXT("");
		case ERigControlType::Integer:
			if (Value->Type != EJson::Number) { return FString::Printf(TEXT("control type %s expects a number value"), *ControlRigControlTypeName(Type)); }
			Out.Integer = FMath::RoundToInt32(Value->AsNumber());
			return TEXT("");
		case ERigControlType::Vector2D:
		{
			TArray<double> Vector;
			if (!ReadControlRigNumberArray(Value, 2, Vector, Err)) { return FString::Printf(TEXT("control type Vector2D %s"), *Err); }
			Out.Vector2D = FVector2D(Vector[0], Vector[1]);
			return TEXT("");
		}
		case ERigControlType::Position:
		{
			TArray<double> Vector;
			if (!ReadControlRigNumberArray(Value, 3, Vector, Err)) { return FString::Printf(TEXT("control type Position %s"), *Err); }
			Out.Vector = FVector(Vector[0], Vector[1], Vector[2]);
			return TEXT("");
		}
		case ERigControlType::Scale:
		{
			TArray<double> Vector;
			if (!ReadControlRigNumberArray(Value, 3, Vector, Err)) { return FString::Printf(TEXT("control type Scale %s"), *Err); }
			Out.Vector = FVector(Vector[0], Vector[1], Vector[2]);
			return TEXT("");
		}
		case ERigControlType::Rotator:
		{
			TArray<double> Vector;
			if (!ReadControlRigNumberArray(Value, 3, Vector, Err)) { return FString::Printf(TEXT("control type Rotator %s"), *Err); }
			Out.Rotator.Roll = Vector[0];
			Out.Rotator.Pitch = Vector[1];
			Out.Rotator.Yaw = Vector[2];
			return TEXT("");
		}
		case ERigControlType::Transform:
		case ERigControlType::EulerTransform:
		case ERigControlType::TransformNoScale:
			return ParseControlRigTransformValue(Value, Out);
		default:
			return FString::Printf(
				TEXT("control type %s is not supported by set_control_rig_keys"), *ControlRigControlTypeName(Type));
		}
	}

	// The C++ analogue of the TS suggestNames hint: the first three control
	// names in the rig that start with the first three characters of the miss.
	FString BuildControlRigKeyNotFoundMessage(UControlRig* Rig, const FString& ControlName)
	{
		const FString Prefix = ControlName.Left(3);
		TArray<FString> Suggestions;
		if (URigHierarchy* Hierarchy = Rig->GetHierarchy())
		{
			for (FRigControlElement* Element : Hierarchy->GetControls())
			{
				if (!Element)
				{
					continue;
				}
				const FString Name = Element->GetFName().ToString();
				if (Name.StartsWith(Prefix, ESearchCase::IgnoreCase))
				{
					Suggestions.Add(Name);
					if (Suggestions.Num() == 3)
					{
						break;
					}
				}
			}
		}
		if (Suggestions.Num() > 0)
		{
			return FString::Printf(
				TEXT("Control '%s' not found in the rig. Did you mean: %s?"),
				*ControlName, *FString::Join(Suggestions, TEXT(", ")));
		}
		return FString::Printf(TEXT("Control '%s' not found in the rig"), *ControlName);
	}

	// Write one key through the engine setter matching the control type (and
	// world space for transform controls). bSetKey=true, DisplayRate frames.
	void WriteControlRigKey(
		ULevelSequence* Sequence, UControlRig* Rig, FName ControlName,
		const FControlRigKeyWrite& Write, ERigControlType Type, bool bWorldSpace)
	{
		constexpr EMovieSceneTimeUnit TimeUnit = EMovieSceneTimeUnit::DisplayRate;
		if (bWorldSpace)
		{
			// Only transform controls reach here; the caller rejects world space
			// on every other type.
			UControlRigSequencerEditorLibrary::SetControlRigWorldTransform(
				Sequence, Rig, ControlName, Write.Frame, Write.Transform, TimeUnit, /*bSetKey*/ true);
			return;
		}
		switch (Type)
		{
		case ERigControlType::Bool:
			UControlRigSequencerEditorLibrary::SetLocalControlRigBool(Sequence, Rig, ControlName, Write.Frame, Write.bBool, TimeUnit, true);
			break;
		case ERigControlType::Float:
		case ERigControlType::ScaleFloat:
			UControlRigSequencerEditorLibrary::SetLocalControlRigFloat(Sequence, Rig, ControlName, Write.Frame, Write.Float, TimeUnit, true);
			break;
		case ERigControlType::Integer:
			UControlRigSequencerEditorLibrary::SetLocalControlRigInt(Sequence, Rig, ControlName, Write.Frame, Write.Integer, TimeUnit, true);
			break;
		case ERigControlType::Vector2D:
			UControlRigSequencerEditorLibrary::SetLocalControlRigVector2D(Sequence, Rig, ControlName, Write.Frame, Write.Vector2D, TimeUnit, true);
			break;
		case ERigControlType::Position:
			UControlRigSequencerEditorLibrary::SetLocalControlRigPosition(Sequence, Rig, ControlName, Write.Frame, Write.Vector, TimeUnit, true);
			break;
		case ERigControlType::Scale:
			UControlRigSequencerEditorLibrary::SetLocalControlRigScale(Sequence, Rig, ControlName, Write.Frame, Write.Vector, TimeUnit, true);
			break;
		case ERigControlType::Rotator:
			UControlRigSequencerEditorLibrary::SetLocalControlRigRotator(Sequence, Rig, ControlName, Write.Frame, Write.Rotator, TimeUnit, true);
			break;
		case ERigControlType::EulerTransform:
			UControlRigSequencerEditorLibrary::SetLocalControlRigEulerTransform(Sequence, Rig, ControlName, Write.Frame, Write.EulerTransform, TimeUnit, true);
			break;
		case ERigControlType::TransformNoScale:
			UControlRigSequencerEditorLibrary::SetLocalControlRigTransformNoScale(Sequence, Rig, ControlName, Write.Frame, Write.TransformNoScale, TimeUnit, true);
			break;
		case ERigControlType::Transform:
			UControlRigSequencerEditorLibrary::SetLocalControlRigTransform(Sequence, Rig, ControlName, Write.Frame, Write.Transform, TimeUnit, true);
			break;
		default:
			break;
		}
	}

	// Read a control's value back at a frame through the matching getter and
	// serialize it in the shape the caller wrote it, so the response carries the
	// state after the write rather than the params (Global Constraints).
	TSharedRef<FJsonObject> ReadControlRigKey(
		ULevelSequence* Sequence, UControlRig* Rig, FName ControlName,
		ERigControlType Type, FFrameNumber Frame, bool bWorldSpace)
	{
		constexpr EMovieSceneTimeUnit TimeUnit = EMovieSceneTimeUnit::DisplayRate;
		TSharedRef<FJsonObject> KeyObject = MakeShared<FJsonObject>();
		KeyObject->SetNumberField(TEXT("frame"), Frame.Value);

		if (bWorldSpace)
		{
			const FTransform Transform = UControlRigSequencerEditorLibrary::GetControlRigWorldTransform(
				Sequence, Rig, ControlName, Frame, TimeUnit);
			KeyObject->SetObjectField(TEXT("value"), ControlRigTransformToJson(Transform));
			return KeyObject;
		}

		switch (Type)
		{
		case ERigControlType::Bool:
			KeyObject->SetBoolField(TEXT("value"), UControlRigSequencerEditorLibrary::GetLocalControlRigBool(Sequence, Rig, ControlName, Frame, TimeUnit));
			break;
		case ERigControlType::Float:
		case ERigControlType::ScaleFloat:
			KeyObject->SetNumberField(TEXT("value"), UControlRigSequencerEditorLibrary::GetLocalControlRigFloat(Sequence, Rig, ControlName, Frame, TimeUnit));
			break;
		case ERigControlType::Integer:
			KeyObject->SetNumberField(TEXT("value"), UControlRigSequencerEditorLibrary::GetLocalControlRigInt(Sequence, Rig, ControlName, Frame, TimeUnit));
			break;
		case ERigControlType::Vector2D:
		{
			const FVector2D Value = UControlRigSequencerEditorLibrary::GetLocalControlRigVector2D(Sequence, Rig, ControlName, Frame, TimeUnit);
			KeyObject->SetArrayField(TEXT("value"), { MakeShared<FJsonValueNumber>(Value.X), MakeShared<FJsonValueNumber>(Value.Y) });
			break;
		}
		case ERigControlType::Position:
		{
			const FVector Value = UControlRigSequencerEditorLibrary::GetLocalControlRigPosition(Sequence, Rig, ControlName, Frame, TimeUnit);
			KeyObject->SetArrayField(TEXT("value"), ControlRigVectorToJson(Value));
			break;
		}
		case ERigControlType::Scale:
		{
			const FVector Value = UControlRigSequencerEditorLibrary::GetLocalControlRigScale(Sequence, Rig, ControlName, Frame, TimeUnit);
			KeyObject->SetArrayField(TEXT("value"), ControlRigVectorToJson(Value));
			break;
		}
		case ERigControlType::Rotator:
		{
			const FRotator Value = UControlRigSequencerEditorLibrary::GetLocalControlRigRotator(Sequence, Rig, ControlName, Frame, TimeUnit);
			KeyObject->SetArrayField(TEXT("value"), ControlRigRotatorToJson(Value));
			break;
		}
		case ERigControlType::EulerTransform:
		{
			const FEulerTransform Value = UControlRigSequencerEditorLibrary::GetLocalControlRigEulerTransform(Sequence, Rig, ControlName, Frame, TimeUnit);
			TSharedRef<FJsonObject> Object = MakeShared<FJsonObject>();
			Object->SetArrayField(TEXT("location"), ControlRigVectorToJson(Value.Location));
			Object->SetArrayField(TEXT("rotation"), ControlRigRotatorToJson(Value.Rotation));
			Object->SetArrayField(TEXT("scale"), ControlRigVectorToJson(Value.Scale));
			KeyObject->SetObjectField(TEXT("value"), Object);
			break;
		}
		case ERigControlType::TransformNoScale:
		{
			const FTransformNoScale Value = UControlRigSequencerEditorLibrary::GetLocalControlRigTransformNoScale(Sequence, Rig, ControlName, Frame, TimeUnit);
			TSharedRef<FJsonObject> Object = MakeShared<FJsonObject>();
			Object->SetArrayField(TEXT("location"), ControlRigVectorToJson(Value.Location));
			Object->SetArrayField(TEXT("rotation"), ControlRigRotatorToJson(Value.Rotation.Rotator()));
			KeyObject->SetObjectField(TEXT("value"), Object);
			break;
		}
		case ERigControlType::Transform:
		{
			const FTransform Value = UControlRigSequencerEditorLibrary::GetLocalControlRigTransform(Sequence, Rig, ControlName, Frame, TimeUnit);
			KeyObject->SetObjectField(TEXT("value"), ControlRigTransformToJson(Value));
			break;
		}
		default:
			break;
		}
		return KeyObject;
	}
}

UControlRig* FSequencerHandlers::FindSequenceControlRig(
	ULevelSequence* Sequence,
	const FString& ActorLabel,
	FString& OutError)
{
	OutError.Reset();
	if (!Sequence)
	{
		OutError = TEXT("Sequence is null");
		return nullptr;
	}

	// The engine's own view of the sequence's rigs, same source the Control
	// Rig editor uses (ControlRigSequencerEditorLibrary.cpp:1183-1204).
	const TArray<FControlRigSequencerBindingProxy> Proxies =
		UControlRigSequencerEditorLibrary::GetControlRigs(Sequence);

	if (ActorLabel.IsEmpty())
	{
		for (const FControlRigSequencerBindingProxy& Proxy : Proxies)
		{
			if (Proxy.ControlRig)
			{
				return Proxy.ControlRig;
			}
		}
		OutError = TEXT("The sequence has no Control Rig tracks");
		return nullptr;
	}

	// The actor's binding; a miss is an error (bCreate=false), the same match
	// the other sequencer actions use.
	FString ResolveError;
	const FGuid BindingGuid = ResolveBinding(Sequence, ActorLabel, FString(), /*bCreate*/ false, ResolveError);
	if (!BindingGuid.IsValid())
	{
		OutError = ResolveError;
		return nullptr;
	}
	for (const FControlRigSequencerBindingProxy& Proxy : Proxies)
	{
		if (Proxy.ControlRig && Proxy.Proxy.BindingID == BindingGuid)
		{
			return Proxy.ControlRig;
		}
	}
	OutError = FString::Printf(
		TEXT("Actor '%s' has no Control Rig track in this sequence"), *ActorLabel);
	return nullptr;
}

// add_control_rig_track -- add a Control Rig track to an actor's binding in a
// sequence. Idempotent per rig class: the same call twice answers existed=true
// and adds no second track.
// Params: sequencePath, actorLabel, controlRigClass ("FKControlRig" or a
// Control Rig Blueprint path).
TSharedPtr<FJsonValue> FSequencerHandlers::AddControlRigTrack(const TSharedPtr<FJsonObject>& Params)
{
	FString SequencePath;
	if (auto Err = RequireString(Params, TEXT("sequencePath"), SequencePath)) return Err;
	ULevelSequence* Sequence = LoadAssetByPath<ULevelSequence>(SequencePath);
	if (!Sequence)
	{
		return MCPError(FString::Printf(TEXT("LevelSequence not found: %s"), *SequencePath));
	}
	UMovieScene* MovieScene = Sequence->GetMovieScene();
	if (!MovieScene)
	{
		return MCPError(TEXT("LevelSequence has no MovieScene"));
	}
	FString ActorLabel;
	if (auto Err = RequireString(Params, TEXT("actorLabel"), ActorLabel)) return Err;
	FString ControlRigClassParam;
	if (auto Err = RequireString(Params, TEXT("controlRigClass"), ControlRigClassParam)) return Err;

	FString ClassError;
	UClass* RigClass = ResolveControlRigClass(ControlRigClassParam, ClassError);
	if (!RigClass)
	{
		return MCPError(ClassError);
	}

	UWorld* World = GetEditorWorld();
	if (!World)
	{
		return MCPError(TEXT("No editor world available"));
	}
	AActor* Actor = FindActorByLabel(World, ActorLabel);
	if (!Actor)
	{
		return MCPError(FString::Printf(TEXT("Actor not found: %s"), *ActorLabel));
	}

	FScopedTransaction Transaction(NSLOCTEXT("UEMCPBridge", "SequencerAddControlRigTrack", "Sequencer: add Control Rig track"));

	// The actor's binding, created when missing (ResolveBinding wraps its own
	// creation in a transaction; nesting merges into this one).
	FString Err;
	const FGuid BindingGuid = ResolveBinding(Sequence, ActorLabel, FString(), /*bCreate*/ true, Err);
	if (!BindingGuid.IsValid())
	{
		return MCPError(Err);
	}

	// Engine semantics (ControlRigSequencerEditorLibrary.cpp:318-336): an
	// existing Control Rig track wins when its rig is of the requested class,
	// otherwise a fresh track and rig are created. Pre-check the same way so
	// the response answers existed without creating a duplicate.
	bool bExisted = false;
	UMovieSceneControlRigParameterTrack* RigTrack = nullptr;
	for (UMovieSceneTrack* Track : MovieScene->FindTracks(
		UMovieSceneControlRigParameterTrack::StaticClass(), BindingGuid))
	{
		UMovieSceneControlRigParameterTrack* Candidate =
			Cast<UMovieSceneControlRigParameterTrack>(Track);
		if (Candidate && Candidate->GetControlRig()
			&& Candidate->GetControlRig()->GetClass() == RigClass)
		{
			bExisted = true;
			RigTrack = Candidate;
			break;
		}
	}

	if (!bExisted)
	{
		const FMovieSceneBindingProxy Proxy(BindingGuid, Sequence);
		UMovieSceneTrack* NewTrack = UControlRigSequencerEditorLibrary::FindOrCreateControlRigTrack(
			World, Sequence, RigClass, Proxy, /*bIsLayeredControlRig*/ false);
		RigTrack = Cast<UMovieSceneControlRigParameterTrack>(NewTrack);
		if (!RigTrack)
		{
			return MCPError(TEXT("The Control Rig track could not be created"));
		}
	}

	// Bind the rig to the actor when its binding is empty, so the track works
	// and the control count below is real. A rig already bound to something
	// else is left alone.
	UControlRig* Rig = RigTrack->GetControlRig();
	bool bBound = false;
	if (Rig)
	{
		Rig->Modify();
		const TSharedPtr<IControlRigObjectBinding> Binding = Rig->GetObjectBinding();
		if (Binding.IsValid() && !Binding->GetBoundObject())
		{
			Binding->BindToObject(Actor);
			Rig->Initialize();
			Rig->RequestInit();
			if (USkeletalMeshComponent* SkeletalMeshComponent =
				Cast<USkeletalMeshComponent>(Binding->GetBoundObject()))
			{
				Rig->SetBoneInitialTransformsFromSkeletalMeshComponent(SkeletalMeshComponent, true);
			}
			Rig->Evaluate_AnyThread();
			bBound = true;
		}
	}

	// The state is read back from the live rig, not echoed from the params:
	// the controls the rig really has after the bind.
	int32 ControlCount = 0;
	if (Rig)
	{
		if (URigHierarchy* Hierarchy = Rig->GetHierarchy())
		{
			ControlCount = Hierarchy->GetControls().Num();
		}
	}

	auto Result = MCPSuccess();
	if (bExisted)
	{
		MCPSetExisted(Result);
	}
	else
	{
		MCPSetCreated(Result);
	}
	if (!bExisted || bBound)
	{
		Sequence->GetOutermost()->MarkPackageDirty();
	}
	Result->SetStringField(TEXT("sequencePath"), SequencePath);
	Result->SetStringField(TEXT("actorLabel"), ActorLabel);
	Result->SetStringField(TEXT("controlRigClass"), ControlRigClassParam);
	Result->SetStringField(TEXT("bindingId"), BindingGuid.ToString(EGuidFormats::Digits));
	Result->SetStringField(TEXT("trackName"), RigTrack->GetTrackName().ToString());
	Result->SetNumberField(TEXT("controlCount"), ControlCount);
	return MCPResult(Result);
}

// list_control_rig_controls -- the controls of the sequence's Control Rigs.
// Params: sequencePath, actorLabel?, nameFilter?, maxResults? = 100, offset?.
TSharedPtr<FJsonValue> FSequencerHandlers::ListControlRigControls(const TSharedPtr<FJsonObject>& Params)
{
	FString SequencePath;
	if (auto Err = RequireString(Params, TEXT("sequencePath"), SequencePath)) return Err;
	ULevelSequence* Sequence = LoadAssetByPath<ULevelSequence>(SequencePath);
	if (!Sequence)
	{
		return MCPError(FString::Printf(TEXT("LevelSequence not found: %s"), *SequencePath));
	}
	const FString ActorLabel = OptionalString(Params, TEXT("actorLabel"));
	const FString NameFilter = OptionalString(Params, TEXT("nameFilter"));
	const int32 Offset = FMath::Max(0, OptionalInt(Params, TEXT("offset"), 0));
	const int32 MaxResults = FMath::Clamp(OptionalInt(Params, TEXT("maxResults"), 100), 1, 5000);

	// The rigs behind the sequence (GetControlRigs), narrowed to the actor's
	// rig when actorLabel is given - a miss there is an error, not an empty
	// list (the actor exists but has no Control Rig track).
	TArray<UControlRig*> Rigs;
	if (!ActorLabel.IsEmpty())
	{
		FString FindError;
		UControlRig* Rig = FindSequenceControlRig(Sequence, ActorLabel, FindError);
		if (!Rig)
		{
			return MCPError(FindError);
		}
		Rigs.Add(Rig);
	}
	else
	{
		for (const FControlRigSequencerBindingProxy& Proxy :
			UControlRigSequencerEditorLibrary::GetControlRigs(Sequence))
		{
			if (Proxy.ControlRig)
			{
				Rigs.Add(Proxy.ControlRig);
			}
		}
	}

	// Flatten the controls of every rig in binding order, each {name, type};
	// type is the ERigControlType name, the same string-to-enum style
	// MaterialHandlers uses for blend modes.
	TArray<TSharedRef<FJsonObject>> Entries;
	const UEnum* ControlTypeEnum = StaticEnum<ERigControlType>();
	for (UControlRig* Rig : Rigs)
	{
		URigHierarchy* Hierarchy = Rig->GetHierarchy();
		if (!Hierarchy)
		{
			continue;
		}
		for (FRigControlElement* Element : Hierarchy->GetControls())
		{
			if (!Element)
			{
				continue;
			}
			const FString Name = Element->GetFName().ToString();
			if (!NameFilter.IsEmpty()
				&& !Name.Contains(NameFilter, ESearchCase::IgnoreCase))
			{
				continue;
			}
			TSharedRef<FJsonObject> Entry = MakeShared<FJsonObject>();
			Entry->SetStringField(TEXT("name"), Name);
			Entry->SetStringField(
				TEXT("type"),
				ControlTypeEnum->GetNameStringByValue(
					static_cast<int64>(Element->Settings.ControlType)));
			Entries.Add(Entry);
		}
	}

	// Windowed response, the pagination asset.list (#790) established:
	// totalMatched + offset + hasMore + nextOffset; only the requested slice
	// is in the payload.
	auto Result = MCPSuccess();
	const int32 Total = Entries.Num();
	const int32 End = FMath::Min(Offset + MaxResults, Total);
	TArray<TSharedPtr<FJsonValue>> Page;
	for (int32 Index = Offset; Index < End; ++Index)
	{
		Page.Add(MakeShared<FJsonValueObject>(Entries[Index]));
	}
	Result->SetArrayField(TEXT("controls"), Page);
	Result->SetStringField(TEXT("sequencePath"), SequencePath);
	Result->SetNumberField(TEXT("totalMatched"), Total);
	Result->SetNumberField(TEXT("offset"), Offset);
	const bool bHasMore = End < Total;
	Result->SetBoolField(TEXT("hasMore"), bHasMore);
	if (bHasMore)
	{
		Result->SetNumberField(TEXT("nextOffset"), End);
	}
	Result->SetNumberField(TEXT("rigCount"), Rigs.Num());
	return MCPResult(Result);
}

// set_control_rig_keys -- key a Control Rig control at frames and read the
// keyed values back (phase 2, task 3 of the Monolith port plan).
//
// The engine's SetLocalControlRig* setters turn into a real key only through
// ControlRig->ControlModified(), which a FControlRigParameterTrackEditor
// handles - and that editor exists only while the sequence is open in
// Sequencer. The GetLocalControlRig* getters read through GetSequencerFromAsset,
// which dereferences the current sequence (ControlRigSequencerEditorLibrary.cpp:
// 200). So the sequence must be open for both the write and the read-back; the
// handler opens it when it is not already the current one and leaves it open,
// the way play_sequence does.
// Params: sequencePath, actorLabel, controlName, keys ([{frame, value}]),
// space? ("local" default, "world" for transform controls).
TSharedPtr<FJsonValue> FSequencerHandlers::SetControlRigKeys(const TSharedPtr<FJsonObject>& Params)
{
	FString SequencePath;
	if (auto Err = RequireString(Params, TEXT("sequencePath"), SequencePath)) return Err;
	ULevelSequence* Sequence = LoadAssetByPath<ULevelSequence>(SequencePath);
	if (!Sequence)
	{
		return MCPError(FString::Printf(TEXT("LevelSequence not found: %s"), *SequencePath));
	}
	FString ActorLabel;
	if (auto Err = RequireString(Params, TEXT("actorLabel"), ActorLabel)) return Err;
	FString ControlName;
	if (auto Err = RequireString(Params, TEXT("controlName"), ControlName)) return Err;

	const TArray<TSharedPtr<FJsonValue>>* Keys = nullptr;
	if (!Params->TryGetArrayField(TEXT("keys"), Keys) || Keys->Num() == 0)
	{
		return MCPError(TEXT("Missing or empty 'keys' array"));
	}

	const FString Space = OptionalString(Params, TEXT("space"), TEXT("local"));
	const bool bWorldSpace = Space.Equals(TEXT("world"), ESearchCase::IgnoreCase);
	if (!bWorldSpace && !Space.Equals(TEXT("local"), ESearchCase::IgnoreCase))
	{
		return MCPError(FString::Printf(TEXT("Unknown space '%s'. Use 'local' or 'world'."), *Space));
	}

	// The rig behind the actor's binding, resolved the way the other Control
	// Rig actions resolve it.
	FString FindError;
	UControlRig* Rig = FindSequenceControlRig(Sequence, ActorLabel, FindError);
	if (!Rig)
	{
		return MCPError(FindError);
	}

	// The control must exist in the rig; a miss answers with the first few
	// control names that start the same way (the suggestNames analogue).
	FRigControlElement* Element = Rig->FindControl(FName(*ControlName));
	if (!Element)
	{
		return MCPError(BuildControlRigKeyNotFoundMessage(Rig, ControlName));
	}
	const ERigControlType ControlType = Element->Settings.ControlType;

	// World space is a transform concept; every other control type is keyed in
	// local space.
	const bool bIsTransformControl =
		ControlType == ERigControlType::Transform ||
		ControlType == ERigControlType::EulerTransform ||
		ControlType == ERigControlType::TransformNoScale;
	if (bWorldSpace && !bIsTransformControl)
	{
		return MCPError(FString::Printf(
			TEXT("space 'world' needs a Transform, EulerTransform or TransformNoScale control, but '%s' is %s"),
			*ControlName, *ControlRigControlTypeName(ControlType)));
	}

	// Parse and validate every key before any of them is written, so a wrong
	// value type leaves the sequence untouched (Review Focus).
	TArray<FControlRigKeyWrite> Writes;
	Writes.Reserve(Keys->Num());
	for (const TSharedPtr<FJsonValue>& KeyValue : *Keys)
	{
		const TSharedPtr<FJsonObject>* KeyObject = nullptr;
		if (!KeyValue->TryGetObject(KeyObject) || !KeyObject->IsValid())
		{
			return MCPError(TEXT("Each key must be an object {frame, value}"));
		}
		FControlRigKeyWrite Write;
		const FString ParseError = ParseControlRigKeyValue(*KeyObject, ControlType, Write);
		if (!ParseError.IsEmpty())
		{
			return MCPError(ParseError);
		}
		Writes.Add(MoveTemp(Write));
	}

	// Keying and read-back both go through the open Sequencer; open it when the
	// target is not already the current sequence.
	if (ULevelSequenceEditorBlueprintLibrary::GetCurrentLevelSequence() != Sequence)
	{
		if (!ULevelSequenceEditorBlueprintLibrary::OpenLevelSequence(Sequence))
		{
			return MCPError(FString::Printf(
				TEXT("Failed to open '%s' in Sequencer; Control Rig keys need it open."), *Sequence->GetPathName()));
		}
	}

	FScopedTransaction Transaction(NSLOCTEXT("UEMCPBridge", "SequencerSetControlRigKeys", "Sequencer: set Control Rig keys"));

	const FName ControlFName(*ControlName);
	TArray<TSharedPtr<FJsonValue>> ResponseKeys;
	ResponseKeys.Reserve(Writes.Num());
	for (const FControlRigKeyWrite& Write : Writes)
	{
		WriteControlRigKey(Sequence, Rig, ControlFName, Write, ControlType, bWorldSpace);
		ResponseKeys.Add(MakeShared<FJsonValueObject>(
			ReadControlRigKey(Sequence, Rig, ControlFName, ControlType, Write.Frame, bWorldSpace)));
	}

	// The response carries the values read back after the write, not the params
	// (Global Constraints). Frames, not seconds.
	auto Result = MCPSuccess();
	Result->SetStringField(TEXT("controlName"), ControlName);
	Result->SetStringField(TEXT("type"), ControlRigControlTypeName(ControlType));
	Result->SetArrayField(TEXT("keys"), ResponseKeys);
	Sequence->GetOutermost()->MarkPackageDirty();
	return MCPResult(Result);
}
