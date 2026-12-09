// Coverage for the blueprint component-structure actions:
//
//   rename_component     - rename an SCS component's member variable; the
//                          response re-reads the component tree, and a new
//                          name colliding with another component, a member
//                          variable or a function is refused
//   duplicate_component  - copy the component under a new name; the template
//                          property values and the SCS parent carry over
//   swap_component_class - move the component to a new class carrying the
//                          property values the classes share; refusals: the
//                          engine-managed DefaultSceneRoot, a non-subclass
//                          without allowUnrelated, a component declared on a
//                          parent Blueprint, a component whose ICH overrides
//                          exist in loaded child Blueprints
//
// Fixtures come from BlueprintTestFixture.h. Components are authored through
// the shipped add_component / set_blueprint_component_property handlers so the
// assertions read state produced by the production authoring surface; the
// swap compile check goes through the shipped compile_blueprint handler.

#if WITH_DEV_AUTOMATION_TESTS

#include "BlueprintTestFixture.h"
#include "HandlerRegistry.h"
#include "Handlers/BlueprintHandlers.h"
#include "Misc/AutomationTest.h"
#include "Engine/Blueprint.h"
#include "Engine/SimpleConstructionScript.h"
#include "Engine/SCS_Node.h"
#include "Components/StaticMeshComponent.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"

using MaterialTestActions::RunAction;
using MaterialTestActions::SuccessFlag;

