#pragma once

#include "CoreMinimal.h"
#include "Dom/JsonValue.h"
#include "Dom/JsonObject.h"

struct FMeshDescription;

// Outcome of FAssetHandlers::CompareMeshDescriptionAttributes: byte-exact
// (no epsilon) comparison of the vertex color and UV attributes of two mesh
// descriptions. All counts are per element (vertex instance); maxDiff is the
// largest absolute component difference seen, or 0 when everything matched.
struct FMeshAttributeDiff
{
	// Vertex instance counts differed: element-wise comparison is impossible
	// and both streams report as unequal.
	bool bTopologyMismatch = false;
	int32 VertexInstancesCompared = 0;

	// Vertex colors. differences == -1 marks streams that could not be
	// compared element-wise (present on one side only).
	bool bVertexColorsEqual = true;
	bool bVertexColorsComparable = false;
	int32 VertexColorDifferences = 0;
	double VertexColorMaxDiff = 0.0;

	// UVs, per channel. bUvsEqual covers channel presence and every compared
	// element; elementDifferences counts differing (channel, instance) pairs.
	bool bUvsEqual = true;
	bool bUvsComparable = false;
	int32 UvChannelsA = 0;
	int32 UvChannelsB = 0;
	int32 UvChannelsCompared = 0;
	int32 UvChannelsWithDifferences = 0;
	int32 UvElementDifferences = 0;
	double UvMaxDiff = 0.0;
};

