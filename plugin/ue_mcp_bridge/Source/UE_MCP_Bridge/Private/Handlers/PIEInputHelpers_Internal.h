// PIE input injection plumbing shared by the PIE-input handlers and the
// UE.MCP.PIE.Input automation tests: raw key event dispatch, Enhanced Input
// action resolution, and the hold registry that re-applies a held action
// every frame until its duration runs out.
//
// Inline in a named namespace: this header is included from several
// translation units of the unity-built module, and file-local copies would
// collide under C2084.
//
// Portions adapted from Monolith (MIT, github.com/tumourlove/monolith):
// FPieInputHoldRegistry follows Monolith's registry of the same name - one
// FTSTicker re-applies every active hold each frame, self-unregisters when
// none remain, and a PIE-end delegate clears the registry so nothing keeps
// injecting into a torn-down world. Two deliberate differences: a hold
// carries a duration in seconds rather than a frame count, because the
// actions take holdSeconds; and a tick that finds no live PIE world ages the
// holds out instead of dropping them at once. Injection is skipped either
// way, so a dead world is never touched - the aging path exists because the
// handler refuses to queue holds without PIE and the PIE-end delegate clears
// everything, so production never sits in that state, while the tests need
// to drive expiry without a real PIE session.

#pragma once

#include "CoreMinimal.h"
#include "Containers/Ticker.h"
#include "CoreGlobals.h"
#include "Dom/JsonValue.h"
#include "Editor.h"
#include "Engine/Engine.h"
#include "Engine/LocalPlayer.h"
#include "Engine/World.h"
#include "GameFramework/PlayerController.h"
#include "GameFramework/PlayerInput.h"
#include "GameFramework/InputSettings.h"
#include "GenericPlatform/GenericPlatformInputDeviceMapper.h"
#include "HandlerUtils.h"
#include "HAL/PlatformTime.h"
#include "InputAction.h"
#include "InputActionValue.h"
#include "InputCoreTypes.h"
#include "InputKeyEventArgs.h"
#include "Kismet/GameplayStatics.h"
#include "EnhancedInputSubsystems.h"
#include "Misc/PackageName.h"
#include "Modules/ModuleManager.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "UObject/UObjectGlobals.h"

namespace UEMCPPieInput
{
	// How many known action names an unresolved-action error may list. A cap
	// keeps the error readable on projects with hundreds of IA assets.
	constexpr int32 MaxActionSuggestions = 8;

	// Frames between a tap's press and its scheduled release. Two (not one)
	// guarantee at least one full PIE world tick runs between the events no
	// matter whether this ticker fired before or after the world tick in the
	// frame that queued them.
	constexpr uint32 TapReleaseFrameGap = 2;

	// Upper bound for holdSeconds: a hold that outlives this is almost
	// certainly a caller bug (a stuck throttle), and the PIE-end delegate
	// clears everything anyway.
	constexpr double MaxHoldSeconds = 60.0;

	/** The PIE world an input targets, or nullptr. INDEX_NONE = first available. */
	inline UWorld* GetPieWorld(int32 PIEInstance = INDEX_NONE)
	{
		return GetPIEWorldByInstance(PIEInstance);
	}

	/** The player controller of a PIE world at a player index, or nullptr. */
	inline APlayerController* ResolvePieController(UWorld* PieWorld, int32 PlayerIndex)
	{
		if (!PieWorld)
		{
			return nullptr;
		}
		return UGameplayStatics::GetPlayerController(PieWorld, PlayerIndex);
	}

	/**
	 * The input device stamped on injected events: the primary device of the
	 * controller's platform user, so APlayerController::InputKey's
	 * bFilterInputByPlatformUser check accepts them. Falls back to the
	 * mapper's default device when the user has no mapped device.
	 */
	inline FInputDeviceId ResolveInputDevice(const APlayerController* PC)
	{
		IPlatformInputDeviceMapper& Mapper = IPlatformInputDeviceMapper::Get();
		FInputDeviceId Device = Mapper.GetPrimaryInputDeviceForUser(PC->GetPlatformUserId());
		if (!Device.IsValid())
		{
			Device = Mapper.GetDefaultInputDevice();
		}
		return Device;
	}

