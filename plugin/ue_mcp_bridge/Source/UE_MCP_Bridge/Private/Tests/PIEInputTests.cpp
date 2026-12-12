// Coverage for the PIE input injection actions (pie_inject_key,
// pie_inject_input_action, pie_release_input) and their hold registry.
//
// The -nullrhi automation run has no PIE and no rendering, so every action
// case here is answerable before a PIE world would matter: each request is
// either valid enough to reach the "PIE not running" guard, or breaks a
// parameter rule that the handler checks first. The hold registry itself is
// exercised directly through its public Tick, which ages holds without
// injecting when no PIE world exists - that is what makes expiry
// deterministic here instead of depending on real frames.
//
// RunAction and the field accessors come from MaterialTestFixture.h; the
// error-asserting helper below is this file's own shape (the capture tests
// have a different one) because the unity audit rejects second copies of a
// file-local helper.

#if WITH_DEV_AUTOMATION_TESTS

#include "Handlers/EditorHandlers.h"
#include "Handlers/PIEInputHelpers_Internal.h"
#include "Handlers/PIESessionHelpers_Internal.h"
#include "HandlerRegistry.h"
#include "MaterialTestFixture.h"
#include "Misc/AutomationTest.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"

namespace
{
	// Runs one PIE-input action and asserts it answered with an error naming
	// ExpectSubstring. Returns the response (or null when the handler is
	// missing, which is the state before implementation - the recorded
	// "returns an object" failure is then the red-run signal) so callers can
	// inspect structured fields like availableActions.
	TSharedPtr<FJsonObject> RunExpectingError(FAutomationTestBase* Test, FMCPHandlerRegistry& Registry,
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
			// ExpectSubstring is already a TCHAR*: pass it through as-is,
			// dereferencing it inside Printf reads the first character as a
			// pointer and crashes.
			Test->TestTrue(FString::Printf(TEXT("%s error mentions '%s' (got: %s)"),
					Method, ExpectSubstring, *Error),
				Error.Contains(ExpectSubstring));
		}
		return Response;
	}

	// In-memory UInputAction under /Game/__UEMCPTest/, registered with the
	// asset registry so the handler's resolve path (registry scan) and its
	// LoadObject path both find it. Nothing is written to disk: cleanup marks
	// the package garbage like the material fixtures do. Rooted for the
	// scope's lifetime so a GC pass mid-test cannot leave the hold registry
	// holding a stale weak pointer.
	struct FFixtureInputAction
	{
		UInputAction* Action = nullptr;

		explicit FFixtureInputAction(const FString& Name)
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

		~FFixtureInputAction()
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

	// The registries are process-wide singletons: empty them before and after
	// each test so a leaked hold from one test cannot skew another's counts.
	struct FClearPieInputStateScope
	{
		FClearPieInputStateScope()
		{
			UEMCPPieInput::FPieInputHoldRegistry::Get().ClearAll();
			UEMCPPieInput::FPieKeyReleaseRegistry::Get().ClearAll();
		}

		~FClearPieInputStateScope()
		{
			UEMCPPieInput::FPieInputHoldRegistry::Get().ClearAll();
			UEMCPPieInput::FPieKeyReleaseRegistry::Get().ClearAll();
		}
	};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FPIEInjectKeyNoPieTest,
	"UE.MCP.PIE.Input.InjectKey.NoPie",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FPIEInjectKeyNoPieTest::RunTest(const FString& Parameters)
{
	FMCPHandlerRegistry Registry;
	FEditorHandlers::RegisterHandlers(Registry);
	FClearPieInputStateScope Scope;

	// Valid key, valid event: the PIE guard is the reason this fails.
	TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
	Request->SetStringField(TEXT("key"), TEXT("SpaceBar"));
	Request->SetStringField(TEXT("event"), TEXT("tap"));
	RunExpectingError(this, Registry, TEXT("pie_inject_key"), Request, TEXT("PIE not running"));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FPIEInjectKeyUnknownKeyTest,
	"UE.MCP.PIE.Input.InjectKey.UnknownKey",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FPIEInjectKeyUnknownKeyTest::RunTest(const FString& Parameters)
{
	FMCPHandlerRegistry Registry;
	FEditorHandlers::RegisterHandlers(Registry);
	FClearPieInputStateScope Scope;

	TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
	Request->SetStringField(TEXT("key"), TEXT("NotARealKey_UEMCP"));
	Request->SetStringField(TEXT("event"), TEXT("tap"));
	RunExpectingError(this, Registry, TEXT("pie_inject_key"), Request, TEXT("not a valid FKey name"));

	// The error teaches the key vocabulary, so a retry can pick a real name.
	Request = MakeShared<FJsonObject>();
	Request->SetStringField(TEXT("key"), TEXT("NotARealKey_UEMCP"));
	RunExpectingError(this, Registry, TEXT("pie_inject_key"), Request, TEXT("SpaceBar"));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FPIEInjectKeyInvalidEventTest,
	"UE.MCP.PIE.Input.InjectKey.InvalidEvent",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FPIEInjectKeyInvalidEventTest::RunTest(const FString& Parameters)
{
	FMCPHandlerRegistry Registry;
	FEditorHandlers::RegisterHandlers(Registry);
	FClearPieInputStateScope Scope;

	TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
	Request->SetStringField(TEXT("key"), TEXT("SpaceBar"));
	Request->SetStringField(TEXT("event"), TEXT("squeeze"));
	RunExpectingError(this, Registry, TEXT("pie_inject_key"), Request, TEXT("press"));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FPIEInjectKeyAxisKeyTest,
	"UE.MCP.PIE.Input.InjectKey.AxisKey",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FPIEInjectKeyAxisKeyTest::RunTest(const FString& Parameters)
{
	FMCPHandlerRegistry Registry;
	FEditorHandlers::RegisterHandlers(Registry);
	FClearPieInputStateScope Scope;

	// Press/release events cannot represent a 2D axis, so the handler refuses
	// it and points at the Enhanced Input action instead of sending garbage.
	TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
	Request->SetStringField(TEXT("key"), TEXT("Mouse2D"));
	Request->SetStringField(TEXT("event"), TEXT("tap"));
	RunExpectingError(this, Registry, TEXT("pie_inject_key"), Request, TEXT("pie_inject_input_action"));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FPIEInjectActionNoPieTest,
	"UE.MCP.PIE.Input.InjectAction.NoPie",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FPIEInjectActionNoPieTest::RunTest(const FString& Parameters)
{
	FMCPHandlerRegistry Registry;
	FEditorHandlers::RegisterHandlers(Registry);
	FClearPieInputStateScope Scope;
	FFixtureInputAction Fixture(TEXT("IA_UEMCPFixtureNoPie"));
	TestNotNull(TEXT("fixture action created"), Fixture.Action);
	if (!Fixture.Action)
	{
		return false;
	}

	// A resolvable action path: parameter validation passes and the PIE guard
	// is the reason the request fails.
	TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
	Request->SetStringField(TEXT("action"), Fixture.Action->GetPathName());
	Request->SetNumberField(TEXT("value"), 1.0);
	RunExpectingError(this, Registry, TEXT("pie_inject_input_action"), Request, TEXT("PIE not running"));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FPIEInjectActionUnknownActionTest,
	"UE.MCP.PIE.Input.InjectAction.UnknownAction",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FPIEInjectActionUnknownActionTest::RunTest(const FString& Parameters)
{
	FMCPHandlerRegistry Registry;
	FEditorHandlers::RegisterHandlers(Registry);
	FClearPieInputStateScope Scope;
	FFixtureInputAction Fixture(TEXT("IA_UEMCPFixtureSuggest"));
	TestNotNull(TEXT("fixture action created"), Fixture.Action);
	if (!Fixture.Action)
	{
		return false;
	}

	TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
	Request->SetStringField(TEXT("action"), TEXT("IA_UEMCPMissingAction"));
	Request->SetNumberField(TEXT("value"), 1.0);
	const TSharedPtr<FJsonObject> Response = RunExpectingError(this, Registry,
		TEXT("pie_inject_input_action"), Request, TEXT("IA_UEMCPMissingAction"));
	if (!Response)
	{
		return false;
	}

	// The miss error carries the known action names both as text (asserted
	// above via the request echo) and as a structured list a client can retry
	// from: the in-memory fixture action must appear there.
	const TArray<TSharedPtr<FJsonValue>> Available = MaterialTestActions::ArrayField(Response, TEXT("availableActions"));
	bool bFoundFixture = false;
	for (const TSharedPtr<FJsonValue>& Item : Available)
	{
		if (Item.IsValid() && Item->AsString() == TEXT("IA_UEMCPFixtureSuggest"))
		{
			bFoundFixture = true;
		}
	}
	TestTrue(TEXT("availableActions lists the fixture action"), bFoundFixture);

	// A known short name resolves through the registry scan and reaches the
	// PIE guard, proving the miss above is about the name, not the lookup.
	Request = MakeShared<FJsonObject>();
	Request->SetStringField(TEXT("action"), TEXT("IA_UEMCPFixtureSuggest"));
	Request->SetNumberField(TEXT("value"), 1.0);
	RunExpectingError(this, Registry, TEXT("pie_inject_input_action"), Request, TEXT("PIE not running"));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FPIEInjectActionValueValidationTest,
	"UE.MCP.PIE.Input.InjectAction.ValueValidation",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FPIEInjectActionValueValidationTest::RunTest(const FString& Parameters)
{
	FMCPHandlerRegistry Registry;
	FEditorHandlers::RegisterHandlers(Registry);
	FClearPieInputStateScope Scope;
	FFixtureInputAction Fixture(TEXT("IA_UEMCPFixtureValue"));
	TestNotNull(TEXT("fixture action created"), Fixture.Action);
	if (!Fixture.Action)
	{
		return false;
	}

	// A string is neither a bool, a number, nor an array: refused with the
	// accepted shapes.
	TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
	Request->SetStringField(TEXT("action"), Fixture.Action->GetPathName());
	Request->SetStringField(TEXT("value"), TEXT("banana"));
	RunExpectingError(this, Registry, TEXT("pie_inject_input_action"), Request, TEXT("value"));

	// Same for an array of the wrong length (Axis2D/Axis3D only).
	Request = MakeShared<FJsonObject>();
	Request->SetStringField(TEXT("action"), Fixture.Action->GetPathName());
	TArray<TSharedPtr<FJsonValue>> FourNumbers;
	for (int32 Index = 0; Index < 4; ++Index)
	{
		FourNumbers.Add(MakeShared<FJsonValueNumber>(0.0));
	}
	Request->SetArrayField(TEXT("value"), FourNumbers);
	RunExpectingError(this, Registry, TEXT("pie_inject_input_action"), Request, TEXT("value"));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FPIEHoldRegistryAddTickExpireTest,
	"UE.MCP.PIE.Input.HoldRegistry.AddTickExpire",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FPIEHoldRegistryAddTickExpireTest::RunTest(const FString& Parameters)
{
	FMCPHandlerRegistry Registry;
	FEditorHandlers::RegisterHandlers(Registry);
	FClearPieInputStateScope Scope;
	FFixtureInputAction Fixture(TEXT("IA_UEMCPFixtureHold"));
	TestNotNull(TEXT("fixture action created"), Fixture.Action);
	if (!Fixture.Action)
	{
		return false;
	}

	UEMCPPieInput::FPieInputHoldRegistry& Holds = UEMCPPieInput::FPieInputHoldRegistry::Get();
	TestFalse(TEXT("ticker idle before the first hold"), Holds.IsTickerRunning());

	// 60 seconds so the handful of milliseconds the engine's own ticker may
	// age the hold by during the run cannot flip an assertion.
	Holds.AddInputHold(0, INDEX_NONE, Fixture.Action, FInputActionValue(true), 60.0);
	TestTrue(TEXT("hold registered"), Holds.HeldCount() == 1);
	TestTrue(TEXT("ticker running while a hold exists"), Holds.IsTickerRunning());

	Holds.Tick(1.0f);
	TestTrue(TEXT("hold survives a one-second advance"), Holds.HeldCount() == 1);

	Holds.Tick(120.0f);
	TestTrue(TEXT("hold expires past its duration"), Holds.HeldCount() == 0);
	// A tick driven directly, outside the engine ticker, cannot deregister the
	// ticker; it stays registered until its own frame retires it, so the next
	// hold reuses it instead of registering a second one.
	TestTrue(TEXT("a directly driven tick leaves the registered ticker in place"), Holds.IsTickerRunning());

	// Re-timing the same hold replaces it instead of stacking a second
	// re-injection of the same action.
	Holds.AddInputHold(0, INDEX_NONE, Fixture.Action, FInputActionValue(true), 60.0);
	Holds.AddInputHold(0, INDEX_NONE, Fixture.Action, FInputActionValue(0.5f), 30.0);
	TestTrue(TEXT("re-adding the same hold replaces it"), Holds.HeldCount() == 1);

	Holds.AddInputHold(0, 1, Fixture.Action, FInputActionValue(true), 60.0);
	TestEqual(TEXT("release all only in instance 1"), Holds.DropHoldsFor(nullptr, 1).Num(), 1);
	const TArray<UEMCPPieInput::FHeldInput> Dropped = Holds.DropAllHolds();
	TestTrue(TEXT("release returns the dropped hold"), Dropped.Num() == 1);
	TestFalse(TEXT("ticker released after an explicit release"), Holds.IsTickerRunning());

	auto& Manager = UEMCPPieSession::FPieSessionManager::Get();
	UEMCPPieSession::FPieSession Config;
	Config.PIEInstance = 1;
	auto Session = Manager.AddSession(MoveTemp(Config));
	TestTrue(TEXT("session hold"), Holds.AddInputHold(0, 1, Fixture.Action, FInputActionValue(true), 15, Session->Serial));
	TestFalse(TEXT("another owner cannot replace the hold"), Holds.AddInputHold(0, 1, Fixture.Action, FInputActionValue(true), 15));
	Holds.AddInputHold(1, 1, Fixture.Action, FInputActionValue(true), 15);
	Manager.StopSession(Session->Id);
	TestEqual(TEXT("stop only releases owned holds"), Holds.HeldCount(), 1);
	auto Remaining = Holds.DropHoldsFor(Fixture.Action, 1);
	TestTrue(TEXT("other player remains"), Remaining.Num() == 1 && Remaining[0].PlayerIndex == 1);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FPIEHoldRegistryClearOnPieEndTest,
	"UE.MCP.PIE.Input.HoldRegistry.ClearOnPieEnd",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FPIEHoldRegistryClearOnPieEndTest::RunTest(const FString& Parameters)
{
	FMCPHandlerRegistry Registry;
	FEditorHandlers::RegisterHandlers(Registry);
	FClearPieInputStateScope Scope;
	FFixtureInputAction Fixture(TEXT("IA_UEMCPFixtureClear"));
	TestNotNull(TEXT("fixture action created"), Fixture.Action);
	if (!Fixture.Action)
	{
		return false;
	}

	UEMCPPieInput::FPieInputHoldRegistry& Holds = UEMCPPieInput::FPieInputHoldRegistry::Get();
	Holds.AddInputHold(0, INDEX_NONE, Fixture.Action, FInputActionValue(true), 60.0);
	TestTrue(TEXT("hold present before PIE end"), Holds.HeldCount() == 1);

	// NotifyPieEnded is the exact function the editor's PrePIEEnded delegate
	// is bound to. Tests call it directly rather than broadcasting the global
	// delegate, whose other subscribers expect a real session ending.
	UEMCPPieInput::NotifyPieEnded(false);
	TestTrue(TEXT("hold cleared on PIE end"), Holds.HeldCount() == 0);
	TestFalse(TEXT("ticker released on PIE end"), Holds.IsTickerRunning());

	// RegisterHandlers arms the PIE-end hook once per process, so the
	// registries are emptied without any test or client having to remember.
	TestTrue(TEXT("PIE-end hook bound after RegisterHandlers"), UEMCPPieInput::IsPieEndHookBound());

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FPIEReleaseActionNoPieTest,
	"UE.MCP.PIE.Input.ReleaseAction.NoPie",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FPIEReleaseActionNoPieTest::RunTest(const FString& Parameters)
{
	FMCPHandlerRegistry Registry;
	FEditorHandlers::RegisterHandlers(Registry);
	FClearPieInputStateScope Scope;

	// Exactly one release target is required: neither, or both, is refused
	// before anything else is looked at.
	RunExpectingError(this, Registry, TEXT("pie_release_input"), MakeShared<FJsonObject>(), TEXT("pie_release_input"));

	TSharedPtr<FJsonObject> Both = MakeShared<FJsonObject>();
	Both->SetBoolField(TEXT("all"), true);
	Both->SetStringField(TEXT("action"), TEXT("IA_UEMCPFixtureClear"));
	RunExpectingError(this, Registry, TEXT("pie_release_input"), Both, TEXT("pie_release_input"));

	// A well-formed request reaches the PIE guard.
	TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
	Request->SetBoolField(TEXT("all"), true);
	RunExpectingError(this, Registry, TEXT("pie_release_input"), Request, TEXT("PIE not running"));

	Request = MakeShared<FJsonObject>();
	Request->SetStringField(TEXT("action"), TEXT("IA_UEMCPFixtureClear"));
	RunExpectingError(this, Registry, TEXT("pie_release_input"), Request, TEXT("PIE not running"));

	return true;
}

#endif
