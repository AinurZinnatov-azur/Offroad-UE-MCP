// Portions adapted from Monolith (MIT, github.com/tumourlove/monolith).
// Split from AssetHandlers.cpp to keep that file under 3k lines.
// All functions below are still members of FAssetHandlers - this file is a
// translation-unit partition, not a new class. Handler registration
// stays in AssetHandlers.cpp::RegisterHandlers.

#include "AssetHandlers.h"
#include "HandlerRegistry.h"
#include "HandlerUtils.h"
#include "UE_MCP_BridgeModule.h"
// FSkeletalMaterial moved out of Engine/SkeletalMesh.h in later UE versions.
// Pull it explicitly via SkinnedAssetCommon when available.
#if __has_include("Engine/SkinnedAssetCommon.h")
#include "Engine/SkinnedAssetCommon.h"
#endif
#include "HandlerJsonProperty.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "Editor.h"
#include "FileHelpers.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/Package.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "EditorScriptingUtilities/Public/EditorAssetLibrary.h"
#include "EditorFramework/AssetImportData.h"
#include "Engine/StaticMesh.h"
#include "Engine/SkeletalMesh.h"
#include "ClothingAsset.h"
#include "ClothLODData.h"
#include "PointWeightMap.h"
#include "ClothConfigBase.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "Animation/Skeleton.h"
#include "StaticMeshResources.h"
#include "Materials/MaterialInterface.h"
#include "PhysicsEngine/BodySetup.h"
#include "AI/Navigation/NavCollisionBase.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "ScopedTransaction.h"
#include "MeshDescription.h"
#include "MeshAttributes.h"
#include "StaticMeshAttributes.h"
// LOD generation and copying: the GeometryScript simplifier runs as a local
// calculator on a transient UDynamicMesh (never through CopyMeshToStaticMesh)
// and the FMeshDescription <-> FDynamicMesh3 converters come from
// MeshConversion. The resulting descriptions attach to the mesh through the
// engine's own commit path, not BuildFromMeshDescriptions.
#include "UDynamicMesh.h"
#include "MeshDescriptionToDynamicMesh.h"
#include "DynamicMeshToMeshDescription.h"
#include "GeometryScript/MeshSimplifyFunctions.h"
// Hole filling joins the simplifier as a local GeometryScript calculator on
// transient UDynamicMeshes; the result travels back through the same commit
// path, never CopyMeshToStaticMesh.
#include "GeometryScript/MeshRepairFunctions.h"

TSharedPtr<FJsonValue> FAssetHandlers::SetMeshMaterial(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireStringAlt(Params, TEXT("assetPath"), TEXT("path"), AssetPath)) return Err;

	FString MaterialPath;
	if (auto Err = RequireString(Params, TEXT("materialPath"), MaterialPath)) return Err;

	int32 SlotIndex = OptionalInt(Params, TEXT("slotIndex"), 0);

	UStaticMesh* Mesh = Cast<UStaticMesh>(StaticLoadObject(UStaticMesh::StaticClass(), nullptr, *AssetPath));
	if (!Mesh)
	{
		return MCPError(FString::Printf(TEXT("Failed to load static mesh at '%s'"), *AssetPath));
	}

	UMaterialInterface* Material = Cast<UMaterialInterface>(StaticLoadObject(UMaterialInterface::StaticClass(), nullptr, *MaterialPath));
	if (!Material)
	{
		return MCPError(FString::Printf(TEXT("Failed to load material at '%s'"), *MaterialPath));
	}

	if (SlotIndex < 0 || SlotIndex >= Mesh->GetStaticMaterials().Num())
	{
		return MCPError(FString::Printf(TEXT("Slot index %d out of range (mesh has %d slots)"), SlotIndex, Mesh->GetStaticMaterials().Num()));
	}

	// Capture previous material for self-inverse rollback.
	FString PreviousMaterialPath;
	if (UMaterialInterface* Prev = Mesh->GetMaterial(SlotIndex))
	{
		PreviousMaterialPath = Prev->GetPathName();
	}

	Mesh->SetMaterial(SlotIndex, Material);
	UEditorAssetLibrary::SaveAsset(AssetPath, false);

	auto Result = MCPSuccess();
	MCPSetUpdated(Result);
	Result->SetStringField(TEXT("assetPath"), AssetPath);
	Result->SetStringField(TEXT("materialPath"), MaterialPath);
	Result->SetNumberField(TEXT("slotIndex"), SlotIndex);
	Result->SetStringField(TEXT("previousMaterialPath"), PreviousMaterialPath);

	if (!PreviousMaterialPath.IsEmpty())
	{
		TSharedPtr<FJsonObject> Payload = MakeShared<FJsonObject>();
		Payload->SetStringField(TEXT("assetPath"), AssetPath);
		Payload->SetStringField(TEXT("materialPath"), PreviousMaterialPath);
		Payload->SetNumberField(TEXT("slotIndex"), SlotIndex);
		MCPSetRollback(Result, TEXT("set_mesh_material"), Payload);
	}

	return MCPResult(Result);
}

// ─── #822 set_mesh_materials_batch ──────────────────────────────────
// Batch counterpart to set_mesh_material. Assigning materials to an imported
// kit is N meshes x M slots, and one call per pair made material assignment
// the only step in the import path that scales with kit size.
//
// Slots are addressable by NAME as well as by index. A reimport is free to
// reorder slot indices while the imported slot names stay put, so a batch
// keyed on index alone silently writes the wrong material after a reimport.
// Static and skeletal meshes are both accepted; the handler reads the
// material array that matches the asset it loaded.
namespace
{
	constexpr int32 MaxMeshMaterialAssignments = 500;

	// Per-item outcome vocabulary. Every submitted assignment gets exactly one
	// of these back, so a caller can always account for all N entries it sent.
	const TCHAR* const MeshMatStatusOk           = TEXT("ok");
	const TCHAR* const MeshMatStatusInvalid      = TEXT("invalid");
	const TCHAR* const MeshMatStatusProtected    = TEXT("protected");
	const TCHAR* const MeshMatStatusDuplicate    = TEXT("duplicate");
	const TCHAR* const MeshMatStatusNotFound     = TEXT("not_found");
	const TCHAR* const MeshMatStatusSlotNotFound = TEXT("slot_not_found");
	const TCHAR* const MeshMatStatusUpdated      = TEXT("updated");
	const TCHAR* const MeshMatStatusUnchanged    = TEXT("unchanged");
	const TCHAR* const MeshMatStatusFailed       = TEXT("failed");
	const TCHAR* const MeshMatStatusSkipped      = TEXT("skipped");

	struct FPreparedMeshMaterialAssignment
	{
		int32 ItemIndex = 0;
		FString AssetPath;
		FString MaterialPath;
		/** Slot addressing exactly as submitted, echoed back on rejection. */
		FString RequestedSlotName;
		int32 RequestedSlotIndex = INDEX_NONE;
		bool bHasSlotName = false;
		bool bHasSlotIndex = false;
		/** Slot the preflight resolved the request to. */
		int32 SlotIndex = INDEX_NONE;
		FString SlotName;
		FString PreviousMaterialPath;
		UMaterialInterface* Material = nullptr;
		int32 TargetIndex = INDEX_NONE;
		/** Preflight verdict. An empty error means the item is eligible to apply. */
		FString Status;
		FString Error;
		bool bWouldChange = false;
		bool bApplied = false;
		bool bChanged = false;
		bool PassedPreflight() const { return Error.IsEmpty(); }
	};

	/** One mesh asset plus every assignment aimed at it, so a mesh is loaded,
	 *  written and saved once no matter how many of its slots the batch names. */
	struct FPreparedMeshTarget
	{
		UStaticMesh* StaticMesh = nullptr;
		USkeletalMesh* SkeletalMesh = nullptr;
		/** Working copy for skeletal meshes; USkeletalMesh has no per-slot setter. */
		TArray<FSkeletalMaterial> SkeletalMaterials;
		TArray<int32> AssignmentIndices;
		bool bChanged = false;
		bool bSaved = false;
	};

	/** Human-readable slot inventory, so a slotName miss says what WAS there. */
	FString DescribeMeshSlots(const FPreparedMeshTarget& Target)
	{
		TArray<FString> Names;
		if (Target.StaticMesh)
		{
			for (const FStaticMaterial& Slot : Target.StaticMesh->GetStaticMaterials())
			{
				Names.Add(Slot.MaterialSlotName.ToString());
			}
		}
		else
		{
			for (const FSkeletalMaterial& Slot : Target.SkeletalMaterials)
			{
				Names.Add(Slot.MaterialSlotName.ToString());
			}
		}
		return FString::Join(Names, TEXT(", "));
	}

	/** Per-item record. Shape matches the other batch handlers: index, ok,
	 *  status, error, plus the resolved addressing so the caller can diff. */
	TSharedPtr<FJsonObject> MakeMeshMaterialItemResult(
		const FPreparedMeshMaterialAssignment& Item,
		const TCHAR* Status,
		bool bOk,
		bool bDryRun,
		bool bSaved)
	{
		TSharedPtr<FJsonObject> Entry = MakeShared<FJsonObject>();
		Entry->SetNumberField(TEXT("index"), Item.ItemIndex);
		Entry->SetBoolField(TEXT("ok"), bOk);
		Entry->SetStringField(TEXT("status"), Status);
		Entry->SetStringField(TEXT("assetPath"), Item.AssetPath);
		Entry->SetStringField(TEXT("materialPath"), Item.MaterialPath);
		if (Item.SlotIndex != INDEX_NONE)
		{
			Entry->SetNumberField(TEXT("slotIndex"), Item.SlotIndex);
			Entry->SetStringField(TEXT("slotName"), Item.SlotName);
			Entry->SetStringField(TEXT("previousMaterialPath"), Item.PreviousMaterialPath);
		}
		Entry->SetBoolField(TEXT("changed"), Item.bChanged);
		Entry->SetBoolField(TEXT("wouldChange"), bDryRun && Item.bWouldChange);
		Entry->SetBoolField(TEXT("saved"), bSaved);
		if (!Item.Error.IsEmpty()) Entry->SetStringField(TEXT("error"), Item.Error);
		return Entry;
	}
}

// Every submitted assignment comes back with its own ok/status/index/error.
// The default is all-or-nothing: a preflight rejection anywhere aborts before
// a single mesh is touched. continueOnError applies the assignments that did
// pass and reports the rejects alongside them. The apply pass never
// early-returns, so writes that already landed are always described.
TSharedPtr<FJsonValue> FAssetHandlers::SetMeshMaterialsBatch(const TSharedPtr<FJsonObject>& Params)
{
	const TArray<TSharedPtr<FJsonValue>>* Assignments = nullptr;
	if (!Params->TryGetArrayField(TEXT("assignments"), Assignments) || !Assignments)
	{
		return MCPError(TEXT("Missing 'assignments' array"));
	}
	if (Assignments->Num() == 0)
	{
		return MCPError(TEXT("'assignments' must contain at least one entry"));
	}
	if (Assignments->Num() > MaxMeshMaterialAssignments)
	{
		return MCPError(FString::Printf(
			TEXT("'assignments' exceeds the maximum batch size of %d (received %d)"),
			MaxMeshMaterialAssignments, Assignments->Num()));
	}

	const bool bSave = OptionalBool(Params, TEXT("save"), true);
	const bool bDryRun = OptionalBool(Params, TEXT("dryRun"), false);
	const bool bContinueOnError = OptionalBool(Params, TEXT("continueOnError"), false);

	TArray<FPreparedMeshMaterialAssignment> Prepared;
	Prepared.Reserve(Assignments->Num());
	TArray<FPreparedMeshTarget> Targets;
	TMap<FString, int32> TargetByPath;
	TSet<FString> ClaimedSlots;
	int32 PreflightFailedCount = 0;
	FString FirstPreflightError;

	// Preflight: resolve every mesh, material and slot without mutating
	// anything. Rejections are recorded on the item rather than returned, so
	// the caller sees all of them at once instead of only the first.
	for (int32 ItemIndex = 0; ItemIndex < Assignments->Num(); ++ItemIndex)
	{
		FPreparedMeshMaterialAssignment Item;
		Item.ItemIndex = ItemIndex;

		auto Reject = [&Item, &PreflightFailedCount, &FirstPreflightError]
			(const TCHAR* Status, const FString& Message)
		{
			Item.Status = Status;
			Item.Error = Message;
			++PreflightFailedCount;
			if (FirstPreflightError.IsEmpty()) FirstPreflightError = Message;
		};

		const TSharedPtr<FJsonObject>* ItemObject = nullptr;
		if (!(*Assignments)[ItemIndex].IsValid()
			|| !(*Assignments)[ItemIndex]->TryGetObject(ItemObject)
			|| !ItemObject || !(*ItemObject).IsValid())
		{
			Reject(MeshMatStatusInvalid, FString::Printf(TEXT("assignments[%d] must be an object"), ItemIndex));
			Prepared.Add(MoveTemp(Item));
			continue;
		}

		FString AssetPath;
		if (!(*ItemObject)->TryGetStringField(TEXT("assetPath"), AssetPath) || AssetPath.IsEmpty())
		{
			Reject(MeshMatStatusInvalid, FString::Printf(TEXT("assignments[%d].assetPath must be a non-empty string"), ItemIndex));
			Prepared.Add(MoveTemp(Item));
			continue;
		}
		Item.AssetPath = AssetPath;

		if (MCPIsProtectedAssetPath(AssetPath))
		{
			Reject(MeshMatStatusProtected, FString::Printf(
				TEXT("Refusing to mutate protected mount: %s. Engine, /Script/, /Memory/, /Temp/ are read-only via the bridge."),
				*AssetPath));
			Prepared.Add(MoveTemp(Item));
			continue;
		}

		FString MaterialPath;
		if (!(*ItemObject)->TryGetStringField(TEXT("materialPath"), MaterialPath) || MaterialPath.IsEmpty())
		{
			Reject(MeshMatStatusInvalid, FString::Printf(TEXT("assignments[%d].materialPath must be a non-empty string"), ItemIndex));
			Prepared.Add(MoveTemp(Item));
			continue;
		}
		Item.MaterialPath = MaterialPath;

		double RawSlotIndex = 0;
		Item.bHasSlotIndex = (*ItemObject)->TryGetNumberField(TEXT("slotIndex"), RawSlotIndex);
		if (Item.bHasSlotIndex) Item.RequestedSlotIndex = (int32)RawSlotIndex;
		FString RequestedSlotName;
		Item.bHasSlotName = (*ItemObject)->TryGetStringField(TEXT("slotName"), RequestedSlotName) && !RequestedSlotName.IsEmpty();
		Item.RequestedSlotName = RequestedSlotName;

		UStaticMesh* AsStaticMesh = LoadAssetByPath<UStaticMesh>(AssetPath);
		USkeletalMesh* AsSkeletalMesh = AsStaticMesh ? nullptr : LoadAssetByPath<USkeletalMesh>(AssetPath);
		if (!AsStaticMesh && !AsSkeletalMesh)
		{
			Reject(MeshMatStatusNotFound, FString::Printf(
				TEXT("Preflight failed: no StaticMesh or SkeletalMesh at '%s'"), *AssetPath));
			Prepared.Add(MoveTemp(Item));
			continue;
		}

		UMaterialInterface* Material = LoadAssetByPath<UMaterialInterface>(MaterialPath);
		if (!Material)
		{
			Reject(MeshMatStatusNotFound, FString::Printf(
				TEXT("Preflight failed: could not load material '%s'"), *MaterialPath));
			Prepared.Add(MoveTemp(Item));
			continue;
		}
		Item.Material = Material;

		// Group on the loaded object's path so two spellings of the same asset
		// ("/Game/A/SM_X" and "/Game/A/SM_X.SM_X") land in one target.
		const FString CanonicalPath = AsStaticMesh ? AsStaticMesh->GetPathName() : AsSkeletalMesh->GetPathName();
		if (const int32* Existing = TargetByPath.Find(CanonicalPath))
		{
			Item.TargetIndex = *Existing;
		}
		else
		{
			FPreparedMeshTarget Target;
			Target.StaticMesh = AsStaticMesh;
			Target.SkeletalMesh = AsSkeletalMesh;
			if (AsSkeletalMesh) Target.SkeletalMaterials = AsSkeletalMesh->GetMaterials();
			Item.TargetIndex = Targets.Add(MoveTemp(Target));
			TargetByPath.Add(CanonicalPath, Item.TargetIndex);
		}
		const FPreparedMeshTarget& Target = Targets[Item.TargetIndex];
		const int32 SlotCount = AsStaticMesh ? AsStaticMesh->GetStaticMaterials().Num() : Target.SkeletalMaterials.Num();

		auto SlotNameAt = [&Target, AsStaticMesh](int32 Index) -> FName
		{
			return AsStaticMesh
				? AsStaticMesh->GetStaticMaterials()[Index].MaterialSlotName
				: Target.SkeletalMaterials[Index].MaterialSlotName;
		};

		int32 ResolvedSlot = INDEX_NONE;
		if (Item.bHasSlotName)
		{
			const FName Wanted(*Item.RequestedSlotName);
			for (int32 Slot = 0; Slot < SlotCount; ++Slot)
			{
				if (SlotNameAt(Slot) == Wanted) { ResolvedSlot = Slot; break; }
			}
			if (ResolvedSlot == INDEX_NONE)
			{
				Reject(MeshMatStatusSlotNotFound, FString::Printf(
					TEXT("slotName '%s' not found on '%s' (slots: %s)"),
					*Item.RequestedSlotName, *AssetPath, *DescribeMeshSlots(Target)));
				Prepared.Add(MoveTemp(Item));
				continue;
			}
			// Both forms given and disagreeing is ambiguous. Silently honouring
			// one of them is how the wrong slot gets overwritten.
			if (Item.bHasSlotIndex && Item.RequestedSlotIndex != ResolvedSlot)
			{
				Reject(MeshMatStatusInvalid, FString::Printf(
					TEXT("slotName '%s' resolves to index %d on '%s' but slotIndex %d was also passed. Pass one, or make them agree."),
					*Item.RequestedSlotName, ResolvedSlot, *AssetPath, Item.RequestedSlotIndex));
				Prepared.Add(MoveTemp(Item));
				continue;
			}
		}
		else
		{
			// Matches set_mesh_material: slotIndex defaults to 0.
			ResolvedSlot = Item.bHasSlotIndex ? Item.RequestedSlotIndex : 0;
			if (ResolvedSlot < 0 || ResolvedSlot >= SlotCount)
			{
				Reject(MeshMatStatusSlotNotFound, FString::Printf(
					TEXT("slotIndex %d out of range on '%s' (mesh has %d slots: %s)"),
					ResolvedSlot, *AssetPath, SlotCount, *DescribeMeshSlots(Target)));
				Prepared.Add(MoveTemp(Item));
				continue;
			}
		}

		const FString SlotKey = FString::Printf(TEXT("%s#%d"), *CanonicalPath, ResolvedSlot);
		if (ClaimedSlots.Contains(SlotKey))
		{
			Reject(MeshMatStatusDuplicate, FString::Printf(
				TEXT("Duplicate target in batch: '%s' slot %d is assigned more than once. Keep one assignment per slot so the write order is unambiguous."),
				*AssetPath, ResolvedSlot));
			Prepared.Add(MoveTemp(Item));
			continue;
		}
		ClaimedSlots.Add(SlotKey);

		Item.SlotIndex = ResolvedSlot;
		Item.SlotName = SlotNameAt(ResolvedSlot).ToString();
		UMaterialInterface* PreviousMaterial = AsStaticMesh
			? AsStaticMesh->GetStaticMaterials()[ResolvedSlot].MaterialInterface
			: Target.SkeletalMaterials[ResolvedSlot].MaterialInterface;
		if (PreviousMaterial) Item.PreviousMaterialPath = PreviousMaterial->GetPathName();
		Item.bWouldChange = PreviousMaterial != Material;

		Targets[Item.TargetIndex].AssignmentIndices.Add(Prepared.Num());
		Prepared.Add(MoveTemp(Item));
	}

	// All-or-nothing default: report every verdict, mutate nothing.
	if (PreflightFailedCount > 0 && !bContinueOnError)
	{
		TArray<TSharedPtr<FJsonValue>> RejectResults;
		RejectResults.Reserve(Prepared.Num());
		for (const FPreparedMeshMaterialAssignment& Item : Prepared)
		{
			const bool bPassed = Item.PassedPreflight();
			RejectResults.Add(MakeShared<FJsonValueObject>(MakeMeshMaterialItemResult(
				Item, bPassed ? MeshMatStatusSkipped : *Item.Status, bPassed, bDryRun, false)));
		}

		auto Rejected = MCPSuccess();
		Rejected->SetBoolField(TEXT("success"), false);
		Rejected->SetStringField(TEXT("error"), FString::Printf(
			TEXT("Preflight failed for %d of %d assignments; no meshes were modified. First failure: %s. Pass continueOnError=true to apply the assignments that did pass."),
			PreflightFailedCount, Prepared.Num(), *FirstPreflightError));
		Rejected->SetBoolField(TEXT("dryRun"), bDryRun);
		Rejected->SetBoolField(TEXT("continueOnError"), false);
		Rejected->SetBoolField(TEXT("preflightPassed"), false);
		Rejected->SetNumberField(TEXT("requestedCount"), Prepared.Num());
		Rejected->SetNumberField(TEXT("meshCount"), Targets.Num());
		Rejected->SetNumberField(TEXT("preflightFailedCount"), PreflightFailedCount);
		Rejected->SetNumberField(TEXT("updatedCount"), 0);
		Rejected->SetNumberField(TEXT("unchangedCount"), 0);
		Rejected->SetNumberField(TEXT("failedCount"), PreflightFailedCount);
		Rejected->SetNumberField(TEXT("skippedCount"), Prepared.Num() - PreflightFailedCount);
		Rejected->SetNumberField(TEXT("savedMeshCount"), 0);
		Rejected->SetNumberField(TEXT("saveFailedCount"), 0);
		Rejected->SetArrayField(TEXT("items"), RejectResults);
		return MCPResult(Rejected);
	}

	// Apply, one mesh at a time so each package is written and saved once.
	// A failure here is recorded on its item; the remaining meshes still run.
	int32 SavedMeshCount = 0;
	int32 SaveFailedCount = 0;
	if (!bDryRun)
	{
		for (FPreparedMeshTarget& Target : Targets)
		{
			for (const int32 PreparedIndex : Target.AssignmentIndices)
			{
				FPreparedMeshMaterialAssignment& Item = Prepared[PreparedIndex];
				if (!Item.PassedPreflight()) continue;

				if (Target.StaticMesh)
				{
					if (!Target.StaticMesh->GetStaticMaterials().IsValidIndex(Item.SlotIndex))
					{
						Item.Status = MeshMatStatusFailed;
						Item.Error = FString::Printf(
							TEXT("Apply failed after preflight for '%s' slot %d: the slot no longer exists"),
							*Item.AssetPath, Item.SlotIndex);
						continue;
					}
					// UStaticMesh::SetMaterial owns its own transaction and
					// property-change notification, so no manual PostEditChange.
					Target.StaticMesh->SetMaterial(Item.SlotIndex, Item.Material);
					if (Target.StaticMesh->GetStaticMaterials()[Item.SlotIndex].MaterialInterface != Item.Material)
					{
						Item.Status = MeshMatStatusFailed;
						Item.Error = FString::Printf(
							TEXT("Apply failed after preflight for '%s' slot %d: the mesh did not accept '%s'"),
							*Item.AssetPath, Item.SlotIndex, *Item.MaterialPath);
						continue;
					}
				}
				else
				{
					if (!Target.SkeletalMaterials.IsValidIndex(Item.SlotIndex))
					{
						Item.Status = MeshMatStatusFailed;
						Item.Error = FString::Printf(
							TEXT("Apply failed after preflight for '%s' slot %d: the slot no longer exists"),
							*Item.AssetPath, Item.SlotIndex);
						continue;
					}
					Target.SkeletalMaterials[Item.SlotIndex].MaterialInterface = Item.Material;
				}

				Item.bApplied = true;
				Item.bChanged = Item.bWouldChange;
				Target.bChanged |= Item.bChanged;
			}

			// USkeletalMesh has no per-slot setter; the whole array goes back at
			// once, after every assignment for this mesh has been folded in.
			if (Target.SkeletalMesh && Target.bChanged)
			{
				Target.SkeletalMesh->Modify();
				Target.SkeletalMesh->SetMaterials(Target.SkeletalMaterials);
				Target.SkeletalMesh->PostEditChange();
				Target.SkeletalMesh->MarkPackageDirty();
			}

			if (bSave && Target.bChanged)
			{
				UObject* Mesh = Target.StaticMesh
					? static_cast<UObject*>(Target.StaticMesh)
					: static_cast<UObject*>(Target.SkeletalMesh);
				Target.bSaved = UEditorAssetLibrary::SaveLoadedAsset(Mesh, /*bOnlyIfIsDirty=*/false);
				if (Target.bSaved) ++SavedMeshCount;
				else ++SaveFailedCount;
			}
		}
	}

	TArray<TSharedPtr<FJsonValue>> ItemResults;
	TArray<TSharedPtr<FJsonValue>> RollbackAssignments;
	ItemResults.Reserve(Prepared.Num());
	int32 UpdatedCount = 0;
	int32 UnchangedCount = 0;
	int32 FailedCount = 0;
	int32 RollbackSkippedCount = 0;

	for (const FPreparedMeshMaterialAssignment& Item : Prepared)
	{
		const bool bSaved = Item.bApplied && Item.TargetIndex != INDEX_NONE && Targets[Item.TargetIndex].bSaved;
		const TCHAR* Status = MeshMatStatusUnchanged;
		bool bOk = true;
		if (!Item.Error.IsEmpty())
		{
			Status = *Item.Status;
			bOk = false;
			++FailedCount;
		}
		else if (bDryRun)
		{
			Status = MeshMatStatusOk;
		}
		else if (Item.bChanged)
		{
			Status = MeshMatStatusUpdated;
			++UpdatedCount;
		}
		else
		{
			++UnchangedCount;
		}

		ItemResults.Add(MakeShared<FJsonValueObject>(MakeMeshMaterialItemResult(Item, Status, bOk, bDryRun, bSaved)));

		if (!bDryRun && Item.bApplied && Item.bChanged)
		{
			// A slot that was empty before cannot be restored through a handler
			// that requires a materialPath, so it is counted rather than faked.
			if (Item.PreviousMaterialPath.IsEmpty())
			{
				++RollbackSkippedCount;
			}
			else
			{
				TSharedPtr<FJsonObject> Undo = MakeShared<FJsonObject>();
				Undo->SetStringField(TEXT("assetPath"), Item.AssetPath);
				Undo->SetNumberField(TEXT("slotIndex"), Item.SlotIndex);
				Undo->SetStringField(TEXT("materialPath"), Item.PreviousMaterialPath);
				RollbackAssignments.Add(MakeShared<FJsonValueObject>(Undo));
			}
		}
	}

	auto Result = MCPSuccess();
	Result->SetBoolField(TEXT("success"), FailedCount == 0);
	if (FailedCount > 0)
	{
		Result->SetStringField(TEXT("error"), FString::Printf(
			TEXT("%d of %d assignments failed; see items[] for the per-item status."),
			FailedCount, Prepared.Num()));
	}
	Result->SetBoolField(TEXT("dryRun"), bDryRun);
	Result->SetBoolField(TEXT("continueOnError"), bContinueOnError);
	Result->SetBoolField(TEXT("preflightPassed"), PreflightFailedCount == 0);
	Result->SetNumberField(TEXT("requestedCount"), Prepared.Num());
	Result->SetNumberField(TEXT("meshCount"), Targets.Num());
	Result->SetNumberField(TEXT("preflightFailedCount"), PreflightFailedCount);
	Result->SetNumberField(TEXT("updatedCount"), UpdatedCount);
	Result->SetNumberField(TEXT("unchangedCount"), UnchangedCount);
	Result->SetNumberField(TEXT("failedCount"), FailedCount);
	Result->SetNumberField(TEXT("savedMeshCount"), SavedMeshCount);
	Result->SetNumberField(TEXT("saveFailedCount"), SaveFailedCount);
	Result->SetArrayField(TEXT("items"), ItemResults);
	if (!bDryRun) Result->SetNumberField(TEXT("rollbackSkippedCount"), RollbackSkippedCount);
	if (!bDryRun && UpdatedCount > 0) MCPSetUpdated(Result);
	if (RollbackAssignments.Num() > 0)
	{
		TSharedPtr<FJsonObject> Payload = MakeShared<FJsonObject>();
		Payload->SetArrayField(TEXT("assignments"), RollbackAssignments);
		Payload->SetBoolField(TEXT("save"), bSave);
		Payload->SetBoolField(TEXT("dryRun"), false);
		Payload->SetBoolField(TEXT("continueOnError"), true);
		MCPSetRollback(Result, TEXT("set_mesh_materials_batch"), Payload);
	}
	return MCPResult(Result);
}

