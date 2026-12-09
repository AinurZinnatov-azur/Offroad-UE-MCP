#pragma once

// Helpers shared between BlueprintHandlers.cpp and BlueprintHandlers_Graph.cpp
// after the file was split. Kept in Private/ because it is internal to the
// plugin - no downstream code is expected to include this.

#include "CoreMinimal.h"
#include "Dom/JsonValue.h"

class UBlueprint;
class UActorComponent;
class UEdGraph;
class UEdGraphNode;
class UEdGraphPin;
class USCS_Node;
struct FEdGraphPinType;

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

// Human-readable token for a pin type ("exec", "struct:Vector",
// "array:int"). Monolith grammar. Deliberately a different format from
// DiffHandlers.cpp's PinTypeToShortString, whose tokens exist to be diff-
// stable, not readable. Defined in BlueprintHandlers_Pins.cpp; the pin
// tasks reuse it for their rows and miss errors.
FString PinTypeToString(const FEdGraphPinType& PinType);

// The node's non-hidden pins as {name, direction, type, linked} rows - the
// re-read the pin-structure actions return after every write, so the caller
// sees the post-write state without a second read call. Defined in
// BlueprintHandlers_Pins.cpp.
TArray<TSharedPtr<FJsonValue>> BPNodePinArray(const UEdGraphNode* Node);

// Find a component on the blueprint's own SimpleConstructionScript by its
// variable name ("Mesh"; template object names carry a _GEN_VARIABLE suffix,
// so a bare template-name match is accepted too, same rule remove_component
// applies). On a miss returns nullptr and fills OutAvailable with the own
// component names for the error message. Defined in
// BlueprintHandlers_Components.cpp; the rename/duplicate/swap actions share
// it.
USCS_Node* FindSCSNodeByName(UBlueprint* Blueprint, const FString& ComponentName, TArray<FString>& OutAvailable);
