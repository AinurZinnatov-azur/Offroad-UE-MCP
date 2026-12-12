using UnrealBuildTool;

public class UE_MCP_Bridge : ModuleRules
{
	// Touched when Private/EngineStatus.cpp was added, and again for
	// Private/Handlers/WidgetHandlers_Extraction.cpp plus the first file under
	// Private/Tests: UBT caches the module's file list and will not pick up a
	// new .cpp until this file changes.
	// Private/Handlers/AssetHandlers_BulkUpsert.cpp: UBT caches the module's
	// file list and will not pick up a new .cpp until this file changes.
	// Private/BridgeStateFiles.cpp, Private/BridgeParamEcho.cpp and
	// Private/Tests/BridgeProtocolTests.cpp: same reason.
	// Private/Handlers/WidgetHandlers_Capture.cpp: same reason.
	// Private/Tests/PythonResultVariableTests.cpp: same reason.
	// Private/Tests/MaterialUseConstantTests.cpp: same reason.
	// Private/Handlers/SequencerHandlers_Bindings.cpp and
	// Private/Tests/SequencerBindingTests.cpp: same reason.
	// Private/Handlers/SequencerHandlers_ControlRig.cpp and
	// Private/Tests/SequencerControlRigTests.cpp: same reason.
	// Private/Handlers/SequencerHandlers_Dump.cpp and
	// Private/Tests/SequencerDumpTests.cpp: same reason.
	// Private/Handlers/SequencerHandlers_Bake.cpp and
	// Private/Tests/SequencerBakeTests.cpp: same reason.
	// Private/Handlers/AnimationHandlers_Read.cpp and
	// Private/Tests/AnimationReadTests.cpp: same reason.
	// Private/Handlers/AnimationHandlers_Write.cpp and
	// Private/Tests/AnimationWriteTests.cpp: same reason.
	// Private/Handlers/AnimationHandlers_ControlRig.cpp and
	// Private/Tests/ControlRigGraphTests.cpp: same reason.
	// Private/Tests/SequencerBindingNameTests.cpp: same reason.
	// Private/Tests/MaterialGraphReadTests.cpp: same reason.
	// Private/Tests/MaterialGraphWriteTests.cpp: same reason.
	// Private/Handlers/MaterialHandlers_Advanced.cpp (list_material_instances)
	// and Private/Tests/MaterialReplaceInstancesTests.cpp: same reason.
	// Private/Handlers/LevelHandlers_Spatial.cpp and
	// Private/Tests/LevelSpatialTests.cpp (plus the
	// LevelTraceHelpers_Internal.h header they share with
	// LevelHandlers_Trace.cpp): same reason.
	// Private/Handlers/BlueprintHandlers_Pins.cpp and
	// Private/Tests/BlueprintPinTests.cpp: same reason.
	// Private/Tests/MeshInspectTests.cpp: same reason.
	// Private/Tests/EditorReadTests.cpp: same reason.
	// Private/Tests/EditorCaptureTests.cpp: same reason.
	// Private/Handlers/EditorHandlers_Capture.cpp: same reason.
	// Private/Tests/MeshLodTests.cpp: same reason. The LOD and geometry
	// handlers also pull in GeometryScriptingCore, GeometryFramework and
	// MeshConversion; GeometryCore arrives as a public dependency of
	// GeometryFramework.
	// Private/Handlers/EditorHandlers_PIEInput.cpp and
	// Private/Tests/PIEInputTests.cpp (plus the
	// PIEInputHelpers_Internal.h header they share with
	// EditorHandlers.cpp): same reason.
	public UE_MCP_Bridge(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = ModuleRules.PCHUsageMode.UseExplicitOrSharedPCHs;

		PublicDependencyModuleNames.AddRange(
			new string[]
			{
				"Core",
				"CoreUObject",
				"Engine",
				"Json",
				"JsonUtilities",
				"GameplayTags",
			}
		);

		PrivateDependencyModuleNames.AddRange(
			new string[]
			{
				"AIModule",
				// IPlatformInputDeviceMapper: the PIE input actions stamp the
				// controller's input device onto every injected event.
				"ApplicationCore",
				"MessageLog",
				"AnimationBlueprintLibrary",
				"AnimGraph",
				"AssetRegistry",
				"AutomationController",
				"AssetTools",
				"BlueprintEditorLibrary",
				"BlueprintGraph",
				"Blutility",
				"BSPUtils",
				"ClothingSystemRuntimeCommon",
				"ContentBrowser",
				"ControlRig",
				"ControlRigDeveloper",
				"ControlRigEditor",
				"DataValidation",
				"EditorScriptingUtilities",
				"EditorStyle",
				"EditorSubsystem",
				"EditorWidgets",
				"EnhancedInput",
				"Foliage",
				"GameProjectGeneration",
				"GeometryFramework",
				"GeometryScriptingCore",
				"HTTP",
				"ImageCore",
				"ImageWrapper",
				"InputCore",
				"Kismet",
				"KismetCompiler",
				"Landscape",
				"LevelEditor",
				"LevelSequence",
				"LevelSequenceEditor",
				"MaterialEditor",
				"MovieScene",
				"MovieSceneTracks",
				"MeshDescription",
				"MeshConversion",
				"NavigationSystem",
				"Niagara",
				"NiagaraEditor",
				"PropertyEditor",
				"PythonScriptPlugin",
				"Sequencer",
				"SequencerScripting",
				"SequencerScriptingEditor",
				"Settings",
				"Slate",
				"SourceControl",
				"SlateCore",
				"StateTreeModule",
				"StateTreeEditorModule",
				"StaticMeshDescription",
				"SubobjectDataInterface",
				"ToolMenus",
				// The engine-status snapshot, in its own module so it can load
				// at PostConfigInit and cover the startup window that exists
				// before this module does.
				"UE_MCP_BridgeStatus",
				"RenderCore",
				"RHI",
				"RigVM",
				"RigVMDeveloper",
				"UMG",
				"UMGEditor",
				"UnrealEd",
				"WebSockets",
				"WorkspaceMenuStructure",
			}
		);

		// LiveCoding is Windows-only (Developer/Windows/LiveCoding)
		if (Target.Platform == UnrealTargetPlatform.Win64)
		{
			PrivateDependencyModuleNames.Add("LiveCoding");
		}
	}
}

// Rescan trigger: round 2 added handler translation units.