	/**
	 * Send one key event through APlayerController::InputKey. UE 5.5 has no
	 * FInputKeyEventArgs overload on APlayerController and no
	 * FInputKeyEventArgs::CreateSimulated (both arrive in later engines), so
	 * the event goes through FInputKeyParams - the 5.5 form of the same call -
	 * with the input device resolved the same way a real device event would
	 * be, which is what satisfies the platform-user filter.
	 */
	inline bool SendKeyEvent(APlayerController* PC, const FKey& Key, EInputEvent Event, float Amount)
	{
		if (!PC || !PC->PlayerInput)
		{
			return false;
		}
		const FInputDeviceId Device = ResolveInputDevice(PC);
		const FInputKeyParams Params(Key, Event, static_cast<double>(Amount), /*bGamepadOverride=*/false, Device);
		return PC->InputKey(Params);
	}

	/** Parse an FKey by EKeys name and confirm it is registered. */
	inline bool ParseKeyName(const FString& Name, FKey& OutKey, FString& OutError)
	{
		const FString Trimmed = Name.TrimStartAndEnd();
		if (Trimmed.IsEmpty())
		{
			OutError = TEXT("key name is empty");
			return false;
		}
		OutKey = FKey(FName(*Trimmed));
		if (!OutKey.IsValid())
		{
			OutError = FString::Printf(
				TEXT("'%s' is not a valid FKey name. Use EKeys names such as SpaceBar, E, LeftShift, LeftMouseButton, Gamepad_FaceButton_Bottom, MouseX."),
				*Trimmed);
			return false;
		}
		return true;
	}

	/**
	 * Resolve a UInputAction from a path or short name. A path-like string is
	 * loaded directly (works for loaded transient actions too); otherwise the
	 * asset registry is searched for a UInputAction whose asset name matches,
	 * first match winning when several share the name. Always fills
	 * OutSuggestions with up to MaxActionSuggestions known action names
	 * (sorted) so a miss can say what does exist.
	 */
	inline const UInputAction* ResolveInputAction(const FString& Spec, FString& OutError,
		TArray<FString>* OutSuggestions = nullptr)
	{
		if (OutSuggestions)
		{
			OutSuggestions->Reset();
		}
		if (Spec.IsEmpty())
		{
			OutError = TEXT("action name is empty");
			return nullptr;
		}

		// Collect known names first: the miss errors list them either way.
		TArray<FString> KnownNames;
		if (GEditor && UInputAction::StaticClass())
		{
			if (FAssetRegistryModule* AssetRegistryModule = FModuleManager::GetModulePtr<FAssetRegistryModule>(TEXT("AssetRegistry")))
			{
				TArray<FAssetData> Assets;
				AssetRegistryModule->Get().GetAssetsByClass(
					FTopLevelAssetPath(TEXT("/Script/EnhancedInput"), TEXT("InputAction")), Assets, /*bSearchSubClasses=*/true);
				for (const FAssetData& Data : Assets)
				{
					KnownNames.Add(Data.AssetName.ToString());
				}
			}
		}
		KnownNames.Sort();

		auto FillSuggestions = [KnownNames](TArray<FString>* Out)
		{
			if (!Out)
			{
				return;
			}
			const int32 Count = FMath::Min(KnownNames.Num(), MaxActionSuggestions);
			for (int32 Index = 0; Index < Count; ++Index)
			{
				Out->Add(KnownNames[Index]);
			}
		};

		if (Spec.StartsWith(TEXT("/")))
		{
			if (const UInputAction* Action = LoadObject<UInputAction>(nullptr, *Spec))
			{
				return Action;
			}
			OutError = FString::Printf(TEXT("No UInputAction asset at path '%s'"), *Spec);
			FillSuggestions(OutSuggestions);
			return nullptr;
		}

		const UInputAction* FirstMatch = nullptr;
		int32 MatchCount = 0;
		if (FAssetRegistryModule* AssetRegistryModule = FModuleManager::GetModulePtr<FAssetRegistryModule>(TEXT("AssetRegistry")))
		{
			IAssetRegistry& Registry = AssetRegistryModule->Get();
			TArray<FAssetData> Assets;
			Registry.GetAssetsByClass(
				FTopLevelAssetPath(TEXT("/Script/EnhancedInput"), TEXT("InputAction")), Assets, /*bSearchSubClasses=*/true);
			for (const FAssetData& Data : Assets)
			{
				if (Data.AssetName.ToString() == Spec)
				{
					if (const UInputAction* Action = Cast<UInputAction>(Data.GetAsset()))
					{
						if (!FirstMatch)
						{
							FirstMatch = Action;
						}
						++MatchCount;
					}
				}
			}
		}
		if (FirstMatch)
		{
			return FirstMatch;
		}

		FillSuggestions(OutSuggestions);
		if (KnownNames.Num() == 0)
		{
			OutError = FString::Printf(
				TEXT("No UInputAction named '%s' is registered in the asset registry (no UInputAction assets exist in this project). Pass a /Game/... path to load directly."),
				*Spec);
		}
		else
		{
			FString Listed;
			const int32 Count = FMath::Min(KnownNames.Num(), MaxActionSuggestions);
			for (int32 Index = 0; Index < Count; ++Index)
			{
				Listed += (Index > 0 ? TEXT(", ") : TEXT("")) + KnownNames[Index];
			}
			OutError = FString::Printf(
				TEXT("No UInputAction named '%s' found. Known actions: %s%s. Pass a /Game/... path to load directly."),
				*Spec, *Listed, KnownNames.Num() > MaxActionSuggestions ? TEXT(", ...") : TEXT(""));
		}
		return nullptr;
	}

