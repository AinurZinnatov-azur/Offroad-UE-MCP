// Shared fixture for the material graph tests (UE.MCP.Material.GraphRead.*,
// UE.MCP.Material.GraphWrite.*, UE.MCP.Material.ReplaceInstances.*).
//
// CreateTestGraphMaterial builds the graph the tests assert against, entirely
// in memory under /Game/__UEMCPTest/ (Global Constraints):
//
//   ScalarParameter "Rough" -> Multiply.A      Constant 0.5 -> Multiply.B
//   Multiply -> Roughness (material output)
//   VectorParameter "Tint" -> BaseColor (material output)
//                          -> Multiply2.A      Multiply2 -> EmissiveColor
//   one unconnected Constant
//
// The diamond at Tint (direct output AND through Multiply2) is what the
// trace-parameter path assertions need; the two Multiply objects carry the
// object names the tests address them by. Every function is inline because
// the header is included by more than one test translation unit that can end
// up in one unity blob (repo rule: no file-local copies across files).

#pragma once

#if WITH_DEV_AUTOMATION_TESTS

#include "Materials/Material.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionMultiply.h"
#include "Materials/MaterialExpressionScalarParameter.h"
#include "Materials/MaterialExpressionVectorParameter.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"
#include "HandlerRegistry.h"
#include "Misc/AutomationTest.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"

namespace MaterialGraphReadFixture
{
	// Builds the graph above in a fresh in-memory package /Game/__UEMCPTest/<Name>.
	// Returns nullptr (after a null test is the caller's job) if any step fails.
	inline UMaterial* CreateTestGraphMaterial(const FString& Name)
	{
		UPackage* Package = CreatePackage(*FString::Printf(TEXT("/Game/__UEMCPTest/%s"), *Name));
		if (!Package)
		{
			return nullptr;
		}

		UMaterial* Material = NewObject<UMaterial>(Package, *Name);
		if (!Material)
		{
			return nullptr;
		}

		UMaterialEditorOnlyData* EditorOnlyData = Material->GetEditorOnlyData();
		if (!EditorOnlyData)
		{
			return nullptr;
		}

		auto AddExpression = [Material](UMaterialExpression* Expression) -> UMaterialExpression*
		{
			if (!Expression)
			{
				return nullptr;
			}
			Material->GetExpressionCollection().AddExpression(Expression);
			return Expression;
		};

		UMaterialExpressionScalarParameter* Rough = Cast<UMaterialExpressionScalarParameter>(AddExpression(
			NewObject<UMaterialExpressionScalarParameter>(Material, TEXT("Rough"))));
		if (Rough)
		{
			Rough->ParameterName = TEXT("Rough");
		}

		UMaterialExpressionConstant* Half = Cast<UMaterialExpressionConstant>(AddExpression(
			NewObject<UMaterialExpressionConstant>(Material, TEXT("HalfConstant"))));
		if (Half)
		{
			Half->R = 0.5f;
		}

		UMaterialExpressionMultiply* Multiply = Cast<UMaterialExpressionMultiply>(AddExpression(
			NewObject<UMaterialExpressionMultiply>(Material, TEXT("Multiply"))));

		UMaterialExpressionVectorParameter* Tint = Cast<UMaterialExpressionVectorParameter>(AddExpression(
			NewObject<UMaterialExpressionVectorParameter>(Material, TEXT("Tint"))));
		if (Tint)
		{
			Tint->ParameterName = TEXT("Tint");
		}

		UMaterialExpressionMultiply* Multiply2 = Cast<UMaterialExpressionMultiply>(AddExpression(
			NewObject<UMaterialExpressionMultiply>(Material, TEXT("Multiply2"))));

		// Deliberately unconnected: orphan detection and miss errors need a node
		// that participates in no connection row.
		(void) AddExpression(NewObject<UMaterialExpressionConstant>(Material, TEXT("SpareConstant")));

		if (!Rough || !Half || !Multiply || !Tint || !Multiply2)
		{
			return nullptr;
		}

		// Input order on Multiply is declaration order: index 0 is A, index 1 is B
		// (UMaterialExpression::GetInput walks the reflected FExpressionInput
		// properties cached at construction).
		Multiply->GetInput(0)->Connect(0, Rough);
		Multiply->GetInput(1)->Connect(0, Half);
		EditorOnlyData->Roughness.Connect(0, Multiply);

		EditorOnlyData->BaseColor.Connect(0, Tint);
		Multiply2->GetInput(0)->Connect(0, Tint);
		EditorOnlyData->EmissiveColor.Connect(0, Multiply2);

		return Material;
	}

	// Same cleanup contract as MaterialUseConstantTests: mark the package
	// garbage with its dirty flag cleared so the next GC unloads it without a
	// save prompt - nothing under /Game/__UEMCPTest/ is ever written to disk.
	inline void CleanupTestGraphMaterial(UMaterial* Material)
	{
		if (!Material)
		{
			return;
		}
		UPackage* Package = Material->GetPackage();
		if (!Package || Package->HasAnyFlags(RF_ClassDefaultObject))
		{
			return;
		}
		Package->SetDirtyFlag(false);
		Package->MarkAsGarbage();
	}
}

// Dispatch/response helpers shared by the material graph test files. They
// lived as file-local copies in each test TU until the unity-collision audit
// caught the pair of definitions; like the fixture above they are inline in
// a named namespace inside a #pragma once header, so a unity blob sees one
// definition no matter how many members include it.
namespace MaterialTestActions
{
	// Runs one bridge method against the registry and returns the response
	// object, or null (with a recorded failure) when the handler is missing -
	// which is exactly the state before implementation, so a red run reads
	// as clean assertion failures rather than null derefs.
	inline TSharedPtr<FJsonObject> RunAction(FAutomationTestBase* Test, FMCPHandlerRegistry& Registry,
		const TCHAR* Method, const TSharedPtr<FJsonObject>& Request)
	{
		const TSharedPtr<FJsonValue> Response = Registry.ExecuteHandler(Method, Request);
		Test->TestTrue(FString::Printf(TEXT("%s returns an object"), Method),
			Response.IsValid() && Response->Type == EJson::Object);
		if (Response.IsValid() && Response->Type == EJson::Object)
		{
			return Response->AsObject();
		}
		return nullptr;
	}

	// TryGet accessors: GetBoolField/GetNumberField assert on missing fields,
	// and a failing handler response is exactly the shape these must tolerate.
	inline bool SuccessFlag(const TSharedPtr<FJsonObject>& Response)
	{
		bool bSuccess = false;
		return Response.IsValid() && Response->TryGetBoolField(TEXT("success"), bSuccess) && bSuccess;
	}

	inline int32 NumberField(const TSharedPtr<FJsonObject>& Response, const TCHAR* Field)
	{
		double Value = -1;
		return (Response.IsValid() && Response->TryGetNumberField(Field, Value)) ? static_cast<int32>(Value) : -1;
	}

	inline TArray<TSharedPtr<FJsonValue>> ArrayField(const TSharedPtr<FJsonObject>& Response, const TCHAR* Field)
	{
		if (!Response.IsValid())
		{
			return {};
		}
		const TArray<TSharedPtr<FJsonValue>>* Arr = nullptr;
		return Response->TryGetArrayField(Field, Arr) && Arr ? *Arr : TArray<TSharedPtr<FJsonValue>>();
	}
}

#endif