TSharedPtr<FJsonValue> FAssetHandlers::RecenterPivot(const TSharedPtr<FJsonObject>& Params)
{
	// Support single assetPath or array of assetPaths
	TArray<FString> AssetPaths;
	const TArray<TSharedPtr<FJsonValue>>* PathsArray = nullptr;
	FString SinglePath;

	if (Params->TryGetArrayField(TEXT("assetPaths"), PathsArray))
	{
		for (const auto& Val : *PathsArray)
		{
			FString P;
			if (Val->TryGetString(P) && !P.IsEmpty())
			{
				AssetPaths.Add(P);
			}
		}
	}
	else if (Params->TryGetStringField(TEXT("assetPath"), SinglePath) || Params->TryGetStringField(TEXT("path"), SinglePath))
	{
		if (!SinglePath.IsEmpty())
		{
			AssetPaths.Add(SinglePath);
		}
	}

	if (AssetPaths.Num() == 0)
	{
		return MCPError(TEXT("Missing 'assetPath' (string) or 'assetPaths' (array of strings)"));
	}

	// Load all meshes
	TArray<UStaticMesh*> Meshes;
	for (const FString& Path : AssetPaths)
	{
		UStaticMesh* Mesh = Cast<UStaticMesh>(StaticLoadObject(UStaticMesh::StaticClass(), nullptr, *Path));
		if (!Mesh)
		{
			return MCPError(FString::Printf(TEXT("Failed to load static mesh at '%s'"), *Path));
		}
		Meshes.Add(Mesh);
	}

	// Compute the center from the FIRST mesh (reference mesh)
	FMeshDescription* RefDesc = Meshes[0]->GetMeshDescription(0);
	if (!RefDesc)
	{
		return MCPError(TEXT("Failed to get mesh description for reference mesh LOD 0"));
	}

	FVertexArray& RefVerts = RefDesc->Vertices();
	TVertexAttributesRef<FVector3f> RefPositions = RefDesc->GetVertexPositions();

	FVector3f Center = FVector3f::ZeroVector;
	int32 RefVertCount = RefVerts.Num();
	if (RefVertCount == 0)
	{
		return MCPError(TEXT("Reference mesh has no vertices"));
	}

	for (FVertexID VertID : RefVerts.GetElementIDs())
	{
		Center += RefPositions[VertID];
	}
	Center /= (float)RefVertCount;

	// Apply the SAME offset to ALL meshes
	TArray<TSharedPtr<FJsonValue>> ResultArray;
	for (int32 i = 0; i < Meshes.Num(); i++)
	{
		FMeshDescription* MeshDesc = Meshes[i]->GetMeshDescription(0);
		if (!MeshDesc) continue;

		FVertexArray& Verts = MeshDesc->Vertices();
		TVertexAttributesRef<FVector3f> Positions = MeshDesc->GetVertexPositions();

		for (FVertexID VertID : Verts.GetElementIDs())
		{
			Positions[VertID] -= Center;
		}

		Meshes[i]->CommitMeshDescription(0);
		Meshes[i]->Build(false);
		Meshes[i]->PostEditChange();
		Meshes[i]->MarkPackageDirty();
		UEditorAssetLibrary::SaveAsset(AssetPaths[i], false);

		TSharedPtr<FJsonObject> Entry = MakeShared<FJsonObject>();
		Entry->SetStringField(TEXT("assetPath"), AssetPaths[i]);
		Entry->SetNumberField(TEXT("vertexCount"), Verts.Num());
		ResultArray.Add(MakeShared<FJsonValueObject>(Entry));
	}

	auto Result = MCPSuccess();
	MCPSetUpdated(Result);
	Result->SetArrayField(TEXT("meshes"), ResultArray);
	Result->SetStringField(TEXT("offsetApplied"), FString::Printf(TEXT("(%.2f, %.2f, %.2f)"), Center.X, Center.Y, Center.Z));
	Result->SetNumberField(TEXT("meshCount"), Meshes.Num());
	// No rollback: destructive/external - vertex offsets applied non-idempotently;
	// re-running shifts the pivot again. Not natural-key idempotent.

	return MCPResult(Result);
}


// ─── #155 asset(set_sk_material_slots) ──────────────────────────────
// Blueprint component property writes to SkeletalMeshComponent.OverrideMaterials
// are silently reverted by UE's ICH pipeline; the reliable path is to mutate
// USkeletalMesh.Materials directly. Accepts either slotName or slotIndex per
// entry. Missing slot names are reported, not skipped silently.
TSharedPtr<FJsonValue> FAssetHandlers::SetSkeletalMeshMaterialSlots(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireStringAlt(Params, TEXT("assetPath"), TEXT("path"), AssetPath)) return Err;

	const TArray<TSharedPtr<FJsonValue>>* SlotsArr = nullptr;
	if (!Params->TryGetArrayField(TEXT("slots"), SlotsArr))
	{
		return MCPError(TEXT("Missing 'slots' array parameter"));
	}

	USkeletalMesh* Mesh = Cast<USkeletalMesh>(StaticLoadObject(USkeletalMesh::StaticClass(), nullptr, *AssetPath));
	if (!Mesh) return MCPError(FString::Printf(TEXT("SkeletalMesh not found: %s"), *AssetPath));

	Mesh->Modify();
	TArray<FSkeletalMaterial> Materials = Mesh->GetMaterials();

	TArray<TSharedPtr<FJsonValue>> Applied;
	TArray<FString> Errors;

	for (const TSharedPtr<FJsonValue>& SlotVal : *SlotsArr)
	{
		const TSharedPtr<FJsonObject>* SlotObjPtr = nullptr;
		if (!SlotVal.IsValid() || !SlotVal->TryGetObject(SlotObjPtr)) continue;
		const TSharedPtr<FJsonObject>& Slot = *SlotObjPtr;

		FString MaterialPath;
		if (!Slot->TryGetStringField(TEXT("materialPath"), MaterialPath))
		{
			Errors.Add(TEXT("slot entry missing 'materialPath'"));
			continue;
		}

		UMaterialInterface* Material = Cast<UMaterialInterface>(StaticLoadObject(UMaterialInterface::StaticClass(), nullptr, *MaterialPath));
		if (!Material)
		{
			Errors.Add(FString::Printf(TEXT("material not found: %s"), *MaterialPath));
			continue;
		}

		int32 Index = INDEX_NONE;
		double SlotIdxNum = 0;
		if (Slot->TryGetNumberField(TEXT("slotIndex"), SlotIdxNum))
		{
			Index = (int32)SlotIdxNum;
		}
		else
		{
			FString SlotName;
			if (Slot->TryGetStringField(TEXT("slotName"), SlotName))
			{
				const FName Target(*SlotName);
				for (int32 I = 0; I < Materials.Num(); ++I)
				{
					if (Materials[I].MaterialSlotName == Target)
					{
						Index = I; break;
					}
				}
				if (Index == INDEX_NONE)
				{
					Errors.Add(FString::Printf(TEXT("slotName '%s' not found on %s"), *SlotName, *AssetPath));
					continue;
				}
			}
		}

		if (Index < 0 || Index >= Materials.Num())
		{
			Errors.Add(FString::Printf(TEXT("slotIndex %d out of range (mesh has %d slots)"), Index, Materials.Num()));
			continue;
		}

		Materials[Index].MaterialInterface = Material;

		TSharedPtr<FJsonObject> Entry = MakeShared<FJsonObject>();
		Entry->SetNumberField(TEXT("slotIndex"), Index);
		Entry->SetStringField(TEXT("slotName"), Materials[Index].MaterialSlotName.ToString());
		Entry->SetStringField(TEXT("materialPath"), MaterialPath);
		Applied.Add(MakeShared<FJsonValueObject>(Entry));
	}

	Mesh->SetMaterials(Materials);
	Mesh->PostEditChange();
	Mesh->MarkPackageDirty();
	UEditorAssetLibrary::SaveLoadedAsset(Mesh, /*bOnlyIfIsDirty=*/false);

	auto Result = MCPSuccess();
	MCPSetUpdated(Result);
	Result->SetStringField(TEXT("assetPath"), AssetPath);
	Result->SetNumberField(TEXT("slotCount"), Materials.Num());
	Result->SetArrayField(TEXT("applied"), Applied);
	if (Errors.Num() > 0)
	{
		TArray<TSharedPtr<FJsonValue>> ErrArr;
		for (const FString& E : Errors) ErrArr.Add(MakeShared<FJsonValueString>(E));
		Result->SetArrayField(TEXT("errors"), ErrArr);
	}
	return MCPResult(Result);
}

// ─── #155 asset(diagnose_registry) ──────────────────────────────────
// Explains the gap between disk state and the in-memory AssetRegistry.
// Returns on-disk vs registry-including-memory counts so callers can
// recognise pending-kill ghost entries after delete(). reconcile=true
// forces a synchronous rescan (matches the Python workaround).


