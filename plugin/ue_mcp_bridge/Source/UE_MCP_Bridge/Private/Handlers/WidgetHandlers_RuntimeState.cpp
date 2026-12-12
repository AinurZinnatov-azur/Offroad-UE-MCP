#include "WidgetHandlers.h"

#include "HandlerUtils.h"
#include "Handlers/WidgetInteractiveHelpers_Internal.h"
#include "JsonSerializer.h"
#include "Blueprint/UserWidget.h"
#include "Blueprint/WidgetTree.h"
#include "Components/Widget.h"
#include "EdGraphSchema_K2.h"
#include "Engine/Blueprint.h"
#include "K2Node_CallFunction.h"
#include "K2Node_VariableGet.h"
#include "Widgets/SWidget.h"
#include "Framework/Application/SlateApplication.h"
#include "Widgets/SWindow.h"
#include "Layout/WidgetPath.h"
#include "Engine/LocalPlayer.h"
#include "Engine/World.h"
#include "GameFramework/PlayerController.h"
#include "GameFramework/PlayerState.h"
#include "UObject/UObjectIterator.h"
#include "UObject/UnrealType.h"

namespace WidgetRuntimeState
{
	static TArray<FString> ReadStringArray(const TSharedPtr<FJsonObject>& Params, const TCHAR* FieldName)
	{
		TArray<FString> Result;
		const TArray<TSharedPtr<FJsonValue>>* Values = nullptr;
		if (!Params.IsValid() || !Params->TryGetArrayField(FieldName, Values) || !Values)
		{
			return Result;
		}
		for (const TSharedPtr<FJsonValue>& Value : *Values)
		{
			FString StringValue;
			if (Value.IsValid() && Value->TryGetString(StringValue) && !StringValue.IsEmpty())
			{
				Result.AddUnique(StringValue);
			}
		}
		return Result;
	}

	static FString BuildHierarchyPath(const UWidget* Widget)
	{
		TArray<FString> Segments;
		for (const UWidget* Current = Widget; Current; Current = Current->GetParent())
		{
			Segments.Insert(Current->GetName(), 0);
		}
		return FString::Join(Segments, TEXT("/"));
	}

	/** A widget queued for serialization, with its hierarchy path resolved once. */
	struct FInspectNode
	{
		UWidget* Widget = nullptr;
		FString HierarchyPath;
	};

	static TSharedPtr<FJsonObject> SerializeWidgetNode(const FInspectNode& Target, const TArray<FString>& PropertyNames, bool bDiagnose)
	{
		UWidget* Widget = Target.Widget;
		TSharedPtr<FJsonObject> Node = MakeShared<FJsonObject>();
		Node->SetStringField(TEXT("name"), Widget->GetName());
		Node->SetStringField(TEXT("class"), Widget->GetClass()->GetPathName());
		Node->SetStringField(TEXT("path"), Widget->GetPathName());
		Node->SetStringField(TEXT("outerPath"), GetPathNameSafe(Widget->GetOuter()));
		Node->SetStringField(TEXT("hierarchyPath"), Target.HierarchyPath);

		TSharedPtr<FJsonObject> Properties = MakeShared<FJsonObject>();
		TArray<TSharedPtr<FJsonValue>> MissingProperties;
		for (const FString& PropertyName : PropertyNames)
		{
			FProperty* Property = Widget->GetClass()->FindPropertyByName(FName(*PropertyName));
			if (!Property)
			{
				MissingProperties.Add(MakeShared<FJsonValueString>(PropertyName));
				continue;
			}
			Properties->SetField(PropertyName, FMCPJsonSerializer::SerializeObjectProperty(Widget, Property));
		}
		Node->SetObjectField(TEXT("properties"), Properties);
		if (bDiagnose)
		{
			Node->SetStringField(TEXT("visibilityBinding"), Widget->VisibilityDelegate.GetFunctionName().ToString());
			Node->SetStringField(TEXT("enabledBinding"), Widget->bIsEnabledDelegate.GetFunctionName().ToString());
			// Observe the live Slate chain without constructing missing widgets.
			const TSharedPtr<SWidget> Slate = Widget->GetCachedWidget();
			Node->SetBoolField(TEXT("hasSlate"), Slate.IsValid());
			TArray<TSharedPtr<FJsonValue>> Blockers;
			int32 Depth = 0;
			for (auto Cursor = Slate; Cursor.IsValid(); ++Depth, Cursor = Cursor->GetParentWidget())
			{
				const EVisibility Visibility = Cursor->GetVisibility();
				const bool bHit = Depth ? Visibility.AreChildrenHitTestVisible() : Visibility.IsHitTestVisible();
				if (Cursor->IsEnabled() && Visibility.IsVisible() && bHit) continue;
				auto Row = MakeShared<FJsonObject>();
				Row->SetNumberField(TEXT("depth"), Depth);
				Row->SetStringField(TEXT("type"), Cursor->GetTypeAsString());
				Row->SetBoolField(TEXT("enabled"), Cursor->IsEnabled());
				Row->SetStringField(TEXT("visibility"), Visibility.ToString());
				Row->SetBoolField(TEXT("hitTest"), bHit);
				Blockers.Add(MCPResult(Row));
			}
			Node->SetArrayField(TEXT("blockers"), Blockers);
			if (Slate.IsValid() && FSlateApplication::IsInitialized())
			{
				auto& App = FSlateApplication::Get();
				const auto Window = App.FindWidgetWindow(Slate.ToSharedRef());
				Node->SetBoolField(TEXT("hasWindow"), Window.IsValid());
				const FGeometry& Geometry = Slate->GetCachedGeometry();
				if (Window && Geometry.GetLocalSize().GetMin() > 0)
				{
					const FVector2D Center = Geometry.LocalToAbsolute(Geometry.GetLocalSize() * 0.5f);
					const FWidgetPath Hit = App.LocateWindowUnderMouse(Center, {Window.ToSharedRef()}, false, 0);
					if (Hit.IsValid())
					{
						Node->SetBoolField(TEXT("centerHit"), Hit.ContainsWidget(Slate.Get()));
						Node->SetStringField(TEXT("centerTarget"), Hit.GetLastWidget()->GetTypeAsString());
					}
				}
			}
		}
		if (MissingProperties.Num() > 0)
		{
			Node->SetArrayField(TEXT("missingProperties"), MissingProperties);
		}
		return Node;
	}

