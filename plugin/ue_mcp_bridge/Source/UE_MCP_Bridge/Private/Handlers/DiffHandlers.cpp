#include "Handlers/DiffHandlers.h"
#include "HandlerRegistry.h"
#include "HandlerUtils.h"
#include "Engine/Blueprint.h"
#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphNode.h"
#include "EdGraph/EdGraphPin.h"
#include "Engine/SimpleConstructionScript.h"
#include "Engine/SCS_Node.h"
#include "UObject/UnrealType.h"
#include "UObject/TextProperty.h"
#include "Internationalization/Text.h"
#include "WidgetBlueprint.h"
#include "Blueprint/WidgetTree.h"
#include "Components/PanelWidget.h"
#include "Components/Widget.h"
#include "Animation/WidgetAnimation.h"
#include "MovieScene.h"

// ── Structural extraction helpers ────────────────────────────────────────────
namespace
{
	/** Compact, stable string for a pin type, e.g. "int", "object(Actor)",
	 *  "struct(Vector)[]". Used to detect variable type changes. */
	FString PinTypeToShortString(const FEdGraphPinType& T)
	{
		FString S = T.PinCategory.ToString();
		if (const UObject* Sub = T.PinSubCategoryObject.Get())
		{
			S += TEXT("(") + Sub->GetName() + TEXT(")");
		}
		else if (!T.PinSubCategory.IsNone())
		{
			S += TEXT("(") + T.PinSubCategory.ToString() + TEXT(")");
		}
		switch (T.ContainerType)
		{
			case EPinContainerType::Array: S += TEXT("[]"); break;
			case EPinContainerType::Set:   S += TEXT("{}"); break;
			case EPinContainerType::Map:   S += TEXT("{:}"); break;
			default: break;
		}
		return S;
	}

	/** All named graphs of a Blueprint keyed by graph name (event graphs +
	 *  function graphs + macro graphs). */
	TMap<FString, UEdGraph*> CollectGraphs(UBlueprint* BP)
	{
		TMap<FString, UEdGraph*> Out;
		auto Add = [&Out](const TArray<UEdGraph*>& Graphs)
		{
			for (UEdGraph* G : Graphs)
			{
				if (G) Out.Add(G->GetName(), G);
			}
		};
		Add(BP->UbergraphPages);
		Add(BP->FunctionGraphs);
		Add(BP->MacroGraphs);
		return Out;
	}

	TSharedPtr<FJsonObject> NodeSummary(UEdGraphNode* Node)
	{
		TSharedPtr<FJsonObject> Obj = MakeShared<FJsonObject>();
		Obj->SetStringField(TEXT("id"), Node->NodeGuid.ToString());
		Obj->SetStringField(TEXT("class"), Node->GetClass()->GetName());
		Obj->SetStringField(TEXT("title"), Node->GetNodeTitle(ENodeTitleType::ListView).ToString());
		return Obj;
	}

	/** Canonical strings for every connection in a graph, emitted once per link
	 *  (from the output side). Format: "SrcGuid.Pin -> DstGuid.Pin". */
	TSet<FString> CollectConnections(UEdGraph* Graph)
	{
		TSet<FString> Out;
		for (UEdGraphNode* Node : Graph->Nodes)
		{
			if (!Node) continue;
			for (UEdGraphPin* Pin : Node->Pins)
			{
				if (!Pin || Pin->Direction != EGPD_Output) continue;
				for (UEdGraphPin* Linked : Pin->LinkedTo)
				{
					if (!Linked || !Linked->GetOwningNodeUnchecked()) continue;
					Out.Add(FString::Printf(TEXT("%s.%s -> %s.%s"),
						*Node->NodeGuid.ToString(), *Pin->PinName.ToString(),
						*Linked->GetOwningNode()->NodeGuid.ToString(), *Linked->PinName.ToString()));
				}
			}
		}
		return Out;
	}

	TArray<TSharedPtr<FJsonValue>> StringsToJson(const TArray<FString>& In)
	{
		TArray<TSharedPtr<FJsonValue>> Out;
		Out.Reserve(In.Num());
		for (const FString& S : In) Out.Add(MakeShared<FJsonValueString>(S));
		return Out;
	}

	/** Longest exported value we echo back; full values of big containers
	 *  would dwarf the rest of the delta. */
	constexpr int32 MaxExportedValueLength = 400;

