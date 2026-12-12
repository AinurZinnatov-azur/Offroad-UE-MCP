// PIE session plumbing shared by the pie_session_* handlers and the
// UE.MCP.PIE.Session automation tests: a session manager that starts PIE (or
// attaches to a running session), replays a scripted input timeline once the
// PIE world is up, samples actor properties on a tick cadence, captures
// viewport frames, and accumulates everything for pie_session_poll to page
// through.
//
// Inline in a named namespace: this header is included from several
// translation units of the unity-built module, and file-local copies would
// collide under C2084.
//
// The bridge answers each request synchronously, so nothing here advances a
// session from a handler: the only pump is the FTSTicker below (advancing a
// session synchronously inside poll would burn real PIE frames inside a
// bridge call). Sessions survive until pie_session_stop or eviction, so a
// client can poll at its own pace and never lose data between polls.
//
// Portions adapted from Monolith (MIT, github.com/tumourlove/monolith):
// FPieSessionManager follows Monolith's FPieSmokeSessionManager - a ticker
// drives sessions, finished sessions are stored for polling, PIE that was
// started for a session is ended when the last session finishes, and the
// PIE-end delegates stop sessions whose world went away. Two deliberate
// differences: sessions are addressed by an id the start call returns, so
// several can coexist and old ones are evicted past a cap (Monolith kept one
// implicit session); and the state machine is split into AdvanceSession(),
// which takes the world explicitly and only touches session state, so the
// automation tests can drive it against a stand-in world instead of needing
// a real PIE session that a -nullrhi automation run cannot create.

#pragma once

#include "CoreMinimal.h"
#include "Containers/Ticker.h"
#include "CoreGlobals.h"
#include "Dom/JsonValue.h"
#include "Dom/JsonObject.h"
#include "Editor.h"
#include "Engine/Engine.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "GameFramework/Actor.h"
#include "Engine/GameViewportClient.h"
#include "GameFramework/PlayerController.h"
#include "HandlerUtils.h"
#include "Handlers/PIEInputHelpers_Internal.h"
#include "HandlerJsonProperty.h"
#include "HAL/PlatformFileManager.h"
#include "HAL/PlatformTime.h"
#include "InputActionValue.h"
#include "IImageWrapper.h"
#include "Kismet/GameplayStatics.h"
#include "Misc/OutputDevice.h"
#include "Misc/FileHelper.h"
#include "Framework/Application/SlateApplication.h"
#include "IImageWrapperModule.h"
#include "Modules/ModuleManager.h"
// This engine's GameViewportClient.h forward-declares SViewport only, and the
// frame capture upcasts its widget to SWidget. Completing the type here also
// keeps std::is_convertible_v<SViewport*, SWidget*> from being instantiated
// (and cached false for the whole translation unit) while SViewport is still
// incomplete, which would poison every later SViewport -> SWidget upcast.
#include "Widgets/SViewport.h"

namespace UEMCPPieSession
{
	// Session ids are process-lifetime serials: short, sortable, and unique
	// without a clock.
	constexpr int32 MaxStoredSessions = 10;
	constexpr int32 MaxSamplesPerSession = 4096;
	constexpr int32 MaxPollResults = 2000;
	constexpr int32 DefaultPollResults = 200;
	constexpr int32 MaxLogErrorsPerPoll = 50;
	constexpr int32 MaxFramesPerPoll = 20;
	// A session that cannot reach a begun-play PIE world within this window is
	// failed rather than kept "starting" forever (asset loading, a compile
	// dialog sitting in a queue, anything).
	constexpr double StartWaitTimeoutSeconds = 60.0;
	constexpr double DefaultMaxSeconds = 60.0;
	constexpr double MaxMaxSeconds = 600.0;
	// Sampled values reuse ExportTextItem_Direct and are capped so a huge
	// array property cannot flood a poll response.
	constexpr int32 MaxSampleValueChars = 300;

	enum class EPieSessionState : uint8
	{
		Starting,
		Running,
		Finished, // ran to maxSeconds
		Failed,   // PIE never became playable within the start timeout
		Stopped,  // pie_session_stop, or PIE ended out from under the session
	};