	static bool MatchesChildFilter(const UWidget* Widget, const FString& ChildName, const FString& ChildClassFilter)
	{
		if (!ChildName.IsEmpty() && Widget->GetName() != ChildName)
		{
			return false;
		}
		return ChildClassFilter.IsEmpty()
			|| Widget->GetClass()->GetName().Contains(ChildClassFilter, ESearchCase::IgnoreCase);
	}

	// Report only direct graph links. A call node is a possible writer, never proof it ran.
	static TSharedPtr<FJsonObject> InspectDirectWriters(UClass* WidgetClass, const FString& Child)
	{
		auto Result = MakeShared<FJsonObject>();
		TArray<TSharedPtr<FJsonValue>> Writers;
		int32 GraphCount = 0;
		int32 Found = 0;
		for (UClass* Owner = WidgetClass; Owner; Owner = Owner->GetSuperClass())
		{
			const auto* BP = Cast<UBlueprint>(Owner->ClassGeneratedBy);
			if (!BP) continue;
			TArray<UEdGraph*> Graphs;
			BP->GetAllGraphs(Graphs);
			for (const UEdGraph* Graph : Graphs)
			{
				if (!Graph) continue;
				++GraphCount;
				for (UEdGraphNode* GraphNode : Graph->Nodes)
				{
					const auto* Call = Cast<UK2Node_CallFunction>(GraphNode);
					if (!Call) continue;
					const FName Setter = Call->FunctionReference.GetMemberName();
					if (Setter != TEXT("SetVisibility") && Setter != TEXT("SetIsEnabled")) continue;
					const auto* Target = Call->FindPin(UEdGraphSchema_K2::PN_Self, EGPD_Input);
					if (!Target) continue;
					for (const auto* Link : Target->LinkedTo)
					{
						const auto* Getter = Link ? Cast<UK2Node_VariableGet>(Link->GetOwningNode()) : nullptr;
						if (!Getter || Getter->GetVarNameString() != Child) continue;
						if (++Found > 32) break;
						auto Row = MakeShared<FJsonObject>();
						Row->SetStringField(TEXT("asset"), BP->GetPathName());
						Row->SetStringField(TEXT("graph"), Graph->GetName());
						Row->SetStringField(TEXT("node"), Call->NodeGuid.ToString());
						Row->SetStringField(TEXT("setter"), Setter.ToString());
						Writers.Add(MCPResult(Row));
						break;
					}
				}
			}
		}
		Result->SetNumberField(TEXT("graphs"), GraphCount);
		Result->SetNumberField(TEXT("total"), Found);
		Result->SetArrayField(TEXT("possibleWriters"), Writers);
		return Result;
	}