	/** A single property's value from Container, normalized so it is
	 *  comparable across two independently-loaded assets. Shared by the CDO
	 *  defaults diff and the widget/slot property diff - both walk edit
	 *  properties on a live UObject and need the same two normalizations:
	 *
	 *  - FTextProperty compares by source string (FTextInspector), not by its
	 *    ExportText_InContainer form. That form wraps the text as
	 *    NSLOCTEXT(Namespace, Key, "..."), and namespace/key are regenerated
	 *    on every duplicate or resave - so two assets with byte-identical
	 *    authored text would otherwise report a false "changed" on every
	 *    FText property, which is exactly the resave noise a merge-conflict
	 *    agent cannot afford to trust.
	 *  - Everything else goes through ExportText_InContainer, then has its
	 *    package path replaced with "<pkg>" (object references embed their
	 *    own package path, which legitimately differs whenever A and B live
	 *    at different paths) and its CDO owner name replaced with
	 *    "Default__<self>_C" (a self-referencing subobject export embeds the
	 *    owning asset's own name - e.g. duplicating BP_Original to BP_Copy
	 *    makes an unrelated RootComponent reference read as
	 *    "Default__BP_Copy_C:RootComponent" vs "Default__BP_Original_C:RootComponent",
	 *    which is a renaming artifact, not an authored change). */
	FString ExportComparableValue(FProperty* Prop, UObject* Container, const FString& Pkg, const FString& AssetName)
	{
		if (FTextProperty* TextProp = CastField<FTextProperty>(Prop))
		{
			const FText& Value = TextProp->GetPropertyValue_InContainer(Container);
			const FString* Source = FTextInspector::GetSourceString(Value);
			return Source ? *Source : FString();
		}
		FString Value;
		Prop->ExportText_InContainer(0, Value, Container, Container, Container, PPF_None);
		Value.ReplaceInline(*Pkg, TEXT("<pkg>"));
		Value.ReplaceInline(*FString::Printf(TEXT("Default__%s_C"), *AssetName), TEXT("Default__<self>_C"));
		return Value;
	}

	/** Changed CDO defaults between the two generated classes. Values are
	 *  compared via ExportComparableValue, so package paths and the CDO's own
	 *  asset name are normalized before comparing - otherwise every subobject
	 *  pointer differs by construction when the assets live at different
	 *  paths or have different names (proved on real assets: component refs
	 *  were the only "diff"). */
	void CollectCdoDefaultsDiff(UBlueprint* A, UBlueprint* B, TSharedPtr<FJsonObject> Result, int32& ChangeCount)
	{
		UClass* ClassA = A->GeneratedClass;
		UClass* ClassB = B->GeneratedClass;
		if (!ClassA || !ClassB)
		{
			return;
		}
		UObject* CdoA = ClassA->GetDefaultObject();
		UObject* CdoB = ClassB->GetDefaultObject();
		const FString PkgA = A->GetOutermost()->GetName();
		const FString PkgB = B->GetOutermost()->GetName();
		const FString AssetNameA = A->GetName();
		const FString AssetNameB = B->GetName();
		TArray<TSharedPtr<FJsonValue>> Changed;
		for (TFieldIterator<FProperty> It(ClassA); It; ++It)
		{
			FProperty* PropA = *It;
			if (PropA->HasAnyPropertyFlags(CPF_Transient | CPF_DuplicateTransient | CPF_Deprecated))
			{
				continue;
			}
			FProperty* PropB = ClassB->FindPropertyByName(PropA->GetFName());
			if (!PropB || PropB->GetClass() != PropA->GetClass())
			{
				continue; // presence and type changes are the variables diff's concern
			}
			const FString ValA = ExportComparableValue(PropA, CdoA, PkgA, AssetNameA);
			const FString ValB = ExportComparableValue(PropB, CdoB, PkgB, AssetNameB);
			if (ValA == ValB)
			{
				continue;
			}
			TSharedPtr<FJsonObject> C = MakeShared<FJsonObject>();
			C->SetStringField(TEXT("name"), PropA->GetName());
			C->SetStringField(TEXT("from"), ValA.Left(MaxExportedValueLength));
			C->SetStringField(TEXT("to"), ValB.Left(MaxExportedValueLength));
			Changed.Add(MakeShared<FJsonValueObject>(C));
		}
		if (Changed.Num())
		{
			TSharedPtr<FJsonObject> Cdo = MakeShared<FJsonObject>();
			Cdo->SetArrayField(TEXT("changed"), Changed);
			Result->SetObjectField(TEXT("cdoDefaults"), Cdo);
			ChangeCount += Changed.Num();
		}
	}

