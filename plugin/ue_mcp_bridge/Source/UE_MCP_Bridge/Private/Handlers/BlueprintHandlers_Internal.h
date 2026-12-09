#pragma once

// Helpers shared between BlueprintHandlers.cpp and BlueprintHandlers_Graph.cpp
// after the file was split. Kept in Private/ because it is internal to the
// plugin - no downstream code is expected to include this.

#include "CoreMinimal.h"

class UBlueprint;
class UActorComponent;
class UEdGraph;
class UEdGraphNode;
class UEdGraphPin;

// Resolve the named component template on a blueprint, honouring inheritance.
// See definition in BlueprintHandlers_Graph.cpp for the full contract (bForWrite
// semantics, ICH-override creation on write, CDO fallback on read, etc.).
UActorComponent* ResolveComponentTemplate(
	UBlueprint* Blueprint,
	const FString& ComponentName,
	bool bForWrite,
	bool& bOutIsInherited,
	TArray<FString>& OutAvailable);

// Classify a graph against the blueprint's top-level arrays: "event"
// (ubergraph page), "function", "macro", "delegate_signature", "interface",
// "collapsed" (nested graph in no top-level array - a collapsed-graph
// composite or macro-instance internals), "unknown". Defined in
// BlueprintHandlers_Graph.cpp; shared by the blueprint read actions and the
// pin/variable/component tasks that follow.
FString ClassifyGraphType(const UBlueprint* Blueprint, const UEdGraph* Graph);

// Find an editable pin on a node by name (exact match first, then
// case-insensitive). On a miss returns nullptr and fills OutError with the
// node title and up to 20 available pin names. Defined in
// BlueprintHandlers_Graph.cpp.
UEdGraphPin* FindPinForEdit(UEdGraphNode* Node, const FString& PinName, FString& OutError);