	static int32 ResolvePIEInstance(const UWorld* World)
	{
		if (!GEngine || !World) return INDEX_NONE;
		for (const FWorldContext& Context : GEngine->GetWorldContexts())
		{
			if (Context.World() == World) return Context.PIEInstance;
		}
		return INDEX_NONE;
	}
}

TSharedPtr<FJsonValue> FWidgetHandlers::InspectRuntimeInstances(const TSharedPtr<FJsonObject>& Params)
{
	MCP_CHECK_GAME_THREAD();
	using namespace WidgetRuntimeState;

	// "auto" (and an explicit editor scope) resolve to the editor world when no
	// session is running. Editor Utility Widgets live in that world, so without
	// this guard a query made before PIE started would answer with editor-side
	// instances and label them with a PIE net mode. Refuse anything that is not
	// a live play world instead.
	UWorld* World = ResolveWorldFromParams(Params, TEXT("pie"));
	if (!World || (World->WorldType != EWorldType::PIE && World->WorldType != EWorldType::Game))
	{
		return MCPError(TEXT("No live PIE/Game world. Runtime widget inspection reads a running session only: start PIE, or pass a pieInstance that exists."));
	}

	const FString WidgetName = OptionalString(Params, TEXT("widgetName"));
	const FString ClassFilter = OptionalString(Params, TEXT("classFilter"));
	if (WidgetName.IsEmpty() && ClassFilter.IsEmpty())
	{
		return MCPError(TEXT("Provide widgetName (exact instance name) or classFilter (class-name substring)."));
	}

	const bool bViewportOnly = OptionalBool(Params, TEXT("viewportOnly"), false);
	const FString ChildName = OptionalString(Params, TEXT("childName"));
	const FString ChildClassFilter = OptionalString(Params, TEXT("childClassFilter"));
	// A child filter only ever selects subtree nodes, so passing one without
	// includeSubtree used to return the root node alone and look like "no child
	// matched". Treat either filter as an implicit request for the subtree.
	const bool bIncludeSubtree = OptionalBool(Params, TEXT("includeSubtree"), false)
		|| !ChildName.IsEmpty() || !ChildClassFilter.IsEmpty();
	const int32 MaxInstances = FMath::Clamp(OptionalInt(Params, TEXT("maxInstances"), 100), 1, 500);
	const int32 MaxNodesPerInstance = FMath::Clamp(OptionalInt(Params, TEXT("maxNodesPerInstance"), 250), 1, 2000);
	const TArray<FString> PropertyNames = ReadStringArray(Params, TEXT("propertyNames"));

	TArray<UUserWidget*> Matches;
	for (TObjectIterator<UUserWidget> It; It; ++It)
	{
		UUserWidget* Widget = *It;
		if (!IsValid(Widget) || Widget->HasAnyFlags(RF_ClassDefaultObject | RF_ArchetypeObject)) continue;
		if (Widget->GetWorld() != World) continue;
		if (!WidgetName.IsEmpty() && Widget->GetName() != WidgetName) continue;
		if (!ClassFilter.IsEmpty() && !Widget->GetClass()->GetName().Contains(ClassFilter, ESearchCase::IgnoreCase)) continue;
		if (bViewportOnly && !Widget->IsInViewport()) continue;
		Matches.Add(Widget);
	}
	Matches.Sort([](const UUserWidget& A, const UUserWidget& B)
	{
		return A.GetPathName() < B.GetPathName();
	});

	const int32 TotalMatchCount = Matches.Num();
	if (Matches.Num() > MaxInstances)
	{
		Matches.SetNum(MaxInstances);
	}

	const bool bDiagnose = OptionalBool(Params, TEXT("diagnose"));
	TMap<UClass*, TSharedPtr<FJsonObject>> DirectWriters;
	TArray<TSharedPtr<FJsonValue>> InstanceResults;
	for (UUserWidget* Match : Matches)
	{
		TSharedPtr<FJsonObject> Instance = MakeShared<FJsonObject>();
		Instance->SetStringField(TEXT("name"), Match->GetName());
		Instance->SetStringField(TEXT("class"), Match->GetClass()->GetPathName());
		Instance->SetStringField(TEXT("path"), Match->GetPathName());
		Instance->SetStringField(TEXT("outerPath"), GetPathNameSafe(Match->GetOuter()));
		Instance->SetBoolField(TEXT("inViewport"), Match->IsInViewport());
		if (bDiagnose && !ChildName.IsEmpty())
		{
			auto& Direct = DirectWriters.FindOrAdd(Match->GetClass());
			if (!Direct) Direct = InspectDirectWriters(Match->GetClass(), ChildName);
			Instance->SetObjectField(TEXT("directCalls"), Direct);
		}

		if (APlayerController* OwningPlayer = Match->GetOwningPlayer())
		{
			TSharedPtr<FJsonObject> Owner = MakeShared<FJsonObject>();
			Owner->SetStringField(TEXT("name"), OwningPlayer->GetName());
			Owner->SetStringField(TEXT("path"), OwningPlayer->GetPathName());
			Owner->SetStringField(TEXT("playerStatePath"), GetPathNameSafe(OwningPlayer->PlayerState.Get()));
			if (const ULocalPlayer* LocalPlayer = OwningPlayer->GetLocalPlayer())
			{
				Owner->SetNumberField(TEXT("controllerId"), LocalPlayer->GetControllerId());
			}
			Instance->SetObjectField(TEXT("owningPlayer"), Owner);
		}

		TArray<FInspectNode> Nodes;
		Nodes.Add({ Match, BuildHierarchyPath(Match) });
		if (bIncludeSubtree && Match->WidgetTree)
		{
			Match->WidgetTree->ForEachWidget([&](UWidget* Child)
			{
				if (Child && Child != Match && MatchesChildFilter(Child, ChildName, ChildClassFilter))
				{
					Nodes.Add({ Child, BuildHierarchyPath(Child) });
				}
			});
		}
		// Nested user widgets repeat their designer names, so hierarchy paths
		// tie, and TArray::Sort is not stable: without a unique tie-break two
		// calls in one session could return the same nodes in a different order
		// and a diff of the two would report changes that never happened.
		Nodes.Sort([](const FInspectNode& A, const FInspectNode& B)
		{
			if (A.HierarchyPath != B.HierarchyPath) return A.HierarchyPath < B.HierarchyPath;
			return A.Widget->GetPathName() < B.Widget->GetPathName();
		});

		const int32 TotalNodeCount = Nodes.Num();
		if (Nodes.Num() > MaxNodesPerInstance)
		{
			Nodes.SetNum(MaxNodesPerInstance);
		}
		TArray<TSharedPtr<FJsonValue>> NodeValues;
		for (const FInspectNode& Node : Nodes)
		{
			NodeValues.Add(MakeShared<FJsonValueObject>(SerializeWidgetNode(Node, PropertyNames, bDiagnose)));
		}
		Instance->SetArrayField(TEXT("nodes"), NodeValues);
		Instance->SetNumberField(TEXT("nodeCount"), TotalNodeCount);
		Instance->SetBoolField(TEXT("nodesTruncated"), TotalNodeCount > Nodes.Num());
		InstanceResults.Add(MakeShared<FJsonValueObject>(Instance));
	}

	auto Result = MCPSuccess();
	Result->SetStringField(TEXT("worldName"), World->GetName());
	Result->SetStringField(TEXT("netMode"), DescribePIENetMode(World));
	const int32 PIEInstance = ResolvePIEInstance(World);
	if (PIEInstance != INDEX_NONE) Result->SetNumberField(TEXT("pieInstance"), PIEInstance);
	Result->SetBoolField(TEXT("includeSubtree"), bIncludeSubtree);
	Result->SetArrayField(TEXT("instances"), InstanceResults);
	Result->SetNumberField(TEXT("matchCount"), TotalMatchCount);
	Result->SetBoolField(TEXT("truncated"), TotalMatchCount > Matches.Num());
	return MCPResult(Result);
}

