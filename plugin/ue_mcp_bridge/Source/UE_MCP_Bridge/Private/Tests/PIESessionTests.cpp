// Coverage for the PIE session actions (pie_session_start, pie_session_poll,
// pie_session_stop) and the list_errored_blueprints preflight scan.
//
// The -nullrhi automation run has no PIE and must never gain one: starting a
// real PIE world inside the automation editor would render the whole run
// non-deterministic. So every request exercised here either breaks a
// parameter rule the handler checks before any editor state is touched, or
// attaches to a named PIE instance that provably is not running - both answer
// without spawning a world. The session manager's state machine is exercised
// against a stand-in world object further down; the "start actually launches
// PIE" path is verified live against tests/ue_mcp.
//
// RunSessionAction and the field accessors come from MaterialTestFixture.h;
// the error-asserting helper below is this file's own shape (the PIE-input
// tests have a different one) because the unity audit rejects second copies
// of a file-local helper.

#if WITH_DEV_AUTOMATION_TESTS

#include "Handlers/EditorHandlers.h"
#include "Handlers/PIESessionHelpers_Internal.h"
#include "GameFramework/PlayerInput.h"
#include "Engine/LocalPlayer.h"
#include "HandlerRegistry.h"
#include "MaterialTestFixture.h"
#include "Misc/AutomationTest.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"

#include "Engine/Blueprint.h"
#include "Engine/Level.h"
#include "GameFramework/Actor.h"
#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphNode.h"
#include "InputAction.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"
#include "Logging/TokenizedMessage.h"

namespace
{
	// Runs one session action and asserts it answered with an error naming
	// ExpectSubstring. Returns the response (or null when the handler is
	// missing, which is the state before implementation - the recorded
	// "returns an object" failure is then the red-run signal) so callers can
	// inspect structured fields such as availableActions or erroredBlueprints.
	TSharedPtr<FJsonObject> RunSessionAction(FAutomationTestBase* Test, FMCPHandlerRegistry& Registry,
		const TCHAR* Method, const TSharedPtr<FJsonObject>& Request, const TCHAR* ExpectSubstring)
	{
		const TSharedPtr<FJsonObject> Response = MaterialTestActions::RunAction(Test, Registry, Method, Request);
		if (!Response)
		{
			return nullptr;
		}
		Test->TestFalse(FString::Printf(TEXT("%s rejects the request"), Method),
			MaterialTestActions::SuccessFlag(Response));
		FString Error;
		Test->TestTrue(FString::Printf(TEXT("%s error names a reason"), Method),
			Response->TryGetStringField(TEXT("error"), Error) && !Error.IsEmpty());
		if (!Error.IsEmpty())
		{
			Test->TestTrue(FString::Printf(TEXT("%s error mentions '%s' (got: %s)"),
					Method, ExpectSubstring, *Error),
				Error.Contains(ExpectSubstring));
		}
		return Response;
	}

	// An in-memory UInputAction under /Game/__UEMCPTest/, registered with the
	// asset registry so the session's action resolution (registry scan) finds
	// it. Nothing is written to disk; cleanup marks the package garbage like
	// the material fixtures do. Rooted for the scope's lifetime so a GC pass
	// mid-test cannot leave a scripted input holding a stale weak pointer.
	struct FFixtureSessionInputAction
	{
		UInputAction* Action = nullptr;

		explicit FFixtureSessionInputAction(const FString& Name)
		{
			UPackage* Package = CreatePackage(*FString::Printf(TEXT("/Game/__UEMCPTest/%s"), *Name));
			if (Package)
			{
				Action = NewObject<UInputAction>(Package, *Name, RF_Public);
				if (Action)
				{
					FAssetRegistryModule::AssetCreated(Action);
					Action->AddToRoot();
				}
			}
		}

		~FFixtureSessionInputAction()
		{
			if (!Action)
			{
				return;
			}
			Action->RemoveFromRoot();
			UPackage* Package = Action->GetPackage();
			if (Package && !Package->HasAnyFlags(RF_ClassDefaultObject))
			{
				Package->SetDirtyFlag(false);
				Package->MarkAsGarbage();
			}
		}
	};

	// A deliberately broken in-memory Blueprint: one function graph carrying a
	// node whose last compile left an Error annotation, status dirty. That is
	// the shape the engine's ResolveDirtyBlueprints would recompile (and fail)
	// right before PIE, so the preflight scan must report it as
	// dirty_with_errors - starting PIE on it would raise the blocking
	// compile-error modal. The second constructor variant produces the other
	// reported shape: an already-compiled Blueprint still in BS_Error with the
	// PIE warning flag set ("error"). Nothing is compiled and nothing is saved.
	struct FFixtureBrokenBlueprint
	{
		UBlueprint* Blueprint = nullptr;

