// Portions adapted from Monolith (MIT, github.com/tumourlove/monolith).

// Component-structure edits on an Actor Blueprint's SimpleConstructionScript:
// rename_component (member-variable rename with collision checks against
// other components, variables and functions), duplicate_component (same
// class, designer-set template values copied, same parent) and
// swap_component_class (move the component to a new class, carrying the
// property values the classes share). The swap is scoped to a component of
// the blueprint's own SCS: inherited components are refused with the owning
// asset, and a component whose ICH overrides exist in loaded child
// blueprints is refused with their list, because a child override template
// of the old class would be silently dropped by the swap.

#include "Handlers/BlueprintHandlers.h"
#include "Handlers/BlueprintHandlers_Internal.h"
#include "HandlerUtils.h"

#include "Components/SceneComponent.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "EdGraph/EdGraph.h"
#include "Engine/Blueprint.h"
#include "Engine/Engine.h"
#include "Engine/InheritableComponentHandler.h"
#include "Engine/SCS_Node.h"
#include "Engine/SimpleConstructionScript.h"
#include "Internationalization/Text.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "ScopedTransaction.h"
#include "UObject/LinkerLoad.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UObjectHash.h"

namespace
{
	// The SCS node this node hangs under, or null for a root node. The SCS
	// keeps no back pointer, so this walks every node's child list.
	USCS_Node* BpCompFindParentNode(USimpleConstructionScript* SCS, USCS_Node* ChildNode)
	{
		if (!SCS || !ChildNode)
		{
			return nullptr;
		}
		for (USCS_Node* Node : SCS->GetAllNodes())
		{
			if (Node && Node->GetChildNodes().Contains(ChildNode))
			{
				return Node;
			}
		}
		return nullptr;
	}

	// Every own-SCS component as a {name, class, parent} row - the tree all
	// three actions return, re-read after the write so the caller sees the
	// post-write state without a second call.
	TArray<TSharedPtr<FJsonValue>> BpCompComponentTree(USimpleConstructionScript* SCS)
	{
		TArray<TSharedPtr<FJsonValue>> Rows;
		if (!SCS)
		{
			return Rows;
		}
		TMap<USCS_Node*, USCS_Node*> Parents;
		for (USCS_Node* Node : SCS->GetAllNodes())
		{
			if (!Node)
			{
				continue;
			}
			for (USCS_Node* Child : Node->ChildNodes)
			{
				if (Child)
				{
					Parents.Add(Child, Node);
				}
			}
		}
		for (USCS_Node* Node : SCS->GetAllNodes())
		{
			if (!Node || !Node->ComponentTemplate)
			{
				continue;
			}
			TSharedPtr<FJsonObject> Row = MakeShared<FJsonObject>();
			Row->SetStringField(TEXT("name"), Node->GetVariableName().ToString());
			Row->SetStringField(TEXT("class"), Node->ComponentTemplate->GetClass()->GetName());
			if (USCS_Node** Parent = Parents.Find(Node))
			{
				Row->SetStringField(TEXT("parent"), (*Parent)->GetVariableName().ToString());
			}
			Rows.Add(MakeShared<FJsonValueObject>(Row));
		}
		return Rows;
	}
}

// ---------------------------------------------------------------------------
// FindSCSNodeByName (BlueprintHandlers_Internal.h)
// ---------------------------------------------------------------------------

USCS_Node* FindSCSNodeByName(UBlueprint* Blueprint, const FString& ComponentName, TArray<FString>& OutAvailable)
{
	OutAvailable.Reset();
	if (!Blueprint || !Blueprint->SimpleConstructionScript)
	{
		return nullptr;
	}
	USCS_Node* Match = nullptr;
	for (USCS_Node* Node : Blueprint->SimpleConstructionScript->GetAllNodes())
	{
		if (!Node)
		{
			continue;
		}
		OutAvailable.AddUnique(Node->GetVariableName().ToString());
		if (!Match && (Node->GetVariableName().ToString() == ComponentName ||
			(Node->ComponentTemplate && Node->ComponentTemplate->GetName() == ComponentName)))
		{
			Match = Node;
		}
	}
	return Match;
}

// ---------------------------------------------------------------------------
// rename_component
// ---------------------------------------------------------------------------

