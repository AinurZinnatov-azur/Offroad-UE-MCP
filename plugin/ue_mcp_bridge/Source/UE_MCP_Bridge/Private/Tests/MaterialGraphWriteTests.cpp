// Coverage for the material graph write actions (plan 2026-12-09 phase 3,
// task 2):
//
//   move_material_expression    - batch absolute/relative moves
//   rename_material_expression  - node caption (Desc), object name intact
//   auto_layout_material        - built-in engine layouter
//
// All three run against the shared in-memory fixture (MaterialTestFixture.h)
// through the same registry the bridge dispatches to, so a pass here is a
// pass at the dispatch boundary. The fixture starts every expression at
// (0, 0) because CreateTestGraphMaterial never sets editor positions: that is
// what lets the absolute/relative/layout assertions prove movement from a
// known state. Nothing is saved to disk (Global Constraints); cleanup marks
// the fixture package garbage with its dirty flag cleared. The engine layout
// only arranges expressions reachable from material property inputs, so the
// unconnected SpareConstant is the right sentinel for "positions untouched".

#if WITH_DEV_AUTOMATION_TESTS

#include "MaterialTestFixture.h"
#include "HandlerRegistry.h"
#include "Handlers/MaterialHandlers.h"
#include "Misc/AutomationTest.h"
#include "Materials/Material.h"
#include "Materials/MaterialFunction.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"

namespace
{
	// The dispatch/response helpers live in MaterialTestFixture.h
	// (MaterialTestActions): this file and MaterialGraphReadTests.cpp used to
	// carry identical file-local copies, which the unity-collision audit
	// rejects. Bring them in so the call sites stay unqualified.
	using MaterialTestActions::RunAction;
	using MaterialTestActions::SuccessFlag;
	using MaterialTestActions::NumberField;
	using MaterialTestActions::ArrayField;

	// The fixture expression whose UObject name is exactly Name. Object-name
	// addressing is what the write actions document, so the object checks go
	// through the same spelling rather than FindExpressionByName's fallbacks.
	UMaterialExpression* FindByObjectName(UMaterial* Material, const TCHAR* Name)
	{
		for (UMaterialExpression* Expression : Material->GetExpressions())
		{
			if (Expression && Expression->GetName().Equals(Name))
			{
				return Expression;
			}
		}
		return nullptr;
	}

	// True when Rows carries {name, x, y} matching exactly; records a precise
	// failure otherwise, so a red run says which row is wrong.
	bool MovedRowHas(FAutomationTestBase* Test, const TArray<TSharedPtr<FJsonValue>>& Rows,
		const TCHAR* Name, int32 X, int32 Y)
	{
		for (const TSharedPtr<FJsonValue>& Value : Rows)
		{
			const TSharedPtr<FJsonObject>* Row = nullptr;
			if (!Value.IsValid() || !Value->TryGetObject(Row) || !Row->IsValid())
			{
				continue;
			}
			FString RowName;
			double RowX = 0, RowY = 0;
			if ((*Row)->TryGetStringField(TEXT("name"), RowName) && RowName.Equals(Name) &&
				(*Row)->TryGetNumberField(TEXT("x"), RowX) && (*Row)->TryGetNumberField(TEXT("y"), RowY))
			{
				return static_cast<int32>(RowX) == X && static_cast<int32>(RowY) == Y;
			}
		}
		Test->AddError(FString::Printf(TEXT("moved row '%s' (%d, %d) is missing or wrong"), Name, X, Y));
		return false;
	}

	// The object itself sits at (X, Y) - the "state read back from the object"
	// half of each move assertion.
	void ObjectAt(FAutomationTestBase* Test, UMaterialExpression* Expression, int32 X, int32 Y, const TCHAR* Label)
	{
		Test->TestNotNull(Label, Expression);
		if (!Expression)
		{
			return;
		}
		Test->TestEqual(FString::Printf(TEXT("%s X"), Label), Expression->MaterialExpressionEditorX, X);
		Test->TestEqual(FString::Printf(TEXT("%s Y"), Label), Expression->MaterialExpressionEditorY, Y);
	}

	// One {name, x, y} entry for the move request.
	TSharedPtr<FJsonValue> MoveEntry(const TCHAR* Name, int32 X, int32 Y)
	{
		TSharedPtr<FJsonObject> Entry = MakeShared<FJsonObject>();
		Entry->SetStringField(TEXT("name"), Name);
		Entry->SetNumberField(TEXT("x"), X);
		Entry->SetNumberField(TEXT("y"), Y);
		return MakeShared<FJsonValueObject>(Entry);
	}
}

