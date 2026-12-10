// PIE input injection actions: pie_inject_key (raw key events),
// pie_inject_input_action (Enhanced Input values, optionally held), and
// pie_release_input (drop held actions). The shared plumbing - key parsing,
// action resolution, the hold registry, the PIE-end cleanup - lives in
// PIEInputHelpers_Internal.h, which the automation tests also include.
//
// Every action resolves its target session as scope "pie" (honoring `world`
// and `pieInstance`), and validates parameters BEFORE that lookup: a failing
// case must surface its own reason even when no PIE session is running,
// which is what the -nullrhi automation run can exercise.
//
// Portions adapted from Monolith (MIT, github.com/tumourlove/monolith).

#include "Handlers/EditorHandlers.h"
#include "PIEInputHelpers_Internal.h"

namespace
{
	// The unknown-action response shared by pie_inject_input_action and
	// pie_release_input: the resolve error plus the structured list of known
	// action names, so a client can retry against a real name instead of
	// parsing the message.
	TSharedPtr<FJsonValue> UnknownActionError(const FString& ResolveError, const TArray<FString>& Suggestions)
	{
		TSharedPtr<FJsonObject> Response = MakeShared<FJsonObject>();
		Response->SetBoolField(TEXT("success"), false);
		Response->SetStringField(TEXT("error"), ResolveError);
		TArray<TSharedPtr<FJsonValue>> Available;
		for (const FString& Name : Suggestions)
		{
			Available.Add(MakeShared<FJsonValueString>(Name));
		}
		Response->SetArrayField(TEXT("availableActions"), Available);
		return MCPResult(Response);
	}

	// The PIE instance id of a resolved PIE world, for echoing and for
	// scoping hold registry entries. INDEX_NONE when the engine has no
	// context for the world (never in practice).
	int32 ResolvePieInstanceId(UWorld* PieWorld)
	{
		if (GEngine)
		{
			if (const FWorldContext* Context = GEngine->GetWorldContextFromWorld(PieWorld))
			{
				return Context->PIEInstance;
			}
		}
		return INDEX_NONE;
	}
}

TSharedPtr<FJsonValue> FEditorHandlers::PieInjectKey(const TSharedPtr<FJsonObject>& Params)
{
	// Parameter validation runs before world resolution so a bad key or event
	// reports itself even with no PIE session up.
	FKey Key;
	FString ParseError;
	if (!UEMCPPieInput::ParseKeyName(OptionalString(Params, TEXT("key")), Key, ParseError))
	{
		return MCPError(ParseError);
	}
	if (Key.IsAxis2D() || Key.IsAxis3D())
	{
		return MCPError(FString::Printf(
			TEXT("'%s' is a %s axis key; pie_inject_key sends press/release events only - use pie_inject_input_action for analog axis input, or a 1D key such as MouseX."),
			*Key.GetFName().ToString(), Key.IsAxis2D() ? TEXT("2D") : TEXT("3D")));
	}

	EInputEvent InputEvent;
	const FString EventName = OptionalString(Params, TEXT("event"), TEXT("tap"));
	if (EventName.Equals(TEXT("press"), ESearchCase::IgnoreCase) || EventName.Equals(TEXT("pressed"), ESearchCase::IgnoreCase))
	{
		InputEvent = IE_Pressed;
	}
	else if (EventName.Equals(TEXT("release"), ESearchCase::IgnoreCase) || EventName.Equals(TEXT("released"), ESearchCase::IgnoreCase))
	{
		InputEvent = IE_Released;
	}
	else if (EventName.Equals(TEXT("tap"), ESearchCase::IgnoreCase))
	{
		InputEvent = IE_Pressed; // a tap is a press now plus a scheduled release
	}
	else
	{
		return MCPError(TEXT("event must be press, release or tap"));
	}

	UWorld* PieWorld = ResolveWorldFromParams(Params, TEXT("pie"));
	if (!PieWorld)
	{
		return MCPError(TEXT("PIE not running - start a session with editor(play_in_editor, pieAction=start) first"));
	}

	const int32 PlayerIndex = FMath::Max(0, OptionalInt(Params, TEXT("playerIndex"), 0));
	APlayerController* PC = UEMCPPieInput::ResolvePieController(PieWorld, PlayerIndex);
	if (!PC)
	{
		return MCPError(FString::Printf(TEXT("No player controller at index %d in the PIE session"), PlayerIndex));
	}

	const bool bReleased = InputEvent == IE_Released;
	// Digital keys are injected as full-down/full-up; analog 1D keys (MouseX)
	// ride the same 1.0 press amount, which a binding's modifiers rescale.
	const bool bConsumed = UEMCPPieInput::SendKeyEvent(PC, Key, InputEvent, bReleased ? 0.0f : 1.0f);
	if (EventName.Equals(TEXT("tap"), ESearchCase::IgnoreCase))
	{
		// Queue the matching release for a later frame: press and release in
		// the same frame would never be seen as a key-down by the game.
		UEMCPPieInput::FPieKeyReleaseRegistry::Get().ScheduleRelease(PC, Key);
	}

	TSharedPtr<FJsonObject> Response = MCPSuccess();
	Response->SetStringField(TEXT("key"), Key.GetFName().ToString());
	Response->SetStringField(TEXT("event"), EventName.ToLower());
	Response->SetNumberField(TEXT("playerIndex"), PlayerIndex);
	Response->SetBoolField(TEXT("injected"), true);
	Response->SetBoolField(TEXT("consumed"), bConsumed);
	const FInputDeviceId Device = UEMCPPieInput::ResolveInputDevice(PC);
	Response->SetNumberField(TEXT("inputDeviceId"), Device.GetId());
	Response->SetNumberField(TEXT("platformUserId"), PC->GetPlatformUserId().GetInternalId());
	if (Params->HasField(TEXT("pieInstance")))
	{
		Response->SetNumberField(TEXT("pieInstance"), ResolvePieInstanceId(PieWorld));
	}
	return MCPResult(Response);
}

