// Coverage for the read-only blueprint inspection actions
// (plan 2026-12-09 phase 3, task 4):
//
//   search_blueprint_nodes   - case-insensitive substring search across every
//                              graph: node title, node class name, called
//                              function name, input pin defaults
//   find_variable_references - read/write/other audit of one variable
//
// Both run against the in-memory fixture (BlueprintTestFixture.h): an Actor
// Blueprint whose Health variable, Get/Set nodes and PrintString call are
// placed through the shipped add_variable / add_node handlers (plan fixture
// section). The PrintString call keeps the engine's "Hello" InString default,
// which is what the pin-default search assertion matches on. The tests write
// no files themselves; the two authoring handlers persist the fixture package
// the same way the live smoke tier does.

#if WITH_DEV_AUTOMATION_TESTS

#include "BlueprintTestFixture.h"
#include "HandlerRegistry.h"
#include "Handlers/BlueprintHandlers.h"
#include "Misc/AutomationTest.h"
#include "Engine/Blueprint.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"

using MaterialTestActions::RunAction;
using MaterialTestActions::SuccessFlag;
using MaterialTestActions::NumberField;
using MaterialTestActions::ArrayField;

namespace
{
	// Request carrying the Blueprint path under the given key. File-local and
	// uniquely named: the material test files own GraphRequest and a second
	// definition would merge into one unity blob.
	TSharedPtr<FJsonObject> BPPathRequest(const TCHAR* PathField, const FString& BPPath)
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(PathField, BPPath);
		return Request;
	}

	// summary.{read|write|other} as int32; -1 when the field is missing so a
	// red run reports the missing summary rather than a null deref.
	int32 BPSummaryField(const TSharedPtr<FJsonObject>& Response, const TCHAR* Field)
	{
		const TSharedPtr<FJsonObject>* Summary = nullptr;
		double Value = -1;
		return (Response.IsValid() && Response->TryGetObjectField(TEXT("summary"), Summary) && Summary->IsValid()
			&& (*Summary)->TryGetNumberField(Field, Value))
			? static_cast<int32>(Value)
			: -1;
	}

	// string field of a result object; empty when absent
	FString BPStringField(const TSharedPtr<FJsonObject>& Obj, const TCHAR* Field)
	{
		FString Value;
		return Obj.IsValid() && Obj->TryGetStringField(Field, Value) ? Value : FString();
	}
}

