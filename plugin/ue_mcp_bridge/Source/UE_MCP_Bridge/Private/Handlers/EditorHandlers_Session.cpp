// PIE session actions: pie_session_start (scripted input timeline plus
// sampled telemetry over one PIE session), pie_session_poll (paged reads of
// the accumulated data), pie_session_stop, and the list_errored_blueprints
// preflight scan. The session machinery lives in
// PIESessionHelpers_Internal.h, which the automation tests also include.
//
// pie_session_start validates everything BEFORE it resolves PIE state: a
// request that breaks a parameter rule reports its own reason even with no
// PIE running, which is what the -nullrhi automation run can exercise. The
// one no-PIE-safe editor-state check is an explicit pieInstance attach:
// naming a PIE instance that is not running is refused without starting
// anything. Only a request that passes all of that launches PIE - the live
// path the tests/ue_mcp project verifies.
//
// Portions adapted from Monolith (MIT, github.com/tumourlove/monolith): the
// preflight scan mirrors Monolith's refuse-on-errors check that runs before
// play - a dirty Blueprint with error annotations would fail the engine's
// compile-on-play and raise a blocking modal the bridge cannot click.

#include "Handlers/EditorHandlers.h"
#include "PIESessionHelpers_Internal.h"

#include "AssetRegistry/AssetRegistryModule.h"
#include "Engine/Blueprint.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Logging/TokenizedMessage.h"
#include "Settings/LevelEditorPlaySettings.h"

namespace
{
	// The unknown-action response for session entries: the resolve error plus
	// the structured list of known action names, the same shape
	// pie_inject_input_action answers with.
	TSharedPtr<FJsonValue> SessionUnknownActionError(const FString& ResolveError, const TArray<FString>& Suggestions)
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

	// The first error-severity compiler annotation left on a Blueprint's
	// graphs by its last compile, or empty when there is none.
	FString SessionFirstErrorAnnotation(UBlueprint* Blueprint)
	{
		TArray<UEdGraph*> Graphs;
		Blueprint->GetAllGraphs(Graphs);
		for (const UEdGraph* Graph : Graphs)
		{
			for (const UEdGraphNode* Node : Graph->Nodes)
			{
				if (Node->bHasCompilerMessage && Node->ErrorType <= EMessageSeverity::Error)
				{
					return Node->ErrorMsg.IsEmpty() ? TEXT("error annotation with no message") : Node->ErrorMsg;
				}
			}
		}
		return FString();
	}

	// The preflight scan: resident Blueprints that would block play. Two
	// shapes are reported: BS_Error (a compile that already failed), and a
	// dirty, non-data-only Blueprint whose last compile left error
	// annotations - the engine recompiles the latter on play and its failure
	// raises the blocking modal. Loaded-only on purpose: the modal risk comes
	// from in-memory dirty Blueprints, and loading every asset in the project
	// just to scan it would turn a cheap preflight into a full load.
	TArray<TSharedPtr<FJsonValue>> SessionScanErroredBlueprints()
	{
		TArray<TSharedPtr<FJsonValue>> Rows;
		FAssetRegistryModule* AssetRegistryModule =
			FModuleManager::GetModulePtr<FAssetRegistryModule>(TEXT("AssetRegistry"));
		if (!AssetRegistryModule)
		{
			return Rows;
		}
		TArray<FAssetData> Assets;
		AssetRegistryModule->Get().GetAssetsByClass(
			FTopLevelAssetPath(TEXT("/Script/Engine"), TEXT("Blueprint")), Assets, /*bSearchSubClasses=*/true);
		for (const FAssetData& Data : Assets)
		{
			if (!Data.IsAssetLoaded())
			{
				continue;
			}
			UBlueprint* Blueprint = Cast<UBlueprint>(Data.GetAsset());
			if (!Blueprint)
			{
				continue;
			}
			const UPackage* Package = Blueprint->GetPackage();
			if (Package && Package->HasAnyPackageFlags(PKG_ForDiffing))
			{
				continue;
			}

			FString Status;
			FString Error = SessionFirstErrorAnnotation(Blueprint);
			if (Blueprint->Status == BS_Error)
			{
				Status = TEXT("error");
				if (Error.IsEmpty())
				{
					Error = TEXT("compile status is BS_Error with no node annotations");
				}
			}
			else if (Blueprint->Status == BS_Dirty && !Blueprint->IsUpToDate()
				&& !FBlueprintEditorUtils::IsDataOnlyBlueprint(Blueprint)
				&& !Error.IsEmpty())
			{
				Status = TEXT("dirty_with_errors");
			}
			else
			{
				continue;
			}

			TSharedPtr<FJsonObject> Row = MakeShared<FJsonObject>();
			Row->SetStringField(TEXT("path"), Blueprint->GetPathName());
			Row->SetStringField(TEXT("name"), Data.AssetName.ToString());
			Row->SetStringField(TEXT("status"), Status);
			Row->SetStringField(TEXT("error"), Error);
			Rows.Add(MakeShared<FJsonValueObject>(Row));
		}
		return Rows;
	}