		FFixtureBrokenBlueprint(const FString& Name, bool bAsCompiledError)
		{
			UPackage* Package = CreatePackage(*FString::Printf(TEXT("/Game/__UEMCPTest/%s"), *Name));
			if (!Package)
			{
				return;
			}
			Blueprint = NewObject<UBlueprint>(Package, *Name, RF_Public);
			if (!Blueprint)
			{
				return;
			}
			FAssetRegistryModule::AssetCreated(Blueprint);
			Blueprint->AddToRoot();

			UEdGraph* Graph = NewObject<UEdGraph>(Blueprint, TEXT("UEMCPBrokenGraph"));
			Blueprint->FunctionGraphs.Add(Graph);
			UEdGraphNode* Node = NewObject<UEdGraphNode>(Graph, TEXT("UEMCPBrokenNode"));
			Node->CreateNewGuid();
			Node->bHasCompilerMessage = true;
			Node->ErrorType = EMessageSeverity::Error;
			Node->ErrorMsg = TEXT("UEMCP broken blueprint fixture");
			Graph->AddNode(Node, /*bIsUserAction=*/false, /*bSelect=*/false);

			if (bAsCompiledError)
			{
				Blueprint->Status = BS_Error;
				Blueprint->bDisplayCompilePIEWarning = true;
			}
			else
			{
				// A fresh in-memory Blueprint is dirty by construction; set it
				// explicitly so the reported status does not ride on the
				// engine's default.
				Blueprint->Status = BS_Dirty;
			}
		}

		~FFixtureBrokenBlueprint()
		{
			if (!Blueprint)
			{
				return;
			}
			Blueprint->RemoveFromRoot();
			UPackage* Package = Blueprint->GetPackage();
			if (Package && !Package->HasAnyFlags(RF_ClassDefaultObject))
			{
				Package->SetDirtyFlag(false);
				Package->MarkAsGarbage();
			}
		}
	};
}