	inline const TCHAR* StateToString(EPieSessionState State)
	{
		switch (State)
		{
		case EPieSessionState::Starting: return TEXT("starting");
		case EPieSessionState::Running:  return TEXT("running");
		case EPieSessionState::Finished: return TEXT("finished");
		case EPieSessionState::Failed:   return TEXT("failed");
		case EPieSessionState::Stopped:  return TEXT("stopped");
		}
		return TEXT("unknown");
	}

	// One scripted timeline entry. Exactly one of Action/Key is set - the
	// handler refuses entries naming both or neither. A key entry with a hold
	// gets a release-phase entry appended at start time (keys have no hold
	// registry to lean on); held actions use the pie-input hold registry.
	struct FScriptedInput
	{
		double AtSeconds = 0.0;
		bool bIsAction = false;
		TWeakObjectPtr<const UInputAction> Action;
		FInputActionValue Value;
		FKey Key;
		double HoldSeconds = 0.0;
		bool bReleasePhase = false; // fires IE_Released for a held key
		bool bFired = false;
		TWeakObjectPtr<APlayerController> PressController;
		bool bKeyReleased = false;
		FString Outcome;
	};

	// What to sample, and how often (in session ticks).
	struct FSampleSpec
	{
		FString ActorLabel;
		bool bPawn = false;
		TArray<FString> Properties;
		int32 EveryTicks = 1;
	};

	struct FSampleRow
	{
		double AtSeconds = 0.0;
		int32 Tick = 0;
		bool bTargetFound = false;
		FString Target;
		TSharedPtr<FJsonObject> Values;
		TArray<TSharedPtr<FJsonValue>> Missing;
		FString Note;
	};

	struct FFrameRow
	{
		double AtSeconds = 0.0;
		int32 Tick = 0;
		bool bOk = false;
		FString File;
		int32 Width = 0;
		int32 Height = 0;
		FString Note;
	};

	struct FSessionLogLine
	{
		double AtSeconds = 0.0;
		FString Message;
	};

	// Error/Fatal log lines captured while the session runs, timestamped
	// relative to the capture's start (which is the session's start). A poll
	// reads the ring buffer without ever touching the session pump.
	class FSessionLogCapture : public FOutputDevice
	{
	public:
		virtual void Serialize(const TCHAR* Data, ELogVerbosity::Type Verbosity, const FName& Category) override
		{
			// VerbosityMask strips the color/flag bits some loggers set.
			if ((Verbosity & ELogVerbosity::VerbosityMask) > ELogVerbosity::Error)
			{
				return;
			}
			FScopeLock Lock(&Mutex);
			FSessionLogLine Line;
			Line.AtSeconds = FPlatformTime::Seconds() - StartSeconds;
			Line.Message = FString::Printf(TEXT("[%s] %s"), *Category.ToString(), Data);
			Lines.Add(MoveTemp(Line));
			if (Lines.Num() > MaxLines)
			{
				Lines.RemoveAt(0);
			}
		}

		TArray<FSessionLogLine> CopyLines() const
		{
			FScopeLock Lock(&Mutex);
			return Lines;
		}

	private:
		static constexpr int32 MaxLines = 256;
		TArray<FSessionLogLine> Lines;
		double StartSeconds = FPlatformTime::Seconds();
		mutable FCriticalSection Mutex;
	};

	// The PIE actor addressed by a sample's actorLabel. Labels are matched
	// case-insensitively, the way the editor's own outliner search does.
	inline AActor* FindPieActorByLabel(UWorld* World, const FString& Label)
	{
		if (!World)
		{
			return nullptr;
		}
		for (TActorIterator<AActor> It(World); It; ++It)
		{
			if (It->GetActorLabel().Equals(Label, ESearchCase::IgnoreCase))
			{
				return *It;
			}
		}
		return nullptr;
	}

	// One session: its config, its accumulated data, and its bookkeeping.
	// Data only - all transitions live in FPieSessionManager.
	struct FPieSession
	{
		FString Id;
		EPieSessionState State = EPieSessionState::Starting;
		int32 Serial = 0;
		double MaxSeconds = DefaultMaxSeconds;
		bool bStartedPie = false; // this session launched PIE and owns ending it
		int32 PIEInstance = INDEX_NONE;
		double CreatedSeconds = 0.0;
		double RunningSeconds = 0.0; // when Starting flipped to Running
		double EndSeconds = 0.0;
		double Elapsed = 0.0;        // game-time seconds since the world was ready
		double StartWaitSeconds = 0.0;
		int32 Ticks = 0;
		FString Reason; // why a terminal state was reached, for poll