	// One timeline entry, parsed into FScriptedInput. Returns false with a
	// bridge response already built (the caller returns it verbatim).
	bool SessionParseInputEntry(const TSharedPtr<FJsonObject>& Entry, UEMCPPieSession::FPieSession& Config,
		FString& OutError, TArray<FString>& OutSuggestions)
	{
		double AtSeconds = 0.0;
		Entry->TryGetNumberField(TEXT("atSeconds"), AtSeconds);
		if (AtSeconds < 0.0)
		{
			OutError = TEXT("atSeconds must be 0 or greater");
			return false;
		}

		FString ActionSpec;
		const bool bHasAction = Entry->TryGetStringField(TEXT("action"), ActionSpec);
		FString KeyName;
		const bool bHasKey = Entry->TryGetStringField(TEXT("key"), KeyName);
		if (bHasAction == bHasKey)
		{
			OutError = TEXT("each input entry needs either an action or a key - exactly one of 'action' (Enhanced Input) or 'key' (raw key), not both");
			return false;
		}

		UEMCPPieSession::FScriptedInput Input;
		Input.AtSeconds = AtSeconds;

		if (bHasKey)
		{
			if (!UEMCPPieInput::ParseKeyName(KeyName, Input.Key, OutError))
			{
				return false;
			}
		}
		else
		{
			FString ResolveError;
			const UInputAction* Action = UEMCPPieInput::ResolveInputAction(ActionSpec, ResolveError, &OutSuggestions);
			if (!Action)
			{
				OutError = ResolveError;
				return false;
			}
			Input.bIsAction = true;
			Input.Action = Action;
			// A default full-press of the action's own value type, so an
			// entry can omit value.
			switch (Action->ValueType)
			{
			case EInputActionValueType::Boolean: Input.Value = FInputActionValue(true); break;
			case EInputActionValueType::Axis2D:  Input.Value = FInputActionValue(FVector2D(1.0f, 1.0f)); break;
			case EInputActionValueType::Axis3D:  Input.Value = FInputActionValue(FVector(1.0f, 1.0f, 1.0f)); break;
			case EInputActionValueType::Axis1D:
			default:                             Input.Value = FInputActionValue(1.0f); break;
			}
			TSharedPtr<FJsonValue> ValueJson = Entry->TryGetField(TEXT("value"));
			if (ValueJson.IsValid())
			{
				FString ValueError;
				if (!UEMCPPieInput::BuildInputActionValue(ValueJson, Input.Value, ValueError))
				{
					OutError = FString::Printf(
						TEXT("value does not fit this action: %s (action type: %s)"),
						*ValueError, UEMCPPieInput::DescribeInputActionValueType(Action));
					return false;
				}
			}
		}

		double HoldSeconds = 0.0;
		Entry->TryGetNumberField(TEXT("holdSeconds"), HoldSeconds);
		Input.HoldSeconds = FMath::Clamp(HoldSeconds, 0.0, UEMCPPieInput::MaxHoldSeconds);

		Config.Inputs.Add(Input);
		// A held key needs its release on the timeline too; a tap release is
		// scheduled by the fire itself, and held actions expire through the
		// hold registry.
		if (!bHasAction && Input.HoldSeconds > 0.0)
		{
			UEMCPPieSession::FScriptedInput Release = Input;
			Release.bReleasePhase = true;
			Release.bFired = false;
			Release.Outcome.Reset();
			Release.AtSeconds = Input.AtSeconds + Input.HoldSeconds;
			Config.Inputs.Add(Release);
		}
		return true;
	}
}

