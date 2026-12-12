// Coverage for the resultVariable channel of run_python_file, specifically the
// case that used to lose it: a script that raises after binding the variable.
//
// Both halves of the contract are asserted here because they fail in opposite
// directions. Reading the variable only on success hides the partial value and
// makes a crashed script indistinguishable from one that never got that far;
// reading it unconditionally but not reporting the traceback replaces one loss
// with another. The handler needs a live interpreter, so this test skips rather
// than fails where there is none.

#if WITH_DEV_AUTOMATION_TESTS

#include "Handlers/EditorHandlers.h"
#include "HandlerRegistry.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "HAL/FileManager.h"
#include "IPythonScriptPlugin.h"
#include "Misc/AutomationTest.h"
#include "Misc/FileHelper.h"
#include "Misc/Guid.h"
#include "Misc/Paths.h"

namespace
{
	/** A scratch .py under the automation temp dir. Unique per run so a stale
	 *  script from an earlier editor session cannot be what gets executed. */
	FString WriteScratchScript(const TCHAR* Leaf, const FString& Body)
	{
		const FString Path = FPaths::Combine(
			FPaths::AutomationTransientDir(),
			FString::Printf(TEXT("UE_MCP_ResultVariable_%s_%s.py"), Leaf, *FGuid::NewGuid().ToString(EGuidFormats::Digits)));
		IFileManager::Get().MakeDirectory(*FPaths::GetPath(Path), /*Tree*/ true);
		FFileHelper::SaveStringToFile(Body, *Path);
		return Path;
	}

	void RemoveScratchScript(const FString& Path)
	{
		IFileManager::Get().Delete(*Path, /*RequireExists*/ false);
	}

	/** Drive run_python_file and hand back its response object, or nullptr. */
	TSharedPtr<FJsonObject> RunPythonFile(const FString& FilePath, const TCHAR* ResultVariable)
	{
		FMCPHandlerRegistry Registry;
		FEditorHandlers::RegisterHandlers(Registry);

		TSharedPtr<FJsonObject> Params = MakeShared<FJsonObject>();
		Params->SetStringField(TEXT("filePath"), FilePath);
		Params->SetStringField(TEXT("resultVariable"), ResultVariable);

		const TSharedPtr<FJsonValue> Response = Registry.ExecuteHandler(TEXT("run_python_file"), Params);
		return (Response.IsValid() && Response->Type == EJson::Object) ? Response->AsObject() : nullptr;
	}

	bool HasStringField(const TSharedPtr<FJsonObject>& Obj, const TCHAR* Key, FString& Out)
	{
		return Obj.IsValid() && Obj->TryGetStringField(Key, Out);
	}