// ---------------------------------------------------------------------------
// UE.MCP.Material.GraphWrite.Move
// ---------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMaterialGraphWriteMoveTest,
	"UE.MCP.Material.GraphWrite.Move",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialGraphWriteMoveTest::RunTest(const FString& Parameters)
{
	UMaterial* Material = MaterialGraphReadFixture::CreateTestGraphMaterial(TEXT("M_GraphWriteMove"));
	TestNotNull(TEXT("fixture material created"), Material);
	if (!Material)
	{
		return true;
	}

	FMCPHandlerRegistry Registry;
	FMaterialHandlers::RegisterHandlers(Registry);

	// Absolute: two expressions land exactly where the request says, both in
	// the response and on the objects.
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("assetPath"), Material->GetPathName());
		Request->SetArrayField(TEXT("expressions"),
			{ MoveEntry(TEXT("Multiply"), -300, 120), MoveEntry(TEXT("Rough"), -600, 100) });

		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("move_material_expression"), Request);
		if (Result)
		{
			TestTrue(TEXT("absolute move succeeds"), SuccessFlag(Result));
			TestEqual(TEXT("absolute move count"), NumberField(Result, TEXT("movedCount")), 2);
			const TArray<TSharedPtr<FJsonValue>> Moved = ArrayField(Result, TEXT("moved"));
			TestEqual(TEXT("absolute moved rows"), Moved.Num(), 2);
			MovedRowHas(this, Moved, TEXT("Multiply"), -300, 120);
			MovedRowHas(this, Moved, TEXT("Rough"), -600, 100);
			ObjectAt(this, FindByObjectName(Material, TEXT("Multiply")), -300, 120, TEXT("absolute Multiply object"));
			ObjectAt(this, FindByObjectName(Material, TEXT("Rough")), -600, 100, TEXT("absolute Rough object"));
		}
	}

	// Relative: a delta added on top of the position the previous move set.
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("assetPath"), Material->GetPathName());
		Request->SetArrayField(TEXT("expressions"), { MoveEntry(TEXT("Multiply"), 40, -25) });
		Request->SetBoolField(TEXT("relative"), true);

		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("move_material_expression"), Request);
		if (Result)
		{
			TestTrue(TEXT("relative move succeeds"), SuccessFlag(Result));
			MovedRowHas(this, ArrayField(Result, TEXT("moved")), TEXT("Multiply"), -260, 95);
			ObjectAt(this, FindByObjectName(Material, TEXT("Multiply")), -260, 95, TEXT("relative Multiply object"));
		}
	}

	// Miss: one unknown name fails the whole batch and every earlier position
	// survives untouched (Review Focus: no partial application).
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("assetPath"), Material->GetPathName());
		Request->SetArrayField(TEXT("expressions"),
			{ MoveEntry(TEXT("NoSuchExpression"), 1, 1), MoveEntry(TEXT("Multiply"), 9999, 9999) });

		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("move_material_expression"), Request);
		if (Result)
		{
			TestFalse(TEXT("miss fails the batch"), SuccessFlag(Result));
			FString Error;
			TestTrue(TEXT("error text present"), Result->TryGetStringField(TEXT("error"), Error));
			TestTrue(TEXT("error names the miss"), Error.Contains(TEXT("NoSuchExpression")));
			TestTrue(TEXT("error lists available expressions"), Error.Contains(TEXT("Rough")));
		}
		ObjectAt(this, FindByObjectName(Material, TEXT("Multiply")), -260, 95, TEXT("miss keeps Multiply"));
		ObjectAt(this, FindByObjectName(Material, TEXT("Rough")), -600, 100, TEXT("miss keeps Rough"));
	}

	MaterialGraphReadFixture::CleanupTestGraphMaterial(Material);
	return true;
}