	/**
	 * Build an FInputActionValue from a JSON value by shape: bool -> Boolean,
	 * number -> Axis1D, array[2] -> Axis2D, array[3] -> Axis3D. Returns false
	 * with a reason on any other shape.
	 */
	inline bool BuildInputActionValue(const TSharedPtr<FJsonValue>& Value, FInputActionValue& OutValue, FString& OutError)
	{
		if (!Value.IsValid())
		{
			OutError = TEXT("value is missing");
			return false;
		}
		switch (Value->Type)
		{
		case EJson::Boolean:
			OutValue = FInputActionValue(Value->AsBool());
			return true;
		case EJson::Number:
			OutValue = FInputActionValue(static_cast<float>(Value->AsNumber()));
			return true;
		case EJson::Array:
		{
			const TArray<TSharedPtr<FJsonValue>>& Arr = Value->AsArray();
			if (Arr.Num() == 2)
			{
				OutValue = FInputActionValue(FVector2D(Arr[0]->AsNumber(), Arr[1]->AsNumber()));
				return true;
			}
			if (Arr.Num() == 3)
			{
				OutValue = FInputActionValue(FVector(Arr[0]->AsNumber(), Arr[1]->AsNumber(), Arr[2]->AsNumber()));
				return true;
			}
			OutError = FString::Printf(TEXT("value array must have 2 (Axis2D) or 3 (Axis3D) elements, got %d"), Arr.Num());
			return false;
		}
		default:
			OutError = TEXT("value must be a bool, a number, or an array of 2 or 3 numbers");
			return false;
		}
	}

	/** Zero value of an action's own type, for releasing it cleanly. */
	inline FInputActionValue ZeroInputActionValue(const UInputAction* Action)
	{
		if (!Action)
		{
			return FInputActionValue(false);
		}
		switch (Action->ValueType)
		{
		case EInputActionValueType::Boolean: return FInputActionValue(false);
		case EInputActionValueType::Axis2D:  return FInputActionValue(FVector2D::ZeroVector);
		case EInputActionValueType::Axis3D:  return FInputActionValue(FVector::ZeroVector);
		case EInputActionValueType::Axis1D:
		default:                             return FInputActionValue(0.0f);
		}
	}

	/** Short type name of an action's value type, for responses. */
	inline const TCHAR* DescribeInputActionValueType(const UInputAction* Action)
	{
		if (!Action)
		{
			return TEXT("unknown");
		}
		switch (Action->ValueType)
		{
		case EInputActionValueType::Boolean: return TEXT("boolean");
		case EInputActionValueType::Axis1D:  return TEXT("axis1D");
		case EInputActionValueType::Axis2D:  return TEXT("axis2D");
		case EInputActionValueType::Axis3D:  return TEXT("axis3D");
		}
		return TEXT("unknown");
	}

