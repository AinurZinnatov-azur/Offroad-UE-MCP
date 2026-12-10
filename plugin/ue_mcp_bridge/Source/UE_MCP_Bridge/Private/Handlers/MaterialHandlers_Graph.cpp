// Portions adapted from Monolith (MIT, github.com/tumourlove/monolith).
// Split from MaterialHandlers.cpp to keep that file under 3k lines.
// All functions below are still members of FMaterialHandlers - this file is a
// translation-unit partition, not a new class. Handler registration
// stays in MaterialHandlers.cpp::RegisterHandlers.

#include "MaterialHandlers.h"
#include "HandlerRegistry.h"
#include "HandlerUtils.h"
#include "HandlerJsonProperty.h"
#include "JsonSerializer.h"
#include "Materials/Material.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Materials/MaterialExpressionTextureSample.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionConstant3Vector.h"
#include "Materials/MaterialExpressionConstant4Vector.h"
#include "Materials/MaterialExpressionScalarParameter.h"
#include "Materials/MaterialExpressionVectorParameter.h"
#include "Materials/MaterialExpressionTextureSampleParameter2D.h"
#include "Materials/MaterialExpressionMultiply.h"
#include "Materials/MaterialExpressionAdd.h"
#include "Materials/MaterialExpressionLinearInterpolate.h"
#include "Materials/MaterialExpressionNamedReroute.h"
#include "Materials/MaterialExpressionParameter.h"
#include "Materials/MaterialExpressionTextureSampleParameter.h"
#include "Materials/MaterialFunction.h"
#include "MaterialEditingLibrary.h"
#include "MaterialGraph/MaterialGraphNode.h"
#include "ScopedTransaction.h"
#include "Engine/Texture.h"
#include "Engine/Texture2D.h"
#include "UObject/Package.h"
#include "Misc/PackageName.h"
#include "UObject/SavePackage.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"


TSharedPtr<FJsonValue> FMaterialHandlers::ConnectTextureToMaterial(const TSharedPtr<FJsonObject>& Params)
{
	FString MaterialPath;
	if (auto Err = RequireStringAlt(Params, TEXT("materialPath"), TEXT("path"), MaterialPath)) return Err;
	if (MaterialPath.IsEmpty())
	{
		Params->TryGetStringField(TEXT("assetPath"), MaterialPath);
		if (MaterialPath.IsEmpty())
		{
			return MCPError(TEXT("Missing required parameter 'materialPath' (or 'path')"));
		}
	}

	FString TexturePath;
	if (auto Err = RequireString(Params, TEXT("texturePath"), TexturePath)) return Err;

	FString PropertyName = TEXT("BaseColor");
	if (!Params->TryGetStringField(TEXT("property"), PropertyName))
	{
		Params->TryGetStringField(TEXT("materialProperty"), PropertyName);
	}

	UMaterial* Material = LoadMaterialFromPath(MaterialPath);
	if (!Material)
	{
		return MCPError(FString::Printf(TEXT("Failed to load material at '%s'"), *MaterialPath));
	}

	// Load the texture
	UTexture* Texture = Cast<UTexture>(StaticLoadObject(UTexture::StaticClass(), nullptr, *TexturePath));
	if (!Texture)
	{
		Texture = Cast<UTexture>(StaticLoadObject(UTexture::StaticClass(), nullptr,
			*(TEXT("Texture2D'") + TexturePath + TEXT("'"))));
	}
	if (!Texture)
	{
		return MCPError(FString::Printf(TEXT("Failed to load texture at '%s'"), *TexturePath));
	}

	EMaterialProperty MatProperty;
	if (!ParseMaterialProperty(PropertyName, MatProperty))
	{
		return MCPError(FString::Printf(TEXT("Unknown material property '%s'"), *PropertyName));
	}

	Material->PreEditChange(nullptr);

	// Create a TextureSample expression.
	// Note: connect_texture_to_material adds a new TextureSample node every call
	// (not natural-key idempotent). Use connect_material_expressions with named
	// source/target expressions if idempotency is required.
	UMaterialExpressionTextureSample* TextureSampleExpr = NewObject<UMaterialExpressionTextureSample>(Material);
	TextureSampleExpr->Texture = Texture;
	TextureSampleExpr->MaterialExpressionEditorX = -400;
	TextureSampleExpr->MaterialExpressionEditorY = 0;

	Material->GetExpressionCollection().AddExpression(TextureSampleExpr);

	// Connect RGB output (index 0) to the requested material property
	UMaterialEditorOnlyData* EditorOnlyData = Material->GetEditorOnlyData();
	if (FExpressionInput* PropertyInput = GetMaterialPropertyInput(EditorOnlyData, MatProperty))
	{
		PropertyInput->Connect(0, TextureSampleExpr);
		ClearPropertyUseConstant(EditorOnlyData, MatProperty);
	}

	Material->PostEditChange();
	Material->MarkPackageDirty();

	auto Result = MCPSuccess();
	MCPSetUpdated(Result);
	Result->SetStringField(TEXT("materialPath"), Material->GetPathName());
	Result->SetStringField(TEXT("texturePath"), Texture->GetPathName());
	Result->SetStringField(TEXT("property"), PropertyName);
	Result->SetNumberField(TEXT("expressionCount"), Material->GetExpressions().Num());

	return MCPResult(Result);
}


TSharedPtr<FJsonValue> FMaterialHandlers::ConnectMaterialExpressions(const TSharedPtr<FJsonObject>& Params)
{
	FString MaterialPath;
	if (auto Err = RequireStringAlt(Params, TEXT("materialPath"), TEXT("path"), MaterialPath)) return Err;
	if (MaterialPath.IsEmpty())
	{
		Params->TryGetStringField(TEXT("assetPath"), MaterialPath);
		if (MaterialPath.IsEmpty())
		{
			return MCPError(TEXT("Missing required parameter 'materialPath' (or 'path')"));
		}
	}

	FString SourceExpressionName;
	if (auto Err = RequireString(Params, TEXT("sourceExpression"), SourceExpressionName)) return Err;

	FString TargetExpressionName;
	if (auto Err = RequireString(Params, TEXT("targetExpression"), TargetExpressionName)) return Err;

	// Source/target output/input can be specified by name or index
	FString SourceOutputName = OptionalString(Params, TEXT("sourceOutput"));
	FString TargetInputName = OptionalString(Params, TEXT("targetInput"));

	UMaterial* Material = LoadMaterialFromPath(MaterialPath);
	if (!Material)
	{
		return MCPError(FString::Printf(TEXT("Failed to load material at '%s'"), *MaterialPath));
	}

	UMaterialExpression* SourceExpression = FindExpressionByName(Material, SourceExpressionName);
	if (!SourceExpression)
	{
		return MCPError(FString::Printf(TEXT("Source expression '%s' not found"), *SourceExpressionName));
	}

	UMaterialExpression* TargetExpression = FindExpressionByName(Material, TargetExpressionName);
	if (!TargetExpression)
	{
		return MCPError(FString::Printf(TEXT("Target expression '%s' not found"), *TargetExpressionName));
	}

	// Resolve source output index. Track whether we matched a named pin so
	// unknown names fail loudly instead of silently aliasing to index 0
	// and overwriting whatever connection lives there (#318).
	int32 SourceOutputIndex = 0;
	bool bSourceOutputResolved = SourceOutputName.IsEmpty(); // empty == "use default 0"
	if (!SourceOutputName.IsEmpty())
	{
		if (SourceOutputName.IsNumeric())
		{
			SourceOutputIndex = FCString::Atoi(*SourceOutputName);
			bSourceOutputResolved = true;
		}
		else
		{
			TArray<FExpressionOutput>& Outputs = SourceExpression->GetOutputs();
			for (int32 i = 0; i < Outputs.Num(); i++)
			{
				if (Outputs[i].OutputName.ToString().Equals(SourceOutputName, ESearchCase::IgnoreCase))
				{
					SourceOutputIndex = i;
					bSourceOutputResolved = true;
					break;
				}
			}
			if (!bSourceOutputResolved)
			{
				TArray<FString> Names;
				for (const FExpressionOutput& O : Outputs) { Names.Add(O.OutputName.ToString()); }
				return MCPError(FString::Printf(
					TEXT("Source output '%s' not found on '%s'. Available: [%s]"),
					*SourceOutputName, *SourceExpressionName,
					*FString::Join(Names, TEXT(", "))));
			}
		}
	}

	// Resolve target input index. Same loud-fail rule (#318) - this is the
	// case that previously aliased unknown names to A/RGB and clobbered prior
	// wiring.
	int32 TargetInputIndex = 0;
	bool bTargetInputResolved = TargetInputName.IsEmpty();
	if (!TargetInputName.IsEmpty())
	{
		if (TargetInputName.IsNumeric())
		{
			TargetInputIndex = FCString::Atoi(*TargetInputName);
			bTargetInputResolved = true;
		}
		else
		{
			for (int32 i = 0; ; i++)
			{
				FExpressionInput* Input = TargetExpression->GetInput(i);
				if (!Input) break;
				FName InputName = TargetExpression->GetInputName(i);
				if (InputName.ToString().Equals(TargetInputName, ESearchCase::IgnoreCase))
				{
					TargetInputIndex = i;
					bTargetInputResolved = true;
					break;
				}
			}
			if (!bTargetInputResolved)
			{
				TArray<FString> Names;
				for (int32 i = 0; ; i++)
				{
					if (!TargetExpression->GetInput(i)) break;
					Names.Add(TargetExpression->GetInputName(i).ToString());
				}
				return MCPError(FString::Printf(
					TEXT("Target input '%s' not found on '%s'. Available: [%s]"),
					*TargetInputName, *TargetExpressionName,
					*FString::Join(Names, TEXT(", "))));
			}
		}
	}

	FExpressionInput* TargetInput = TargetExpression->GetInput(TargetInputIndex);
	if (!TargetInput)
	{
		return MCPError(FString::Printf(TEXT("Target input index %d is out of range"), TargetInputIndex));
	}

	// Idempotency: already wired?
	if (TargetInput->Expression == SourceExpression && TargetInput->OutputIndex == SourceOutputIndex)
	{
		auto Existed = MCPSuccess();
		MCPSetExisted(Existed);
		Existed->SetStringField(TEXT("materialPath"), Material->GetPathName());
		Existed->SetStringField(TEXT("sourceExpression"), SourceExpressionName);
		Existed->SetStringField(TEXT("targetExpression"), TargetExpressionName);
		Existed->SetNumberField(TEXT("sourceOutputIndex"), SourceOutputIndex);
		Existed->SetNumberField(TEXT("targetInputIndex"), TargetInputIndex);
		return MCPResult(Existed);
	}

	Material->PreEditChange(nullptr);
	TargetInput->Connect(SourceOutputIndex, SourceExpression);
	Material->PostEditChange();
	Material->MarkPackageDirty();

	auto Result = MCPSuccess();
	MCPSetUpdated(Result);
	Result->SetStringField(TEXT("materialPath"), Material->GetPathName());
	Result->SetStringField(TEXT("sourceExpression"), SourceExpression->GetClass()->GetName());
	Result->SetStringField(TEXT("targetExpression"), TargetExpression->GetClass()->GetName());
	Result->SetNumberField(TEXT("sourceOutputIndex"), SourceOutputIndex);
	Result->SetNumberField(TEXT("targetInputIndex"), TargetInputIndex);
	// No rollback: no paired disconnect handler by names.

	return MCPResult(Result);
}


