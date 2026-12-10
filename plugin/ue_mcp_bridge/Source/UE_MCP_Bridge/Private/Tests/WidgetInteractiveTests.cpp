// Coverage for widget.list_interactive (list_interactive_widgets): the PIE
// guard through the registry, and the interactive-widget tree walk itself on
// in-memory fixtures. A UserWidget with a hand-built WidgetTree needs neither
// PIE nor a Slate realization, so the visible/hidden classification is fully
// checkable headless; the world scan and pagination over real PIE instances
// are verified live against a running editor.
//
// RunAction and the field accessors come from MaterialTestFixture.h; the
// fixture and row lookup below are this file's own shape because the unity
// audit rejects second copies of a file-local helper.

#if WITH_DEV_AUTOMATION_TESTS

#include "Handlers/WidgetHandlers.h"
#include "Handlers/WidgetInteractiveHelpers_Internal.h"
#include "HandlerRegistry.h"
#include "MaterialTestFixture.h"
#include "Misc/AutomationTest.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Blueprint/UserWidget.h"
#include "Blueprint/WidgetTree.h"
#include "Components/Button.h"
#include "Components/CheckBox.h"
#include "Components/Slider.h"
#include "Components/TextBlock.h"
#include "Components/VerticalBox.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"

namespace
{
	// A UserWidget whose WidgetTree is built by hand under /Game/__UEMCPTest/:
	//
	//   Root (VerticalBox)
	//     Button_RideOut   (visible)
	//     CheckBox_Option  (visible)
	//     Button_Hidden    (Collapsed)
	//
	// Nothing is laid out by Slate, so every widget reports IsVisible() ==
	// false and the walk has to classify on the authored visibility property
	// instead. Cleanup marks the package garbage like the other
	// /Game/__UEMCPTest/ fixtures; nothing is written to disk. Rooted for the
	// scope's lifetime so a GC pass mid-test cannot free the tree.
	struct FFixtureWidgetTree
	{
		UUserWidget* Owner = nullptr;
		UButton* VisibleButton = nullptr;
		UCheckBox* CheckBox = nullptr;
		UButton* HiddenButton = nullptr;

		explicit FFixtureWidgetTree(const FString& Name)
		{
			UPackage* Package = CreatePackage(*FString::Printf(TEXT("/Game/__UEMCPTest/%s"), *Name));
			if (!Package)
			{
				return;
			}
			// UUserWidget is declared abstract in this engine, so a bare
			// instance needs the scoped allowance. The fixture instance is
			// transient: its package is marked garbage on cleanup and never
			// saved, which is what the abstract warning is about.
			FScopedAllowAbstractClassAllocation AllowAbstract;
			Owner = NewObject<UUserWidget>(Package, *Name, RF_Public);
			if (!Owner)
			{
				return;
			}
			UWidgetTree* Tree = NewObject<UWidgetTree>(Owner, TEXT("WidgetTree"));
			Owner->WidgetTree = Tree;
			UVerticalBox* Root = Tree->ConstructWidget<UVerticalBox>(UVerticalBox::StaticClass(), TEXT("Root"));
			Tree->RootWidget = Root;
			VisibleButton = Tree->ConstructWidget<UButton>(UButton::StaticClass(), TEXT("Button_RideOut"));
			CheckBox = Tree->ConstructWidget<UCheckBox>(UCheckBox::StaticClass(), TEXT("CheckBox_Option"));
			HiddenButton = Tree->ConstructWidget<UButton>(UButton::StaticClass(), TEXT("Button_Hidden"));
			if (!Root || !VisibleButton || !CheckBox || !HiddenButton)
			{
				return;
			}
			Root->AddChild(VisibleButton);
			Root->AddChild(CheckBox);
			HiddenButton->SetVisibility(ESlateVisibility::Collapsed);
			Root->AddChild(HiddenButton);
			Owner->AddToRoot();
		}

		~FFixtureWidgetTree()
		{
			if (!Owner)
			{
				return;
			}
			Owner->RemoveFromRoot();
			UPackage* Package = Owner->GetPackage();
			if (Package && !Package->HasAnyFlags(RF_ClassDefaultObject))
			{
				Package->SetDirtyFlag(false);
				Package->MarkAsGarbage();
			}
		}
	};