		TArray<FScriptedInput> Inputs;
		bool bHasSample = false;
		FSampleSpec Sample;
		TArray<FSampleRow> Samples;
		TArray<FFrameRow> Frames;
		int32 TicksSinceFrame = 0;
		int32 CaptureEveryTicks = 0;
		FString FrameOutputDir;
		int32 NextFrameIndex = 0;

		// Shared ref so poll can read lines from an already-uninstalled
		// capture of a terminal session.
		TSharedPtr<FSessionLogCapture> LogCapture;

		bool IsTerminal() const
		{
			return State == EPieSessionState::Finished || State == EPieSessionState::Failed || State == EPieSessionState::Stopped;
		}

		// Elapsed seconds for a poll: frozen at the end once terminal, and
		// while still starting the start-wait is what moves - a client
		// polling a stuck "starting" session deserves to see time progress.
		double ElapsedForReport() const
		{
			if (State == EPieSessionState::Running)
			{
				return Elapsed;
			}
			if (State == EPieSessionState::Starting)
			{
				return StartWaitSeconds;
			}
			return Elapsed;
		}
	};

	// One viewport frame of the session's PIE world, PNG-encoded to
	// Session.FrameOutputDir. Best-effort: a failure is a row with a note
	// (headless runs have no game viewport at all), never a session failure.
	// The output directory is created lazily, right before the first write.
	inline FFrameRow CaptureSessionFrame(FPieSession& Session, UWorld* World)
	{
		FFrameRow Row;
		Row.AtSeconds = Session.Elapsed;
		Row.Tick = Session.Ticks;
		UGameViewportClient* Viewport = World ? World->GetGameViewport() : nullptr;
		TSharedPtr<SWidget> ViewportWidget = Viewport ? Viewport->GetGameViewportWidget() : nullptr;
		if (!ViewportWidget.IsValid())
		{
			Row.Note = TEXT("no game viewport to capture");
			return Row;
		}

		TArray<FColor> Pixels;
		FIntVector Size = FIntVector::ZeroValue;
		if (!FSlateApplication::Get().TakeScreenshot(ViewportWidget.ToSharedRef(), Pixels, Size) || Pixels.Num() == 0)
		{
			Row.Note = TEXT("viewport screenshot failed");
			return Row;
		}
		for (FColor& Pixel : Pixels)
		{
			Pixel.A = 255;
		}

		IImageWrapperModule& ImageWrapperModule =
			FModuleManager::LoadModuleChecked<IImageWrapperModule>(FName("ImageWrapper"));
		const TSharedPtr<IImageWrapper> PngWrapper = ImageWrapperModule.CreateImageWrapper(EImageFormat::PNG);
		if (!PngWrapper.IsValid()
			|| !PngWrapper->SetRaw(Pixels.GetData(), Pixels.Num() * sizeof(FColor), Size.X, Size.Y, ERGBFormat::BGRA, 8))
		{
			Row.Note = TEXT("PNG encode failed");
			return Row;
		}

		if (!FPaths::DirectoryExists(Session.FrameOutputDir))
		{
			FPlatformFileManager::Get().GetPlatformFile().CreateDirectoryTree(*Session.FrameOutputDir);
		}
		Row.File = FPaths::Combine(Session.FrameOutputDir, FString::Printf(TEXT("frame_%03d.png"), Session.NextFrameIndex++));
		if (!FFileHelper::SaveArrayToFile(PngWrapper->GetCompressed(100), *Row.File))
		{
			Row.Note = FString::Printf(TEXT("could not write %s"), *Row.File);
			Row.File.Reset();
			return Row;
		}
		Row.bOk = true;
		Row.Width = Size.X;
		Row.Height = Size.Y;
		return Row;
	}