TSharedPtr<FJsonValue> FMaterialHandlers::ConnectToMaterialProperty(const TSharedPtr<FJsonObject>& Params)
{
	FString MaterialPath;
	if (auto Err = RequireStringAlt(Params, TEXT("materialPath"), TEXT("path"), MaterialPath)) return Err;
	if (MaterialPath.IsEmpty())
	{
		Params->TryGetStringField(TEXT("assetPath"), MaterialPath);
		if (MaterialPath.IsEmpty())
		{
			return MCPError(TEXT("Missing required parameter 'materialPath' (or 'path')"));
		}
	}

	FString ExpressionName;
	if (auto Err = RequireString(Params, TEXT("expressionName"), ExpressionName)) return Err;

	FString PropertyName;
	if (auto Err = RequireString(Params, TEXT("property"), PropertyName)) return Err;

	FString OutputName = OptionalString(Params, TEXT("outputName"));

	UMaterial* Material = LoadMaterialFromPath(MaterialPath);
	if (!Material)
	{
		return MCPError(FString::Printf(TEXT("Failed to load material at '%s'"), *MaterialPath));
	}

	UMaterialExpression* Expression = FindExpressionByName(Material, ExpressionName);
	if (!Expression)
	{
		return MCPError(FString::Printf(TEXT("Expression '%s' not found"), *ExpressionName));
	}

	// Resolve output index
	int32 OutputIndex = 0;
	if (!OutputName.IsEmpty())
	{
		if (OutputName.IsNumeric())
		{
			OutputIndex = FCString::Atoi(*OutputName);
		}
		else
		{
			TArray<FExpressionOutput>& Outputs = Expression->GetOutputs();
			for (int32 i = 0; i < Outputs.Num(); i++)
			{
				if (Outputs[i].OutputName.ToString().Equals(OutputName, ESearchCase::IgnoreCase))
				{
					OutputIndex = i;
					break;
				}
			}
		}
	}

	EMaterialProperty MatProperty;
	if (!ParseMaterialProperty(PropertyName, MatProperty))
	{
		return MCPError(FString::Printf(TEXT("Unknown material property '%s'"), *PropertyName));
	}

	Material->PreEditChange(nullptr);

	UMaterialEditorOnlyData* EditorOnlyData = Material->GetEditorOnlyData();
	if (!EditorOnlyData)
	{
		return MCPError(TEXT("Material has no editor-only data (is this material domain supported?)"));
	}
	FExpressionInput* PropertyInput = GetMaterialPropertyInput(EditorOnlyData, MatProperty);
	if (!PropertyInput)
	{
		return MCPError(FString::Printf(TEXT("Material property '%s' is not supported for direct connection"), *PropertyName));
	}

	// Idempotency
	if (PropertyInput->Expression == Expression && PropertyInput->OutputIndex == OutputIndex)
	{
		// A stale UseConstant=1 left by an older connect is exactly the broken
		// state this handler repairs, so the clear doubles as the check: only an
		// output that is already wired AND clean answers "existed". A repaired
		// one falls through to the normal update path below.
		if (!ClearPropertyUseConstant(EditorOnlyData, MatProperty))
		{
			auto Existed = MCPSuccess();
			MCPSetExisted(Existed);
			Existed->SetStringField(TEXT("materialPath"), Material->GetPathName());
			Existed->SetStringField(TEXT("expressionName"), ExpressionName);
			Existed->SetStringField(TEXT("property"), PropertyName);
			Existed->SetNumberField(TEXT("outputIndex"), OutputIndex);
			return MCPResult(Existed);
		}
	}

	PropertyInput->Connect(OutputIndex, Expression);
	ClearPropertyUseConstant(EditorOnlyData, MatProperty);

	Material->PostEditChange();
	Material->MarkPackageDirty();

	auto Result = MCPSuccess();
	MCPSetUpdated(Result);
	Result->SetStringField(TEXT("materialPath"), Material->GetPathName());
	Result->SetStringField(TEXT("expressionName"), ExpressionName);
	Result->SetStringField(TEXT("expressionClass"), Expression->GetClass()->GetName());
	Result->SetStringField(TEXT("property"), PropertyName);
	Result->SetNumberField(TEXT("outputIndex"), OutputIndex);

	// Rollback: disconnect_material_property
	TSharedPtr<FJsonObject> Payload = MakeShared<FJsonObject>();
	Payload->SetStringField(TEXT("materialPath"), Material->GetPathName());
	Payload->SetStringField(TEXT("property"), PropertyName);
	MCPSetRollback(Result, TEXT("disconnect_material_property"), Payload);

	return MCPResult(Result);
}


TSharedPtr<FJsonValue> FMaterialHandlers::DeleteMaterialExpression(const TSharedPtr<FJsonObject>& Params)
{
	FString MaterialPath;
	if (auto Err = RequireStringAlt(Params, TEXT("materialPath"), TEXT("path"), MaterialPath)) return Err;
	if (MaterialPath.IsEmpty())
	{
		Params->TryGetStringField(TEXT("assetPath"), MaterialPath);
		if (MaterialPath.IsEmpty())
		{
			return MCPError(TEXT("Missing required parameter 'materialPath' (or 'path')"));
		}
	}

	FString ExpressionName;
	if (auto Err = RequireString(Params, TEXT("expressionName"), ExpressionName)) return Err;

	UMaterial* Material = LoadMaterialFromPath(MaterialPath);
	if (!Material)
	{
		return MCPError(FString::Printf(TEXT("Failed to load material at '%s'"), *MaterialPath));
	}

	UMaterialExpression* Expression = FindExpressionByName(Material, ExpressionName);
	if (!Expression)
	{
		// Idempotent: already deleted
		auto Noop = MCPSuccess();
		Noop->SetStringField(TEXT("materialPath"), Material->GetPathName());
		Noop->SetStringField(TEXT("expressionName"), ExpressionName);
		Noop->SetBoolField(TEXT("alreadyDeleted"), true);
		return MCPResult(Noop);
	}

	FString DeletedClass = Expression->GetClass()->GetName();

	Material->PreEditChange(nullptr);

	// Disconnect all references from other expressions that point to this one
	for (UMaterialExpression* OtherExpr : Material->GetExpressions())
	{
		if (!OtherExpr || OtherExpr == Expression) continue;
		for (int32 i = 0; ; i++)
		{
			FExpressionInput* Input = OtherExpr->GetInput(i);
			if (!Input) break;
			if (Input->Expression == Expression)
			{
				Input->Expression = nullptr;
				Input->OutputIndex = 0;
			}
		}
	}

	// Disconnect any material property inputs that reference this expression
	UMaterialEditorOnlyData* EditorOnlyData = Material->GetEditorOnlyData();
	if (EditorOnlyData)
	{
		auto ClearIfMatch = [Expression](FExpressionInput& Input)
		{
			if (Input.Expression == Expression)
			{
				Input.Expression = nullptr;
				Input.OutputIndex = 0;
			}
		};
		ClearIfMatch(EditorOnlyData->BaseColor);
		ClearIfMatch(EditorOnlyData->Metallic);
		ClearIfMatch(EditorOnlyData->Specular);
		ClearIfMatch(EditorOnlyData->Roughness);
		ClearIfMatch(EditorOnlyData->Anisotropy);
		ClearIfMatch(EditorOnlyData->EmissiveColor);
		ClearIfMatch(EditorOnlyData->Opacity);
		ClearIfMatch(EditorOnlyData->OpacityMask);
		ClearIfMatch(EditorOnlyData->Normal);
		ClearIfMatch(EditorOnlyData->Tangent);
		ClearIfMatch(EditorOnlyData->WorldPositionOffset);
		ClearIfMatch(EditorOnlyData->SubsurfaceColor);
		ClearIfMatch(EditorOnlyData->AmbientOcclusion);
		ClearIfMatch(EditorOnlyData->Refraction);
		ClearIfMatch(EditorOnlyData->PixelDepthOffset);
	}

	Material->GetExpressionCollection().RemoveExpression(Expression);
	Material->PostEditChange();
	Material->MarkPackageDirty();

	auto Result = MCPSuccess();
	Result->SetStringField(TEXT("materialPath"), Material->GetPathName());
	Result->SetStringField(TEXT("deletedExpression"), ExpressionName);
	Result->SetStringField(TEXT("deletedClass"), DeletedClass);
	Result->SetNumberField(TEXT("expressionCount"), Material->GetExpressions().Num());
	Result->SetBoolField(TEXT("deleted"), true);
	// No rollback: would require snapshotting the expression and all its connections.

	return MCPResult(Result);
}