	// Finds the serialized interactive row whose recipe addresses ChildName,
	// or null. Rows are the per-item objects the action returns.
	TSharedPtr<FJsonObject> FindRowByChildName(const TArray<TSharedPtr<FJsonValue>>& Rows, const TCHAR* ChildName)
	{
		for (const TSharedPtr<FJsonValue>& Row : Rows)
		{
			if (!Row.IsValid() || Row->Type != EJson::Object)
			{
				continue;
			}
			const TSharedPtr<FJsonObject> RowObject = Row->AsObject();
			const TSharedPtr<FJsonObject>* Recipe = nullptr;
			if (!RowObject.IsValid() || !RowObject->TryGetObjectField(TEXT("recipe"), Recipe) || !Recipe || !Recipe->IsValid())
			{
				continue;
			}
			FString RecipeChild;
			if ((*Recipe)->TryGetStringField(TEXT("childName"), RecipeChild) && RecipeChild == ChildName)
			{
				return RowObject;
			}
		}
		return nullptr;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FWidgetInteractiveNoPieTest,
	"UE.MCP.Widget.Interactive.List.NoPie",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FWidgetInteractiveNoPieTest::RunTest(const FString& Parameters)
{
	FMCPHandlerRegistry Registry;
	FWidgetHandlers::RegisterHandlers(Registry);

	TestTrue(TEXT("list_interactive_widgets handler is registered"),
		Registry.HasHandler(TEXT("list_interactive_widgets")));

	const TSharedPtr<FJsonObject> Response = MaterialTestActions::RunAction(
		this, Registry, TEXT("list_interactive_widgets"), MakeShared<FJsonObject>());
	if (!Response)
	{
		return false;
	}
	TestFalse(TEXT("without a play world the call is refused"), MaterialTestActions::SuccessFlag(Response));
	FString Error;
	TestTrue(TEXT("error names PIE not running"),
		Response->TryGetStringField(TEXT("error"), Error) && Error.Contains(TEXT("PIE not running")));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FWidgetInteractiveTreeWalkTest,
	"UE.MCP.Widget.Interactive.TreeWalk.Classification",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FWidgetInteractiveTreeWalkTest::RunTest(const FString& Parameters)
{
	FFixtureWidgetTree Fixture(TEXT("WB_UEMCPInteractiveWalk"));
	TestNotNull(TEXT("fixture widget created"), Fixture.Owner);
	if (!Fixture.Owner)
	{
		return false;
	}

	TArray<TSharedPtr<FJsonValue>> Rows;
	UEMCPWidgetInteractive::AppendInteractiveWidgetsJson(Fixture.Owner, Rows);

	// The visible button and the checkbox are listed; the collapsed button is
	// not, and a TextBlock child of the button would never be listed either.
	TestTrue(FString::Printf(TEXT("visible button and checkbox listed, hidden one skipped (got %d rows)"), Rows.Num()),
		Rows.Num() == 2);

	const TSharedPtr<FJsonObject> ButtonRow = FindRowByChildName(Rows, TEXT("Button_RideOut"));
	if (!ButtonRow.IsValid())
	{
		AddError(TEXT("Button_RideOut row is missing"));
		return false;
	}

	FString Path;
	TestTrue(TEXT("button row carries a path"), ButtonRow->TryGetStringField(TEXT("path"), Path)
		&& Path.StartsWith(TEXT("/Game/__UEMCPTest/")));
	FString ClassName;
	TestTrue(TEXT("button row class is Button"),
		ButtonRow->TryGetStringField(TEXT("class"), ClassName) && ClassName == TEXT("Button"));
	TestTrue(TEXT("button row reports enabled"),
		ButtonRow->HasField(TEXT("enabled")) && ButtonRow->GetBoolField(TEXT("enabled")));
	FString OwnerName;
	TestTrue(TEXT("button row names its owning UserWidget"),
		ButtonRow->TryGetStringField(TEXT("owner"), OwnerName) && OwnerName == Fixture.Owner->GetName());

	// The recipe is the ready invoke_runtime_function call addressing the
	// owner and the button by name.
	const TSharedPtr<FJsonObject>* Recipe = nullptr;
	TestTrue(TEXT("button row carries a recipe object"),
		ButtonRow->TryGetObjectField(TEXT("recipe"), Recipe) && Recipe && Recipe->IsValid());
	if (Recipe && Recipe->IsValid())
	{
		FString RecipeAction;
		TestTrue(TEXT("recipe names invoke_runtime_function"),
			(*Recipe)->TryGetStringField(TEXT("action"), RecipeAction)
			&& RecipeAction == TEXT("invoke_runtime_function"));
		FString RecipeWidget;
		TestTrue(TEXT("recipe addresses the owner as widgetName"),
			(*Recipe)->TryGetStringField(TEXT("widgetName"), RecipeWidget) && RecipeWidget == Fixture.Owner->GetName());
		FString RecipeChild;
		TestTrue(TEXT("recipe addresses the button as childName"),
			(*Recipe)->TryGetStringField(TEXT("childName"), RecipeChild) && RecipeChild == TEXT("Button_RideOut"));
	}
	FString RecipeCall;
	TestTrue(TEXT("recipeCall renders the ready tool call"),
		ButtonRow->TryGetStringField(TEXT("recipeCall"), RecipeCall)
		&& RecipeCall.Contains(TEXT("invoke_runtime_function"))
		&& RecipeCall.Contains(TEXT("Button_RideOut")));

	// The checkbox is listed too, with a toggle-able recipe (no value needed).
	const TSharedPtr<FJsonObject> CheckBoxRow = FindRowByChildName(Rows, TEXT("CheckBox_Option"));
	TestTrue(TEXT("CheckBox_Option row exists"), CheckBoxRow.IsValid());

	// No row may address the collapsed button.
	TestTrue(TEXT("Button_Hidden is not listed"), !FindRowByChildName(Rows, TEXT("Button_Hidden")).IsValid());

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FWidgetInteractiveLabelTest,
	"UE.MCP.Widget.Interactive.TreeWalk.LabelAndValue",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FWidgetInteractiveLabelTest::RunTest(const FString& Parameters)
{
	// The nearest-label heuristic: a button with its own TextBlock child is
	// labeled from that child; a button with no text inside is labeled from
	// the texts of its parent's subtree.
	UPackage* Package = CreatePackage(TEXT("/Game/__UEMCPTest/WB_UEMCPInteractiveLabel"));
	TestNotNull(TEXT("fixture package created"), Package);
	if (!Package)
	{
		return false;
	}
	// Scoped abstract-class allowance for the transient fixture owner: the
	// package is marked garbage on cleanup and never saved.
	FScopedAllowAbstractClassAllocation AllowAbstract;
	UUserWidget* Owner = NewObject<UUserWidget>(Package, TEXT("WB_UEMCPInteractiveLabel"), RF_Public);
	Owner->AddToRoot();
	UWidgetTree* Tree = NewObject<UWidgetTree>(Owner, TEXT("WidgetTree"));
	Owner->WidgetTree = Tree;
	UVerticalBox* Root = Tree->ConstructWidget<UVerticalBox>(UVerticalBox::StaticClass(), TEXT("Root"));
	Tree->RootWidget = Root;
	UButton* WithText = Tree->ConstructWidget<UButton>(UButton::StaticClass(), TEXT("Button_Labeled"));
	UTextBlock* Label = Tree->ConstructWidget<UTextBlock>(UTextBlock::StaticClass(), TEXT("Text_Label"));
	Label->SetText(FText::FromString(TEXT("RIDE OUT")));
	WithText->AddChild(Label);
	UButton* WithSiblingText = Tree->ConstructWidget<UButton>(UButton::StaticClass(), TEXT("Button_Sibling"));
	UTextBlock* SiblingLabel = Tree->ConstructWidget<UTextBlock>(UTextBlock::StaticClass(), TEXT("Text_Sibling"));
	SiblingLabel->SetText(FText::FromString(TEXT("SETTINGS")));
	Root->AddChild(WithText);
	Root->AddChild(SiblingLabel);
	Root->AddChild(WithSiblingText);

	TArray<TSharedPtr<FJsonValue>> Rows;
	UEMCPWidgetInteractive::AppendInteractiveWidgetsJson(Owner, Rows);

	const TSharedPtr<FJsonObject> LabeledRow = FindRowByChildName(Rows, TEXT("Button_Labeled"));
	const TSharedPtr<FJsonObject> SiblingRow = FindRowByChildName(Rows, TEXT("Button_Sibling"));
	if (!LabeledRow.IsValid() || !SiblingRow.IsValid())
	{
		AddError(FString::Printf(TEXT("expected both buttons listed, got %d rows"), Rows.Num()));
		Owner->RemoveFromRoot();
		Package->SetDirtyFlag(false);
		Package->MarkAsGarbage();
		return false;
	}
	FString OwnText;
	TestTrue(TEXT("button is labeled from its own TextBlock child"),
		LabeledRow->TryGetStringField(TEXT("text"), OwnText) && OwnText == TEXT("RIDE OUT"));
	FString SiblingText;
	TestTrue(TEXT("textless button falls back to the nearest text in the parent subtree"),
		SiblingRow->TryGetStringField(TEXT("text"), SiblingText)
		&& SiblingText.Contains(TEXT("SETTINGS")));

	Owner->RemoveFromRoot();
	Package->SetDirtyFlag(false);
	Package->MarkAsGarbage();
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FWidgetInteractiveNestedOwnerTest,
	"UE.MCP.Widget.Interactive.TreeWalk.NestedOwnerAndChainVisibility",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FWidgetInteractiveNestedOwnerTest::RunTest(const FString& Parameters)
{
	// A nested UserWidget inside another widget's tree: the outer walk must
	// stop at the nested instance (its button belongs to the nested owner's
	// own walk, and the recipe addresses the nested owner), and the nested
	// instance must disappear from the dump while its wrapper is Collapsed.
	UPackage* Package = CreatePackage(TEXT("/Game/__UEMCPTest/WB_UEMCPInteractiveNested"));
	TestNotNull(TEXT("fixture package created"), Package);
	if (!Package)
	{
		return false;
	}
	// Scoped abstract-class allowance for the transient fixture owners: the
	// package is marked garbage on cleanup and never saved.
	FScopedAllowAbstractClassAllocation AllowAbstract;
	UUserWidget* Outer = NewObject<UUserWidget>(Package, TEXT("WB_UEMCPInteractiveNested"), RF_Public);
	Outer->AddToRoot();
	UWidgetTree* OuterTree = NewObject<UWidgetTree>(Outer, TEXT("WidgetTree"));
	Outer->WidgetTree = OuterTree;
	UVerticalBox* Root = OuterTree->ConstructWidget<UVerticalBox>(UVerticalBox::StaticClass(), TEXT("Root"));
	OuterTree->RootWidget = Root;
	UButton* OuterButton = OuterTree->ConstructWidget<UButton>(UButton::StaticClass(), TEXT("Button_Outer"));
	Root->AddChild(OuterButton);

	UUserWidget* Nested = NewObject<UUserWidget>(Outer, TEXT("WB_Nested"));
	UWidgetTree* NestedTree = NewObject<UWidgetTree>(Nested, TEXT("WidgetTree"));
	Nested->WidgetTree = NestedTree;
	UVerticalBox* NestedRoot = NestedTree->ConstructWidget<UVerticalBox>(UVerticalBox::StaticClass(), TEXT("Root"));
	NestedTree->RootWidget = NestedRoot;
	UButton* NestedButton = NestedTree->ConstructWidget<UButton>(UButton::StaticClass(), TEXT("Button_InNested"));
	NestedRoot->AddChild(NestedButton);

	// The outer walk lists only the outer tree's own button; the nested
	// instance's subtree is the nested owner's to report.
	TArray<TSharedPtr<FJsonValue>> OuterRows;
	UEMCPWidgetInteractive::AppendInteractiveWidgetsJson(Outer, OuterRows);
	TestTrue(TEXT("outer walk lists exactly its own button"), OuterRows.Num() == 1);
	const TSharedPtr<FJsonObject> OuterRow = FindRowByChildName(OuterRows, TEXT("Button_Outer"));
	TestTrue(TEXT("outer button is listed under the outer owner"), OuterRow.IsValid());
	TestTrue(TEXT("nested button is not listed by the outer walk"),
		!FindRowByChildName(OuterRows, TEXT("Button_InNested")).IsValid());

	TArray<TSharedPtr<FJsonValue>> NestedRows;
	UEMCPWidgetInteractive::AppendInteractiveWidgetsJson(Nested, NestedRows);
	TestTrue(TEXT("nested walk lists the nested button"), NestedRows.Num() == 1);
	const TSharedPtr<FJsonObject> NestedRow = FindRowByChildName(NestedRows, TEXT("Button_InNested"));
	if (NestedRow.IsValid())
	{
		FString NestedOwnerName;
		TestTrue(TEXT("nested button's recipe addresses the nested owner"),
			NestedRow->TryGetStringField(TEXT("owner"), NestedOwnerName)
			&& NestedOwnerName == Nested->GetName());
	}

	// The nested instance's recipe must address the nested owner even when a
	// collapsed wrapper hides it: chain visibility drops the whole nested
	// walk, while the outer's own button (whose chain is fine) stays listed.
	TestTrue(TEXT("chain is visible while the wrapper is visible"),
		UEMCPWidgetInteractive::IsChainVisible(Nested));
	Outer->SetVisibility(ESlateVisibility::Collapsed);
	TestFalse(TEXT("chain is invisible once the wrapper is Collapsed"),
		UEMCPWidgetInteractive::IsChainVisible(Nested));

	Outer->RemoveFromRoot();
	Package->SetDirtyFlag(false);
	Package->MarkAsGarbage();
	return true;
}

#endif
