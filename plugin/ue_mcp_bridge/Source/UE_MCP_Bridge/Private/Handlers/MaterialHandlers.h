#pragma once

#include "CoreMinimal.h"
#include "Dom/JsonValue.h"
#include "Dom/JsonObject.h"

// One material output slot: the EMaterialProperty it compiles into and the
// canonical name that ParseMaterialProperty / connect_to_material_property
// spell it with. The graph-inspection read handlers iterate the whole table
// to enumerate every output a connection can land in.
struct FMCPMaterialOutputEntry
{
	EMaterialProperty Property;
	const TCHAR* Name;
};

class FMaterialHandlers
{
public:
	static void RegisterHandlers(class FMCPHandlerRegistry& Registry);

private:
	static TSharedPtr<FJsonValue> ListExpressionTypes(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> CreateMaterial(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ReadMaterial(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> SetMaterialShadingModel(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> SetMaterialBlendMode(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> SetMaterialDomain(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> SetMaterialBaseColor(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> AddMaterialExpression(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ListMaterialExpressions(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ListMaterialParameters(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> RecompileMaterial(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> CreateMaterialInstance(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> SetMaterialParameter(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ReadMaterialInstance(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> SetMaterialInstanceParent(const TSharedPtr<FJsonObject>& Params);
	// #594 batch reparent + reassign params across many Material Instances
	static TSharedPtr<FJsonValue> BatchSetInstances(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ClearMaterialInstanceParameters(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ListMaterialStaticSwitches(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> SetMaterialStaticSwitch(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> SetExpressionValue(const TSharedPtr<FJsonObject>& Params);
	// #617 read/write a MaterialExpressionCustom's HLSL Code, inputs, output type
	static TSharedPtr<FJsonValue> SetCustomExpression(const TSharedPtr<FJsonObject>& Params);

	// Name-based handlers matching TS tool expectations
	static TSharedPtr<FJsonValue> ConnectTextureToMaterial(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ConnectMaterialExpressions(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ConnectToMaterialProperty(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> DeleteMaterialExpression(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> DisconnectMaterialProperty(const TSharedPtr<FJsonObject>& Params);

	// Read-only graph inspection: expression-to-expression and
	// expression-to-output connections, one expression's pin wiring, the pin
	// names an expression class exposes, and the downstream paths of one
	// parameter.
	static TSharedPtr<FJsonValue> GetMaterialConnectionGraph(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> GetMaterialExpressionConnections(const TSharedPtr<FJsonObject>& Params);
	// The report body get_material_expression_connections returns for one
	// expression, also embedded in the replace_material_expression response so
	// the caller sees the resulting wiring without a second call.
	static void MCPAppendExpressionConnections(TSharedPtr<FJsonObject>& Result, UMaterial* Material, UMaterialExpression* Target);
	static TSharedPtr<FJsonValue> GetMaterialExpressionPinInfo(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> TraceMaterialParameter(const TSharedPtr<FJsonObject>& Params);

	// Graph write actions: batch move expressions (absolute or relative), set
	// a node caption (Desc) without touching the object name, and the built-in
	// engine layouter for a material or material function graph.
	static TSharedPtr<FJsonValue> MoveMaterialExpression(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> RenameMaterialExpression(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> AutoLayoutMaterial(const TSharedPtr<FJsonObject>& Params);

	// Swap one expression for a new class at the same position: recorded inputs
	// and consumers reconnect by pin name with an index fallback, the material
	// output consumer through the ClearPropertyUseConstant wiring path, and
	// caller properties land through MCPJsonProperty. The response embeds the
	// new expression's connection report (get_material_expression_connections
	// shape) so the caller sees the resulting wiring without a second call.
	static TSharedPtr<FJsonValue> ReplaceMaterialExpression(const TSharedPtr<FJsonObject>& Params);

	// MaterialInterface descendants via Asset Registry referencer BFS
	// (MaterialInstanceConstant rows only; unsaved in-memory instances are
	// invisible to the registry, which the action description states).
	static TSharedPtr<FJsonValue> ListMaterialInstances(const TSharedPtr<FJsonObject>& Params);

	// Helper to load a UMaterial from an asset path
	static UMaterial* LoadMaterialFromPath(const FString& AssetPath);

	// Helper to load a UMaterialInstanceConstant from an asset path
	static UMaterialInstanceConstant* LoadMaterialInstanceFromPath(const FString& AssetPath);

	// Helper to convert shading model string to enum
	static EMaterialShadingModel ParseShadingModel(const FString& ShadingModelStr);
	static FString ShadingModelToString(EMaterialShadingModel ShadingModel);

	// Helper to map material property name string to EMaterialProperty enum
	static bool ParseMaterialProperty(const FString& PropertyName, EMaterialProperty& OutProperty);

	// Every material output slot, in the order the graph-inspection handlers
	// report connections into them. Defined next to ParseMaterialProperty so
	// the forward (name -> property) and reverse directions stay one table.
	static TConstArrayView<FMCPMaterialOutputEntry> GetMaterialOutputEntries();

	// Reverse of ParseMaterialProperty: the canonical name an EMaterialProperty
	// is reported under - the same spelling connect_to_material_property
	// accepts. Empty when the property has no direct-connection slot.
	static FString MaterialPropertyToName(EMaterialProperty Property);

	// Resolve an EMaterialProperty to its backing FExpressionInput* on the
	// material's editor-only data. Returns nullptr when the property is not
	// one of the supported direct-connection slots. Centralises the switch
	// that previously lived verbatim in three places.
	static FExpressionInput* GetMaterialPropertyInput(
		class UMaterialEditorOnlyData* EditorOnlyData,
		EMaterialProperty MatProperty);

	// Clear the UseConstant flag on one material output's editor-only input.
	// A scripted connect does not clear it the way the material editor does
	// when it links a root pin, and the compiler then emits the constant even
	// though an expression is connected. Callers that wire an output call this
	// right after connecting. Returns true when the flag was set and got
	// cleared here, so an idempotent reconnect can tell a stale constant from
	// a clean one. Adapted from Monolith's ClearUseConstant (MIT).
	static bool ClearPropertyUseConstant(
		class UMaterialEditorOnlyData* EditorOnlyData,
		EMaterialProperty Property);

	// Helper to find an expression by name (description or class) within a material
	static UMaterialExpression* FindExpressionByName(UMaterial* Material, const FString& ExpressionName);

	// Resolve an expression the way the graph-inspection handlers spell names:
	// exact object name first, then the display name the read responses report
	// (the parameter name for parameter expressions), then the legacy
	// FindExpressionByName spellings (Desc, class name, index). The graph write
	// actions share this so a name that reads resolves and writes too.
	static UMaterialExpression* ResolveExpressionByName(UMaterial* Material, const FString& ExpressionName);

	// v0.7.9 - material depth
	static TSharedPtr<FJsonValue> DuplicateMaterial(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ValidateMaterial(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> GetMaterialShaderStats(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ExportMaterialGraph(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ImportMaterialGraph(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> BuildMaterialGraph(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> RenderMaterialPreview(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> BeginMaterialTransaction(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> EndMaterialTransaction(const TSharedPtr<FJsonObject>& Params);

	// #225: single-call simple material authoring + EMaterialUsage flag
	static TSharedPtr<FJsonValue> CreateMaterialSimple(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> SetMaterialUsage(const TSharedPtr<FJsonObject>& Params);

	// #463: MaterialFunction creation + expression authoring inside functions.
	// Material asset authoring API exists; MaterialFunction was the gap.
	static TSharedPtr<FJsonValue> CreateMaterialFunction(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> AddMaterialFunctionExpression(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ConnectMaterialFunctionExpressions(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ListMaterialFunctionExpressions(const TSharedPtr<FJsonObject>& Params);
};