// ---------------------------------------------------------------------------
// disconnect_material_property -- Clear a material property input (#43)
// Params: materialPath, property (BaseColor, Normal, Roughness, etc.)
// ---------------------------------------------------------------------------


// ---------------------------------------------------------------------------
// disconnect_material_property -- Clear a material property input (#43)
// Params: materialPath, property (BaseColor, Normal, Roughness, etc.)
// ---------------------------------------------------------------------------
TSharedPtr<FJsonValue> FMaterialHandlers::DisconnectMaterialProperty(const TSharedPtr<FJsonObject>& Params)
{
	FString MaterialPath;
	if (auto Err = RequireStringAlt(Params, TEXT("materialPath"), TEXT("assetPath"), MaterialPath)) return Err;

	FString PropertyName;
	if (auto Err = RequireString(Params, TEXT("property"), PropertyName)) return Err;

	UMaterial* Material = LoadMaterialFromPath(MaterialPath);
	if (!Material)
	{
		return MCPError(FString::Printf(TEXT("Failed to load material at '%s'"), *MaterialPath));
	}

	UMaterialEditorOnlyData* EditorOnlyData = Material->GetEditorOnlyData();
	if (!EditorOnlyData)
	{
		return MCPError(TEXT("Material has no editor-only data"));
	}

	Material->PreEditChange(nullptr);

	auto ClearInput = [](FExpressionInput& Input)
	{
		Input.Expression = nullptr;
		Input.OutputIndex = 0;
	};

	FString LowerProp = PropertyName.ToLower();
	bool bFound = true;

	if (LowerProp == TEXT("basecolor")) ClearInput(EditorOnlyData->BaseColor);
	else if (LowerProp == TEXT("metallic")) ClearInput(EditorOnlyData->Metallic);
	else if (LowerProp == TEXT("specular")) ClearInput(EditorOnlyData->Specular);
	else if (LowerProp == TEXT("roughness")) ClearInput(EditorOnlyData->Roughness);
	else if (LowerProp == TEXT("anisotropy")) ClearInput(EditorOnlyData->Anisotropy);
	else if (LowerProp == TEXT("emissivecolor") || LowerProp == TEXT("emissive")) ClearInput(EditorOnlyData->EmissiveColor);
	else if (LowerProp == TEXT("opacity")) ClearInput(EditorOnlyData->Opacity);
	else if (LowerProp == TEXT("opacitymask")) ClearInput(EditorOnlyData->OpacityMask);
	else if (LowerProp == TEXT("normal")) ClearInput(EditorOnlyData->Normal);
	else if (LowerProp == TEXT("tangent")) ClearInput(EditorOnlyData->Tangent);
	else if (LowerProp == TEXT("worldpositionoffset")) ClearInput(EditorOnlyData->WorldPositionOffset);
	else if (LowerProp == TEXT("subsurfacecolor")) ClearInput(EditorOnlyData->SubsurfaceColor);
	else if (LowerProp == TEXT("ambientocclusion")) ClearInput(EditorOnlyData->AmbientOcclusion);
	else if (LowerProp == TEXT("refraction")) ClearInput(EditorOnlyData->Refraction);
	else if (LowerProp == TEXT("pixeldepthoffset")) ClearInput(EditorOnlyData->PixelDepthOffset);
	else bFound = false;

	if (!bFound)
	{
		return MCPError(FString::Printf(
			TEXT("Unknown property '%s'. Use: BaseColor, Metallic, Specular, Roughness, EmissiveColor, Opacity, OpacityMask, Normal, Tangent, WorldPositionOffset, SubsurfaceColor, AmbientOcclusion, Refraction, PixelDepthOffset"),
			*PropertyName));
	}

	Material->PostEditChange();
	Material->MarkPackageDirty();

	auto Result = MCPSuccess();
	MCPSetUpdated(Result);
	Result->SetStringField(TEXT("materialPath"), Material->GetPathName());
	Result->SetStringField(TEXT("property"), PropertyName);
	// No rollback: we don't capture the previous expression binding before clearing.

	return MCPResult(Result);
}

// ---------------------------------------------------------------------------
// Read-only graph inspection.
// Ported from Monolith's get_full_connection_graph / get_expression_connections
// / get_expression_pin_info (MIT); trace_material_parameter is new (no
// Monolith action).
// ---------------------------------------------------------------------------

namespace
{
	// The stable name graph-inspection responses use for an expression: the
	// parameter name for parameter expressions, otherwise the object name.
	// FindExpressionByName resolves both spellings, so every name this
	// function produces is a valid expressionName on the way back in.
	FString MCPMaterialExprDisplayName(const UMaterialExpression* Expression)
	{
		if (!Expression)
		{
			return FString();
		}
		if (const UMaterialExpressionParameter* Parameter = Cast<UMaterialExpressionParameter>(Expression))
		{
			return Parameter->ParameterName.ToString();
		}
		if (const UMaterialExpressionTextureSampleParameter* Parameter = Cast<UMaterialExpressionTextureSampleParameter>(Expression))
		{
			return Parameter->ParameterName.ToString();
		}
		return Expression->GetName();
	}

	// Name of the source pin a connection leaves from; empty when the index is
	// out of range, so a dangling OutputIndex reads as missing instead of crashing.
	FString MCPMaterialOutputPinName(const UMaterialExpression* Source, int32 OutputIndex)
	{
		if (!Source)
		{
			return FString();
		}
		const TArray<FExpressionOutput>& Outputs = Source->Outputs;
		return Outputs.IsValidIndex(OutputIndex) ? Outputs[OutputIndex].OutputName.ToString() : FString();
	}

	// The "<Property>" marker a material output carries in to/consumer slots,
	// and its plain name (which is also the toInput spelling, matching what
	// connect_to_material_property accepts).
	FString MCPMaterialPropertyMarker(const TCHAR* PropertyName)
	{
		return FString::Printf(TEXT("<%s>"), PropertyName);
	}

	// One flat connection row (from/fromOutput/to/toInput).
	TSharedPtr<FJsonObject> MCPMaterialConnectionRow(
		const UMaterialExpression* From, int32 FromOutputIndex,
		const FString& To, const FString& ToInput)
	{
		TSharedPtr<FJsonObject> Row = MakeShared<FJsonObject>();
		Row->SetStringField(TEXT("from"), MCPMaterialExprDisplayName(From));
		Row->SetStringField(TEXT("fromOutput"), MCPMaterialOutputPinName(From, FromOutputIndex));
		Row->SetStringField(TEXT("to"), To);
		Row->SetStringField(TEXT("toInput"), ToInput);
		return Row;
	}

	// Names a lookup can offer on a miss, capped at 20 with the remainder
	// folded into a suffix (fork rule: miss errors list up to 20 candidates).
	FString MCPMaterialNameList(UMaterial* Material)
	{
		TArray<FString> Names;
		const int32 Total = Material->GetExpressions().Num();
		for (UMaterialExpression* Expression : Material->GetExpressions())
		{
			if (!Expression)
			{
				continue;
			}
			if (Names.Num() >= 20)
			{
				Names.Add(FString::Printf(TEXT("... and %d more"), Total - 20));
				break;
			}
			Names.Add(MCPMaterialExprDisplayName(Expression));
		}
		return FString::Join(Names, TEXT(", "));
	}