TSharedPtr<FJsonValue> FEditorHandlers::PieSessionStart(const TSharedPtr<FJsonObject>& Params)
{
	UEMCPPieSession::FPieSession Config;
	Config.LogCapture = MakeShared<UEMCPPieSession::FSessionLogCapture>();

	// Timeline first: every entry is validated before any editor state is
	// touched, so a bad entry reports itself even with PIE down.
	if (const TArray<TSharedPtr<FJsonValue>>* Inputs = nullptr;
		Params->TryGetArrayField(TEXT("inputs"), Inputs) && Inputs)
	{
		for (const TSharedPtr<FJsonValue>& Item : *Inputs)
		{
			const TSharedPtr<FJsonObject> Entry = Item.IsValid() ? Item->AsObject() : nullptr;
			if (!Entry.IsValid())
			{
				return MCPError(TEXT("inputs must be an array of objects ({atSeconds, action|key, value, holdSeconds})"));
			}
			TArray<FString> Suggestions;
			FString EntryError;
			if (!SessionParseInputEntry(Entry, Config, EntryError, Suggestions))
			{
				if (Suggestions.Num() > 0)
				{
					return SessionUnknownActionError(EntryError, Suggestions);
				}
				return MCPError(EntryError);
			}
		}
	}

	// Sample spec: exactly one target, and only then its property list.
	if (const TSharedPtr<FJsonObject>* SamplePtr = nullptr;
		Params->TryGetObjectField(TEXT("sample"), SamplePtr) && SamplePtr && SamplePtr->IsValid())
	{
		const TSharedPtr<FJsonObject>& Sample = *SamplePtr;
		FString ActorLabel;
		const bool bHasLabel = Sample->TryGetStringField(TEXT("actorLabel"), ActorLabel);
		const bool bHasPawn = Sample->HasField(TEXT("pawn")) && Sample->GetBoolField(TEXT("pawn"));
		if (bHasLabel && bHasPawn)
		{
			return MCPError(TEXT("sample takes either actorLabel or pawn, not both"));
		}
		TArray<FString> Properties;
		if (const TArray<TSharedPtr<FJsonValue>>* Paths = nullptr;
			Sample->TryGetArrayField(TEXT("properties"), Paths) && Paths)
		{
			for (const TSharedPtr<FJsonValue>& Path : *Paths)
			{
				if (Path.IsValid() && Path->Type == EJson::String)
				{
					Properties.Add(Path->AsString());
				}
			}
		}
		if (!bHasLabel && !bHasPawn)
		{
			return MCPError(TEXT("sample needs a target: either actorLabel or pawn"));
		}
		if (Properties.Num() == 0)
		{
			return MCPError(TEXT("sample.properties must list at least one property path (dotted paths like 'Health' or 'Mesh.RelativeLocation' work)"));
		}

		Config.bHasSample = true;
		Config.Sample.bPawn = bHasPawn;
		Config.Sample.ActorLabel = MoveTemp(ActorLabel);
		Config.Sample.Properties = MoveTemp(Properties);
		double EveryTicks = 0.0;
		if (Sample->TryGetNumberField(TEXT("everyTicks"), EveryTicks) && EveryTicks > 0.0)
		{
			Config.Sample.EveryTicks = FMath::Clamp(FMath::RoundToInt(EveryTicks), 1, 1000);
		}
	}

	double MaxSeconds = UEMCPPieSession::DefaultMaxSeconds;
	Params->TryGetNumberField(TEXT("maxSeconds"), MaxSeconds);
	Config.MaxSeconds = FMath::Clamp(MaxSeconds, 1.0, UEMCPPieSession::MaxMaxSeconds);

	double CaptureEveryTicks = 0.0;
	Params->TryGetNumberField(TEXT("captureEveryTicks"), CaptureEveryTicks);
	Config.CaptureEveryTicks = CaptureEveryTicks > 0.0 ? FMath::Clamp(FMath::RoundToInt(CaptureEveryTicks), 1, 100000) : 0;
	Config.FrameOutputDir = OptionalString(Params, TEXT("frameOutputDir"));
	if (Config.CaptureEveryTicks > 0 && Config.FrameOutputDir.IsEmpty())
	{
		return MCPError(TEXT("captureEveryTicks needs 'frameOutputDir' - the directory the PNG frames are written to (relative paths resolve under the project's Saved dir)"));
	}
	if (!Config.FrameOutputDir.IsEmpty() && FPaths::IsRelative(Config.FrameOutputDir))
	{
		Config.FrameOutputDir = FPaths::Combine(FPaths::ProjectSavedDir(), Config.FrameOutputDir);
	}

	// The one no-PIE-safe editor-state check: an explicit attach to a PIE
	// instance that is not running is refused without starting anything.
	int32 AttachInstance = INDEX_NONE;
	double RawInstance = 0.0;
	const bool bExplicitInstance = Params->TryGetNumberField(TEXT("pieInstance"), RawInstance);
	if (bExplicitInstance)
	{
		AttachInstance = FMath::RoundToInt(RawInstance);
		if (!GetPIEWorldByInstance(AttachInstance))
		{
			return MCPError(FString::Printf(
				TEXT("PIE instance %d is not running - omit pieInstance to have the session start PIE itself, or check list_pie_instances for what is live"),
				AttachInstance));
		}
	}

	// Preflight: a Blueprint that would fail compile-on-play raises a modal
	// that hangs the whole start, so refuse with the list instead.
	const TArray<TSharedPtr<FJsonValue>> Errored = SessionScanErroredBlueprints();
	if (Errored.Num() > 0)
	{
		FString Listed;
		for (int32 Index = 0; Index < FMath::Min(4, Errored.Num()); ++Index)
		{
			const TSharedPtr<FJsonObject> Row = Errored[Index]->AsObject();
			FString Name;
			if (Row.IsValid() && Row->TryGetStringField(TEXT("name"), Name))
			{
				Listed += (Listed.IsEmpty() ? TEXT("") : TEXT(", ")) + Name;
			}
		}
		TSharedPtr<FJsonObject> Response = MakeShared<FJsonObject>();
		Response->SetBoolField(TEXT("success"), false);
		Response->SetStringField(TEXT("error"), FString::Printf(
			TEXT("%d Blueprint(s) would block play with compile errors (%s%s) - fix and compile them first. Full list in 'erroredBlueprints'."),
			Errored.Num(), *Listed, Errored.Num() > 4 ? TEXT(", ...") : TEXT("")));
		Response->SetArrayField(TEXT("erroredBlueprints"), Errored);
		return MCPResult(Response);
	}

	// Launch or attach. The request returns immediately, the session manager
	// waits for the world to begin play, and poll reports "starting" until
	// then. A PIE that is already requested but has no world yet is joined,
	// not requested a second time.
	if (!GEditor)
	{
		return MCPError(TEXT("no editor available to start PIE"));
	}
	const bool bPieUnderway = GetPIEWorldByInstance(AttachInstance) != nullptr || GEditor->IsPlaySessionInProgress();
	Config.bStartedPie = !bPieUnderway;
	Config.PIEInstance = AttachInstance;
	if (!bPieUnderway)
	{
		GEditor->RequestPlaySession(FRequestPlaySessionParams());
	}

	GLog->AddOutputDevice(Config.LogCapture.Get());
	const TSharedPtr<UEMCPPieSession::FPieSession> Session =
		UEMCPPieSession::FPieSessionManager::Get().AddSession(MoveTemp(Config));

	TSharedPtr<FJsonObject> Response = MCPSuccess();
	Response->SetStringField(TEXT("sessionId"), Session->Id);
	Response->SetStringField(TEXT("state"), UEMCPPieSession::StateToString(Session->State));
	Response->SetNumberField(TEXT("maxSeconds"), Session->MaxSeconds);
	Response->SetNumberField(TEXT("inputsQueued"), Session->Inputs.Num());
	Response->SetBoolField(TEXT("startedPie"), Session->bStartedPie);
	Response->SetStringField(TEXT("note"), Session->bStartedPie
		? TEXT("PIE is starting; poll this session - it reports running once the PIE world has begun play")
		: TEXT("attached to the running PIE session"));
	return MCPResult(Response);
}

