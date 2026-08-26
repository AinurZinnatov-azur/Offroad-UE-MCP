#pragma once

#include "CoreMinimal.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "ISourceControlModule.h"
#include "ISourceControlProvider.h"
#include "ISourceControlState.h"
#include "SourceControlHelpers.h"
#include "UObject/Package.h"

/*
 * Saving an asset that is under source control checks it out, and with Git LFS
 * locking that means a network round trip per file plus a lock the rest of the
 * team can see. Both were invisible in the bridge's answers: a save reported
 * success while it had just locked a map for everyone else. These helpers let a
 * handler report what its save actually did to source control.
 */

struct FMCPSourceControlSnapshot
{
	bool bEnabled = false;
	bool bAvailable = false;
	FString Provider = TEXT("None");
	/* Packages held checked out - under Git LFS that is a team-visible lock. */
	TSet<FString> CheckedOut;
	/* Packages merely marked for add: a local index entry, no lock anywhere. */
	TSet<FString> Added;
};

/** Records provider state plus which of these packages are already checked out. */
inline FMCPSourceControlSnapshot MCPSnapshotSourceControl(const TArray<UPackage*>& Packages)
{
	FMCPSourceControlSnapshot Snapshot;

	ISourceControlModule& Module = ISourceControlModule::Get();
	Snapshot.bEnabled = Module.IsEnabled();
	if (!Snapshot.bEnabled)
	{
		return Snapshot;
	}

	ISourceControlProvider& Provider = Module.GetProvider();
	Snapshot.Provider = Provider.GetName().ToString();
	Snapshot.bAvailable = Provider.IsAvailable();
	if (!Snapshot.bAvailable)
	{
		return Snapshot;
	}

	for (UPackage* Package : Packages)
	{
		if (!Package)
		{
			continue;
		}
		const FString Filename = USourceControlHelpers::PackageFilename(Package);
		// Use the cached state only: asking the provider to refresh here would add
		// the very network round trip this report exists to make visible.
		FSourceControlStatePtr State = Provider.GetState(Filename, EStateCacheUsage::Use);
		if (!State.IsValid())
		{
			continue;
		}
		// Git reports a marked-for-add file as checked out too. Calling that a lock
		// was wrong: adding a brand new asset touches only the local index.
		if (State->IsAdded())
		{
			Snapshot.Added.Add(Package->GetName());
		}
		else if (State->IsCheckedOut())
		{
			Snapshot.CheckedOut.Add(Package->GetName());
		}
	}
	return Snapshot;
}

/**
 * Writes a `sourceControl` block onto Result: the provider, how long the save
 * spent, and the packages this operation newly checked out (with Git LFS that
 * is the list of files it locked for the team).
 */
inline void MCPWriteSourceControlReport(
	TSharedPtr<FJsonObject> Result,
	const FMCPSourceControlSnapshot& Before,
	const TArray<UPackage*>& Packages,
	double ElapsedSeconds)
{
	if (!Result.IsValid())
	{
		return;
	}

	TSharedPtr<FJsonObject> Block = MakeShared<FJsonObject>();
	Block->SetStringField(TEXT("provider"), Before.Provider);
	Block->SetBoolField(TEXT("enabled"), Before.bEnabled);
	Block->SetBoolField(TEXT("available"), Before.bAvailable);
	Block->SetNumberField(TEXT("elapsedMs"), FMath::RoundToInt(ElapsedSeconds * 1000.0));

	TArray<TSharedPtr<FJsonValue>> NewlyCheckedOut;
	TArray<TSharedPtr<FJsonValue>> NewlyAdded;
	if (Before.bEnabled && Before.bAvailable)
	{
		const FMCPSourceControlSnapshot After = MCPSnapshotSourceControl(Packages);
		for (const FString& PackageName : After.CheckedOut)
		{
			if (!Before.CheckedOut.Contains(PackageName))
			{
				NewlyCheckedOut.Add(MakeShared<FJsonValueString>(PackageName));
			}
		}
		for (const FString& PackageName : After.Added)
		{
			if (!Before.Added.Contains(PackageName))
			{
				NewlyAdded.Add(MakeShared<FJsonValueString>(PackageName));
			}
		}
	}
	Block->SetArrayField(TEXT("checkedOutByThisCall"), NewlyCheckedOut);
	Block->SetArrayField(TEXT("markedForAddByThisCall"), NewlyAdded);
	if (NewlyCheckedOut.Num() > 0)
	{
		Block->SetStringField(
			TEXT("note"),
			TEXT("These packages were checked out to be written. Under Git LFS locking that is a lock other people can see - release it if the change is not being kept."));
	}
	else if (NewlyAdded.Num() > 0)
	{
		Block->SetStringField(
			TEXT("note"),
			TEXT("These packages were marked for add, which is a local index entry only - no lock was taken."));
	}

	Result->SetObjectField(TEXT("sourceControl"), Block);
}