	// Depth-first walk downstream of From. Each route that reaches a material
	// output appends one path ("Parameter", ..., "<Property>"). The visited
	// set travels with the path, not with the walk: a diamond is two
	// legitimate routes and must yield two paths, while a cycle merely closes
	// its own branch. MaxDepth caps runaway graphs. OutputEntries is the
	// material's output-slot table (a private static of FMaterialHandlers, so
	// callers pass it in rather than this helper reaching into the class).
	void MCPMaterialTraceDownstream(
		UMaterial* Material,
		UMaterialExpression* From,
		TConstArrayView<FMCPMaterialOutputEntry> OutputEntries,
		TArray<UMaterialExpression*>& OnPath,
		TArray<FString>& CurrentPath,
		TArray<TArray<FString>>& OutPaths,
		int32 MaxDepth)
	{
		if (CurrentPath.Num() >= MaxDepth)
		{
			return;
		}
		OnPath.Add(From);
		CurrentPath.Add(MCPMaterialExprDisplayName(From));

		// Expression consumers first (graph order), then the material output
		// slots, so path enumeration is deterministic for a given graph.
		for (UMaterialExpression* Expr : Material->GetExpressions())
		{
			if (!Expr)
			{
				continue;
			}
			for (int32 i = 0; ; ++i)
			{
				FExpressionInput* Input = Expr->GetInput(i);
				if (!Input)
				{
					break;
				}
				if (Input->Expression != From || OnPath.Contains(Expr))
				{
					continue;
				}
				MCPMaterialTraceDownstream(Material, Expr, OutputEntries, OnPath, CurrentPath, OutPaths, MaxDepth);
			}
		}
		// A NamedRerouteDeclaration's consumers are its NamedRerouteUsage
		// nodes, linked by reference (Usage->Declaration) rather than by an
		// input edge, so the input scan above never reaches them. Walk into
		// every usage bound to this declaration; the usage itself then carries
		// the path onward as an ordinary node.
		if (UMaterialExpressionNamedRerouteDeclaration* Declaration = Cast<UMaterialExpressionNamedRerouteDeclaration>(From))
		{
			for (UMaterialExpression* Expr : Material->GetExpressions())
			{
				UMaterialExpressionNamedRerouteUsage* Usage = Cast<UMaterialExpressionNamedRerouteUsage>(Expr);
				if (Usage && Usage->Declaration == Declaration && !OnPath.Contains(Expr))
				{
					MCPMaterialTraceDownstream(Material, Expr, OutputEntries, OnPath, CurrentPath, OutPaths, MaxDepth);
				}
			}
		}
		for (const FMCPMaterialOutputEntry& Entry : OutputEntries)
		{
			const FExpressionInput* Input = Material->GetExpressionInputForProperty(Entry.Property);
			if (Input && Input->Expression == From)
			{
				TArray<FString> FullPath = CurrentPath;
				FullPath.Add(MCPMaterialPropertyMarker(Entry.Name));
				OutPaths.AddUnique(FullPath);
			}
		}

		CurrentPath.Pop();
		OnPath.Pop();
	}
}

TSharedPtr<FJsonValue> FMaterialHandlers::GetMaterialConnectionGraph(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireStringAlt(Params, TEXT("assetPath"), TEXT("materialPath"), AssetPath)) return Err;

	UMaterial* Material = LoadMaterialFromPath(AssetPath);
	if (!Material)
	{
		return MCPError(FString::Printf(TEXT("Failed to load material at '%s'"), *AssetPath));
	}

	// Build the full ordered list first - expression inputs in graph order,
	// then material output slots - so pagination slices a stable ordering.
	TArray<TSharedPtr<FJsonValue>> Connections;
	for (const UMaterialExpression* Expr : Material->GetExpressions())
	{
		if (!Expr)
		{
			continue;
		}
		for (int32 i = 0; ; ++i)
		{
			const FExpressionInput* Input = Expr->GetInput(i);
			if (!Input)
			{
				break;
			}
			if (!Input->Expression)
			{
				continue;
			}
			Connections.Add(MakeShared<FJsonValueObject>(MCPMaterialConnectionRow(
				Input->Expression, Input->OutputIndex,
				MCPMaterialExprDisplayName(Expr), Expr->GetInputName(i).ToString())));
		}
	}
	// A NamedRerouteDeclaration links to its NamedRerouteUsage nodes by
	// reference (Usage->Declaration), not by an input edge; without these rows
	// the graph splits into islands at every reroute. toInput "declaration"
	// names the reference edge - a usage has no input pin.
	for (const UMaterialExpression* Expr : Material->GetExpressions())
	{
		const UMaterialExpressionNamedRerouteUsage* Usage = Cast<UMaterialExpressionNamedRerouteUsage>(Expr);
		UMaterialExpressionNamedRerouteDeclaration* Declaration = Usage ? Usage->Declaration : nullptr;
		if (Usage && Declaration)
		{
			Connections.Add(MakeShared<FJsonValueObject>(MCPMaterialConnectionRow(
				Declaration, 0, MCPMaterialExprDisplayName(Usage), TEXT("declaration"))));
		}
	}
	for (const FMCPMaterialOutputEntry& Entry : GetMaterialOutputEntries())
	{
		const FExpressionInput* Input = Material->GetExpressionInputForProperty(Entry.Property);
		if (Input && Input->Expression)
		{
			Connections.Add(MakeShared<FJsonValueObject>(MCPMaterialConnectionRow(
				Input->Expression, Input->OutputIndex,
				MCPMaterialPropertyMarker(Entry.Name), Entry.Name)));
		}
	}

	const int32 TotalMatched = Connections.Num();
	const int32 Offset = FMath::Max(0, OptionalInt(Params, TEXT("offset"), 0));
	const int32 MaxResults = FMath::Clamp(OptionalInt(Params, TEXT("maxResults"), 200), 1, 2000);
	TArray<TSharedPtr<FJsonValue>> Page;
	for (int32 i = Offset; i < TotalMatched && Page.Num() < MaxResults; ++i)
	{
		Page.Add(Connections[i]);
	}
	const int32 NextOffset = Offset + Page.Num();

	auto Result = MCPSuccess();
	Result->SetStringField(TEXT("assetPath"), Material->GetPathName());
	Result->SetNumberField(TEXT("expressionCount"), Material->GetExpressions().Num());
	Result->SetNumberField(TEXT("totalMatched"), TotalMatched);
	Result->SetNumberField(TEXT("offset"), Offset);
	Result->SetBoolField(TEXT("hasMore"), NextOffset < TotalMatched);
	Result->SetNumberField(TEXT("nextOffset"), NextOffset);
	Result->SetArrayField(TEXT("connections"), Page);
	return MCPResult(Result);
}

// The connection report get_material_expression_connections returns for one
// expression: inputs (every pin, wired or not) and outputs with their
// consumers. Built here once so replace_material_expression can embed the
// same report for the replacement it created instead of duplicating the walk.
// A private static member, not a file-local helper: it walks
// FMaterialHandlers::GetMaterialOutputEntries, which only class scope reaches.
void FMaterialHandlers::MCPAppendExpressionConnections(TSharedPtr<FJsonObject>& Result, UMaterial* Material, UMaterialExpression* Target)
{
	Result->SetStringField(TEXT("expressionName"), MCPMaterialExprDisplayName(Target));
	Result->SetStringField(TEXT("class"), Target->GetClass()->GetName());

	// Inputs: every pin, wired or not, so the caller sees the full pin surface.
	TArray<TSharedPtr<FJsonValue>> Inputs;
	for (int32 i = 0; ; ++i)
	{
		FExpressionInput* Input = Target->GetInput(i);
		if (!Input)
		{
			break;
		}
		TSharedPtr<FJsonObject> Row = MakeShared<FJsonObject>();
		Row->SetNumberField(TEXT("index"), i);
		Row->SetStringField(TEXT("name"), Target->GetInputName(i).ToString());
		if (Input->Expression)
		{
			Row->SetStringField(TEXT("connectedTo"), MCPMaterialExprDisplayName(Input->Expression));
			Row->SetNumberField(TEXT("outputIndex"), Input->OutputIndex);
			Row->SetStringField(TEXT("outputName"), MCPMaterialOutputPinName(Input->Expression, Input->OutputIndex));
		}
		Inputs.Add(MakeShared<FJsonValueObject>(Row));
	}

	// Outputs with their consumers: expression inputs fed by Target, then the
	// material output slots, grouped under the output index they read.
	TMap<int32, TArray<TSharedPtr<FJsonValue>>> Consumers;
	for (UMaterialExpression* Expr : Material->GetExpressions())
	{
		if (!Expr)
		{
			continue;
		}
		for (int32 i = 0; ; ++i)
		{
			FExpressionInput* Input = Expr->GetInput(i);
			if (!Input)
			{
				break;
			}
			if (Input->Expression != Target)
			{
				continue;
			}
			TSharedPtr<FJsonObject> Row = MakeShared<FJsonObject>();
			Row->SetStringField(TEXT("to"), MCPMaterialExprDisplayName(Expr));
			Row->SetStringField(TEXT("toInput"), Expr->GetInputName(i).ToString());
			Consumers.FindOrAdd(Input->OutputIndex).Add(MakeShared<FJsonValueObject>(Row));
		}
	}
	for (const FMCPMaterialOutputEntry& Entry : GetMaterialOutputEntries())
	{
		const FExpressionInput* Input = Material->GetExpressionInputForProperty(Entry.Property);
		if (Input && Input->Expression == Target)
		{
			TSharedPtr<FJsonObject> Row = MakeShared<FJsonObject>();
			Row->SetStringField(TEXT("to"), MCPMaterialPropertyMarker(Entry.Name));
			Row->SetStringField(TEXT("toInput"), Entry.Name);
			Consumers.FindOrAdd(Input->OutputIndex).Add(MakeShared<FJsonValueObject>(Row));
		}
	}

	const TArray<FExpressionOutput>& Outputs = Target->Outputs;
	TArray<TSharedPtr<FJsonValue>> OutputRows;
	for (int32 i = 0; i < Outputs.Num(); ++i)
	{
		TSharedPtr<FJsonObject> Row = MakeShared<FJsonObject>();
		Row->SetNumberField(TEXT("index"), i);
		Row->SetStringField(TEXT("name"), Outputs[i].OutputName.ToString());
		const TArray<TSharedPtr<FJsonValue>>* Slots = Consumers.Find(i);
		Row->SetArrayField(TEXT("consumers"), Slots ? *Slots : TArray<TSharedPtr<FJsonValue>>());
		Row->SetNumberField(TEXT("consumerCount"), Slots ? Slots->Num() : 0);
		OutputRows.Add(MakeShared<FJsonValueObject>(Row));
	}
	// A connection can reference an output index past the declared Outputs
	// range (hand-edited graphs). Report those under an extra row rather than
	// silently dropping the consumers.
	for (auto It = Consumers.CreateConstIterator(); It; ++It)
	{
		if (Outputs.IsValidIndex(It->Key))
		{
			continue;
		}
		TSharedPtr<FJsonObject> Row = MakeShared<FJsonObject>();
		Row->SetNumberField(TEXT("index"), It->Key);
		Row->SetStringField(TEXT("name"), MCPMaterialOutputPinName(Target, It->Key));
		Row->SetArrayField(TEXT("consumers"), It->Value);
		Row->SetNumberField(TEXT("consumerCount"), It->Value.Num());
		OutputRows.Add(MakeShared<FJsonValueObject>(Row));
	}

	Result->SetArrayField(TEXT("inputs"), Inputs);
	Result->SetArrayField(TEXT("outputs"), OutputRows);
}