	// ── Widget Blueprint helpers ─────────────────────────────────────────────
	/** A widget's identity in the tree at the time of a snapshot: what class it
	 *  is and where it sits under its parent. Keyed by widget name in the maps
	 *  below, since names are stable across a Blueprint's lifetime. */
	struct FWidgetSnapshot
	{
		UWidget* Widget = nullptr;
		FString ClassName;
		FString ParentName;
		int32 IndexInParent = -1;
	};

	TMap<FString, FWidgetSnapshot> IndexWidgetTree(UWidgetBlueprint* WBP)
	{
		TMap<FString, FWidgetSnapshot> Out;
		if (!WBP->WidgetTree)
		{
			return Out;
		}
		WBP->WidgetTree->ForEachWidget([&Out](UWidget* Widget)
		{
			if (!Widget)
			{
				return;
			}
			FWidgetSnapshot Snap;
			Snap.Widget = Widget;
			Snap.ClassName = Widget->GetClass()->GetName();
			if (UPanelWidget* Parent = Widget->GetParent())
			{
				Snap.ParentName = Parent->GetName();
				Snap.IndexInParent = Parent->GetChildIndex(Widget);
			}
			Out.Add(Widget->GetName(), Snap);
		});
		return Out;
	}

	/** Edit-visible properties whose exported text differs between two
	 *  same-class objects (a widget or its slot). Non-edit properties are
	 *  skipped: the designer cannot change them, so a difference there is
	 *  serialization noise, not an authored change. CPF_TextExportTransient
	 *  properties are skipped too: that is the exact flag the engine marks a
	 *  property with when its exported text is not meant to identify state
	 *  (e.g. UWidget::Slot exports the instanced slot subobject's bare,
	 *  auto-numbered name, which differs by construction order rather than by
	 *  authored intent). Values are compared via ExportComparableValue, which
	 *  normalizes package paths and the owning asset's own CDO name and
	 *  compares FText properties by source string. */
	void CompareExportedProperties(UObject* ObjA, UObject* ObjB, const FString& OwnerName,
		const FString& PkgA, const FString& PkgB, const FString& AssetNameA, const FString& AssetNameB,
		TArray<TSharedPtr<FJsonValue>>& Out)
	{
		if (!ObjA || !ObjB || ObjA->GetClass() != ObjB->GetClass())
		{
			return;
		}
		for (TFieldIterator<FProperty> It(ObjA->GetClass()); It; ++It)
		{
			FProperty* Prop = *It;
			if (Prop->HasAnyPropertyFlags(CPF_Transient | CPF_DuplicateTransient | CPF_Deprecated | CPF_TextExportTransient))
			{
				continue;
			}
			if (!Prop->HasAnyPropertyFlags(CPF_Edit))
			{
				continue;
			}
			const FString ValA = ExportComparableValue(Prop, ObjA, PkgA, AssetNameA);
			const FString ValB = ExportComparableValue(Prop, ObjB, PkgB, AssetNameB);
			if (ValA == ValB)
			{
				continue;
			}
			TSharedPtr<FJsonObject> C = MakeShared<FJsonObject>();
			C->SetStringField(TEXT("widget"), OwnerName);
			C->SetStringField(TEXT("property"), Prop->GetName());
			C->SetStringField(TEXT("from"), ValA.Left(MaxExportedValueLength));
			C->SetStringField(TEXT("to"), ValB.Left(MaxExportedValueLength));
			Out.Add(MakeShared<FJsonValueObject>(C));
		}
	}