// ---------------------------------------------------------------------------
// UE.MCP.Blueprint.Search.Nodes
// ---------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FBlueprintSearchNodesTest,
	"UE.MCP.Blueprint.Search.Nodes",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FBlueprintSearchNodesTest::RunTest(const FString& Parameters)
{
	UBlueprint* Blueprint = BlueprintSearchFixture::CreateTestBlueprint(TEXT("BP_SearchNodes"));
	TestNotNull(TEXT("fixture blueprint created"), Blueprint);
	if (!Blueprint)
	{
		return true;
	}

	FMCPHandlerRegistry Registry;
	FBlueprintHandlers::RegisterHandlers(Registry);
	const FString BPPath = Blueprint->GetPathName();

	// Fixture content via the shipped handlers: float variable Health, one
	// Get and one Set in EventGraph, and a PrintString call bound explicitly
	// to KismetSystemLibrary with its engine-default "Hello" InString.
	{
		TSharedPtr<FJsonObject> Request = BPPathRequest(TEXT("path"), BPPath);
		Request->SetStringField(TEXT("name"), TEXT("Health"));
		Request->SetStringField(TEXT("type"), TEXT("float"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("add_variable"), Request);
		TestTrue(TEXT("fixture add_variable succeeds"), Result.IsValid() && SuccessFlag(Result));
	}

	auto PlaceNode = [&](const TCHAR* NodeClass, TSharedPtr<FJsonObject> NodeParams) -> bool
	{
		TSharedPtr<FJsonObject> Request = BPPathRequest(TEXT("path"), BPPath);
		Request->SetStringField(TEXT("graphName"), TEXT("EventGraph"));
		Request->SetStringField(TEXT("nodeClass"), NodeClass);
		Request->SetObjectField(TEXT("nodeParams"), NodeParams);
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("add_node"), Request);
		return Result.IsValid() && SuccessFlag(Result);
	};

	{
		TSharedPtr<FJsonObject> NodeParams = MakeShared<FJsonObject>();
		NodeParams->SetStringField(TEXT("variableName"), TEXT("Health"));
		TestTrue(TEXT("fixture GetVar placed"), PlaceNode(TEXT("GetVar"), NodeParams));
	}
	{
		TSharedPtr<FJsonObject> NodeParams = MakeShared<FJsonObject>();
		NodeParams->SetStringField(TEXT("variableName"), TEXT("Health"));
		TestTrue(TEXT("fixture SetVar placed"), PlaceNode(TEXT("SetVar"), NodeParams));
	}
	{
		TSharedPtr<FJsonObject> NodeParams = MakeShared<FJsonObject>();
		NodeParams->SetStringField(TEXT("functionName"), TEXT("PrintString"));
		NodeParams->SetStringField(TEXT("className"), TEXT("/Script/Engine.KismetSystemLibrary"));
		TestTrue(TEXT("fixture PrintString placed"), PlaceNode(TEXT("CallFunction"), NodeParams));
	}

	// "print" matches the PrintString node by title; the row carries every
	// documented field, and the graph is classified as the event graph.
	{
		TSharedPtr<FJsonObject> Request = BPPathRequest(TEXT("blueprintPath"), BPPath);
		Request->SetStringField(TEXT("query"), TEXT("print"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("search_blueprint_nodes"), Request);
		if (Result)
		{
			TestTrue(TEXT("search 'print' succeeds"), SuccessFlag(Result));
			const TArray<TSharedPtr<FJsonValue>> Nodes = ArrayField(Result, TEXT("nodes"));
			TestEqual(TEXT("'print' totalMatched"), NumberField(Result, TEXT("totalMatched")), 1);
			TestEqual(TEXT("'print' page count"), Nodes.Num(), 1);
			if (Nodes.Num() == 1)
			{
				const TSharedPtr<FJsonObject>* Node = nullptr;
				if (Nodes[0]->TryGetObject(Node) && Node->IsValid())
				{
					const FString Title = BPStringField(*Node, TEXT("title"));
					TestTrue(TEXT("'print' row title"), Title.Contains(TEXT("Print")));
					TestEqual(TEXT("'print' row class"),
						BPStringField(*Node, TEXT("class")), FString(TEXT("K2Node_CallFunction")));
					TestEqual(TEXT("'print' row graph"),
						BPStringField(*Node, TEXT("graph")), FString(TEXT("EventGraph")));
					TestEqual(TEXT("'print' row graphType"),
						BPStringField(*Node, TEXT("graphType")), FString(TEXT("event")));
					const FString MatchedOn = BPStringField(*Node, TEXT("matchedOn"));
					TestTrue(TEXT("'print' matchedOn cites title or function"),
						MatchedOn.Contains(TEXT("title")) || MatchedOn.Contains(TEXT("function")));
					TestFalse(TEXT("'print' nodeId non-empty"), BPStringField(*Node, TEXT("nodeId")).IsEmpty());
				}
				else
				{
					AddError(TEXT("'print' node row is not an object"));
				}
			}
		}
	}

	// "hello" finds the same node through its InString pin default - the
	// binding surface (timer/delegate targets) a title-only search misses.
	{
		TSharedPtr<FJsonObject> Request = BPPathRequest(TEXT("blueprintPath"), BPPath);
		Request->SetStringField(TEXT("query"), TEXT("hello"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("search_blueprint_nodes"), Request);
		if (Result)
		{
			TestTrue(TEXT("search 'hello' succeeds"), SuccessFlag(Result));
			const TArray<TSharedPtr<FJsonValue>> Nodes = ArrayField(Result, TEXT("nodes"));
			TestEqual(TEXT("'hello' totalMatched"), NumberField(Result, TEXT("totalMatched")), 1);
			if (Nodes.Num() == 1)
			{
				const TSharedPtr<FJsonObject>* Node = nullptr;
				if (Nodes[0]->TryGetObject(Node) && Node->IsValid())
				{
					TestTrue(TEXT("'hello' matchedOn cites the pin"),
						BPStringField(*Node, TEXT("matchedOn")).Contains(TEXT("pin:")));
					TestTrue(TEXT("'hello' row is the PrintString"),
						BPStringField(*Node, TEXT("title")).Contains(TEXT("Print")));
				}
				else
				{
					AddError(TEXT("'hello' node row is not an object"));
				}
			}
		}
	}

	// Pagination: two Variable nodes match "health"; maxResults=1 pages.
	{
		TSharedPtr<FJsonObject> Request = BPPathRequest(TEXT("blueprintPath"), BPPath);
		Request->SetStringField(TEXT("query"), TEXT("health"));
		Request->SetNumberField(TEXT("maxResults"), 1);
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("search_blueprint_nodes"), Request);
		if (Result)
		{
			TestTrue(TEXT("paged 'health' search succeeds"), SuccessFlag(Result));
			TestEqual(TEXT("paged page count"), ArrayField(Result, TEXT("nodes")).Num(), 1);
			TestEqual(TEXT("paged totalMatched"), NumberField(Result, TEXT("totalMatched")), 2);
			bool bHasMore = false;
			TestTrue(TEXT("paged hasMore is true"), Result->TryGetBoolField(TEXT("hasMore"), bHasMore) && bHasMore);
			TestEqual(TEXT("paged nextOffset"), NumberField(Result, TEXT("nextOffset")), 1);
		}
	}

	// offset == totalMatched is the boundary: empty page, hasMore false, no
	// error (Review Focus).
	{
		TSharedPtr<FJsonObject> Request = BPPathRequest(TEXT("blueprintPath"), BPPath);
		Request->SetStringField(TEXT("query"), TEXT("health"));
		Request->SetNumberField(TEXT("offset"), 2);
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("search_blueprint_nodes"), Request);
		if (Result)
		{
			TestTrue(TEXT("boundary 'health' search succeeds"), SuccessFlag(Result));
			TestEqual(TEXT("boundary page count"), ArrayField(Result, TEXT("nodes")).Num(), 0);
			TestEqual(TEXT("boundary totalMatched"), NumberField(Result, TEXT("totalMatched")), 2);
			bool bHasMore = true;
			TestTrue(TEXT("boundary hasMore is false"), Result->TryGetBoolField(TEXT("hasMore"), bHasMore) && !bHasMore);
		}
	}

	// graphName narrows the scan; an unknown graph is a miss.
	{
		TSharedPtr<FJsonObject> Request = BPPathRequest(TEXT("blueprintPath"), BPPath);
		Request->SetStringField(TEXT("query"), TEXT("health"));
		Request->SetStringField(TEXT("graphName"), TEXT("EventGraph"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("search_blueprint_nodes"), Request);
		if (Result)
		{
			TestTrue(TEXT("graph-filtered search succeeds"), SuccessFlag(Result));
			TestEqual(TEXT("graph-filtered totalMatched"), NumberField(Result, TEXT("totalMatched")), 2);
		}
	}
	{
		TSharedPtr<FJsonObject> Request = BPPathRequest(TEXT("blueprintPath"), BPPath);
		Request->SetStringField(TEXT("query"), TEXT("health"));
		Request->SetStringField(TEXT("graphName"), TEXT("NoSuchGraph"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("search_blueprint_nodes"), Request);
		if (Result)
		{
			TestFalse(TEXT("unknown graph fails"), SuccessFlag(Result));
		}
	}

	// Misses: missing query and missing Blueprint both error.
	{
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("search_blueprint_nodes"),
			BPPathRequest(TEXT("blueprintPath"), BPPath));
		if (Result)
		{
			TestFalse(TEXT("missing query fails"), SuccessFlag(Result));
		}
	}
	{
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("search_blueprint_nodes"),
			BPPathRequest(TEXT("blueprintPath"), TEXT("/Game/__UEMCPTest/BP_SearchNodes_DoesNotExist")));
		if (Result)
		{
			TestFalse(TEXT("missing blueprint fails"), SuccessFlag(Result));
		}
	}

	BlueprintSearchFixture::CleanupTestBlueprint(Blueprint);
	return true;
}

