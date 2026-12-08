#pragma once

#include "CoreMinimal.h"
#include "Dom/JsonValue.h"
#include "Dom/JsonObject.h"

class FDialogHandlers
{
public:
	static void RegisterHandlers(class FMCPHandlerRegistry& Registry);

	// Call once during module startup to hook FCoreDelegates::ModalMessageDialog
	static void InstallDialogHook();

	// Call during module shutdown to restore the original delegate
	static void RemoveDialogHook();

	// Add a default dialog policy (e.g. auto-accept overwrite dialogs).
	// Defaults are kept separate from set_dialog_policy entries: they only
	// auto-answer dialogs the bridge raised, never a human's own dialog.
	static void AddDefaultPolicy(const FString& Pattern, EAppReturnType::Type Response);

	// Note that the bridge itself requested an editor shutdown (called from
	// RequestEditorShutdown). Shutdown prompts ("Save Content?") can arrive
	// after the handler that scheduled the close has returned, so the in-flight
	// flag alone would not cover them; with this set, defaults keep answering
	// until the editor exits. Never reset: the editor is closing.
	static void NoteBridgeShutdownRequested();

	/**
	 * Describe the modal window currently blocking the editor, if any. Game
	 * thread only (it walks the Slate widget tree). Shared with
	 * FMCPEngineStatus, which captures the same description into its snapshot
	 * so an out-of-band caller can see the dialog that is blocking the very
	 * request it is waiting on.
	 */
	static bool DescribeActiveModal(FString& OutTitle, FString& OutMessage, TArray<FString>& OutButtons);

private:
	// Dialog policy: pattern -> response mapping
	struct FDialogPolicy
	{
		FString Pattern;
		EAppReturnType::Type Response;
	};

	// Handler implementations
	static TSharedPtr<FJsonValue> SetDialogPolicy(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ClearDialogPolicy(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> GetDialogPolicy(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ListDialogs(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> RespondToDialog(const TSharedPtr<FJsonObject>& Params);

	// The hooked dialog handler
	static EAppReturnType::Type HandleModalDialog(EAppMsgType::Type MsgType, const FText& Text, const FText& Title);
	// FCoreDelegates::ModalMessageDialog (UE 5.7) signature includes an EAppMsgCategory.
	static EAppReturnType::Type HandleModalDialogV2(enum EAppMsgCategory Category, EAppMsgType::Type MsgType, const FText& Text, const FText& Title);

	// Convert string to EAppReturnType
	static EAppReturnType::Type ParseResponseType(const FString& ResponseStr);
	static FString ResponseTypeToString(EAppReturnType::Type Response);
	static FString MsgTypeToString(EAppMsgType::Type MsgType);

	// Active agent-set policies (set_dialog_policy); applied to every dialog
	static TArray<FDialogPolicy> Policies;

	// Startup safety-net policies (AddDefaultPolicy); applied only to dialogs
	// the bridge raised - an in-flight handler or a bridge-requested shutdown
	static TArray<FDialogPolicy> DefaultPolicies;

	// Original delegate handle (so we can unbind)
	static FDelegateHandle OriginalDelegateHandle;

	// Whether we've installed our hook
	static bool bHookInstalled;

	// Whether the bridge requested an editor shutdown (NoteBridgeShutdownRequested)
	static bool bBridgeShutdownRequested;
};
