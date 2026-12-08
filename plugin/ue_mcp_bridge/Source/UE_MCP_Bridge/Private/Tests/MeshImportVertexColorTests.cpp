// Coverage for the vertexColorImportOption parameter of import_static_mesh.
//
// Imports the engine's own FbxEditorAutomation content with the handler's
// bSave=false, so nothing is written to disk and no package is saved. Each
// import targets its own package so every round builds a fresh mesh whose
// AssetImportData is initialised from that round's import options (a second
// import into the same package would reuse the first mesh's import data and
// the read-back would not reflect the new option). Cleanup follows the Global
// Constraints: ObjectTools::ForceDeleteObjects crashes the editor on unsaved
// assets, so every produced package is only marked garbage with its dirty flag
// cleared and the next GC unloads it.

#if WITH_DEV_AUTOMATION_TESTS

#include "HandlerRegistry.h"
#include "Handlers/AssetHandlers.h"
#include "Misc/AutomationTest.h"
#include "Factories/FbxStaticMeshImportData.h"
#include "Engine/StaticMesh.h"
#include "Misc/Paths.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"

namespace
{
	TSharedPtr<FJsonObject> MakeVertexColorImportRequest(const FString& FilePath, const FString& PackagePath, const FString& VertexColorOption)
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("filePath"), FilePath);
		Request->SetStringField(TEXT("packagePath"), PackagePath);
		if (!VertexColorOption.IsEmpty())
		{
			Request->SetStringField(TEXT("vertexColorImportOption"), VertexColorOption);
		}
		return Request;
	}

	// The first StaticMesh among the objects the import produced, or nullptr.
	UStaticMesh* FindFirstStaticMesh(const TArray<TSharedPtr<FJsonValue>>& ImportedAssets)
	{
		for (const TSharedPtr<FJsonValue>& Value : ImportedAssets)
		{
			if (!Value.IsValid() || Value->Type != EJson::String) { continue; }
			if (UStaticMesh* Mesh = FindObject<UStaticMesh>(nullptr, *Value->AsString())) { return Mesh; }
		}
		return nullptr;
	}

	// Mark each produced object's package garbage with the dirty flag cleared.
	// Objects already collected between rounds are skipped - nothing left to
	// clean for them.
	void MarkImportedPackagesGarbage(const TArray<TSharedPtr<FJsonValue>>& ImportedAssets)
	{
		for (const TSharedPtr<FJsonValue>& Value : ImportedAssets)
		{
			if (!Value.IsValid() || Value->Type != EJson::String) { continue; }
			UObject* Object = FindObject<UObject>(nullptr, *Value->AsString());
			if (!Object) { continue; }
			UPackage* Package = Object->GetPackage();
			if (!Package || Package->HasAnyFlags(RF_ClassDefaultObject)) { continue; }
			Package->SetDirtyFlag(false);
			Package->MarkAsGarbage();
		}
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMeshImportVertexColorTests,
	"UE.MCP.Asset.ImportStaticMesh.VertexColorOption",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMeshImportVertexColorTests::RunTest(const FString& Parameters)
{
	const FString FbxPath = FPaths::Combine(FPaths::EngineContentDir(), TEXT("FbxEditorAutomation/BlenderCube.fbx"));
	if (!FPaths::FileExists(FbxPath))
	{
		AddWarning(TEXT("Engine FBX content missing, test skipped: ") + FbxPath);
		return true;
	}

	FMCPHandlerRegistry Registry;
	FAssetHandlers::RegisterHandlers(Registry);

	TArray<TSharedPtr<FJsonValue>> CleanupAssets;

	// Round 1: no parameter - the import default is Replace, and the response
	// reports the value read back from the asset's AssetImportData.
	const TSharedPtr<FJsonValue> DefaultResponse = Registry.ExecuteHandler(
		TEXT("import_static_mesh"), MakeVertexColorImportRequest(FbxPath, TEXT("/Game/__UEMCPTest/VCReplace"), FString()));
	TestTrue(TEXT("default import returns an object"), DefaultResponse.IsValid() && DefaultResponse->Type == EJson::Object);
	if (DefaultResponse.IsValid() && DefaultResponse->Type == EJson::Object)
	{
		const TSharedPtr<FJsonObject> Result = DefaultResponse->AsObject();
		TestTrue(TEXT("default import succeeds"), Result->GetBoolField(TEXT("success")));
		TestEqual(
			TEXT("default response reads back replace"),
			Result->GetStringField(TEXT("vertexColorImportOption")),
			FString(TEXT("replace")));
		const TArray<TSharedPtr<FJsonValue>> Imported = Result->GetArrayField(TEXT("importedAssets"));
		for (const TSharedPtr<FJsonValue>& Value : Imported) { CleanupAssets.Add(Value); }
		UStaticMesh* Mesh = FindFirstStaticMesh(Imported);
		TestNotNull(TEXT("default import produced a static mesh"), Mesh);
		if (Mesh)
		{
			UFbxStaticMeshImportData* ImportData = Cast<UFbxStaticMeshImportData>(Mesh->GetAssetImportData());
			TestNotNull(TEXT("imported mesh carries FBX static mesh import data"), ImportData);
			if (ImportData)
			{
				TestTrue(
					TEXT("import data defaults to Replace"),
					ImportData->VertexColorImportOption == EVertexColorImportOption::Replace);
			}
		}
	}

	// Round 2: explicit "ignore" into a fresh package, so the read-back reflects
	// this round's option rather than a reused import data object.
	const TSharedPtr<FJsonValue> IgnoreResponse = Registry.ExecuteHandler(
		TEXT("import_static_mesh"), MakeVertexColorImportRequest(FbxPath, TEXT("/Game/__UEMCPTest/VCIgnore"), TEXT("ignore")));
	TestTrue(TEXT("ignore import returns an object"), IgnoreResponse.IsValid() && IgnoreResponse->Type == EJson::Object);
	if (IgnoreResponse.IsValid() && IgnoreResponse->Type == EJson::Object)
	{
		const TSharedPtr<FJsonObject> Result = IgnoreResponse->AsObject();
		TestTrue(TEXT("ignore import succeeds"), Result->GetBoolField(TEXT("success")));
		TestEqual(
			TEXT("ignore response reads back ignore"),
			Result->GetStringField(TEXT("vertexColorImportOption")),
			FString(TEXT("ignore")));
		const TArray<TSharedPtr<FJsonValue>> Imported = Result->GetArrayField(TEXT("importedAssets"));
		for (const TSharedPtr<FJsonValue>& Value : Imported) { CleanupAssets.Add(Value); }
		UStaticMesh* Mesh = FindFirstStaticMesh(Imported);
		TestNotNull(TEXT("ignore import produced a static mesh"), Mesh);
		if (Mesh)
		{
			UFbxStaticMeshImportData* ImportData = Cast<UFbxStaticMeshImportData>(Mesh->GetAssetImportData());
			TestNotNull(TEXT("ignore mesh carries FBX static mesh import data"), ImportData);
			if (ImportData)
			{
				TestTrue(
					TEXT("import data honours Ignore"),
					ImportData->VertexColorImportOption == EVertexColorImportOption::Ignore);
			}
		}
	}

	// Round 3: a glTF path that does not exist. The file check runs before any
	// Interchange work, and the new parameter must not shadow the error.
	TSharedPtr<FJsonObject> GlbRequest = MakeShared<FJsonObject>();
	GlbRequest->SetStringField(TEXT("filePath"), FPaths::Combine(FPaths::EngineContentDir(), TEXT("FbxEditorAutomation/__UEMCPTestMissing.glb")));
	GlbRequest->SetStringField(TEXT("packagePath"), TEXT("/Game/__UEMCPTest/VCMissing"));
	GlbRequest->SetStringField(TEXT("vertexColorImportOption"), TEXT("ignore"));
	const TSharedPtr<FJsonValue> GlbResponse = Registry.ExecuteHandler(TEXT("import_static_mesh"), GlbRequest);
	TestTrue(TEXT("missing glb returns an object"), GlbResponse.IsValid() && GlbResponse->Type == EJson::Object);
	if (GlbResponse.IsValid() && GlbResponse->Type == EJson::Object)
	{
		const TSharedPtr<FJsonObject> Result = GlbResponse->AsObject();
		TestFalse(TEXT("missing glb import is unsuccessful"), Result->GetBoolField(TEXT("success")));
		TestTrue(
			TEXT("missing glb reports File not found"),
			Result->GetStringField(TEXT("error")).Contains(TEXT("File not found")));
	}

	// Cleanup: every package the two successful rounds produced is marked
	// garbage with the dirty flag cleared.
	MarkImportedPackagesGarbage(CleanupAssets);
	return true;
}

#endif