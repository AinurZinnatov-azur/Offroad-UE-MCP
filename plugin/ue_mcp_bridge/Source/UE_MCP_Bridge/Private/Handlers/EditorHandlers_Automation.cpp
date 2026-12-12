#include "EditorHandlers.h"
#include "HandlerUtils.h"
#include "Containers/Ticker.h"
#include "IAutomationControllerModule.h"
#include "Misc/AutomationTest.h"

namespace MCPAutomation
{
	bool IsBusy()
	{
		auto* Controller = FModuleManager::GetModulePtr<IAutomationControllerModule>(TEXT("AutomationController"));
		return GIsAutomationTesting || (Controller &&
			Controller->GetAutomationController()->GetTestState() == EAutomationControllerModuleState::Running);
	}

	// All calls and ticks run on the game thread. Keep the final result available
	// for a client which lost a poll response, until another run replaces it.
	struct FRun
	{
		FString Id = FGuid::NewGuid().ToString();
		FString Filter;
		FString Status = TEXT("running");
		double Deadline = 0;
		int32 Discovered = 0;
		int32 Matched = 0;
		int32 Passed = 0;
		int32 Failed = 0;
		int32 Skipped = 0;
		TArray<FAutomationTestInfo> Tests;
		TArray<TSharedPtr<FJsonValue>> Results;
		FTSTicker::FDelegateHandle Ticker;
		FString ActivePath;
		bool bUpdating = false;

		bool OwnsTest() const
		{
			return !ActivePath.IsEmpty() && GIsAutomationTesting &&
				FAutomationTestFramework::Get().GetCurrentTestFullPath() == ActivePath;
		}

		void Stop(const FString& Reason)
		{
			Status = Reason;
			if (OwnsTest())
			{
				auto& Framework = FAutomationTestFramework::Get();
				Framework.DequeueAllCommands();
				FAutomationTestExecutionInfo Info;
				Framework.StopTest(Info);
			}
			ActivePath.Reset();
		}

		bool Tick(float)
		{
			if (bUpdating) return true;
			TGuardValue<bool> Guard(bUpdating, true);
			if (FPlatformTime::Seconds() >= Deadline)
			{
				Stop(TEXT("timeout"));
				return false;
			}
			auto& Framework = FAutomationTestFramework::Get();
			const auto& Test = Tests[Results.Num()];
			if (ActivePath.IsEmpty())
			{
				if (IsBusy())
				{
					Status = TEXT("busy");
					return false;
				}
				FString Reason;
				bool bWarn = false;
				if (Test.GetNumParticipantsRequired() > 1 ||
					!Framework.CanRunTestInEnvironment(Test.GetTestName(), &Reason, &bWarn))
				{
					auto Row = MakeShared<FJsonObject>();
					Row->SetStringField(TEXT("test"), Test.GetDisplayName());
					Row->SetStringField(TEXT("skipped"), Test.GetNumParticipantsRequired() > 1 ?
						TEXT("Needs multiple automation workers") : Reason);
					Results.Add(MCPResult(Row));
					++Skipped;
					return Advance();
				}
				// A unique path prevents cancellation of a replacement run of the same test.
				ActivePath = Id + TEXT(".") + Test.GetFullTestPath();
				Framework.StartTestByName(Test.GetTestName(), 0, ActivePath);
			}
			if (!OwnsTest())
			{
				Status = TEXT("interrupted");
				return false;
			}
			if (!Framework.ExecuteLatentCommands()) return true;
			if (!Framework.ExecuteNetworkCommands()) return true;

			FAutomationTestExecutionInfo Info;
			const bool bPassed = Framework.StopTest(Info);
			ActivePath.Reset();
			if (bPassed) ++Passed;
			else ++Failed;
			auto Row = MakeShared<FJsonObject>();
			Row->SetStringField(TEXT("test"), Test.GetDisplayName());
			Row->SetBoolField(TEXT("passed"), bPassed);
			Row->SetNumberField(TEXT("errors"), Info.GetErrorTotal());
			Row->SetNumberField(TEXT("warnings"), Info.GetWarningTotal());
			TArray<TSharedPtr<FJsonValue>> Messages;
			for (const auto& Entry : Info.GetEntries())
			{
				if (Entry.Event.Type == EAutomationEventType::Error)
					Messages.Add(MakeShared<FJsonValueString>(Entry.Event.Message));
			}
			if (!Messages.IsEmpty()) Row->SetArrayField(TEXT("errorMessages"), Messages);
			Results.Add(MCPResult(Row));
			return Advance();
		}