	inline void ReleaseScriptedKey(const FScriptedInput& Press, FScriptedInput& Release, const TCHAR* Outcome)
	{
		Release.bFired = true;
		APlayerController* PC = Press.PressController.Get();
		if (!PC || !PC->PlayerInput)
		{
			Release.Outcome = Press.PressController.IsStale()
				? TEXT("the original player controller is gone")
				: TEXT("the original player input is unavailable");
			return;
		}
		// InputKey reports whether a binding consumed the event. An unbound
		// key still updates the player's key state.
		UEMCPPieInput::SendKeyEvent(PC, Release.Key, IE_Released, 0.0f);
		Release.bKeyReleased = true;
		Release.Outcome = Outcome;
	}

	inline void ReleasePendingKeys(FPieSession& Session, const TCHAR* Outcome)
	{
		for (int32 Index = 1; Index < Session.Inputs.Num(); ++Index)
		{
			FScriptedInput& Release = Session.Inputs[Index];
			const FScriptedInput& Press = Session.Inputs[Index - 1];
			if (Release.bReleasePhase && !Release.bFired && Press.PressController.IsValid())
			{
				ReleaseScriptedKey(Press, Release, Outcome);
			}
		}
	}

	/**
	 * Advance one session by DeltaSeconds against World (null = the session's
	 * world is gone this frame). Touches session state only - ending PIE and
	 * uninstalling captures are the manager's job (FinalizeSession), which
	 * keeps the state machine drivable from tests with no editor side
	 * effects. OnFrameTick resolves the world and calls this for every live
	 * session.
	 */
	inline void AdvanceSession(FPieSession& Session, UWorld* World, float DeltaSeconds)
	{
		if (Session.IsTerminal())
		{
			return;
		}
		const double Now = FPlatformTime::Seconds();

		if (Session.State == EPieSessionState::Starting)
		{
			Session.StartWaitSeconds += DeltaSeconds;
			const bool bWorldReady = World && World->HasBegunPlay() && !World->bIsTearingDown;
			if (bWorldReady)
			{
				Session.State = EPieSessionState::Running;
				Session.RunningSeconds = Now;
				Session.Elapsed = 0.0;
				if (Session.PIEInstance == INDEX_NONE && GEngine)
				{
					if (const FWorldContext* Context = GEngine->GetWorldContextFromWorld(World))
					{
						Session.PIEInstance = Context->PIEInstance;
					}
				}
			}
			else if (Session.StartWaitSeconds > StartWaitTimeoutSeconds)
			{
				Session.State = EPieSessionState::Failed;
				Session.EndSeconds = Now;
				Session.Reason = TEXT("the PIE world never became playable within the start timeout");
				return;
			}
			else
			{
				return; // still waiting for the world
			}
		}

		if (Session.State != EPieSessionState::Running)
		{
			return;
		}

		// PIE can end out from under a session (the user pressed Esc, or
		// another client stopped play): report it as stopped with the data
		// accumulated so far, not as an error.
		if (!World || World->bIsTearingDown)
		{
			Session.State = EPieSessionState::Stopped;
			Session.EndSeconds = Now;
			Session.Reason = TEXT("PIE ended before the session's maxSeconds");
			return;
		}

		Session.Elapsed += DeltaSeconds;
		++Session.Ticks;

		// Scripted input, in timeline order. An entry fires at most once:
		// bFired is set even when the fire failed, so a missing player is
		// reported per entry instead of retried every tick.
		const double InputDeadline = FMath::Min(Session.Elapsed, Session.MaxSeconds);
		for (int32 Index = 0; Index < Session.Inputs.Num(); ++Index)
		{
			FScriptedInput& Input = Session.Inputs[Index];
			if (Input.bFired || Input.AtSeconds > InputDeadline)
			{
				continue;
			}
			Input.bFired = true;
			if (Input.bReleasePhase)
			{
				// The handler inserts each release immediately after its press.
				if (Index > 0)
				{
					ReleaseScriptedKey(Session.Inputs[Index - 1], Input, TEXT("released"));
				}
				continue;
			}
			APlayerController* PC = UEMCPPieInput::ResolvePieController(World, 0);
			if (!PC)
			{
				Input.Outcome = TEXT("no player controller in the PIE session");
				continue;
			}
			if (Input.bIsAction)
			{
				const UInputAction* Action = Input.Action.Get();
				UEnhancedInputLocalPlayerSubsystem* Subsystem = UEMCPPieInput::ResolveEnhancedInputSubsystem(PC);
				if (!Action)
				{
					Input.Outcome = TEXT("the action asset was unloaded before it fired");
				}
				else if (!Subsystem)
				{
					Input.Outcome = TEXT("no Enhanced Input subsystem on the PIE player");
				}
				else
				{
					const bool bHeld = Input.HoldSeconds > 0.0;
					if (bHeld && !UEMCPPieInput::FPieInputHoldRegistry::Get().AddInputHold(
						0, Session.PIEInstance, Action, Input.Value, Input.HoldSeconds, Session.Serial))
					{
						Input.Outcome = TEXT("action held by another owner");
					}
					else
					{
						Subsystem->InjectInputForAction(Action, Input.Value, {}, {});
						Input.Outcome = bHeld ? TEXT("injected, held") : TEXT("injected");
					}
				}
			}
			else
			{
				if (!PC->PlayerInput)
				{
					Input.Outcome = TEXT("no player input in the PIE session");
					continue;
				}
				UEMCPPieInput::SendKeyEvent(PC, Input.Key, IE_Pressed, 1.0f);
				if (Input.HoldSeconds > 0.0)
				{
					Input.PressController = PC;
					Input.Outcome = TEXT("pressed; release scheduled");
				}
				else
				{
					// Tap: the matching release goes out on a later frame, or
					// no game tick ever sees the key down.
					UEMCPPieInput::FPieKeyReleaseRegistry::Get().ScheduleRelease(PC, Input.Key);
					Input.Outcome = TEXT("pressed, tap release queued");
				}
			}
		}

		// Sampling: every Nth session tick, even when the target is not found
		// - a row that says so keeps the sample timeline aligned with the
		// input timeline instead of silently skipping.
		if (Session.bHasSample && Session.Sample.EveryTicks > 0
			&& (Session.Ticks % Session.Sample.EveryTicks) == 0
			&& Session.Samples.Num() < MaxSamplesPerSession)
		{
			FSampleRow Row;
			Row.AtSeconds = Session.Elapsed;
			Row.Tick = Session.Ticks;
			UObject* Target = nullptr;
			if (Session.Sample.bPawn)
			{
				Target = UGameplayStatics::GetPlayerPawn(World, 0);
			}
			else if (!Session.Sample.ActorLabel.IsEmpty())
			{
				Target = FindPieActorByLabel(World, Session.Sample.ActorLabel);
			}
			if (!Target)
			{
				Row.Note = Session.Sample.bPawn
					? TEXT("no player pawn in the PIE world")
					: FString::Printf(TEXT("no actor labeled '%s' in the PIE world"), *Session.Sample.ActorLabel);
			}
			else
			{
				Row.bTargetFound = true;
				Row.Target = Target->GetPathName();
				TSharedPtr<FJsonObject> Values = MakeShared<FJsonObject>();
				for (const FString& Requested : Session.Sample.Properties)
				{
					FProperty* Prop = nullptr;
					void* ValueAddr = nullptr;
					UObject* LeafOwner = nullptr;
					FString ResolveError;
					if (!MCPJsonProperty::ResolveDottedPath(Target, Requested, Prop, ValueAddr, LeafOwner, ResolveError))
					{
						Row.Missing.Add(MakeShared<FJsonValueString>(Requested));
						continue;
					}
					FString S;
					Prop->ExportTextItem_Direct(S, ValueAddr, nullptr, LeafOwner ? LeafOwner : Target, PPF_None);
					if (S.Len() > MaxSampleValueChars)
					{
						S = S.Left(MaxSampleValueChars) + TEXT("...");
					}
					Values->SetStringField(Requested, S);
				}
				Row.Values = Values;
			}
			Session.Samples.Add(MoveTemp(Row));
		}

		// Frame capture on its own cadence. No viewport (a dedicated-server
		// PIE, a headless run) is a row with a note, not a skip.
		if (Session.CaptureEveryTicks > 0
			&& ++Session.TicksSinceFrame >= Session.CaptureEveryTicks)
		{
			Session.TicksSinceFrame = 0;
			if (Session.Frames.Num() < MaxSamplesPerSession)
			{
				Session.Frames.Add(CaptureSessionFrame(Session, World));
			}
		}

		if (Session.Elapsed >= Session.MaxSeconds)
		{
			ReleasePendingKeys(Session, TEXT("released by session timeout"));
			Session.State = EPieSessionState::Finished;
			Session.EndSeconds = Now;
		}
	}

