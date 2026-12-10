// Interactive-widget discovery for widget.list_interactive: the tree walk
// that finds every clickable element of a live UserWidget, decides whether it
// is actually visible, and renders the ready invoke_runtime_function recipe
// for pressing it. Shared by the list_interactive_widgets handler and the
// WidgetInteractiveTests fixture tests, so everything here is inline in a
// named namespace - a unity build merges anonymous-namespace blobs across the
// translation units that include this header.
//
// Visibility is classified on the authored ESlateVisibility property, never
// on UWidget::IsVisible(): without a realized Slate widget (headless run, or
// a widget whose tree was never painted) IsVisible() answers false for
// everything, which would hide every row instead of the hidden ones.

#pragma once

#include "CoreMinimal.h"
#include "Blueprint/UserWidget.h"
#include "Blueprint/WidgetTree.h"
#include "Components/Button.h"
#include "Components/CheckBox.h"
#include "Components/ComboBoxString.h"
#include "Components/EditableText.h"
#include "Components/EditableTextBox.h"
#include "Components/MultiLineEditableText.h"
#include "Components/MultiLineEditableTextBox.h"
#include "Components/PanelWidget.h"
#include "Components/RichTextBlock.h"
#include "Components/Slider.h"
#include "Components/SpinBox.h"
#include "Components/TextBlock.h"
#include "Components/Widget.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "UObject/StructOnScope.h"
#include "UObject/UnrealType.h"

namespace UEMCPWidgetInteractive
{
	// Custom Blueprint buttons can implement this press/release contract without a UButton.
	struct FCustomButtonClick
	{
		static inline const FName FunctionName{TEXT("SetIsDown")};

		UFunction* Function = nullptr;
		const FBoolProperty* NewValue = nullptr;
		const FBoolProperty* GenerateEvent = nullptr;
		const FIntProperty* PointerIndex = nullptr;
		const FBoolProperty* Processed = nullptr;

		static FCustomButtonClick Find(const UUserWidget* Widget)
		{
			FCustomButtonClick Click;
			UFunction* Function = Widget->FindFunction(FunctionName);
			if (Function && Function->NumParms == 4)
			{
				Click.Function = Function;
				Click.NewValue = FindFProperty<FBoolProperty>(Function, TEXT("NewValue"));
				Click.GenerateEvent = FindFProperty<FBoolProperty>(Function, TEXT("GenerateEvent"));
				Click.PointerIndex = FindFProperty<FIntProperty>(Function, TEXT("PointerIndex"));
				Click.Processed = FindFProperty<FBoolProperty>(Function, TEXT("Processed"));
			}
			return Click;
		}

		bool IsSupported() const
		{
			return NewValue && GenerateEvent && PointerIndex && Processed
				&& NewValue->HasAnyPropertyFlags(CPF_Parm) && !NewValue->HasAnyPropertyFlags(CPF_OutParm)
				&& GenerateEvent->HasAnyPropertyFlags(CPF_Parm) && !GenerateEvent->HasAnyPropertyFlags(CPF_OutParm)
				&& PointerIndex->HasAnyPropertyFlags(CPF_Parm) && !PointerIndex->HasAnyPropertyFlags(CPF_OutParm)
				&& Processed->HasAllPropertyFlags(CPF_Parm | CPF_OutParm);
		}

		bool Send(UUserWidget* Widget, bool bDown) const
		{
			FStructOnScope Parameters(Function);
			uint8* Memory = Parameters.GetStructMemory();
			NewValue->SetPropertyValue_InContainer(Memory, bDown);
			GenerateEvent->SetPropertyValue_InContainer(Memory, true);
			PointerIndex->SetPropertyValue_InContainer(Memory, 0);
			Widget->ProcessEvent(Function, Memory);
			return Processed->GetPropertyValue_InContainer(Memory);
		}
	};

	/** One clickable widget, together with the UserWidget a press recipe addresses. */
	struct FInteractiveHit
	{
		UWidget* Widget = nullptr;
		UUserWidget* Owner = nullptr;
	};

	/** Authored visibility: Collapsed and Hidden mean the element is not on screen. */
	inline bool IsSelfVisible(const UWidget* Widget)
	{
		if (!Widget) return false;
		const ESlateVisibility Visibility = Widget->GetVisibility();
		return Visibility != ESlateVisibility::Collapsed && Visibility != ESlateVisibility::Hidden;
	}