TSharedPtr<FJsonValue> FEditorHandlers::PieInjectInputAction(const TSharedPtr<FJsonObject>& Params)
{
	TArray<FString> Suggestions;
	FString ResolveError;
	const UInputAction* Action = UEMCPPieInput::ResolveInputAction(
		OptionalString(Params, TEXT("action")), ResolveError, &Suggestions);
	if (!Action)
	{
		return UnknownActionError(ResolveError, Suggestions);
	}

	FInputActionValue Value;
	FString ValueError;
	if (!UEMCPPieInput::BuildInputActionValue(Params->TryGetField(TEXT("value")), Value, ValueError))
	{
		return MCPError(FString::Printf(
			TEXT("value does not fit this action: %s (action type: %s)"),
			*ValueError, UEMCPPieInput::DescribeInputActionValueType(Action)));
	}

	// Clamped both ways: a negative hold means none, and anything past the
	// registry ceiling is a caller bug rather than a hold to honor.
	double HoldSeconds = OptionalNumber(Params, TEXT("holdSeconds"), 0.0);
	HoldSeconds = FMath::Clamp(HoldSeconds, 0.0, UEMCPPieInput::MaxHoldSeconds);

	UWorld* PieWorld = ResolveWorldFromParams(Params, TEXT("pie"));
	if (!PieWorld)
	{
		return MCPError(TEXT("PIE not running - start a session with editor(play_in_editor, pieAction=start) first"));
	}

	const int32 PlayerIndex = FMath::Max(0, OptionalInt(Params, TEXT("playerIndex"), 0));
	UEnhancedInputLocalPlayerSubsystem* Subsystem =
		UEMCPPieInput::ResolveEnhancedInputSubsystem(UEMCPPieInput::ResolvePieController(PieWorld, PlayerIndex));
	if (!Subsystem)
	{
		return MCPError(FString::Printf(
			TEXT("The PIE player at index %d has no Enhanced Input subsystem - the project's input settings may not use Enhanced Input (PlayerInputClass)"), PlayerIndex));
	}

	Subsystem->InjectInputForAction(Action, Value, {}, {});
	const bool bHeld = HoldSeconds > 0.0;
	if (bHeld)
	{
		UEMCPPieInput::FPieInputHoldRegistry::Get().AddInputHold(
			PlayerIndex, ResolvePieInstanceId(PieWorld), Action, Value, HoldSeconds);
	}

	TSharedPtr<FJsonObject> Response = MCPSuccess();
	Response->SetStringField(TEXT("action"), Action->GetPathName());
	Response->SetStringField(TEXT("valueType"), UEMCPPieInput::DescribeInputActionValueType(Action));
	Response->SetNumberField(TEXT("playerIndex"), PlayerIndex);
	Response->SetNumberField(TEXT("holdSeconds"), HoldSeconds);
	Response->SetBoolField(TEXT("held"), bHeld);
	Response->SetBoolField(TEXT("injected"), true);
	if (Params->HasField(TEXT("pieInstance")))
	{
		Response->SetNumberField(TEXT("pieInstance"), ResolvePieInstanceId(PieWorld));
	}
	return MCPResult(Response);
}

