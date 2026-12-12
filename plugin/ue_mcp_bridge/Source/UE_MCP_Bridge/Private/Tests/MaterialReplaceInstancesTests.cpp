// Coverage for the material replace + instance listing actions
// (the two actions below):
//
//   replace_material_expression - swap one expression for a new class,
//                                 keeping its links (Review Focus: an output
//                                 consumer must come back wired and with
//                                 UseConstant cleared)
//   list_material_instances     - Asset Registry referencer walk with
//                                 pagination; the fixture-free instance test
//                                 picks its material from /Engine through the
//                                 registry itself, no hardcoded path
//
// Both run through the same registry the bridge dispatches to. The replace
// test works on the shared in-memory fixture (MaterialTestFixture.h) and
// never saves; the instance test only reads /Engine content. Cleanup marks
// the fixture package garbage with its dirty flag cleared.

#if WITH_DEV_AUTOMATION_TESTS

#include "MaterialTestFixture.h"
#include "HandlerRegistry.h"
#include "Handlers/MaterialHandlers.h"
#include "Misc/AutomationTest.h"
#include "Materials/Material.h"
#include "Materials/MaterialInstance.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Materials/MaterialExpressionAdd.h"
#include "Materials/MaterialExpressionMultiply.h"
#include "Materials/MaterialExpressionConstant3Vector.h"
#include "Materials/MaterialExpressionNamedReroute.h"
#include "Materials/MaterialExpressionVectorParameter.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "UObject/TopLevelAssetPath.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"

namespace
{
	// The dispatch/response helpers live in MaterialTestFixture.h
	// (MaterialTestActions); bring them in so the call sites stay unqualified.
	using MaterialTestActions::RunAction;
	using MaterialTestActions::SuccessFlag;
	using MaterialTestActions::NumberField;
	using MaterialTestActions::ArrayField;

	// First expression of class T in the material, or null.
	template <typename T>
	T* FindExpressionOfClass(UMaterial* Material)
	{
		for (UMaterialExpression* Expression : Material->GetExpressions())
		{
			if (T* Typed = Cast<T>(Expression))
			{
				return Typed;
			}
		}
		return nullptr;
	}

	// First expression whose UObject name is exactly Name, or null. Object
	// names are what the replace test asserts on (the replacement gets a fresh
	// engine-assigned name; the old one must be gone).
	UMaterialExpression* ReplaceExprByObjectName(UMaterial* Material, const TCHAR* Name)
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

	// The connections object the replace response embeds (what
	// get_material_expression_connections reports for the new expression).
	const TSharedPtr<FJsonObject>* ConnectionsOf(const TSharedPtr<FJsonObject>& Result)
	{
		const TSharedPtr<FJsonObject>* Connections = nullptr;
		Result->TryGetObjectField(TEXT("connections"), Connections);
		return Connections;
	}

	// TryGetBoolField read that reports false for a missing field instead of
	// asserting - the failing-handler shape must not crash the test.
	bool BoolField(const TSharedPtr<FJsonObject>& Obj, const TCHAR* Field)
	{
		bool Value = false;
		return Obj.IsValid() && Obj->TryGetBoolField(Field, Value) && Value;
	}

	// True when Inputs carries an entry {name: Name, connectedTo: Source}.
	bool InputFedFrom(const TArray<TSharedPtr<FJsonValue>>& Inputs, const TCHAR* Name, const TCHAR* Source)
	{
		for (const TSharedPtr<FJsonValue>& Value : Inputs)
		{
			const TSharedPtr<FJsonObject>* Row = nullptr;
			FString RowName, RowSource;
			if (Value.IsValid() && Value->TryGetObject(Row) && Row->IsValid() &&
				(*Row)->TryGetStringField(TEXT("name"), RowName) &&
				RowName.Equals(Name) &&
				(*Row)->TryGetStringField(TEXT("connectedTo"), RowSource) &&
				RowSource.Equals(Source))
			{
				return true;
			}
		}
		return false;
	}

