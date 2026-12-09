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
#include "Sequencer/MovieSceneControlRigParameterSection.h"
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

	// One parsed key: the display-rate frame plus the value converted to the
	// C++ type the control expects. Only the member matching the control's type
	// is read by the writer; the three transform types share the Transform
	// member, filled from one {location, rotation, scale} parse.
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

	// {location, rotation, scale} of a transform control, the shape the value
	// spec uses. EvaluateTransformParameter always answers an FEulerTransform
	// (scale stays one for TransformNoScale, whose channels carry none).
	TSharedPtr<FJsonObject> ControlRigEulerTransformToJson(const FEulerTransform& Value)
	{
		TSharedRef<FJsonObject> Object = MakeShared<FJsonObject>();
		Object->SetArrayField(TEXT("location"), ControlRigVectorToJson(Value.Location));
		Object->SetArrayField(TEXT("rotation"), ControlRigRotatorToJson(Value.Rotation));
		Object->SetArrayField(TEXT("scale"), ControlRigVectorToJson(Value.Scale));
		return Object;
	}

	// Parse a {location:[x,y,z], rotation:[roll,pitch,yaw], scale?:[x,y,z]}
	// object. location is required; rotation defaults to zero and scale to
	// one. The three transform control types all key through one FTransform.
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

	// Write one key straight into the Control Rig section's channel for the
	// control - the section's own curve storage, the curves RecreateWithThis-
	// ControlRig creates for the rig's controls. Add*ParameterKey adds the
	// curve when the section has none for the control yet and resets the cached
	// channel proxy; Evaluate*Parameter reads back through the section's control
	// channel map, which is rebuilt lazily from those curves.
	// Tick-resolution frames.
	void WriteControlRigKey(
		UMovieSceneControlRigParameterSection* Section, FName ControlName,
		const FControlRigKeyWrite& Write, ERigControlType Type, FFrameNumber TickFrame)
	{
		switch (Type)
		{
		case ERigControlType::Bool:
			Section->AddBoolParameterKey(ControlName, TickFrame, Write.bBool);
			break;
		case ERigControlType::Float:
		case ERigControlType::ScaleFloat:
			Section->AddScalarParameterKey(ControlName, TickFrame, Write.Float);
			break;
		case ERigControlType::Integer:
			Section->AddIntegerParameterKey(ControlName, TickFrame, Write.Integer);
			break;
		case ERigControlType::Vector2D:
			Section->AddVector2DParameterKey(ControlName, TickFrame, Write.Vector2D);
			break;
		case ERigControlType::Position:
		case ERigControlType::Scale:
		case ERigControlType::Rotator:
			// The engine stores a Rotator control's euler angles as
			// (Roll, Pitch, Yaw) in the X/Y/Z curves (GetControlSpecified-
			// EulerAngle / SetControlSpecifiedEulerAngle), the order the value
			// spec uses, so the vector goes in as given.
			Section->AddVectorParameterKey(
				ControlName, TickFrame,
				Type == ERigControlType::Rotator
					? FVector(Write.Rotator.Roll, Write.Rotator.Pitch, Write.Rotator.Yaw)
					: Write.Vector);
			break;
		case ERigControlType::Transform:
		case ERigControlType::EulerTransform:
		case ERigControlType::TransformNoScale:
			Section->AddTransformParameterKey(ControlName, TickFrame, Write.Transform);
			break;
		default:
			break;
		}
	}

	// Read a control's value back from the section at a frame through
	// Evaluate*Parameter - the same curves WriteControlRigKey wrote - and
	// serialize it in the shape the caller wrote it, so the response carries
	// the state after the write rather than the params (Global Constraints).
	// DisplayFrame is the response's frame (display rate); TickTime is the
	// same frame in the section's tick resolution. Returns nullptr when the
	// section has no channel for the control, so the caller fails instead of
	// answering with a made-up value.
	TSharedPtr<FJsonObject> ReadControlRigKey(
		UMovieSceneControlRigParameterSection* Section, FName ControlName,
		ERigControlType Type, FFrameNumber DisplayFrame, FFrameTime TickTime)
	{
		TSharedRef<FJsonObject> KeyObject = MakeShared<FJsonObject>();
		KeyObject->SetNumberField(TEXT("frame"), DisplayFrame.Value);

		switch (Type)
		{
		case ERigControlType::Bool:
		{
			const TOptional<bool> Value = Section->EvaluateBoolParameter(TickTime, ControlName);
			if (!Value.IsSet())
			{
				return nullptr;
			}
			KeyObject->SetBoolField(TEXT("value"), Value.GetValue());
			break;
		}
		case ERigControlType::Float:
		case ERigControlType::ScaleFloat:
		{
			const TOptional<float> Value = Section->EvaluateScalarParameter(TickTime, ControlName);
			if (!Value.IsSet())
			{
				return nullptr;
			}
			KeyObject->SetNumberField(TEXT("value"), Value.GetValue());
			break;
		}
		case ERigControlType::Integer:
		{
			const TOptional<int32> Value = Section->EvaluateIntegerParameter(TickTime, ControlName);
			if (!Value.IsSet())
			{
				return nullptr;
			}
			KeyObject->SetNumberField(TEXT("value"), Value.GetValue());
			break;
		}
		case ERigControlType::Vector2D:
		{
			const TOptional<FVector2D> Value = Section->EvaluateVector2DParameter(TickTime, ControlName);
			if (!Value.IsSet())
			{
				return nullptr;
			}
			KeyObject->SetArrayField(TEXT("value"), {
				MakeShared<FJsonValueNumber>(Value.GetValue().X),
				MakeShared<FJsonValueNumber>(Value.GetValue().Y),
			});
			break;
		}
		case ERigControlType::Position:
		case ERigControlType::Scale:
		case ERigControlType::Rotator:
		{
			const TOptional<FVector> Value = Section->EvaluateVectorParameter(TickTime, ControlName);
			if (!Value.IsSet())
			{
				return nullptr;
			}
			KeyObject->SetArrayField(TEXT("value"), ControlRigVectorToJson(Value.GetValue()));
			break;
		}
		case ERigControlType::Transform:
		case ERigControlType::EulerTransform:
		case ERigControlType::TransformNoScale:
		{
			const TOptional<FEulerTransform> Value = Section->EvaluateTransformParameter(TickTime, ControlName);
			if (!Value.IsSet())
			{
				return nullptr;
			}
			KeyObject->SetObjectField(TEXT("value"), ControlRigEulerTransformToJson(Value.GetValue()));
			break;
		}
		default:
			break;
		}
		return KeyObject;
	}

	// The actor's Control Rig section: the first section of the Control Rig
	// track of the actor's binding whose rig is Rig. The track comes from the
	// binding; the rig match keeps the section and the validated control on
	// the same rig.
	UMovieSceneControlRigParameterSection* FindControlRigSection(
		ULevelSequence* Sequence, UControlRig* Rig, const FGuid& BindingGuid, FString& Err)
	{
		Err.Reset();
		UMovieScene* MovieScene = Sequence->GetMovieScene();
		if (!MovieScene)
		{
			Err = TEXT("LevelSequence has no MovieScene");
			return nullptr;
		}
		for (UMovieSceneTrack* Track : MovieScene->FindTracks(
			UMovieSceneControlRigParameterTrack::StaticClass(), BindingGuid))
		{
			UMovieSceneControlRigParameterTrack* RigTrack =
				Cast<UMovieSceneControlRigParameterTrack>(Track);
			if (RigTrack && RigTrack->GetControlRig() == Rig)
			{
				const TArray<UMovieSceneSection*>& Sections = RigTrack->GetAllSections();
				if (Sections.Num() == 0)
				{
					Err = TEXT("The Control Rig track has no section");
					return nullptr;
				}
				UMovieSceneControlRigParameterSection* Section =
					Cast<UMovieSceneControlRigParameterSection>(Sections[0]);
				if (!Section)
				{
					Err = TEXT("The Control Rig track's first section is not a Control Rig parameter section");
					return nullptr;
				}
				return Section;
			}
		}
		Err = TEXT("No Control Rig track with the actor's rig was found on the binding");
		return nullptr;
	}
}