TSharedPtr<FJsonValue> FEditorHandlers::PieReleaseInput(const TSharedPtr<FJsonObject>& Params)
{
	const bool bAll = OptionalBool(Params, TEXT("all"), false);
	const FString ActionSpec = OptionalString(Params, TEXT("action"));
	if (!bAll && ActionSpec.IsEmpty())
	{
		return MCPError(TEXT("pie_release_input requires a target: either 'all' (bool) or 'action' (name or /Game/... path)"));
	}
	if (bAll && !ActionSpec.IsEmpty())
	{
		return MCPError(TEXT("pie_release_input takes either 'all' or 'action', not both"));
	}

	UWorld* PieWorld = ResolveWorldFromParams(Params, TEXT("pie"));
	if (!PieWorld)
	{
		return MCPError(TEXT("PIE not running - start a session with editor(play_in_editor, pieAction=start) first"));
	}
	const int32 PieInstance = ResolvePieInstanceId(PieWorld);

	UEMCPPieInput::FPieInputHoldRegistry& Holds = UEMCPPieInput::FPieInputHoldRegistry::Get();
	TArray<UEMCPPieInput::FHeldInput> Dropped;
	if (bAll)
	{
		Dropped = Holds.DropAllHolds();
	}
	else
	{
		TArray<FString> Suggestions;
		FString ResolveError;
		const UInputAction* Action = UEMCPPieInput::ResolveInputAction(ActionSpec, ResolveError, &Suggestions);
		if (!Action)
		{
			return UnknownActionError(ResolveError, Suggestions);
		}
		Dropped = Holds.DropHoldsFor(Action, PieInstance);
	}

	// Best-effort zero injection: a hold that ends must not leave the action
	// stuck at its last held value (a trigger still firing after release).
	for (const UEMCPPieInput::FHeldInput& Hold : Dropped)
	{
		const UInputAction* Action = Hold.Action.Get();
		UWorld* TargetWorld = UEMCPPieInput::GetPieWorld(Hold.PIEInstance);
		if (!Action || !TargetWorld || TargetWorld->bIsTearingDown)
		{
			continue;
		}
		if (UEnhancedInputLocalPlayerSubsystem* Subsystem =
			UEMCPPieInput::ResolveEnhancedInputSubsystem(UEMCPPieInput::ResolvePieController(TargetWorld, Hold.PlayerIndex)))
		{
			Subsystem->InjectInputForAction(Action, UEMCPPieInput::ZeroInputActionValue(Action), {}, {});
		}
	}

	TSharedPtr<FJsonObject> Response = MCPSuccess();
	Response->SetNumberField(TEXT("released"), Dropped.Num());
	TArray<TSharedPtr<FJsonValue>> Released;
	for (const UEMCPPieInput::FHeldInput& Hold : Dropped)
	{
		if (Hold.Action.IsValid())
		{
			Released.Add(MakeShared<FJsonValueString>(Hold.Action->GetPathName()));
		}
	}
	Response->SetArrayField(TEXT("actions"), Released);
	return MCPResult(Response);
}