	// True when Outputs has any output whose consumers[] contain
	// {to: Consumer} - the "<Property>" marker spelling included.
	bool OutputFeeds(const TArray<TSharedPtr<FJsonValue>>& Outputs, const TCHAR* Consumer)
	{
		for (const TSharedPtr<FJsonValue>& Value : Outputs)
		{
			const TSharedPtr<FJsonObject>* Row = nullptr;
			if (!Value.IsValid() || !Value->TryGetObject(Row) || !Row->IsValid())
			{
				continue;
			}
			const TArray<TSharedPtr<FJsonValue>>* Consumers = nullptr;
			if (!(*Row)->TryGetArrayField(TEXT("consumers"), Consumers) || !Consumers)
			{
				continue;
			}
			for (const TSharedPtr<FJsonValue>& ConsumerValue : *Consumers)
			{
				const TSharedPtr<FJsonObject>* ConsumerRow = nullptr;
				FString To;
				if (ConsumerValue.IsValid() && ConsumerValue->TryGetObject(ConsumerRow) && ConsumerRow->IsValid() &&
					(*ConsumerRow)->TryGetStringField(TEXT("to"), To) &&
					To.Equals(Consumer))
				{
					return true;
				}
			}
		}
		return false;
	}
}

// ---------------------------------------------------------------------------
// UE.MCP.Material.ReplaceInstances.Replace
// ---------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMaterialReplaceInstancesReplaceTest,
	"UE.MCP.Material.ReplaceInstances.Replace",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialReplaceInstancesReplaceTest::RunTest(const FString& Parameters)
{
	UMaterial* Material = MaterialGraphReadFixture::CreateTestGraphMaterial(TEXT("M_ReplaceInstances"));
	TestNotNull(TEXT("fixture material created"), Material);
	if (!Material)
	{
		return true;
	}

	FMCPHandlerRegistry Registry;
	FMaterialHandlers::RegisterHandlers(Registry);

	{
		auto* Color = NewObject<UMaterialExpressionConstant3Vector>(Material, TEXT("TestColor"));
		auto* Consumer = NewObject<UMaterialExpressionMultiply>(Material, TEXT("TestChannels"));
		Material->GetExpressionCollection().AddExpression(Color);
		Material->GetExpressionCollection().AddExpression(Consumer);
		Consumer->A.Connect(1, Color);
		Consumer->B.Connect(2, Color);
		auto Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("assetPath"), Material->GetPathName());
		Request->SetStringField(TEXT("expressionName"), Color->GetName());
		Request->SetStringField(TEXT("newClass"), TEXT("Constant4Vector"));
		auto Result = RunAction(this, Registry, TEXT("replace_material_expression"), Request);
		TestTrue(TEXT("color replacement succeeds"), Result && SuccessFlag(Result));
		TestEqual(TEXT("R preserved"), Consumer->A.OutputIndex, 1);
		TestEqual(TEXT("G preserved"), Consumer->B.OutputIndex, 2);
		TestFalse(TEXT("no lossy rollback"), Result && Result->HasField(TEXT("rollback")));
		UMaterialExpression* Original = Consumer->A.Expression;
		if (Original)
		{
			Request->SetStringField(TEXT("expressionName"), Original->GetName());
			Request->SetStringField(TEXT("newClass"), TEXT("Constant"));
			Result = RunAction(this, Registry, TEXT("replace_material_expression"), Request);
			TestTrue(TEXT("reject missing channels"), Result && !SuccessFlag(Result));
			TestTrue(TEXT("keep original wiring"), Consumer->A.Expression == Original && Consumer->B.Expression == Original);
		}
	}

	// Move Multiply off the origin first so the "new expression lands on the
	// old position" assertion proves position carry-over rather than a shared
	// default.
	{
		TSharedPtr<FJsonObject> Move = MakeShared<FJsonObject>();
		Move->SetStringField(TEXT("assetPath"), Material->GetPathName());
		TSharedPtr<FJsonObject> Entry = MakeShared<FJsonObject>();
		Entry->SetStringField(TEXT("name"), TEXT("Multiply"));
		Entry->SetNumberField(TEXT("x"), -300);
		Entry->SetNumberField(TEXT("y"), 120);
		Move->SetArrayField(TEXT("expressions"), { MakeShared<FJsonValueObject>(Entry) });
		RunAction(this, Registry, TEXT("move_material_expression"), Move);
	}

	// A stale UseConstant on the Roughness output: exactly the state a
	// material edited outside the editor carries, and what replace must clear
	// when it rewires the output consumer (Review Focus).
	UMaterialEditorOnlyData* EditorOnlyData = Material->GetEditorOnlyData();
	TestNotNull(TEXT("editor-only data"), EditorOnlyData);
	if (EditorOnlyData)
	{
		EditorOnlyData->Roughness.UseConstant = 1;
	}

	// Replace Multiply with Add: inputs (Rough, HalfConstant) and the
	// Roughness output consumer must reconnect, properties land through the
	// JSON setter, position carries over.
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("assetPath"), Material->GetPathName());
		Request->SetStringField(TEXT("expressionName"), TEXT("Multiply"));
		Request->SetStringField(TEXT("newClass"), TEXT("Add"));
		TSharedPtr<FJsonObject> Properties = MakeShared<FJsonObject>();
		Properties->SetNumberField(TEXT("ConstA"), 1.5);
		Request->SetObjectField(TEXT("properties"), Properties);

		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("replace_material_expression"), Request);
		if (Result)
		{
			TestTrue(TEXT("replace succeeds"), SuccessFlag(Result));

			FString NewName, NewClass;
			TestTrue(TEXT("response carries newName"), Result->TryGetStringField(TEXT("newName"), NewName));
			TestTrue(TEXT("newName is non-empty"), !NewName.IsEmpty());
			TestTrue(TEXT("response carries the new class"),
				Result->TryGetStringField(TEXT("newClass"), NewClass) && NewClass.Equals(TEXT("MaterialExpressionAdd")));

			// Both recorded inputs and the output consumer reconnected; none failed.
			TestEqual(TEXT("reconnected rows"), ArrayField(Result, TEXT("reconnected")).Num(), 3);
			TestEqual(TEXT("no failed rows"), ArrayField(Result, TEXT("failed")).Num(), 0);

			// The embedded connection report reads like
			// get_material_expression_connections of the new expression.
			const TSharedPtr<FJsonObject>* Connections = ConnectionsOf(Result);
			TestNotNull(TEXT("response embeds connections"), Connections);
			if (Connections && Connections->IsValid())
			{
				TestTrue(TEXT("Add.A fed from Rough"),
					InputFedFrom(ArrayField(*Connections, TEXT("inputs")), TEXT("A"), TEXT("Rough")));
				TestTrue(TEXT("Add.B fed from the constant"),
					InputFedFrom(ArrayField(*Connections, TEXT("inputs")), TEXT("B"), TEXT("HalfConstant")));
				TestTrue(TEXT("Add feeds <Roughness>"),
					OutputFeeds(ArrayField(*Connections, TEXT("outputs")), TEXT("<Roughness>")));
			}
		}

		// The replacement object: same position, properties applied, wired in.
		UMaterialExpressionAdd* Add = FindExpressionOfClass<UMaterialExpressionAdd>(Material);
		TestNotNull(TEXT("Add expression in the graph"), Add);
		if (Add)
		{
			TestEqual(TEXT("Add keeps the old position X"), Add->MaterialExpressionEditorX, -300);
			TestEqual(TEXT("Add keeps the old position Y"), Add->MaterialExpressionEditorY, 120);
			TestEqual(TEXT("properties applied to the new expression"), Add->ConstA, 1.5f);
		}
		if (EditorOnlyData)
		{
			TestEqual(TEXT("Roughness output use-constant cleared"), EditorOnlyData->Roughness.UseConstant, 0u);
			const bool bWiredToAdd = EditorOnlyData->Roughness.Expression == static_cast<UMaterialExpression*>(Add);
			TestTrue(TEXT("Roughness output wired to the replacement"), bWiredToAdd);
		}
		TestEqual(TEXT("old expression gone"), ReplaceExprByObjectName(Material, TEXT("Multiply")) == nullptr, true);
	}

	// Unknown class: loud error, and the graph must not change.
	{
		UMaterialExpression* Multiply2 = ReplaceExprByObjectName(Material, TEXT("Multiply2"));
		TestNotNull(TEXT("Multiply2 present before the failed replace"), Multiply2);

		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("assetPath"), Material->GetPathName());
		Request->SetStringField(TEXT("expressionName"), TEXT("Multiply2"));
		Request->SetStringField(TEXT("newClass"), TEXT("NoSuchExpressionClassXYZ"));

		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("replace_material_expression"), Request);
		if (Result)
		{
			TestFalse(TEXT("unknown class fails"), SuccessFlag(Result));
			FString Error;
			TestTrue(TEXT("error text present"), Result->TryGetStringField(TEXT("error"), Error));
			TestTrue(TEXT("error names the class"), Error.Contains(TEXT("NoSuchExpressionClassXYZ")));
		}

		// Graph untouched: the object survives and its input wiring too.
		Multiply2 = ReplaceExprByObjectName(Material, TEXT("Multiply2"));
		TestNotNull(TEXT("Multiply2 survives the failed replace"), Multiply2);
		if (Multiply2)
		{
			FExpressionInput* InputA = Multiply2->GetInput(0);
			TestNotNull(TEXT("Multiply2 input A present"), InputA);
			if (InputA)
			{
				const UMaterialExpressionVectorParameter* Source =
					Cast<UMaterialExpressionVectorParameter>(InputA->Expression);
				TestNotNull(TEXT("Multiply2.A still fed from Tint"), Source);
				if (Source)
				{
					TestEqual(TEXT("Tint unchanged"), Source->ParameterName.ToString(), FString(TEXT("Tint")));
				}
			}
		}
	}

	MaterialGraphReadFixture::CleanupTestGraphMaterial(Material);
	return true;
}