	/** Nearest owning UserWidget above the widget's outer chain, or null for
	 *  a widget that belongs to no UserWidget instance. */
	inline UUserWidget* FindOwnerUserWidget(const UWidget* Widget)
	{
		const UObject* Current = Widget ? Widget->GetOuter() : nullptr;
		while (Current)
		{
			if (const UUserWidget* Owner = Cast<UUserWidget>(Current))
			{
				return const_cast<UUserWidget*>(Owner);
			}
			Current = Current->GetOuter();
		}
		return nullptr;
	}

	/** Whether Widget and every wrapper above it shows on screen. The walk
	 *  goes up the panel chain to the tree root, then continues through the
	 *  owning UserWidget, which is itself a widget in its parent's tree. A
	 *  UserWidget whose own parent chain is empty ends the walk: it sits in
	 *  the viewport, in a world, or is a detached instance, and nothing above
	 *  it can hide it. A cap guards against a malformed outer cycle. */
	inline bool IsChainVisible(const UWidget* Widget)
	{
		const UWidget* Current = Widget;
		for (int32 Guard = 0; Current && Guard < 64; ++Guard)
		{
			if (!IsSelfVisible(Current)) return false;
			if (const UWidget* Parent = Current->GetParent())
			{
				Current = Parent;
				continue;
			}
			Current = FindOwnerUserWidget(Current);
		}
		return true;
	}

	/** Widget classes invoke_runtime_function can press, matching the child
	 *  simulation that executes the recipes: buttons, checkboxes, sliders,
	 *  spin boxes, text entry and combo boxes. Anything else would produce a
	 *  recipe the bridge refuses to run, so it is not listed. */
	inline bool IsInteractiveClass(const UWidget* Widget)
	{
		return Widget && (Cast<UButton>(Widget) || Cast<UCheckBox>(Widget) || Cast<USlider>(Widget)
			|| Cast<USpinBox>(Widget) || Cast<UEditableText>(Widget) || Cast<UEditableTextBox>(Widget)
			|| Cast<UMultiLineEditableText>(Widget) || Cast<UMultiLineEditableTextBox>(Widget)
			|| Cast<UComboBoxString>(Widget));
	}

	/** Collapses whitespace runs to single spaces so labels picked up from
	 *  markup text stay readable. */
	inline FString CollapseWhitespace(const FString& Text)
	{
		FString Out;
		bool bPendingSpace = false;
		for (const TCHAR& Ch : Text)
		{
			if (Ch == TEXT(' ') || Ch == TEXT('\t') || Ch == TEXT('\n') || Ch == TEXT('\r'))
			{
				bPendingSpace = !Out.IsEmpty();
				continue;
			}
			if (bPendingSpace) Out += TEXT(' ');
			bPendingSpace = false;
			Out += Ch;
		}
		return Out;
	}

	inline void AppendWidgetText(const UWidget* Widget, TArray<FString>& Out)
	{
		FString Text;
		if (const UTextBlock* TextBlock = Cast<UTextBlock>(Widget))
		{
			Text = TextBlock->GetText().ToString();
		}
		else if (const URichTextBlock* Rich = Cast<URichTextBlock>(Widget))
		{
			Text = Rich->GetText().ToString();
		}
		else
		{
			return;
		}
		Text = CollapseWhitespace(Text.TrimStartAndEnd());
		if (!Text.IsEmpty())
		{
			Out.AddUnique(Text);
		}
	}

	/** Depth-limited collection of readable texts under Start, stopping once
	 *  two are gathered. Skips anything off screen, nested UserWidget
	 *  subtrees (their texts label the nested widget's own rows), and other
	 *  interactive widgets than OwnerRow (their texts label those rows). */
	inline void CollectSubtreeTexts(const UWidget* Start, int32 Depth, const UWidget* OwnerRow, TArray<FString>& Out,
		bool bReadNestedLabels = false)
	{
		if (!Start || Depth < 0 || Out.Num() >= 2) return;
		if (const UUserWidget* Nested = Cast<UUserWidget>(Start))
		{
			if ((Start == OwnerRow || (bReadNestedLabels && !FCustomButtonClick::Find(Nested).IsSupported()))
				&& Nested->WidgetTree)
			{
				CollectSubtreeTexts(Nested->WidgetTree->RootWidget, Depth - 1, OwnerRow, Out, true);
			}
			return;
		}
		AppendWidgetText(Start, Out);
		const UPanelWidget* Panel = Cast<UPanelWidget>(Start);
		if (!Panel || Depth == 0) return;
		for (int32 Index = 0; Index < Panel->GetChildrenCount() && Out.Num() < 2; ++Index)
		{
			const UWidget* Child = Panel->GetChildAt(Index);
			if (!IsSelfVisible(Child)) continue;
			if (Child != OwnerRow && IsInteractiveClass(Child)) continue;
			CollectSubtreeTexts(Child, Depth - 1, OwnerRow, Out, bReadNestedLabels);
		}
	}