// ---------------------------------------------------------------------------
// v1.0.0-rc.3 - #193 get_mesh_bounds
// ---------------------------------------------------------------------------
// #431: one-call asset QA - bounds + material slots + skeleton + LOD/vertex
// counts in one shot. Works for both UStaticMesh and USkeletalMesh.
TSharedPtr<FJsonValue> FAssetHandlers::GetMeshInfo(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireString(Params, TEXT("assetPath"), AssetPath)) return Err;

	UStaticMesh* AsStaticMesh = LoadAssetByPath<UStaticMesh>(AssetPath);
	USkeletalMesh* AsSkeletalMesh = AsStaticMesh ? nullptr : LoadAssetByPath<USkeletalMesh>(AssetPath);
	if (!AsStaticMesh && !AsSkeletalMesh)
	{
		return MCPError(FString::Printf(TEXT("Mesh not found at '%s' (tried StaticMesh and SkeletalMesh)"), *AssetPath));
	}

	FBox BoundingBox(ForceInit);
	FString MeshKind;
	int32 LodCount = 0;
	int32 VertexCount = 0;
	FString SkeletonPath;
	TArray<TSharedPtr<FJsonValue>> SlotsJson;

	if (AsStaticMesh)
	{
		MeshKind = TEXT("StaticMesh");
		BoundingBox = AsStaticMesh->GetBoundingBox();
		LodCount = AsStaticMesh->GetNumLODs();
		if (LodCount > 0 && AsStaticMesh->GetRenderData() && AsStaticMesh->GetRenderData()->LODResources.Num() > 0)
		{
			VertexCount = AsStaticMesh->GetRenderData()->LODResources[0].GetNumVertices();
		}
		const TArray<FStaticMaterial>& Mats = AsStaticMesh->GetStaticMaterials();
		for (int32 i = 0; i < Mats.Num(); ++i)
		{
			const FStaticMaterial& M = Mats[i];
			TSharedPtr<FJsonObject> SlotObj = MakeShared<FJsonObject>();
			SlotObj->SetNumberField(TEXT("index"), i);
			SlotObj->SetStringField(TEXT("slotName"), M.MaterialSlotName.ToString());
			SlotObj->SetStringField(TEXT("materialPath"), M.MaterialInterface ? M.MaterialInterface->GetPathName() : FString());
			SlotObj->SetBoolField(TEXT("isDefaultFallback"), M.MaterialInterface == nullptr);
			SlotsJson.Add(MakeShared<FJsonValueObject>(SlotObj));
		}
	}
	else
	{
		MeshKind = TEXT("SkeletalMesh");
		const FBoxSphereBounds Bounds = AsSkeletalMesh->GetBounds();
		BoundingBox = FBox(Bounds.Origin - Bounds.BoxExtent, Bounds.Origin + Bounds.BoxExtent);
		if (USkeleton* Skel = AsSkeletalMesh->GetSkeleton()) SkeletonPath = Skel->GetPathName();
		if (const FSkeletalMeshRenderData* RD = AsSkeletalMesh->GetResourceForRendering())
		{
			LodCount = RD->LODRenderData.Num();
			if (LodCount > 0) VertexCount = RD->LODRenderData[0].GetNumVertices();
		}
		const TArray<FSkeletalMaterial>& Mats = AsSkeletalMesh->GetMaterials();
		for (int32 i = 0; i < Mats.Num(); ++i)
		{
			const FSkeletalMaterial& M = Mats[i];
			TSharedPtr<FJsonObject> SlotObj = MakeShared<FJsonObject>();
			SlotObj->SetNumberField(TEXT("index"), i);
			SlotObj->SetStringField(TEXT("slotName"), M.MaterialSlotName.ToString());
			SlotObj->SetStringField(TEXT("materialPath"), M.MaterialInterface ? M.MaterialInterface->GetPathName() : FString());
			SlotObj->SetBoolField(TEXT("isDefaultFallback"), M.MaterialInterface == nullptr);
			SlotsJson.Add(MakeShared<FJsonValueObject>(SlotObj));
		}
	}

	const FVector Extent = BoundingBox.GetExtent();
	const FVector Origin = BoundingBox.GetCenter();

	auto Result = MCPSuccess();
	Result->SetStringField(TEXT("assetPath"), AssetPath);
	Result->SetStringField(TEXT("meshKind"), MeshKind);
	Result->SetObjectField(TEXT("boundsOrigin"), MCPVec3ToJsonObject(Origin));
	Result->SetObjectField(TEXT("boundsExtent"), MCPVec3ToJsonObject(Extent));
	Result->SetNumberField(TEXT("heightM"), (Extent.Z * 2.0) / 100.0);
	Result->SetNumberField(TEXT("lodCount"), LodCount);
	Result->SetNumberField(TEXT("vertexCount"), VertexCount);
	if (!SkeletonPath.IsEmpty()) Result->SetStringField(TEXT("skeletonPath"), SkeletonPath);
	Result->SetArrayField(TEXT("materialSlots"), SlotsJson);
	Result->SetNumberField(TEXT("materialCount"), SlotsJson.Num());
	return MCPResult(Result);
}

// #593 list_skeleton_bones - bone names + rest-pose transforms straight from a
// SkeletalMesh or Skeleton asset (no live actor required). Complements the
// actor-based animation(list_bones). Returns local and component-space rest
// transforms so callers can place attachments without spawning anything.
TSharedPtr<FJsonValue> FAssetHandlers::ListSkeletonBones(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireStringAlt(Params, TEXT("assetPath"), TEXT("path"), AssetPath)) return Err;
	const bool bIncludeTransforms = OptionalBool(Params, TEXT("includeTransforms"), true);

	FString SourceKind;
	const FReferenceSkeleton* RefPtr = nullptr;
	if (USkeletalMesh* SkelMesh = LoadAssetByPath<USkeletalMesh>(AssetPath))
	{
		RefPtr = &SkelMesh->GetRefSkeleton();
		SourceKind = TEXT("SkeletalMesh");
	}
	else if (USkeleton* Skeleton = LoadAssetByPath<USkeleton>(AssetPath))
	{
		RefPtr = &Skeleton->GetReferenceSkeleton();
		SourceKind = TEXT("Skeleton");
	}
	else
	{
		return MCPError(FString::Printf(TEXT("No SkeletalMesh or Skeleton found at '%s'"), *AssetPath));
	}

	const FReferenceSkeleton& Ref = *RefPtr;
	const int32 NumBones = Ref.GetNum();
	const TArray<FTransform>& RefPose = Ref.GetRefBonePose();

	// Component-space accumulation. Bones are stored parent-before-child, so a
	// single forward pass yields valid parent transforms for every child.
	TArray<FTransform> CompSpace;
	if (bIncludeTransforms)
	{
		CompSpace.SetNum(NumBones);
		for (int32 i = 0; i < NumBones; ++i)
		{
			const int32 ParentIdx = Ref.GetParentIndex(i);
			CompSpace[i] = (ParentIdx != INDEX_NONE && RefPose.IsValidIndex(i))
				? RefPose[i] * CompSpace[ParentIdx]
				: (RefPose.IsValidIndex(i) ? RefPose[i] : FTransform::Identity);
		}
	}

	TArray<TSharedPtr<FJsonValue>> Bones;
	for (int32 i = 0; i < NumBones; ++i)
	{
		TSharedPtr<FJsonObject> B = MakeShared<FJsonObject>();
		B->SetStringField(TEXT("name"), Ref.GetBoneName(i).ToString());
		B->SetNumberField(TEXT("index"), i);
		const int32 ParentIdx = Ref.GetParentIndex(i);
		B->SetNumberField(TEXT("parentIndex"), ParentIdx);
		if (ParentIdx != INDEX_NONE) B->SetStringField(TEXT("parentName"), Ref.GetBoneName(ParentIdx).ToString());

		if (bIncludeTransforms && RefPose.IsValidIndex(i))
		{
			const FTransform& Local = RefPose[i];
			TSharedPtr<FJsonObject> LocalObj = MakeShared<FJsonObject>();
			LocalObj->SetObjectField(TEXT("location"), MCPVec3ToJsonObject(Local.GetLocation()));
			const FRotator LocalRot = Local.Rotator();
			TSharedPtr<FJsonObject> LocalRotObj = MakeShared<FJsonObject>();
			LocalRotObj->SetNumberField(TEXT("pitch"), LocalRot.Pitch);
			LocalRotObj->SetNumberField(TEXT("yaw"), LocalRot.Yaw);
			LocalRotObj->SetNumberField(TEXT("roll"), LocalRot.Roll);
			LocalObj->SetObjectField(TEXT("rotation"), LocalRotObj);
			LocalObj->SetObjectField(TEXT("scale"), MCPVec3ToJsonObject(Local.GetScale3D()));
			B->SetObjectField(TEXT("localTransform"), LocalObj);

			B->SetObjectField(TEXT("componentSpaceLocation"), MCPVec3ToJsonObject(CompSpace[i].GetLocation()));
		}
		Bones.Add(MakeShared<FJsonValueObject>(B));
	}

	auto Result = MCPSuccess();
	Result->SetStringField(TEXT("assetPath"), AssetPath);
	Result->SetStringField(TEXT("sourceKind"), SourceKind);
	Result->SetNumberField(TEXT("boneCount"), NumBones);
	Result->SetArrayField(TEXT("bones"), Bones);
	return MCPResult(Result);
}

TSharedPtr<FJsonValue> FAssetHandlers::GetMeshBounds(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireString(Params, TEXT("assetPath"), AssetPath)) return Err;

	// #351: accept SkeletalMesh too - get_mesh_bounds previously errored
	// on SkeletalMesh assets and callers had to fall back to Python
	// (load_asset + get_bounds). Probe StaticMesh first, then SkeletalMesh.
	FBox BoundingBox(ForceInit);
	FString MeshKind;
	if (UStaticMesh* AsStaticMesh = LoadAssetByPath<UStaticMesh>(AssetPath))
	{
		BoundingBox = AsStaticMesh->GetBoundingBox();
		MeshKind = TEXT("StaticMesh");
	}
	else if (USkeletalMesh* AsSkeletalMesh = LoadAssetByPath<USkeletalMesh>(AssetPath))
	{
		const FBoxSphereBounds Bounds = AsSkeletalMesh->GetBounds();
		BoundingBox = FBox(Bounds.Origin - Bounds.BoxExtent, Bounds.Origin + Bounds.BoxExtent);
		MeshKind = TEXT("SkeletalMesh");
	}
	else
	{
		return MCPError(FString::Printf(
			TEXT("Mesh not found at '%s' (tried StaticMesh and SkeletalMesh)"), *AssetPath));
	}

	FVector Min = BoundingBox.Min;
	FVector Max = BoundingBox.Max;
	FVector Extent = BoundingBox.GetExtent();
	FVector Center = BoundingBox.GetCenter();

	TSharedPtr<FJsonObject> MinObj = MakeShared<FJsonObject>();
	MinObj->SetNumberField(TEXT("x"), Min.X);
	MinObj->SetNumberField(TEXT("y"), Min.Y);
	MinObj->SetNumberField(TEXT("z"), Min.Z);

	TSharedPtr<FJsonObject> MaxObj = MakeShared<FJsonObject>();
	MaxObj->SetNumberField(TEXT("x"), Max.X);
	MaxObj->SetNumberField(TEXT("y"), Max.Y);
	MaxObj->SetNumberField(TEXT("z"), Max.Z);

	TSharedPtr<FJsonObject> ExtentObj = MakeShared<FJsonObject>();
	ExtentObj->SetNumberField(TEXT("x"), Extent.X);
	ExtentObj->SetNumberField(TEXT("y"), Extent.Y);
	ExtentObj->SetNumberField(TEXT("z"), Extent.Z);

	TSharedPtr<FJsonObject> CenterObj = MakeShared<FJsonObject>();
	CenterObj->SetNumberField(TEXT("x"), Center.X);
	CenterObj->SetNumberField(TEXT("y"), Center.Y);
	CenterObj->SetNumberField(TEXT("z"), Center.Z);

	auto Result = MCPSuccess();
	Result->SetStringField(TEXT("assetPath"), AssetPath);
	Result->SetStringField(TEXT("meshKind"), MeshKind);
	Result->SetObjectField(TEXT("min"), MinObj);
	Result->SetObjectField(TEXT("max"), MaxObj);
	Result->SetObjectField(TEXT("boxExtent"), ExtentObj);
	Result->SetObjectField(TEXT("boxCenter"), CenterObj);
	return MCPResult(Result);
}

// ---------------------------------------------------------------------------
// #270: surface AssetImportData->SourceData filenames on imported assets so
// callers can validate legacy imports without dropping to Python. Works for
// any UObject that owns an AssetImportData (StaticMesh, SkeletalMesh, Texture,
// Animation*, etc.) - resolved via reflection on the asset class.
// ---------------------------------------------------------------------------


// ---------------------------------------------------------------------------
// #270: surface AssetImportData->SourceData filenames on imported assets so
// callers can validate legacy imports without dropping to Python. Works for
// any UObject that owns an AssetImportData (StaticMesh, SkeletalMesh, Texture,
// Animation*, etc.) - resolved via reflection on the asset class.
// ---------------------------------------------------------------------------
TSharedPtr<FJsonValue> FAssetHandlers::ReadImportSources(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireStringAlt(Params, TEXT("assetPath"), TEXT("path"), AssetPath)) return Err;

	UObject* Asset = LoadAssetByPath<UObject>(AssetPath);
	if (!Asset)
	{
		return MCPError(FString::Printf(TEXT("Asset not found: %s"), *AssetPath));
	}

	UAssetImportData* ImportData = nullptr;
	if (UStaticMesh* SM = Cast<UStaticMesh>(Asset))
	{
		ImportData = SM->GetAssetImportData();
	}
	else if (USkeletalMesh* SKM = Cast<USkeletalMesh>(Asset))
	{
		ImportData = SKM->GetAssetImportData();
	}
	else
	{
		// Most other importable assets expose an `AssetImportData` UPROPERTY.
		if (FObjectProperty* Prop = CastField<FObjectProperty>(Asset->GetClass()->FindPropertyByName(TEXT("AssetImportData"))))
		{
			ImportData = Cast<UAssetImportData>(Prop->GetObjectPropertyValue_InContainer(Asset));
		}
	}

	auto Result = MCPSuccess();
	Result->SetStringField(TEXT("assetPath"), Asset->GetPathName());
	Result->SetStringField(TEXT("assetClass"), Asset->GetClass()->GetName());

	if (!ImportData)
	{
		Result->SetBoolField(TEXT("hasImportData"), false);
		TArray<TSharedPtr<FJsonValue>> Empty;
		Result->SetArrayField(TEXT("sources"), Empty);
		return MCPResult(Result);
	}

	Result->SetBoolField(TEXT("hasImportData"), true);
	TArray<TSharedPtr<FJsonValue>> Sources;
	for (const FAssetImportInfo::FSourceFile& SF : ImportData->SourceData.SourceFiles)
	{
		TSharedPtr<FJsonObject> Entry = MakeShared<FJsonObject>();
		Entry->SetStringField(TEXT("relativeFilename"), SF.RelativeFilename);
		Entry->SetStringField(TEXT("timestamp"), SF.Timestamp.ToString());
		Entry->SetStringField(TEXT("fileHash"), LexToString(SF.FileHash));
		Entry->SetStringField(TEXT("displayLabelName"), SF.DisplayLabelName);
		// Resolve absolute path: SourceFilenames returns the resolved paths in
		// the same order as SourceData.SourceFiles. The internal Resolve method
		// is protected, so we lift the public ExtractFilenames helper instead.
		Sources.Add(MakeShared<FJsonValueObject>(Entry));
	}
	TArray<FString> AbsoluteFilenames;
	ImportData->ExtractFilenames(AbsoluteFilenames);
	for (int32 i = 0; i < Sources.Num() && i < AbsoluteFilenames.Num(); ++i)
	{
		Sources[i]->AsObject()->SetStringField(TEXT("absolutePath"), AbsoluteFilenames[i]);
	}
	Result->SetArrayField(TEXT("sources"), Sources);
	return MCPResult(Result);
}

// ---------------------------------------------------------------------------
// v1.0.0-rc.3 - #177 get_mesh_collision
// ---------------------------------------------------------------------------


// ---------------------------------------------------------------------------
// v1.0.0-rc.3 - #177 get_mesh_collision
// ---------------------------------------------------------------------------
TSharedPtr<FJsonValue> FAssetHandlers::GetMeshCollision(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireString(Params, TEXT("assetPath"), AssetPath)) return Err;

	REQUIRE_ASSET(UStaticMesh, Mesh, AssetPath);

	UBodySetup* BodySetup = Mesh->GetBodySetup();
	if (!BodySetup)
	{
		return MCPError(FString::Printf(TEXT("No BodySetup found on mesh: %s"), *AssetPath));
	}

	// Collision trace flag as string
	FString TraceFlag;
	switch (BodySetup->CollisionTraceFlag)
	{
	case CTF_UseDefault:             TraceFlag = TEXT("CTF_UseDefault"); break;
	case CTF_UseSimpleAndComplex:    TraceFlag = TEXT("CTF_UseSimpleAndComplex"); break;
	case CTF_UseSimpleAsComplex:     TraceFlag = TEXT("CTF_UseSimpleAsComplex"); break;
	case CTF_UseComplexAsSimple:     TraceFlag = TEXT("CTF_UseComplexAsSimple"); break;
	default:                         TraceFlag = TEXT("Unknown"); break;
	}

	const FKAggregateGeom& AggGeom = BodySetup->AggGeom;

	int32 NumConvex  = AggGeom.ConvexElems.Num();
	int32 NumBox     = AggGeom.BoxElems.Num();
	int32 NumSphere  = AggGeom.SphereElems.Num();
	int32 NumSphyl   = AggGeom.SphylElems.Num();

	bool bHasSimple = (NumConvex + NumBox + NumSphere + NumSphyl) > 0;

	// Complex collision is available when the trace flag allows it
	bool bHasComplex = (BodySetup->CollisionTraceFlag == CTF_UseDefault
		|| BodySetup->CollisionTraceFlag == CTF_UseSimpleAndComplex
		|| BodySetup->CollisionTraceFlag == CTF_UseComplexAsSimple);

	auto Result = MCPSuccess();
	Result->SetStringField(TEXT("assetPath"), AssetPath);
	Result->SetStringField(TEXT("collisionTraceFlag"), TraceFlag);
	Result->SetBoolField(TEXT("hasSimpleCollision"), bHasSimple);
	Result->SetBoolField(TEXT("hasComplexCollision"), bHasComplex);
	Result->SetNumberField(TEXT("numConvexElems"), NumConvex);
	Result->SetNumberField(TEXT("numBoxElems"), NumBox);
	Result->SetNumberField(TEXT("numSphereElems"), NumSphere);
	Result->SetNumberField(TEXT("numSphylElems"), NumSphyl);

	// NavCollision info (#167)
	Result->SetBoolField(TEXT("bCanEverAffectNavigation"), Mesh->bHasNavigationData);
	if (Mesh->GetNavCollision())
	{
		Result->SetBoolField(TEXT("hasNavCollision"), true);
		Result->SetBoolField(TEXT("bIsDynamicObstacle"), Mesh->GetNavCollision()->IsDynamicObstacle());
	}
	else
	{
		Result->SetBoolField(TEXT("hasNavCollision"), false);
	}

	return MCPResult(Result);
}

// ---------------------------------------------------------------------------
// v1.0.0-rc.5 - #167 set_mesh_nav
// ---------------------------------------------------------------------------


// ---------------------------------------------------------------------------
// v1.0.0-rc.5 - #167 set_mesh_nav
// ---------------------------------------------------------------------------
TSharedPtr<FJsonValue> FAssetHandlers::SetMeshNav(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireString(Params, TEXT("assetPath"), AssetPath)) return Err;

	REQUIRE_ASSET(UStaticMesh, Mesh, AssetPath);

	bool bChanged = false;

	bool bHasNavData = false;
	if (Params->TryGetBoolField(TEXT("bHasNavigationData"), bHasNavData))
	{
		Mesh->bHasNavigationData = bHasNavData;
		bChanged = true;
	}

	bool bClearNavCollision = false;
	if (Params->TryGetBoolField(TEXT("clearNavCollision"), bClearNavCollision) && bClearNavCollision)
	{
		Mesh->SetNavCollision(nullptr);
		bChanged = true;
	}

	if (!bChanged)
	{
		return MCPError(TEXT("No changes requested. Provide bHasNavigationData and/or clearNavCollision."));
	}

	Mesh->MarkPackageDirty();

	auto Result = MCPSuccess();
	MCPSetUpdated(Result);
	Result->SetStringField(TEXT("assetPath"), AssetPath);
	Result->SetBoolField(TEXT("bHasNavigationData"), Mesh->bHasNavigationData);
	Result->SetBoolField(TEXT("hasNavCollision"), Mesh->GetNavCollision() != nullptr);
	return MCPResult(Result);
}

// ---------------------------------------------------------------------------
// v1.0.0-rc.3 - #192 move_folder
// ---------------------------------------------------------------------------