// ---------------------------------------------------------------------------
// UE.MCP.Material.ReplaceInstances.ReplaceReroute
// ---------------------------------------------------------------------------

// The NamedRerouteDeclaration consumer: its only input pin is named "Input",
// and MaterialEditingLibrary's by-name lookup shortens that pin name to none
// (UMaterialGraphNode::GetShortenPinName), so reconnecting the consumer by
// name failed and the declaration went unwired. The consumer must be
// reconnected at its recorded input index instead.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMaterialReplaceInstancesReplaceRerouteTest,
	"UE.MCP.Material.ReplaceInstances.ReplaceReroute",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialReplaceInstancesReplaceRerouteTest::RunTest(const FString& Parameters)
{
	UMaterial* Material = MaterialGraphReadFixture::CreateTestGraphMaterial(TEXT("M_ReplaceReroute"));
	TestNotNull(TEXT("fixture material created"), Material);
	if (!Material)
	{
		return true;
	}

	// Multiply feeds a NamedRerouteDeclaration alongside its fixture wiring
	// (Rough and HalfConstant inputs, the Roughness output slot).
	UMaterialExpression* Multiply = ReplaceExprByObjectName(Material, TEXT("Multiply"));
	UMaterialExpressionNamedRerouteDeclaration* Declaration =
		NewObject<UMaterialExpressionNamedRerouteDeclaration>(Material, TEXT("RerouteDecl"));
	TestNotNull(TEXT("Multiply present"), Multiply);
	TestNotNull(TEXT("declaration created"), Declaration);
	if (!Multiply || !Declaration)
	{
		MaterialGraphReadFixture::CleanupTestGraphMaterial(Material);
		return true;
	}
	Material->GetExpressionCollection().AddExpression(Declaration);
	FExpressionInput* DeclarationInput = Declaration->GetInput(0);
	TestNotNull(TEXT("declaration input present"), DeclarationInput);
	if (!DeclarationInput)
	{
		MaterialGraphReadFixture::CleanupTestGraphMaterial(Material);
		return true;
	}
	DeclarationInput->Connect(0, Multiply);

	FMCPHandlerRegistry Registry;
	FMaterialHandlers::RegisterHandlers(Registry);

	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("assetPath"), Material->GetPathName());
		Request->SetStringField(TEXT("expressionName"), TEXT("Multiply"));
		Request->SetStringField(TEXT("newClass"), TEXT("Add"));

		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("replace_material_expression"), Request);
		if (Result)
		{
			TestTrue(TEXT("replace succeeds"), SuccessFlag(Result));
			// Multiply's three fixture links plus the declaration input.
			TestEqual(TEXT("reconnected rows"), ArrayField(Result, TEXT("reconnected")).Num(), 4);
			TestEqual(TEXT("no failed rows"), ArrayField(Result, TEXT("failed")).Num(), 0);
		}

		UMaterialExpressionAdd* Add = FindExpressionOfClass<UMaterialExpressionAdd>(Material);
		TestNotNull(TEXT("Add expression in the graph"), Add);
		if (Add)
		{
			FExpressionInput* Rewired = Declaration->GetInput(0);
			TestNotNull(TEXT("declaration input present after replace"), Rewired);
			if (Rewired)
			{
				TestTrue(TEXT("declaration input points at the replacement"),
					Rewired->Expression == static_cast<UMaterialExpression*>(Add));
				TestEqual(TEXT("declaration input keeps the output index"), Rewired->OutputIndex, 0);
			}
		}
	}

	MaterialGraphReadFixture::CleanupTestGraphMaterial(Material);
	return true;
}