TSharedPtr<FJsonValue> FMaterialHandlers::GetMaterialExpressionConnections(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireStringAlt(Params, TEXT("assetPath"), TEXT("materialPath"), AssetPath)) return Err;
	FString ExpressionName;
	if (auto Err = RequireString(Params, TEXT("expressionName"), ExpressionName)) return Err;

	UMaterial* Material = LoadMaterialFromPath(AssetPath);
	if (!Material)
	{
		return MCPError(FString::Printf(TEXT("Failed to load material at '%s'"), *AssetPath));
	}

	UMaterialExpression* Target = FindExpressionByName(Material, ExpressionName);
	if (!Target)
	{
		return MCPError(FString::Printf(
			TEXT("Expression '%s' not found in '%s'. Available: %s"),
			*ExpressionName, *AssetPath, *MCPMaterialNameList(Material)));
	}

	auto Result = MCPSuccess();
	Result->SetStringField(TEXT("assetPath"), Material->GetPathName());
	MCPAppendExpressionConnections(Result, Material, Target);
	return MCPResult(Result);
}

TSharedPtr<FJsonValue> FMaterialHandlers::GetMaterialExpressionPinInfo(const TSharedPtr<FJsonObject>& Params)
{
	FString ClassName;
	if (auto Err = RequireString(Params, TEXT("expressionClass"), ClassName)) return Err;

	// Short-name shorthand: "Multiply" -> "MaterialExpressionMultiply", the
	// spelling list_expression_types reports. A "U" prefix also resolves.
	FString FullClassName = ClassName;
	if (!FullClassName.StartsWith(TEXT("MaterialExpression")))
	{
		FullClassName = TEXT("MaterialExpression") + FullClassName;
	}
	UClass* ExpressionClass = FindFirstObject<UClass>(*FullClassName, EFindFirstObjectOptions::NativeFirst);
	if (!ExpressionClass)
	{
		ExpressionClass = FindFirstObject<UClass>(*(TEXT("U") + FullClassName), EFindFirstObjectOptions::NativeFirst);
	}
	if (!ExpressionClass || !ExpressionClass->IsChildOf(UMaterialExpression::StaticClass()))
	{
		return MCPError(FString::Printf(
			TEXT("Expression class '%s' not found. Use list_expression_types for the available expression classes."),
			*ClassName));
	}
	if (ExpressionClass->HasAnyClassFlags(CLASS_Abstract))
	{
		return MCPError(FString::Printf(
			TEXT("Expression class '%s' is abstract and cannot be instantiated. Pass a concrete subclass."),
			*ClassName));
	}

	// A throwaway instance reads the pin surface of the class without touching
	// any asset: transient, and marked garbage afterwards so no GC root is
	// left behind.
	UMaterialExpression* TempExpression = NewObject<UMaterialExpression>(GetTransientPackage(), ExpressionClass, NAME_None, RF_Transient);
	if (!TempExpression)
	{
		return MCPError(FString::Printf(TEXT("Failed to create a transient instance of '%s'"), *ClassName));
	}

	TArray<TSharedPtr<FJsonValue>> Inputs;
	for (int32 i = 0; ; ++i)
	{
		if (!TempExpression->GetInput(i))
		{
			break;
		}
		// The editor shortens pin captions for display; apply the same rule so
		// the names here match what the graph editor shows. An empty result
		// falls back to the raw name.
		const FName RawName = TempExpression->GetInputName(i);
		const FName ShortName = UMaterialGraphNode::GetShortenPinName(RawName);
		Inputs.Add(MakeShared<FJsonValueString>(ShortName.IsNone() ? RawName.ToString() : ShortName.ToString()));
	}

	TArray<TSharedPtr<FJsonValue>> Outputs;
	const TArray<FExpressionOutput>& OutputPins = TempExpression->Outputs;
	for (int32 i = 0; i < OutputPins.Num(); ++i)
	{
		Outputs.Add(MakeShared<FJsonValueString>(OutputPins[i].OutputName.ToString()));
	}

	TempExpression->MarkAsGarbage();

	auto Result = MCPSuccess();
	Result->SetStringField(TEXT("class"), ExpressionClass->GetName());
	Result->SetStringField(TEXT("displayName"), ExpressionClass->GetDisplayNameText().ToString());
	Result->SetArrayField(TEXT("inputs"), Inputs);
	Result->SetNumberField(TEXT("inputCount"), Inputs.Num());
	Result->SetArrayField(TEXT("outputs"), Outputs);
	Result->SetNumberField(TEXT("outputCount"), Outputs.Num());
	return MCPResult(Result);
}

TSharedPtr<FJsonValue> FMaterialHandlers::TraceMaterialParameter(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireStringAlt(Params, TEXT("assetPath"), TEXT("materialPath"), AssetPath)) return Err;
	FString ParameterName;
	if (auto Err = RequireString(Params, TEXT("parameterName"), ParameterName)) return Err;

	UMaterial* Material = LoadMaterialFromPath(AssetPath);
	if (!Material)
	{
		// Material functions are out of scope: a function's
		// outputs feed the CALLING material, so "downstream to a material
		// output" has no meaning inside the function graph.
		if (LoadAssetByPath<UMaterialFunction>(AssetPath))
		{
			return MCPError(FString::Printf(
				TEXT("'%s' is a MaterialFunction; trace_material_parameter only walks UMaterial graphs."), *AssetPath));
		}
		return MCPError(FString::Printf(TEXT("Failed to load material at '%s'"), *AssetPath));
	}

	// Every parameter expression carrying the name: UMaterialExpressionParameter
	// descendants (scalar/vector/static switch/...) plus the texture-sample
	// parameter family, which branches off UMaterialExpressionTextureSample.
	// A MaterialFunctionCall node is an ordinary node here - we never descend
	// into the function's own graph.
	TArray<UMaterialExpression*> ParameterExpressions;
	TArray<FString> AvailableParameters;
	for (UMaterialExpression* Expression : Material->GetExpressions())
	{
		if (!Expression)
		{
			continue;
		}
		FName Name;
		if (const UMaterialExpressionParameter* Parameter = Cast<UMaterialExpressionParameter>(Expression))
		{
			Name = Parameter->ParameterName;
		}
		else if (const UMaterialExpressionTextureSampleParameter* TexParameter = Cast<UMaterialExpressionTextureSampleParameter>(Expression))
		{
			Name = TexParameter->ParameterName;
		}
		if (!Name.IsNone())
		{
			AvailableParameters.AddUnique(Name.ToString());
			if (Name.ToString().Equals(ParameterName, ESearchCase::IgnoreCase))
			{
				ParameterExpressions.Add(Expression);
			}
		}
	}
	if (ParameterExpressions.Num() == 0)
	{
		FString Message = FString::Printf(
			TEXT("Parameter '%s' not found in '%s'"), *ParameterName, *AssetPath);
		Message += AvailableParameters.Num() > 0
			? FString::Printf(TEXT(". Available parameters: %s"), *FString::Join(AvailableParameters, TEXT(", ")))
			: TEXT(". The material has no parameter expressions.");
		return MCPError(Message);
	}

	TArray<TArray<FString>> Paths;
	TArray<UMaterialExpression*> OnPath;
	TArray<FString> CurrentPath;
	for (UMaterialExpression* Parameter : ParameterExpressions)
	{
		MCPMaterialTraceDownstream(Material, Parameter, GetMaterialOutputEntries(), OnPath, CurrentPath, Paths, 64);
	}

	// Distinct output properties in first-discovery order.
	TArray<FString> OutputProperties;
	for (const TArray<FString>& Path : Paths)
	{
		if (Path.Num() > 0 && Path.Last().StartsWith(TEXT("<")))
		{
			OutputProperties.AddUnique(Path.Last().Mid(1, Path.Last().Len() - 2));
		}
	}

	TArray<TSharedPtr<FJsonValue>> PathValues;
	for (const TArray<FString>& Path : Paths)
	{
		TArray<TSharedPtr<FJsonValue>> Hops;
		for (const FString& Hop : Path)
		{
			Hops.Add(MakeShared<FJsonValueString>(Hop));
		}
		PathValues.Add(MakeShared<FJsonValueArray>(Hops));
	}

	const int32 TotalMatched = PathValues.Num();
	const int32 Offset = FMath::Max(0, OptionalInt(Params, TEXT("offset"), 0));
	const int32 MaxResults = FMath::Clamp(OptionalInt(Params, TEXT("maxResults"), 20), 1, 200);
	TArray<TSharedPtr<FJsonValue>> Page;
	for (int32 i = Offset; i < TotalMatched && Page.Num() < MaxResults; ++i)
	{
		Page.Add(PathValues[i]);
	}
	const int32 NextOffset = Offset + Page.Num();

	TArray<TSharedPtr<FJsonValue>> OutputValues;
	for (const FString& Property : OutputProperties)
	{
		OutputValues.Add(MakeShared<FJsonValueString>(Property));
	}

	auto Result = MCPSuccess();
	Result->SetStringField(TEXT("assetPath"), Material->GetPathName());
	Result->SetStringField(TEXT("parameterName"), ParameterName);
	Result->SetArrayField(TEXT("outputs"), OutputValues);
	Result->SetArrayField(TEXT("paths"), Page);
	Result->SetNumberField(TEXT("totalMatched"), TotalMatched);
	Result->SetNumberField(TEXT("offset"), Offset);
	Result->SetBoolField(TEXT("hasMore"), NextOffset < TotalMatched);
	Result->SetNumberField(TEXT("nextOffset"), NextOffset);
	return MCPResult(Result);
}