	/**
	 * The registry of PIE sessions. One shared FTSTicker advances every live
	 * session each engine frame and self-unregisters when none remain;
	 * terminal sessions are stored until pie_session_stop or eviction (oldest
	 * first, past MaxStoredSessions) so a client can poll at its own pace.
	 * The PIE-end delegate stops sessions whose world went away - without
	 * that, a session would keep counting time against a dead world and its
	 * inputs would fire into a torn-down PIE.
	 */
	class FPieSessionManager
	{
	public:
		static FPieSessionManager& Get()
		{
			static FPieSessionManager Singleton;
			return Singleton;
		}

		// Allocates and stores a session. The handler has validated the
		// request and decides whether this session launches PIE; AddSession
		// only assigns the id and arms the pump.
		TSharedPtr<FPieSession> AddSession(FPieSession&& Config)
		{
			FPieSession* Stored = new FPieSession(MoveTemp(Config));
			TSharedPtr<FPieSession> Session(Stored);
			Stored->Serial = ++NextSerial;
			Stored->Id = FString::Printf(TEXT("pie_session_%d"), Stored->Serial);
			Stored->CreatedSeconds = FPlatformTime::Seconds();
			if (Stored->bStartedPie)
			{
				bOwnsPie = true;
			}
			Sessions.Add(Session);
			EnsureTicker();
			EnsurePieEndHook();
			EvictOldSessions();
			return Session;
		}