// ─── #595 read_cloth_data ───────────────────────────────────────────
// Read Chaos cloth data on a skeletal mesh: per clothing asset, its configs
// (reflected UPROPERTYs), LOD count, and per-LOD point-weight-map summary
// (name, target, vertex count, min/max) including the MaxDistances mask.
TSharedPtr<FJsonValue> FAssetHandlers::ReadClothData(const TSharedPtr<FJsonObject>& Params)
{
	FString MeshPath;
	if (auto Err = RequireStringAlt(Params, TEXT("skeletalMeshPath"), TEXT("assetPath"), MeshPath)) return Err;
	USkeletalMesh* Mesh = LoadAssetByPath<USkeletalMesh>(MeshPath);
	if (!Mesh) return MCPError(FString::Printf(TEXT("SkeletalMesh not found: %s"), *MeshPath));

	TArray<TSharedPtr<FJsonValue>> Assets;
	for (UClothingAssetBase* Base : Mesh->GetMeshClothingAssets())
	{
		UClothingAssetCommon* Cloth = Cast<UClothingAssetCommon>(Base);
		if (!Cloth) continue;

		TSharedPtr<FJsonObject> AObj = MakeShared<FJsonObject>();
		AObj->SetStringField(TEXT("name"), Cloth->GetName());

		// Configs (each a UClothConfigBase subclass) - dump editable UPROPERTYs.
		TSharedPtr<FJsonObject> Configs = MakeShared<FJsonObject>();
		for (const TPair<FName, TObjectPtr<UClothConfigBase>>& CfgPair : Cloth->ClothConfigs)
		{
			UClothConfigBase* Cfg = CfgPair.Value;
			if (!Cfg) continue;
			TSharedPtr<FJsonObject> Props = MakeShared<FJsonObject>();
			for (TFieldIterator<FProperty> It(Cfg->GetClass()); It; ++It)
			{
				FProperty* Prop = *It;
				if (!Prop->HasAnyPropertyFlags(CPF_Edit)) continue;
				FString ValueStr;
				Prop->ExportTextItem_Direct(ValueStr, Prop->ContainerPtrToValuePtr<void>(Cfg), nullptr, Cfg, PPF_None);
				Props->SetStringField(Prop->GetName(), ValueStr);
			}
			Configs->SetObjectField(CfgPair.Key.ToString(), Props);
		}
		AObj->SetObjectField(TEXT("configs"), Configs);

		// LOD data + point weight maps (MaxDistances etc.).
		TArray<TSharedPtr<FJsonValue>> Lods;
		for (int32 LodIdx = 0; LodIdx < Cloth->LodData.Num(); ++LodIdx)
		{
			const FClothLODDataCommon& Lod = Cloth->LodData[LodIdx];
			TSharedPtr<FJsonObject> LObj = MakeShared<FJsonObject>();
			LObj->SetNumberField(TEXT("lod"), LodIdx);
			LObj->SetNumberField(TEXT("numVertices"), Lod.PhysicalMeshData.Vertices.Num());

			TArray<TSharedPtr<FJsonValue>> Masks;
			for (const FPointWeightMap& Map : Lod.PointWeightMaps)
			{
				TSharedPtr<FJsonObject> MObj = MakeShared<FJsonObject>();
				MObj->SetStringField(TEXT("name"), Map.Name.ToString());
				MObj->SetNumberField(TEXT("target"), Map.CurrentTarget);
				MObj->SetNumberField(TEXT("valueCount"), Map.Values.Num());
				float MinV = TNumericLimits<float>::Max(), MaxV = -TNumericLimits<float>::Max();
				for (float V : Map.Values) { MinV = FMath::Min(MinV, V); MaxV = FMath::Max(MaxV, V); }
				if (Map.Values.Num() > 0) { MObj->SetNumberField(TEXT("min"), MinV); MObj->SetNumberField(TEXT("max"), MaxV); }
				Masks.Add(MakeShared<FJsonValueObject>(MObj));
			}
			LObj->SetArrayField(TEXT("pointWeightMaps"), Masks);
			Lods.Add(MakeShared<FJsonValueObject>(LObj));
		}
		AObj->SetArrayField(TEXT("lods"), Lods);
		Assets.Add(MakeShared<FJsonValueObject>(AObj));
	}

	auto Result = MCPSuccess();
	Result->SetStringField(TEXT("skeletalMesh"), Mesh->GetPathName());
	Result->SetNumberField(TEXT("clothingAssetCount"), Assets.Num());
	Result->SetArrayField(TEXT("clothingAssets"), Assets);
	return MCPResult(Result);
}

// ─── #595 set_cloth_config ──────────────────────────────────────────
// Set UPROPERTYs on a clothing asset's config object via reflection.
TSharedPtr<FJsonValue> FAssetHandlers::SetClothConfig(const TSharedPtr<FJsonObject>& Params)
{
	FString MeshPath;
	if (auto Err = RequireStringAlt(Params, TEXT("skeletalMeshPath"), TEXT("assetPath"), MeshPath)) return Err;
	USkeletalMesh* Mesh = LoadAssetByPath<USkeletalMesh>(MeshPath);
	if (!Mesh) return MCPError(FString::Printf(TEXT("SkeletalMesh not found: %s"), *MeshPath));

	const FString ClothName = OptionalString(Params, TEXT("clothingAsset"));
	const FString ConfigType = OptionalString(Params, TEXT("configType"));
	const TSharedPtr<FJsonObject>* PropsObj = nullptr;
	if (!Params->TryGetObjectField(TEXT("properties"), PropsObj) || !PropsObj)
	{
		return MCPError(TEXT("Missing 'properties' object"));
	}

	int32 Applied = 0;
	TArray<TSharedPtr<FJsonValue>> Modified;
	for (UClothingAssetBase* Base : Mesh->GetMeshClothingAssets())
	{
		UClothingAssetCommon* Cloth = Cast<UClothingAssetCommon>(Base);
		if (!Cloth) continue;
		if (!ClothName.IsEmpty() && Cloth->GetName() != ClothName) continue;
		for (const TPair<FName, TObjectPtr<UClothConfigBase>>& CfgPair : Cloth->ClothConfigs)
		{
			UClothConfigBase* Cfg = CfgPair.Value;
			if (!Cfg) continue;
			if (!ConfigType.IsEmpty() && !CfgPair.Key.ToString().Contains(ConfigType) && !Cfg->GetClass()->GetName().Contains(ConfigType)) continue;
			Cfg->Modify();
			for (const auto& Pair : (*PropsObj)->Values)
			{
				FProperty* Prop = Cfg->GetClass()->FindPropertyByName(FName(*Pair.Key));
				if (!Prop) continue;
				FString ValueStr;
				if (Pair.Value->Type == EJson::String) ValueStr = Pair.Value->AsString();
				else if (Pair.Value->Type == EJson::Number) ValueStr = FString::SanitizeFloat(Pair.Value->AsNumber());
				else if (Pair.Value->Type == EJson::Boolean) ValueStr = Pair.Value->AsBool() ? TEXT("true") : TEXT("false");
				else continue;
				Prop->ImportText_Direct(*ValueStr, Prop->ContainerPtrToValuePtr<void>(Cfg), Cfg, PPF_None);
				Modified.Add(MakeShared<FJsonValueString>(FString::Printf(TEXT("%s.%s"), *CfgPair.Key.ToString(), *Pair.Key)));
				++Applied;
			}
			Cfg->PostEditChange();
		}
	}
	if (Applied == 0) return MCPError(TEXT("No matching cloth config / properties applied (check clothingAsset/configType/property names)"));

	SaveAssetPackage(Mesh);
	auto Result = MCPSuccess();
	MCPSetUpdated(Result);
	Result->SetStringField(TEXT("skeletalMesh"), Mesh->GetPathName());
	Result->SetNumberField(TEXT("applied"), Applied);
	Result->SetArrayField(TEXT("modified"), Modified);
	return MCPResult(Result);
}

// ─── Mesh inspection read actions ───────────────────────────────────
// Per-LOD geometry, UV channel analysis, paginated vertex data, quality
// report and two-mesh comparison. All read-only: they never mark a package
// dirty and never save.

namespace MeshUVAnalysis
{
	// Union-find over vertex indices with path compression, used by the island
	// counter below.
	struct FUVUnionFind
	{
		TArray<int32> Parent;
		TArray<int32> Rank;

		void Init(int32 N)
		{
			Parent.SetNum(N);
			Rank.SetNum(N);
			for (int32 i = 0; i < N; i++)
			{
				Parent[i] = i;
				Rank[i] = 0;
			}
		}

		int32 Find(int32 X)
		{
			while (Parent[X] != X)
			{
				Parent[X] = Parent[Parent[X]];
				X = Parent[X];
			}
			return X;
		}

		void Union(int32 A, int32 B)
		{
			A = Find(A);
			B = Find(B);
			if (A == B) return;
			if (Rank[A] < Rank[B]) Swap(A, B);
			Parent[B] = A;
			if (Rank[A] == Rank[B]) Rank[A]++;
		}
	};

	// Count UV islands for one channel from the render data: vertices at the
	// same quantized UV coordinate merge first, then each triangle merges its
	// three corners; the island count is the number of distinct roots among
	// the referenced corners only, so unused buffer entries do not inflate it.
	int32 CountUVIslands(const FStaticMeshLODResources& LOD, int32 UVChannel)
	{
		const int32 NumVerts = LOD.GetNumVertices();
		const int32 NumTris = LOD.GetNumTriangles();
		if (NumTris == 0 || NumVerts == 0) return 0;

		FIndexArrayView Indices = LOD.IndexBuffer.GetArrayView();
		const int32 NumIndices = Indices.Num();
		if (NumIndices < 3) return 0;

		const FStaticMeshVertexBuffer& VertexBuffer = LOD.VertexBuffers.StaticMeshVertexBuffer;
		if (UVChannel >= (int32)VertexBuffer.GetNumTexCoords()) return 0;

		// Quantized UV -> representative vertex. 1/4096 precision keeps
		// floating-point noise from splitting what a UV editor calls one spot.
		TMap<uint64, int32> UVHash;
		UVHash.Reserve(NumVerts);

		FUVUnionFind UF;
		UF.Init(NumVerts);

		for (int32 V = 0; V < NumVerts; V++)
		{
			FVector2f UV = VertexBuffer.GetVertexUV(V, UVChannel);
			int32 QX = FMath::RoundToInt(UV.X * 4096.0f);
			int32 QY = FMath::RoundToInt(UV.Y * 4096.0f);
			uint64 Key = (static_cast<uint64>(static_cast<uint32>(QX)) << 32) | static_cast<uint32>(QY);

			if (int32* Existing = UVHash.Find(Key))
			{
				UF.Union(V, *Existing);
			}
			else
			{
				UVHash.Add(Key, V);
			}
		}

		TSet<int32> ReferencedVerts;
		ReferencedVerts.Reserve(NumVerts);
		for (int32 T = 0; T < NumTris; T++)
		{
			int32 I0 = Indices[T * 3 + 0];
			int32 I1 = Indices[T * 3 + 1];
			int32 I2 = Indices[T * 3 + 2];
			UF.Union(I0, I1);
			UF.Union(I1, I2);
			ReferencedVerts.Add(I0);
			ReferencedVerts.Add(I1);
			ReferencedVerts.Add(I2);
		}

		TSet<int32> Roots;
		Roots.Reserve(256);
		for (int32 V : ReferencedVerts)
		{
			Roots.Add(UF.Find(V));
		}

		return Roots.Num();
	}

	// Estimate UV overlap for one channel by rasterizing triangles onto a
	// 256x256 grid; the result is the share of covered cells that were already
	// covered. Returns -1 when the channel does not exist or the triangle
	// count exceeds MaxTriangles, meaning "skipped".
	float EstimateUVOverlap(const FStaticMeshLODResources& LOD, int32 UVChannel, int32 MaxTriangles = 100000)
	{
		const int32 NumTris = LOD.GetNumTriangles();
		if (NumTris == 0 || NumTris > MaxTriangles) return -1.0f;

		const FStaticMeshVertexBuffer& VertexBuffer = LOD.VertexBuffers.StaticMeshVertexBuffer;
		if (UVChannel >= (int32)VertexBuffer.GetNumTexCoords()) return -1.0f;

		FIndexArrayView Indices = LOD.IndexBuffer.GetArrayView();

		constexpr int32 GridSize = 256;
		TArray<uint8> Grid;
		Grid.SetNumZeroed(GridSize * GridSize);

		int32 TotalHits = 0;
		int32 OverlapHits = 0;

		for (int32 T = 0; T < NumTris; T++)
		{
			FVector2f UV0 = VertexBuffer.GetVertexUV(Indices[T * 3 + 0], UVChannel);
			FVector2f UV1 = VertexBuffer.GetVertexUV(Indices[T * 3 + 1], UVChannel);
			FVector2f UV2 = VertexBuffer.GetVertexUV(Indices[T * 3 + 2], UVChannel);

			float MinX = FMath::Min3(UV0.X, UV1.X, UV2.X) * GridSize;
			float MaxX = FMath::Max3(UV0.X, UV1.X, UV2.X) * GridSize;
			float MinY = FMath::Min3(UV0.Y, UV1.Y, UV2.Y) * GridSize;
			float MaxY = FMath::Max3(UV0.Y, UV1.Y, UV2.Y) * GridSize;

			int32 IMinX = FMath::Clamp(FMath::FloorToInt(MinX), 0, GridSize - 1);
			int32 IMaxX = FMath::Clamp(FMath::CeilToInt(MaxX), 0, GridSize - 1);
			int32 IMinY = FMath::Clamp(FMath::FloorToInt(MinY), 0, GridSize - 1);
			int32 IMaxY = FMath::Clamp(FMath::CeilToInt(MaxY), 0, GridSize - 1);

			FVector2f E0 = UV1 - UV0;
			FVector2f E1 = UV2 - UV0;
			float Denom = E0.X * E1.Y - E0.Y * E1.X;
			if (FMath::Abs(Denom) < 1e-8f) continue;
			float InvDenom = 1.0f / Denom;

			for (int32 PY = IMinY; PY <= IMaxY; PY++)
			{
				for (int32 PX = IMinX; PX <= IMaxX; PX++)
				{
					float SX = (static_cast<float>(PX) + 0.5f) / GridSize;
					float SY = (static_cast<float>(PY) + 0.5f) / GridSize;
					FVector2f P(SX, SY);
					FVector2f V = P - UV0;

					float U = (V.X * E1.Y - V.Y * E1.X) * InvDenom;
					float W = (E0.X * V.Y - E0.Y * V.X) * InvDenom;

					if (U >= 0.0f && W >= 0.0f && (U + W) <= 1.0f)
					{
						int32 Idx = PY * GridSize + PX;
						if (Grid[Idx] > 0)
						{
							OverlapHits++;
						}
						else
						{
							TotalHits++;
						}
						if (Grid[Idx] < 255) Grid[Idx]++;
					}
				}
			}
		}

		if (TotalHits + OverlapHits == 0) return 0.0f;
		return (static_cast<float>(OverlapHits) / static_cast<float>(TotalHits + OverlapHits)) * 100.0f;
	}

	// Count the vertices that carry more than one distinct UV in the channel -
	// the topological definition of a UV seam. Only visible through the mesh
	// description: the render-data vertex buffer is already split per vertex
	// instance, so the grouping behind the seam is gone by then. Returns -1
	// when the description or the channel is unavailable.
	int32 CountUVSeams(const FMeshDescription* MeshDesc, int32 UVChannel)
	{
		if (!MeshDesc || UVChannel < 0) return -1;
		const TAttributesSet<FVertexInstanceID>& InstanceAttributes = MeshDesc->VertexInstanceAttributes();
		if (!InstanceAttributes.HasAttribute(MeshAttribute::VertexInstance::TextureCoordinate)) return -1;
		if (UVChannel >= InstanceAttributes.GetAttributeChannelCount(MeshAttribute::VertexInstance::TextureCoordinate)) return -1;
		const TVertexInstanceAttributesConstRef<FVector2f> UVs =
			InstanceAttributes.GetAttributesRef<FVector2f>(MeshAttribute::VertexInstance::TextureCoordinate);

		int32 SeamVertices = 0;
		for (const FVertexID VertexID : MeshDesc->Vertices().GetElementIDs())
		{
			TSet<uint64> Distinct;
			for (const FVertexInstanceID InstanceID : MeshDesc->GetVertexVertexInstances(VertexID))
			{
				const FVector2f UV = UVs.Get(InstanceID, UVChannel);
				const int32 QX = FMath::RoundToInt(UV.X * 4096.0f);
				const int32 QY = FMath::RoundToInt(UV.Y * 4096.0f);
				Distinct.Add((static_cast<uint64>(static_cast<uint32>(QX)) << 32) | static_cast<uint32>(QY));
			}
			if (Distinct.Num() > 1) ++SeamVertices;
		}
		return SeamVertices;
	}
}

namespace MeshLodOps
{
	// Per-LOD stats from the built render data, in the shape get_mesh_lods
	// reports. The LOD write actions return the same readback so the caller
	// sees the mesh as it exists after the rebuild instead of having to issue
	// a second read. Empty when the mesh has no render data yet.
	TArray<TSharedPtr<FJsonValue>> CollectRenderLodEntries(UStaticMesh* Mesh)
	{
		TArray<TSharedPtr<FJsonValue>> LodsArray;
		const FStaticMeshRenderData* RenderData = Mesh->GetRenderData();
		if (!RenderData)
		{
			return LodsArray;
		}
		LodsArray.Reserve(RenderData->LODResources.Num());
		for (int32 i = 0; i < RenderData->LODResources.Num(); ++i)
		{
			const FStaticMeshLODResources& LOD = RenderData->LODResources[i];
			TSharedPtr<FJsonObject> LodObj = MakeShared<FJsonObject>();
			LodObj->SetNumberField(TEXT("index"), i);
			// FPerPlatformFloat - the authored value lives in .Default.
			LodObj->SetNumberField(TEXT("screenSize"), RenderData->ScreenSize[i].Default);
			LodObj->SetNumberField(TEXT("triangles"), LOD.GetNumTriangles());
			LodObj->SetNumberField(TEXT("vertices"), LOD.GetNumVertices());
			LodObj->SetNumberField(TEXT("sections"), LOD.Sections.Num());
			LodsArray.Add(MakeShared<FJsonValueObject>(LodObj));
		}
		return LodsArray;
	}
}

// Shared plumbing for the geometry write actions (simplify_mesh,
// fill_mesh_holes, mirror_mesh): description <-> dynamic mesh conversion with
// the color gamma transforms disabled, LOD validation, and the vertex color
// summary the write responses re-read after rebuilding.
namespace MeshGeometryOps
{
	// Convert a cached mesh description into a dynamic mesh for a GeometryScript
	// calculator run. bTransformVertexColorsLinearToSRGB defaults to true, and
	// its partner (bTransformVtxColorsSRGBToLinear) defaults on the way back -
	// the round trip is not float-exact, so painted vertex colors would shift
	// values on every pass through the calculator. Both transforms stay off so
	// colors travel raw and byte-exact. Tangents ride along when the
	// description carries a valid tangent stream; the converter falls back to
	// recomputed overlays otherwise.
	void ConvertDescriptionToDynamic(const FMeshDescription* Source, FDynamicMesh3& OutMesh)
	{
		FMeshDescriptionToDynamicMesh Converter;
		Converter.bTransformVertexColorsLinearToSRGB = false;
		Converter.Convert(Source, OutMesh, /*bCopyTangents*/ true);
	}

	// Convert a calculator result back into a description laid out like a
	// static mesh one (the standard attribute set registered first - a bare
	// FMeshDescription has no attribute lists to write into), with the return
	// gamma transform off for the same byte-exactness reason as above.
	void ConvertDynamicToDescription(const FDynamicMesh3& Mesh, FMeshDescription& OutDescription)
	{
		FConversionToMeshDescriptionOptions ConversionOptions;
		ConversionOptions.bTransformVtxColorsSRGBToLinear = false;
		FStaticMeshAttributes(OutDescription).Register();
		FDynamicMeshToMeshDescription Converter(ConversionOptions);
		Converter.Convert(&Mesh, OutDescription, /*bCopyTangents*/ true);
	}

	// Shared LOD validation for the geometry writes: the LOD index must point
	// at an existing source model whose cached description is present. Returns
	// an error value when the request cannot proceed, nullptr when
	// OutDescription was resolved. The source-model count is checked before
	// GetMeshDescription so an out-of-range index never reaches it.
	TSharedPtr<FJsonValue> ResolveLodDescription(UStaticMesh* Mesh, int32 LodIndex, FMeshDescription*& OutDescription)
	{
		if (LodIndex < 0 || LodIndex >= Mesh->GetNumSourceModels())
		{
			return MCPError(FString::Printf(TEXT("Invalid LOD index %d (mesh has %d source models)"), LodIndex, Mesh->GetNumSourceModels()));
		}
		OutDescription = Mesh->GetMeshDescription(LodIndex);
		if (!OutDescription || OutDescription->IsEmpty())
		{
			return MCPError(FString::Printf(TEXT("LOD %d has no cached mesh description to edit"), LodIndex));
		}
		return nullptr;
	}

	// Triangle count of a description (n-gons triangulate to vertices - 2
	// triangles each), read straight from the polygons before anything runs.
	int32 CountDescriptionTriangles(const FMeshDescription* MeshDesc)
	{
		int32 Count = 0;
		for (const FPolygonID PolygonID : MeshDesc->Polygons().GetElementIDs())
		{
			Count += FMath::Max(0, MeshDesc->GetNumPolygonVertices(PolygonID) - 2);
		}
		return Count;
	}

