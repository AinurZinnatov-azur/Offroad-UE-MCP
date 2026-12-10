// Coverage for connect_to_material_property clearing UseConstant on the
// material output it wires.
//
// A material output that was never wired in the material editor keeps
// UseConstant=1 on its FMaterialInput, and the shader compiler then emits the
// constant instead of the connected expression
// (FVectorMaterialInput::CompileWithDefault checks UseConstant first). The
// handler clears the flag after connecting, the way
// UMaterialGraphNode_Root::UpdateInputUseConstant does when the editor links
// a root pin.
//
// The material exists only in memory under /Game/__UEMCPTest/: nothing is
// written to disk or saved, and cleanup marks the
// package garbage with its dirty flag cleared instead of calling
// ObjectTools::ForceDeleteObjects, which crashes the editor on unsaved assets.

#if WITH_DEV_AUTOMATION_TESTS

#include "HandlerRegistry.h"
#include "Handlers/MaterialHandlers.h"
#include "Misc/AutomationTest.h"
#include "Materials/Material.h"
#include "Materials/MaterialExpressionConstant3Vector.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"

namespace
{
	// Marks the test material's package garbage with the dirty flag cleared so
	// the next GC unloads it without a save prompt.
	void MarkTestMaterialPackageGarbage(UMaterial* Material)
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

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMaterialConnectToPropertyClearsUseConstantTest,
	"UE.MCP.Material.ConnectToProperty.ClearsUseConstant",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialConnectToPropertyClearsUseConstantTest::RunTest(const FString& Parameters)
{
	UPackage* Package = CreatePackage(TEXT("/Game/__UEMCPTest/M_UseConstant"));
	TestNotNull(TEXT("test package created"), Package);
	if (!Package)
	{
		return true;
	}

	UMaterial* Material = NewObject<UMaterial>(Package, TEXT("M_UseConstant"));
	TestNotNull(TEXT("test material created"), Material);
	if (!Material)
	{
		return true;
	}

	UMaterialEditorOnlyData* EOD = Material->GetEditorOnlyData();
	TestNotNull(TEXT("test material has editor-only data"), EOD);
	if (!EOD)
	{
		MarkTestMaterialPackageGarbage(Material);
		return true;
	}

	// An expression in the collection plus a UseConstant=1 output: the state a
	// material that was never wired through the editor comes in with.
	UMaterialExpressionConstant3Vector* Expr =
		NewObject<UMaterialExpressionConstant3Vector>(Material, TEXT("UEMCP_WPO_Constant"));
	TestNotNull(TEXT("test expression created"), Expr);
	if (!Expr)
	{
		MarkTestMaterialPackageGarbage(Material);
		return true;
	}
	Material->GetExpressionCollection().AddExpression(Expr);
	EOD->WorldPositionOffset.UseConstant = 1;

	FMCPHandlerRegistry Registry;
	FMaterialHandlers::RegisterHandlers(Registry);

	const FString MaterialPath = Material->GetPathName();

	TSharedPtr<FJsonObject> StatsRequest = MakeShared<FJsonObject>();
	StatsRequest->SetStringField(TEXT("assetPath"), MaterialPath);
	const TSharedPtr<FJsonValue> StatsResponse =
		Registry.ExecuteHandler(TEXT("get_material_shader_stats"), StatsRequest);
	if (TestTrue(TEXT("shader stats return an object"), StatsResponse.IsValid() && StatsResponse->Type == EJson::Object))
	{
		const TSharedPtr<FJsonObject> Stats = StatsResponse->AsObject();
		TestTrue(TEXT("vertex shader instruction count is present"), Stats->HasTypedField<EJson::Number>(TEXT("vertexShaderInstructions")));
		TestTrue(TEXT("pixel shader instruction count is present"), Stats->HasTypedField<EJson::Number>(TEXT("pixelShaderInstructions")));
	}

	auto RunConnect = [this, &Registry, &MaterialPath]() -> TSharedPtr<FJsonObject>
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("materialPath"), MaterialPath);
		Request->SetStringField(TEXT("expressionName"), TEXT("UEMCP_WPO_Constant"));
		Request->SetStringField(TEXT("property"), TEXT("WorldPositionOffset"));
		const TSharedPtr<FJsonValue> Response =
			Registry.ExecuteHandler(TEXT("connect_to_material_property"), Request);
		TestTrue(TEXT("connect returns an object"), Response.IsValid() && Response->Type == EJson::Object);
		if (Response.IsValid() && Response->Type == EJson::Object)
		{
			return Response->AsObject();
		}
		return nullptr;
	};

	// True when the response carries the given boolean flag as true.
	// GetBoolField would assert on a missing field, so go through TryGetBoolField.
	auto HasFlag = [](const TSharedPtr<FJsonObject>& Obj, const TCHAR* Field)
	{
		bool bValue = false;
		return Obj->TryGetBoolField(Field, bValue) && bValue;
	};

	// Round 1: the first connect wires the expression and clears the flag.
	{
		const TSharedPtr<FJsonObject> Result = RunConnect();
		TestTrue(TEXT("round 1 connect response"), Result.IsValid());
		if (Result.IsValid())
		{
			TestTrue(TEXT("round 1 connect succeeds"), Result->GetBoolField(TEXT("success")));
		}
		TestTrue(TEXT("round 1 wires the WPO input to the expression"), EOD->WorldPositionOffset.Expression == Expr);
		TestEqual(TEXT("round 1 connect clears UseConstant"), static_cast<int32>(EOD->WorldPositionOffset.UseConstant), 0);
	}

	// Round 2: disconnect, re-arm UseConstant, reconnect. The compile link must
	// survive a disconnect/reconnect cycle (Review Focus).
	TSharedPtr<FJsonObject> DisconnectRequest = MakeShared<FJsonObject>();
	DisconnectRequest->SetStringField(TEXT("materialPath"), MaterialPath);
	DisconnectRequest->SetStringField(TEXT("property"), TEXT("WorldPositionOffset"));
	const TSharedPtr<FJsonValue> DisconnectResponse =
		Registry.ExecuteHandler(TEXT("disconnect_material_property"), DisconnectRequest);
	TestTrue(TEXT("disconnect returns an object"), DisconnectResponse.IsValid() && DisconnectResponse->Type == EJson::Object);
	if (DisconnectResponse.IsValid() && DisconnectResponse->Type == EJson::Object)
	{
		TestTrue(TEXT("disconnect succeeds"), DisconnectResponse->AsObject()->GetBoolField(TEXT("success")));
	}
	TestNull(TEXT("disconnect clears the WPO expression"), EOD->WorldPositionOffset.Expression);

	EOD->WorldPositionOffset.UseConstant = 1;

	{
		const TSharedPtr<FJsonObject> Result = RunConnect();
		TestTrue(TEXT("round 2 connect response"), Result.IsValid());
		if (Result.IsValid())
		{
			TestTrue(TEXT("round 2 connect succeeds"), Result->GetBoolField(TEXT("success")));
		}
		TestTrue(TEXT("round 2 re-wires the WPO input to the expression"), EOD->WorldPositionOffset.Expression == Expr);
		TestEqual(TEXT("round 2 reconnect clears UseConstant"), static_cast<int32>(EOD->WorldPositionOffset.UseConstant), 0);
	}

	// Round 3: the output is still wired to the expression but carries a stale
	// UseConstant=1, the state an older connect left behind. Reconnecting must
	// repair it through the normal update path instead of answering "existed".
	EOD->WorldPositionOffset.UseConstant = 1;

	{
		const TSharedPtr<FJsonObject> Result = RunConnect();
		TestTrue(TEXT("round 3 reconnect response"), Result.IsValid());
		if (Result.IsValid())
		{
			TestTrue(TEXT("round 3 reconnect succeeds"), Result->GetBoolField(TEXT("success")));
			TestFalse(TEXT("round 3 stale repair is not marked existed"), HasFlag(Result, TEXT("existed")));
			TestTrue(TEXT("round 3 stale repair is marked updated"), HasFlag(Result, TEXT("updated")));
		}
		TestTrue(TEXT("round 3 keeps the WPO input wired to the expression"), EOD->WorldPositionOffset.Expression == Expr);
		TestEqual(TEXT("round 3 stale reconnect clears UseConstant"), static_cast<int32>(EOD->WorldPositionOffset.UseConstant), 0);
	}

	// Round 4: the same call again with a clean flag answers "existed".
	{
		const TSharedPtr<FJsonObject> Result = RunConnect();
		TestTrue(TEXT("round 4 reconnect response"), Result.IsValid());
		if (Result.IsValid())
		{
			TestTrue(TEXT("round 4 reconnect succeeds"), Result->GetBoolField(TEXT("success")));
			TestTrue(TEXT("round 4 clean reconnect is marked existed"), HasFlag(Result, TEXT("existed")));
		}
		TestEqual(TEXT("round 4 clean reconnect keeps UseConstant cleared"), static_cast<int32>(EOD->WorldPositionOffset.UseConstant), 0);
	}

	MarkTestMaterialPackageGarbage(Material);
	return true;
}

#endif