// ---------------------------------------------------------------------------
// UE.MCP.Material.GraphWrite.Rename
// ---------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMaterialGraphWriteRenameTest,
	"UE.MCP.Material.GraphWrite.Rename",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialGraphWriteRenameTest::RunTest(const FString& Parameters)
{
	UMaterial* Material = MaterialGraphReadFixture::CreateTestGraphMaterial(TEXT("M_GraphWriteRename"));
	TestNotNull(TEXT("fixture material created"), Material);
	if (!Material)
	{
		return true;
	}

	FMCPHandlerRegistry Registry;
	FMaterialHandlers::RegisterHandlers(Registry);

	// Rename sets the node caption (Desc); the object name must survive so
	// every existing address keeps resolving.
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("assetPath"), Material->GetPathName());
		Request->SetStringField(TEXT("expressionName"), TEXT("Multiply"));
		Request->SetStringField(TEXT("desc"), TEXT("Roughness multiplier"));

		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("rename_material_expression"), Request);
		if (Result)
		{
			TestTrue(TEXT("rename succeeds"), SuccessFlag(Result));
			FString RespName, RespDesc;
			TestTrue(TEXT("response carries name"), Result->TryGetStringField(TEXT("name"), RespName));
			TestTrue(TEXT("response carries desc"), Result->TryGetStringField(TEXT("desc"), RespDesc));
			TestTrue(TEXT("response name is the object name"), RespName.Equals(TEXT("Multiply")));
			TestTrue(TEXT("response desc is the new caption"), RespDesc.Equals(TEXT("Roughness multiplier")));
		}

		UMaterialExpression* Multiply = FindByObjectName(Material, TEXT("Multiply"));
		TestNotNull(TEXT("Multiply object survives rename"), Multiply);
		if (Multiply)
		{
			TestEqual(TEXT("object name unchanged"), Multiply->GetName(), FString(TEXT("Multiply")));
			TestEqual(TEXT("object Desc updated"), Multiply->Desc, FString(TEXT("Roughness multiplier")));
		}
	}

	// Miss: an unknown name fails, and no existing caption changes.
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("assetPath"), Material->GetPathName());
		Request->SetStringField(TEXT("expressionName"), TEXT("NoSuchExpression"));
		Request->SetStringField(TEXT("desc"), TEXT("should not land"));

		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("rename_material_expression"), Request);
		if (Result)
		{
			TestFalse(TEXT("unknown expression fails"), SuccessFlag(Result));
			FString Error;
			TestTrue(TEXT("error text present"), Result->TryGetStringField(TEXT("error"), Error));
			TestTrue(TEXT("error lists available expressions"), Error.Contains(TEXT("Rough")));
		}

		UMaterialExpression* Tint = FindByObjectName(Material, TEXT("Tint"));
		TestNotNull(TEXT("Tint object present"), Tint);
		if (Tint)
		{
			TestEqual(TEXT("untouched expression keeps its caption"), Tint->Desc, FString());
		}
	}

	MaterialGraphReadFixture::CleanupTestGraphMaterial(Material);
	return true;
}

// ---------------------------------------------------------------------------
// UE.MCP.Material.GraphWrite.AutoLayout
// ---------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMaterialGraphWriteAutoLayoutTest,
	"UE.MCP.Material.GraphWrite.AutoLayout",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialGraphWriteAutoLayoutTest::RunTest(const FString& Parameters)
{
	FMCPHandlerRegistry Registry;
	FMaterialHandlers::RegisterHandlers(Registry);

	// The connected part of the fixture gets rearranged: Multiply starts at
	// (0, 0) and the engine layout places reachable expressions at negative X,
	// so "at least one expression moved" reads as a position change here.
	{
		UMaterial* Material = MaterialGraphReadFixture::CreateTestGraphMaterial(TEXT("M_GraphWriteLayout"));
		TestNotNull(TEXT("fixture material created"), Material);
		if (!Material)
		{
			return true;
		}

		UMaterialExpression* Multiply = FindByObjectName(Material, TEXT("Multiply"));
		TestNotNull(TEXT("Multiply present before layout"), Multiply);
		if (Multiply)
		{
			ObjectAt(this, Multiply, 0, 0, TEXT("fixture starts Multiply"));
		}

		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("assetPath"), Material->GetPathName());
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("auto_layout_material"), Request);
		if (Result)
		{
			TestTrue(TEXT("auto layout succeeds"), SuccessFlag(Result));
			TestEqual(TEXT("layout reports the expression count"), NumberField(Result, TEXT("expressionCount")), 6);
		}

		if (Multiply)
		{
			TestTrue(TEXT("layout moved Multiply"),
				Multiply->MaterialExpressionEditorX != 0 || Multiply->MaterialExpressionEditorY != 0);
		}

		MaterialGraphReadFixture::CleanupTestGraphMaterial(Material);
	}

	// A material function dispatches to the function layouter and reports its
	// own expression count.
	{
		UPackage* Package = CreatePackage(TEXT("/Game/__UEMCPTest/M_GraphWriteLayoutFn"));
		UMaterialFunction* Function = NewObject<UMaterialFunction>(Package, TEXT("MF_GraphWriteLayoutFn"));
		TestNotNull(TEXT("fixture function created"), Function);
		if (Function)
		{
			UMaterialExpressionConstant* Constant =
				NewObject<UMaterialExpressionConstant>(Function, TEXT("FnConstant"));
			Function->GetExpressionCollection().AddExpression(Constant);

			TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
			Request->SetStringField(TEXT("assetPath"), Function->GetPathName());
			const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("auto_layout_material"), Request);
			if (Result)
			{
				TestTrue(TEXT("function auto layout succeeds"), SuccessFlag(Result));
				TestEqual(TEXT("function expression count"),
					NumberField(Result, TEXT("expressionCount")), 1);
			}

			UPackage* FnPackage = Function->GetPackage();
			if (FnPackage)
			{
				FnPackage->SetDirtyFlag(false);
				FnPackage->MarkAsGarbage();
			}
		}
	}

	// Miss: neither a material nor a function at the path.
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("assetPath"), TEXT("/Game/__UEMCPTest/M_NoSuchMaterial_XYZ"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("auto_layout_material"), Request);
		if (Result)
		{
			TestFalse(TEXT("missing asset fails"), SuccessFlag(Result));
		}
	}

	return true;
}

#endif