// ---------------------------------------------------------------------------
// UE.MCP.Blueprint.Search.VarRefs
// ---------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FBlueprintSearchVarRefsTest,
	"UE.MCP.Blueprint.Search.VarRefs",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FBlueprintSearchVarRefsTest::RunTest(const FString& Parameters)
{
	UBlueprint* Blueprint = BlueprintSearchFixture::CreateTestBlueprint(TEXT("BP_SearchVarRefs"));
	TestNotNull(TEXT("fixture blueprint created"), Blueprint);
	if (!Blueprint)
	{
		return true;
	}

	FMCPHandlerRegistry Registry;
	FBlueprintHandlers::RegisterHandlers(Registry);
	const FString BPPath = Blueprint->GetPathName();

	{
		TSharedPtr<FJsonObject> Request = BPPathRequest(TEXT("path"), BPPath);
		Request->SetStringField(TEXT("name"), TEXT("Health"));
		Request->SetStringField(TEXT("type"), TEXT("float"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("add_variable"), Request);
		TestTrue(TEXT("fixture add_variable succeeds"), Result.IsValid() && SuccessFlag(Result));
	}

	auto PlaceVariableNode = [&](const TCHAR* NodeClass) -> bool
	{
		TSharedPtr<FJsonObject> Request = BPPathRequest(TEXT("path"), BPPath);
		Request->SetStringField(TEXT("graphName"), TEXT("EventGraph"));
		Request->SetStringField(TEXT("nodeClass"), NodeClass);
		TSharedPtr<FJsonObject> NodeParams = MakeShared<FJsonObject>();
		NodeParams->SetStringField(TEXT("variableName"), TEXT("Health"));
		Request->SetObjectField(TEXT("nodeParams"), NodeParams);
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("add_node"), Request);
		return Result.IsValid() && SuccessFlag(Result);
	};
	TestTrue(TEXT("fixture GetVar placed"), PlaceVariableNode(TEXT("GetVar")));
	TestTrue(TEXT("fixture SetVar placed"), PlaceVariableNode(TEXT("SetVar")));

	// One Get and one Set in EventGraph: read 1, write 1 (plan Step 1).
	{
		TSharedPtr<FJsonObject> Request = BPPathRequest(TEXT("blueprintPath"), BPPath);
		Request->SetStringField(TEXT("variableName"), TEXT("Health"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("find_variable_references"), Request);
		if (Result)
		{
			TestTrue(TEXT("find references succeeds"), SuccessFlag(Result));
			const TArray<TSharedPtr<FJsonValue>> References = ArrayField(Result, TEXT("references"));
			TestEqual(TEXT("reference count"), References.Num(), 2);
			TestEqual(TEXT("totalMatched"), NumberField(Result, TEXT("totalMatched")), 2);
			TestEqual(TEXT("summary read"), BPSummaryField(Result, TEXT("read")), 1);
			TestEqual(TEXT("summary write"), BPSummaryField(Result, TEXT("write")), 1);
			TestEqual(TEXT("summary other"), BPSummaryField(Result, TEXT("other")), 0);

			int32 ReadCount = 0;
			int32 WriteCount = 0;
			for (const TSharedPtr<FJsonValue>& Value : References)
			{
				const TSharedPtr<FJsonObject>* Row = nullptr;
				if (!Value.IsValid() || !Value->TryGetObject(Row) || !Row->IsValid())
				{
					AddError(TEXT("reference row is not an object"));
					continue;
				}
				const FString Access = BPStringField(*Row, TEXT("access"));
				if (Access == TEXT("read")) ++ReadCount;
				if (Access == TEXT("write")) ++WriteCount;
				TestTrue(TEXT("row graphType is the event graph"),
					BPStringField(*Row, TEXT("graphType")) == TEXT("event"));
				TestFalse(TEXT("row nodeId non-empty"), BPStringField(*Row, TEXT("nodeId")).IsEmpty());
				TestFalse(TEXT("row graph non-empty"), BPStringField(*Row, TEXT("graph")).IsEmpty());
			}
			TestEqual(TEXT("one read row"), ReadCount, 1);
			TestEqual(TEXT("one write row"), WriteCount, 1);
		}
	}

	// Unknown variable: a miss that names what was searched and lists the
	// available variables (Global Constraints; plan Step 1).
	{
		TSharedPtr<FJsonObject> Request = BPPathRequest(TEXT("blueprintPath"), BPPath);
		Request->SetStringField(TEXT("variableName"), TEXT("NotAVariable"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("find_variable_references"), Request);
		if (Result)
		{
			TestFalse(TEXT("unknown variable fails"), SuccessFlag(Result));
			FString Error;
			TestTrue(TEXT("unknown variable error lists Health"),
				Result->TryGetStringField(TEXT("error"), Error) && Error.Contains(TEXT("Health")));
		}
	}

	BlueprintSearchFixture::CleanupTestBlueprint(Blueprint);
	return true;
}

#endif