// ---------------------------------------------------------------------------
// Graph write actions.
// move/rename adapted from Monolith's move_expression / rename_expression
// (MIT); auto_layout is Monolith's AutoLayout stripped of the BlueprintAssist
// branch, leaving the built-in UMaterialEditingLibrary paths.
// ---------------------------------------------------------------------------

UMaterialExpression* FMaterialHandlers::ResolveExpressionByName(UMaterial* Material, const FString& ExpressionName)
{
	if (!Material || ExpressionName.IsEmpty())
	{
		return nullptr;
	}
	// Exact object name: what list_material_expressions-era callers and the
	// graph-inspection responses address expressions by.
	for (UMaterialExpression* Expression : Material->GetExpressions())
	{
		if (Expression && Expression->GetName().Equals(ExpressionName, ESearchCase::IgnoreCase))
		{
			return Expression;
		}
	}
	// Display name: a parameter expression answers to its ParameterName even
	// when the object name differs.
	for (UMaterialExpression* Expression : Material->GetExpressions())
	{
		if (Expression && MCPMaterialExprDisplayName(Expression).Equals(ExpressionName, ESearchCase::IgnoreCase))
		{
			return Expression;
		}
	}
	// Legacy spellings (Desc, class name, numeric index) keep working.
	return FindExpressionByName(Material, ExpressionName);
}

TSharedPtr<FJsonValue> FMaterialHandlers::MoveMaterialExpression(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireStringAlt(Params, TEXT("assetPath"), TEXT("materialPath"), AssetPath)) return Err;

	const bool bRelative = OptionalBool(Params, TEXT("relative"), false);

	const TArray<TSharedPtr<FJsonValue>>* Expressions = nullptr;
	if (!Params->TryGetArrayField(TEXT("expressions"), Expressions) || !Expressions || Expressions->Num() == 0)
	{
		return MCPError(TEXT("Missing required parameter 'expressions': [{name, x, y}] with at least one entry"));
	}

	// Parse the whole batch before resolving: a malformed entry is an error,
	// not a partially applied move.
	struct FMoveOp
	{
		FString Name;
		int32 X;
		int32 Y;
	};
	TArray<FMoveOp> MoveOps;
	for (const TSharedPtr<FJsonValue>& Value : *Expressions)
	{
		const TSharedPtr<FJsonObject>* Obj = nullptr;
		FString Name;
		double X = 0, Y = 0;
		if (!Value.IsValid() || !Value->TryGetObject(Obj) || !Obj->IsValid() ||
			!(*Obj)->TryGetStringField(TEXT("name"), Name) ||
			!(*Obj)->TryGetNumberField(TEXT("x"), X) ||
			!(*Obj)->TryGetNumberField(TEXT("y"), Y))
		{
			return MCPError(TEXT("Each 'expressions' entry must be an object {name: string, x: number, y: number}"));
		}
		MoveOps.Add({ MoveTemp(Name), static_cast<int32>(X), static_cast<int32>(Y) });
	}

	UMaterial* Material = LoadMaterialFromPath(AssetPath);
	if (!Material)
	{
		return MCPError(FString::Printf(TEXT("Failed to load material at '%s'"), *AssetPath));
	}

	// Resolve every name before touching anything so a miss fails the whole
	// batch with all positions untouched (fork rule: miss errors name what was
	// searched and list up to 20 candidates).
	TArray<UMaterialExpression*> Targets;
	TArray<FString> Missing;
	for (const FMoveOp& Op : MoveOps)
	{
		UMaterialExpression* Expression = ResolveExpressionByName(Material, Op.Name);
		if (!Expression)
		{
			Missing.AddUnique(Op.Name);
		}
		Targets.Add(Expression);
	}
	if (Missing.Num() > 0)
	{
		return MCPError(FString::Printf(
			TEXT("Expression(s) %s not found in '%s'. Available: %s"),
			*FString::Join(Missing, TEXT(", ")), *AssetPath, *MCPMaterialNameList(Material)));
	}

	FScopedTransaction Transaction(NSLOCTEXT("UEMCPBridge", "MoveMaterialExpression", "Material: move expressions"));
	Material->Modify();
	Material->PreEditChange(nullptr);

	for (int32 i = 0; i < MoveOps.Num(); ++i)
	{
		UMaterialExpression* Expression = Targets[i];
		if (!Expression)
		{
			continue;
		}
		Expression->Modify();
		if (bRelative)
		{
			Expression->MaterialExpressionEditorX += MoveOps[i].X;
			Expression->MaterialExpressionEditorY += MoveOps[i].Y;
		}
		else
		{
			Expression->MaterialExpressionEditorX = MoveOps[i].X;
			Expression->MaterialExpressionEditorY = MoveOps[i].Y;
		}
	}

	Material->PostEditChange();
	Material->MarkPackageDirty();

	// Positions read back from the objects after the write.
	TArray<TSharedPtr<FJsonValue>> Moved;
	for (int32 i = 0; i < MoveOps.Num(); ++i)
	{
		UMaterialExpression* Expression = Targets[i];
		if (!Expression)
		{
			continue;
		}
		TSharedPtr<FJsonObject> Row = MakeShared<FJsonObject>();
		Row->SetStringField(TEXT("name"), MCPMaterialExprDisplayName(Expression));
		Row->SetNumberField(TEXT("x"), Expression->MaterialExpressionEditorX);
		Row->SetNumberField(TEXT("y"), Expression->MaterialExpressionEditorY);
		Moved.Add(MakeShared<FJsonValueObject>(Row));
	}

	auto Result = MCPSuccess();
	MCPSetUpdated(Result);
	Result->SetStringField(TEXT("assetPath"), Material->GetPathName());
	Result->SetNumberField(TEXT("movedCount"), Moved.Num());
	Result->SetArrayField(TEXT("moved"), Moved);
	return MCPResult(Result);
}

TSharedPtr<FJsonValue> FMaterialHandlers::RenameMaterialExpression(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireStringAlt(Params, TEXT("assetPath"), TEXT("materialPath"), AssetPath)) return Err;
	FString ExpressionName;
	if (auto Err = RequireString(Params, TEXT("expressionName"), ExpressionName)) return Err;
	FString NewDesc;
	if (auto Err = RequireString(Params, TEXT("desc"), NewDesc)) return Err;

	UMaterial* Material = LoadMaterialFromPath(AssetPath);
	if (!Material)
	{
		return MCPError(FString::Printf(TEXT("Failed to load material at '%s'"), *AssetPath));
	}

	UMaterialExpression* Expression = ResolveExpressionByName(Material, ExpressionName);
	if (!Expression)
	{
		return MCPError(FString::Printf(
			TEXT("Expression '%s' not found in '%s'. Available: %s"),
			*ExpressionName, *AssetPath, *MCPMaterialNameList(Material)));
	}

	const FString OldDesc = Expression->Desc;

	FScopedTransaction Transaction(NSLOCTEXT("UEMCPBridge", "RenameMaterialExpression", "Material: rename expression"));
	Material->Modify();
	Expression->Modify();
	// The node caption, not the object name: every existing expressionName
	// address keeps resolving after this write.
	Expression->Desc = NewDesc;
	Material->PreEditChange(nullptr);
	Material->PostEditChange();
	Material->MarkPackageDirty();

	auto Result = MCPSuccess();
	MCPSetUpdated(Result);
	Result->SetStringField(TEXT("assetPath"), Material->GetPathName());
	Result->SetStringField(TEXT("name"), MCPMaterialExprDisplayName(Expression));
	Result->SetStringField(TEXT("desc"), Expression->Desc);
	Result->SetStringField(TEXT("oldDesc"), OldDesc);
	return MCPResult(Result);
}