	bool HasBoolField(const TSharedPtr<FJsonObject>& Obj, const TCHAR* Key, bool& Out)
	{
		return Obj.IsValid() && Obj->TryGetBoolField(Key, Out);
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FEditorPythonResultVariableTest,
	"UE.MCP.Editor.RunPythonFile.ResultSurvivesException",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FEditorPythonResultVariableTest::RunTest(const FString& Parameters)
{
	IPythonScriptPlugin* PythonPlugin = IPythonScriptPlugin::Get();
	if (!PythonPlugin || !PythonPlugin->IsPythonAvailable())
	{
		AddWarning(TEXT("Python scripting is unavailable here; the resultVariable-after-exception contract is uncovered."));
		return true;
	}

	// Round 1: the script binds the variable and then raises. The value it
	// reached is the caller's evidence of how far the script got, so it has to
	// survive the exception. CommandResult is a Python repr() on success, which
	// is what makes the quoting below part of the contract.
	const FString PartialPath = WriteScratchScript(
		TEXT("Partial"),
		TEXT("result = 'partial'\nraise RuntimeError('boom')\n"));
	// The plugin logs every line of a captured traceback at Error verbosity
	// (PyUtil::LogPythonError), and the automation framework fails a test on
	// any unexpected error log, so each line these scripts provoke is
	// registered before the run. Occurrences 0 means "one or more, no upper
	// limit": the exact line count varies with the traceback, but every
	// pattern is narrow enough to only match lines this test causes. The
	// registrations live for the whole test and also cover round 2.
	AddExpectedError(TEXT("Traceback"), EAutomationExpectedErrorFlags::Contains, /*Occurrences*/ 0);
	AddExpectedError(TEXT("File \""), EAutomationExpectedErrorFlags::Contains, /*Occurrences*/ 0);
	AddExpectedError(TEXT("RuntimeError: boom"), EAutomationExpectedErrorFlags::Contains, /*Occurrences*/ 0);
	// The traceback echoes the source line that raised as well. AddExpectedError
	// defaults to IsRegex, so the opening paren is escaped.
	AddExpectedError(TEXT("raise RuntimeError\\("), EAutomationExpectedErrorFlags::Contains, /*Occurrences*/ 0);
	const TSharedPtr<FJsonObject> PartialResponse = RunPythonFile(PartialPath, TEXT("result"));
	TestTrue(TEXT("a raising script still returns an object"), PartialResponse.IsValid());
	if (PartialResponse.IsValid())
	{
		bool bSuccess = true;
		FString ResultText, ErrorText;
		TestTrue(TEXT("the response reports the failure"), HasBoolField(PartialResponse, TEXT("success"), bSuccess) && !bSuccess);

		TestTrue(TEXT("the partial value is returned as result"), HasStringField(PartialResponse, TEXT("result"), ResultText));
		TestEqual(TEXT("result is the repr of the partial value"), ResultText, FString(TEXT("'partial'")));

		bool bResolved = false;
		TestTrue(TEXT("the response reports the lookup outcome"), HasBoolField(PartialResponse, TEXT("resultVariableResolved"), bResolved));
		TestTrue(TEXT("the variable resolved after the exception"), bResolved);

		TestTrue(TEXT("the traceback is returned as error"), HasStringField(PartialResponse, TEXT("error"), ErrorText));
		TestTrue(TEXT("the error carries the exception"), ErrorText.Contains(TEXT("boom")));
	}
	RemoveScratchScript(PartialPath);

	// Round 2: nothing is bound before the raise, so there is no partial value
	// to return. The lookup must say so rather than pretend, and the response
	// must still carry the script's own traceback - not the NameError raised by
	// the lookup that failed to find the name.
	const FString MissingPath = WriteScratchScript(
		TEXT("Missing"),
		TEXT("raise RuntimeError('boom before assignment')\n"));
	const TSharedPtr<FJsonObject> MissingResponse = RunPythonFile(MissingPath, TEXT("uemcp_never_bound"));
	TestTrue(TEXT("a script that never binds still returns an object"), MissingResponse.IsValid());
	if (MissingResponse.IsValid())
	{
		bool bResolved = true;
		TestTrue(TEXT("the response reports the lookup outcome"), HasBoolField(MissingResponse, TEXT("resultVariableResolved"), bResolved));
		TestFalse(TEXT("an unbound variable reports as unresolved"), bResolved);

		FString ErrorText;
		TestTrue(TEXT("the traceback is returned as error"), HasStringField(MissingResponse, TEXT("error"), ErrorText));
		TestTrue(TEXT("the error carries the exception"), ErrorText.Contains(TEXT("boom")));
		TestFalse(TEXT("the error is the script's, not the lookup's"), ErrorText.Contains(TEXT("NameError")));
	}
	const auto Reused = RunPythonFile(MissingPath, TEXT("result"));
	bool bReused = true;
	TestTrue(TEXT("a previous result cannot leak into this run"),
		Reused && HasBoolField(Reused, TEXT("resultVariableResolved"), bReused) && !bReused);
	FMCPHandlerRegistry Registry;
	FEditorHandlers::RegisterHandlers(Registry);
	auto Inline = MakeShared<FJsonObject>();
	Inline->SetStringField(TEXT("resultVariable"), TEXT("result"));
	Inline->SetStringField(TEXT("code"), TEXT("raise RuntimeError('boom before assignment')"));
	auto Response = Registry.ExecuteHandler(TEXT("execute_python"), Inline);
	TestTrue(TEXT("inline script cannot reuse the previous result"), Response &&
		HasBoolField(Response->AsObject(), TEXT("resultVariableResolved"), bReused) && !bReused);
	RemoveScratchScript(MissingPath);

	return true;
}

#endif