// Coverage for the read-only material graph inspection actions
// (the four actions below):
//
//   get_material_connection_graph       - flat connection rows, paginated
//   get_material_expression_connections - one expression's inputs + consumers
//   get_material_expression_pin_info    - pin names of an expression CLASS
//   trace_material_parameter            - parameter -> "<Property>" paths
//
// All four run against the shared in-memory fixture (MaterialTestFixture.h):
// ScalarParameter "Rough" -> Multiply.{A,B}; Multiply -> Roughness;
// VectorParameter "Tint" -> BaseColor and -> Multiply2 -> EmissiveColor; one
// unconnected Constant. The Tint diamond is what the trace test needs: two
// legitimate paths, no cycle. Nothing is saved to disk;
// the actions under test are read-only, so no transactions either.

#if WITH_DEV_AUTOMATION_TESTS

#include "MaterialTestFixture.h"
#include "HandlerRegistry.h"
#include "Handlers/MaterialHandlers.h"
#include "Misc/AutomationTest.h"
#include "Materials/Material.h"
#include "Materials/MaterialExpressionNamedReroute.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"

namespace
{
	// The dispatch/response helpers live in MaterialTestFixture.h
	// (MaterialTestActions): this file and the GraphWrite tests used to carry
	// identical file-local copies, which the unity-collision audit rejects.
	// Bring them in so the call sites stay unqualified.
	using MaterialTestActions::RunAction;
	using MaterialTestActions::SuccessFlag;
	using MaterialTestActions::NumberField;
	using MaterialTestActions::ArrayField;

	TSharedPtr<FJsonObject> GraphRequest(const UMaterial* Material)
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("assetPath"), Material->GetPathName());
		return Request;
	}

	bool FieldEquals(const TSharedPtr<FJsonObject>& Obj, const TCHAR* Field, const TCHAR* Expected)
	{
		FString Value;
		return Obj.IsValid() && Obj->TryGetStringField(Field, Value) && Value.Equals(Expected);
	}

	// True when Rows carries a row whose to->toInput pair matches. From, when
	// non-empty, must also match: connection-graph rows carry from/to/toInput,
	// consumer rows only to/toInput, and one matcher covers both shapes.
	// Records a precise failure naming the missing row, so a red run says
	// which connection the action dropped.
	bool HasRow(FAutomationTestBase* Test, const TArray<TSharedPtr<FJsonValue>>& Rows,
		const TCHAR* From, const TCHAR* To, const TCHAR* ToInput)
	{
		for (const TSharedPtr<FJsonValue>& Value : Rows)
		{
			const TSharedPtr<FJsonObject>* Row = nullptr;
			if (!Value.IsValid() || !Value->TryGetObject(Row) || !Row->IsValid())
			{
				continue;
			}
			FString FromValue, ToValue, InputValue;
			const bool bMatch = (!FCString::Strlen(From) ||
					((*Row)->TryGetStringField(TEXT("from"), FromValue) && FromValue.Equals(From))) &&
				(*Row)->TryGetStringField(TEXT("to"), ToValue) && ToValue.Equals(To) &&
				(*Row)->TryGetStringField(TEXT("toInput"), InputValue) && InputValue.Equals(ToInput);
			if (bMatch)
			{
				return true;
			}
		}
		Test->AddError(FString::Printf(TEXT("Expected row %s -> %s (%s) is missing"), From, To, ToInput));
		return false;
	}
}