	// Distinct vertex instance colors of a description, at exact float values -
	// the palette a painted mesh ships with.
	TArray<FVector4f> CollectDistinctVertexColors(FMeshDescription* MeshDesc)
	{
		TArray<FVector4f> Distinct;
		FStaticMeshAttributes Attributes(*MeshDesc);
		TVertexInstanceAttributesConstRef<FVector4f> Colors = Attributes.GetVertexInstanceColors();
		if (!Colors.IsValid() || Colors.GetNumElements() == 0)
		{
			return Distinct;
		}
		for (const FVertexInstanceID InstanceID : MeshDesc->VertexInstances().GetElementIDs())
		{
			Distinct.Add(Colors[InstanceID]);
		}

		// Sort then drop neighbours: N log N, where AddUnique would be
		// quadratic on a gradient-painted mesh with a unique color per vertex.
		Distinct.Sort([](const FVector4f& A, const FVector4f& B)
		{
			if (A.X != B.X) return A.X < B.X;
			if (A.Y != B.Y) return A.Y < B.Y;
			if (A.Z != B.Z) return A.Z < B.Z;
			return A.W < B.W;
		});
		int32 Kept = 0;
		for (int32 Index = 0; Index < Distinct.Num(); ++Index)
		{
			if (Kept == 0 || Distinct[Index] != Distinct[Kept - 1])
			{
				Distinct[Kept++] = Distinct[Index];
			}
		}
		Distinct.SetNum(Kept);
		return Distinct;
	}

	// The AttributeAware simplifier treats vertex colors as a continuous
	// channel: collapsing an edge lerps the surviving instance's color between
	// its endpoints' values, drifting off the palette the mesh was painted
	// with. Painted meshes are held to a stricter invariant - every color
	// stays an authored value - so after a reduction each remaining instance
	// snaps back to the nearest original color (squared distance over all four
	// channels). Unpainted meshes have no palette and are left alone, and so
	// are meshes with more than MaxSnapPaletteSize distinct colors: those are
	// gradients rather than masks, where snapping only posterizes and the
	// nearest-color search would cost instances x palette. Returns whether it
	// snapped.
	constexpr int32 MaxSnapPaletteSize = 256;

	bool SnapColorsToPalette(FMeshDescription* MeshDesc, const TArray<FVector4f>& Palette)
	{
		if (Palette.Num() == 0 || Palette.Num() > MaxSnapPaletteSize)
		{
			return false;
		}
		FStaticMeshAttributes Attributes(*MeshDesc);
		TVertexInstanceAttributesRef<FVector4f> Colors = Attributes.GetVertexInstanceColors();
		if (!Colors.IsValid() || Colors.GetNumElements() == 0)
		{
			return false;
		}
		for (const FVertexInstanceID InstanceID : MeshDesc->VertexInstances().GetElementIDs())
		{
			const FVector4f Current = Colors[InstanceID];
			const FVector4f* Best = &Palette[0];
			const FVector4f BestDelta = Current - *Best;
			float BestDistance = BestDelta.X * BestDelta.X + BestDelta.Y * BestDelta.Y + BestDelta.Z * BestDelta.Z + BestDelta.W * BestDelta.W;
			for (int32 Candidate = 1; Candidate < Palette.Num(); ++Candidate)
			{
				const FVector4f Delta = Current - Palette[Candidate];
				const float Distance = Delta.X * Delta.X + Delta.Y * Delta.Y + Delta.Z * Delta.Z + Delta.W * Delta.W;
				if (Distance < BestDistance)
				{
					BestDistance = Distance;
					Best = &Palette[Candidate];
				}
			}
			Colors[InstanceID] = *Best;
		}
		return true;
	}

	// Boundary edges are used by exactly one polygon - an open perimeter.
	// Counted by walking each polygon's contour and tallying vertex pairs;
	// zero boundary edges means the mesh is closed and hole filling would be
	// a no-op.
	int32 CountBoundaryEdges(const FMeshDescription* MeshDesc)
	{
		TMap<uint64, int32> EdgeUseCounts;
		for (const FPolygonID PolygonID : MeshDesc->Polygons().GetElementIDs())
		{
			TArray<FVertexInstanceID> Contour;
			MeshDesc->GetPolygonVertexInstances(PolygonID, Contour);
			const int32 ContourLength = Contour.Num();
			for (int32 i = 0; i < ContourLength; ++i)
			{
				const uint32 A = static_cast<uint32>(MeshDesc->GetVertexInstanceVertex(Contour[i]).GetValue());
				const uint32 B = static_cast<uint32>(MeshDesc->GetVertexInstanceVertex(Contour[(i + 1) % ContourLength]).GetValue());
				const uint64 Key = (static_cast<uint64>(FMath::Min(A, B)) << 32) | FMath::Max(A, B);
				++EdgeUseCounts.FindOrAdd(Key);
			}
		}
		int32 BoundaryEdges = 0;
		for (const TPair<uint64, int32>& Use : EdgeUseCounts)
		{
			if (Use.Value == 1)
			{
				++BoundaryEdges;
			}
		}
		return BoundaryEdges;
	}

	// Per-channel vertex color statistics of one description, read from the
	// description rather than the render-data color buffer: the build
	// quantizes description colors to 8-bit sRGB and skips all-default
	// streams, so only the description carries the exact float values the
	// geometry invariants are defined over. A mesh without vertex colors
	// reports hasVertexColors=false - that is a reported fact, not an error.
	// An all-default (white) stream counts as absent, matching the engine
	// builder's own rule for when to allocate a color buffer at all.
	TSharedPtr<FJsonObject> CollectVertexColorSummary(FMeshDescription* MeshDesc)
	{
		auto Summary = MakeShared<FJsonObject>();

		TArray<FVertexInstanceID> InstanceIDs;
		for (const FVertexInstanceID InstanceID : MeshDesc->VertexInstances().GetElementIDs())
		{
			InstanceIDs.Add(InstanceID);
		}
		FStaticMeshAttributes Attributes(*MeshDesc);
		// The attributes ref of an unregistered attribute is empty (IsValid
		// false), so this covers meshes that never had a color stream as well
		// as empty LODs.
		TVertexInstanceAttributesConstRef<FVector4f> Colors = Attributes.GetVertexInstanceColors();
		const bool bHasColorAttribute = Colors.IsValid() && Colors.GetNumElements() > 0 && InstanceIDs.Num() > 0;
		if (!bHasColorAttribute)
		{
			Summary->SetBoolField(TEXT("hasVertexColors"), false);
			Summary->SetNumberField(TEXT("vertexInstances"), 0);
			return Summary;
		}

		constexpr int32 HistogramBuckets = 16;
		const FVector4f DefaultColor(1.0f, 1.0f, 1.0f, 1.0f);

		struct FChannelStats
		{
			float Min = FLT_MAX;
			float Max = -FLT_MAX;
			double Sum = 0.0;
			int32 Buckets[HistogramBuckets] = {};
		};
		FChannelStats Stats[4];
		bool bAnyNonDefault = false;
		for (const FVertexInstanceID InstanceID : InstanceIDs)
		{
			const FVector4f Color = Colors[InstanceID];
			const float Components[4] = { Color.X, Color.Y, Color.Z, Color.W };
			for (int32 Channel = 0; Channel < 4; ++Channel)
			{
				FChannelStats& Stat = Stats[Channel];
				Stat.Min = FMath::Min(Stat.Min, Components[Channel]);
				Stat.Max = FMath::Max(Stat.Max, Components[Channel]);
				Stat.Sum += Components[Channel];
				// Values outside [0,1] clamp into the edge buckets; min and max
				// stay raw so the caller still sees the real range.
				++Stat.Buckets[FMath::Clamp(FMath::FloorToInt32(Components[Channel] * HistogramBuckets), 0, HistogramBuckets - 1)];
			}
			bAnyNonDefault = bAnyNonDefault || Color != DefaultColor;
		}

		if (!bAnyNonDefault)
		{
			Summary->SetBoolField(TEXT("hasVertexColors"), false);
			Summary->SetNumberField(TEXT("vertexInstances"), 0);
			return Summary;
		}

		const TCHAR* ChannelNames[4] = { TEXT("r"), TEXT("g"), TEXT("b"), TEXT("a") };
		auto Channels = MakeShared<FJsonObject>();
		for (int32 Channel = 0; Channel < 4; ++Channel)
		{
			const FChannelStats& Stat = Stats[Channel];
			auto ChannelObj = MakeShared<FJsonObject>();
			ChannelObj->SetNumberField(TEXT("min"), Stat.Min);
			ChannelObj->SetNumberField(TEXT("max"), Stat.Max);
			ChannelObj->SetNumberField(TEXT("mean"), Stat.Sum / InstanceIDs.Num());
			TArray<TSharedPtr<FJsonValue>> Histogram;
			Histogram.Reserve(HistogramBuckets);
			for (int32 Bucket = 0; Bucket < HistogramBuckets; ++Bucket)
			{
				Histogram.Add(MakeShared<FJsonValueNumber>(static_cast<double>(Stat.Buckets[Bucket])));
			}
			ChannelObj->SetArrayField(TEXT("histogram"), Histogram);
			Channels->SetObjectField(ChannelNames[Channel], ChannelObj);
		}

		Summary->SetBoolField(TEXT("hasVertexColors"), true);
		Summary->SetNumberField(TEXT("vertexInstances"), InstanceIDs.Num());
		Summary->SetObjectField(TEXT("channels"), Channels);
		return Summary;
	}
}

// Per-LOD triangle/vertex/section counts plus the LOD switching screen size,
// so a caller can plan LOD work without opening the mesh editor.
TSharedPtr<FJsonValue> FAssetHandlers::GetMeshLods(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireString(Params, TEXT("assetPath"), AssetPath)) return Err;
	REQUIRE_ASSET(UStaticMesh, Mesh, AssetPath);

	FStaticMeshRenderData* RenderData = Mesh->GetRenderData();
	if (!RenderData || RenderData->LODResources.Num() == 0)
	{
		return MCPError(TEXT("Mesh has no render data (empty or corrupt)"));
	}

	auto Result = MCPSuccess();
	Result->SetStringField(TEXT("assetPath"), AssetPath);
	Result->SetNumberField(TEXT("lodCount"), RenderData->LODResources.Num());
	Result->SetArrayField(TEXT("lods"), MeshLodOps::CollectRenderLodEntries(Mesh));
	return MCPResult(Result);
}

// Per-channel UV bounds, island count, seam count and an overlap estimate.
// The overlap rasterization is skipped (overlapSkipped=true) for meshes too
// large to pay for it.
TSharedPtr<FJsonValue> FAssetHandlers::GetMeshUvs(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireString(Params, TEXT("assetPath"), AssetPath)) return Err;
	const int32 LodIndex = OptionalInt(Params, TEXT("lod"), 0);
	REQUIRE_ASSET(UStaticMesh, Mesh, AssetPath);

	FStaticMeshRenderData* RenderData = Mesh->GetRenderData();
	if (!RenderData || LodIndex < 0 || LodIndex >= RenderData->LODResources.Num())
	{
		return MCPError(FString::Printf(TEXT("Invalid LOD index %d (mesh has %d LODs)"), LodIndex, Mesh->GetNumLODs()));
	}

	const FStaticMeshLODResources& LOD = RenderData->LODResources[LodIndex];
	const FStaticMeshVertexBuffer& VertexBuffer = LOD.VertexBuffers.StaticMeshVertexBuffer;
	const int32 NumTexCoords = VertexBuffer.GetNumTexCoords();
	const int32 NumVerts = LOD.GetNumVertices();
	const int32 NumTris = LOD.GetNumTriangles();

	if (NumTris > 500000)
	{
		UE_LOG(LogMCPBridge, Warning, TEXT("get_mesh_uvs on '%s' LOD %d with %d triangles - UV analysis may be slow"),
			*AssetPath, LodIndex, NumTris);
	}

	// Seam counting needs the mesh description (see CountUVSeams). When the
	// source description is not around, the seams field is left out rather
	// than guessed.
	FMeshDescription* MeshDesc = Mesh->GetMeshDescription(LodIndex);

	TArray<TSharedPtr<FJsonValue>> ChannelsArray;
	for (int32 Ch = 0; Ch < NumTexCoords; ++Ch)
	{
		TSharedPtr<FJsonObject> ChObj = MakeShared<FJsonObject>();
		ChObj->SetNumberField(TEXT("index"), Ch);

		FVector2f UVMin(FLT_MAX, FLT_MAX);
		FVector2f UVMax(-FLT_MAX, -FLT_MAX);
		for (int32 V = 0; V < NumVerts; V++)
		{
			FVector2f UV = VertexBuffer.GetVertexUV(V, Ch);
			UVMin.X = FMath::Min(UVMin.X, UV.X);
			UVMin.Y = FMath::Min(UVMin.Y, UV.Y);
			UVMax.X = FMath::Max(UVMax.X, UV.X);
			UVMax.Y = FMath::Max(UVMax.Y, UV.Y);
		}

		TSharedPtr<FJsonObject> BoundsObj = MakeShared<FJsonObject>();
		TArray<TSharedPtr<FJsonValue>> MinArr;
		MinArr.Add(MakeShared<FJsonValueNumber>(UVMin.X));
		MinArr.Add(MakeShared<FJsonValueNumber>(UVMin.Y));
		BoundsObj->SetArrayField(TEXT("min"), MinArr);
		TArray<TSharedPtr<FJsonValue>> MaxArr;
		MaxArr.Add(MakeShared<FJsonValueNumber>(UVMax.X));
		MaxArr.Add(MakeShared<FJsonValueNumber>(UVMax.Y));
		BoundsObj->SetArrayField(TEXT("max"), MaxArr);
		ChObj->SetObjectField(TEXT("bounds"), BoundsObj);

		ChObj->SetNumberField(TEXT("islands"), MeshUVAnalysis::CountUVIslands(LOD, Ch));
		const int32 Seams = MeshUVAnalysis::CountUVSeams(MeshDesc, Ch);
		if (Seams >= 0)
		{
			ChObj->SetNumberField(TEXT("seams"), Seams);
		}

		const float Overlap = MeshUVAnalysis::EstimateUVOverlap(LOD, Ch);
		if (Overlap < 0.0f)
		{
			ChObj->SetBoolField(TEXT("overlapSkipped"), true);
		}
		else
		{
			ChObj->SetNumberField(TEXT("overlapPct"), FMath::RoundToFloat(Overlap * 10.0f) / 10.0f);
		}

		ChannelsArray.Add(MakeShared<FJsonValueObject>(ChObj));
	}

	auto Result = MCPSuccess();
	Result->SetStringField(TEXT("assetPath"), AssetPath);
	Result->SetNumberField(TEXT("lod"), LodIndex);
	Result->SetNumberField(TEXT("uvChannels"), NumTexCoords);
	Result->SetArrayField(TEXT("channels"), ChannelsArray);
	return MCPResult(Result);
}

// Raw vertex positions and normals for one LOD, paginated. maxResults is
// clamped to 1..5000 so one call cannot flood the socket; hasMore tells the
// caller whether the tail of the LOD is still unread.
TSharedPtr<FJsonValue> FAssetHandlers::GetVertexData(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireString(Params, TEXT("assetPath"), AssetPath)) return Err;
	const int32 LodIndex = OptionalInt(Params, TEXT("lod"), 0);
	const int32 Offset = FMath::Max(0, OptionalInt(Params, TEXT("offset"), 0));
	const int32 MaxResults = FMath::Clamp(OptionalInt(Params, TEXT("maxResults"), 200), 1, 5000);
	REQUIRE_ASSET(UStaticMesh, Mesh, AssetPath);

	FStaticMeshRenderData* RenderData = Mesh->GetRenderData();
	if (!RenderData || LodIndex < 0 || LodIndex >= RenderData->LODResources.Num())
	{
		return MCPError(FString::Printf(TEXT("Invalid LOD index %d (mesh has %d LODs)"), LodIndex, Mesh->GetNumLODs()));
	}

	const FStaticMeshLODResources& LOD = RenderData->LODResources[LodIndex];
	const int32 TotalVerts = LOD.GetNumVertices();

	const int32 ClampedOffset = FMath::Clamp(Offset, 0, TotalVerts);
	const int32 End = FMath::Min(ClampedOffset + MaxResults, TotalVerts);
	const int32 Count = End - ClampedOffset;

	const FPositionVertexBuffer& PosBuffer = LOD.VertexBuffers.PositionVertexBuffer;
	const FStaticMeshVertexBuffer& VertBuffer = LOD.VertexBuffers.StaticMeshVertexBuffer;

	TArray<TSharedPtr<FJsonValue>> VertArray;
	VertArray.Reserve(Count);
	for (int32 V = ClampedOffset; V < End; V++)
	{
		TSharedPtr<FJsonObject> VObj = MakeShared<FJsonObject>();

		const FVector3f Pos = PosBuffer.VertexPosition(V);
		TArray<TSharedPtr<FJsonValue>> PosArr;
		PosArr.Add(MakeShared<FJsonValueNumber>(Pos.X));
		PosArr.Add(MakeShared<FJsonValueNumber>(Pos.Y));
		PosArr.Add(MakeShared<FJsonValueNumber>(Pos.Z));
		VObj->SetArrayField(TEXT("position"), PosArr);

		// The tangent-space Z axis is the normal the renderer uses.
		const FVector4f Normal = VertBuffer.VertexTangentZ(V);
		TArray<TSharedPtr<FJsonValue>> NormalArr;
		NormalArr.Add(MakeShared<FJsonValueNumber>(Normal.X));
		NormalArr.Add(MakeShared<FJsonValueNumber>(Normal.Y));
		NormalArr.Add(MakeShared<FJsonValueNumber>(Normal.Z));
		VObj->SetArrayField(TEXT("normal"), NormalArr);

		VertArray.Add(MakeShared<FJsonValueObject>(VObj));
	}

	auto Result = MCPSuccess();
	Result->SetStringField(TEXT("assetPath"), AssetPath);
	Result->SetNumberField(TEXT("lod"), LodIndex);
	Result->SetNumberField(TEXT("totalVertices"), TotalVerts);
	Result->SetNumberField(TEXT("offset"), ClampedOffset);
	Result->SetNumberField(TEXT("count"), Count);
	Result->SetBoolField(TEXT("hasMore"), End < TotalVerts);
	Result->SetArrayField(TEXT("vertices"), VertArray);
	return MCPResult(Result);
}