TSharedPtr<FJsonValue> FBlueprintHandlers::RenameComponent(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireStringAlt(Params, TEXT("blueprintPath"), TEXT("assetPath"), AssetPath)) return Err;
	FString ComponentName;
	if (auto Err = RequireString(Params, TEXT("componentName"), ComponentName)) return Err;
	FString NewName;
	if (auto Err = RequireString(Params, TEXT("newName"), NewName)) return Err;

	UBlueprint* Blueprint = LoadBlueprint(AssetPath);
	if (!Blueprint)
	{
		return MCPError(FString::Printf(TEXT("Blueprint not found: %s"), *AssetPath));
	}
	USimpleConstructionScript* SCS = Blueprint->SimpleConstructionScript;
	if (!SCS)
	{
		return MCPError(TEXT("Blueprint has no SimpleConstructionScript (not an Actor blueprint?)"));
	}

	TArray<FString> Available;
	USCS_Node* Node = FindSCSNodeByName(Blueprint, ComponentName, Available);
	if (!Node)
	{
		return MCPError(FString::Printf(TEXT("Component not found: %s (components: %s)"),
			*ComponentName, Available.IsEmpty() ? TEXT("(none)") : *FString::Join(Available, TEXT(", "))));
	}

	if (NewName.IsEmpty())
	{
		return MCPError(TEXT("'newName' must not be empty"));
	}
	if (FName(*NewName).IsNone())
	{
		return MCPError(TEXT("'None' is a reserved FName and cannot be used as a component name"));
	}

	// The component variable shares the blueprint's member-name space with
	// every other component, member variable and function graph, so a
	// collision on any of them corrupts the asset - refuse before touching it.
	for (USCS_Node* Other : SCS->GetAllNodes())
	{
		if (Other && Other != Node && Other->GetVariableName().ToString() == NewName)
		{
			return MCPError(FString::Printf(TEXT("A component named '%s' already exists"), *NewName));
		}
	}
	for (const FBPVariableDescription& Variable : Blueprint->NewVariables)
	{
		if (Variable.VarName == FName(*NewName))
		{
			return MCPError(FString::Printf(TEXT("Cannot rename component to '%s': a variable with that name already exists"), *NewName));
		}
	}
	for (UEdGraph* Graph : Blueprint->FunctionGraphs)
	{
		if (Graph && Graph->GetFName() == FName(*NewName))
		{
			return MCPError(FString::Printf(TEXT("Cannot rename component to '%s': a function with that name already exists"), *NewName));
		}
	}

	{
		FScopedTransaction Transaction(NSLOCTEXT("UEMCP", "RenameBlueprintComponent", "MCP Rename Blueprint Component"));
		// Renames the member variable, renames the template object to match
		// (USCS_Node::NameWasModified), retargets ICH override records in
		// dependent blueprints and replaces graph references to the old name.
		FBlueprintEditorUtils::RenameComponentMemberVariable(Blueprint, Node, FName(*NewName));
	}

	FKismetEditorUtilities::CompileBlueprint(Blueprint);
	SaveAssetPackage(Blueprint);

	auto Result = MCPSuccess();
	MCPSetUpdated(Result);
	Result->SetStringField(TEXT("blueprintPath"), Blueprint->GetPathName());
	Result->SetStringField(TEXT("componentName"), ComponentName);
	Result->SetStringField(TEXT("oldName"), ComponentName);
	Result->SetStringField(TEXT("name"), Node->GetVariableName().ToString());
	Result->SetArrayField(TEXT("components"), BpCompComponentTree(SCS));
	return MCPResult(Result);
}

// ---------------------------------------------------------------------------
// duplicate_component
// ---------------------------------------------------------------------------