// ---------------------------------------------------------------------------
// UE.MCP.Material.ReplaceInstances.Instances
// ---------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMaterialReplaceInstancesListTest,
	"UE.MCP.Material.ReplaceInstances.Instances",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialReplaceInstancesListTest::RunTest(const FString& Parameters)
{
	FMCPHandlerRegistry Registry;
	FMaterialHandlers::RegisterHandlers(Registry);

	// Pick the target from /Engine through the registry itself (no hardcoded
	// path). Prefer a material with two or more MaterialInstanceConstant
	// children so the pagination branch runs; any material with at least one
	// keeps the rest of the assertions honest. Nothing in /Engine is modified.
	IAssetRegistry* AssetRegistry = nullptr;
	if (FModuleManager::Get().IsModuleLoaded(TEXT("AssetRegistry")))
	{
		AssetRegistry = &FAssetRegistryModule::GetRegistry();
	}
	if (!AssetRegistry)
	{
		AddWarning(TEXT("Asset Registry module not loaded; skipping the list_material_instances test"));
		return true;
	}

	TArray<FAssetData> EngineMaterials;
	AssetRegistry->GetAssetsByClass(
		FTopLevelAssetPath(TEXT("/Script/Engine"), TEXT("Material")), EngineMaterials, /*bSearchSubClasses*/ false);

	FString CandidatePath;
	int32 CandidateChildCount = 0;
	for (const FAssetData& AssetData : EngineMaterials)
	{
		if (!AssetData.PackageName.ToString().StartsWith(TEXT("/Engine/")))
		{
			continue;
		}
		TArray<FAssetIdentifier> Referencers;
		AssetRegistry->GetReferencers(FAssetIdentifier(AssetData.PackageName), Referencers);
		int32 MicChildren = 0;
		for (const FAssetIdentifier& Referencer : Referencers)
		{
			if (MicChildren >= 2)
			{
				break;
			}
			TArray<FAssetData> ReferencerAssets;
			AssetRegistry->GetAssetsByPackageName(Referencer.PackageName, ReferencerAssets);
			for (const FAssetData& ReferencerAsset : ReferencerAssets)
			{
				if (ReferencerAsset.AssetClassPath.GetAssetName() == TEXT("MaterialInstanceConstant"))
				{
					++MicChildren;
					break; // one per package is enough for candidate scoring
				}
			}
		}
		if (MicChildren > CandidateChildCount)
		{
			CandidateChildCount = MicChildren;
			CandidatePath = AssetData.GetObjectPathString();
		}
		if (CandidateChildCount >= 2)
		{
			break;
		}
	}

	if (CandidatePath.IsEmpty())
	{
		AddWarning(TEXT("no /Engine material with MaterialInstanceConstant children in the Asset Registry; "
			"skipping the list_material_instances test"));
		return true;
	}

	AddInfo(FString::Printf(TEXT("list_material_instances candidate: %s (%d MIC children)"),
		*CandidatePath, CandidateChildCount));

	// Full listing: every row is a saved MaterialInstanceConstant whose parent
	// chain climbs back to the candidate material.
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("assetPath"), CandidatePath);
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("list_material_instances"), Request);
		if (!Result)
		{
			return true;
		}
		TestTrue(TEXT("list succeeds"), SuccessFlag(Result));

		const int32 TotalMatched = NumberField(Result, TEXT("totalMatched"));
		TestTrue(TEXT("totalMatched reported"), TotalMatched >= 1);
		TestEqual(TEXT("offset is zero by default"), NumberField(Result, TEXT("offset")), 0);

		const TArray<TSharedPtr<FJsonValue>> Instances = ArrayField(Result, TEXT("instances"));
		TestEqual(TEXT("default page holds every match"), Instances.Num(), TotalMatched);

		bool bDepthOneSeen = false;
		for (const TSharedPtr<FJsonValue>& Value : Instances)
		{
			const TSharedPtr<FJsonObject>* Row = nullptr;
			FString Path, Parent;
			double Depth = -1;
			if (!Value.IsValid() || !Value->TryGetObject(Row) || !Row->IsValid() ||
				!(*Row)->TryGetStringField(TEXT("path"), Path) ||
				!(*Row)->TryGetStringField(TEXT("parent"), Parent) ||
				!(*Row)->TryGetNumberField(TEXT("depth"), Depth))
			{
				AddError(TEXT("instance row is missing path/parent/depth"));
				continue;
			}

			TestTrue(TEXT("row path is non-empty"), !Path.IsEmpty());
			// Loading as MaterialInstanceConstant doubles as the class check:
			// the load returns null for anything else.
			UMaterialInstanceConstant* Instance = LoadObject<UMaterialInstanceConstant>(nullptr, *Path);
			TestNotNull(*FString::Printf(TEXT("'%s' loads as a MaterialInstanceConstant"), *Path), Instance);
			if (!Instance)
			{
				continue;
			}

			// The parent chain must climb back to the queried material.
			const UMaterialInterface* Chain = Instance->Parent;
			int32 Hops = 0;
			bool bReachedRoot = false;
			while (Chain && Hops < 32)
			{
				if (Chain->GetPathName().Equals(CandidatePath))
				{
					bReachedRoot = true;
					break;
				}
				const UMaterialInstanceConstant* Next = Cast<UMaterialInstanceConstant>(Chain);
				Chain = Next ? Next->Parent : nullptr;
				++Hops;
			}
			TestTrue(*FString::Printf(TEXT("'%s' parent chain reaches the material"), *Path), bReachedRoot);
			TestTrue(TEXT("depth is at least one"), Depth >= 1);

			if (FMath::RoundToInt(Depth) == 1)
			{
				bDepthOneSeen = true;
				TestEqual(TEXT("a depth-one row names the queried material as parent"), Parent, CandidatePath);
			}
		}
		TestTrue(TEXT("at least one direct child row"), bDepthOneSeen);

		// Pagination: a one-row page continues, and the boundary offset
		// (offset == totalMatched) yields an empty page with hasMore false -
		// not an error (Review Focus).
		if (TotalMatched > 1)
		{
			TSharedPtr<FJsonObject> Paged = MakeShared<FJsonObject>();
			Paged->SetStringField(TEXT("assetPath"), CandidatePath);
			Paged->SetNumberField(TEXT("maxResults"), 1);
			const TSharedPtr<FJsonObject> Page = RunAction(this, Registry, TEXT("list_material_instances"), Paged);
			if (Page)
			{
				TestTrue(TEXT("paged list succeeds"), SuccessFlag(Page));
				TestEqual(TEXT("page holds one row"), ArrayField(Page, TEXT("instances")).Num(), 1);
				TestTrue(TEXT("page has more"), BoolField(Page, TEXT("hasMore")));
				TestEqual(TEXT("page nextOffset"), NumberField(Page, TEXT("nextOffset")), 1);
			}
		}

		TSharedPtr<FJsonObject> Boundary = MakeShared<FJsonObject>();
		Boundary->SetStringField(TEXT("assetPath"), CandidatePath);
		Boundary->SetNumberField(TEXT("offset"), TotalMatched);
		const TSharedPtr<FJsonObject> Tail = RunAction(this, Registry, TEXT("list_material_instances"), Boundary);
		if (Tail)
		{
			TestTrue(TEXT("boundary list succeeds"), SuccessFlag(Tail));
			TestEqual(TEXT("boundary page is empty"), ArrayField(Tail, TEXT("instances")).Num(), 0);
			TestFalse(TEXT("boundary hasMore false"), BoolField(Tail, TEXT("hasMore")));
		}

		// The package-path spelling ("/Game/Foo/M_Bar", no object name) is the
		// form the other material actions accept: the same listing must come
		// back, and the response echoes the resolved object path.
		const int32 DotIndex = CandidatePath.Find(TEXT("."), ESearchCase::CaseSensitive);
		TestTrue(TEXT("candidate path is an object path"), DotIndex != INDEX_NONE);
		if (DotIndex != INDEX_NONE)
		{
			TSharedPtr<FJsonObject> PackageRequest = MakeShared<FJsonObject>();
			PackageRequest->SetStringField(TEXT("assetPath"), CandidatePath.Left(DotIndex));
			const TSharedPtr<FJsonObject> PackageResult = RunAction(this, Registry, TEXT("list_material_instances"), PackageRequest);
			if (PackageResult)
			{
				TestTrue(TEXT("package-path list succeeds"), SuccessFlag(PackageResult));
				TestEqual(TEXT("package path finds the same instances"),
					NumberField(PackageResult, TEXT("totalMatched")), TotalMatched);
				FString EchoedPath;
				TestTrue(TEXT("package path echoes the object path"),
					PackageResult->TryGetStringField(TEXT("assetPath"), EchoedPath) && EchoedPath.Equals(CandidatePath));
			}
		}
	}

	// Miss: no asset at the path.
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("assetPath"), TEXT("/Game/__UEMCPTest/M_NoSuchMaterial_Replace_XYZ"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("list_material_instances"), Request);
		if (Result)
		{
			TestFalse(TEXT("missing asset fails"), SuccessFlag(Result));
			FString Error;
			TestTrue(TEXT("error text present"), Result->TryGetStringField(TEXT("error"), Error));
			TestTrue(TEXT("error names the path"), Error.Contains(TEXT("M_NoSuchMaterial_Replace_XYZ")));
		}
	}

	return true;
}

#endif