// Quality report for one LOD: degenerate triangles, duplicated vertices,
// non-manifold edges, loose vertices, open borders, UV overlap, material
// count and vertex-color presence, rolled into an issues[] list and a 0-100
// score. Topology reads the mesh description and is skipped (-1) when it is
// unavailable or the LOD is too large for it.
TSharedPtr<FJsonValue> FAssetHandlers::AnalyzeMeshQuality(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireString(Params, TEXT("assetPath"), AssetPath)) return Err;
	const int32 LodIndex = OptionalInt(Params, TEXT("lod"), 0);
	REQUIRE_ASSET(UStaticMesh, Mesh, AssetPath);

	FStaticMeshRenderData* RenderData = Mesh->GetRenderData();
	if (!RenderData || LodIndex < 0 || LodIndex >= RenderData->LODResources.Num())
	{
		return MCPError(FString::Printf(TEXT("Invalid LOD index %d (mesh has %d LODs)"), LodIndex, Mesh->GetNumLODs()));
	}

	const FStaticMeshLODResources& LOD = RenderData->LODResources[LodIndex];
	const int32 NumTris = LOD.GetNumTriangles();
	const int32 NumVerts = LOD.GetNumVertices();

	if (NumTris > 1000000)
	{
		UE_LOG(LogMCPBridge, Warning, TEXT("analyze_mesh_quality on '%s' LOD %d with %d triangles - analysis may be slow"),
			*AssetPath, LodIndex, NumTris);
	}

	auto Result = MCPSuccess();
	Result->SetStringField(TEXT("assetPath"), AssetPath);
	Result->SetNumberField(TEXT("lod"), LodIndex);

	auto Metrics = MakeShared<FJsonObject>();
	TArray<TSharedPtr<FJsonValue>> Issues;
	int32 OverallScore = 100;

	Metrics->SetNumberField(TEXT("triangles"), NumTris);
	Metrics->SetNumberField(TEXT("vertices"), NumVerts);

	// Degenerate triangles: cross-product area against an epsilon.
	int32 DegenerateTris = 0;
	{
		FIndexArrayView Indices = LOD.IndexBuffer.GetArrayView();
		const FPositionVertexBuffer& PosBuffer = LOD.VertexBuffers.PositionVertexBuffer;

		for (int32 T = 0; T < NumTris; T++)
		{
			uint32 I0 = Indices[T * 3 + 0];
			uint32 I1 = Indices[T * 3 + 1];
			uint32 I2 = Indices[T * 3 + 2];

			FVector3f P0 = PosBuffer.VertexPosition(I0);
			FVector3f P1 = PosBuffer.VertexPosition(I1);
			FVector3f P2 = PosBuffer.VertexPosition(I2);

			FVector3f Cross = FVector3f::CrossProduct(P1 - P0, P2 - P0);
			float Area = Cross.Size() * 0.5f;
			if (Area < 1e-6f)
			{
				DegenerateTris++;
			}
		}
	}
	Metrics->SetNumberField(TEXT("degenerateTriangles"), DegenerateTris);
	if (DegenerateTris > 0)
	{
		auto Issue = MakeShared<FJsonObject>();
		Issue->SetStringField(TEXT("type"), TEXT("degenerate_triangles"));
		Issue->SetStringField(TEXT("severity"), DegenerateTris > 10 ? TEXT("warning") : TEXT("info"));
		Issue->SetStringField(TEXT("message"), FString::Printf(TEXT("%d degenerate triangles detected (area < epsilon)"), DegenerateTris));
		Issues.Add(MakeShared<FJsonValueObject>(Issue));
		OverallScore -= FMath::Min(DegenerateTris, 20);
	}

	// Duplicated vertices: positions quantized to 0.01 cm collide in a hash.
	int32 DuplicateVerts = 0;
	{
		const FPositionVertexBuffer& PosBuffer = LOD.VertexBuffers.PositionVertexBuffer;
		TMap<uint64, int32> SpatialHash;
		SpatialHash.Reserve(NumVerts);

		for (int32 V = 0; V < NumVerts; V++)
		{
			FVector3f Pos = PosBuffer.VertexPosition(V);
			int32 QX = FMath::RoundToInt(Pos.X * 100.0f);
			int32 QY = FMath::RoundToInt(Pos.Y * 100.0f);
			int32 QZ = FMath::RoundToInt(Pos.Z * 100.0f);
			uint64 Key = HashCombine(GetTypeHash(QX), HashCombine(GetTypeHash(QY), GetTypeHash(QZ)));

			if (SpatialHash.Contains(Key))
			{
				DuplicateVerts++;
			}
			else
			{
				SpatialHash.Add(Key, V);
			}
		}
	}
	Metrics->SetNumberField(TEXT("duplicateVertices"), DuplicateVerts);
	if (DuplicateVerts > NumVerts / 10)
	{
		auto Issue = MakeShared<FJsonObject>();
		Issue->SetStringField(TEXT("type"), TEXT("excessive_duplicate_vertices"));
		Issue->SetStringField(TEXT("severity"), TEXT("info"));
		Issue->SetStringField(TEXT("message"), FString::Printf(TEXT("%d duplicate vertices (%.1f%% of total)"),
			DuplicateVerts, (float)DuplicateVerts / FMath::Max(NumVerts, 1) * 100.0f));
		Issues.Add(MakeShared<FJsonValueObject>(Issue));
		OverallScore -= 5;
	}

	int32 NumLODs = Mesh->GetNumLODs();
	Metrics->SetNumberField(TEXT("lodCount"), NumLODs);
	if (NumLODs < 2 && NumTris > 5000)
	{
		auto Issue = MakeShared<FJsonObject>();
		Issue->SetStringField(TEXT("type"), TEXT("missing_lods"));
		Issue->SetStringField(TEXT("severity"), TEXT("warning"));
		Issue->SetStringField(TEXT("message"), FString::Printf(TEXT("Mesh has %d triangles but only 1 LOD"), NumTris));
		Issues.Add(MakeShared<FJsonValueObject>(Issue));
		OverallScore -= 15;
	}

	const float Overlap = MeshUVAnalysis::EstimateUVOverlap(LOD, 0);
	if (Overlap >= 0.0f)
	{
		Metrics->SetNumberField(TEXT("uv0OverlapPct"), FMath::RoundToFloat(Overlap * 10.0f) / 10.0f);
		if (Overlap > 5.0f)
		{
			auto Issue = MakeShared<FJsonObject>();
			Issue->SetStringField(TEXT("type"), TEXT("uv_overlap"));
			Issue->SetStringField(TEXT("severity"), Overlap > 20.0f ? TEXT("warning") : TEXT("info"));
			Issue->SetStringField(TEXT("message"), FString::Printf(TEXT("UV channel 0 has %.1f%% overlap"), Overlap));
			Issues.Add(MakeShared<FJsonValueObject>(Issue));
			OverallScore -= FMath::Min(static_cast<int32>(Overlap / 2.0f), 15);
		}
	}

	const int32 MatCount = Mesh->GetStaticMaterials().Num();
	Metrics->SetNumberField(TEXT("materialCount"), MatCount);
	if (MatCount > 4)
	{
		auto Issue = MakeShared<FJsonObject>();
		Issue->SetStringField(TEXT("type"), TEXT("high_material_count"));
		Issue->SetStringField(TEXT("severity"), TEXT("info"));
		Issue->SetStringField(TEXT("message"), FString::Printf(TEXT("Mesh uses %d materials - consider merging for fewer draw calls"), MatCount));
		Issues.Add(MakeShared<FJsonValueObject>(Issue));
		OverallScore -= (MatCount - 4) * 2;
	}

	// Topology via the mesh description: non-manifold edges (>2 triangles),
	// open border edges (1 triangle) and orphaned vertices. The fields carry
	// -1 when the description is missing or the LOD is beyond the cap, so a
	// caller can tell "checked and clean" from "not checked".
	int32 NonManifoldEdges = 0;
	int32 LooseVertices = 0;
	int32 OpenBorderEdges = 0;
	bool bTopologySkipped = false;

	static constexpr int32 TopologyTriangleLimit = 500000;
	if (NumTris > TopologyTriangleLimit)
	{
		bTopologySkipped = true;
		NonManifoldEdges = -1;
		LooseVertices = -1;
		OpenBorderEdges = -1;
	}
	else
	{
		FMeshDescription* MeshDesc = Mesh->GetMeshDescription(LodIndex);
		if (MeshDesc)
		{
			// Connectivity queries need the indexers built; they are cached,
			// so the first caller pays for them once.
			MeshDesc->BuildIndexers();

			for (const FEdgeID EdgeID : MeshDesc->Edges().GetElementIDs())
			{
				const int32 NumConnectedTris = MeshDesc->GetNumEdgeConnectedTriangles(EdgeID);
				if (NumConnectedTris > 2)
				{
					NonManifoldEdges++;
				}
				else if (NumConnectedTris == 1)
				{
					OpenBorderEdges++;
				}
			}

			for (const FVertexID VertexID : MeshDesc->Vertices().GetElementIDs())
			{
				if (MeshDesc->IsVertexOrphaned(VertexID))
				{
					LooseVertices++;
				}
			}
		}
		else
		{
			bTopologySkipped = true;
			NonManifoldEdges = -1;
			LooseVertices = -1;
			OpenBorderEdges = -1;
		}
	}

	Metrics->SetNumberField(TEXT("nonManifoldEdges"), NonManifoldEdges);
	Metrics->SetNumberField(TEXT("looseVertices"), LooseVertices);
	Metrics->SetNumberField(TEXT("openBorderEdges"), OpenBorderEdges);

	if (!bTopologySkipped)
	{
		if (NonManifoldEdges > 0)
		{
			auto Issue = MakeShared<FJsonObject>();
			Issue->SetStringField(TEXT("type"), TEXT("non_manifold_edges"));
			Issue->SetStringField(TEXT("severity"), TEXT("warning"));
			Issue->SetStringField(TEXT("message"), FString::Printf(TEXT("%d non-manifold edges detected (>2 connected triangles)"), NonManifoldEdges));
			Issues.Add(MakeShared<FJsonValueObject>(Issue));
			OverallScore -= FMath::Min(NonManifoldEdges * 3, 20);
		}

		if (LooseVertices > 0)
		{
			auto Issue = MakeShared<FJsonObject>();
			Issue->SetStringField(TEXT("type"), TEXT("loose_vertices"));
			Issue->SetStringField(TEXT("severity"), LooseVertices > 50 ? TEXT("warning") : TEXT("info"));
			Issue->SetStringField(TEXT("message"), FString::Printf(TEXT("%d loose vertices (not connected to any polygon)"), LooseVertices));
			Issues.Add(MakeShared<FJsonValueObject>(Issue));
			OverallScore -= FMath::Min(LooseVertices, 10);
		}

		if (OpenBorderEdges > 0)
		{
			auto Issue = MakeShared<FJsonObject>();
			Issue->SetStringField(TEXT("type"), TEXT("open_border_edges"));
			Issue->SetStringField(TEXT("severity"), TEXT("info"));
			Issue->SetStringField(TEXT("message"), FString::Printf(TEXT("%d open border edges (mesh has holes)"), OpenBorderEdges));
			Issues.Add(MakeShared<FJsonValueObject>(Issue));
			OverallScore -= FMath::Min(OpenBorderEdges / 2, 10);
		}
	}

	// A mesh without a color stream is a fact worth reporting, not an error.
	Metrics->SetBoolField(TEXT("hasVertexColors"), LOD.bHasColorVertexData != 0);

	Result->SetObjectField(TEXT("metrics"), Metrics);
	Result->SetArrayField(TEXT("issues"), Issues);
	Result->SetNumberField(TEXT("overallScore"), FMath::Max(OverallScore, 0));

	return MCPResult(Result);
}

// Scalar comparison of two mesh assets (StaticMesh or SkeletalMesh): per
// metric, both values, the difference and its percentage. equal is true when
// every comparable metric matched, so a caller gets one boolean to branch on
// plus the deltas to explain it. compareAttributes=true adds the byte-exact
// LOD0 attribute comparison (vertex colors, UVs) on top; that part reads the
// mesh descriptions, so it applies to static meshes only, and it feeds the
// same equal flag.
TSharedPtr<FJsonValue> FAssetHandlers::CompareMeshes(const TSharedPtr<FJsonObject>& Params)
{
	FString PathA;
	if (auto Err = RequireString(Params, TEXT("assetPathA"), PathA)) return Err;
	FString PathB;
	if (auto Err = RequireString(Params, TEXT("assetPathB"), PathB)) return Err;

	auto LoadAnyMesh = [](const FString& AssetPath, FString& OutError) -> UObject*
	{
		UObject* Obj = LoadAssetByPath<UStaticMesh>(AssetPath);
		if (!Obj)
		{
			Obj = LoadAssetByPath<USkeletalMesh>(AssetPath);
		}
		if (!Obj)
		{
			OutError = FString::Printf(TEXT("Mesh not found at '%s' (tried StaticMesh and SkeletalMesh)"), *AssetPath);
		}
		return Obj;
	};

	FString ErrorA;
	UObject* ObjA = LoadAnyMesh(PathA, ErrorA);
	if (!ObjA) return MCPError(ErrorA);
	FString ErrorB;
	UObject* ObjB = LoadAnyMesh(PathB, ErrorB);
	if (!ObjB) return MCPError(ErrorB);

	auto ExtractMetrics = [](UObject* Obj) -> TSharedPtr<FJsonObject>
	{
		auto M = MakeShared<FJsonObject>();
		if (UStaticMesh* SM = Cast<UStaticMesh>(Obj))
		{
			FStaticMeshRenderData* RD = SM->GetRenderData();
			if (RD && RD->LODResources.Num() > 0)
			{
				M->SetNumberField(TEXT("triangles"), RD->LODResources[0].GetNumTriangles());
				M->SetNumberField(TEXT("vertices"), RD->LODResources[0].GetNumVertices());
			}
			FBoxSphereBounds Bounds = SM->GetBounds();
			FVector Extent = Bounds.BoxExtent * 2.0;
			M->SetNumberField(TEXT("boundsVolume"), Extent.X * Extent.Y * Extent.Z);
			M->SetNumberField(TEXT("materialCount"), SM->GetStaticMaterials().Num());
			M->SetNumberField(TEXT("lodCount"), SM->GetNumLODs());
		}
		else if (USkeletalMesh* SK = Cast<USkeletalMesh>(Obj))
		{
			FSkeletalMeshRenderData* RD = SK->GetResourceForRendering();
			if (RD && RD->LODRenderData.Num() > 0)
			{
				M->SetNumberField(TEXT("triangles"), RD->LODRenderData[0].GetTotalFaces());
				M->SetNumberField(TEXT("vertices"), RD->LODRenderData[0].GetNumVertices());
			}
			FBoxSphereBounds Bounds = SK->GetBounds();
			FVector Extent = Bounds.BoxExtent * 2.0;
			M->SetNumberField(TEXT("boundsVolume"), Extent.X * Extent.Y * Extent.Z);
			M->SetNumberField(TEXT("materialCount"), SK->GetMaterials().Num());
			M->SetNumberField(TEXT("lodCount"), SK->GetLODNum());
		}
		return M;
	};

	const TSharedPtr<FJsonObject> MetricsA = ExtractMetrics(ObjA);
	const TSharedPtr<FJsonObject> MetricsB = ExtractMetrics(ObjB);

	auto Result = MCPSuccess();
	Result->SetStringField(TEXT("meshA"), PathA);
	Result->SetStringField(TEXT("meshB"), PathB);

	auto Delta = MakeShared<FJsonObject>();
	int32 ComparableMetrics = 0;
	int32 DifferentMetrics = 0;

	auto BuildDelta = [&](const TCHAR* FieldName)
	{
		if (!MetricsA->HasField(FieldName) || !MetricsB->HasField(FieldName))
		{
			return;
		}
		const double ValA = MetricsA->GetNumberField(FieldName);
		const double ValB = MetricsB->GetNumberField(FieldName);
		auto D = MakeShared<FJsonObject>();
		D->SetNumberField(TEXT("a"), ValA);
		D->SetNumberField(TEXT("b"), ValB);
		D->SetNumberField(TEXT("delta"), ValB - ValA);
		if (FMath::Abs(ValA) > 0.001)
		{
			D->SetNumberField(TEXT("deltaPct"), ((ValB - ValA) / ValA) * 100.0);
		}
		Delta->SetObjectField(FieldName, D);
		++ComparableMetrics;
		if (ValB != ValA) ++DifferentMetrics;
	};

	BuildDelta(TEXT("triangles"));
	BuildDelta(TEXT("vertices"));
	BuildDelta(TEXT("boundsVolume"));
	BuildDelta(TEXT("materialCount"));
	BuildDelta(TEXT("lodCount"));

	// Attribute-level comparison (vertex colors, UVs): the byte-exact LOD0
	// invariant check used around geometry and LOD operations. The mesh
	// description is the only place those values survive unchanged - the
	// build quantizes them for the render streams - so the comparison runs
	// there rather than on render data.
	const bool bCompareAttributes = OptionalBool(Params, TEXT("compareAttributes"), false);
	FMeshAttributeDiff AttributeDiff;
	if (bCompareAttributes)
	{
		UStaticMesh* StaticA = Cast<UStaticMesh>(ObjA);
		UStaticMesh* StaticB = Cast<UStaticMesh>(ObjB);
		if (!StaticA || !StaticB)
		{
			return MCPError(TEXT("compareAttributes=true requires two StaticMesh assets (attribute comparison is not implemented for SkeletalMesh)"));
		}
		FMeshDescription* DescriptionA = StaticA->GetMeshDescription(0);
		FMeshDescription* DescriptionB = StaticB->GetMeshDescription(0);
		if (!DescriptionA || !DescriptionB)
		{
			return MCPError(TEXT("compareAttributes=true requires a LOD0 mesh description on both meshes"));
		}
		CompareMeshDescriptionAttributes(*DescriptionA, *DescriptionB, AttributeDiff);

		auto AttributesResult = MakeShared<FJsonObject>();
		AttributesResult->SetBoolField(TEXT("topologyMismatch"), AttributeDiff.bTopologyMismatch);
		AttributesResult->SetNumberField(TEXT("vertexInstancesCompared"), AttributeDiff.VertexInstancesCompared);

		auto VertexColorsObj = MakeShared<FJsonObject>();
		VertexColorsObj->SetBoolField(TEXT("equal"), AttributeDiff.bVertexColorsEqual);
		VertexColorsObj->SetBoolField(TEXT("comparable"), AttributeDiff.bVertexColorsComparable);
		VertexColorsObj->SetNumberField(TEXT("compared"), AttributeDiff.VertexInstancesCompared);
		VertexColorsObj->SetNumberField(TEXT("differences"), AttributeDiff.VertexColorDifferences);
		VertexColorsObj->SetNumberField(TEXT("maxDiff"), AttributeDiff.VertexColorMaxDiff);
		AttributesResult->SetObjectField(TEXT("vertexColors"), VertexColorsObj);

		auto UvsObj = MakeShared<FJsonObject>();
		UvsObj->SetBoolField(TEXT("equal"), AttributeDiff.bUvsEqual);
		UvsObj->SetBoolField(TEXT("comparable"), AttributeDiff.bUvsComparable);
		UvsObj->SetNumberField(TEXT("channelsA"), AttributeDiff.UvChannelsA);
		UvsObj->SetNumberField(TEXT("channelsB"), AttributeDiff.UvChannelsB);
		UvsObj->SetNumberField(TEXT("channelsCompared"), AttributeDiff.UvChannelsCompared);
		UvsObj->SetNumberField(TEXT("channelsWithDifferences"), AttributeDiff.UvChannelsWithDifferences);
		UvsObj->SetNumberField(TEXT("elementDifferences"), AttributeDiff.UvElementDifferences);
		UvsObj->SetNumberField(TEXT("maxDiff"), AttributeDiff.UvMaxDiff);
		AttributesResult->SetObjectField(TEXT("uvs"), UvsObj);

		Result->SetObjectField(TEXT("attributes"), AttributesResult);
		Result->SetBoolField(TEXT("vertexColorsEqual"), AttributeDiff.bVertexColorsEqual);
		Result->SetBoolField(TEXT("uvsEqual"), AttributeDiff.bUvsEqual);
	}

	bool bEqual = ComparableMetrics > 0 && DifferentMetrics == 0;
	if (bCompareAttributes)
	{
		bEqual = bEqual && AttributeDiff.bVertexColorsEqual && AttributeDiff.bUvsEqual;
	}
	Result->SetBoolField(TEXT("equal"), bEqual);
	Result->SetObjectField(TEXT("delta"), Delta);
	return MCPResult(Result);
}

// Per-channel vertex color statistics of one LOD. The stats themselves live
// in MeshGeometryOps::CollectVertexColorSummary, which the geometry write
// actions re-run in their responses, so the read action and the write
// responses report exactly the same numbers.
TSharedPtr<FJsonValue> FAssetHandlers::GetMeshVertexColors(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireString(Params, TEXT("assetPath"), AssetPath)) return Err;
	const int32 LodIndex = OptionalInt(Params, TEXT("lod"), 0);
	REQUIRE_ASSET(UStaticMesh, Mesh, AssetPath);

	FMeshDescription* MeshDesc = Mesh->GetMeshDescription(LodIndex);
	if (!MeshDesc)
	{
		return MCPError(FString::Printf(TEXT("Invalid LOD index %d (mesh has %d LODs)"), LodIndex, Mesh->GetNumLODs()));
	}

	auto Result = MCPSuccess();
	Result->SetStringField(TEXT("assetPath"), AssetPath);
	Result->SetNumberField(TEXT("lod"), LodIndex);
	const TSharedPtr<FJsonObject> Summary = MeshGeometryOps::CollectVertexColorSummary(MeshDesc);
	for (const TPair<FString, TSharedPtr<FJsonValue>>& Field : Summary->Values)
	{
		Result->SetField(Field.Key, Field.Value);
	}
	return MCPResult(Result);
}