namespace
{
	// Request carrying one string field. File-local and uniquely named: this
	// test TU owns BpCompRequest and a second definition would merge into one
	// unity blob.
	TSharedPtr<FJsonObject> BpCompRequest(const TCHAR* PathField, const FString& BPPath)
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(PathField, BPPath);
		return Request;
	}

	// Add an SCS component through the shipped handler; optional parent.
	bool BpCompAddComponent(FAutomationTestBase* Test, FMCPHandlerRegistry& Registry,
		const FString& BPPath, const FString& Class, const FString& Name, const FString& Parent)
	{
		TSharedPtr<FJsonObject> Request = BpCompRequest(TEXT("path"), BPPath);
		Request->SetStringField(TEXT("componentClass"), Class);
		Request->SetStringField(TEXT("componentName"), Name);
		if (!Parent.IsEmpty())
		{
			Request->SetStringField(TEXT("parentComponent"), Parent);
		}
		const TSharedPtr<FJsonObject> Result = RunAction(Test, Registry, TEXT("add_component"), Request);
		return SuccessFlag(Result);
	}

	// Set a bool property on a component template through the shipped handler.
	bool BpCompSetBool(FAutomationTestBase* Test, FMCPHandlerRegistry& Registry,
		const FString& BPPath, const FString& Name, const FString& Property, bool Value)
	{
		TSharedPtr<FJsonObject> Request = BpCompRequest(TEXT("path"), BPPath);
		Request->SetStringField(TEXT("componentName"), Name);
		Request->SetStringField(TEXT("propertyName"), Property);
		Request->SetBoolField(TEXT("value"), Value);
		const TSharedPtr<FJsonObject> Result = RunAction(Test, Registry, TEXT("set_blueprint_component_property"), Request);
		return SuccessFlag(Result);
	}

	// The SCS node carrying this variable name, or null. Exact match, same
	// rule the handlers use for addressing.
	USCS_Node* BpCompNodeByVarName(UBlueprint* Blueprint, const FString& Name)
	{
		if (!Blueprint || !Blueprint->SimpleConstructionScript)
		{
			return nullptr;
		}
		for (USCS_Node* Node : Blueprint->SimpleConstructionScript->GetAllNodes())
		{
			if (Node && Node->GetVariableName().ToString() == Name)
			{
				return Node;
			}
		}
		return nullptr;
	}

	// The variable name of the SCS node this node hangs under; empty for a
	// root node.
	FString BpCompParentName(UBlueprint* Blueprint, USCS_Node* Node)
	{
		if (!Blueprint || !Blueprint->SimpleConstructionScript || !Node)
		{
			return FString();
		}
		for (USCS_Node* Candidate : Blueprint->SimpleConstructionScript->GetAllNodes())
		{
			if (Candidate && Candidate->GetChildNodes().Contains(Node))
			{
				return Candidate->GetVariableName().ToString();
			}
		}
		return FString();
	}

	FString BpCompString(const TSharedPtr<FJsonObject>& Obj, const TCHAR* Field)
	{
		FString Value;
		return Obj.IsValid() && Obj->TryGetStringField(Field, Value) ? Value : FString();
	}

	// The {name, class, parent} row of the response's component tree whose
	// "name" matches, or null.
	TSharedPtr<FJsonObject> BpCompFindRow(const TSharedPtr<FJsonObject>& Response, const FString& Name)
	{
		if (!Response.IsValid())
		{
			return nullptr;
		}
		const TArray<TSharedPtr<FJsonValue>>* Rows = nullptr;
		if (!Response->TryGetArrayField(TEXT("components"), Rows) || !Rows)
		{
			return nullptr;
		}
		for (const TSharedPtr<FJsonValue>& Row : *Rows)
		{
			const TSharedPtr<FJsonObject> RowObj = Row.IsValid() ? Row->AsObject() : nullptr;
			if (RowObj.IsValid() && BpCompString(RowObj, TEXT("name")) == Name)
			{
				return RowObj;
			}
		}
		return nullptr;
	}

	// Standard fixture layout for these tests: a DefaultSceneRoot (created
	// eagerly so the parent exists before anything hangs off it) plus a
	// StaticMeshComponent named Mesh under it with CastShadow cleared from
	// the class default. CastShadow is the shared property the duplicate and
	// swap assertions track.
	UBlueprint* BpCompMakeFixture(FAutomationTestBase* Test, FMCPHandlerRegistry& Registry, const FString& Name)
	{
		UBlueprint* Blueprint = BlueprintSearchFixture::CreateTestBlueprint(Name);
		if (!Blueprint)
		{
			return nullptr;
		}
		if (Blueprint->SimpleConstructionScript)
		{
			Blueprint->SimpleConstructionScript->ValidateSceneRootNodes();
		}
		const FString BPPath = Blueprint->GetPathName();
		if (!BpCompAddComponent(Test, Registry, BPPath, TEXT("StaticMeshComponent"), TEXT("Mesh"), TEXT("DefaultSceneRoot")))
		{
			return nullptr;
		}
		if (!BpCompSetBool(Test, Registry, BPPath, TEXT("Mesh"), TEXT("CastShadow"), false))
		{
			return nullptr;
		}
		return Blueprint;
	}
}

