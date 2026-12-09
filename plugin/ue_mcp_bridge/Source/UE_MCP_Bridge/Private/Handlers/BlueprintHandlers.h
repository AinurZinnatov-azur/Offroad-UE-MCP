#pragma once

#include "CoreMinimal.h"
#include "Dom/JsonValue.h"
#include "Dom/JsonObject.h"

class FBlueprintHandlers
{
public:
	// Register all blueprint handlers
	static void RegisterHandlers(class FMCPHandlerRegistry& Registry);

	// Reusable type-string -> pin-type resolver. Shared with other categories
	// (e.g. AssetHandlers UserDefinedStruct authoring, #735) so a single mapping
	// of "bool"/"int"/"Vector"/"Actor*"/etc. serves every authoring surface.
	static struct FEdGraphPinType MakePinType(const FString& TypeStr);

private:
	// Handler implementations
	static TSharedPtr<FJsonValue> CreateBlueprint(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ReadBlueprint(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> AddVariable(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> AddComponent(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> AddBlueprintInterface(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> CompileBlueprint(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> SearchNodeTypes(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ListNodeTypes(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ListBlueprintVariables(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> SetVariableProperties(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> CreateFunction(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ListBlueprintFunctions(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> AddNode(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ReadBlueprintGraph(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> AddEventDispatcher(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> RenameFunction(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> DeleteFunction(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> CreateBlueprintInterface(const TSharedPtr<FJsonObject>& Params);
	// #688: override an inherited interface / parent (virtual) function with the
	// correct signature so it binds as the override; plus list what can be overridden.
	static TSharedPtr<FJsonValue> OverrideFunction(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ListOverridableFunctions(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ConnectPins(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> DeleteNode(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> SetNodeProperty(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ListGraphs(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ResolveGraph(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> SetComponentProperty(const TSharedPtr<FJsonObject>& Params);
	// #442: dedicated OverrideMaterials writer for mesh-component templates.
	static TSharedPtr<FJsonValue> SetComponentOverrideMaterials(const TSharedPtr<FJsonObject>& Params);
	// #457: timeline track authoring (float / vector / linear-color / event).
	static TSharedPtr<FJsonValue> AddTimelineTrack(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> SetClassDefault(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> RemoveComponent(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> DeleteVariable(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> AddFunctionParameter(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> SetVariableDefault(const TSharedPtr<FJsonObject>& Params);

	// v0.7.8 - agent-ergonomics additions (stubs)
	static TSharedPtr<FJsonValue> ReadBlueprintGraphSummary(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> GetBlueprintExecutionFlow(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> GetBlueprintDependencies(const TSharedPtr<FJsonObject>& Params);

	// v0.7.11 - BP authoring depth
	static TSharedPtr<FJsonValue> DuplicateBlueprint(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> AddLocalVariable(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ListLocalVariables(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ValidateBlueprint(const TSharedPtr<FJsonObject>& Params);

	// v0.7.11 - issue fixes
	static TSharedPtr<FJsonValue> ReadComponentProperties(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ReadNodeProperty(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ReparentComponent(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> SetActorTickSettings(const TSharedPtr<FJsonObject>& Params);

	// v0.7.12 - issue #128 - read single component property (inherited-aware)
	static TSharedPtr<FJsonValue> GetComponentProperty(const TSharedPtr<FJsonObject>& Params);

	// v0.7.17 issue #130: bulk graph node import via T3D copy/paste
	static TSharedPtr<FJsonValue> ExportNodesT3D(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ImportNodesT3D(const TSharedPtr<FJsonObject>& Params);

	// v0.7.18 issue #138: reparent a Blueprint to a new parent class.
	static TSharedPtr<FJsonValue> ReparentBlueprint(const TSharedPtr<FJsonObject>& Params);
	// #580 flush orphaned InheritableComponentHandler override records
	static TSharedPtr<FJsonValue> FlushInheritableComponentHandler(const TSharedPtr<FJsonObject>& Params);

	// issues #182/#183: C++ class CDO property access
	static TSharedPtr<FJsonValue> SetCdoProperty(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> GetCdoProperties(const TSharedPtr<FJsonObject>& Params);

	// issue #195: run construction script and inspect resulting components
	static TSharedPtr<FJsonValue> RunConstructionScript(const TSharedPtr<FJsonObject>& Params);

	// v1.0.0-rc.15 - agent-friendly BP authoring (#284 #285 #267 #277)
	static TSharedPtr<FJsonValue> CompileBlueprints(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> CleanupGraph(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ConnectPinsBatch(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> SetNodePosition(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> AutoLayoutGraph(const TSharedPtr<FJsonObject>& Params);
	// #419: SetCapsuleSize on CapsuleComponent BP templates (UFUNCTION setter
	// path; raw property writes leave the visualizer stale)
	static TSharedPtr<FJsonValue> SetCapsuleSize(const TSharedPtr<FJsonObject>& Params);

	// Helper functions
	static class UBlueprint* LoadBlueprint(const FString& AssetPath);
	static class UEdGraph* FindGraph(class UBlueprint* Blueprint, const FString& GraphName);
	static class UEdGraphNode* FindNodeByGuidOrName(class UEdGraph* Graph, const FString& NodeId);

	// Phase 3 pin actions: resolve the target node, searching every graph when
	// GraphName is empty. OutError names what was searched on a miss. Shared
	// by split/recombine/add/remove pin; defined in BlueprintHandlers_Pins.cpp.
	static class UEdGraphNode* ResolveNodeForEdit(class UBlueprint* Blueprint, const FString& GraphName, const FString& NodeId, FString& OutError);

	// Phase 3 (plan 2026-12-09, task 4): read-only graph search + variable
	// reference audit, adapted from Monolith.
	static TSharedPtr<FJsonValue> SearchBlueprintNodes(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> FindVariableReferences(const TSharedPtr<FJsonObject>& Params);

	// Phase 3 (plan 2026-12-09, task 5): pin-structure edits on graph nodes,
	// adapted from Monolith.
	static TSharedPtr<FJsonValue> SplitPin(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> RecombinePin(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> AddPin(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> RemovePin(const TSharedPtr<FJsonObject>& Params);

	// Phase 3 (plan 2026-12-09, task 6): promote one pin to a member variable,
	// adapted from Monolith (the Get/Set mapping follows the editor action).
	static TSharedPtr<FJsonValue> PromotePinToVariable(const TSharedPtr<FJsonObject>& Params);

	// Phase 3 (plan 2026-12-09, task 7): retype a member variable
	// (Monolith set_variable_type) and bind a custom event carrying the
	// delegate's signature to a delegate pin (Monolith add_event_for_delegate).
	static TSharedPtr<FJsonValue> SetVariableType(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> AddEventForDelegate(const TSharedPtr<FJsonObject>& Params);

	// Component-structure edits on the SCS (Monolith rename_component /
	// duplicate_component / swap_component_class): rename a component's
	// member variable, copy one with its template values and parent, and
	// move one to a new class carrying the property values the classes share.
	static TSharedPtr<FJsonValue> RenameComponent(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> DuplicateComponent(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> SwapComponentClass(const TSharedPtr<FJsonObject>& Params);
};