TSharedPtr<FJsonValue> FBlueprintHandlers::DuplicateComponent(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireStringAlt(Params, TEXT("blueprintPath"), TEXT("assetPath"), AssetPath)) return Err;
	FString ComponentName;
	if (auto Err = RequireString(Params, TEXT("componentName"), ComponentName)) return Err;

	UBlueprint* Blueprint = LoadBlueprint(AssetPath);
	if (!Blueprint)
	{
		return MCPError(FString::Printf(TEXT("Blueprint not found: %s"), *AssetPath));
	}
	USimpleConstructionScript* SCS = Blueprint->SimpleConstructionScript;
	if (!SCS)
	{
		return MCPError(TEXT("Blueprint has no SimpleConstructionScript (not an Actor blueprint?)"));
	}

	TArray<FString> Available;
	USCS_Node* SourceNode = FindSCSNodeByName(Blueprint, ComponentName, Available);
	if (!SourceNode)
	{
		return MCPError(FString::Printf(TEXT("Component not found: %s (components: %s)"),
			*ComponentName, Available.IsEmpty() ? TEXT("(none)") : *FString::Join(Available, TEXT(", "))));
	}
	if (!SourceNode->ComponentClass)
	{
		return MCPError(FString::Printf(TEXT("Component '%s' has no ComponentClass; compile the blueprint and retry"), *ComponentName));
	}

	FString NewName = OptionalString(Params, TEXT("newName"), ComponentName + TEXT("_Copy"));
	if (NewName.IsEmpty())
	{
		return MCPError(TEXT("'newName' must not be empty"));
	}
	// The caller's name wins when free; otherwise suffix it - the report and
	// the SCS must agree on the name the copy landed under.
	{
		const FString Base = NewName;
		int32 Suffix = 1;
		while (SCS->FindSCSNode(FName(*NewName)))
		{
			NewName = FString::Printf(TEXT("%s_%d"), *Base, Suffix++);
		}
	}

	{
		FScopedTransaction Transaction(NSLOCTEXT("UEMCP", "DuplicateBlueprintComponent", "MCP Duplicate Blueprint Component"));
		Blueprint->Modify();
		SCS->Modify();

		USCS_Node* NewNode = SCS->CreateNode(SourceNode->ComponentClass, FName(*NewName));
		if (!NewNode)
		{
			return MCPError(TEXT("Failed to create the duplicate SCS node"));
		}
		NewNode->Modify();

		// Same class, so the whole designer-set delta from the class defaults
		// carries over (CastShadow, transforms, materials, ...).
		if (SourceNode->ComponentTemplate && NewNode->ComponentTemplate)
		{
			UEngine::CopyPropertiesForUnrelatedObjects(SourceNode->ComponentTemplate, NewNode->ComponentTemplate);
		}
		NewNode->AttachToName = SourceNode->AttachToName;

		// Under the same parent node, or as a root when the source is one.
		if (USCS_Node* ParentNode = BpCompFindParentNode(SCS, SourceNode))
		{
			ParentNode->AddChildNode(NewNode);
		}
		else
		{
			SCS->AddNode(NewNode);
		}
	}

	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);
	FKismetEditorUtilities::CompileBlueprint(Blueprint);
	SaveAssetPackage(Blueprint);

	auto Result = MCPSuccess();
	MCPSetCreated(Result);
	Result->SetStringField(TEXT("blueprintPath"), Blueprint->GetPathName());
	Result->SetStringField(TEXT("componentName"), ComponentName);
	Result->SetStringField(TEXT("source"), ComponentName);
	Result->SetStringField(TEXT("name"), NewName);
	Result->SetStringField(TEXT("class"), SourceNode->ComponentClass->GetName());
	if (USCS_Node* ParentNode = BpCompFindParentNode(SCS, SourceNode))
	{
		Result->SetStringField(TEXT("parent"), ParentNode->GetVariableName().ToString());
	}
	Result->SetArrayField(TEXT("components"), BpCompComponentTree(SCS));
	return MCPResult(Result);
}

// ---------------------------------------------------------------------------
// swap_component_class
// ---------------------------------------------------------------------------