TSharedPtr<FJsonValue> FEditorHandlers::PieSessionPoll(const TSharedPtr<FJsonObject>& Params)
{
	const FString SessionId = OptionalString(Params, TEXT("sessionId"));
	if (SessionId.IsEmpty())
	{
		return MCPError(TEXT("pie_session_poll requires 'sessionId' - the id pie_session_start returned"));
	}
	const TSharedPtr<UEMCPPieSession::FPieSession> Session =
		UEMCPPieSession::FPieSessionManager::Get().FindSession(SessionId);
	if (!Session.IsValid())
	{
		return MCPError(FString::Printf(
			TEXT("Unknown sessionId '%s' - ids come from pie_session_start and die with the editor process"), *SessionId));
	}

	const int32 MaxResults = FMath::Clamp(
		OptionalInt(Params, TEXT("maxResults"), UEMCPPieSession::DefaultPollResults),
		1, UEMCPPieSession::MaxPollResults);
	const int32 Offset = FMath::Max(0, OptionalInt(Params, TEXT("offset"), 0));

	TSharedPtr<FJsonObject> Response = MCPSuccess();
	Response->SetStringField(TEXT("sessionId"), Session->Id);
	Response->SetStringField(TEXT("state"), UEMCPPieSession::StateToString(Session->State));
	Response->SetNumberField(TEXT("elapsedSeconds"), Session->ElapsedForReport());
	Response->SetNumberField(TEXT("ticks"), Session->Ticks);
	Response->SetNumberField(TEXT("maxSeconds"), Session->MaxSeconds);
	Response->SetBoolField(TEXT("startedPie"), Session->bStartedPie);
	if (!Session->Reason.IsEmpty())
	{
		Response->SetStringField(TEXT("reason"), Session->Reason);
	}
	if (Session->PIEInstance != INDEX_NONE)
	{
		Response->SetNumberField(TEXT("pieInstance"), Session->PIEInstance);
	}

	// Input outcomes: small, so always returned whole.
	TArray<TSharedPtr<FJsonValue>> InputsJson;
	int32 FiredCount = 0;
	for (int32 Index = 0; Index < Session->Inputs.Num(); ++Index)
	{
		const UEMCPPieSession::FScriptedInput& Input = Session->Inputs[Index];
		if (Input.bReleasePhase)
		{
			continue; // reported on the row of the press it belongs to
		}
		TSharedPtr<FJsonObject> Row = MakeShared<FJsonObject>();

		// A held key's release entry directly follows its press on the timeline.
		const UEMCPPieSession::FScriptedInput* Release = Session->Inputs.IsValidIndex(Index + 1) && Session->Inputs[Index + 1].bReleasePhase
			? &Session->Inputs[Index + 1] : nullptr;
		if (Release)
		{
			Row->SetBoolField(TEXT("released"), Release->bKeyReleased);
			if (!Release->Outcome.IsEmpty())
			{
				Row->SetStringField(TEXT("releaseOutcome"), Release->Outcome);
			}
		}
		Row->SetNumberField(TEXT("atSeconds"), Input.AtSeconds);
		Row->SetStringField(TEXT("target"), Input.bIsAction
			? (Input.Action.IsValid() ? Input.Action->GetName() : TEXT("<unloaded action>"))
			: Input.Key.GetFName().ToString());
		Row->SetBoolField(TEXT("fired"), Input.bFired);
		if (Input.HoldSeconds > 0.0)
		{
			Row->SetNumberField(TEXT("holdSeconds"), Input.HoldSeconds);
		}
		if (!Input.Outcome.IsEmpty())
		{
			Row->SetStringField(TEXT("outcome"), Input.Outcome);
		}
		FiredCount += Input.bFired ? 1 : 0;
		InputsJson.Add(MakeShared<FJsonValueObject>(Row));
	}
	Response->SetArrayField(TEXT("inputs"), InputsJson);
	Response->SetNumberField(TEXT("inputsFired"), FiredCount);

	// Samples: paged. totalSamples with the offset echo, so a client can
	// walk a long session without re-fetching what it has.
	Response->SetNumberField(TEXT("totalSamples"), Session->Samples.Num());
	TArray<TSharedPtr<FJsonValue>> SamplesJson;
	if (Offset < Session->Samples.Num())
	{
		const int32 Count = FMath::Min(MaxResults, Session->Samples.Num() - Offset);
		for (int32 Index = Offset; Index < Offset + Count; ++Index)
		{
			const UEMCPPieSession::FSampleRow& Row = Session->Samples[Index];
			TSharedPtr<FJsonObject> RowJson = MakeShared<FJsonObject>();
			RowJson->SetNumberField(TEXT("atSeconds"), Row.AtSeconds);
			RowJson->SetNumberField(TEXT("tick"), Row.Tick);
			RowJson->SetBoolField(TEXT("targetFound"), Row.bTargetFound);
			if (!Row.Target.IsEmpty())
			{
				RowJson->SetStringField(TEXT("target"), Row.Target);
			}
			if (Row.Values.IsValid())
			{
				RowJson->SetObjectField(TEXT("properties"), Row.Values);
			}
			if (Row.Missing.Num() > 0)
			{
				RowJson->SetArrayField(TEXT("missingProperties"), Row.Missing);
			}
			if (!Row.Note.IsEmpty())
			{
				RowJson->SetStringField(TEXT("note"), Row.Note);
			}
			SamplesJson.Add(MakeShared<FJsonValueObject>(RowJson));
		}
	}
	Response->SetArrayField(TEXT("samples"), SamplesJson);
	Response->SetNumberField(TEXT("sampleOffset"), Offset);
	Response->SetNumberField(TEXT("sampleCount"), SamplesJson.Num());

	// Frames: last few only - a captureEveryTicks=1 session can produce more
	// rows than a sensible response holds, and the files on disk are the
	// payload anyway.
	Response->SetNumberField(TEXT("framesTotal"), Session->Frames.Num());
	TArray<TSharedPtr<FJsonValue>> FramesJson;
	const int32 FrameStart = FMath::Max(0, Session->Frames.Num() - UEMCPPieSession::MaxFramesPerPoll);
	for (int32 Index = FrameStart; Index < Session->Frames.Num(); ++Index)
	{
		const UEMCPPieSession::FFrameRow& Row = Session->Frames[Index];
		TSharedPtr<FJsonObject> RowJson = MakeShared<FJsonObject>();
		RowJson->SetNumberField(TEXT("atSeconds"), Row.AtSeconds);
		RowJson->SetBoolField(TEXT("ok"), Row.bOk);
		if (!Row.File.IsEmpty())
		{
			RowJson->SetStringField(TEXT("file"), Row.File);
			RowJson->SetNumberField(TEXT("width"), Row.Width);
			RowJson->SetNumberField(TEXT("height"), Row.Height);
		}
		if (!Row.Note.IsEmpty())
		{
			RowJson->SetStringField(TEXT("note"), Row.Note);
		}
		FramesJson.Add(MakeShared<FJsonValueObject>(RowJson));
	}
	Response->SetArrayField(TEXT("frames"), FramesJson);

	// Log errors captured since the session started, newest capped.
	if (Session->LogCapture.IsValid())
	{
		const TArray<UEMCPPieSession::FSessionLogLine> Lines = Session->LogCapture->CopyLines();
		Response->SetNumberField(TEXT("logErrorCount"), Lines.Num());
		TArray<TSharedPtr<FJsonValue>> SessionLogJson;
		const int32 LogStart = FMath::Max(0, Lines.Num() - UEMCPPieSession::MaxLogErrorsPerPoll);
		for (int32 Index = LogStart; Index < Lines.Num(); ++Index)
		{
			TSharedPtr<FJsonObject> Row = MakeShared<FJsonObject>();
			Row->SetNumberField(TEXT("atSeconds"), Lines[Index].AtSeconds);
			Row->SetStringField(TEXT("message"), Lines[Index].Message);
			SessionLogJson.Add(MakeShared<FJsonValueObject>(Row));
		}
		Response->SetArrayField(TEXT("logErrors"), SessionLogJson);
	}

	return MCPResult(Response);
}