	/** The Enhanced Input subsystem of a PIE player controller, or nullptr. */
	inline UEnhancedInputLocalPlayerSubsystem* ResolveEnhancedInputSubsystem(APlayerController* PC)
	{
		if (!PC)
		{
			return nullptr;
		}
		// UE 5.5 has no ULocalPlayer::GetSubsystemFromController (a later-engine
		// helper): resolve through the controller's local player instead.
		ULocalPlayer* LocalPlayer = PC->GetLocalPlayer();
		return LocalPlayer ? LocalPlayer->GetSubsystem<UEnhancedInputLocalPlayerSubsystem>() : nullptr;
	}

	// ── Held Enhanced Input actions ────────────────────────────────────────

	struct FHeldInput
	{
		int32 OwnerSerial = 0; // 0 is direct input
		int32 PlayerIndex = 0;
		int32 PIEInstance = INDEX_NONE;
		TWeakObjectPtr<const UInputAction> Action;
		FInputActionValue Value;
		double SecondsRemaining = 0.0;
	};

	/**
	 * Registry of held Enhanced Input actions. A single shared FTSTicker
	 * re-injects every active hold each frame; a hold counts down its
	 * remaining seconds per tick and is dropped at zero, and when no holds
	 * remain the ticker self-unregisters. Re-adding a hold for the same
	 * (PIE instance, player, action) replaces it - latest write wins - so a
	 * caller re-timing a hold does not stack re-injections. ClearAll() is
	 * wired to the editor's PIE-end delegate: without it a PIE that ends
	 * mid-hold would either keep injecting into a dead world or leave the
	 * ticker bound to freed state (see the Monolith note above).
	 */
	class FPieInputHoldRegistry
	{
	public:
		static FPieInputHoldRegistry& Get()
		{
			static FPieInputHoldRegistry Singleton;
			return Singleton;
		}

		/** Queue a hold. No-op without an action or a positive duration. */
		bool AddInputHold(int32 PlayerIndex, int32 PIEInstance, const UInputAction* Action,
			const FInputActionValue& Value, double HoldSeconds, int32 OwnerSerial = 0)
		{
			if (!Action || HoldSeconds <= 0.0)
			{
				return false;
			}
			for (FHeldInput& Hold : Holds)
			{
				if (Hold.PIEInstance == PIEInstance && Hold.PlayerIndex == PlayerIndex && Hold.Action.Get() == Action)
				{
					if (Hold.OwnerSerial != OwnerSerial) return false;
					Hold.Value = Value;
					Hold.SecondsRemaining = HoldSeconds;
					EnsureTicker();
					return true;
				}
			}
			FHeldInput New;
			New.OwnerSerial = OwnerSerial;
			New.PlayerIndex = PlayerIndex;
			New.PIEInstance = PIEInstance;
			New.Action = Action;
			New.Value = Value;
			New.SecondsRemaining = HoldSeconds;
			Holds.Add(New);
			EnsureTicker();
			return true;
		}

		/** A null action selects all actions in the specified world. */
		TArray<FHeldInput> DropHoldsFor(const UInputAction* Action, int32 PIEInstance, int32 OwnerSerial = INDEX_NONE)
		{
			TArray<FHeldInput> Dropped;
			for (int32 Index = Holds.Num() - 1; Index >= 0; --Index)
			{
				if ((!Action || Holds[Index].Action.Get() == Action) && Holds[Index].PIEInstance == PIEInstance &&
					(OwnerSerial == INDEX_NONE || Holds[Index].OwnerSerial == OwnerSerial))
				{
					Dropped.Add(Holds[Index]);
					Holds.RemoveAt(Index);
				}
			}
			MaybeStopTicker();
			return Dropped;
		}

		static void ReleaseInputs(const TArray<FHeldInput>& Dropped)
		{
			for (const FHeldInput& Hold : Dropped)
			{
				const UInputAction* Action = Hold.Action.Get();
				UWorld* World = GetPieWorld(Hold.PIEInstance);
				if (!Action || !World || World->bIsTearingDown) continue;
				if (auto* Subsystem = ResolveEnhancedInputSubsystem(ResolvePieController(World, Hold.PlayerIndex)))
				{
					Subsystem->InjectInputForAction(Action, ZeroInputActionValue(Action), {}, {});
				}
			}
		}