TSharedPtr<FJsonValue> FBlueprintHandlers::SwapComponentClass(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireStringAlt(Params, TEXT("blueprintPath"), TEXT("assetPath"), AssetPath)) return Err;
	FString ComponentName;
	if (auto Err = RequireString(Params, TEXT("componentName"), ComponentName)) return Err;
	FString NewClassName;
	if (auto Err = RequireString(Params, TEXT("newClass"), NewClassName)) return Err;

	UBlueprint* Blueprint = LoadBlueprint(AssetPath);
	if (!Blueprint)
	{
		return MCPError(FString::Printf(TEXT("Blueprint not found: %s"), *AssetPath));
	}
	USimpleConstructionScript* SCS = Blueprint->SimpleConstructionScript;
	UClass* GeneratedClass = Blueprint->GeneratedClass.Get();
	if (!SCS || !GeneratedClass)
	{
		return MCPError(TEXT("Blueprint has no SimpleConstructionScript or generated class (is it a compiled Actor blueprint?)"));
	}

	TArray<FString> Available;
	USCS_Node* Node = FindSCSNodeByName(Blueprint, ComponentName, Available);
	if (!Node)
	{
		// A component this blueprint only inherits lives on a parent asset's
		// SCS; writing here would corrupt the parent for every descendant.
		USCS_Node* InheritedNode = nullptr;
		UBlueprint* OwningBP = nullptr;
		for (UClass* ParentClass = Blueprint->ParentClass; ParentClass && !InheritedNode; )
		{
			UBlueprint* ParentBP = Cast<UBlueprint>(ParentClass->ClassGeneratedBy);
			if (!ParentBP)
			{
				break;
			}
			if (ParentBP->SimpleConstructionScript)
			{
				for (USCS_Node* Candidate : ParentBP->SimpleConstructionScript->GetAllNodes())
				{
					if (Candidate && Candidate->GetVariableName().ToString() == ComponentName)
					{
						InheritedNode = Candidate;
						OwningBP = ParentBP;
						break;
					}
				}
			}
			ParentClass = ParentBP->ParentClass;
		}
		if (InheritedNode && OwningBP)
		{
			return MCPError(FString::Printf(TEXT("Component '%s' is declared on parent Blueprint '%s'. Call swap_component_class on that asset; child-Blueprint overrides are not migrated by this action"), *ComponentName, *OwningBP->GetPathName()));
		}
		return MCPError(FString::Printf(TEXT("Component '%s' is not a component of this blueprint's own construction script (components: %s). Native C++ components cannot be swapped"), *ComponentName, Available.IsEmpty() ? TEXT("(none)") : *FString::Join(Available, TEXT(", "))));
	}

	if (Node == SCS->GetDefaultSceneRootNode())
	{
		return MCPError(FString::Printf(TEXT("Component '%s' is the DefaultSceneRoot node, which is managed by the engine and cannot be swapped; add a scene component and make it the root instead"), *ComponentName));
	}

	UActorComponent* OldTemplate = Node->ComponentTemplate;
	if (!OldTemplate)
	{
		return MCPError(FString::Printf(TEXT("Component '%s' has no ComponentTemplate; compile the blueprint and retry"), *ComponentName));
	}
	UClass* OldClass = OldTemplate->GetClass();

	UClass* NewClass = MCPResolveClassOfType(NewClassName, UActorComponent::StaticClass());
	if (!NewClass)
	{
		return MCPClassNotFoundError(NewClassName, TEXT("newClass"));
	}
	if (auto Err = MCPCheckClassUsable(NewClassName, NewClass, UActorComponent::StaticClass())) return Err;
	// A blueprint component asset resolves to its skeleton class first; the
	// skeleton is not instantiable, so use the generated class.
	if (UBlueprint* OwnerBP = UBlueprint::GetBlueprintFromClass(NewClass))
	{
		if (OwnerBP->GeneratedClass.Get() && OwnerBP->GeneratedClass.Get() != NewClass)
		{
			NewClass = OwnerBP->GeneratedClass.Get();
		}
	}
	if (NewClass->HasAnyClassFlags(CLASS_NewerVersionExists))
	{
		return MCPError(FString::Printf(TEXT("Class '%s' is stale (replaced by a newer version) and cannot be used as a component template"), *NewClass->GetName()));
	}
	if (NewClass == OldClass)
	{
		return MCPError(FString::Printf(TEXT("Component '%s' is already a %s"), *ComponentName, *OldClass->GetName()));
	}

	// Scene and non-scene components occupy different places in the
	// hierarchy (attachment, transform, children); swapping across that line
	// cannot preserve it.
	const bool bOldScene = OldClass->IsChildOf(USceneComponent::StaticClass());
	const bool bNewScene = NewClass->IsChildOf(USceneComponent::StaticClass());
	if (bOldScene != bNewScene)
	{
		return MCPError(FString::Printf(TEXT("Cannot swap %s component '%s' to %s class '%s': scene and non-scene components occupy different places in the hierarchy (attachment, transform, children). Remove and re-add the component instead"),
			bOldScene ? TEXT("scene") : TEXT("non-scene"), *ComponentName,
			bNewScene ? TEXT("scene") : TEXT("non-scene"), *NewClass->GetName()));
	}

	const bool bAllowUnrelated = OptionalBool(Params, TEXT("allowUnrelated"), false);
	if (!NewClass->IsChildOf(OldClass) && !bAllowUnrelated)
	{
		return MCPError(FString::Printf(TEXT("'%s' is not a subclass of '%s'. Pass allowUnrelated=true to swap anyway: only properties present on both classes are copied, and graph nodes calling old-class functions may fail to compile"), *NewClass->GetName(), *OldClass->GetName()));
	}

	// Child blueprints may hold ICH override templates for this component
	// (per-child value edits). Their records are keyed to the old class, so
	// the engine discards them on the child's next compile once the class
	// moves - refuse with their list rather than silently dropping values.
	const FComponentKey Key(Node);
	{
		TArray<FString> OverridingChildren;
		TArray<UClass*> Derived;
		GetDerivedClasses(GeneratedClass, Derived, /*bRecursive=*/true);
		for (UClass* DerivedClass : Derived)
		{
			if (!DerivedClass || DerivedClass->HasAnyClassFlags(CLASS_NewerVersionExists))
			{
				continue;
			}
			UBlueprint* ChildBP = UBlueprint::GetBlueprintFromClass(DerivedClass);
			if (!ChildBP || ChildBP == Blueprint || ChildBP->GeneratedClass.Get() != DerivedClass)
			{
				continue;
			}
			// A garbage-marked child (cleaned up by a previous call) still
			// sits in the derived-class lists until GC; its overrides are
			// going away, not worth refusing the swap for.
			if (ChildBP->GetPackage() && ChildBP->GetPackage()->HasAnyFlags(RF_MirroredGarbage))
			{
				continue;
			}
			UInheritableComponentHandler* ChildICH = ChildBP->GetInheritableComponentHandler(/*bCreateIfNecessary=*/false);
			if (ChildICH && ChildICH->GetOverridenComponentTemplate(Key))
			{
				OverridingChildren.Add(ChildBP->GetPathName());
			}
		}
		if (OverridingChildren.Num() > 0)
		{
			return MCPError(FString::Printf(TEXT("Component '%s' has InheritableComponentHandler overrides in loaded child Blueprint(s): %s. Swapping the class would silently drop those overrides on the children's next compile; clear the overrides first, then swap"), *ComponentName, *FString::Join(OverridingChildren, TEXT(", "))));
		}
	}

	const FString TemplateName = OldTemplate->GetName();
	UActorComponent* NewTemplate = nullptr;

	{
		FScopedTransaction Transaction(NSLOCTEXT("UEMCP", "SwapBlueprintComponentClass", "MCP Swap Blueprint Component Class"));
		Blueprint->Modify();
		SCS->Modify();
		Node->Modify();
		OldTemplate->Modify();

		// Build the new template beside the old one (same outer, temporary
		// name), then carry the designer's changes over. The delta is taken
		// against the old class defaults, so values the designer never
		// touched keep the new class's own defaults.
		const FName TempName = MakeUniqueObjectName(GeneratedClass, NewClass, FName(*(TemplateName + TEXT("_SwapTmp"))));
		NewTemplate = NewObject<UActorComponent>(GeneratedClass, NewClass, TempName, RF_ArchetypeObject | RF_Transactional | RF_Public);
		NewTemplate->Modify();
		{
			UEngine::FCopyPropertiesForUnrelatedObjectsParams CopyParams;
			CopyParams.SourceObjectArchetype = OldClass->GetDefaultObject();
			CopyParams.bReplaceObjectClassReferences = false;
			CopyParams.bNotifyObjectReplacement = false;
			UEngine::CopyPropertiesForUnrelatedObjects(OldTemplate, NewTemplate, CopyParams);
		}

		// Retire the old template and give the new one its name. Template
		// and variable names must stay in sync (USCS_Node::NameWasModified),
		// and the node itself (guid, children, attach data) is kept.
		FLinkerLoad::InvalidateExport(OldTemplate);
		OldTemplate->Rename(nullptr, GetTransientPackage(), REN_DoNotDirty | REN_DontCreateRedirectors);
		while (UObject* Collision = FindObject<UObject>(GeneratedClass, *TemplateName))
		{
			Collision->Rename(nullptr, GetTransientPackage(), REN_DoNotDirty | REN_DontCreateRedirectors);
		}
		NewTemplate->Rename(*TemplateName, GeneratedClass, REN_DoNotDirty | REN_DontCreateRedirectors);
		Node->ComponentClass = NewClass;
		Node->ComponentTemplate = NewTemplate;

		// Variable getters and other nodes typed by the component class pick
		// up the new type.
		FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);
		FBlueprintEditorUtils::RefreshAllNodes(Blueprint);
	}

	FKismetEditorUtilities::CompileBlueprint(Blueprint);
	SaveAssetPackage(Blueprint);

	auto Result = MCPSuccess();
	MCPSetUpdated(Result);
	Result->SetStringField(TEXT("blueprintPath"), Blueprint->GetPathName());
	Result->SetStringField(TEXT("componentName"), ComponentName);
	Result->SetStringField(TEXT("name"), Node->GetVariableName().ToString());
	Result->SetStringField(TEXT("oldClass"), OldClass->GetName());
	Result->SetStringField(TEXT("class"), NewClass->GetName());
	Result->SetArrayField(TEXT("components"), BpCompComponentTree(SCS));
	return MCPResult(Result);
}