TSharedPtr<FJsonValue> FEditorHandlers::PieSessionStop(const TSharedPtr<FJsonObject>& Params)
{
	const FString SessionId = OptionalString(Params, TEXT("sessionId"));
	if (SessionId.IsEmpty())
	{
		return MCPError(TEXT("pie_session_stop requires 'sessionId' - the id pie_session_start returned"));
	}
	UEMCPPieSession::FPieSessionManager& Manager = UEMCPPieSession::FPieSessionManager::Get();
	const TSharedPtr<UEMCPPieSession::FPieSession> Session = Manager.FindSession(SessionId);
	if (!Session.IsValid())
	{
		return MCPError(FString::Printf(
			TEXT("Unknown sessionId '%s' - ids come from pie_session_start and die with the editor process"), *SessionId));
	}
	Manager.StopSession(SessionId);

	TSharedPtr<FJsonObject> Response = MCPSuccess();
	Response->SetStringField(TEXT("sessionId"), Session->Id);
	Response->SetStringField(TEXT("state"), UEMCPPieSession::StateToString(Session->State));
	Response->SetNumberField(TEXT("elapsedSeconds"), Session->ElapsedForReport());
	Response->SetNumberField(TEXT("totalSamples"), Session->Samples.Num());
	if (!Session->Reason.IsEmpty())
	{
		Response->SetStringField(TEXT("reason"), Session->Reason);
	}
	return MCPResult(Response);
}

TSharedPtr<FJsonValue> FEditorHandlers::ListErroredBlueprints(const TSharedPtr<FJsonObject>& /*Params*/)
{
	const TArray<TSharedPtr<FJsonValue>> Rows = SessionScanErroredBlueprints();
	TSharedPtr<FJsonObject> Response = MCPSuccess();
	Response->SetNumberField(TEXT("count"), Rows.Num());
	Response->SetArrayField(TEXT("blueprints"), Rows);
	return MCPResult(Response);
}