TSharedPtr<FJsonValue> FMaterialHandlers::AutoLayoutMaterial(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireStringAlt(Params, TEXT("assetPath"), TEXT("materialPath"), AssetPath)) return Err;

	UMaterial* Material = LoadMaterialFromPath(AssetPath);
	UMaterialFunction* Function = nullptr;
	if (!Material)
	{
		Function = LoadAssetByPath<UMaterialFunction>(AssetPath);
		if (!Function)
		{
			return MCPError(FString::Printf(
				TEXT("Failed to load a Material or MaterialFunction at '%s'"), *AssetPath));
		}
	}

	UObject* Target = Material ? static_cast<UObject*>(Material) : static_cast<UObject*>(Function);

	// Editor positions only: the engine layouter writes
	// MaterialExpressionEditorX/Y and touches no shader input, so no
	// PreEditChange/PostEditChange recompile here (the Monolith reference
	// skips it too).
	FScopedTransaction Transaction(NSLOCTEXT("UEMCPBridge", "AutoLayoutMaterial", "Material: auto layout"));
	Target->Modify();
	if (Material)
	{
		UMaterialEditingLibrary::LayoutMaterialExpressions(Material);
		Material->MarkPackageDirty();
	}
	else
	{
		UMaterialEditingLibrary::LayoutMaterialFunctionExpressions(Function);
		Function->MarkPackageDirty();
	}

	// Count read after the layout: the response reports the state as it is
	// now, not as it was on entry.
	const int32 ExpressionCount = Material
		? Material->GetExpressions().Num()
		: Function->GetExpressions().Num();

	auto Result = MCPSuccess();
	MCPSetUpdated(Result);
	Result->SetStringField(TEXT("assetPath"), Target->GetPathName());
	Result->SetStringField(TEXT("type"), Material ? TEXT("Material") : TEXT("MaterialFunction"));
	Result->SetNumberField(TEXT("expressionCount"), ExpressionCount);
	return MCPResult(Result);
}

// ---------------------------------------------------------------------------
// replace_material_expression. Adapted from
// Monolith's replace_expression (MIT): record, delete, create, reconnect by
// pin name with an index fallback. Two forks differ from the reference: the
// material output consumer goes through our ClearPropertyUseConstant path
// (Monolith had its own wrapper), and caller properties land through
// MCPJsonProperty::SetJsonOnProperty instead of raw ImportText_Direct.
// ---------------------------------------------------------------------------