// Byte-exact (no epsilon) comparison of the vertex color and UV attributes of
// two mesh descriptions. Any changed value counts as a difference: geometry
// and LOD workflows use this as their before/after invariant, where "nearly
// the same" is the same as broken. Elements compare in each description's
// vertex instance order; when the instance counts differ nothing can be
// compared and both streams report as unequal. A stream present on one side
// only reports differences = -1 rather than a count. Returns false when the
// comparison was impossible (topology mismatch).
bool FAssetHandlers::CompareMeshDescriptionAttributes(FMeshDescription& DescriptionA, FMeshDescription& DescriptionB, FMeshAttributeDiff& OutDiff)
{
	OutDiff = FMeshAttributeDiff();

	TArray<FVertexInstanceID> InstancesA;
	for (const FVertexInstanceID InstanceID : DescriptionA.VertexInstances().GetElementIDs())
	{
		InstancesA.Add(InstanceID);
	}
	TArray<FVertexInstanceID> InstancesB;
	for (const FVertexInstanceID InstanceID : DescriptionB.VertexInstances().GetElementIDs())
	{
		InstancesB.Add(InstanceID);
	}

	OutDiff.VertexInstancesCompared = InstancesA.Num();
	if (InstancesA.Num() != InstancesB.Num())
	{
		OutDiff.bTopologyMismatch = true;
		OutDiff.bVertexColorsEqual = false;
		OutDiff.bUvsEqual = false;
		return false;
	}

	FStaticMeshAttributes AttributesA(DescriptionA);
	FStaticMeshAttributes AttributesB(DescriptionB);

	// Vertex colors, byte-exact.
	TVertexInstanceAttributesConstRef<FVector4f> ColorsA = AttributesA.GetVertexInstanceColors();
	TVertexInstanceAttributesConstRef<FVector4f> ColorsB = AttributesB.GetVertexInstanceColors();
	const bool bHasColorsA = ColorsA.IsValid() && ColorsA.GetNumElements() > 0;
	const bool bHasColorsB = ColorsB.IsValid() && ColorsB.GetNumElements() > 0;
	if (bHasColorsA != bHasColorsB)
	{
		OutDiff.bVertexColorsEqual = false;
		OutDiff.VertexColorDifferences = -1;
	}
	else if (bHasColorsA)
	{
		OutDiff.bVertexColorsComparable = true;
		for (int32 Index = 0; Index < InstancesA.Num(); ++Index)
		{
			const FVector4f ColorA = ColorsA[InstancesA[Index]];
			const FVector4f ColorB = ColorsB[InstancesB[Index]];
			if (ColorA != ColorB)
			{
				++OutDiff.VertexColorDifferences;
				OutDiff.VertexColorMaxDiff = FMath::Max(OutDiff.VertexColorMaxDiff,
					static_cast<double>(FMath::Max3(
						FMath::Abs(ColorA.X - ColorB.X),
						FMath::Abs(ColorA.Y - ColorB.Y),
						FMath::Max(FMath::Abs(ColorA.Z - ColorB.Z), FMath::Abs(ColorA.W - ColorB.W)))));
			}
		}
		OutDiff.bVertexColorsEqual = OutDiff.VertexColorDifferences == 0;
	}

	// UVs, per channel, byte-exact.
	TVertexInstanceAttributesConstRef<FVector2f> UvsA = AttributesA.GetVertexInstanceUVs();
	TVertexInstanceAttributesConstRef<FVector2f> UvsB = AttributesB.GetVertexInstanceUVs();
	OutDiff.UvChannelsA = UvsA.IsValid() ? UvsA.GetNumChannels() : 0;
	OutDiff.UvChannelsB = UvsB.IsValid() ? UvsB.GetNumChannels() : 0;
	if (OutDiff.UvChannelsA != OutDiff.UvChannelsB)
	{
		OutDiff.bUvsEqual = false;
	}
	else
	{
		OutDiff.bUvsComparable = true;
		OutDiff.UvChannelsCompared = OutDiff.UvChannelsA;
		for (int32 Channel = 0; Channel < OutDiff.UvChannelsA; ++Channel)
		{
			int32 ChannelDifferences = 0;
			for (int32 Index = 0; Index < InstancesA.Num(); ++Index)
			{
				const FVector2f UvA = UvsA.Get(InstancesA[Index], Channel);
				const FVector2f UvB = UvsB.Get(InstancesB[Index], Channel);
				if (UvA != UvB)
				{
					++ChannelDifferences;
					++OutDiff.UvElementDifferences;
					OutDiff.UvMaxDiff = FMath::Max(OutDiff.UvMaxDiff,
						static_cast<double>(FMath::Max(FMath::Abs(UvA.X - UvB.X), FMath::Abs(UvA.Y - UvB.Y))));
				}
			}
			if (ChannelDifferences > 0)
			{
				++OutDiff.UvChannelsWithDifferences;
			}
		}
		OutDiff.bUvsEqual = OutDiff.UvElementDifferences == 0;
	}

	return true;
}

// LOD generation and tuning.
//
// Every write below follows the engine's own static mesh editor write path
// (UStaticMeshEditorSubsystem::SetLodFromStaticMesh): touched LOD slots get
// a committed mesh description each, per-slot build/reduction settings are
// assigned explicitly, and the mesh rebuilds exactly once through
// PostEditChange - which builds from the committed descriptions with the
// mesh's own settings. BuildFromMeshDescriptions is deliberately not used:
// it rewrites every LOD0 vertex instance (vertex split welded the stream
// from 1129 to 5571 instances), adds a UV channel, forces NeverStream and
// loses authored normal detail. LOD0's description and
// SourceModels[0].BuildSettings are only ever read by these actions, so the
// byte-exact vertex color / UV invariant of the untouched LODs holds by
// construction, not by luck.

// Generate LODs by simplifying the LOD0 geometry with the GeometryScript
// simplifier. The simplifier runs as a calculator on local transient
// UDynamicMeshes: LOD0's cached description converts in, each new LOD
// simplifies from the LOD0 copy, converts back to an FMeshDescription and
// attaches as a new source model through the commit path above. Existing
// LODs are never rewritten, which is why lodCount must exceed the current
// count.
//
// lodCount names the total LOD count after the call. keepFractions
// optionally names, per generated LOD, how much of the LOD0 triangle count
// to keep - a single number applies to all generated LODs. By default the
// generated LODs continue the existing chain: each halves the triangle
// budget and the screen size of the LOD before it, starting from the last
// existing LOD. Seam splits and seam collapses stay off so UV island borders
// and the vertex instances along them survive into every LOD; that pins a
// floor under the simplifier, and a generated LOD that does not come out
// lighter than the one before it fails the call before anything is written.
TSharedPtr<FJsonValue> FAssetHandlers::AutoGenerateLods(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireString(Params, TEXT("assetPath"), AssetPath)) return Err;
	REQUIRE_ASSET(UStaticMesh, Mesh, AssetPath);

	const int32 RequestedLodCount = OptionalInt(Params, TEXT("lodCount"), 3);
	if (RequestedLodCount < 2 || RequestedLodCount > MAX_STATIC_MESH_LODS)
	{
		return MCPError(FString::Printf(TEXT("lodCount must be between 2 and %d (got %d)"), MAX_STATIC_MESH_LODS, RequestedLodCount));
	}

	const int32 CurrentLods = Mesh->GetNumSourceModels();
	if (CurrentLods == 0)
	{
		return MCPError(TEXT("Mesh has no source models to generate LODs from"));
	}
	if (RequestedLodCount <= CurrentLods)
	{
		return MCPError(FString::Printf(TEXT("Mesh already has %d LODs; lodCount must name a larger total because existing LODs are never rewritten"), CurrentLods));
	}
	const int32 GeneratedCount = RequestedLodCount - CurrentLods;

	// The chain the generated LODs continue: the last existing LOD's built
	// triangle count and switching screen size.
	const FStaticMeshRenderData* RenderData = Mesh->GetRenderData();
	if (!RenderData || !RenderData->LODResources.IsValidIndex(CurrentLods - 1))
	{
		return MCPError(TEXT("Mesh has no built render data for its last LOD to continue the LOD chain from"));
	}
	const int32 LastTriangles = RenderData->LODResources[CurrentLods - 1].GetNumTriangles();
	const float LastScreenSize = RenderData->ScreenSize[CurrentLods - 1].Default;

	// One keep-factor per generated LOD, validated before any mutation so a
	// rejected call leaves the mesh untouched.
	TArray<double> KeepFactors;
	const TArray<TSharedPtr<FJsonValue>>* KeepArray = nullptr;
	if (Params->TryGetArrayField(TEXT("keepFractions"), KeepArray) && KeepArray)
	{
		if (KeepArray->Num() != GeneratedCount)
		{
			return MCPError(FString::Printf(TEXT("keepFractions must hold one value per generated LOD (%d will be generated, array has %d entries)"), GeneratedCount, KeepArray->Num()));
		}
		for (const TSharedPtr<FJsonValue>& Value : *KeepArray)
		{
			KeepFactors.Add(FMath::Clamp(Value->AsNumber(), 0.05, 0.95));
		}
	}
	else
	{
		// A single number applies to every generated LOD. Absent, the
		// factors are derived below once the LOD0 triangle count is known.
		double Single = 0.0;
		if (Params->TryGetNumberField(TEXT("keepFractions"), Single))
		{
			Single = FMath::Clamp(Single, 0.05, 0.95);
			for (int32 Step = 0; Step < GeneratedCount; ++Step)
			{
				KeepFactors.Add(Single);
			}
		}
	}

	// Read-only use of the LOD0 description - it is never rewritten below.
	const FMeshDescription* Lod0Description = Mesh->GetMeshDescription(0);
	if (!Lod0Description || Lod0Description->IsEmpty())
	{
		return MCPError(TEXT("Mesh has no cached LOD0 mesh description to generate from"));
	}

	UDynamicMesh* SourceDynamic = NewObject<UDynamicMesh>(GetTransientPackage());
	// Tangents are not converted in either direction: generated LODs carry
	// positions, normals-by-angle, UVs and colors, and the rebuild computes
	// tangents from the mesh's own build settings like any imported LOD.
	FMeshDescriptionToDynamicMesh().Convert(Lod0Description, SourceDynamic->GetMeshRef());
	const int32 BaseTriangles = SourceDynamic->GetTriangleCount();
	if (BaseTriangles <= 0)
	{
		return MCPError(TEXT("LOD0 has no triangles to generate LODs from"));
	}

	// Default chain: half of the last existing LOD, then half of that.
	if (KeepFactors.Num() == 0)
	{
		const double LastFraction = static_cast<double>(LastTriangles) / static_cast<double>(BaseTriangles);
		for (int32 Step = 0; Step < GeneratedCount; ++Step)
		{
			KeepFactors.Add(LastFraction * FMath::Pow(0.5, Step + 1));
		}
	}

	FGeometryScriptSimplifyMeshOptions SimplifyOptions;
	SimplifyOptions.bAllowSeamSplits = false;
	SimplifyOptions.bAllowSeamCollapse = false;

	// Each step simplifies a fresh copy of the LOD0 geometry to its own
	// target, so a later LOD's target never depends on an earlier LOD's
	// simplification choices.
	UDynamicMesh* Working = NewObject<UDynamicMesh>(GetTransientPackage());
	TArray<FMeshDescription> GeneratedDescriptions;
	TArray<int32> GeneratedTriangles;
	for (int32 Step = 0; Step < KeepFactors.Num(); ++Step)
	{
		const int32 TargetTriangles = FMath::Max(4, FMath::RoundToInt32(static_cast<double>(BaseTriangles) * KeepFactors[Step]));
		Working->SetMesh(SourceDynamic->GetMeshRef());
		UGeometryScriptLibrary_MeshSimplifyFunctions::ApplySimplifyToTriangleCount(Working, TargetTriangles, SimplifyOptions);

		FMeshDescription Generated;
		// Register the standard static mesh attribute set before the
		// conversion fills it; a bare FMeshDescription has no attribute
		// lists to write into.
		FStaticMeshAttributes(Generated).Register();
		FDynamicMeshToMeshDescription().Convert(&Working->GetMeshRef(), Generated);
		const int32 ResultTriangles = Working->GetTriangleCount();
		const int32 PreviousTriangles = Step == 0 ? LastTriangles : GeneratedTriangles.Last();
		if (ResultTriangles >= PreviousTriangles)
		{
			return MCPError(FString::Printf(
				TEXT("LOD %d would keep %d triangles, not fewer than the %d of LOD %d: with UV seams locked the simplifier cannot reduce this mesh further (target was %d). Nothing was written."),
				CurrentLods + Step, ResultTriangles, PreviousTriangles, CurrentLods + Step - 1, TargetTriangles));
		}
		GeneratedTriangles.Add(ResultTriangles);
		GeneratedDescriptions.Add(MoveTemp(Generated));
	}

	// The engine subsystem write path: one source model per generated LOD,
	// each with a committed description and a stepping screen size, then a
	// single rebuild. PostEditChange builds every LOD from its committed
	// description with the mesh's own per-LOD settings - LOD0's description
	// and SourceModels[0].BuildSettings pass through untouched.
	FScopedTransaction Transaction(NSLOCTEXT("UEMCPBridge", "MeshAutoGenerateLods", "Mesh: generate LODs"));
	Mesh->Modify();
	for (int32 GeneratedIndex = 0; GeneratedIndex < GeneratedDescriptions.Num(); ++GeneratedIndex)
	{
		const int32 LodIndex = CurrentLods + GeneratedIndex;
		Mesh->AddSourceModel();
		if (!Mesh->CreateMeshDescription(LodIndex, MoveTemp(GeneratedDescriptions[GeneratedIndex])))
		{
			return MCPError(FString::Printf(TEXT("Failed to attach the generated mesh description to LOD %d"), LodIndex));
		}
		Mesh->CommitMeshDescription(LodIndex);
		Mesh->GetSourceModel(LodIndex).ScreenSize = LastScreenSize * FMath::Pow(0.5f, static_cast<float>(GeneratedIndex + 1));
	}
	Mesh->PostEditChange();
	Mesh->MarkPackageDirty();

	auto Result = MCPSuccess();
	MCPSetUpdated(Result);
	Result->SetStringField(TEXT("assetPath"), AssetPath);
	Result->SetNumberField(TEXT("baseTriangles"), BaseTriangles);
	Result->SetNumberField(TEXT("lodCount"), Mesh->GetNumSourceModels());
	TArray<TSharedPtr<FJsonValue>> GeneratedCounts;
	GeneratedCounts.Reserve(GeneratedTriangles.Num());
	for (const int32 Count : GeneratedTriangles)
	{
		GeneratedCounts.Add(MakeShared<FJsonValueNumber>(static_cast<double>(Count)));
	}
	Result->SetArrayField(TEXT("generatedTriangles"), GeneratedCounts);
	Result->SetArrayField(TEXT("lods"), MeshLodOps::CollectRenderLodEntries(Mesh));
	return MCPResult(Result);
}

// Set the LOD switching screen sizes: the distance threshold at which the
// engine switches to each LOD, 1.0 at full detail and shrinking per LOD.
// screenSizes must hold exactly one strictly decreasing value per existing
// LOD - a wrong count is rejected before anything is written. Like the
// engine's own setter, this writes the source model sizes and the built
// render data and skips the rebuild (screen sizes carry no geometry);
// autoComputeLODScreenSize is disabled so the first rebuild does not
// recompute the authored values away.
TSharedPtr<FJsonValue> FAssetHandlers::SetLodScreenSizes(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireString(Params, TEXT("assetPath"), AssetPath)) return Err;
	REQUIRE_ASSET(UStaticMesh, Mesh, AssetPath);

	const TArray<TSharedPtr<FJsonValue>>* SizesArray = nullptr;
	if (!Params->TryGetArrayField(TEXT("screenSizes"), SizesArray) || !SizesArray || SizesArray->Num() == 0)
	{
		return MCPError(TEXT("screenSizes must be a non-empty array of numbers"));
	}

	const int32 CurrentLods = Mesh->GetNumSourceModels();
	if (SizesArray->Num() != CurrentLods)
	{
		return MCPError(FString::Printf(TEXT("screenSizes must hold one value per LOD (mesh has %d, array has %d)"), CurrentLods, SizesArray->Num()));
	}

	TArray<double> Sizes;
	Sizes.Reserve(SizesArray->Num());
	for (const TSharedPtr<FJsonValue>& Value : *SizesArray)
	{
		if (!Value.IsValid() || Value->Type != EJson::Number)
		{
			return MCPError(TEXT("screenSizes must contain only numbers"));
		}
		Sizes.Add(Value->AsNumber());
	}
	for (int32 i = 1; i < Sizes.Num(); ++i)
	{
		if (Sizes[i] >= Sizes[i - 1])
		{
			return MCPError(FString::Printf(TEXT("screenSizes must strictly decrease with LOD index (index %d is %.4f, not below %.4f)"), i, Sizes[i], Sizes[i - 1]));
		}
	}

	TArray<double> Previous;
	Previous.Reserve(CurrentLods);
	for (int32 i = 0; i < CurrentLods; ++i)
	{
		Previous.Add(Mesh->GetSourceModel(i).ScreenSize.Default);
	}

	FScopedTransaction Transaction(NSLOCTEXT("UEMCPBridge", "MeshSetLodScreenSizes", "Mesh: set LOD screen sizes"));
	Mesh->Modify();
	Mesh->bAutoComputeLODScreenSize = false;
	for (int32 i = 0; i < Sizes.Num(); ++i)
	{
		Mesh->GetSourceModel(i).ScreenSize = Sizes[i];
		// The built render data carries the switching sizes actually used at
		// runtime; write both sides the engine's SetLodScreenSizes writes so
		// reads agree without a rebuild.
		if (FStaticMeshRenderData* RenderData = Mesh->GetRenderData())
		{
			if (i < MAX_STATIC_MESH_LODS)
			{
				RenderData->ScreenSize[i].Default = Sizes[i];
			}
		}
	}
	Mesh->MarkPackageDirty();

	TArray<TSharedPtr<FJsonValue>> PreviousJson;
	PreviousJson.Reserve(Previous.Num());
	for (const double Size : Previous)
	{
		PreviousJson.Add(MakeShared<FJsonValueNumber>(Size));
	}
	TArray<TSharedPtr<FJsonValue>> SizesJson;
	SizesJson.Reserve(Sizes.Num());
	for (const double Size : Sizes)
	{
		SizesJson.Add(MakeShared<FJsonValueNumber>(Size));
	}

	auto Result = MCPSuccess();
	MCPSetUpdated(Result);
	Result->SetStringField(TEXT("assetPath"), AssetPath);
	Result->SetNumberField(TEXT("lodCount"), CurrentLods);
	Result->SetArrayField(TEXT("previousSizes"), PreviousJson);
	Result->SetArrayField(TEXT("screenSizes"), SizesJson);
	Result->SetArrayField(TEXT("lods"), MeshLodOps::CollectRenderLodEntries(Mesh));
	return MCPResult(Result);
}