// ---------------------------------------------------------------------------
// UE.MCP.Blueprint.Components.Rename
// ---------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FBlueprintCompRenameTest,
	"UE.MCP.Blueprint.Components.Rename",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FBlueprintCompRenameTest::RunTest(const FString& Parameters)
{
	FMCPHandlerRegistry Registry;
	FBlueprintHandlers::RegisterHandlers(Registry);

	UBlueprint* Blueprint = BpCompMakeFixture(this, Registry, TEXT("BP_CompRename"));
	TestNotNull(TEXT("fixture blueprint created"), Blueprint);
	if (!Blueprint)
	{
		return true;
	}
	const FString BPPath = Blueprint->GetPathName();

	// Colliding names for the refusal cases: a second component (the root),
	// a member variable and a function graph.
	{
		TSharedPtr<FJsonObject> Request = BpCompRequest(TEXT("path"), BPPath);
		Request->SetStringField(TEXT("name"), TEXT("Health"));
		Request->SetStringField(TEXT("type"), TEXT("float"));
		TestTrue(TEXT("fixture add_variable succeeds"),
			SuccessFlag(RunAction(this, Registry, TEXT("add_variable"), Request)));
	}
	{
		TSharedPtr<FJsonObject> Request = BpCompRequest(TEXT("path"), BPPath);
		Request->SetStringField(TEXT("functionName"), TEXT("Frob"));
		TestTrue(TEXT("fixture create_function succeeds"),
			SuccessFlag(RunAction(this, Registry, TEXT("create_function"), Request)));
	}

	// Mesh -> Body: the variable name moves, the template (class and the
	// CastShadow=false delta) stays, and the response re-reads the tree.
	{
		TSharedPtr<FJsonObject> Request = BpCompRequest(TEXT("blueprintPath"), BPPath);
		Request->SetStringField(TEXT("componentName"), TEXT("Mesh"));
		Request->SetStringField(TEXT("newName"), TEXT("Body"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("rename_component"), Request);
		if (Result)
		{
			TestTrue(TEXT("rename_component succeeds"), SuccessFlag(Result));

			USCS_Node* Renamed = BpCompNodeByVarName(Blueprint, TEXT("Body"));
			TestNotNull(TEXT("SCS node carries the new name"), Renamed);
			if (Renamed)
			{
				const UStaticMeshComponent* Template = Cast<UStaticMeshComponent>(Renamed->ComponentTemplate);
				TestNotNull(TEXT("template is still a StaticMeshComponent"), Template);
				if (Template)
				{
					TestFalse(TEXT("CastShadow=false survives the rename"), Template->CastShadow);
				}
			}
			TestTrue(TEXT("old node name is gone"), BpCompNodeByVarName(Blueprint, TEXT("Mesh")) == nullptr);

			const TSharedPtr<FJsonObject> Row = BpCompFindRow(Result, TEXT("Body"));
			TestNotNull(TEXT("response tree carries the renamed component"), Row.Get());
			if (Row)
			{
				TestEqual(TEXT("row class"), BpCompString(Row, TEXT("class")), FString(TEXT("StaticMeshComponent")));
				TestEqual(TEXT("row parent"), BpCompString(Row, TEXT("parent")), FString(TEXT("DefaultSceneRoot")));
			}
			TestTrue(TEXT("response tree drops the old name"), !BpCompFindRow(Result, TEXT("Mesh")).IsValid());
		}
	}

	// Name collisions are refused, each naming what it hit, and the rename
	// target keeps its name.
	auto RenameExpectError = [&](const TCHAR* Case, const FString& NewName, const FString& Needle)
	{
		TSharedPtr<FJsonObject> Request = BpCompRequest(TEXT("blueprintPath"), BPPath);
		Request->SetStringField(TEXT("componentName"), TEXT("Body"));
		Request->SetStringField(TEXT("newName"), NewName);
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("rename_component"), Request);
		if (Result)
		{
			TestFalse(FString::Printf(TEXT("%s is refused"), Case), SuccessFlag(Result));
			FString Error;
			TestTrue(FString::Printf(TEXT("%s refusal names the collision"), Case),
				Result->TryGetStringField(TEXT("error"), Error) && Error.Contains(Needle));
		}
	};
	RenameExpectError(TEXT("component-name collision"), TEXT("DefaultSceneRoot"), TEXT("DefaultSceneRoot"));
	RenameExpectError(TEXT("variable-name collision"), TEXT("Health"), TEXT("variable"));
	RenameExpectError(TEXT("function-name collision"), TEXT("Frob"), TEXT("function"));
	TestNotNull(TEXT("failed renames leave the component at Body"), BpCompNodeByVarName(Blueprint, TEXT("Body")));

	// Unknown component: a miss that names what was searched and lists what
	// is available.
	{
		TSharedPtr<FJsonObject> Request = BpCompRequest(TEXT("blueprintPath"), BPPath);
		Request->SetStringField(TEXT("componentName"), TEXT("NoSuchComponent"));
		Request->SetStringField(TEXT("newName"), TEXT("Whatever"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("rename_component"), Request);
		if (Result)
		{
			TestFalse(TEXT("unknown component is refused"), SuccessFlag(Result));
			FString Error;
			TestTrue(TEXT("unknown-component refusal lists available names"),
				Result->TryGetStringField(TEXT("error"), Error)
				&& Error.Contains(TEXT("NoSuchComponent")) && Error.Contains(TEXT("Body")));
		}
	}

	BlueprintSearchFixture::CleanupTestBlueprint(Blueprint);
	return true;
}

// ---------------------------------------------------------------------------
// UE.MCP.Blueprint.Components.Duplicate
// ---------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FBlueprintCompDuplicateTest,
	"UE.MCP.Blueprint.Components.Duplicate",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FBlueprintCompDuplicateTest::RunTest(const FString& Parameters)
{
	FMCPHandlerRegistry Registry;
	FBlueprintHandlers::RegisterHandlers(Registry);

	UBlueprint* Blueprint = BpCompMakeFixture(this, Registry, TEXT("BP_CompDuplicate"));
	TestNotNull(TEXT("fixture blueprint created"), Blueprint);
	if (!Blueprint)
	{
		return true;
	}
	const FString BPPath = Blueprint->GetPathName();
	USCS_Node* Source = BpCompNodeByVarName(Blueprint, TEXT("Mesh"));
	TestNotNull(TEXT("fixture Mesh node found"), Source);
	if (!Source)
	{
		BlueprintSearchFixture::CleanupTestBlueprint(Blueprint);
		return true;
	}

	// Mesh -> Mesh2 (explicit name): the copy carries the template property
	// values and hangs under the same parent.
	{
		TSharedPtr<FJsonObject> Request = BpCompRequest(TEXT("blueprintPath"), BPPath);
		Request->SetStringField(TEXT("componentName"), TEXT("Mesh"));
		Request->SetStringField(TEXT("newName"), TEXT("Mesh2"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("duplicate_component"), Request);
		if (Result)
		{
			TestTrue(TEXT("duplicate_component succeeds"), SuccessFlag(Result));

			USCS_Node* Copy = BpCompNodeByVarName(Blueprint, TEXT("Mesh2"));
			TestNotNull(TEXT("SCS node Mesh2 exists"), Copy);
			if (Copy)
			{
				const UStaticMeshComponent* Template = Cast<UStaticMeshComponent>(Copy->ComponentTemplate);
				TestNotNull(TEXT("copy is a StaticMeshComponent"), Template);
				if (Template)
				{
					TestFalse(TEXT("CastShadow=false is copied"), Template->CastShadow);
				}
				TestEqual(TEXT("copy hangs under the same parent"),
					BpCompParentName(Blueprint, Copy), BpCompParentName(Blueprint, Source));

				const TSharedPtr<FJsonObject> Row = BpCompFindRow(Result, TEXT("Mesh2"));
				TestNotNull(TEXT("response tree carries the copy"), Row.Get());
				if (Row)
				{
					TestEqual(TEXT("row class"), BpCompString(Row, TEXT("class")), FString(TEXT("StaticMeshComponent")));
					TestEqual(TEXT("row parent"), BpCompString(Row, TEXT("parent")), BpCompParentName(Blueprint, Source));
				}
			}
		}
	}

	// Without a name the copy takes "<source>_Copy" and stays unique.
	{
		TSharedPtr<FJsonObject> Request = BpCompRequest(TEXT("blueprintPath"), BPPath);
		Request->SetStringField(TEXT("componentName"), TEXT("Mesh"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("duplicate_component"), Request);
		if (Result)
		{
			TestTrue(TEXT("nameless duplicate succeeds"), SuccessFlag(Result));
			const FString Reported = BpCompString(Result, TEXT("name"));
			TestEqual(TEXT("default copy name is <source>_Copy"), Reported, FString(TEXT("Mesh_Copy")));
			TestNotNull(TEXT("SCS node Mesh_Copy exists"), BpCompNodeByVarName(Blueprint, TEXT("Mesh_Copy")));
		}
	}

	// Unknown component: a miss listing what is available.
	{
		TSharedPtr<FJsonObject> Request = BpCompRequest(TEXT("blueprintPath"), BPPath);
		Request->SetStringField(TEXT("componentName"), TEXT("NoSuchComponent"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("duplicate_component"), Request);
		if (Result)
		{
			TestFalse(TEXT("unknown component is refused"), SuccessFlag(Result));
			FString Error;
			TestTrue(TEXT("unknown-component refusal lists available names"),
				Result->TryGetStringField(TEXT("error"), Error)
				&& Error.Contains(TEXT("NoSuchComponent")) && Error.Contains(TEXT("Mesh")));
		}
	}

	BlueprintSearchFixture::CleanupTestBlueprint(Blueprint);
	return true;
}

// ---------------------------------------------------------------------------
// UE.MCP.Blueprint.Components.Swap
// ---------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FBlueprintCompSwapTest,
	"UE.MCP.Blueprint.Components.Swap",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FBlueprintCompSwapTest::RunTest(const FString& Parameters)
{
	FMCPHandlerRegistry Registry;
	FBlueprintHandlers::RegisterHandlers(Registry);

	UBlueprint* Blueprint = BpCompMakeFixture(this, Registry, TEXT("BP_CompSwap"));
	TestNotNull(TEXT("fixture blueprint created"), Blueprint);
	if (!Blueprint)
	{
		return true;
	}
	const FString BPPath = Blueprint->GetPathName();

	// A second component the child-Blueprint refusal cases can address, so
	// those refusals never depend on the state left by the main swap.
	TestTrue(TEXT("fixture Boxes added"),
		BpCompAddComponent(this, Registry, BPPath, TEXT("StaticMeshComponent"), TEXT("Boxes"), TEXT("DefaultSceneRoot")));

	// Mesh -> InstancedStaticMeshComponent: a subclass swap. The class moves,
	// the shared property value survives, and the blueprint still compiles.
	{
		TSharedPtr<FJsonObject> Request = BpCompRequest(TEXT("blueprintPath"), BPPath);
		Request->SetStringField(TEXT("componentName"), TEXT("Mesh"));
		Request->SetStringField(TEXT("newClass"), TEXT("InstancedStaticMeshComponent"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("swap_component_class"), Request);
		if (Result)
		{
			TestTrue(TEXT("swap_component_class succeeds"), SuccessFlag(Result));

			USCS_Node* Swapped = BpCompNodeByVarName(Blueprint, TEXT("Mesh"));
			TestNotNull(TEXT("SCS node Mesh still exists"), Swapped);
			if (Swapped)
			{
				TestEqual(TEXT("node ComponentClass is the new class"),
					Swapped->ComponentClass.Get(), static_cast<UClass*>(UInstancedStaticMeshComponent::StaticClass()));
				const UInstancedStaticMeshComponent* Template = Cast<UInstancedStaticMeshComponent>(Swapped->ComponentTemplate);
				TestNotNull(TEXT("template is an InstancedStaticMeshComponent"), Template);
				if (Template)
				{
					TestFalse(TEXT("CastShadow=false survives the swap"), Template->CastShadow);
				}
			}

			const TSharedPtr<FJsonObject> Row = BpCompFindRow(Result, TEXT("Mesh"));
			TestNotNull(TEXT("response tree carries the swapped component"), Row.Get());
			if (Row)
			{
				TestEqual(TEXT("row class"),
					BpCompString(Row, TEXT("class")), FString(TEXT("InstancedStaticMeshComponent")));
			}

			// Compiles without errors through the shipped handler.
			const TSharedPtr<FJsonObject> Compile =
				RunAction(this, Registry, TEXT("compile_blueprint"), BpCompRequest(TEXT("path"), BPPath));
			if (Compile)
			{
				TestTrue(TEXT("blueprint compiles after the swap"), SuccessFlag(Compile));
				TestEqual(TEXT("compile reports no errors"),
					MaterialTestActions::NumberField(Compile, TEXT("errors")), 0);
			}
		}
	}

	// Moving to a class the component is not derived from needs
	// allowUnrelated=true (Mesh is an InstancedStaticMeshComponent now).
	{
		TSharedPtr<FJsonObject> Request = BpCompRequest(TEXT("blueprintPath"), BPPath);
		Request->SetStringField(TEXT("componentName"), TEXT("Mesh"));
		Request->SetStringField(TEXT("newClass"), TEXT("StaticMeshComponent"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("swap_component_class"), Request);
		if (Result)
		{
			TestFalse(TEXT("non-subclass swap is refused"), SuccessFlag(Result));
			FString Error;
			TestTrue(TEXT("refusal names allowUnrelated"),
				Result->TryGetStringField(TEXT("error"), Error) && Error.Contains(TEXT("allowUnrelated")));
		}
	}

	// The DefaultSceneRoot is engine-managed and never swappable.
	{
		TSharedPtr<FJsonObject> Request = BpCompRequest(TEXT("blueprintPath"), BPPath);
		Request->SetStringField(TEXT("componentName"), TEXT("DefaultSceneRoot"));
		Request->SetStringField(TEXT("newClass"), TEXT("StaticMeshComponent"));
		const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("swap_component_class"), Request);
		if (Result)
		{
			TestFalse(TEXT("DefaultSceneRoot swap is refused"), SuccessFlag(Result));
			FString Error;
			TestTrue(TEXT("refusal names DefaultSceneRoot"),
				Result->TryGetStringField(TEXT("error"), Error) && Error.Contains(TEXT("DefaultSceneRoot")));
		}
	}

	// A child Blueprint holds an ICH override for Boxes: swapping Boxes on
	// the parent would silently drop that override, so it is refused and the
	// child is named. (The override is produced by the shipped
	// set_blueprint_component_property path, which is what creates one.)
	UBlueprint* Child = BlueprintSearchFixture::CreateTestBlueprint(TEXT("BP_CompSwapICH"), Blueprint->GeneratedClass);
	TestNotNull(TEXT("fixture child blueprint created"), Child);
	if (Child)
	{
		TestTrue(TEXT("fixture child override created"),
			BpCompSetBool(this, Registry, Child->GetPathName(), TEXT("Boxes"), TEXT("CastShadow"), true));
		{
			TSharedPtr<FJsonObject> Request = BpCompRequest(TEXT("blueprintPath"), BPPath);
			Request->SetStringField(TEXT("componentName"), TEXT("Boxes"));
			Request->SetStringField(TEXT("newClass"), TEXT("InstancedStaticMeshComponent"));
			const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("swap_component_class"), Request);
			if (Result)
			{
				TestFalse(TEXT("swap with a child ICH override is refused"), SuccessFlag(Result));
				FString Error;
				TestTrue(TEXT("refusal names the child blueprint"),
					Result->TryGetStringField(TEXT("error"), Error) && Error.Contains(TEXT("BP_CompSwapICH")));
			}
		}

		// The same component addressed through the child is declared on the
		// parent: refused, naming the owning asset.
		{
			TSharedPtr<FJsonObject> Request = BpCompRequest(TEXT("blueprintPath"), Child->GetPathName());
			Request->SetStringField(TEXT("componentName"), TEXT("Boxes"));
			Request->SetStringField(TEXT("newClass"), TEXT("InstancedStaticMeshComponent"));
			const TSharedPtr<FJsonObject> Result = RunAction(this, Registry, TEXT("swap_component_class"), Request);
			if (Result)
			{
				TestFalse(TEXT("swapping an inherited component is refused"), SuccessFlag(Result));
				FString Error;
				TestTrue(TEXT("refusal names the owning parent blueprint"),
					Result->TryGetStringField(TEXT("error"), Error) && Error.Contains(TEXT("BP_CompSwap")));
			}
		}

		BlueprintSearchFixture::CleanupTestBlueprint(Child);
	}

	BlueprintSearchFixture::CleanupTestBlueprint(Blueprint);
	return true;
}

#endif
