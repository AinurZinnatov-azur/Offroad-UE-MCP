// Coverage for the editor read actions: get_cvars reads console variables by
// exact name or by prefix, and find_object can export requested property
// values on every match it returns.
//
// The cvar tests register their own variables under a private prefix so the
// expected counts never depend on which engine or project cvars happen to be
// loaded, and the find_object test builds its object in the transient package:
// nothing is saved to disk and no project content is touched.

#if WITH_DEV_AUTOMATION_TESTS

#include "Handlers/EditorHandlers.h"
#include "HandlerRegistry.h"
#include "MaterialTestFixture.h"
#include "Misc/AutomationTest.h"
#include "HAL/IConsoleManager.h"
#include "Components/SceneComponent.h"
#include "UObject/UnrealType.h"
#include "UObject/UObjectGlobals.h"

namespace
{
	// Registers cvars for one test and unregisters exactly what it registered
	// on scope exit, so a failed assertion cannot leak a registration into the
	// next test. A stale registration from an earlier crashed run is removed
	// first: registering an already-registered name is what the console manager
	// logs about.
	struct FReadsCvarScope
	{
		TArray<IConsoleVariable*> Owned;

		~FReadsCvarScope()
		{
			IConsoleManager& ConsoleManager = IConsoleManager::Get();
			for (IConsoleVariable* CVar : Owned)
			{
				if (CVar)
				{
					ConsoleManager.UnregisterConsoleObject(CVar, false);
				}
			}
		}

		IConsoleVariable* Add(const TCHAR* Name, const int32 Value, const TCHAR* Help)
		{
			return AddImpl(Name, Value, Help);
		}

		IConsoleVariable* Add(const TCHAR* Name, const float Value, const TCHAR* Help)
		{
			return AddImpl(Name, Value, Help);
		}

		IConsoleVariable* Add(const TCHAR* Name, const bool Value, const TCHAR* Help)
		{
			return AddImpl(Name, Value, Help);
		}

	private:
		template <typename T>
		IConsoleVariable* AddImpl(const TCHAR* Name, const T Value, const TCHAR* Help)
		{
			IConsoleManager& ConsoleManager = IConsoleManager::Get();
			ConsoleManager.UnregisterConsoleObject(Name, false);
			IConsoleVariable* CVar = ConsoleManager.RegisterConsoleVariable(Name, Value, Help);
			Owned.Add(CVar);
			return CVar;
		}
	};

	// The type an IConsoleObject really is, read straight off the interface: a
	// variable answers exactly one of the four typed accessors. This is the
	// ground truth the handler's reported type is held against.
	FString ReadsCvarType(IConsoleObject* Obj)
	{
		if (Obj->AsVariableBool()) return TEXT("bool");
		if (Obj->AsVariableInt()) return TEXT("int");
		if (Obj->AsVariableFloat()) return TEXT("float");
		if (Obj->AsVariableString()) return TEXT("string");
		return TEXT("unknown");
	}

	TSharedPtr<FJsonObject> MakeReadsRequest()
	{
		return MakeShared<FJsonObject>();
	}

	// Names of the rows in a cvars array, in response order.
	TArray<FString> ReadsRowNames(const TSharedPtr<FJsonObject>& Response)
	{
		TArray<FString> Names;
		for (const TSharedPtr<FJsonValue>& V : MaterialTestActions::ArrayField(Response, TEXT("cvars")))
		{
			FString Name;
			if (V.IsValid() && V->Type == EJson::Object && V->AsObject()->TryGetStringField(TEXT("name"), Name))
			{
				Names.Add(Name);
			}
		}
		return Names;
	}