	/** A human label for the row: up to two texts from the widget's own
	 *  subtree, falling back to its parent's subtree (a bare button next to a
	 *  TextBlock caption), joined with " / " and truncated. */
	inline FString NearestLabelText(const UWidget* Widget)
	{
		TArray<FString> Texts;
		CollectSubtreeTexts(Widget, Cast<UUserWidget>(Widget) ? 8 : 4, Widget, Texts);
		if (Texts.Num() == 0)
		{
			if (const UWidget* Parent = Widget ? Widget->GetParent() : nullptr)
			{
				CollectSubtreeTexts(Parent, 4, Widget, Texts);
			}
		}
		if (Texts.Num() == 0) return FString();

		FString Joined = FString::Join(Texts, TEXT(" / "));
		if (Joined.Len() > 120)
		{
			Joined = Joined.Left(117) + TEXT("...");
		}
		return Joined;
	}

	/** The JSON object carrying the invoke_runtime_function call that presses
	 *  Hit: the owning UserWidget by name, the child by name, and the child's
	 *  current state as `value` where the simulation expects one (slider and
	 *  spin box position, text entry content, selected combo option). */
	inline TSharedPtr<FJsonObject> BuildRecipe(const FInteractiveHit& Hit, int32 PIEInstance)
	{
		TSharedPtr<FJsonObject> Recipe = MakeShared<FJsonObject>();
		Recipe->SetStringField(TEXT("action"), TEXT("invoke_runtime_function"));
		Recipe->SetStringField(TEXT("widgetName"), Hit.Owner ? Hit.Owner->GetName() : FString());
		if (Hit.Widget == Hit.Owner)
		{
			Recipe->SetStringField(TEXT("functionName"), FCustomButtonClick::FunctionName.ToString());
		}
		else
		{
			Recipe->SetStringField(TEXT("childName"), Hit.Widget->GetName());
		}
		if (PIEInstance != INDEX_NONE)
		{
			Recipe->SetNumberField(TEXT("pieInstance"), PIEInstance);
		}

		TSharedPtr<FJsonValue> Value;
		if (const USlider* Slider = Cast<USlider>(Hit.Widget))
		{
			Value = MakeShared<FJsonValueNumber>(Slider->GetValue());
		}
		else if (const USpinBox* SpinBox = Cast<USpinBox>(Hit.Widget))
		{
			Value = MakeShared<FJsonValueNumber>(SpinBox->GetValue());
		}
		else if (const UEditableText* Editable = Cast<UEditableText>(Hit.Widget))
		{
			Value = MakeShared<FJsonValueString>(Editable->GetText().ToString());
		}
		else if (const UEditableTextBox* EditableBox = Cast<UEditableTextBox>(Hit.Widget))
		{
			Value = MakeShared<FJsonValueString>(EditableBox->GetText().ToString());
		}
		else if (const UMultiLineEditableText* MultiLine = Cast<UMultiLineEditableText>(Hit.Widget))
		{
			Value = MakeShared<FJsonValueString>(MultiLine->GetText().ToString());
		}
		else if (const UMultiLineEditableTextBox* MultiLineBox = Cast<UMultiLineEditableTextBox>(Hit.Widget))
		{
			Value = MakeShared<FJsonValueString>(MultiLineBox->GetText().ToString());
		}
		else if (const UComboBoxString* Combo = Cast<UComboBoxString>(Hit.Widget))
		{
			const FString Selected = Combo->GetSelectedOption();
			if (!Selected.IsEmpty())
			{
				Value = MakeShared<FJsonValueString>(Selected);
			}
		}
		if (Value.IsValid())
		{
			Recipe->SetField(TEXT("value"), Value);
		}
		return Recipe;
	}