		TSharedPtr<FPieSession> FindSession(const FString& Id) const
		{
			for (const TSharedPtr<FPieSession>& Session : Sessions)
			{
				if (Session.IsValid() && Session->Id == Id)
				{
					return Session;
				}
			}
			return nullptr;
		}

		// Marks a live session stopped (a no-op for terminal ones) and ends
		// PIE only when some stored session launched it and nothing else is
		// still running.
		bool StopSession(const FString& Id)
		{
			const TSharedPtr<FPieSession> Session = FindSession(Id);
			if (!Session.IsValid())
			{
				return false;
			}
			if (!Session->IsTerminal())
			{
				ReleasePendingKeys(*Session, TEXT("released by pie_session_stop"));
				Session->State = EPieSessionState::Stopped;
				Session->EndSeconds = FPlatformTime::Seconds();
				Session->Reason = TEXT("stopped by pie_session_stop");
				FinalizeSession(*Session);
				EvictOldSessions();
			}
			MaybeEndOwnedPie();
			return true;
		}

		bool HasRunningSessions() const
		{
			for (const TSharedPtr<FPieSession>& Session : Sessions)
			{
				if (Session.IsValid() && !Session->IsTerminal())
				{
					return true;
				}
			}
			return false;
		}

		int32 SessionCount() const { return Sessions.Num(); }

		/** Drop every stored session and the ticker (test scopes, shutdown). */
		void ClearAll()
		{
			for (const TSharedPtr<FPieSession>& Session : Sessions)
			{
				if (Session.IsValid())
				{
					FinalizeSession(*Session);
				}
			}
			Sessions.Reset();
			bOwnsPie = false;
			if (TickerHandle.IsValid())
			{
				FTSTicker::RemoveTicker(TickerHandle);
				TickerHandle.Reset();
			}
		}

		bool IsTickerRunning() const { return TickerHandle.IsValid(); }

		bool IsPieEndHookBound() const { return HookHandle.IsValid(); }

		/**
		 * Advance every live session against the PIE world each resolves to.
		 * Public so the automation tests can drive the pump directly; the
		 * FTSTicker delegate below calls this same entry point each frame.
		 */
		bool Tick(float DeltaSeconds)
		{
			for (int32 Index = Sessions.Num() - 1; Index >= 0; --Index)
			{
				const TSharedPtr<FPieSession> Session = Sessions[Index];
				if (!Session.IsValid() || Session->IsTerminal())
				{
					continue;
				}
				UWorld* World = UEMCPPieInput::GetPieWorld(Session->PIEInstance);
				AdvanceSession(*Session, World, DeltaSeconds);
				if (Session->IsTerminal())
				{
					FinalizeSession(*Session);
					EvictOldSessions();
				}
			}

			// A failed start must not leave a half-launched PIE running, and a
			// finished one ends the PIE it launched - but only once no other
			// session still runs in that PIE.
			MaybeEndOwnedPie();
			return HasRunningSessions();
		}

