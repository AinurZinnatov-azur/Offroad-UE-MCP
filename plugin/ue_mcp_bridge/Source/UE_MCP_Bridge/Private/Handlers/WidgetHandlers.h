#pragma once

#include "CoreMinimal.h"
#include "Dom/JsonValue.h"
#include "Dom/JsonObject.h"
#include "Misc/Guid.h"
#include "Components/Widget.h"
#include <type_traits>

// ── Widget variable GUID metadata (#728, #799) ───────────────────────────────
// UWidgetBlueprint keeps a WidgetVariableNameToGuidMap so external references
// survive a widget rename. The WidgetBlueprintCompiler checks it both ways:
// every widget variable must own a GUID, and every GUID must still name a live
// variable. Registering an entry without ever dropping it leaves the map
// pointing at names nothing answers to, and the next compile of that asset
// raises "Variable [X] was deleted but still has a GUID referenced by
// WidgetBlueprint [Y]" and keeps raising it on every later compile.
//
// The map is editor-only data whose presence has moved around across engine
// versions, so it is detected at compile time here rather than tracked with a
// hand-maintained version window.
namespace MCPWidgetGuidMap
{
	template <typename T, typename = void>
	struct THasMap : std::false_type {};

	template <typename T>
	struct THasMap<T, std::void_t<decltype(T::WidgetVariableNameToGuidMap)>> : std::true_type {};

	/** Give a widget/animation variable a GUID entry when it has none. */
	template <typename TWidgetBP>
	void Register(TWidgetBP* WidgetBP, const FName& VariableName)
	{
		if constexpr (THasMap<TWidgetBP>::value)
		{
			if (WidgetBP && !VariableName.IsNone() && !WidgetBP->WidgetVariableNameToGuidMap.Contains(VariableName))
			{
				WidgetBP->WidgetVariableNameToGuidMap.Add(VariableName, FGuid::NewGuid());
			}
		}
	}

	/**
	 * Drop every entry whose name no longer resolves to a widget in the tree,
	 * an animation, or a blueprint variable. Returns how many were dropped.
	 * This is the set the compiler builds when it validates the map, so an
	 * entry outside it is dead metadata by definition.
	 */
	template <typename TWidgetBP>
	int32 PruneStale(TWidgetBP* WidgetBP)
	{
		if constexpr (THasMap<TWidgetBP>::value)
		{
			if (!WidgetBP) return 0;

			TSet<FName> Live;
			if (WidgetBP->WidgetTree)
			{
				WidgetBP->WidgetTree->ForEachWidget([&Live](UWidget* Widget)
				{
					if (Widget) Live.Add(Widget->GetFName());
				});
			}
			for (const auto& Animation : WidgetBP->Animations)
			{
				if (Animation) Live.Add(Animation->GetFName());
			}
			for (const auto& Variable : WidgetBP->NewVariables)
			{
				Live.Add(Variable.VarName);
			}

			TArray<FName> Stale;
			for (const auto& Entry : WidgetBP->WidgetVariableNameToGuidMap)
			{
				if (!Live.Contains(Entry.Key)) Stale.Add(Entry.Key);
			}
			for (const FName& Name : Stale)
			{
				WidgetBP->WidgetVariableNameToGuidMap.Remove(Name);
			}
			return Stale.Num();
		}
		else
		{
			return 0;
		}
	}
}

class FWidgetHandlers
{
public:
	static void RegisterHandlers(class FMCPHandlerRegistry& Registry);

private:
	static TSharedPtr<FJsonValue> ListWidgetBlueprints(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> CreateWidgetBlueprint(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ReadWidgetTree(const TSharedPtr<FJsonObject>& Params);
	// Extract an authored designer subtree into a new or empty WidgetBlueprint.
	// The implementation uses UMG's clipboard serializer so editable widget
	// properties, hierarchy, and internal panel slot data stay intact.
	static TSharedPtr<FJsonValue> ExtractWidgetSubtree(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> CaptureWidget(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> CreateEditorUtilityWidget(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> CreateEditorUtilityBlueprint(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> GetWidgetProperties(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> GetWidgetFullProperties(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ListWidgetBindings(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ClearWidgetBinding(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> SetWidgetProperty(const TSharedPtr<FJsonObject>& Params);
	// #563: set a full/nested style struct (FButtonStyle, FEditableTextBoxStyle,
	// FSlateFontInfo, ...) on a widget from JSON, and a bulk multi-widget variant.
	static TSharedPtr<FJsonValue> SetWidgetStyle(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> BulkSetWidgetProperties(const TSharedPtr<FJsonObject>& Params);
	// #635/#21: reorder a widget among its parent panel's children by index.
	static TSharedPtr<FJsonValue> ReorderChild(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ReadWidgetAnimations(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> RunEditorUtilityWidget(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> RunEditorUtilityBlueprint(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> AddWidget(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> RemoveWidget(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> MoveWidget(const TSharedPtr<FJsonObject>& Params);
	// #365: root-widget swap + "Wrap With" container insertion. Required to
	// reshape an existing WBP root without rebuilding the whole tree.
	static TSharedPtr<FJsonValue> SetRoot(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> WrapRoot(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ListWidgetClasses(const TSharedPtr<FJsonObject>& Params);

	// Runtime (PIE) widget inspection (#160)
	static TSharedPtr<FJsonValue> ListRuntimeWidgets(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> GetRuntimeWidget(const TSharedPtr<FJsonObject>& Params);
	// Read selected reflected properties from every matching live widget instance.
	// Unlike GetRuntimeWidget, this never silently selects the first class match.
	static TSharedPtr<FJsonValue> InspectRuntimeInstances(const TSharedPtr<FJsonObject>& Params);
	// List every visible clickable element of the live UI (buttons, checkboxes,
	// sliders, text entry, combo boxes) with the ready invoke_runtime_function
	// recipe that presses it.
	static TSharedPtr<FJsonValue> ListInteractiveWidgets(const TSharedPtr<FJsonObject>& Params);
	// #161: Runtime delegate inspection
	static TSharedPtr<FJsonValue> GetRuntimeDelegates(const TSharedPtr<FJsonObject>& Params);
	// #602: instantiate a WidgetBlueprint into the live PIE viewport.
	static TSharedPtr<FJsonValue> AddWidgetToViewport(const TSharedPtr<FJsonObject>& Params);
	// #559: fire a UFUNCTION / button click on a live PIE UUserWidget.
	static TSharedPtr<FJsonValue> InvokeRuntimeWidgetFunction(const TSharedPtr<FJsonObject>& Params);
	// #812: drive an interactive child of a live PIE widget (button, checkbox,
	// slider, spin box, text entry, combo box) and broadcast the delegate the
	// real interaction fires. Returns an error value on failure, otherwise an
	// unset pointer with the interaction record written into OutInfo.
	// Implemented in WidgetHandlers_Interaction.cpp.
	static TSharedPtr<FJsonValue> SimulateRuntimeChildInteraction(
		class UWidget* Target,
		const TSharedPtr<FJsonObject>& Params,
		const TSharedPtr<FJsonObject>& OutInfo);

	// Helper: recursively search for a widget by name in the tree
	static class UWidget* FindWidgetByNameRecursive(class UWidget* Root, const FString& WidgetName);
};