		/** Remove every hold; returns the holds dropped, for zero-injection. */
		TArray<FHeldInput> DropAllHolds()
		{
			TArray<FHeldInput> Dropped = MoveTemp(Holds);
			Holds.Reset();
			MaybeStopTicker();
			return Dropped;
		}

		int32 HeldCount() const { return Holds.Num(); }

		/** True while the shared re-injection ticker is registered. */
		bool IsTickerRunning() const { return TickerHandle.IsValid(); }

		/**
		 * Advance every hold by DeltaSeconds, injecting into a live PIE world
		 * where one exists. Public so the automation tests can drive expiry
		 * deterministically without waiting real frames; the FTSTicker
		 * delegate below calls the same entry point each engine frame.
		 */
		bool Tick(float DeltaSeconds)
		{
			for (int32 Index = Holds.Num() - 1; Index >= 0; --Index)
			{
				FHeldInput& Hold = Holds[Index];
				const UInputAction* Action = Hold.Action.Get();
				bool bDropped = (Action == nullptr);
				const bool bExpired = (Hold.SecondsRemaining -= DeltaSeconds) <= 0.0;
				if (!bDropped)
				{
					UWorld* PieWorld = GetPieWorld(Hold.PIEInstance);
					// A live world is required for the injection itself. With
					// no world the hold simply keeps aging - PIE-end clears
					// the registry anyway, so this only ever matters for the
					// window before that delegate fires.
					if (PieWorld && !PieWorld->bIsTearingDown)
					{
						if (UEnhancedInputLocalPlayerSubsystem* Subsystem =
							ResolveEnhancedInputSubsystem(ResolvePieController(PieWorld, Hold.PlayerIndex)))
						{
							Subsystem->InjectInputForAction(Action, bExpired ? ZeroInputActionValue(Action) : Hold.Value, {}, {});
						}
						else
						{
							bDropped = true; // no subsystem to receive the input - stop trying
						}
					}
				}
				if (bDropped || bExpired)
				{
					Holds.RemoveAt(Index);
				}
			}
			return Holds.Num() > 0;
		}

		/** Drop every hold and remove the shared ticker (PIE end, shutdown). */
		void ClearAll()
		{
			Holds.Reset();
			StopTicker();
		}

	private:
		FPieInputHoldRegistry() = default;

		void EnsureTicker()
		{
			if (TickerHandle.IsValid())
			{
				return;
			}
			TickerHandle = FTSTicker::GetCoreTicker().AddTicker(
				FTickerDelegate::CreateRaw(this, &FPieInputHoldRegistry::OnTick), 0.0f);
		}

		// StopTicker is only reached through ClearAll. A Tick() that empties
		// the registry returns false, which makes the engine auto-remove the
		// ticker on the next engine tick; the cached handle is reset there so
		// EnsureTicker can register a fresh one. RemoveTicker is a static
		// FTSTicker API in 5.5 (Containers/Ticker.h), unlike AddTicker.
		void StopTicker()
		{
			if (TickerHandle.IsValid())
			{
				FTSTicker::RemoveTicker(TickerHandle);
				TickerHandle.Reset();
			}
		}

		void MaybeStopTicker()
		{
			// Direct calls (handler releases, tests) empty the registry
			// outside the engine tick, so the ticker must be pulled here
			// rather than left to the return-false path.
			if (Holds.Num() == 0)
			{
				StopTicker();
			}
		}

		// The handle is dropped only here, where a false return really
		// deregisters the ticker. A direct Tick() that empties the registry
		// leaves the ticker registered, so EnsureTicker must keep seeing the
		// handle and not add a second ticker beside it.
		bool OnTick(float DeltaSeconds)
		{
			const bool bKeep = Tick(DeltaSeconds);
			if (!bKeep)
			{
				TickerHandle.Reset();
			}
			return bKeep;
		}

		TArray<FHeldInput> Holds;
		FTSTicker::FDelegateHandle TickerHandle;
	};