		/**
		 * Stop every live session when the editor's PIE is ending. This is
		 * the exact function the PIE-end delegate is bound to; terminal
		 * sessions and their accumulated data stay stored for poll.
		 */
		void NotifyPieEnded(bool /*bIsSimulating*/)
		{
			const double Now = FPlatformTime::Seconds();
			for (const TSharedPtr<FPieSession>& Session : Sessions)
			{
				if (Session.IsValid() && !Session->IsTerminal())
				{
					Session->State = EPieSessionState::Stopped;
					Session->EndSeconds = Now;
					Session->Reason = TEXT("PIE ended before the session's maxSeconds");
					FinalizeSession(*Session);
				}
			}
			EvictOldSessions();

			// The PIE is gone, whoever ended it; a later PIE the user starts
			// is not ours to end.
			bOwnsPie = false;
		}

		/** Bind the PIE-end delegate once per process. Idempotent. */
		void EnsurePieEndHook()
		{
			if (!HookHandle.IsValid())
			{
				HookHandle = FEditorDelegates::PrePIEEnded.AddRaw(this, &FPieSessionManager::NotifyPieEnded);
			}
		}

	private:
		FPieSessionManager() = default;

		// Uninstall the log capture. Called once per terminal transition;
		// removing an output device that was already removed is a no-op.
		void FinalizeSession(FPieSession& Session)
		{
			auto& Registry = UEMCPPieInput::FPieInputHoldRegistry::Get();
			Registry.ReleaseInputs(Registry.DropHoldsFor(nullptr, Session.PIEInstance, Session.Serial));
			if (Session.LogCapture.IsValid())
			{
				GLog->RemoveOutputDevice(Session.LogCapture.Get());
			}
		}

		/* Ends the PIE a session launched once no session runs any more.
		   Ownership is tracked here rather than read from stored sessions: a
		   finished session that launched an earlier PIE must not end a PIE the
		   user started later. */
		void MaybeEndOwnedPie()
		{
			if (!bOwnsPie || HasRunningSessions() || !GEditor)
			{
				return;
			}
			bOwnsPie = false;
			GEditor->RequestEndPlayMap();
		}

		// Terminal sessions cap at MaxStoredSessions; the oldest by serial is
		// evicted to make room. Running sessions are never evicted - losing
		// those would strand a PIE the client can no longer address.
		void EvictOldSessions()
		{
			for (;;)
			{
				int32 TerminalCount = 0;
				TSharedPtr<FPieSession> Oldest;
				for (const TSharedPtr<FPieSession>& Session : Sessions)
				{
					if (!Session.IsValid() || !Session->IsTerminal())
					{
						continue;
					}
					++TerminalCount;
					if (!Oldest.IsValid() || Session->Serial < Oldest->Serial)
					{
						Oldest = Session;
					}
				}
				if (!Oldest.IsValid() || TerminalCount <= MaxStoredSessions)
				{
					return;
				}
				Sessions.Remove(Oldest);
			}
		}

		void EnsureTicker()
		{
			if (!TickerHandle.IsValid())
			{
				TickerHandle = FTSTicker::GetCoreTicker().AddTicker(
					FTickerDelegate::CreateRaw(this, &FPieSessionManager::OnFrameTick), 0.0f);
			}
		}

		// Same handle policy as the pie-input registries: dropped only where
		// the false return deregisters the ticker.
		bool OnFrameTick(float DeltaSeconds)
		{
			const bool bKeep = Tick(DeltaSeconds);
			if (!bKeep)
			{
				TickerHandle.Reset();
			}
			return bKeep;
		}

		TArray<TSharedPtr<FPieSession>> Sessions;
		FTSTicker::FDelegateHandle TickerHandle;
		int32 NextSerial = 0;
		FDelegateHandle HookHandle;

		// A session launched the PIE that is running now and nobody ended it yet.
		bool bOwnsPie = false;
	};
}
