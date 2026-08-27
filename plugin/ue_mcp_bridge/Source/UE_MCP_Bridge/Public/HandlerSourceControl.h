#pragma once

#include "CoreMinimal.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "ISourceControlModule.h"
#include "ISourceControlProvider.h"
#include "ISourceControlState.h"
#include "Misc/PackageName.h"
#include "SourceControlHelpers.h"
#include "UObject/Package.h"

/*
 * Saving an asset that is under source control checks it out, and with Git LFS
 * locking that means a network round trip per file plus a lock the rest of the
 * team can see. Both were invisible in the bridge's answers: a save reported
 * success while it had just locked a map for everyone else. This reports what
 * source control holds once the save is done.
 *
 * It reports state, not a diff. A diff needs a reading from before the save,
 * and the provider's cache still describes the state from before *that* - which
 * made a delta come back empty on a package the provider had just added. State
 * after the fact answers the question that matters anyway: is this file locked
 * right now.
 */

struct FMCPSourceControlReport
{
	bool bEnabled = false;
	bool bAvailable = false;
	FString Provider = TEXT("None");
	/* Packages held checked out - under Git LFS that is a team-visible lock. */
	TArray<FString> CheckedOut;
	/* Packages merely marked for add: a local index entry, no lock anywhere. */
	TArray<FString> MarkedForAdd;
};

/**
 * Reads how these packages stand with source control, refreshing the provider
 * in ONE batched request rather than per file - a per-file ForceUpdate measured
 * about 5s of overhead on a single save.
 */
inline FMCPSourceControlReport MCPReadSourceControl(const TArray<UPackage*>& Packages)
{
	FMCPSourceControlReport Report;

	ISourceControlModule& Module = ISourceControlModule::Get();
	Report.bEnabled = Module.IsEnabled();
	if (!Report.bEnabled)
	{
		return Report;
	}

	ISourceControlProvider& Provider = Module.GetProvider();
	Report.Provider = Provider.GetName().ToString();
	Report.bAvailable = Provider.IsAvailable();
	if (!Report.bAvailable || Packages.Num() == 0)
	{
		return Report;
	}

	TArray<FSourceControlStateRef> States;
	if (Provider.GetState(Packages, States, EStateCacheUsage::ForceUpdate) != ECommandResult::Succeeded)
	{
		return Report;
	}

	for (const FSourceControlStateRef& State : States)
	{
		const FString PackageName = FPackageName::FilenameToLongPackageName(State->GetFilename());
		// Git reports a marked-for-add file as checked out too, and calling that a
		// lock was wrong: adding a brand new asset touches only the local index.
		if (State->IsAdded())
		{
			Report.MarkedForAdd.Add(PackageName);
		}
		else if (State->IsCheckedOut())
		{
			Report.CheckedOut.Add(PackageName);
		}
	}
	return Report;
}

/** Writes a `sourceControl` block describing the provider and what it holds. */
inline void MCPWriteSourceControlReport(
	TSharedPtr<FJsonObject> Result,
	const TArray<UPackage*>& Packages,
	double ElapsedSeconds)
{
	if (!Result.IsValid())
	{
		return;
	}

	const FMCPSourceControlReport Report = MCPReadSourceControl(Packages);

	TSharedPtr<FJsonObject> Block = MakeShared<FJsonObject>();
	Block->SetStringField(TEXT("provider"), Report.Provider);
	Block->SetBoolField(TEXT("enabled"), Report.bEnabled);
	Block->SetBoolField(TEXT("available"), Report.bAvailable);
	Block->SetNumberField(TEXT("elapsedMs"), FMath::RoundToInt(ElapsedSeconds * 1000.0));

	auto ToJsonArray = [](const TArray<FString>& Names)
	{
		TArray<TSharedPtr<FJsonValue>> Out;
		for (const FString& Name : Names)
		{
			Out.Add(MakeShared<FJsonValueString>(Name));
		}
		return Out;
	};
	Block->SetArrayField(TEXT("checkedOut"), ToJsonArray(Report.CheckedOut));
	Block->SetArrayField(TEXT("markedForAdd"), ToJsonArray(Report.MarkedForAdd));

	if (Report.CheckedOut.Num() > 0)
	{
		Block->SetStringField(
			TEXT("note"),
			TEXT("These packages are checked out. Under Git LFS locking that is a lock other people can see - release it if the change is not being kept."));
	}
	else if (Report.MarkedForAdd.Num() > 0)
	{
		Block->SetStringField(
			TEXT("note"),
			TEXT("These packages are marked for add, which is a local index entry only - no lock was taken."));
	}

	Result->SetObjectField(TEXT("sourceControl"), Block);
}