	/** Widget tree, animation and designer-binding deltas between two
	 *  WidgetBlueprints - the designer-authored state a plain graph/CDO diff
	 *  cannot see, since it lives on UWidgetBlueprint rather than the
	 *  generated class or its graphs. */
	void CollectWidgetBlueprintDiff(UWidgetBlueprint* A, UWidgetBlueprint* B,
		TSharedPtr<FJsonObject> Result, int32& ChangeCount)
	{
		const FString PkgA = A->GetOutermost()->GetName();
		const FString PkgB = B->GetOutermost()->GetName();
		const FString AssetNameA = A->GetName();
		const FString AssetNameB = B->GetName();
		const TMap<FString, FWidgetSnapshot> TA = IndexWidgetTree(A);
		const TMap<FString, FWidgetSnapshot> TB = IndexWidgetTree(B);

		/** Per-parent ordered sibling names for one side, filtered down to
		 *  names present on the other side. Inserting or removing a sibling
		 *  shifts everyone's raw GetChildIndex(); filtering to survivors first
		 *  means the relative order compared below only moves when the
		 *  surviving widgets were themselves actually reordered. */
		auto BuildFilteredSiblingOrder = [](const TMap<FString, FWidgetSnapshot>& Tree, const TMap<FString, FWidgetSnapshot>& OtherTree)
		{
			TMap<FString, TArray<FString>> ByParent;
			for (const auto& Pair : Tree)
			{
				if (Pair.Value.ParentName.IsEmpty())
				{
					continue; // the tree root has no siblings to order
				}
				ByParent.FindOrAdd(Pair.Value.ParentName).Add(Pair.Key);
			}
			for (auto& ParentPair : ByParent)
			{
				ParentPair.Value.Sort([&Tree](const FString& NameA, const FString& NameB)
				{
					return Tree[NameA].IndexInParent < Tree[NameB].IndexInParent;
				});
				ParentPair.Value.RemoveAll([&OtherTree](const FString& Name)
				{
					return !OtherTree.Contains(Name);
				});
			}
			return ByParent;
		};
		const TMap<FString, TArray<FString>> SiblingOrderA = BuildFilteredSiblingOrder(TA, TB);
		const TMap<FString, TArray<FString>> SiblingOrderB = BuildFilteredSiblingOrder(TB, TA);

		TArray<TSharedPtr<FJsonValue>> Added, Removed, Retyped, Reparented, Reordered, PropertyChanged, SlotChanged;
		auto WidgetRef = [](const FString& Name, const FWidgetSnapshot& S)
		{
			TSharedPtr<FJsonObject> O = MakeShared<FJsonObject>();
			O->SetStringField(TEXT("name"), Name);
			O->SetStringField(TEXT("class"), S.ClassName);
			O->SetStringField(TEXT("parent"), S.ParentName);
			return O;
		};
		for (const auto& Pair : TB)
		{
			if (!TA.Contains(Pair.Key))
			{
				Added.Add(MakeShared<FJsonValueObject>(WidgetRef(Pair.Key, Pair.Value)));
			}
		}
		for (const auto& Pair : TA)
		{
			const FWidgetSnapshot* SB = TB.Find(Pair.Key);
			if (!SB)
			{
				Removed.Add(MakeShared<FJsonValueObject>(WidgetRef(Pair.Key, Pair.Value)));
				continue;
			}
			if (SB->ClassName != Pair.Value.ClassName)
			{
				TSharedPtr<FJsonObject> O = MakeShared<FJsonObject>();
				O->SetStringField(TEXT("name"), Pair.Key);
				O->SetStringField(TEXT("fromClass"), Pair.Value.ClassName);
				O->SetStringField(TEXT("toClass"), SB->ClassName);
				Retyped.Add(MakeShared<FJsonValueObject>(O));
				continue; // property compare across classes is meaningless
			}
			if (SB->ParentName != Pair.Value.ParentName)
			{
				TSharedPtr<FJsonObject> O = MakeShared<FJsonObject>();
				O->SetStringField(TEXT("name"), Pair.Key);
				O->SetStringField(TEXT("fromParent"), Pair.Value.ParentName);
				O->SetNumberField(TEXT("fromIndex"), Pair.Value.IndexInParent);
				O->SetStringField(TEXT("toParent"), SB->ParentName);
				O->SetNumberField(TEXT("toIndex"), SB->IndexInParent);
				Reparented.Add(MakeShared<FJsonValueObject>(O));
			}
			else if (!Pair.Value.ParentName.IsEmpty())
			{
				// Same parent on both sides: a moved-in/out sibling is not a
				// reorder of this widget, so compare position among the
				// siblings that exist on both sides rather than raw indices.
				const TArray<FString>* OrderA = SiblingOrderA.Find(Pair.Value.ParentName);
				const TArray<FString>* OrderB = SiblingOrderB.Find(SB->ParentName);
				const int32 FromIndex = OrderA ? OrderA->IndexOfByKey(Pair.Key) : INDEX_NONE;
				const int32 ToIndex = OrderB ? OrderB->IndexOfByKey(Pair.Key) : INDEX_NONE;
				if (FromIndex != INDEX_NONE && ToIndex != INDEX_NONE && FromIndex != ToIndex)
				{
					TSharedPtr<FJsonObject> O = MakeShared<FJsonObject>();
					O->SetStringField(TEXT("name"), Pair.Key);
					O->SetStringField(TEXT("parent"), Pair.Value.ParentName);
					O->SetNumberField(TEXT("fromIndex"), FromIndex);
					O->SetNumberField(TEXT("toIndex"), ToIndex);
					Reordered.Add(MakeShared<FJsonValueObject>(O));
				}
			}
			CompareExportedProperties(Pair.Value.Widget, SB->Widget, Pair.Key, PkgA, PkgB, AssetNameA, AssetNameB, PropertyChanged);
			CompareExportedProperties(Pair.Value.Widget->Slot, SB->Widget->Slot, Pair.Key, PkgA, PkgB, AssetNameA, AssetNameB, SlotChanged);
		}
		const int32 TreeChanges = Added.Num() + Removed.Num() + Retyped.Num() + Reparented.Num()
			+ Reordered.Num() + PropertyChanged.Num() + SlotChanged.Num();
		if (TreeChanges > 0)
		{
			TSharedPtr<FJsonObject> Tree = MakeShared<FJsonObject>();
			Tree->SetArrayField(TEXT("added"), Added);
			Tree->SetArrayField(TEXT("removed"), Removed);
			Tree->SetArrayField(TEXT("retyped"), Retyped);
			Tree->SetArrayField(TEXT("reparented"), Reparented);
			Tree->SetArrayField(TEXT("reordered"), Reordered);
			Tree->SetArrayField(TEXT("propertyChanged"), PropertyChanged);
			Tree->SetArrayField(TEXT("slotChanged"), SlotChanged);
			Result->SetObjectField(TEXT("widgetTree"), Tree);
			ChangeCount += TreeChanges;
		}

		// Animations: compare a shallow summary. Start/end, bound widget names
		// and track count catch add/remove/retarget and most edits; keyframe
		// value tweaks are NOT detected - documented v1 limit, the agent falls
		// back to widget(read_animations) on both versions when it matters.
		auto AnimationSummary = [](UWidgetAnimation* Anim) -> FString
		{
			TArray<FString> Parts;
			Parts.Add(FString::SanitizeFloat(Anim->GetStartTime()));
			Parts.Add(FString::SanitizeFloat(Anim->GetEndTime()));
			if (UMovieScene* Scene = Anim->GetMovieScene())
			{
				TArray<FString> Bound;
				for (int32 i = 0; i < Scene->GetPossessableCount(); ++i)
				{
					Bound.Add(Scene->GetPossessable(i).GetName());
				}
				Bound.Sort();
				Parts.Append(Bound);
				Parts.Add(FString::FromInt(Scene->GetTracks().Num()));
			}
			return FString::Join(Parts, TEXT("|"));
		};
		TMap<FString, UWidgetAnimation*> AnimsA, AnimsB;
		for (UWidgetAnimation* Anim : A->Animations) if (Anim) AnimsA.Add(Anim->GetName(), Anim);
		for (UWidgetAnimation* Anim : B->Animations) if (Anim) AnimsB.Add(Anim->GetName(), Anim);
		TArray<FString> AnimAdded, AnimRemoved, AnimChanged;
		for (const auto& Pair : AnimsB) if (!AnimsA.Contains(Pair.Key)) AnimAdded.Add(Pair.Key);
		for (const auto& Pair : AnimsA)
		{
			UWidgetAnimation* const* Other = AnimsB.Find(Pair.Key);
			if (!Other)
			{
				AnimRemoved.Add(Pair.Key);
				continue;
			}
			if (AnimationSummary(Pair.Value) != AnimationSummary(*Other)) AnimChanged.Add(Pair.Key);
		}
		if (AnimAdded.Num() || AnimRemoved.Num() || AnimChanged.Num())
		{
			TSharedPtr<FJsonObject> Anims = MakeShared<FJsonObject>();
			Anims->SetArrayField(TEXT("added"), StringsToJson(AnimAdded));
			Anims->SetArrayField(TEXT("removed"), StringsToJson(AnimRemoved));
			Anims->SetArrayField(TEXT("changed"), StringsToJson(AnimChanged));
			Result->SetObjectField(TEXT("animations"), Anims);
			ChangeCount += AnimAdded.Num() + AnimRemoved.Num() + AnimChanged.Num();
		}

		// Bindings: designer property bindings, compared as identity strings.
		// Field set mirrors ListWidgetBindings (WidgetHandlers_Properties.cpp).
		auto BindingSet = [](UWidgetBlueprint* WBP)
		{
			TSet<FString> Out;
			for (const FDelegateEditorBinding& Bind : WBP->Bindings)
			{
				Out.Add(FString::Printf(TEXT("%s.%s -> %s"),
					*Bind.ObjectName, *Bind.PropertyName.ToString(), *Bind.FunctionName.ToString()));
			}
			return Out;
		};
		const TSet<FString> BindA = BindingSet(A);
		const TSet<FString> BindB = BindingSet(B);
		TArray<FString> BindAdded, BindRemoved;
		for (const FString& S : BindB) if (!BindA.Contains(S)) BindAdded.Add(S);
		for (const FString& S : BindA) if (!BindB.Contains(S)) BindRemoved.Add(S);
		if (BindAdded.Num() || BindRemoved.Num())
		{
			TSharedPtr<FJsonObject> Binds = MakeShared<FJsonObject>();
			Binds->SetArrayField(TEXT("added"), StringsToJson(BindAdded));
			Binds->SetArrayField(TEXT("removed"), StringsToJson(BindRemoved));
			Result->SetObjectField(TEXT("bindings"), Binds);
			ChangeCount += BindAdded.Num() + BindRemoved.Num();
		}
	}
}