TSharedPtr<FJsonValue> FMaterialHandlers::ReplaceMaterialExpression(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireStringAlt(Params, TEXT("assetPath"), TEXT("materialPath"), AssetPath)) return Err;
	FString ExpressionName;
	if (auto Err = RequireString(Params, TEXT("expressionName"), ExpressionName)) return Err;
	FString NewClassName;
	if (auto Err = RequireString(Params, TEXT("newClass"), NewClassName)) return Err;

	UMaterial* Material = LoadMaterialFromPath(AssetPath);
	if (!Material)
	{
		return MCPError(FString::Printf(TEXT("Failed to load material at '%s'"), *AssetPath));
	}

	UMaterialExpression* OldExpression = ResolveExpressionByName(Material, ExpressionName);
	if (!OldExpression)
	{
		return MCPError(FString::Printf(
			TEXT("Expression '%s' not found in '%s'. Available: %s"),
			*ExpressionName, *AssetPath, *MCPMaterialNameList(Material)));
	}

	// Same class spelling rules as get_material_expression_pin_info: a short
	// name grows the MaterialExpression prefix, a leading U also resolves.
	FString FullClassName = NewClassName;
	if (!FullClassName.StartsWith(TEXT("MaterialExpression")))
	{
		FullClassName = TEXT("MaterialExpression") + FullClassName;
	}
	UClass* NewClass = FindFirstObject<UClass>(*FullClassName, EFindFirstObjectOptions::NativeFirst);
	if (!NewClass)
	{
		NewClass = FindFirstObject<UClass>(*(TEXT("U") + FullClassName), EFindFirstObjectOptions::NativeFirst);
	}
	if (!NewClass || !NewClass->IsChildOf(UMaterialExpression::StaticClass()))
	{
		return MCPError(FString::Printf(
			TEXT("Expression class '%s' not found. Use list_expression_types for the available expression classes."),
			*NewClassName));
	}
	if (NewClass->HasAnyClassFlags(CLASS_Abstract))
	{
		return MCPError(FString::Printf(
			TEXT("Expression class '%s' is abstract and cannot be instantiated. Pass a concrete subclass."),
			*NewClassName));
	}

	// Properties are checked before the graph is touched: an unknown property
	// name is a caller mistake and must not cost a deletion (fork rule: loud
	// failure, no partial application).
	const TSharedPtr<FJsonObject>* Properties = nullptr;
	Params->TryGetObjectField(TEXT("properties"), Properties);
	TArray<FString> PropertyKeys;
	if (Properties && (*Properties).IsValid())
	{
		for (const auto& Pair : (*Properties)->Values)
		{
			if (!NewClass->FindPropertyByName(FName(*Pair.Key)))
			{
				return MCPError(FString::Printf(
					TEXT("Property '%s' not found on expression class '%s'."), *Pair.Key, *NewClass->GetName()));
			}
			PropertyKeys.Add(Pair.Key);
		}
	}

	// Record everything the reconnection needs before deleting anything.
	const int32 OldPosX = OldExpression->MaterialExpressionEditorX;
	const int32 OldPosY = OldExpression->MaterialExpressionEditorY;
	const FString OldClass = OldExpression->GetClass()->GetName();

	// What fed the old expression: {pin name, pin index, source, source output}.
	struct FRecordedInput
	{
		FString InputName;
		int32 InputIndex;
		UMaterialExpression* Source;
		int32 SourceOutputIndex;
	};
	TArray<FRecordedInput> OldInputs;
	for (int32 i = 0; ; ++i)
	{
		FExpressionInput* Input = OldExpression->GetInput(i);
		if (!Input)
		{
			break;
		}
		if (Input->Expression)
		{
			OldInputs.Add({OldExpression->GetInputName(i).ToString(), i, Input->Expression, Input->OutputIndex});
		}
	}

	// What consumed the old expression: other expressions' inputs, and the
	// material output slots (bMaterialOutput, where the wiring path differs).
	// ConsumerInputIndex is what the reconnect uses: a pin name alone is not
	// always resolvable (GetShortenPinName maps "Input" to none, which hides
	// the pin on NamedRerouteDeclaration and friends), while the index reaches
	// the same FExpressionInput the engine helper would.
	struct FRecordedConsumer
	{
		FString PinName;
		int32 OldOutputIndex;
		FString OldOutputName;
		UMaterialExpression* Consumer; // null for a material output slot
		EMaterialProperty Property;    // MP_MAX when Consumer is set
		bool bMaterialOutput;
		int32 ConsumerInputIndex;      // INDEX_NONE for a material output slot
	};
	TArray<FRecordedConsumer> OldConsumers;
	TMap<int32, FString> OldOutputNames;
	{
		const TArray<FExpressionOutput>& OldOutputs = OldExpression->Outputs;
		for (int32 i = 0; i < OldOutputs.Num(); ++i)
		{
			OldOutputNames.Add(i, OldOutputs[i].OutputName.ToString());
		}
	}
	for (UMaterialExpression* Expr : Material->GetExpressions())
	{
		if (!Expr || Expr == OldExpression)
		{
			continue;
		}
		for (int32 i = 0; ; ++i)
		{
			FExpressionInput* Input = Expr->GetInput(i);
			if (!Input)
			{
				break;
			}
			if (Input->Expression != OldExpression)
			{
				continue;
			}
			const FString* OutputName = OldOutputNames.Find(Input->OutputIndex);
			OldConsumers.Add({Expr->GetInputName(i).ToString(), Input->OutputIndex,
				OutputName ? *OutputName : FString(), Expr, MP_MAX, false, i});
		}
	}
	for (const FMCPMaterialOutputEntry& Entry : GetMaterialOutputEntries())
	{
		const FExpressionInput* Input = Material->GetExpressionInputForProperty(Entry.Property);
		if (Input && Input->Expression == OldExpression)
		{
			const FString* OutputName = OldOutputNames.Find(Input->OutputIndex);
			OldConsumers.Add({Entry.Name, Input->OutputIndex,
				OutputName ? *OutputName : FString(), nullptr, Entry.Property, true, INDEX_NONE});
		}
	}

	FScopedTransaction Transaction(NSLOCTEXT("UEMCPBridge", "ReplaceMaterialExpression", "Material: replace expression"));
	Material->Modify();
	Material->PreEditChange(nullptr);

	// Create the replacement first, at the old position, so a property value
	// that fails to apply is recoverable: the original graph is still intact
	// and the fresh node can be removed before anything is deleted.
	UMaterialExpression* NewExpression = UMaterialEditingLibrary::CreateMaterialExpression(Material, NewClass, OldPosX, OldPosY);
	if (!NewExpression)
	{
		Material->PostEditChange();
		return MCPError(FString::Printf(
			TEXT("Failed to create a replacement expression of class '%s'"), *NewClassName));
	}

	for (const FString& Key : PropertyKeys)
	{
		FProperty* Prop = NewClass->FindPropertyByName(FName(*Key));
		FString ApplyError;
		if (!Prop || !MCPJsonProperty::SetJsonOnProperty(
			Prop, Prop->ContainerPtrToValuePtr<void>(NewExpression),
			(*Properties)->Values[Key], ApplyError))
		{
			UMaterialEditingLibrary::DeleteMaterialExpression(Material, NewExpression);
			Material->PostEditChange();
			return MCPError(FString::Printf(
				TEXT("Failed to set property '%s' on a %s: %s"), *Key, *NewClass->GetName(), *ApplyError));
		}
	}

	// Swap: the engine helper breaks every link into the old expression and
	// clears its material output slots, so failed reconnections below leave a
	// pin unconnected instead of dangling.
	UMaterialEditingLibrary::DeleteMaterialExpression(Material, OldExpression);
	OldExpression = nullptr;

	// New pin surfaces, for name matches with an index fallback.
	TMap<FString, int32> NewInputNames;
	int32 NewInputCount = 0;
	for (int32 i = 0; ; ++i)
	{
		if (!NewExpression->GetInput(i))
		{
			break;
		}
		NewInputNames.Add(NewExpression->GetInputName(i).ToString(), i);
		++NewInputCount;
	}
	TMap<FString, int32> NewOutputNames;
	for (int32 i = 0; i < NewExpression->Outputs.Num(); ++i)
	{
		const FString OutputName = NewExpression->Outputs[i].OutputName.ToString();
		if (!OutputName.IsEmpty())
		{
			NewOutputNames.Add(OutputName, i);
		}
	}

	TArray<TSharedPtr<FJsonValue>> Reconnected;
	TArray<TSharedPtr<FJsonValue>> Failed;

	// Inputs: what fed the old expression now feeds the new one.
	for (const FRecordedInput& Rec : OldInputs)
	{
		const FString SourceOutputName = MCPMaterialOutputPinName(Rec.Source, Rec.SourceOutputIndex);
		bool bReconnected = false;
		bool bNameMatch = false;
		FString UsedPin;
		FString FailReason;

		if (int32* Matched = NewInputNames.Find(Rec.InputName))
		{
			bReconnected = UMaterialEditingLibrary::ConnectMaterialExpressions(
				Rec.Source, SourceOutputName, NewExpression, Rec.InputName);
			if (bReconnected)
			{
				bNameMatch = true;
				UsedPin = Rec.InputName;
			}
			else
			{
				FailReason = FString::Printf(
					TEXT("connecting '%s' to input '%s' failed"), *MCPMaterialExprDisplayName(Rec.Source), *Rec.InputName);
			}
		}
		else
		{
			FailReason = FString::Printf(
				TEXT("new class '%s' has no input named '%s'"), *NewClass->GetName(), *Rec.InputName);
		}

		if (!bReconnected && Rec.InputIndex < NewInputCount)
		{
			const FString FallbackPin = NewExpression->GetInputName(Rec.InputIndex).ToString();
			if (UMaterialEditingLibrary::ConnectMaterialExpressions(
				Rec.Source, SourceOutputName, NewExpression, FallbackPin))
			{
				bReconnected = true;
				UsedPin = FallbackPin;
			}
			else if (FailReason.IsEmpty())
			{
				FailReason = FString::Printf(
					TEXT("connecting '%s' to input '%s' (index fallback) failed"),
					*MCPMaterialExprDisplayName(Rec.Source), *FallbackPin);
			}
		}

		if (bReconnected)
		{
			TSharedPtr<FJsonObject> Row = MakeShared<FJsonObject>();
			Row->SetStringField(TEXT("type"), TEXT("input"));
			Row->SetStringField(TEXT("pin"), UsedPin);
			Row->SetStringField(TEXT("source"), MCPMaterialExprDisplayName(Rec.Source));
			Row->SetBoolField(TEXT("nameMatch"), bNameMatch);
			Reconnected.Add(MakeShared<FJsonValueObject>(Row));
		}
		else
		{
			if (FailReason.IsEmpty())
			{
				FailReason = FString::Printf(
					TEXT("new class '%s' has no input at index %d"), *NewClass->GetName(), Rec.InputIndex);
			}
			TSharedPtr<FJsonObject> Row = MakeShared<FJsonObject>();
			Row->SetStringField(TEXT("pin"), Rec.InputName);
			Row->SetStringField(TEXT("reason"), FailReason);
			Failed.Add(MakeShared<FJsonValueObject>(Row));
		}
	}

	// Outputs: the consumers of the old expression now read from the new one.
	for (const FRecordedConsumer& Rec : OldConsumers)
	{
		// Same output pin first (by name, then by index); an unnamed pin or an
		// out-of-range index falls back to the first output.
		int32 NewOutputIndex = -1;
		bool bNameMatch = false;
		if (!Rec.OldOutputName.IsEmpty())
		{
			if (int32* Matched = NewOutputNames.Find(Rec.OldOutputName))
			{
				NewOutputIndex = *Matched;
				bNameMatch = true;
			}
		}
		if (NewOutputIndex < 0 && NewExpression->Outputs.IsValidIndex(Rec.OldOutputIndex))
		{
			NewOutputIndex = Rec.OldOutputIndex;
		}
		if (NewOutputIndex < 0)
		{
			NewOutputIndex = 0;
		}
		const FString NewOutputName = MCPMaterialOutputPinName(NewExpression, NewOutputIndex);

		bool bReconnected = false;
		if (Rec.Consumer)
		{
			// Same FExpressionInput the engine helper would resolve, reached by
			// the recorded index: ConnectMaterialExpressions looks the pin up
			// by name through GetShortenPinName, which drops names like "Input"
			// to none and misses the reroute declaration's pin entirely.
			if (FExpressionInput* Input = Rec.Consumer->GetInput(Rec.ConsumerInputIndex))
			{
				Input->Connect(NewOutputIndex, NewExpression);
				bReconnected = true;
			}
		}
		else
		{
			// Material output slot: the fork's wiring path clears UseConstant
			// the same way connect_to_material_property does.
			bReconnected = UMaterialEditingLibrary::ConnectMaterialProperty(NewExpression, NewOutputName, Rec.Property);
			if (bReconnected)
			{
				ClearPropertyUseConstant(Material->GetEditorOnlyData(), Rec.Property);
			}
		}

		if (bReconnected)
		{
			TSharedPtr<FJsonObject> Row = MakeShared<FJsonObject>();
			Row->SetStringField(TEXT("type"), TEXT("output"));
			Row->SetStringField(TEXT("pin"), Rec.PinName);
			Row->SetStringField(TEXT("consumer"), Rec.Consumer
				? MCPMaterialExprDisplayName(Rec.Consumer)
				: Rec.PinName);
			Row->SetBoolField(TEXT("nameMatch"), bNameMatch);
			Reconnected.Add(MakeShared<FJsonValueObject>(Row));
		}
		else
		{
			TSharedPtr<FJsonObject> Row = MakeShared<FJsonObject>();
			Row->SetStringField(TEXT("pin"), Rec.PinName);
			Row->SetStringField(TEXT("reason"), FString::Printf(
				TEXT("connecting the new expression to '%s'%s failed"),
				*Rec.PinName,
				Rec.Consumer ? TEXT("") : TEXT(" (material output)")));
			Failed.Add(MakeShared<FJsonValueObject>(Row));
		}
	}

	Material->PostEditChange();
	Material->MarkPackageDirty();

	auto Result = MCPSuccess();
	MCPSetUpdated(Result);
	Result->SetStringField(TEXT("assetPath"), Material->GetPathName());
	Result->SetStringField(TEXT("oldClass"), OldClass);
	Result->SetStringField(TEXT("newClass"), NewExpression->GetClass()->GetName());
	Result->SetStringField(TEXT("newName"), NewExpression->GetName());
	Result->SetNumberField(TEXT("x"), NewExpression->MaterialExpressionEditorX);
	Result->SetNumberField(TEXT("y"), NewExpression->MaterialExpressionEditorY);
	Result->SetArrayField(TEXT("reconnected"), Reconnected);
	Result->SetArrayField(TEXT("failed"), Failed);

	// The resulting wiring, read back - the same rows
	// get_material_expression_connections would return.
	TSharedPtr<FJsonObject> Connections = MakeShared<FJsonObject>();
	MCPAppendExpressionConnections(Connections, Material, NewExpression);
	Result->SetObjectField(TEXT("connections"), Connections);

	// Rollback: the inverse is another replace, back to the old class.
	{
		TSharedPtr<FJsonObject> Payload = MakeShared<FJsonObject>();
		Payload->SetStringField(TEXT("assetPath"), Material->GetPathName());
		Payload->SetStringField(TEXT("expressionName"), NewExpression->GetName());
		Payload->SetStringField(TEXT("newClass"), OldClass);
		MCPSetRollback(Result, TEXT("replace_material_expression"), Payload);
	}

	return MCPResult(Result);
}