// ─────────────────────────────────────────────────────────────
// Clickable-widget dump for driving a live UI: every visible interactive
// element (button, checkbox, slider, spin box, text entry, combo box) with
// the ready invoke_runtime_function recipe that presses it. The walk lives
// in WidgetInteractiveHelpers_Internal.h and is exercised headless by the
// WidgetInteractiveTests fixtures; the live-owner scan is what needs PIE.
// ─────────────────────────────────────────────────────────────
TSharedPtr<FJsonValue> FWidgetHandlers::ListInteractiveWidgets(const TSharedPtr<FJsonObject>& Params)
{
	MCP_CHECK_GAME_THREAD();

	// A dump of clickable elements only means something inside a running
	// session; the editor world holds no gameplay UI. Same play-world rule as
	// inspect_runtime_instances above.
	UWorld* World = ResolveWorldFromParams(Params, TEXT("pie"));
	if (!World || (World->WorldType != EWorldType::PIE && World->WorldType != EWorldType::Game))
	{
		return MCPError(TEXT("PIE not running - start a session with editor(play_in_editor, pieAction=start) first"));
	}

	int32 MaxResults = MCPPaging::DefaultLimit;
	if (TSharedPtr<FJsonValue> Error = MCPOptionalLimit(Params, TEXT("maxResults"), MaxResults))
	{
		return Error;
	}
	int32 Offset = 0;
	if (TSharedPtr<FJsonValue> Error = MCPOptionalOffset(Params, TEXT("offset"), Offset))
	{
		return Error;
	}

	TArray<UUserWidget*> Owners;
	for (TObjectIterator<UUserWidget> It; It; ++It)
	{
		UUserWidget* Widget = *It;
		if (!IsValid(Widget) || Widget->HasAnyFlags(RF_ClassDefaultObject | RF_ArchetypeObject)) continue;
		if (Widget->GetWorld() != World) continue;
		Owners.Add(Widget);
	}
	Owners.Sort([](const UUserWidget& A, const UUserWidget& B)
	{
		return A.GetPathName() < B.GetPathName();
	});

	TArray<UEMCPWidgetInteractive::FInteractiveHit> Hits;
	for (UUserWidget* Owner : Owners)
	{
		// CollectInteractiveWidgets drops the whole widget when anything above
		// it is hidden, so an off-screen menu contributes no rows.
		UEMCPWidgetInteractive::CollectInteractiveWidgets(Owner, Hits);
	}
	Hits.Sort([](const UEMCPWidgetInteractive::FInteractiveHit& A, const UEMCPWidgetInteractive::FInteractiveHit& B)
	{
		const FString PathA = A.Widget->GetPathName();
		const FString PathB = B.Widget->GetPathName();
		if (PathA != PathB) return PathA < PathB;
		return A.Owner->GetPathName() < B.Owner->GetPathName();
	});

	const int32 TotalCount = Hits.Num();
	const int32 PIEInstance = WidgetRuntimeState::ResolvePIEInstance(World);
	TArray<TSharedPtr<FJsonValue>> Widgets;
	const int32 End = FMath::Clamp(Offset + MaxResults, 0, TotalCount);
	for (int32 Index = Offset; Index < End; ++Index)
	{
		Widgets.Add(MakeShared<FJsonValueObject>(UEMCPWidgetInteractive::SerializeInteractiveHit(Hits[Index], PIEInstance)));
	}

	auto Result = MCPSuccess();
	Result->SetStringField(TEXT("worldName"), World->GetName());
	Result->SetStringField(TEXT("netMode"), DescribePIENetMode(World));
	if (PIEInstance != INDEX_NONE) Result->SetNumberField(TEXT("pieInstance"), PIEInstance);
	Result->SetArrayField(TEXT("widgets"), Widgets);
	Result->SetNumberField(TEXT("interactiveCount"), TotalCount);
	Result->SetNumberField(TEXT("returnedCount"), Widgets.Num());
	Result->SetNumberField(TEXT("offset"), Offset);
	Result->SetNumberField(TEXT("maxResults"), MaxResults);
	Result->SetBoolField(TEXT("truncated"), Offset + Widgets.Num() < TotalCount);
	return MCPResult(Result);
}