// Copy one mesh's LOD slot - mesh description plus build and reduction
// settings - into another mesh. lod names the source slot, targetLod the
// destination (default: append after the target's last LOD; an explicit
// targetLod below the target's current count overwrites that slot in
// place). The description is copied wholesale, so vertex colors, UVs and
// normals travel with the geometry, and the target rebuilds once with the
// copied build settings. Material slots are not remapped: sections keep the
// source's material indexes, so meshes with matching slot layouts are the
// safe pairing.
TSharedPtr<FJsonValue> FAssetHandlers::CopyLod(const TSharedPtr<FJsonObject>& Params)
{
	FString SourcePath;
	if (auto Err = RequireString(Params, TEXT("sourcePath"), SourcePath)) return Err;
	FString TargetPath;
	if (auto Err = RequireString(Params, TEXT("targetPath"), TargetPath)) return Err;
	REQUIRE_ASSET(UStaticMesh, Source, SourcePath);
	REQUIRE_ASSET(UStaticMesh, Target, TargetPath);
	if (Source == Target)
	{
		return MCPError(TEXT("copy_lod requires two distinct meshes"));
	}

	const int32 LodIndex = OptionalInt(Params, TEXT("lod"), 0);
	if (!Source->IsSourceModelValid(LodIndex) || !Source->IsMeshDescriptionValid(LodIndex))
	{
		return MCPError(FString::Printf(TEXT("Source mesh has no LOD %d with a cached description (%d source LODs)"), LodIndex, Source->GetNumSourceModels()));
	}
	const FMeshDescription* SourceDescription = Source->GetMeshDescription(LodIndex);
	if (!SourceDescription || SourceDescription->IsEmpty())
	{
		return MCPError(FString::Printf(TEXT("Source mesh LOD %d has an empty mesh description"), LodIndex));
	}

	const int32 TargetLods = Target->GetNumSourceModels();
	const int32 TargetLodIndex = OptionalInt(Params, TEXT("targetLod"), TargetLods);
	if (TargetLodIndex < 0 || TargetLodIndex >= MAX_STATIC_MESH_LODS)
	{
		return MCPError(FString::Printf(TEXT("targetLod must be between 0 and %d (got %d)"), MAX_STATIC_MESH_LODS - 1, TargetLodIndex));
	}
	const bool bOverwrite = TargetLodIndex < TargetLods;
	const FStaticMeshSourceModel& SourceModel = Source->GetSourceModel(LodIndex);

	FScopedTransaction Transaction(NSLOCTEXT("UEMCPBridge", "MeshCopyLod", "Mesh: copy LOD"));
	Target->Modify();
	while (Target->GetNumSourceModels() <= TargetLodIndex)
	{
		Target->AddSourceModel();
	}
	FMeshDescription* TargetDescription = Target->CreateMeshDescription(TargetLodIndex);
	if (!TargetDescription)
	{
		return MCPError(FString::Printf(TEXT("Target mesh LOD slot %d could not take a mesh description"), TargetLodIndex));
	}
	*TargetDescription = *SourceDescription;

	FStaticMeshSourceModel& TargetModel = Target->GetSourceModel(TargetLodIndex);
	TargetModel.BuildSettings = SourceModel.BuildSettings;
	TargetModel.ReductionSettings = SourceModel.ReductionSettings;
	// The reduction settings name the LOD they describe; point them at the
	// destination slot like the engine's SetLodFromStaticMesh does.
	TargetModel.ReductionSettings.BaseLODModel = TargetLodIndex;
	Target->CommitMeshDescription(TargetLodIndex);
	Target->PostEditChange();
	Target->MarkPackageDirty();

	auto Result = MCPSuccess();
	MCPSetUpdated(Result);
	Result->SetStringField(TEXT("sourcePath"), SourcePath);
	Result->SetStringField(TEXT("targetPath"), TargetPath);
	Result->SetNumberField(TEXT("sourceLod"), LodIndex);
	Result->SetNumberField(TEXT("targetLod"), TargetLodIndex);
	Result->SetBoolField(TEXT("overwrote"), bOverwrite);
	Result->SetNumberField(TEXT("lodCount"), Target->GetNumSourceModels());
	Result->SetArrayField(TEXT("lods"), MeshLodOps::CollectRenderLodEntries(Target));
	return MCPResult(Result);
}

// Per-LOD section table: every section's material slot index, triangle
// count, assigned material and slot name. Read-only - the map that answers
// "which material does this LOD chunk draw with" without opening the mesh
// editor.
TSharedPtr<FJsonValue> FAssetHandlers::GetLodSectionSlots(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireString(Params, TEXT("assetPath"), AssetPath)) return Err;
	REQUIRE_ASSET(UStaticMesh, Mesh, AssetPath);

	FStaticMeshRenderData* RenderData = Mesh->GetRenderData();
	if (!RenderData || RenderData->LODResources.Num() == 0)
	{
		return MCPError(TEXT("Mesh has no render data (empty or corrupt)"));
	}

	TArray<TSharedPtr<FJsonValue>> LodsArray;
	LodsArray.Reserve(RenderData->LODResources.Num());
	for (int32 LodIndex = 0; LodIndex < RenderData->LODResources.Num(); ++LodIndex)
	{
		const FStaticMeshLODResources& LodResource = RenderData->LODResources[LodIndex];
		TArray<TSharedPtr<FJsonValue>> SectionsArray;
		SectionsArray.Reserve(LodResource.Sections.Num());
		for (int32 SectionIndex = 0; SectionIndex < LodResource.Sections.Num(); ++SectionIndex)
		{
			const FStaticMeshSection& Section = LodResource.Sections[SectionIndex];
			auto SectionObj = MakeShared<FJsonObject>();
			SectionObj->SetNumberField(TEXT("index"), SectionIndex);
			SectionObj->SetNumberField(TEXT("materialIndex"), Section.MaterialIndex);
			SectionObj->SetNumberField(TEXT("triangles"), Section.NumTriangles);
			if (Mesh->GetStaticMaterials().IsValidIndex(Section.MaterialIndex))
			{
				SectionObj->SetStringField(TEXT("materialSlotName"), Mesh->GetStaticMaterials()[Section.MaterialIndex].MaterialSlotName.ToString());
				if (const UMaterialInterface* Material = Mesh->GetMaterial(Section.MaterialIndex))
				{
					SectionObj->SetStringField(TEXT("materialPath"), Material->GetPathName());
				}
			}
			SectionsArray.Add(MakeShared<FJsonValueObject>(SectionObj));
		}

		TSharedPtr<FJsonObject> LodObj = MakeShared<FJsonObject>();
		LodObj->SetNumberField(TEXT("index"), LodIndex);
		LodObj->SetNumberField(TEXT("screenSize"), RenderData->ScreenSize[LodIndex].Default);
		LodObj->SetArrayField(TEXT("sections"), SectionsArray);
		LodsArray.Add(MakeShared<FJsonValueObject>(LodObj));
	}

	auto Result = MCPSuccess();
	Result->SetStringField(TEXT("assetPath"), AssetPath);
	Result->SetNumberField(TEXT("lodCount"), RenderData->LODResources.Num());
	Result->SetArrayField(TEXT("lods"), LodsArray);
	return MCPResult(Result);
}

// Geometry writes on a single LOD.
//
// All three follow the project's static mesh write path (the one
// UStaticMeshEditorSubsystem uses): the LOD's cached description is read or
// edited in place, the result lands back through CommitMeshDescription +
// PostEditChange, and the rebuild runs with the mesh's own per-LOD build
// settings. SourceModels[i].BuildSettings and NeverStream are never written
// by these actions, and BuildFromMeshDescriptions is deliberately not used:
// it rewrote every LOD0 vertex instance (the vertex split welded the color
// stream from 1129 to 5571 instances), added a UV channel and forced
// NeverStream.
//
// Each response re-reads the mesh after the rebuild - the render-data LOD
// table plus the vertex color summary, the same numbers
// get_mesh_vertex_colors reports - so a caller can check the invariants
// without a second call.

// simplify_mesh: reduce one LOD to a triangle budget with the GeometryScript
// simplifier running on a local transient dynamic mesh. UV-seam splits and
// seam collapses stay off, so UV island borders and the vertex instances
// along them survive the reduction - a simplifier that crosses seams would
// grow the seam vertex count and smear painted colors across island borders.
// Exactly one of targetTriangles and targetPercent is accepted; a budget at
// or above the current triangle count is rejected before anything mutates,
// because simplify only reduces.
TSharedPtr<FJsonValue> FAssetHandlers::SimplifyMesh(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireString(Params, TEXT("assetPath"), AssetPath)) return Err;
	REQUIRE_ASSET(UStaticMesh, Mesh, AssetPath);

	double TargetTrianglesRaw = 0.0;
	const bool bHasTargetTriangles = Params->TryGetNumberField(TEXT("targetTriangles"), TargetTrianglesRaw);
	double TargetPercentRaw = 0.0;
	const bool bHasTargetPercent = Params->TryGetNumberField(TEXT("targetPercent"), TargetPercentRaw);
	if (bHasTargetTriangles == bHasTargetPercent)
	{
		return MCPError(TEXT("Pass exactly one of targetTriangles or targetPercent"));
	}

	const int32 LodIndex = OptionalInt(Params, TEXT("lod"), 0);
	FMeshDescription* MeshDesc = nullptr;
	if (auto Err = MeshGeometryOps::ResolveLodDescription(Mesh, LodIndex, MeshDesc)) return Err;

	const int32 CurrentTriangles = MeshGeometryOps::CountDescriptionTriangles(MeshDesc);
	if (CurrentTriangles <= 0)
	{
		return MCPError(TEXT("LOD has no triangles to simplify"));
	}

	int32 TargetTriangles = 0;
	if (bHasTargetTriangles)
	{
		if (TargetTrianglesRaw < 4.0)
		{
			return MCPError(FString::Printf(TEXT("targetTriangles must be at least 4 (got %.0f)"), TargetTrianglesRaw));
		}
		TargetTriangles = static_cast<int32>(TargetTrianglesRaw);
	}
	else
	{
		const double Percent = FMath::Clamp(TargetPercentRaw, 1.0, 100.0);
		TargetTriangles = FMath::Max(4, FMath::RoundToInt32(static_cast<double>(CurrentTriangles) * Percent / 100.0));
	}
	if (TargetTriangles >= CurrentTriangles)
	{
		return MCPError(FString::Printf(TEXT("targetTriangles %d is at or above the LOD's current %d triangles; simplify only reduces"), TargetTriangles, CurrentTriangles));
	}

	// The palette is captured before the calculator runs: after the reduction
	// every remaining vertex instance must still carry one of these exact
	// colors, so interpolated survivors snap back to the nearest entry.
	const TArray<FVector4f> ColorPalette = MeshGeometryOps::CollectDistinctVertexColors(MeshDesc);

	UDynamicMesh* Working = NewObject<UDynamicMesh>(GetTransientPackage());
	MeshGeometryOps::ConvertDescriptionToDynamic(MeshDesc, Working->GetMeshRef());

	FGeometryScriptSimplifyMeshOptions SimplifyOptions;
	SimplifyOptions.bAllowSeamSplits = false;
	SimplifyOptions.bAllowSeamCollapse = false;
	UGeometryScriptLibrary_MeshSimplifyFunctions::ApplySimplifyToTriangleCount(Working, TargetTriangles, SimplifyOptions);
	const int32 ResultTriangles = Working->GetTriangleCount();

	FMeshDescription Simplified;
	MeshGeometryOps::ConvertDynamicToDescription(Working->GetMeshRef(), Simplified);
	const bool bColorsSnapped = MeshGeometryOps::SnapColorsToPalette(&Simplified, ColorPalette);

	FScopedTransaction Transaction(NSLOCTEXT("UEMCPBridge", "MeshSimplify", "Mesh: simplify"));
	Mesh->Modify();
	*MeshDesc = MoveTemp(Simplified);
	Mesh->CommitMeshDescription(LodIndex);
	Mesh->PostEditChange();
	Mesh->MarkPackageDirty();

	auto Result = MCPSuccess();
	MCPSetUpdated(Result);
	Result->SetStringField(TEXT("assetPath"), AssetPath);
	Result->SetNumberField(TEXT("lod"), LodIndex);
	Result->SetNumberField(TEXT("targetTriangles"), TargetTriangles);
	Result->SetNumberField(TEXT("trianglesBefore"), CurrentTriangles);
	Result->SetNumberField(TEXT("trianglesAfter"), ResultTriangles);
	Result->SetBoolField(TEXT("colorsSnapped"), bColorsSnapped);
	Result->SetObjectField(TEXT("vertexColors"), MeshGeometryOps::CollectVertexColorSummary(Mesh->GetMeshDescription(LodIndex)));
	Result->SetArrayField(TEXT("lods"), MeshLodOps::CollectRenderLodEntries(Mesh));
	return MCPResult(Result);
}

// fill_mesh_holes: close the open boundary loops of one LOD with the
// GeometryScript repair filler running on a local transient dynamic mesh
// (Automatic picks the fill method per hole; floating triangles are deleted
// first because they only read as holes that cannot be filled). A closed
// mesh is a reported no-op - holesFilled=0 and not a single byte rewritten,
// which keeps the attribute streams bit-identical for hole-free input.
TSharedPtr<FJsonValue> FAssetHandlers::FillMeshHoles(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireString(Params, TEXT("assetPath"), AssetPath)) return Err;
	REQUIRE_ASSET(UStaticMesh, Mesh, AssetPath);

	const int32 LodIndex = OptionalInt(Params, TEXT("lod"), 0);
	FMeshDescription* MeshDesc = nullptr;
	if (auto Err = MeshGeometryOps::ResolveLodDescription(Mesh, LodIndex, MeshDesc)) return Err;

	auto MakeResult = [&](int32 Filled, int32 Failed) -> TSharedPtr<FJsonValue>
	{
		auto Result = MCPSuccess();
		Result->SetStringField(TEXT("assetPath"), AssetPath);
		Result->SetNumberField(TEXT("lod"), LodIndex);
		Result->SetNumberField(TEXT("holesFilled"), Filled);
		Result->SetNumberField(TEXT("failedHoleFills"), Failed);
		Result->SetNumberField(TEXT("triangles"), MeshGeometryOps::CountDescriptionTriangles(Mesh->GetMeshDescription(LodIndex)));
		Result->SetObjectField(TEXT("vertexColors"), MeshGeometryOps::CollectVertexColorSummary(Mesh->GetMeshDescription(LodIndex)));
		Result->SetArrayField(TEXT("lods"), MeshLodOps::CollectRenderLodEntries(Mesh));
		return MCPResult(Result);
	};

	if (MeshGeometryOps::CountBoundaryEdges(MeshDesc) == 0)
	{
		// Closed mesh: nothing to fill, so nothing is written and the
		// response reports the unchanged mesh.
		auto Result = MakeResult(0, 0);
		Result->AsObject()->SetBoolField(TEXT("noop"), true);
		return Result;
	}

	UDynamicMesh* Working = NewObject<UDynamicMesh>(GetTransientPackage());
	MeshGeometryOps::ConvertDescriptionToDynamic(MeshDesc, Working->GetMeshRef());

	FGeometryScriptFillHolesOptions FillOptions;
	int32 NumFilled = 0;
	int32 NumFailed = 0;
	UGeometryScriptLibrary_MeshRepairFunctions::FillAllMeshHoles(Working, FillOptions, NumFilled, NumFailed);

	if (NumFilled > 0)
	{
		FMeshDescription Filled;
		MeshGeometryOps::ConvertDynamicToDescription(Working->GetMeshRef(), Filled);
		FScopedTransaction Transaction(NSLOCTEXT("UEMCPBridge", "MeshFillHoles", "Mesh: fill holes"));
		Mesh->Modify();
		*MeshDesc = MoveTemp(Filled);
		Mesh->CommitMeshDescription(LodIndex);
		Mesh->PostEditChange();
		Mesh->MarkPackageDirty();
	}

	// Filled holes rewrite the LOD (patch triangles carry the converter's
	// default attributes), so the response has no byte-equality promise - the
	// caller checks vertexColors and lods to see what the fill produced.
	return MakeResult(NumFilled, NumFailed);
}

// mirror_mesh: reflect one LOD across a world axis, in place - positions,
// normals and tangents negate their component on the axis, binormal signs
// flip, and every polygon's winding reverses to keep the triangles facing
// outward. The triangle count is unchanged and the vertex color / UV streams
// are instance attributes that move with their instances untouched, so they
// stay byte-identical.
TSharedPtr<FJsonValue> FAssetHandlers::MirrorMesh(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireString(Params, TEXT("assetPath"), AssetPath)) return Err;
	REQUIRE_ASSET(UStaticMesh, Mesh, AssetPath);

	const FString Axis = OptionalString(Params, TEXT("axis"), TEXT(""));
	const FString AxisLower = Axis.ToLower();
	int32 AxisIndex = -1;
	if (AxisLower == TEXT("x")) AxisIndex = 0;
	else if (AxisLower == TEXT("y")) AxisIndex = 1;
	else if (AxisLower == TEXT("z")) AxisIndex = 2;
	else
	{
		return MCPError(FString::Printf(TEXT("axis must be one of 'x', 'y', 'z' (got '%s')"), *Axis));
	}

	const int32 LodIndex = OptionalInt(Params, TEXT("lod"), 0);
	FMeshDescription* MeshDesc = nullptr;
	if (auto Err = MeshGeometryOps::ResolveLodDescription(Mesh, LodIndex, MeshDesc)) return Err;

	FScopedTransaction Transaction(NSLOCTEXT("UEMCPBridge", "MeshMirror", "Mesh: mirror"));
	Mesh->Modify();
	FStaticMeshAttributes Attributes(*MeshDesc);
	TVertexAttributesRef<FVector3f> Positions = Attributes.GetVertexPositions();
	for (const FVertexID VertexID : MeshDesc->Vertices().GetElementIDs())
	{
		FVector3f& Position = Positions[VertexID];
		Position[AxisIndex] = -Position[AxisIndex];
	}

	// The tangent plane flips with the geometry: the axis component of every
	// normal and tangent negates, and every binormal sign negates with it.
	// Streams a description does not carry have nothing to flip.
	TVertexInstanceAttributesRef<FVector3f> Normals = Attributes.GetVertexInstanceNormals();
	if (Normals.IsValid() && Normals.GetNumElements() > 0)
	{
		for (const FVertexInstanceID InstanceID : MeshDesc->VertexInstances().GetElementIDs())
		{
			FVector3f& Normal = Normals[InstanceID];
			Normal[AxisIndex] = -Normal[AxisIndex];
		}
	}
	TVertexInstanceAttributesRef<FVector3f> Tangents = Attributes.GetVertexInstanceTangents();
	if (Tangents.IsValid() && Tangents.GetNumElements() > 0)
	{
		for (const FVertexInstanceID InstanceID : MeshDesc->VertexInstances().GetElementIDs())
		{
			FVector3f& Tangent = Tangents[InstanceID];
			Tangent[AxisIndex] = -Tangent[AxisIndex];
		}
	}
	TVertexInstanceAttributesRef<float> BinormalSigns = Attributes.GetVertexInstanceBinormalSigns();
	if (BinormalSigns.IsValid() && BinormalSigns.GetNumElements() > 0)
	{
		for (const FVertexInstanceID InstanceID : MeshDesc->VertexInstances().GetElementIDs())
		{
			BinormalSigns[InstanceID] = -BinormalSigns[InstanceID];
		}
	}

	// A reflection reverses triangle handedness: flip every polygon's winding
	// (the engine helper rebuilds the polygon's triangles from the reversed
	// contour). Attribute values themselves move with their instances
	// untouched - vertex colors and UVs come out byte-identical.
	TArray<FPolygonID> PolygonIDs;
	for (const FPolygonID PolygonID : MeshDesc->Polygons().GetElementIDs())
	{
		PolygonIDs.Add(PolygonID);
	}
	for (const FPolygonID PolygonID : PolygonIDs)
	{
		MeshDesc->ReversePolygonFacing(PolygonID);
	}

	Mesh->CommitMeshDescription(LodIndex);
	Mesh->PostEditChange();
	Mesh->MarkPackageDirty();

	auto Result = MCPSuccess();
	MCPSetUpdated(Result);
	Result->SetStringField(TEXT("assetPath"), AssetPath);
	Result->SetNumberField(TEXT("lod"), LodIndex);
	Result->SetStringField(TEXT("axis"), AxisLower);
	Result->SetNumberField(TEXT("triangles"), MeshGeometryOps::CountDescriptionTriangles(Mesh->GetMeshDescription(LodIndex)));
	Result->SetObjectField(TEXT("vertexColors"), MeshGeometryOps::CollectVertexColorSummary(Mesh->GetMeshDescription(LodIndex)));
	Result->SetArrayField(TEXT("lods"), MeshLodOps::CollectRenderLodEntries(Mesh));
	return MCPResult(Result);
}