		bool Advance()
		{
			if (Results.Num() < Tests.Num()) return true;
			Status = TEXT("completed");
			return false;
		}

		TSharedPtr<FJsonValue> Snapshot() const
		{
			auto Result = MCPSuccess();
			Result->SetStringField(TEXT("jobId"), Id);
			Result->SetStringField(TEXT("status"), Status);
			Result->SetStringField(TEXT("filter"), Filter);
			Result->SetNumberField(TEXT("discovered"), Discovered);
			Result->SetNumberField(TEXT("matched"), Matched);
			Result->SetNumberField(TEXT("selected"), Tests.Num());
			Result->SetBoolField(TEXT("truncated"), Matched > Tests.Num());
			Result->SetNumberField(TEXT("ran"), Passed + Failed);
			Result->SetNumberField(TEXT("passed"), Passed);
			Result->SetNumberField(TEXT("failed"), Failed);
			Result->SetNumberField(TEXT("skipped"), Skipped);
			Result->SetNumberField(TEXT("unfinished"), Tests.Num() - Results.Num());
			if (Status != TEXT("running"))
			{
				Result->SetArrayField(TEXT("results"), Results);
				if (Status != TEXT("completed") || Failed || Skipped)
				{
					Result->SetBoolField(TEXT("success"), false);
					Result->SetStringField(TEXT("error"), FString::Printf(
						TEXT("Automation %s: %d failed, %d skipped"), *Status, Failed, Skipped));
				}
			}
			return MCPResult(Result);
		}
	};

	TUniquePtr<FRun> Current;
}

void FEditorHandlers::ShutdownAutomation()
{
	using namespace MCPAutomation;
	if (Current && Current->Status == TEXT("running"))
	{
		FTSTicker::GetCoreTicker().RemoveTicker(Current->Ticker);
		Current->Stop(TEXT("cancelled"));
	}
	Current.Reset();
}

TSharedPtr<FJsonValue> FEditorHandlers::RunAutomationTests(const TSharedPtr<FJsonObject>& Params)
{
	using namespace MCPAutomation;
	const FString Command = OptionalString(Params, TEXT("testCommand"), TEXT("start"));
	if (Command == TEXT("poll") || Command == TEXT("cancel"))
	{
		if (!Current || OptionalString(Params, TEXT("jobId")) != Current->Id)
			return MCPError(TEXT("Unknown automation jobId"));
		if (Command == TEXT("cancel") && Current->Status == TEXT("running"))
		{
			if (Current->bUpdating) return MCPError(TEXT("Test is updating, retry cancel"));
			FTSTicker::GetCoreTicker().RemoveTicker(Current->Ticker);
			Current->Stop(TEXT("cancelled"));
		}
		return Current->Snapshot();
	}
	if (Command != TEXT("start") || Params->HasField(TEXT("jobId")))
		return MCPError(TEXT("Use start without jobId, or poll/cancel with jobId"));
	if ((Current && (Current->Status == TEXT("running") || Current->bUpdating)) || IsBusy())
		return MCPError(TEXT("Automation busy"));
	const int32 MaxTests = OptionalInt(Params, TEXT("maxTests"), 50);
	const double Seconds = OptionalNumber(Params, TEXT("timeoutSeconds"), 300);
	if (MaxTests < 1 || MaxTests > 10000 || Seconds <= 0 || Seconds > 3600)
		return MCPError(TEXT("Expected maxTests 1..10000, timeoutSeconds >0 and <=3600"));

	Current = MakeUnique<FRun>();
	Current->Filter = OptionalString(Params, TEXT("filter"));
	Current->Deadline = FPlatformTime::Seconds() + Seconds;
	auto& Framework = FAutomationTestFramework::Get();
	Framework.SetRequestedTestFilter(EAutomationTestFlags::ProductFilter |
		EAutomationTestFlags::SmokeFilter | EAutomationTestFlags::EngineFilter);
	TArray<FAutomationTestInfo> All;
	Framework.GetValidTestNames(All);
	Current->Discovered = All.Num();
	for (const auto& Test : All)
	{
		if (Current->Filter.IsEmpty() || Test.GetTestName().Contains(Current->Filter) ||
			Test.GetDisplayName().Contains(Current->Filter))
		{
			++Current->Matched;
			if (Current->Tests.Num() < MaxTests) Current->Tests.Add(Test);
		}
	}
	if (Current->Tests.IsEmpty()) Current->Status = TEXT("no_matches");
	else Current->Ticker = FTSTicker::GetCoreTicker().AddTicker(
		FTickerDelegate::CreateRaw(Current.Get(), &FRun::Tick));
	return Current->Snapshot();
}