#if WITH_DEV_AUTOMATION_TESTS
#include "Components/Button.h"
#include "Misc/AutomationTest.h"
#include "Widgets/Layout/SBox.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMCPWidgetDiagnosticsTest, "UE.MCP.Widget.DiagnosticAncestry",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FMCPWidgetDiagnosticsTest::RunTest(const FString& Parameters)
{
	UButton* Button = NewObject<UButton>();
	const TSharedRef<SWidget> Child = Button->TakeWidget();
	const TSharedRef<SBox> Parent = SNew(SBox).IsEnabled(false)[Child];
	const auto Result = WidgetRuntimeState::SerializeWidgetNode({Button, TEXT("Test")}, {}, true);
	TestTrue(TEXT("Cached Slate node"), Result->GetBoolField(TEXT("hasSlate")));
	TestTrue(TEXT("Window lookup still runs on original child after ancestry walk"),
		Result->HasField(TEXT("hasWindow")) && !Result->GetBoolField(TEXT("hasWindow")));
	const auto& Blockers = Result->GetArrayField(TEXT("blockers"));
	TestTrue(TEXT("Ancestor blocks the enabled child"), Blockers.ContainsByPredicate([](const TSharedPtr<FJsonValue>& Row)
	{
		const auto& Obj = Row->AsObject();
		return Obj->GetNumberField(TEXT("depth")) > 0 && !Obj->GetBoolField(TEXT("enabled"));
	}));
	return true;
}
#endif