void FDiffHandlers::RegisterHandlers(FMCPHandlerRegistry& Registry)
{
	Registry.RegisterHandler(TEXT("diff_blueprint"), &FDiffHandlers::DiffBlueprint);
	Registry.RegisterHandler(TEXT("diff_asset"), &FDiffHandlers::DiffAsset);
}

TSharedPtr<FJsonValue> FDiffHandlers::DiffBlueprint(const TSharedPtr<FJsonObject>& Params)
{
	FString PathA;
	if (TSharedPtr<FJsonValue> Err = RequireStringAlt(Params, TEXT("assetPath"), TEXT("path"), PathA)) return Err;
	FString PathB;
	if (TSharedPtr<FJsonValue> Err = RequireString(Params, TEXT("otherPath"), PathB)) return Err;

	// Revision-based diffing (loading a depot revision into a transient package)
	// is a documented follow-up; for now both sides are loadable asset paths.
	if (Params->HasField(TEXT("fromRevision")) || Params->HasField(TEXT("toRevision")))
	{
		return MCPError(TEXT("Revision-based diffing (fromRevision/toRevision via source control) is not wired yet - pass 'otherPath' to diff two loaded Blueprint assets. Revision loading is a staged follow-up."));
	}

	UBlueprint* A = LoadAssetByPath<UBlueprint>(PathA);
	if (!A) return MCPError(FString::Printf(TEXT("Blueprint not found: %s"), *PathA));
	UBlueprint* B = LoadAssetByPath<UBlueprint>(PathB);
	if (!B) return MCPError(FString::Printf(TEXT("Blueprint not found: %s"), *PathB));

	TSharedPtr<FJsonObject> Result = MCPSuccess();
	Result->SetStringField(TEXT("assetType"), TEXT("Blueprint"));
	Result->SetStringField(TEXT("from"), PathA);
	Result->SetStringField(TEXT("to"), PathB);

	int32 ChangeCount = 0;

	// ── Parent class ────────────────────────────────────────────────────────
	const FString ParentA = A->ParentClass ? A->ParentClass->GetPathName() : TEXT("");
	const FString ParentB = B->ParentClass ? B->ParentClass->GetPathName() : TEXT("");
	if (ParentA != ParentB)
	{
		TSharedPtr<FJsonObject> PC = MakeShared<FJsonObject>();
		PC->SetStringField(TEXT("from"), ParentA);
		PC->SetStringField(TEXT("to"), ParentB);
		Result->SetObjectField(TEXT("parentClassChanged"), PC);
		++ChangeCount;
	}

	// ── Variables ───────────────────────────────────────────────────────────
	auto VarMap = [](UBlueprint* BP)
	{
		TMap<FString, TPair<FString, FString>> M; // name -> (type, default)
		for (const FBPVariableDescription& V : BP->NewVariables)
		{
			M.Add(V.VarName.ToString(), TPair<FString, FString>(PinTypeToShortString(V.VarType), V.DefaultValue));
		}
		return M;
	};
	const TMap<FString, TPair<FString, FString>> VA = VarMap(A);
	const TMap<FString, TPair<FString, FString>> VB = VarMap(B);
	{
		TArray<FString> Added, Removed;
		TArray<TSharedPtr<FJsonValue>> Changed;
		for (const auto& Pair : VB) if (!VA.Contains(Pair.Key)) Added.Add(Pair.Key);
		for (const auto& Pair : VA)
		{
			if (const TPair<FString, FString>* Bv = VB.Find(Pair.Key))
			{
				if (Bv->Key != Pair.Value.Key || Bv->Value != Pair.Value.Value)
				{
					TSharedPtr<FJsonObject> C = MakeShared<FJsonObject>();
					C->SetStringField(TEXT("name"), Pair.Key);
					C->SetStringField(TEXT("fromType"), Pair.Value.Key);
					C->SetStringField(TEXT("toType"), Bv->Key);
					C->SetStringField(TEXT("fromDefault"), Pair.Value.Value);
					C->SetStringField(TEXT("toDefault"), Bv->Value);
					Changed.Add(MakeShared<FJsonValueObject>(C));
				}
			}
			else
			{
				Removed.Add(Pair.Key);
			}
		}
		if (Added.Num() || Removed.Num() || Changed.Num())
		{
			TSharedPtr<FJsonObject> V = MakeShared<FJsonObject>();
			V->SetArrayField(TEXT("added"), StringsToJson(Added));
			V->SetArrayField(TEXT("removed"), StringsToJson(Removed));
			V->SetArrayField(TEXT("changed"), Changed);
			Result->SetObjectField(TEXT("variables"), V);
			ChangeCount += Added.Num() + Removed.Num() + Changed.Num();
		}
	}

	// ── Components (SimpleConstructionScript) ───────────────────────────────
	auto CompMap = [](UBlueprint* BP)
	{
		TMap<FString, FString> M; // name -> class
		if (BP->SimpleConstructionScript)
		{
			for (USCS_Node* Node : BP->SimpleConstructionScript->GetAllNodes())
			{
				if (!Node) continue;
				const FString Name = Node->GetVariableName().ToString();
				const FString Cls = Node->ComponentClass ? Node->ComponentClass->GetName() : TEXT("");
				M.Add(Name, Cls);
			}
		}
		return M;
	};
	const TMap<FString, FString> CA = CompMap(A);
	const TMap<FString, FString> CB = CompMap(B);
	{
		TArray<TSharedPtr<FJsonValue>> Added, Removed, Changed;
		for (const auto& Pair : CB) if (!CA.Contains(Pair.Key))
		{
			TSharedPtr<FJsonObject> O = MakeShared<FJsonObject>();
			O->SetStringField(TEXT("name"), Pair.Key);
			O->SetStringField(TEXT("class"), Pair.Value);
			Added.Add(MakeShared<FJsonValueObject>(O));
		}
		for (const auto& Pair : CA)
		{
			if (const FString* Bc = CB.Find(Pair.Key))
			{
				if (*Bc != Pair.Value)
				{
					TSharedPtr<FJsonObject> O = MakeShared<FJsonObject>();
					O->SetStringField(TEXT("name"), Pair.Key);
					O->SetStringField(TEXT("fromClass"), Pair.Value);
					O->SetStringField(TEXT("toClass"), *Bc);
					Changed.Add(MakeShared<FJsonValueObject>(O));
				}
			}
			else
			{
				TSharedPtr<FJsonObject> O = MakeShared<FJsonObject>();
				O->SetStringField(TEXT("name"), Pair.Key);
				O->SetStringField(TEXT("class"), Pair.Value);
				Removed.Add(MakeShared<FJsonValueObject>(O));
			}
		}
		if (Added.Num() || Removed.Num() || Changed.Num())
		{
			TSharedPtr<FJsonObject> C = MakeShared<FJsonObject>();
			C->SetArrayField(TEXT("added"), Added);
			C->SetArrayField(TEXT("removed"), Removed);
			C->SetArrayField(TEXT("changed"), Changed);
			Result->SetObjectField(TEXT("components"), C);
			ChangeCount += Added.Num() + Removed.Num() + Changed.Num();
		}
	}

	// ── CDO defaults: inherited property values the variables diff cannot see ──
	CollectCdoDefaultsDiff(A, B, Result, ChangeCount);

	// ── Widget Blueprints carry designer state the graph diff cannot see ────
	UWidgetBlueprint* WidgetA = Cast<UWidgetBlueprint>(A);
	UWidgetBlueprint* WidgetB = Cast<UWidgetBlueprint>(B);
	if (WidgetA && WidgetB)
	{
		CollectWidgetBlueprintDiff(WidgetA, WidgetB, Result, ChangeCount);
	}

	// ── Graphs: node + connection deltas keyed on stable NodeGuid ───────────
	const TMap<FString, UEdGraph*> GA = CollectGraphs(A);
	const TMap<FString, UEdGraph*> GB = CollectGraphs(B);
	{
		// Functions/macros/event-graphs present on only one side.
		TArray<FString> GraphsAdded, GraphsRemoved;
		for (const auto& Pair : GB) if (!GA.Contains(Pair.Key)) GraphsAdded.Add(Pair.Key);
		for (const auto& Pair : GA) if (!GB.Contains(Pair.Key)) GraphsRemoved.Add(Pair.Key);
		if (GraphsAdded.Num() || GraphsRemoved.Num())
		{
			TSharedPtr<FJsonObject> G = MakeShared<FJsonObject>();
			G->SetArrayField(TEXT("added"), StringsToJson(GraphsAdded));
			G->SetArrayField(TEXT("removed"), StringsToJson(GraphsRemoved));
			Result->SetObjectField(TEXT("graphsAddedRemoved"), G);
			ChangeCount += GraphsAdded.Num() + GraphsRemoved.Num();
		}

		TArray<TSharedPtr<FJsonValue>> GraphDeltas;
		for (const auto& Pair : GA)
		{
			UEdGraph* GraphA = Pair.Value;
			UEdGraph* const* GraphBPtr = GB.Find(Pair.Key);
			if (!GraphBPtr) continue; // whole-graph add/remove handled above
			UEdGraph* GraphB = *GraphBPtr;

			TMap<FString, UEdGraphNode*> NodesA, NodesB;
			for (UEdGraphNode* N : GraphA->Nodes) if (N) NodesA.Add(N->NodeGuid.ToString(), N);
			for (UEdGraphNode* N : GraphB->Nodes) if (N) NodesB.Add(N->NodeGuid.ToString(), N);

			TArray<TSharedPtr<FJsonValue>> NodesAdded, NodesRemoved;
			for (const auto& NB : NodesB) if (!NodesA.Contains(NB.Key)) NodesAdded.Add(MakeShared<FJsonValueObject>(NodeSummary(NB.Value)));
			for (const auto& NA : NodesA) if (!NodesB.Contains(NA.Key)) NodesRemoved.Add(MakeShared<FJsonValueObject>(NodeSummary(NA.Value)));

			const TSet<FString> ConnA = CollectConnections(GraphA);
			const TSet<FString> ConnB = CollectConnections(GraphB);
			TArray<FString> ConnAdded, ConnRemoved;
			for (const FString& C : ConnB) if (!ConnA.Contains(C)) ConnAdded.Add(C);
			for (const FString& C : ConnA) if (!ConnB.Contains(C)) ConnRemoved.Add(C);

			if (NodesAdded.Num() || NodesRemoved.Num() || ConnAdded.Num() || ConnRemoved.Num())
			{
				TSharedPtr<FJsonObject> GD = MakeShared<FJsonObject>();
				GD->SetStringField(TEXT("graph"), Pair.Key);
				GD->SetArrayField(TEXT("nodesAdded"), NodesAdded);
				GD->SetArrayField(TEXT("nodesRemoved"), NodesRemoved);
				GD->SetArrayField(TEXT("connectionsAdded"), StringsToJson(ConnAdded));
				GD->SetArrayField(TEXT("connectionsRemoved"), StringsToJson(ConnRemoved));
				GraphDeltas.Add(MakeShared<FJsonValueObject>(GD));
				ChangeCount += NodesAdded.Num() + NodesRemoved.Num() + ConnAdded.Num() + ConnRemoved.Num();
			}
		}
		if (GraphDeltas.Num())
		{
			Result->SetArrayField(TEXT("graphs"), GraphDeltas);
		}
	}

	Result->SetNumberField(TEXT("changeCount"), ChangeCount);
	Result->SetBoolField(TEXT("identical"), ChangeCount == 0);
	Result->SetStringField(TEXT("summary"), ChangeCount == 0
		? FString::Printf(TEXT("%s and %s are structurally identical"), *PathA, *PathB)
		: FString::Printf(TEXT("%d structural change(s) from %s to %s"), ChangeCount, *PathA, *PathB));

	return MCPResult(Result);
}

TSharedPtr<FJsonValue> FDiffHandlers::DiffAsset(const TSharedPtr<FJsonObject>& Params)
{
	FString PathA;
	if (TSharedPtr<FJsonValue> Err = RequireStringAlt(Params, TEXT("assetPath"), TEXT("path"), PathA)) return Err;

	if (UObject* Asset = LoadAssetByPath<UObject>(PathA))
	{
		if (Asset->IsA<UBlueprint>())
		{
			return DiffBlueprint(Params);
		}
		return MCPError(FString::Printf(
			TEXT("Diffing '%s' assets is not supported yet. Blueprint diffing is available now; StateTree and other graph assets are staged follow-ups."),
			*Asset->GetClass()->GetName()));
	}
	return MCPError(FString::Printf(TEXT("Asset not found: %s"), *PathA));
}