// ---------------------------------------------------------------------------
// UE.MCP.Material.GraphRead.ConnectionGraph
// ---------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMaterialGraphReadConnectionGraphTest,
	"UE.MCP.Material.GraphRead.ConnectionGraph",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialGraphReadConnectionGraphTest::RunTest(const FString& Parameters)
{
	UMaterial* Material = MaterialGraphReadFixture::CreateTestGraphMaterial(TEXT("M_GraphReadConn"));
	TestNotNull(TEXT("fixture material created"), Material);
	if (!Material)
	{
		return true;
	}

	FMCPHandlerRegistry Registry;
	FMaterialHandlers::RegisterHandlers(Registry);

	// Full graph: 6 rows - Rough->Multiply.A, Half->Multiply.B,
	// Multiply-><Roughness>, Tint-><BaseColor>, Tint->Multiply2.A,
	// Multiply2-><EmissiveColor>.
	{
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("get_material_connection_graph"), GraphRequest(Material));
		if (Result)
		{
			TestTrue(TEXT("full graph succeeds"), SuccessFlag(Result));
			const TArray<TSharedPtr<FJsonValue>> Connections = ArrayField(Result, TEXT("connections"));
			TestEqual(TEXT("full graph row count"), Connections.Num(), 6);
			TestEqual(TEXT("full graph totalMatched"), NumberField(Result, TEXT("totalMatched")), 6);
			HasRow(this, Connections, TEXT("Rough"), TEXT("Multiply"), TEXT("A"));
			HasRow(this, Connections, TEXT("HalfConstant"), TEXT("Multiply"), TEXT("B"));
			// A material output row: to is the bracketed property, toInput repeats it.
			HasRow(this, Connections, TEXT("Multiply"), TEXT("<Roughness>"), TEXT("Roughness"));
			HasRow(this, Connections, TEXT("Tint"), TEXT("<BaseColor>"), TEXT("BaseColor"));
			HasRow(this, Connections, TEXT("Tint"), TEXT("Multiply2"), TEXT("A"));
			HasRow(this, Connections, TEXT("Multiply2"), TEXT("<EmissiveColor>"), TEXT("EmissiveColor"));
		}
	}

	// A page of two: hasMore + nextOffset point at the next slice.
	{
		TSharedPtr<FJsonObject> Request = GraphRequest(Material);
		Request->SetNumberField(TEXT("maxResults"), 2);
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("get_material_connection_graph"), Request);
		if (Result)
		{
			TestTrue(TEXT("paged graph succeeds"), SuccessFlag(Result));
			TestEqual(TEXT("paged row count"), ArrayField(Result, TEXT("connections")).Num(), 2);
			TestEqual(TEXT("paged totalMatched"), NumberField(Result, TEXT("totalMatched")), 6);
			bool bHasMore = false;
			TestTrue(TEXT("paged hasMore is true"), Result->TryGetBoolField(TEXT("hasMore"), bHasMore) && bHasMore);
			TestEqual(TEXT("paged nextOffset"), NumberField(Result, TEXT("nextOffset")), 2);
		}
	}

	// offset == totalMatched is the boundary: an empty page, hasMore false, no
	// error (Review Focus).
	{
		TSharedPtr<FJsonObject> Request = GraphRequest(Material);
		Request->SetNumberField(TEXT("offset"), 6);
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("get_material_connection_graph"), Request);
		if (Result)
		{
			TestTrue(TEXT("boundary graph succeeds"), SuccessFlag(Result));
			TestEqual(TEXT("boundary row count"), ArrayField(Result, TEXT("connections")).Num(), 0);
			TestEqual(TEXT("boundary totalMatched"), NumberField(Result, TEXT("totalMatched")), 6);
			bool bHasMore = true;
			TestTrue(TEXT("boundary hasMore is false"), Result->TryGetBoolField(TEXT("hasMore"), bHasMore) && !bHasMore);
		}
	}

	// Miss: the error names what was searched.
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("assetPath"), TEXT("/Game/__UEMCPTest/M_GraphReadConn_DoesNotExist"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("get_material_connection_graph"), Request);
		if (Result)
		{
			TestFalse(TEXT("missing asset fails"), SuccessFlag(Result));
		}
	}

	MaterialGraphReadFixture::CleanupTestGraphMaterial(Material);
	return true;
}