// ── pie_session_start: parameter validation runs before any editor state ──

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FPIESessionStartInputEntryValidationTest,
	"UE.MCP.PIE.Session.Start.InputEntryValidation",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FPIESessionStartInputEntryValidationTest::RunTest(const FString& Parameters)
{
	FMCPHandlerRegistry Registry;
	FEditorHandlers::RegisterHandlers(Registry);
	FFixtureSessionInputAction Fixture(TEXT("IA_UEMCPAaSessionEntry"));

	// An entry naming both targets is ambiguous and refused outright.
	TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
	TArray<TSharedPtr<FJsonValue>> Inputs;
	TSharedPtr<FJsonObject> Both = MakeShared<FJsonObject>();
	Both->SetNumberField(TEXT("atSeconds"), 0.0);
	Both->SetStringField(TEXT("action"), Fixture.Action->GetPathName());
	Both->SetStringField(TEXT("key"), TEXT("SpaceBar"));
	Inputs.Add(MakeShared<FJsonValueObject>(Both));
	Request->SetArrayField(TEXT("inputs"), Inputs);
	RunSessionAction(this, Registry, TEXT("pie_session_start"), Request, TEXT("not both"));

	// An entry naming neither target has nothing to fire.
	Request = MakeShared<FJsonObject>();
	Inputs.Reset();
	TSharedPtr<FJsonObject> Neither = MakeShared<FJsonObject>();
	Neither->SetNumberField(TEXT("atSeconds"), 0.0);
	Inputs.Add(MakeShared<FJsonValueObject>(Neither));
	Request->SetArrayField(TEXT("inputs"), Inputs);
	RunSessionAction(this, Registry, TEXT("pie_session_start"), Request, TEXT("action or a key"));

	// An unregistered key name is rejected with the key vocabulary.
	Request = MakeShared<FJsonObject>();
	Inputs.Reset();
	TSharedPtr<FJsonObject> BadKey = MakeShared<FJsonObject>();
	BadKey->SetNumberField(TEXT("atSeconds"), 0.0);
	BadKey->SetStringField(TEXT("key"), TEXT("NotARealKey_UEMCP"));
	Inputs.Add(MakeShared<FJsonValueObject>(BadKey));
	Request->SetArrayField(TEXT("inputs"), Inputs);
	RunSessionAction(this, Registry, TEXT("pie_session_start"), Request, TEXT("not a valid FKey name"));

	// An unknown Enhanced Input action is rejected with the known names, both
	// in the message and as the structured list a client can retry from.
	Request = MakeShared<FJsonObject>();
	Inputs.Reset();
	TSharedPtr<FJsonObject> BadAction = MakeShared<FJsonObject>();
	BadAction->SetNumberField(TEXT("atSeconds"), 0.0);
	BadAction->SetStringField(TEXT("action"), TEXT("IA_UEMCPMissingSessionAction"));
	BadAction->SetNumberField(TEXT("value"), 1.0);
	Inputs.Add(MakeShared<FJsonValueObject>(BadAction));
	Request->SetArrayField(TEXT("inputs"), Inputs);
	const TSharedPtr<FJsonObject> Response = RunSessionAction(this, Registry,
		TEXT("pie_session_start"), Request, TEXT("IA_UEMCPMissingSessionAction"));
	if (Response)
	{
		const TArray<TSharedPtr<FJsonValue>> Available = MaterialTestActions::ArrayField(Response, TEXT("availableActions"));
		bool bFoundFixture = false;
		for (const TSharedPtr<FJsonValue>& Item : Available)
		{
			if (Item.IsValid() && Item->AsString() == TEXT("IA_UEMCPAaSessionEntry"))
			{
				bFoundFixture = true;
			}
		}
		TestTrue(TEXT("availableActions lists the fixture action"), bFoundFixture);
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FPIESessionStartSampleValidationTest,
	"UE.MCP.PIE.Session.Start.SampleValidation",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FPIESessionStartSampleValidationTest::RunTest(const FString& Parameters)
{
	FMCPHandlerRegistry Registry;
	FEditorHandlers::RegisterHandlers(Registry);

	// A sample spec naming both a labeled actor and the pawn is ambiguous;
	// targeting is checked before the property list is parsed.
	TSharedPtr<FJsonObject> Sample = MakeShared<FJsonObject>();
	Sample->SetStringField(TEXT("actorLabel"), TEXT("SomeActor"));
	Sample->SetBoolField(TEXT("pawn"), true);
	TArray<TSharedPtr<FJsonValue>> Paths;
	Paths.Add(MakeShared<FJsonValueString>(TEXT("Health")));
	Sample->SetArrayField(TEXT("properties"), Paths);
	TArray<TSharedPtr<FJsonValue>> NoInputs;
	TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
	Request->SetArrayField(TEXT("inputs"), NoInputs);
	Request->SetObjectField(TEXT("sample"), Sample);
	RunSessionAction(this, Registry, TEXT("pie_session_start"), Request, TEXT("actorLabel or pawn"));

	// A sample spec naming no target samples nothing.
	Request = MakeShared<FJsonObject>();
	Sample = MakeShared<FJsonObject>();
	Sample->SetArrayField(TEXT("properties"), Paths);
	Request->SetObjectField(TEXT("sample"), Sample);
	RunSessionAction(this, Registry, TEXT("pie_session_start"), Request, TEXT("actorLabel or pawn"));

	// A sample spec without property paths has nothing to read.
	Request = MakeShared<FJsonObject>();
	Sample = MakeShared<FJsonObject>();
	Sample->SetBoolField(TEXT("pawn"), true);
	Request->SetObjectField(TEXT("sample"), Sample);
	RunSessionAction(this, Registry, TEXT("pie_session_start"), Request, TEXT("properties"));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FPIESessionStartAttachInstanceGuardTest,
	"UE.MCP.PIE.Session.Start.AttachInstanceGuard",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FPIESessionStartAttachInstanceGuardTest::RunTest(const FString& Parameters)
{
	FMCPHandlerRegistry Registry;
	FEditorHandlers::RegisterHandlers(Registry);

	// Attaching to a named PIE instance that is not running is a hard error -
	// and, unlike the implicit "start PIE when none is running" path, one that
	// must answer without spawning a world, which is what makes it safe to
	// assert inside the automation editor.
	TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
	Request->SetNumberField(TEXT("pieInstance"), 9876);
	RunSessionAction(this, Registry, TEXT("pie_session_start"), Request, TEXT("9876"));

	return true;
}

// ── poll / stop request contract ──────────────────────────────────────────

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FPIESessionPollStopRequestValidationTest,
	"UE.MCP.PIE.Session.PollStop.RequestValidation",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FPIESessionPollStopRequestValidationTest::RunTest(const FString& Parameters)
{
	FMCPHandlerRegistry Registry;
	FEditorHandlers::RegisterHandlers(Registry);

	// Without a session id there is nothing to address.
	RunSessionAction(this, Registry, TEXT("pie_session_poll"), MakeShared<FJsonObject>(), TEXT("sessionId"));
	RunSessionAction(this, Registry, TEXT("pie_session_stop"), MakeShared<FJsonObject>(), TEXT("sessionId"));

	// An unknown id is an error that names the id, not a silent empty report.
	TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
	Request->SetStringField(TEXT("sessionId"), TEXT("pie_session_missing_UEMCP"));
	RunSessionAction(this, Registry, TEXT("pie_session_poll"), Request, TEXT("pie_session_missing_UEMCP"));

	Request = MakeShared<FJsonObject>();
	Request->SetStringField(TEXT("sessionId"), TEXT("pie_session_missing_UEMCP"));
	RunSessionAction(this, Registry, TEXT("pie_session_stop"), Request, TEXT("pie_session_missing_UEMCP"));

	return true;
}

// ── list_errored_blueprints preflight ─────────────────────────────────────

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FPIESessionPreflightFindsBrokenBlueprintTest,
	"UE.MCP.PIE.Session.Preflight.FindsBrokenBlueprint",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FPIESessionPreflightFindsBrokenBlueprintTest::RunTest(const FString& Parameters)
{
	FMCPHandlerRegistry Registry;
	FEditorHandlers::RegisterHandlers(Registry);

	// The dirty-with-annotations shape: the engine would recompile this before
	// PIE and fail, which raises the blocking modal the preflight exists to
	// avoid. The scan must report it without compiling anything itself.
	FFixtureBrokenBlueprint Dirty(TEXT("BP_UEMCPSessionBrokenDirty"), /*bAsCompiledError=*/false);
	TestNotNull(TEXT("dirty fixture blueprint created"), Dirty.Blueprint);
	if (!Dirty.Blueprint)
	{
		return false;
	}

	// The compiled-error shape: BS_Error plus the PIE warning flag, no
	// annotations required.
	FFixtureBrokenBlueprint Errored(TEXT("BP_UEMCPSessionBrokenErrored"), /*bAsCompiledError=*/true);
	TestNotNull(TEXT("errored fixture blueprint created"), Errored.Blueprint);
	if (!Errored.Blueprint)
	{
		return false;
	}

	const TSharedPtr<FJsonObject> Response = MaterialTestActions::RunAction(this, Registry,
		TEXT("list_errored_blueprints"), MakeShared<FJsonObject>());
	if (!Response)
	{
		return false;
	}
	TestTrue(TEXT("list_errored_blueprints succeeds"), MaterialTestActions::SuccessFlag(Response));

	const TArray<TSharedPtr<FJsonValue>> Blueprints = MaterialTestActions::ArrayField(Response, TEXT("blueprints"));
	auto FindEntry = [&Blueprints](const FString& Path, FString* OutStatus) -> bool
	{
		for (const TSharedPtr<FJsonValue>& Item : Blueprints)
		{
			const TSharedPtr<FJsonObject> Entry = Item.IsValid() ? Item->AsObject() : nullptr;
			if (!Entry.IsValid())
			{
				continue;
			}
			FString EntryPath;
			if (Entry->TryGetStringField(TEXT("path"), EntryPath) && EntryPath.Contains(Path))
			{
				FString Status;
				Entry->TryGetStringField(TEXT("status"), Status);
				if (OutStatus)
				{
					*OutStatus = Status;
				}
				return true;
			}
		}
		return false;
	};

	FString DirtyStatus;
	TestTrue(TEXT("dirty broken blueprint is reported"),
		FindEntry(TEXT("BP_UEMCPSessionBrokenDirty"), &DirtyStatus));
	TestTrue(TEXT("dirty broken blueprint status is dirty_with_errors (got: %s)"),
		DirtyStatus == TEXT("dirty_with_errors"));

	FString ErroredStatus;
	TestTrue(TEXT("errored blueprint is reported"),
		FindEntry(TEXT("BP_UEMCPSessionBrokenErrored"), &ErroredStatus));
	TestTrue(TEXT("errored blueprint status is error"), ErroredStatus == TEXT("error"));

	const int32 Count = MaterialTestActions::NumberField(Response, TEXT("count"));
	TestTrue(TEXT("count matches the reported rows"), Count == Blueprints.Num());

	return true;
}

// ── session manager state machine ─────────────────────────────────────────
//
// The -nullrhi automation run cannot create a real PIE session, so the state
// machine is driven against a stand-in world object: AdvanceSession takes the
// world explicitly for exactly this reason (see the header note). A dummy
// UWorld with WorldType=PIE answers HasBegunPlay and bIsTearingDown - the
// only two world facts the state machine reads before it has a live game -
// and GameplayStatics' player lookups are null-safe on it, which is what
// makes the "no pawn to sample / no controller to fire into" outcomes
// deterministic here.

namespace
{
	// A stand-in PIE world, rooted for the scope's lifetime and marked
	// garbage on cleanup like the other in-memory fixtures.
	struct FFixturePieWorld
	{
		UWorld* World = nullptr;

		explicit FFixturePieWorld(bool bBegunPlay)
		{
			World = NewObject<UWorld>(GetTransientPackage(), NAME_None);
			if (World)
			{
				World->WorldType = EWorldType::PIE;
				// This engine's UWorld::HasBegunPlay() also requires a
				// PersistentLevel holding at least one actor; a bare
				// NewObject<UWorld> would never report begun play.
				ULevel* Level = NewObject<ULevel>(World, NAME_None);
				if (Level)
				{
					Level->Actors.Add(NewObject<AActor>(Level));
					World->PersistentLevel = Level;
				}
				if (bBegunPlay)
				{
					World->SetBegunPlay(true);
				}
				World->AddToRoot();
			}
		}

		~FFixturePieWorld()
		{
			if (!World)
			{
				return;
			}
			World->RemoveFromRoot();
			World->MarkAsGarbage();
		}
	};

	// The manager is a process-wide singleton holding the shared ticker: empty
	// it before and after each test so leaked sessions cannot skew another's
	// counts, the same way the input tests scope their registries.
	struct FClearPieSessionStateScope
	{
		FClearPieSessionStateScope()
		{
			UEMCPPieSession::FPieSessionManager::Get().ClearAll();
		}

		~FClearPieSessionStateScope()
		{
			UEMCPPieSession::FPieSessionManager::Get().ClearAll();
		}
	};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FPIESessionManagerStateMachineTest,
	"UE.MCP.PIE.Session.Manager.StateMachine",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FPIESessionManagerStateMachineTest::RunTest(const FString& Parameters)
{
	FClearPieSessionStateScope Scope;
	UEMCPPieSession::FPieSessionManager& Manager = UEMCPPieSession::FPieSessionManager::Get();

	// A world that has not begun play keeps the session starting, and the
	// start-wait is what moves while it waits.
	FFixturePieWorld NotReady(/*bBegunPlay=*/false);
	TestNotNull(TEXT("dummy world created"), NotReady.World);
	if (!NotReady.World)
	{
		return false;
	}
	UEMCPPieSession::FPieSession Config;
	const TSharedPtr<UEMCPPieSession::FPieSession> Waiting = Manager.AddSession(MoveTemp(Config));
	UEMCPPieSession::AdvanceSession(*Waiting, NotReady.World, 1.0f);
	TestTrue(TEXT("not-yet-played world keeps the session starting"),
		Waiting->State == UEMCPPieSession::EPieSessionState::Starting);
	TestTrue(TEXT("start-wait advances while starting"),
		Waiting->StartWaitSeconds > 0.9);

	// The world beginning play flips the session to running, and the elapsed
	// clock starts from that moment, not from session creation.
	NotReady.World->SetBegunPlay(true);
	UEMCPPieSession::AdvanceSession(*Waiting, NotReady.World, 0.5f);
	TestTrue(TEXT("begun-play world flips the session to running"),
		Waiting->State == UEMCPPieSession::EPieSessionState::Running);
	TestTrue(TEXT("elapsed starts at the running flip"), Waiting->Elapsed >= 0.5);

	// A running session whose world disappears stops with its reason set -
	// the review-focus case: PIE stopped mid-session must come back as
	// stopped with accumulated data, not as an error or a hang.
	UEMCPPieSession::AdvanceSession(*Waiting, nullptr, 0.1f);
	TestTrue(TEXT("a running session whose world is gone stops"),
		Waiting->State == UEMCPPieSession::EPieSessionState::Stopped);
	TestTrue(TEXT("stopped session reports the PIE-gone reason"),
		Waiting->Reason.Contains(TEXT("PIE ended")));

	// Terminal sessions are inert: further advances change nothing.
	UEMCPPieSession::AdvanceSession(*Waiting, NotReady.World, 10.0f);
	TestTrue(TEXT("terminal session ignores further advances"),
		Waiting->State == UEMCPPieSession::EPieSessionState::Stopped);

	// A never-started (null-world-from-the-first-tick) session keeps waiting
	// rather than stopping - the world may just not be up yet.
	UEMCPPieSession::FPieSession NullConfig;
	const TSharedPtr<UEMCPPieSession::FPieSession> NullStarted = Manager.AddSession(MoveTemp(NullConfig));
	UEMCPPieSession::AdvanceSession(*NullStarted, nullptr, 1.0f);
	TestTrue(TEXT("null world keeps a fresh session starting"),
		NullStarted->State == UEMCPPieSession::EPieSessionState::Starting);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FPIESessionManagerStartTimeoutTest,
	"UE.MCP.PIE.Session.Manager.StartTimeout",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FPIESessionManagerStartTimeoutTest::RunTest(const FString& Parameters)
{
	FClearPieSessionStateScope Scope;
	UEMCPPieSession::FPieSessionManager& Manager = UEMCPPieSession::FPieSessionManager::Get();

	UEMCPPieSession::FPieSession Config;
	const TSharedPtr<UEMCPPieSession::FPieSession> Session = Manager.AddSession(MoveTemp(Config));

	// Exactly the timeout still waits; past it the session fails with a
	// reason a poll can relay.
	UEMCPPieSession::AdvanceSession(*Session, nullptr,
		static_cast<float>(UEMCPPieSession::StartWaitTimeoutSeconds));
	TestTrue(TEXT("at the timeout the session is still starting"),
		Session->State == UEMCPPieSession::EPieSessionState::Starting);
	UEMCPPieSession::AdvanceSession(*Session, nullptr, 0.5f);
	TestTrue(TEXT("past the timeout the session fails"),
		Session->State == UEMCPPieSession::EPieSessionState::Failed);
	TestTrue(TEXT("failed session names the start timeout"),
		Session->Reason.Contains(TEXT("timeout")));
	TestTrue(TEXT("failed session is terminal"), Session->IsTerminal());

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FPIESessionManagerMaxSecondsFinishTest,
	"UE.MCP.PIE.Session.Manager.MaxSecondsFinish",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FPIESessionManagerMaxSecondsFinishTest::RunTest(const FString& Parameters)
{
	FClearPieSessionStateScope Scope;
	UEMCPPieSession::FPieSessionManager& Manager = UEMCPPieSession::FPieSessionManager::Get();
	FFixturePieWorld Ready(/*bBegunPlay=*/true);
	TestNotNull(TEXT("dummy world created"), Ready.World);
	if (!Ready.World)
	{
		return false;
	}

	UEMCPPieSession::FPieSession Config;
	Config.MaxSeconds = 0.5;
	const TSharedPtr<UEMCPPieSession::FPieSession> Session = Manager.AddSession(MoveTemp(Config));

	// The first advance starts the session and runs it; past maxSeconds it
	// finishes.
	UEMCPPieSession::AdvanceSession(*Session, Ready.World, 0.6f);
	TestTrue(TEXT("session finishes at maxSeconds"),
		Session->State == UEMCPPieSession::EPieSessionState::Finished);
	TestTrue(TEXT("finished session is terminal"), Session->IsTerminal());
	TestTrue(TEXT("finished session kept its elapsed time"), Session->Elapsed >= 0.5);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FPIESessionManagerStopTest,
	"UE.MCP.PIE.Session.Manager.Stop",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FPIESessionManagerStopTest::RunTest(const FString& Parameters)
{
	FClearPieSessionStateScope Scope;
	UEMCPPieSession::FPieSessionManager& Manager = UEMCPPieSession::FPieSessionManager::Get();

	UEMCPPieSession::FPieSession Config;
	const TSharedPtr<UEMCPPieSession::FPieSession> Session = Manager.AddSession(MoveTemp(Config));

	TestTrue(TEXT("stopSession finds the session"), Manager.StopSession(Session->Id));
	TestTrue(TEXT("stopped session is terminal"), Session->IsTerminal());
	TestTrue(TEXT("stopped session names the stop reason"),
		Session->Reason.Contains(TEXT("pie_session_stop")));

	// Stopping again is idempotent, and an unknown id is a miss.
	TestTrue(TEXT("stopping a terminal session still answers"), Manager.StopSession(Session->Id));
	TestFalse(TEXT("stopping an unknown id fails"), Manager.StopSession(TEXT("pie_session_missing_UEMCP")));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FPIESessionHeldKeyTimeoutTest,
	"UE.MCP.PIE.Session.Manager.HeldKeyTimeout",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FPIESessionHeldKeyTimeoutTest::RunTest(const FString& Parameters)
{
	FFixturePieWorld Ready(/*bBegunPlay=*/true);
	if (!TestNotNull(TEXT("PIE fixture world"), Ready.World))
	{
		return false;
	}
	APlayerController* Controller = NewObject<APlayerController>(Ready.World->PersistentLevel);
	Ready.World->PersistentLevel->OwningWorld = Ready.World;
	ULocalPlayer* LocalPlayer = NewObject<ULocalPlayer>(GEngine);
	LocalPlayer->SetControllerId(0);
	Controller->Player = LocalPlayer;
	Controller->PlayerInput = NewObject<UPlayerInput>(Controller);
	Ready.World->AddController(Controller);

	UEMCPPieSession::FPieSession Session;
	Session.MaxSeconds = 1.0;
	UEMCPPieSession::FScriptedInput Press;
	Press.Key = EKeys::W;
	Press.HoldSeconds = 3.0;
	UEMCPPieSession::FScriptedInput Release = Press;
	Release.bReleasePhase = true;
	Release.AtSeconds = 3.0;
	Session.Inputs = { Press, Release };

	UEMCPPieSession::AdvanceSession(Session, Ready.World, 0.5f);
	const FKeyState* KeyState = Controller->PlayerInput->GetKeyState(EKeys::W);
	if (!TestNotNull(TEXT("held key reached the PIE player input"), KeyState))
	{
		return false;
	}
	TestEqual(TEXT("press delivered once"), KeyState->EventAccumulator[IE_Pressed].Num(), 1);
	TestEqual(TEXT("press remains held before timeout"), KeyState->EventAccumulator[IE_Released].Num(), 0);

	UEMCPPieSession::AdvanceSession(Session, Ready.World, 0.6f);
	TestTrue(TEXT("session finishes at timeout"), Session.State == UEMCPPieSession::EPieSessionState::Finished);
	TestEqual(TEXT("timeout releases the key in the still-live PIE world"), KeyState->EventAccumulator[IE_Released].Num(), 1);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FPIESessionManagerPieEndTest,
	"UE.MCP.PIE.Session.Manager.PieEnd",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FPIESessionManagerPieEndTest::RunTest(const FString& Parameters)
{
	FClearPieSessionStateScope Scope;
	UEMCPPieSession::FPieSessionManager& Manager = UEMCPPieSession::FPieSessionManager::Get();

	UEMCPPieSession::FPieSession Config;
	Config.LogCapture = MakeShared<UEMCPPieSession::FSessionLogCapture>();
	FOutputDevice* const Capture = Config.LogCapture.Get();
	GLog->AddOutputDevice(Capture);
	const TSharedPtr<UEMCPPieSession::FPieSession> Session = Manager.AddSession(MoveTemp(Config));

	// NotifyPieEnded is the exact function the editor's PrePIEEnded delegate
	// is bound to; tests drive it directly rather than broadcasting the
	// global delegate, whose other subscribers expect a real session ending.
	Manager.NotifyPieEnded(false);
	TestTrue(TEXT("PIE end stops the live session"),
		Session->State == UEMCPPieSession::EPieSessionState::Stopped);
	TestTrue(TEXT("PIE end reports the PIE-gone reason"),
		Session->Reason.Contains(TEXT("PIE ended")));

	// A capture left in GLog would dangle once the session is evicted.
	TestFalse(TEXT("PIE end uninstalls the session's log capture"), GLog->IsRedirectingTo(Capture));
	// The binding is armed by RegisterHandlers (and by AddSession), so no
	// session or client has to remember.
	TestTrue(TEXT("PIE-end hook bound"), Manager.IsPieEndHookBound());

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FPIESessionManagerInputsFireOnceTest,
	"UE.MCP.PIE.Session.Manager.InputsFireOnce",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FPIESessionManagerInputsFireOnceTest::RunTest(const FString& Parameters)
{
	FClearPieSessionStateScope Scope;
	UEMCPPieSession::FPieSessionManager& Manager = UEMCPPieSession::FPieSessionManager::Get();
	FFixturePieWorld Ready(/*bBegunPlay=*/true);
	TestNotNull(TEXT("dummy world created"), Ready.World);
	if (!Ready.World)
	{
		return false;
	}

	UEMCPPieSession::FPieSession Config;
	UEMCPPieSession::FScriptedInput Now;
	Now.AtSeconds = 0.0;
	Now.Key = FKey(TEXT("SpaceBar"));
	Config.Inputs.Add(Now);
	UEMCPPieSession::FScriptedInput Later;
	Later.AtSeconds = 60.0;
	Later.Key = FKey(TEXT("E"));
	Config.Inputs.Add(Later);
	const TSharedPtr<UEMCPPieSession::FPieSession> Session = Manager.AddSession(MoveTemp(Config));

	// The dummy world has no player controller, so the due entry fires once
	// and records that outcome; the not-yet-due entry stays unfired across
	// both advances. Fire-once is the invariant: a retry every tick would
	// spam the game with input.
	UEMCPPieSession::AdvanceSession(*Session, Ready.World, 0.1f);
	UEMCPPieSession::AdvanceSession(*Session, Ready.World, 0.1f);

	TestTrue(TEXT("due entry fired"), Session->Inputs[0].bFired);
	TestTrue(TEXT("due entry recorded the no-controller outcome"),
		Session->Inputs[0].Outcome.Contains(TEXT("no player controller")));
	TestFalse(TEXT("not-yet-due entry stayed unfired"), Session->Inputs[1].bFired);

	// Replaying the same advance must not re-fire: bFired sticks.
	UEMCPPieSession::AdvanceSession(*Session, Ready.World, 0.1f);
	TestTrue(TEXT("fired entry stays fired"), Session->Inputs[0].bFired);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FPIESessionManagerSamplingTest,
	"UE.MCP.PIE.Session.Manager.Sampling",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FPIESessionManagerSamplingTest::RunTest(const FString& Parameters)
{
	FClearPieSessionStateScope Scope;
	UEMCPPieSession::FPieSessionManager& Manager = UEMCPPieSession::FPieSessionManager::Get();
	FFixturePieWorld Ready(/*bBegunPlay=*/true);
	TestNotNull(TEXT("dummy world created"), Ready.World);
	if (!Ready.World)
	{
		return false;
	}

	UEMCPPieSession::FPieSession Config;
	Config.bHasSample = true;
	Config.Sample.bPawn = true;
	Config.Sample.Properties.Add(TEXT("Health"));
	Config.Sample.EveryTicks = 2;
	const TSharedPtr<UEMCPPieSession::FPieSession> Session = Manager.AddSession(MoveTemp(Config));

	// Three session ticks, everyTicks=2: rows land on tick 2 only. On the
	// dummy world the pawn lookup misses deterministically, so the rows
	// record targetFound=false with a note - a poll timeline that stays
	// aligned with the input timeline.
	UEMCPPieSession::AdvanceSession(*Session, Ready.World, 0.1f); // tick 1: no row
	UEMCPPieSession::AdvanceSession(*Session, Ready.World, 0.1f); // tick 2: row
	UEMCPPieSession::AdvanceSession(*Session, Ready.World, 0.1f); // tick 3: no row
	TestTrue(TEXT("sampling honors everyTicks"), Session->Samples.Num() == 1);
	if (Session->Samples.Num() == 1)
	{
		const UEMCPPieSession::FSampleRow& Row = Session->Samples[0];
		TestTrue(TEXT("row recorded the tick number"), Row.Tick == 2);
		TestFalse(TEXT("missing pawn is a recorded miss, not an error"), Row.bTargetFound);
		TestTrue(TEXT("miss row explains itself"), Row.Note.Contains(TEXT("pawn")));
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FPIESessionManagerEvictionTest,
	"UE.MCP.PIE.Session.Manager.Eviction",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FPIESessionManagerEvictionTest::RunTest(const FString& Parameters)
{
	FClearPieSessionStateScope Scope;
	UEMCPPieSession::FPieSessionManager& Manager = UEMCPPieSession::FPieSessionManager::Get();

	// MaxStoredSessions terminal sessions are kept; the next start evicts the
	// oldest. Running sessions are never evicted - losing those would strand
	// a PIE the client can no longer address.
	TArray<FString> Ids;
	for (int32 Index = 0; Index < UEMCPPieSession::MaxStoredSessions; ++Index)
	{
		UEMCPPieSession::FPieSession Config;
		const TSharedPtr<UEMCPPieSession::FPieSession> Session = Manager.AddSession(MoveTemp(Config));
		Ids.Add(Session->Id);
		Manager.StopSession(Session->Id);
	}
	TestTrue(TEXT("cap stores every terminal session"), Manager.SessionCount() == UEMCPPieSession::MaxStoredSessions);
	TestTrue(TEXT("oldest still stored below the cap"), Manager.FindSession(Ids[0]).IsValid());

	UEMCPPieSession::FPieSession Extra;
	const FString ExtraId = Manager.AddSession(MoveTemp(Extra))->Id;
	// Only terminal sessions count against the cap: stopping the new one is
	// what pushes the terminal count past it and evicts the oldest.
	Manager.StopSession(ExtraId);
	TestTrue(TEXT("one terminal past the cap evicts the oldest"),
		Manager.SessionCount() == UEMCPPieSession::MaxStoredSessions);
	TestFalse(TEXT("evicted session is gone"), Manager.FindSession(Ids[0]).IsValid());
	TestTrue(TEXT("second-oldest is still there"), Manager.FindSession(Ids[1]).IsValid());
	TestTrue(TEXT("the new session is there"), Manager.FindSession(ExtraId).IsValid());

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FPIESessionManagerLogCaptureTest,
	"UE.MCP.PIE.Session.Manager.LogCapture",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FPIESessionManagerLogCaptureTest::RunTest(const FString& Parameters)
{
	// The per-session capture keeps Error and Fatal lines (timestamped
	// relative to the capture start) and drops everything quieter - poll
	// reports what went wrong, not what merely logged.
	const TSharedRef<UEMCPPieSession::FSessionLogCapture> Capture =
		MakeShared<UEMCPPieSession::FSessionLogCapture>();
	Capture->Serialize(TEXT("boom"), ELogVerbosity::Error, FName(TEXT("LogUEMCPSessionTest")));
	Capture->Serialize(TEXT("noisy"), ELogVerbosity::Warning, FName(TEXT("LogUEMCPSessionTest")));
	Capture->Serialize(TEXT("very noisy"), ELogVerbosity::Log, FName(TEXT("LogUEMCPSessionTest")));
	Capture->Serialize(TEXT("fatal boom"), ELogVerbosity::Fatal, FName(TEXT("LogUEMCPSessionTest")));

	const TArray<UEMCPPieSession::FSessionLogLine> Lines = Capture->CopyLines();
	TestTrue(TEXT("only error and fatal lines are kept"), Lines.Num() == 2);
	if (Lines.Num() == 2)
	{
		TestTrue(TEXT("error line names its category"),
			Lines[0].Message.Contains(TEXT("[LogUEMCPSessionTest]")) && Lines[0].Message.Contains(TEXT("boom")));
		TestTrue(TEXT("fatal line is kept"), Lines[1].Message.Contains(TEXT("fatal boom")));
		TestTrue(TEXT("timestamps are relative to the capture start"),
			Lines[0].AtSeconds >= 0.0 && Lines[0].AtSeconds < 60.0);
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FPIESessionPollHeldKeyReleaseTest,
	"UE.MCP.PIE.Session.Poll.HeldKeyRelease",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FPIESessionPollHeldKeyReleaseTest::RunTest(const FString& Parameters)
{
	FClearPieSessionStateScope Scope;
	FMCPHandlerRegistry Registry;
	FEditorHandlers::RegisterHandlers(Registry);

	UEMCPPieSession::FScriptedInput Press;
	Press.Key = EKeys::W;
	Press.HoldSeconds = 3.0;
	Press.bFired = true;
	UEMCPPieSession::FScriptedInput Release = Press;
	Release.bReleasePhase = true;
	Release.AtSeconds = 3.0;
	Release.bKeyReleased = true;
	Release.Outcome = TEXT("released");
	UEMCPPieSession::FPieSession Config;
	Config.Inputs = { Press, Release };
	const TSharedPtr<UEMCPPieSession::FPieSession> Session =
		UEMCPPieSession::FPieSessionManager::Get().AddSession(MoveTemp(Config));

	TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
	Request->SetStringField(TEXT("sessionId"), Session->Id);
	const TSharedPtr<FJsonObject> Response = MaterialTestActions::RunAction(this, Registry, TEXT("pie_session_poll"), Request);
	const TArray<TSharedPtr<FJsonValue>>* Inputs = nullptr;
	if (!TestTrue(TEXT("poll returns inputs"), Response && Response->TryGetArrayField(TEXT("inputs"), Inputs) && Inputs))
	{
		return false;
	}

	TestEqual(TEXT("the release entry folds into its press row"), Inputs->Num(), 1);
	const TSharedPtr<FJsonObject> Row = (*Inputs)[0]->AsObject();
	bool bReleased = false;
	TestTrue(TEXT("held key row reports released"), Row->TryGetBoolField(TEXT("released"), bReleased) && bReleased);
	FString ReleaseOutcome;
	Row->TryGetStringField(TEXT("releaseOutcome"), ReleaseOutcome);
	TestEqual(TEXT("held key row carries the release outcome"), ReleaseOutcome, FString(TEXT("released")));

	return true;
}

#endif