class FAssetHandlers
{
public:
	// Register all asset handlers
	static void RegisterHandlers(class FMCPHandlerRegistry& Registry);

private:
	// Handler implementations
	static TSharedPtr<FJsonValue> ListAssets(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> SearchAssets(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ReadAsset(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ReadAssetProperties(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> DuplicateAsset(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> RenameAsset(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> MoveAsset(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> DeleteAsset(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> DeleteAssetBatch(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> BulkRename(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> CreateDataAsset(const TSharedPtr<FJsonObject>& Params);
	// Bounded batch create-or-update of UDataAsset instances. Lives in
	// AssetHandlers_BulkUpsert.cpp.
	static TSharedPtr<FJsonValue> BulkUpsertDataAssets(const TSharedPtr<FJsonObject>& Params);
	// Inverse of BulkUpsertDataAssets, driven by the rollback descriptor that
	// call emits. Not a first-class action.
	static TSharedPtr<FJsonValue> BulkRestoreDataAssets(const TSharedPtr<FJsonObject>& Params);
	// #726: create an asset of any concrete UObject class via its registered
	// factory (or NewObject fallback), not just UDataAsset subclasses.
	static TSharedPtr<FJsonValue> CreateAssetByClass(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> SaveAsset(const TSharedPtr<FJsonObject>& Params);
	// #429: bulk save of every dirty package - one-shot end-of-workflow flush.
	static TSharedPtr<FJsonValue> SaveAllDirty(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ListTextures(const TSharedPtr<FJsonObject>& Params);

	// DataTable handlers
	static TSharedPtr<FJsonValue> CreateDataTable(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ReadDataTable(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ReimportDataTable(const TSharedPtr<FJsonObject>& Params);
	// #437: single-row append/update without re-serializing the whole table.
	static TSharedPtr<FJsonValue> SetDataTableRow(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> RemoveDataTableRow(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> GetDataTableRow(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> SetDataTableCell(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> RenameDataTableRow(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> FillDataTableFromJson(const TSharedPtr<FJsonObject>& Params);

	// CurveTable handlers
	static TSharedPtr<FJsonValue> CreateCurveTable(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ReadCurveTable(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ImportCurveTable(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> AddCurveTableRow(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> RemoveCurveTableRow(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> RenameCurveTableRow(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> GetCurveTableKeys(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> SetCurveTableKeys(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> AddCurveTableKey(const TSharedPtr<FJsonObject>& Params);

	// FBX import handlers
	static TSharedPtr<FJsonValue> ImportStaticMesh(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ImportSkeletalMesh(const TSharedPtr<FJsonObject>& Params);
	// #595: read/write Chaos cloth data on a skeletal mesh's clothing assets.
	static TSharedPtr<FJsonValue> ReadClothData(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> SetClothConfig(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ImportAnimation(const TSharedPtr<FJsonObject>& Params);

	// Mesh material handlers
	static TSharedPtr<FJsonValue> SetMeshMaterial(const TSharedPtr<FJsonObject>& Params);
	// #822: batch counterpart to SetMeshMaterial. Slots are addressable by name
	// as well as index, for static and skeletal meshes alike.
	static TSharedPtr<FJsonValue> SetMeshMaterialsBatch(const TSharedPtr<FJsonObject>& Params);

	// Mesh pivot handlers
	static TSharedPtr<FJsonValue> RecenterPivot(const TSharedPtr<FJsonObject>& Params);

	// Texture handlers
	static TSharedPtr<FJsonValue> ListTextureProperties(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> SetTextureProperties(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ImportTexture(const TSharedPtr<FJsonObject>& Params);
	// #697: export a texture to PNG on disk, and compare two textures.
	static TSharedPtr<FJsonValue> ExportTexture(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> CompareTextures(const TSharedPtr<FJsonObject>& Params);
	// #430: one-call batch of texture imports - loops AssetImportTasks inside the editor.
	static TSharedPtr<FJsonValue> ImportTextureBatch(const TSharedPtr<FJsonObject>& Params);
	// Create and persist a TextureRenderTarget2D with explicit render settings.
	static TSharedPtr<FJsonValue> CreateRenderTarget2D(const TSharedPtr<FJsonObject>& Params);

	// StringTable handlers
	static TSharedPtr<FJsonValue> CreateStringTable(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ReadStringTable(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ListStringTableKeys(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> GetStringTableEntry(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> SetStringTableEntry(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> RemoveStringTableEntry(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ImportStringTable(const TSharedPtr<FJsonObject>& Params);

	// Export
	static TSharedPtr<FJsonValue> ExportAsset(const TSharedPtr<FJsonObject>& Params);

	// Reimport
	static TSharedPtr<FJsonValue> ReimportAsset(const TSharedPtr<FJsonObject>& Params);

	// Socket handlers
	static TSharedPtr<FJsonValue> AddSocket(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> RemoveSocket(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ListSockets(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> SetSocketTransform(const TSharedPtr<FJsonObject>& Params);

	// #420: nested-path UPROPERTY setter for any asset (materials, datatables,
	// data assets, etc.) so callers don't read-modify-write struct copies.
	static TSharedPtr<FJsonValue> SetAssetProperty(const TSharedPtr<FJsonObject>& Params);
	// Append prevalidated JSON values to a reflected TArray without replacing
	// existing entries. Supports native and user-defined struct elements.
	static TSharedPtr<FJsonValue> AppendAssetArrayElements(const TSharedPtr<FJsonObject>& Params);
	// Batch counterpart to SetAssetProperty. Preflights every asset/property
	// before mutating any package and emits a replayable rollback payload.
	static TSharedPtr<FJsonValue> BulkSetAssetProperties(const TSharedPtr<FJsonObject>& Params);
	// #421: batch texture settings by canonical type (Normal/Grayscale/BaseColor/HDR).
	static TSharedPtr<FJsonValue> SetTextureSettingsByType(const TSharedPtr<FJsonObject>& Params);
	// #421: one-call factory for an Interchange pipeline asset with the
	// 15-property mesh-import boilerplate already configured.
	static TSharedPtr<FJsonValue> CreateInterchangePipeline(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ReloadPackage(const TSharedPtr<FJsonObject>& Params);

	// v0.7.8 - FTS5-backed asset search (stubs)
	static TSharedPtr<FJsonValue> SearchAssetsFTS(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ReindexAssetsFTS(const TSharedPtr<FJsonObject>& Params);

	// v0.7.19 issue #150 - AssetRegistry referencers for a set of packages
	static TSharedPtr<FJsonValue> GetReferencers(const TSharedPtr<FJsonObject>& Params);

	// issue #588 - AssetRegistry forward dependencies for a set of packages
	static TSharedPtr<FJsonValue> GetDependencies(const TSharedPtr<FJsonObject>& Params);

	// issue #579 - AssetManager primary-asset-id enumeration / verification
	static TSharedPtr<FJsonValue> GetPrimaryAssetIds(const TSharedPtr<FJsonObject>& Params);

	// v1.0.0-rc.2 - #155 (asset gaps)
	static TSharedPtr<FJsonValue> SetSkeletalMeshMaterialSlots(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> DiagnoseRegistry(const TSharedPtr<FJsonObject>& Params);

	// v1.0.0-rc.3 - #177, #192, #193
	static TSharedPtr<FJsonValue> GetMeshBounds(const TSharedPtr<FJsonObject>& Params);
	// #431: one-call mesh QA - bounds + materials + LOD/vertex/skeleton.
	static TSharedPtr<FJsonValue> GetMeshInfo(const TSharedPtr<FJsonObject>& Params);
	// #593: list bones (names + rest-pose transforms) from a SkeletalMesh/Skeleton asset.
	static TSharedPtr<FJsonValue> ListSkeletonBones(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> GetMeshCollision(const TSharedPtr<FJsonObject>& Params);
	// Read-only mesh inspection: per-LOD counts, UV channel analysis,
	// paginated vertex data, quality report and two-mesh comparison.
	static TSharedPtr<FJsonValue> GetMeshLods(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> GetMeshUvs(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> GetVertexData(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> AnalyzeMeshQuality(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> CompareMeshes(const TSharedPtr<FJsonObject>& Params);
	// Per-channel vertex color statistics of one LOD, read from the mesh
	// description so the reported values are the exact floats geometry and
	// LOD operations must preserve.
	static TSharedPtr<FJsonValue> GetMeshVertexColors(const TSharedPtr<FJsonObject>& Params);
	// Byte-exact vertex color / UV comparison of two mesh descriptions. The
	// invariant check used before and after geometry and LOD operations.
	// Returns false when the descriptions cannot be compared element-wise.
	static bool CompareMeshDescriptionAttributes(FMeshDescription& DescriptionA, FMeshDescription& DescriptionB, FMeshAttributeDiff& OutDiff);
	// LOD writes that never rewrite LOD0 attributes: generate LODs from
	// simplified LOD0 geometry, set the LOD switching screen sizes, and copy
	// one mesh's LOD slot into another. Writes follow the engine's
	// UStaticMeshEditorSubsystem commit path (source model + committed
	// description + one PostEditChange rebuild with the mesh's own build
	// settings); BuildFromMeshDescriptions is deliberately not used.
	static TSharedPtr<FJsonValue> AutoGenerateLods(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> SetLodScreenSizes(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> CopyLod(const TSharedPtr<FJsonObject>& Params);
	// Geometry writes on one LOD, same commit discipline as the LOD writes
	// above (cached description edited or replaced, one PostEditChange rebuild
	// with the mesh's own build settings, no BuildFromMeshDescriptions).
	// simplify_mesh reduces a LOD to a triangle budget with UV-seam splits and
	// collapses off; fill_mesh_holes closes open boundary loops (a hole-free
	// LOD is a reported no-op); mirror_mesh reflects a LOD across one axis in
	// place - bounds flip, triangle count and the vertex color / UV streams
	// stay byte-identical.
	static TSharedPtr<FJsonValue> SimplifyMesh(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> FillMeshHoles(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> MirrorMesh(const TSharedPtr<FJsonObject>& Params);
	// Read-only per-LOD section table (material index, triangles, material
	// path and slot name per section).
	static TSharedPtr<FJsonValue> GetLodSectionSlots(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> MoveFolder(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> SetMeshNav(const TSharedPtr<FJsonObject>& Params);
	// #212: create empty content browser folders
	static TSharedPtr<FJsonValue> CreateFolder(const TSharedPtr<FJsonObject>& Params);
	// Delete content browser folder(s) - empty by default; force=true also removes contained assets.
	static TSharedPtr<FJsonValue> DeleteFolder(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> MigrateAssets(const TSharedPtr<FJsonObject>& Params);
	// #270: read AssetImportData source filenames from imported assets
	static TSharedPtr<FJsonValue> ReadImportSources(const TSharedPtr<FJsonObject>& Params);

	// #279: detect stuck-unloadable assets and recover without editor restart
	static TSharedPtr<FJsonValue> HealthCheck(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ForceReload(const TSharedPtr<FJsonObject>& Params);

	// #686: UserDefinedEnum authoring (create, list values, add/rename/remove enumerator)
	static TSharedPtr<FJsonValue> CreateUserDefinedEnum(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ListEnumValues(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> EditUserDefinedEnum(const TSharedPtr<FJsonObject>& Params);

	// #735: UserDefinedStruct authoring (create, list fields, add/rename/retype/remove member).
	// rename_field preserves the member GUID so Blueprint pins and DataTable rows survive.
	static TSharedPtr<FJsonValue> CreateUserDefinedStruct(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> ListStructFields(const TSharedPtr<FJsonObject>& Params);
	static TSharedPtr<FJsonValue> EditUserDefinedStruct(const TSharedPtr<FJsonObject>& Params);
};