UControlRig* FSequencerHandlers::FindSequenceControlRigForBinding(
	ULevelSequence* Sequence,
	const FGuid& BindingGuid,
	const FString& TargetKind,
	const FString& TargetName,
	FString& OutError)
{
	OutError.Reset();
	if (!Sequence)
	{
		OutError = TEXT("Sequence is null");
		return nullptr;
	}

	// The engine's own view of the sequence's rigs, same source the Control
	// Rig editor uses (ControlRigSequencerEditorLibrary.cpp:70-102). It walks
	// every binding of the MovieScene, so a rig on a spawnable or a custom
	// binding is in the list; only the guid match below needs the target.
	const TArray<FControlRigSequencerBindingProxy> Proxies =
		UControlRigSequencerEditorLibrary::GetControlRigs(Sequence);

	if (!BindingGuid.IsValid())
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

	for (const FControlRigSequencerBindingProxy& Proxy : Proxies)
	{
		if (Proxy.ControlRig && Proxy.Proxy.BindingID == BindingGuid)
		{
			return Proxy.ControlRig;
		}
	}
	OutError = FString::Printf(
		TEXT("%s '%s' has no Control Rig track in this sequence"),
		*TargetKind, *TargetName);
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
// Params: sequencePath, actorLabel? | bindingName?, nameFilter?,
// maxResults? = 100, offset?.
TSharedPtr<FJsonValue> FSequencerHandlers::ListControlRigControls(const TSharedPtr<FJsonObject>& Params)
{
	FString SequencePath;
	if (auto Err = RequireString(Params, TEXT("sequencePath"), SequencePath)) return Err;
	ULevelSequence* Sequence = LoadAssetByPath<ULevelSequence>(SequencePath);
	if (!Sequence)
	{
		return MCPError(FString::Printf(TEXT("LevelSequence not found: %s"), *SequencePath));
	}
	// Neither is required here - with no target every rig of the sequence is
	// listed - but both together is refused.
	FString ActorLabel;
	FString BindingName;
	FString TargetError;
	if (!ReadBindingTargetParams(Params, /*bRequireOne*/ false, ActorLabel, BindingName, TargetError))
	{
		return MCPError(TargetError);
	}
	const FString NameFilter = OptionalString(Params, TEXT("nameFilter"));
	const int32 Offset = FMath::Max(0, OptionalInt(Params, TEXT("offset"), 0));
	const int32 MaxResults = FMath::Clamp(OptionalInt(Params, TEXT("maxResults"), 100), 1, 5000);

	// The rigs behind the sequence (GetControlRigs), narrowed to one binding's
	// rig when a target is given - a miss there is an error, not an empty list
	// (the binding exists but has no Control Rig track).
	TArray<UControlRig*> Rigs;
	if (!ActorLabel.IsEmpty() || !BindingName.IsEmpty())
	{
		const bool bByLabel = !ActorLabel.IsEmpty();
		FString FindError;
		const FGuid BindingGuid = bByLabel
			? ResolveBinding(Sequence, ActorLabel, FString(), /*bCreate*/ false, FindError)
			: ResolveBindingByName(Sequence, BindingName, FindError);
		if (!BindingGuid.IsValid())
		{
			return MCPError(FindError);
		}
		UControlRig* Rig = FindSequenceControlRigForBinding(
			Sequence, BindingGuid,
			bByLabel ? TEXT("Actor") : TEXT("Binding"),
			bByLabel ? ActorLabel : BindingName,
			FindError);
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
// Keys go straight into the actor's UMovieSceneControlRigParameterSection:
// Add*ParameterKey writes the section's own curve storage (the curves
// RecreateWithThisControlRig creates for the rig's controls, or one added on
// demand) and Evaluate*Parameter reads those curves back through the section's
// control channel map, which it rebuilds lazily from them. Neither needs a
// Sequencer editor or the engine's SetLocalControlRig*/GetLocalControlRig*
// library, which only turn into keys while the sequence is open. The control
// is keyed in its local space; there is no world-space option.
// Params: sequencePath, actorLabel | bindingName (exactly one), controlName,
// keys ([{frame, value}]); frame is a display-rate frame number, converted to
// the section's tick resolution for the write and back for the response.
TSharedPtr<FJsonValue> FSequencerHandlers::SetControlRigKeys(const TSharedPtr<FJsonObject>& Params)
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
	// Exactly one of the two: an actor in the level or a binding name, which
	// is the only way to reach a binding that has no actor in the level.
	FString ActorLabel;
	FString BindingName;
	FString TargetError;
	if (!ReadBindingTargetParams(Params, /*bRequireOne*/ true, ActorLabel, BindingName, TargetError))
	{
		return MCPError(TargetError);
	}
	const bool bByLabel = !ActorLabel.IsEmpty();
	FString ControlName;
	if (auto Err = RequireString(Params, TEXT("controlName"), ControlName)) return Err;

	const TArray<TSharedPtr<FJsonValue>>* Keys = nullptr;
	if (!Params->TryGetArrayField(TEXT("keys"), Keys) || Keys->Num() == 0)
	{
		return MCPError(TEXT("Missing or empty 'keys' array"));
	}

	// The binding, then the rig on it - resolved the way the other Control Rig
	// actions resolve it.
	FString FindError;
	const FGuid BindingGuid = bByLabel
		? ResolveBinding(Sequence, ActorLabel, FString(), /*bCreate*/ false, FindError)
		: ResolveBindingByName(Sequence, BindingName, FindError);
	if (!BindingGuid.IsValid())
	{
		return MCPError(FindError);
	}
	UControlRig* Rig = FindSequenceControlRigForBinding(
		Sequence, BindingGuid,
		bByLabel ? TEXT("Actor") : TEXT("Binding"),
		bByLabel ? ActorLabel : BindingName,
		FindError);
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

	// Two control states would silently key nothing: an enum-backed Integer
	// control keys through a byte channel the UI owns, and a control that is
	// not animatable never gets a channel in the section (CacheChannelProxy
	// skips it). Reject both up front.
	if (ControlType == ERigControlType::Integer && Element->Settings.ControlEnum)
	{
		return MCPError(FString::Printf(
			TEXT("control '%s' is an enum-backed Integer control; set_control_rig_keys keys plain integers only"),
			*ControlName));
	}
	URigHierarchy* Hierarchy = Rig->GetHierarchy();
	if (!Hierarchy || !Hierarchy->IsAnimatable(Element))
	{
		return MCPError(FString::Printf(
			TEXT("control '%s' is not animatable and gets no channel in the Control Rig section"),
			*ControlName));
	}

	// The section the keys go into: the binding's Control Rig track whose rig
	// is the one just validated.
	FString SectionError;
	UMovieSceneControlRigParameterSection* Section =
		FindControlRigSection(Sequence, Rig, BindingGuid, SectionError);
	if (!Section)
	{
		return MCPError(SectionError);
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

	// The section stores tick-resolution frames; the params and the response
	// speak the sequence's display rate (Global Constraints).
	const FFrameRate DisplayRate = MovieScene->GetDisplayRate();
	const FFrameRate TickResolution = MovieScene->GetTickResolution();

	FScopedTransaction Transaction(NSLOCTEXT("UEMCPBridge", "SequencerSetControlRigKeys", "Sequencer: set Control Rig keys"));
	Section->Modify();

	const FName ControlFName(*ControlName);

	// Write every key into the section first.
	for (const FControlRigKeyWrite& Write : Writes)
	{
		const FFrameTime TickTime = FFrameRate::TransformTime(FFrameTime(Write.Frame), DisplayRate, TickResolution);
		const FFrameNumber TickFrame = TickTime.RoundToFrame();
		WriteControlRigKey(Section, ControlFName, Write, ControlType, TickFrame);
	}

	// Rebuild the channel proxy and control channel map here: the Control Rig
	// section refills the map lazily and Evaluate*Parameter reads that map before
	// the proxy, so the reads below would otherwise miss the curves just written.
	Section->GetChannelProxy();

	// Then read the keyed values back, now that the channel map is current.
	TArray<TSharedPtr<FJsonValue>> ResponseKeys;
	ResponseKeys.Reserve(Writes.Num());
	for (const FControlRigKeyWrite& Write : Writes)
	{
		const FFrameTime TickTime = FFrameRate::TransformTime(FFrameTime(Write.Frame), DisplayRate, TickResolution);
		const FFrameNumber TickFrame = TickTime.RoundToFrame();
		const FFrameNumber ResponseFrame =
			FFrameRate::TransformTime(FFrameTime(TickFrame), TickResolution, DisplayRate).RoundToFrame();
		TSharedPtr<FJsonObject> KeyObject =
			ReadControlRigKey(Section, ControlFName, ControlType, ResponseFrame, FFrameTime(TickFrame));
		if (!KeyObject.IsValid())
		{
			return MCPError(FString::Printf(
				TEXT("The Control Rig section has no channel for control '%s'; the key was written but could not be read back"),
				*ControlName));
		}
		ResponseKeys.Add(MakeShared<FJsonValueObject>(KeyObject));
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