	// ── Scheduled key releases (tap) ───────────────────────────────────────

	struct FPendingKeyRelease
	{
		TWeakObjectPtr<APlayerController> Controller;
		FKey Key;
		uint64 ReleaseFrame = 0;
	};

	/**
	 * Releases a tap's key on a later engine frame: a press and its release
	 * must not land in the same frame or no game tick ever sees the key down.
	 * The shared ticker checks GFrameCounter against each entry's release
	 * frame and sends IE_Released once due. Cleared on PIE end.
	 */
	class FPieKeyReleaseRegistry
	{
	public:
		static FPieKeyReleaseRegistry& Get()
		{
			static FPieKeyReleaseRegistry Singleton;
			return Singleton;
		}

		void ScheduleRelease(APlayerController* PC, const FKey& Key, uint32 FramesAhead = TapReleaseFrameGap)
		{
			if (!PC)
			{
				return;
			}
			FPendingKeyRelease Pending;
			Pending.Controller = PC;
			Pending.Key = Key;
			Pending.ReleaseFrame = GFrameCounter + FramesAhead;
			PendingReleases.Add(Pending);
			EnsureTicker();
		}

		int32 PendingCount() const { return PendingReleases.Num(); }

		bool IsTickerRunning() const { return TickerHandle.IsValid(); }

		bool Tick()
		{
			for (int32 Index = PendingReleases.Num() - 1; Index >= 0; --Index)
			{
				FPendingKeyRelease& Pending = PendingReleases[Index];
				APlayerController* PC = Pending.Controller.Get();
				if (!PC || !PC->GetWorld() || PC->GetWorld()->bIsTearingDown)
				{
					PendingReleases.RemoveAt(Index); // world is gone - nothing to release into
					continue;
				}
				if (GFrameCounter >= Pending.ReleaseFrame)
				{
					SendKeyEvent(PC, Pending.Key, IE_Released, 0.0f);
					PendingReleases.RemoveAt(Index);
				}
			}
			return PendingReleases.Num() > 0;
		}

		void ClearAll()
		{
			PendingReleases.Reset();
			if (TickerHandle.IsValid())
			{
				FTSTicker::RemoveTicker(TickerHandle);
				TickerHandle.Reset();
			}
		}

	private:
		FPieKeyReleaseRegistry() = default;

		void EnsureTicker()
		{
			if (!TickerHandle.IsValid())
			{
				TickerHandle = FTSTicker::GetCoreTicker().AddTicker(
					FTickerDelegate::CreateRaw(this, &FPieKeyReleaseRegistry::OnTick), 0.0f);
			}
		}

		// Same handle policy as the hold registry: dropped only where the
		// false return deregisters the ticker.
		bool OnTick(float /*DeltaTime*/)
		{
			const bool bKeep = Tick();
			if (!bKeep)
			{
				TickerHandle.Reset();
			}
			return bKeep;
		}

		TArray<FPendingKeyRelease> PendingReleases;
		FTSTicker::FDelegateHandle TickerHandle;
	};

	// ── PIE-end cleanup ────────────────────────────────────────────────────

	/**
	 * Drop all per-session input state. This is the exact function the
	 * editor's PIE-end delegate is bound to: PrePIEEnded fires before the
	 * PIE world is torn down, which is the safer point to stop the re-apply
	 * tickers, and both ClearAll()s are idempotent. Public so the automation
	 * tests can drive it without broadcasting the global delegate, whose
	 * other subscribers expect a real session ending.
	 */
	inline void NotifyPieEnded(bool /*bIsSimulating*/)
	{
		FPieInputHoldRegistry::Get().ClearAll();
		FPieKeyReleaseRegistry::Get().ClearAll();
	}

	/** Bind the PIE-end delegate once per process. Idempotent. */
	inline void EnsurePieEndHook()
	{
		static FDelegateHandle HookHandle;
		if (!HookHandle.IsValid())
		{
			HookHandle = FEditorDelegates::PrePIEEnded.AddStatic(&NotifyPieEnded);
		}
	}

	/** Whether the PIE-end delegate currently has our cleanup bound. */
	inline bool IsPieEndHookBound()
	{
		return FEditorDelegates::PrePIEEnded.IsBound();
	}
}