	/** Renders the recipe as the ready tool call a client can paste, with the
	 *  same fields the structured recipe carries. */
	inline FString RenderRecipeCall(const TSharedPtr<FJsonObject>& Recipe)
	{
		if (!Recipe.IsValid()) return FString();
		auto Quoted = [](const FString& Text)
		{
			FString Escaped = Text.Replace(TEXT("\\"), TEXT("\\\\")).Replace(TEXT("\""), TEXT("\\\""));
			return FString::Printf(TEXT("\"%s\""), *Escaped);
		};
		FString Call = FString::Printf(TEXT("widget(action=%s, widgetName=%s"),
			*Quoted(Recipe->GetStringField(TEXT("action"))),
			*Quoted(Recipe->GetStringField(TEXT("widgetName"))));
		FString Field;
		if (Recipe->TryGetStringField(TEXT("childName"), Field))
		{
			Call += FString::Printf(TEXT(", childName=%s"), *Quoted(Field));
		}
		if (Recipe->TryGetStringField(TEXT("functionName"), Field))
		{
			Call += FString::Printf(TEXT(", functionName=%s"), *Quoted(Field));
		}
		int32 PIEInstance = INDEX_NONE;
		if (Recipe->TryGetNumberField(TEXT("pieInstance"), PIEInstance))
		{
			Call += FString::Printf(TEXT(", pieInstance=%d"), PIEInstance);
		}
		if (const TSharedPtr<FJsonValue>* Value = Recipe->Values.Find(TEXT("value")))
		{
			if ((*Value)->Type == EJson::Number)
			{
				Call += FString::Printf(TEXT(", value=%s"), *FString::SanitizeFloat((*Value)->AsNumber()));
			}
			else if ((*Value)->Type == EJson::String)
			{
				Call += FString::Printf(TEXT(", value=%s"), *Quoted((*Value)->AsString()));
			}
		}
		Call += TEXT(")");
		return Call;
	}

	inline TSharedPtr<FJsonObject> SerializeInteractiveHit(const FInteractiveHit& Hit, int32 PIEInstance = INDEX_NONE)
	{
		TSharedPtr<FJsonObject> Row = MakeShared<FJsonObject>();
		Row->SetStringField(TEXT("path"), Hit.Widget->GetPathName());
		Row->SetStringField(TEXT("name"), Hit.Widget->GetName());
		Row->SetStringField(TEXT("class"), Hit.Widget->GetClass()->GetName());
		Row->SetStringField(TEXT("owner"), Hit.Owner ? Hit.Owner->GetName() : FString());
		const FString Text = NearestLabelText(Hit.Widget);
		if (!Text.IsEmpty())
		{
			Row->SetStringField(TEXT("text"), Text);
		}
		Row->SetBoolField(TEXT("enabled"), Hit.Widget->GetIsEnabled());
		const TSharedPtr<FJsonObject> Recipe = BuildRecipe(Hit, PIEInstance);
		Row->SetObjectField(TEXT("recipe"), Recipe);
		Row->SetStringField(TEXT("recipeCall"), RenderRecipeCall(Recipe));
		return Row;
	}

	/** Every clickable element of Owner's own widget tree, top-most first and
	 *  skipping hidden subtrees. A nested UserWidget instance ends this walk:
	 *  its subtree is reported by the nested owner's own pass, so each row's
	 *  recipe addresses the UserWidget that actually contains the child. */
	inline void CollectInteractiveWidgets(UUserWidget* Owner, TArray<FInteractiveHit>& Out)
	{
		if (!IsValid(Owner) || !IsChainVisible(Owner)) return;
		if (FCustomButtonClick::Find(Owner).IsSupported())
		{
			Out.Add({ Owner, Owner });
		}
		if (!Owner->WidgetTree) return;
		const UWidget* Root = Owner->WidgetTree->RootWidget;
		if (!Root) return;

		// Iterative walk with an explicit stack: children after the node, so
		// rows come out top-most first before the handler sorts by path.
		TArray<const UWidget*> Pending;
		Pending.Push(Root);
		while (Pending.Num() > 0)
		{
			const UWidget* Node = Pending.Pop();
			if (!Node || !IsSelfVisible(Node)) continue;
			if (const UUserWidget* Nested = Cast<UUserWidget>(Node))
			{
				if (Nested != Owner) continue;
			}
			if (IsInteractiveClass(Node))
			{
				Out.Add({ const_cast<UWidget*>(Node), Owner });
			}
			if (const UPanelWidget* Panel = Cast<UPanelWidget>(Node))
			{
				for (int32 Index = 0; Index < Panel->GetChildrenCount(); ++Index)
				{
					if (const UWidget* Child = Panel->GetChildAt(Index))
					{
						Pending.Push(Child);
					}
				}
			}
		}
	}

	/** Serializes every clickable element of one UserWidget into Rows. The
	 *  whole widget is dropped when anything above it hides it. */
	inline void AppendInteractiveWidgetsJson(UUserWidget* Owner, TArray<TSharedPtr<FJsonValue>>& Rows)
	{
		TArray<FInteractiveHit> Hits;
		CollectInteractiveWidgets(Owner, Hits);
		for (const FInteractiveHit& Hit : Hits)
		{
			Rows.Add(MakeShared<FJsonValueObject>(SerializeInteractiveHit(Hit)));
		}
	}
}