	// Hold one reported row against a direct read of the same variable through
	// IConsoleManager: the value must match GetString() and the reported type
	// must match what the variable actually is.
	void CheckReadsRow(FAutomationTestBase* Test, const TSharedPtr<FJsonObject>& Row, IConsoleVariable* CVar)
	{
		if (!Test->TestNotNull(TEXT("row resolves to a registered variable"), CVar))
		{
			return;
		}
		FString Name;
		if (!Row.IsValid() || !Row->TryGetStringField(TEXT("name"), Name) || Name.IsEmpty())
		{
			Test->AddError(TEXT("row is an object with a name"));
			return;
		}
		FString ReportedValue;
		Test->TestTrue(FString::Printf(TEXT("row %s carries a value"), *Name), Row->TryGetStringField(TEXT("value"), ReportedValue));
		Test->TestEqual(FString::Printf(TEXT("value of %s matches IConsoleManager"), *Name), ReportedValue, CVar->GetString());
		Test->TestEqual(FString::Printf(TEXT("type of %s matches the variable's real type"), *Name),
			Row->GetStringField(TEXT("type")), ReadsCvarType(CVar));
		FString Help;
		Test->TestTrue(FString::Printf(TEXT("row %s carries help"), *Name), Row->TryGetStringField(TEXT("help"), Help) && !Help.IsEmpty());
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCvarReadsByNameTest,
	"UE.MCP.Editor.Reads.CvarsByName",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCvarReadsByNameTest::RunTest(const FString& Parameters)
{
	FReadsCvarScope Scope;
	IConsoleVariable* IntCVar = Scope.Add(TEXT("uemcp.reads.name.intVal"), 42, TEXT("Reads test int"));
	IConsoleVariable* FloatCVar = Scope.Add(TEXT("uemcp.reads.name.floatVal"), 1.5f, TEXT("Reads test float"));
	IConsoleVariable* BoolCVar = Scope.Add(TEXT("uemcp.reads.name.boolVal"), true, TEXT("Reads test bool"));
	TestNotNull(TEXT("int cvar registered"), IntCVar);
	TestNotNull(TEXT("float cvar registered"), FloatCVar);
	TestNotNull(TEXT("bool cvar registered"), BoolCVar);

	FMCPHandlerRegistry Registry;
	FEditorHandlers::RegisterHandlers(Registry);

	TSharedPtr<FJsonObject> Request = MakeReadsRequest();
	Request->SetArrayField(TEXT("names"), {
		MakeShared<FJsonValueString>(TEXT("r.ScreenPercentage")),
		MakeShared<FJsonValueString>(TEXT("uemcp.reads.name.intVal")),
		MakeShared<FJsonValueString>(TEXT("uemcp.reads.name.floatVal")),
		MakeShared<FJsonValueString>(TEXT("uemcp.reads.name.boolVal")),
		MakeShared<FJsonValueString>(TEXT("uemcp.reads.name.gone")),
	});

	const TSharedPtr<FJsonObject> Response = MaterialTestActions::RunAction(this, Registry, TEXT("get_cvars"), Request);
	if (!Response)
	{
		return true;
	}
	// One unknown name must not fail the whole read: it belongs under missing.
	TestTrue(TEXT("get_cvars succeeds with an unknown name in the list"), MaterialTestActions::SuccessFlag(Response));

	const TArray<TSharedPtr<FJsonValue>> Missing = MaterialTestActions::ArrayField(Response, TEXT("missing"));
	TestEqual(TEXT("the unknown name is reported under missing"), Missing.Num(), 1);
	if (Missing.Num() == 1 && Missing[0].IsValid())
	{
		FString MissingName;
		TestTrue(TEXT("missing entries are strings"), Missing[0]->TryGetString(MissingName));
		TestEqual(TEXT("missing names the requested spelling"),
			MissingName, FString(TEXT("uemcp.reads.name.gone")));
	}

	const TArray<TSharedPtr<FJsonValue>> Rows = MaterialTestActions::ArrayField(Response, TEXT("cvars"));
	TestEqual(TEXT("one row per name that exists"), Rows.Num(), 4);

	TPair<FString, IConsoleVariable*> Known[3];
	Known[0] = { TEXT("uemcp.reads.name.intVal"), IntCVar };
	Known[1] = { TEXT("uemcp.reads.name.floatVal"), FloatCVar };
	Known[2] = { TEXT("uemcp.reads.name.boolVal"), BoolCVar };
	for (const TSharedPtr<FJsonValue>& V : Rows)
	{
		if (!V.IsValid() || V->Type != EJson::Object)
		{
			continue;
		}
		const TSharedPtr<FJsonObject> Row = V->AsObject();
		FString Name;
		Row->TryGetStringField(TEXT("name"), Name);
		if (Name == TEXT("r.ScreenPercentage"))
		{
			// A known engine variable the test did not register itself.
			CheckReadsRow(this, Row, IConsoleManager::Get().FindConsoleVariable(TEXT("r.ScreenPercentage")));
		}
		else
		{
			bool bChecked = false;
			for (const TPair<FString, IConsoleVariable*>& Entry : Known)
			{
				if (Entry.Key == Name)
				{
					CheckReadsRow(this, Row, Entry.Value);
					bChecked = true;
					break;
				}
			}
			if (!bChecked)
			{
				AddError(FString::Printf(TEXT("unexpected row: %s"), *Name));
			}
		}
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCvarReadsByPrefixTest,
	"UE.MCP.Editor.Reads.CvarsByPrefix",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCvarReadsByPrefixTest::RunTest(const FString& Parameters)
{
	FReadsCvarScope Scope;
	Scope.Add(TEXT("uemcp.reads.page.alpha"), 1, TEXT("Reads pagination alpha"));
	Scope.Add(TEXT("uemcp.reads.page.beta"), 2.5f, TEXT("Reads pagination beta"));
	Scope.Add(TEXT("uemcp.reads.page.gamma"), true, TEXT("Reads pagination gamma"));

	FMCPHandlerRegistry Registry;
	FEditorHandlers::RegisterHandlers(Registry);

	// Pages must stay stable across calls, which they only are when the
	// handler sorts the match set: the console manager does not promise an
	// order for its enumeration.
	const TArray<FString> ExpectedNames = {
		TEXT("uemcp.reads.page.alpha"),
		TEXT("uemcp.reads.page.beta"),
		TEXT("uemcp.reads.page.gamma"),
	};

	auto RunPrefix = [this, &Registry](const TCHAR* Prefix, int32 MaxResults, int32 Offset) -> TSharedPtr<FJsonObject>
	{
		TSharedPtr<FJsonObject> Request = MakeReadsRequest();
		Request->SetStringField(TEXT("prefix"), Prefix);
		Request->SetNumberField(TEXT("maxResults"), MaxResults);
		Request->SetNumberField(TEXT("offset"), Offset);
		return MaterialTestActions::RunAction(this, Registry, TEXT("get_cvars"), Request);
	};

	const TSharedPtr<FJsonObject> Full = RunPrefix(TEXT("uemcp.reads.page"), 100, 0);
	if (!Full)
	{
		return true;
	}
	TestTrue(TEXT("prefix read succeeds"), MaterialTestActions::SuccessFlag(Full));
	TestEqual(TEXT("full page reports the exact match count"),
		MaterialTestActions::NumberField(Full, TEXT("totalMatches")), 3);
	TestEqual(TEXT("full page returns every match"), MaterialTestActions::NumberField(Full, TEXT("count")), 3);
	TestFalse(TEXT("full page has no more pages"), Full->GetBoolField(TEXT("hasMore")));
	TestEqual(TEXT("prefix page lists the registered cvars in name order"), ReadsRowNames(Full), ExpectedNames);

	const TSharedPtr<FJsonObject> Page0 = RunPrefix(TEXT("uemcp.reads.page"), 2, 0);
	if (Page0)
	{
		TestTrue(TEXT("page 0 succeeds"), MaterialTestActions::SuccessFlag(Page0));
		TestEqual(TEXT("page 0 count is maxResults"), MaterialTestActions::NumberField(Page0, TEXT("count")), 2);
		TestTrue(TEXT("page 0 has more pages"), Page0->GetBoolField(TEXT("hasMore")));
		TestEqual(TEXT("page 0 holds the first two names in order"),
			ReadsRowNames(Page0), TArray<FString>({ ExpectedNames[0], ExpectedNames[1] }));
	}

	const TSharedPtr<FJsonObject> Page1 = RunPrefix(TEXT("uemcp.reads.page"), 2, 2);
	if (Page1)
	{
		TestEqual(TEXT("page 1 holds the tail"), MaterialTestActions::NumberField(Page1, TEXT("count")), 1);
		TestFalse(TEXT("page 1 has no more pages"), Page1->GetBoolField(TEXT("hasMore")));
		TestEqual(TEXT("page 1 continues the ordering"), ReadsRowNames(Page1), TArray<FString>({ ExpectedNames[2] }));
	}

	const TSharedPtr<FJsonObject> None = RunPrefix(TEXT("uemcp.reads.none.such"), 100, 0);
	if (None)
	{
		// A prefix with no matches is an empty answer, not an error.
		TestTrue(TEXT("zero matches succeeds"), MaterialTestActions::SuccessFlag(None));
		TestEqual(TEXT("zero matches reports no rows"), MaterialTestActions::NumberField(None, TEXT("count")), 0);
		TestEqual(TEXT("zero matches reports an exact total"),
			MaterialTestActions::NumberField(None, TEXT("totalMatches")), 0);
		TestFalse(TEXT("zero matches has no more pages"), None->GetBoolField(TEXT("hasMore")));
	}

	// Neither names nor prefix: a validation error, not a whole-console dump.
	const TSharedPtr<FJsonObject> ErrResponse = MaterialTestActions::RunAction(
		this, Registry, TEXT("get_cvars"), MakeReadsRequest());
	if (ErrResponse)
	{
		TestFalse(TEXT("no selector is an error"), MaterialTestActions::SuccessFlag(ErrResponse));
		FString Error;
		TestTrue(TEXT("no selector names a reason"), ErrResponse->TryGetStringField(TEXT("error"), Error) && !Error.IsEmpty());
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FFindObjectReadsPropertiesTest,
	"UE.MCP.Editor.Reads.FindObjectProperties",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFindObjectReadsPropertiesTest::RunTest(const FString& Parameters)
{
	const FString UniqueName = TEXT("UEMCPReadsPropsComp");
	// Remove a leftover from an earlier crashed run, so the name search below
	// can only ever match the object this test creates.
	if (UObject* Stale = FindObject<USceneComponent>(GetTransientPackage(), *UniqueName))
	{
		Stale->MarkAsGarbage();
	}
	USceneComponent* Comp = NewObject<USceneComponent>(GetTransientPackage(), *UniqueName);
	TestNotNull(TEXT("fixture component created"), Comp);
	if (!Comp)
	{
		return true;
	}
	Comp->SetRelativeLocation(FVector(11.0, 22.0, 33.0));
	Comp->SetMobility(EComponentMobility::Movable);

	// Expected export text, read off the fixture itself with the same
	// reflection exporter the handler is expected to use.
	auto ExpectedExport = [](UObject* Obj, const TCHAR* PropName) -> FString
	{
		FProperty* P = Obj->GetClass()->FindPropertyByName(PropName);
		if (!P)
		{
			return FString();
		}
		FString S;
		P->ExportTextItem_Direct(S, P->ContainerPtrToValuePtr<void>(Obj), nullptr, Obj, PPF_None);
		return S;
	};

	FMCPHandlerRegistry Registry;
	FEditorHandlers::RegisterHandlers(Registry);

	TSharedPtr<FJsonObject> Request = MakeReadsRequest();
	Request->SetStringField(TEXT("className"), TEXT("SceneComponent"));
	Request->SetStringField(TEXT("nameContains"), UniqueName);
	Request->SetArrayField(TEXT("properties"), {
		MakeShared<FJsonValueString>(TEXT("RelativeLocation")),
		MakeShared<FJsonValueString>(TEXT("Mobility")),
		MakeShared<FJsonValueString>(TEXT("NoSuchPropertyHere")),
	});

	const TSharedPtr<FJsonObject> Response = MaterialTestActions::RunAction(this, Registry, TEXT("find_object"), Request);
	if (!Response)
	{
		return true;
	}
	TestTrue(TEXT("find_object succeeds"), MaterialTestActions::SuccessFlag(Response));

	const TArray<TSharedPtr<FJsonValue>> Matches = MaterialTestActions::ArrayField(Response, TEXT("matches"));
	TestEqual(TEXT("exactly the fixture component matched"), Matches.Num(), 1);
	if (Matches.Num() != 1 || !Matches[0].IsValid() || Matches[0]->Type != EJson::Object)
	{
		return true;
	}
	const TSharedPtr<FJsonObject> Match = Matches[0]->AsObject();

	const TSharedPtr<FJsonObject>* Props = nullptr;
	TestTrue(TEXT("match carries a properties object"),
		Match->TryGetObjectField(TEXT("properties"), Props) && Props != nullptr);
	if (Props)
	{
		FString LocationValue;
		TestTrue(TEXT("RelativeLocation reported"), (*Props)->TryGetStringField(TEXT("RelativeLocation"), LocationValue));
		TestEqual(TEXT("RelativeLocation value matches the fixture read"),
			LocationValue, ExpectedExport(Comp, TEXT("RelativeLocation")));
		FString MobilityValue;
		TestTrue(TEXT("Mobility reported"), (*Props)->TryGetStringField(TEXT("Mobility"), MobilityValue));
		TestEqual(TEXT("Mobility value matches the fixture read"),
			MobilityValue, ExpectedExport(Comp, TEXT("Mobility")));
	}
	const TArray<TSharedPtr<FJsonValue>> MissingHere = MaterialTestActions::ArrayField(Match, TEXT("missingProperties"));
	TestEqual(TEXT("the unknown property path is reported per match"), MissingHere.Num(), 1);

	// The single-path lookup branch exports properties the same way.
	TSharedPtr<FJsonObject> PathRequest = MakeReadsRequest();
	PathRequest->SetStringField(TEXT("objectPath"), Comp->GetPathName());
	PathRequest->SetArrayField(TEXT("properties"), { MakeShared<FJsonValueString>(TEXT("RelativeLocation")) });
	const TSharedPtr<FJsonObject> PathResponse = MaterialTestActions::RunAction(this, Registry, TEXT("find_object"), PathRequest);
	if (PathResponse)
	{
		TestTrue(TEXT("objectPath lookup succeeds"), MaterialTestActions::SuccessFlag(PathResponse));
		TestTrue(TEXT("objectPath lookup found the object"), PathResponse->GetBoolField(TEXT("found")));
		const TSharedPtr<FJsonObject>* FoundObj = nullptr;
		TestTrue(TEXT("objectPath lookup reports the object"),
			PathResponse->TryGetObjectField(TEXT("object"), FoundObj) && FoundObj != nullptr);
		if (FoundObj)
		{
			const TSharedPtr<FJsonObject>* FoundProps = nullptr;
			TestTrue(TEXT("objectPath match carries properties"),
				(*FoundObj)->TryGetObjectField(TEXT("properties"), FoundProps) && FoundProps != nullptr);
			if (FoundProps)
			{
				FString Value;
				TestTrue(TEXT("objectPath match reports RelativeLocation"),
					(*FoundProps)->TryGetStringField(TEXT("RelativeLocation"), Value));
				TestEqual(TEXT("objectPath value matches the fixture read"),
					Value, ExpectedExport(Comp, TEXT("RelativeLocation")));
			}
		}
	}

	Comp->MarkAsGarbage();
	return true;
}

#endif