// ---------------------------------------------------------------------------
// UE.MCP.Material.GraphRead.ExpressionConnections
// ---------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMaterialGraphReadExpressionConnectionsTest,
	"UE.MCP.Material.GraphRead.ExpressionConnections",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialGraphReadExpressionConnectionsTest::RunTest(const FString& Parameters)
{
	UMaterial* Material = MaterialGraphReadFixture::CreateTestGraphMaterial(TEXT("M_GraphReadExpr"));
	TestNotNull(TEXT("fixture material created"), Material);
	if (!Material)
	{
		return true;
	}

	FMCPHandlerRegistry Registry;
	FMaterialHandlers::RegisterHandlers(Registry);

	// Multiply: input A fed by Rough, its output feeds the Roughness property.
	{
		TSharedPtr<FJsonObject> Request = GraphRequest(Material);
		Request->SetStringField(TEXT("expressionName"), TEXT("Multiply"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("get_material_expression_connections"), Request);
		if (Result)
		{
			TestTrue(TEXT("expression connections succeeds"), SuccessFlag(Result));

			bool bFoundInputA = false;
			for (const TSharedPtr<FJsonValue>& Value : ArrayField(Result, TEXT("inputs")))
			{
				const TSharedPtr<FJsonObject>* Input = nullptr;
				if (!Value.IsValid() || !Value->TryGetObject(Input) || !Input->IsValid())
				{
					continue;
				}
				if (FieldEquals(*Input, TEXT("name"), TEXT("A")))
				{
					double OutputIndex = -1;
					bFoundInputA = FieldEquals(*Input, TEXT("connectedTo"), TEXT("Rough")) &&
						(*Input)->TryGetNumberField(TEXT("outputIndex"), OutputIndex);
				}
			}
			TestTrue(TEXT("input A is connectedTo Rough with an outputIndex"), bFoundInputA);

			bool bFoundConsumer = false;
			for (const TSharedPtr<FJsonValue>& Value : ArrayField(Result, TEXT("outputs")))
			{
				const TSharedPtr<FJsonObject>* Output = nullptr;
				if (!Value.IsValid() || !Value->TryGetObject(Output) || !Output->IsValid())
				{
					continue;
				}
				const TArray<TSharedPtr<FJsonValue>>* Consumers = nullptr;
				if ((*Output)->TryGetArrayField(TEXT("consumers"), Consumers) && Consumers &&
					HasRow(this, *Consumers, TEXT(""), TEXT("<Roughness>"), TEXT("Roughness")))
				{
					bFoundConsumer = true;
				}
			}
			TestTrue(TEXT("some output consumes into <Roughness>"), bFoundConsumer);
		}
	}

	// The unconnected SpareConstant reports empty consumers on every output.
	{
		TSharedPtr<FJsonObject> Request = GraphRequest(Material);
		Request->SetStringField(TEXT("expressionName"), TEXT("SpareConstant"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("get_material_expression_connections"), Request);
		if (Result)
		{
			TestTrue(TEXT("orphan connections succeeds"), SuccessFlag(Result));
			for (const TSharedPtr<FJsonValue>& Value : ArrayField(Result, TEXT("outputs")))
			{
				const TSharedPtr<FJsonObject>* Output = nullptr;
				if (Value.IsValid() && Value->TryGetObject(Output) && Output->IsValid())
				{
					const TArray<TSharedPtr<FJsonValue>>* Consumers = nullptr;
					TestTrue(TEXT("orphan has empty consumers"),
						(*Output)->TryGetArrayField(TEXT("consumers"), Consumers) && Consumers && Consumers->Num() == 0);
				}
			}
		}
	}

	// Miss: the error lists the names that DO exist (up to 20, fork rule).
	{
		TSharedPtr<FJsonObject> Request = GraphRequest(Material);
		Request->SetStringField(TEXT("expressionName"), TEXT("NoSuchExpression"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("get_material_expression_connections"), Request);
		if (Result)
		{
			TestFalse(TEXT("unknown expression fails"), SuccessFlag(Result));
			FString Error;
			TestTrue(TEXT("error text present"), Result->TryGetStringField(TEXT("error"), Error));
			TestTrue(TEXT("error lists available expressions"), Error.Contains(TEXT("Rough")));
		}
	}

	MaterialGraphReadFixture::CleanupTestGraphMaterial(Material);
	return true;
}

// ---------------------------------------------------------------------------
// UE.MCP.Material.GraphRead.PinInfo
// ---------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMaterialGraphReadPinInfoTest,
	"UE.MCP.Material.GraphRead.PinInfo",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialGraphReadPinInfoTest::RunTest(const FString& Parameters)
{
	FMCPHandlerRegistry Registry;
	FMaterialHandlers::RegisterHandlers(Registry);

	// Multiply resolves from the short name; inputs are A and B.
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("expressionClass"), TEXT("Multiply"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("get_material_expression_pin_info"), Request);
		if (Result)
		{
			TestTrue(TEXT("pin info succeeds"), SuccessFlag(Result));
			const TArray<TSharedPtr<FJsonValue>> Inputs = ArrayField(Result, TEXT("inputs"));
			TestEqual(TEXT("Multiply has two inputs"), Inputs.Num(), 2);
			bool bA = false;
			bool bB = false;
			for (const TSharedPtr<FJsonValue>& Value : Inputs)
			{
				FString Name;
				if (Value.IsValid() && Value->TryGetString(Name))
				{
					bA = bA || Name.Equals(TEXT("A"));
					bB = bB || Name.Equals(TEXT("B"));
				}
			}
			TestTrue(TEXT("inputs contain A"), bA);
			TestTrue(TEXT("inputs contain B"), bB);
			TestEqual(TEXT("Multiply has one output"), ArrayField(Result, TEXT("outputs")).Num(), 1);
		}
	}

	// Unknown class fails cleanly (the transient-instance path never runs).
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("expressionClass"), TEXT("NoSuchExpressionClassXYZ"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("get_material_expression_pin_info"), Request);
		if (Result)
		{
			TestFalse(TEXT("unknown class fails"), SuccessFlag(Result));
		}
	}

	return true;
}

// ---------------------------------------------------------------------------
// UE.MCP.Material.GraphRead.TraceParameter
// ---------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMaterialGraphReadTraceParameterTest,
	"UE.MCP.Material.GraphRead.TraceParameter",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialGraphReadTraceParameterTest::RunTest(const FString& Parameters)
{
	UMaterial* Material = MaterialGraphReadFixture::CreateTestGraphMaterial(TEXT("M_GraphReadTrace"));
	TestNotNull(TEXT("fixture material created"), Material);
	if (!Material)
	{
		return true;
	}

	FMCPHandlerRegistry Registry;
	FMaterialHandlers::RegisterHandlers(Registry);

	// Tint feeds BaseColor directly AND Multiply2 -> EmissiveColor: exactly two
	// paths, two distinct outputs (Review Focus: diamond, not a cycle).
	{
		TSharedPtr<FJsonObject> Request = GraphRequest(Material);
		Request->SetStringField(TEXT("parameterName"), TEXT("Tint"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("trace_material_parameter"), Request);
		if (Result)
		{
			TestTrue(TEXT("trace Tint succeeds"), SuccessFlag(Result));
			const TArray<TSharedPtr<FJsonValue>> Outputs = ArrayField(Result, TEXT("outputs"));
			TestEqual(TEXT("Tint reaches two outputs"), Outputs.Num(), 2);
			bool bBaseColor = false;
			bool bEmissive = false;
			for (const TSharedPtr<FJsonValue>& Value : Outputs)
			{
				FString Property;
				if (Value.IsValid() && Value->TryGetString(Property))
				{
					bBaseColor = bBaseColor || Property.Equals(TEXT("BaseColor"));
					bEmissive = bEmissive || Property.Equals(TEXT("EmissiveColor"));
				}
			}
			TestTrue(TEXT("outputs contain BaseColor"), bBaseColor);
			TestTrue(TEXT("outputs contain EmissiveColor"), bEmissive);
			TestEqual(TEXT("Tint has two paths"), ArrayField(Result, TEXT("paths")).Num(), 2);
		}
	}

	// Rough feeds Roughness through Multiply: one path, and it names every hop.
	{
		TSharedPtr<FJsonObject> Request = GraphRequest(Material);
		Request->SetStringField(TEXT("parameterName"), TEXT("Rough"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("trace_material_parameter"), Request);
		if (Result)
		{
			TestTrue(TEXT("trace Rough succeeds"), SuccessFlag(Result));
			const TArray<TSharedPtr<FJsonValue>> Paths = ArrayField(Result, TEXT("paths"));
			TestEqual(TEXT("Rough has one path"), Paths.Num(), 1);
			if (Paths.Num() == 1 && Paths[0].IsValid())
			{
				const TArray<TSharedPtr<FJsonValue>>* Hops = nullptr;
				TestTrue(TEXT("path is an array of three hops"), Paths[0]->TryGetArray(Hops) && Hops && Hops->Num() == 3);
				if (Hops && Hops->Num() == 3)
				{
					FString Hop0, Hop1, Hop2;
					TestTrue(TEXT("path starts at the parameter"), (*Hops)[0]->TryGetString(Hop0) && Hop0.Equals(TEXT("Rough")));
					TestTrue(TEXT("path passes Multiply"), (*Hops)[1]->TryGetString(Hop1) && Hop1.Equals(TEXT("Multiply")));
					TestTrue(TEXT("path ends at the output"), (*Hops)[2]->TryGetString(Hop2) && Hop2.Equals(TEXT("<Roughness>")));
				}
			}
		}
	}

	// Miss: not a parameter name. The error should list the parameter names
	// that do exist.
	{
		TSharedPtr<FJsonObject> Request = GraphRequest(Material);
		Request->SetStringField(TEXT("parameterName"), TEXT("NoSuchParameter"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("trace_material_parameter"), Request);
		if (Result)
		{
			TestFalse(TEXT("unknown parameter fails"), SuccessFlag(Result));
			FString Error;
			TestTrue(TEXT("error text present"), Result->TryGetStringField(TEXT("error"), Error));
			TestTrue(TEXT("error lists available parameters"), Error.Contains(TEXT("Rough")));
		}
	}

	MaterialGraphReadFixture::CleanupTestGraphMaterial(Material);
	return true;
}

// ---------------------------------------------------------------------------
// UE.MCP.Material.GraphRead.TraceReroute
// ---------------------------------------------------------------------------

// The named-reroute regression: a usage is linked to its declaration by
// reference (Usage->Declaration), not by an input edge, so an input-edge walk
// stops at the declaration and the parameter reported no paths past it. Both
// trace_material_parameter and get_material_connection_graph must cross the
// declaration -> usage hop; the connection row spells it with the toInput
// value "declaration", since a usage has no input pin.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMaterialGraphReadTraceRerouteTest,
	"UE.MCP.Material.GraphRead.TraceReroute",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialGraphReadTraceRerouteTest::RunTest(const FString& Parameters)
{
	UMaterial* Material = MaterialGraphReadFixture::CreateTestGraphMaterial(TEXT("M_GraphReadTraceReroute"));
	TestNotNull(TEXT("fixture material created"), Material);
	if (!Material)
	{
		return true;
	}

	// Rough -> RerouteDecl -> RerouteUsage -> <Specular>. The usage hangs off
	// the declaration by reference; the Specular slot stays free in the fixture.
	UMaterialExpressionNamedRerouteDeclaration* Declaration =
		NewObject<UMaterialExpressionNamedRerouteDeclaration>(Material, TEXT("RerouteDecl"));
	UMaterialExpressionNamedRerouteUsage* Usage =
		NewObject<UMaterialExpressionNamedRerouteUsage>(Material, TEXT("RerouteUsage"));
	TestNotNull(TEXT("declaration created"), Declaration);
	TestNotNull(TEXT("usage created"), Usage);
	if (!Declaration || !Usage)
	{
		MaterialGraphReadFixture::CleanupTestGraphMaterial(Material);
		return true;
	}
	Material->GetExpressionCollection().AddExpression(Declaration);
	Material->GetExpressionCollection().AddExpression(Usage);

	UMaterialExpression* Rough = nullptr;
	for (UMaterialExpression* Expression : Material->GetExpressions())
	{
		const UMaterialExpressionScalarParameter* Parameter = Cast<UMaterialExpressionScalarParameter>(Expression);
		if (Parameter && Parameter->ParameterName.ToString().Equals(TEXT("Rough")))
		{
			Rough = Expression;
			break;
		}
	}
	TestNotNull(TEXT("Rough parameter present"), Rough);
	if (!Rough)
	{
		MaterialGraphReadFixture::CleanupTestGraphMaterial(Material);
		return true;
	}

	Declaration->GetInput(0)->Connect(0, Rough);
	Usage->Declaration = Declaration;
	Usage->DeclarationGuid = Declaration->VariableGuid;
	Material->GetEditorOnlyData()->Specular.Connect(0, Usage);

	FMCPHandlerRegistry Registry;
	FMaterialHandlers::RegisterHandlers(Registry);

	// trace_material_parameter: Rough must reach both <Roughness> (through
	// Multiply) and <Specular> (through the declaration and the usage).
	{
		TSharedPtr<FJsonObject> Request = GraphRequest(Material);
		Request->SetStringField(TEXT("parameterName"), TEXT("Rough"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("trace_material_parameter"), Request);
		if (Result)
		{
			TestTrue(TEXT("trace Rough succeeds"), SuccessFlag(Result));
			const TArray<TSharedPtr<FJsonValue>> Paths = ArrayField(Result, TEXT("paths"));
			TestEqual(TEXT("Rough has two paths"), Paths.Num(), 2);

			const TArray<TSharedPtr<FJsonValue>> Outputs = ArrayField(Result, TEXT("outputs"));
			bool bSpecular = false;
			for (const TSharedPtr<FJsonValue>& Value : Outputs)
			{
				FString Property;
				if (Value.IsValid() && Value->TryGetString(Property))
				{
					bSpecular = bSpecular || Property.Equals(TEXT("Specular"));
				}
			}
			TestTrue(TEXT("outputs contain Specular"), bSpecular);

			bool bReroutePath = false;
			for (const TSharedPtr<FJsonValue>& PathValue : Paths)
			{
				const TArray<TSharedPtr<FJsonValue>>* Hops = nullptr;
				FString Hop0, Hop1, Hop2, Hop3;
				if (PathValue.IsValid() && PathValue->TryGetArray(Hops) && Hops && Hops->Num() == 4 &&
					(*Hops)[0]->TryGetString(Hop0) && Hop0.Equals(TEXT("Rough")) &&
					(*Hops)[1]->TryGetString(Hop1) && Hop1.Equals(TEXT("RerouteDecl")) &&
					(*Hops)[2]->TryGetString(Hop2) && Hop2.Equals(TEXT("RerouteUsage")) &&
					(*Hops)[3]->TryGetString(Hop3) && Hop3.Equals(TEXT("<Specular>")))
				{
					bReroutePath = true;
				}
			}
			TestTrue(TEXT("reroute path Rough -> RerouteDecl -> RerouteUsage -> <Specular>"), bReroutePath);
		}
	}

	// get_material_connection_graph: the declaration -> usage reference edge
	// appears as a row (toInput "declaration"), so the graph stays connected.
	{
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("get_material_connection_graph"), GraphRequest(Material));
		if (Result)
		{
			TestTrue(TEXT("reroute connection graph succeeds"), SuccessFlag(Result));
			const TArray<TSharedPtr<FJsonValue>> Connections = ArrayField(Result, TEXT("connections"));
			// The fixture's six rows plus Rough -> RerouteDecl ("Input"),
			// RerouteDecl -> RerouteUsage ("declaration"), RerouteUsage -> <Specular>.
			TestEqual(TEXT("reroute graph row count"), Connections.Num(), 9);
			HasRow(this, Connections, TEXT("Rough"), TEXT("RerouteDecl"), TEXT("Input"));
			HasRow(this, Connections, TEXT("RerouteDecl"), TEXT("RerouteUsage"), TEXT("declaration"));
			HasRow(this, Connections, TEXT("RerouteUsage"), TEXT("<Specular>"), TEXT("Specular"));
		}
	}

	MaterialGraphReadFixture::CleanupTestGraphMaterial(Material);
	return true;
}

#endif
