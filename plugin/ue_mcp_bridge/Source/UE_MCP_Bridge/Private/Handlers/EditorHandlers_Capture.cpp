// Portions adapted from Monolith (MIT, github.com/tumourlove/monolith).
// Scene captures. capture_scene_png selects a capture source (ldr, hdr,
// depth, normal, base_color), a projection (perspective, orthographic) and a
// file format (png, exr): sources whose values an 8-bit sRGB PNG cannot hold
// (radiance above 1.0, world-unit depth, negative normal channels) are
// refused for png with an EXR pointer rather than silently clipped.
// capture_sequence_frames renders one frame per camera view of a non-PIE
// world in a single synchronous call. The HDR show-flag and fixed-exposure
// setup and the CaptureScene + render-target readback + FImage save path
// follow Monolith's lighting capture.

#include "EditorHandlers.h"
#include "HandlerRegistry.h"
#include "HandlerUtils.h"

#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Engine/World.h"
#include "Engine/TextureRenderTarget2D.h"
#include "Engine/SceneCapture2D.h"
#include "Components/SceneCaptureComponent2D.h"
#include "Engine/Scene.h"
#include "EngineUtils.h"
#include "Kismet/KismetRenderingLibrary.h"
#include "ContentStreaming.h"
#include "RenderingThread.h"
#include "UnrealClient.h"
#include "TextureResource.h"
#include "ImageUtils.h"
#include "ShowFlags.h"
#include "HAL/FileManager.h"
#include "Misc/Paths.h"

namespace
{
	// The capture sources capture_scene_png understands, and whether they need
	// a float render target. Float sources keep values that an 8-bit sRGB PNG
	// would clamp away, so they are written as EXR.
	struct FCaptureSourceDesc
	{
		const TCHAR* Name;
		ESceneCaptureSource Source;
		bool bNeedsFloatTarget;
	};

	const FCaptureSourceDesc CaptureSceneSources[] = {
		{ TEXT("ldr"),        ESceneCaptureSource::SCS_FinalColorLDR, false },
		{ TEXT("hdr"),        ESceneCaptureSource::SCS_FinalColorHDR, true  },
		{ TEXT("depth"),      ESceneCaptureSource::SCS_SceneDepth,    true  },
		{ TEXT("normal"),     ESceneCaptureSource::SCS_Normal,        true  },
		{ TEXT("base_color"), ESceneCaptureSource::SCS_BaseColor,     false },
	};

	const FCaptureSourceDesc* FindCaptureSource(const FString& Name)
	{
		for (const FCaptureSourceDesc& Desc : CaptureSceneSources)
		{
			if (Name.Equals(Desc.Name, ESearchCase::IgnoreCase))
			{
				return &Desc;
			}
		}
		return nullptr;
	}

	// The show flags USceneCaptureComponent2D starts with (ESFIM_Game, with
	// motion blur, separate translucency, HMD distortion and on-screen debug
	// off, matching the component constructor) plus cleared post-process
	// overrides. Restored before every capture so a previous HDR request on
	// the reused capture actor cannot leak its tonemapper/exposure state into
	// a later LDR one.
	void ResetCaptureComponent(USceneCaptureComponent2D* Comp)
	{
		Comp->ShowFlags = FEngineShowFlags(ESFIM_Game);
		Comp->ShowFlags.SetMotionBlur(false);
		Comp->ShowFlags.SetSeparateTranslucency(false);
		Comp->ShowFlags.SetHMDDistortion(false);
		Comp->ShowFlags.SetOnScreenDebug(false);
		Comp->PostProcessSettings = FPostProcessSettings();
		Comp->PostProcessBlendWeight = 1.0f;
	}

	// Raw linear light rather than a tone-mapped view: tonemapper, eye
	// adaptation, bloom and atmosphere off, exposure pinned to zero bias in
	// manual mode, so the readback holds scene radiance instead of an
	// exposed image.
	void SetupCaptureComponentForHdr(USceneCaptureComponent2D* Comp)
	{
		ResetCaptureComponent(Comp);
		Comp->ShowFlags.SetPostProcessing(false);
		Comp->ShowFlags.SetTonemapper(false);
		Comp->ShowFlags.SetEyeAdaptation(false);
		Comp->ShowFlags.SetBloom(false);
		Comp->ShowFlags.SetFog(false);
		Comp->ShowFlags.SetVolumetricFog(false);
		Comp->ShowFlags.SetAtmosphere(false);
		Comp->ShowFlags.SetLighting(true);
		Comp->ShowFlags.SetGlobalIllumination(true);
		Comp->PostProcessSettings.bOverride_AutoExposureBias = true;
		Comp->PostProcessSettings.AutoExposureBias = 0.0f;
		Comp->PostProcessSettings.bOverride_AutoExposureMethod = true;
		Comp->PostProcessSettings.AutoExposureMethod = EAutoExposureMethod::AEM_Manual;
		Comp->PostProcessSettings.bOverride_AutoExposureApplyPhysicalCameraExposure = true;
		Comp->PostProcessSettings.AutoExposureApplyPhysicalCameraExposure = false;
	}

	// Reads the render target as linear float pixels and writes an EXR
	// (SaveImageAutoFormat routes float formats to EXR by extension).
	// PNG cannot hold HDR radiance, world-unit depth or negative normal
	// channels; the float EXR does.
	bool WriteCaptureExr(UTextureRenderTarget2D* RT, int32 Width, int32 Height, const FString& AbsPath, FString& OutError)
	{
		FTextureRenderTargetResource* RTResource = RT->GameThread_GetRenderTargetResource();
		if (!RTResource)
		{
			OutError = TEXT("Render target has no game-thread resource");
			return false;
		}
		TArray<FLinearColor> Pixels;
		if (!RTResource->ReadLinearColorPixels(Pixels))
		{
			OutError = TEXT("Linear float readback of the render target failed");
			return false;
		}
		if (Pixels.Num() < (int64)Width * Height)
		{
			OutError = FString::Printf(TEXT("Read back %d pixels, expected %d"), Pixels.Num(), Width * Height);
			return false;
		}
		FImage Image;
		Image.Init(Width, Height, ERawImageFormat::RGBA32F, EGammaSpace::Linear);
		FMemory::Memcpy(Image.RawData.GetData(), Pixels.GetData(), (int64)Width * Height * sizeof(FLinearColor));
		if (!FImageUtils::SaveImageAutoFormat(*AbsPath, Image))
		{
			OutError = FString::Printf(TEXT("Failed to encode %s"), *AbsPath);
			return false;
		}
		return true;
	}

	// Normalizes the output path to the requested format's extension, so a
	// request for EXR never lands in a .png the caller happened to type.
	FString CapturePathWithExtension(const FString& OutputPath, const TCHAR* Extension)
	{
		FString AbsPath = OutputPath;
		if (FPaths::IsRelative(AbsPath))
		{
			AbsPath = FPaths::Combine(FPaths::ProjectDir(), AbsPath);
		}
		FString Name = FPaths::GetCleanFilename(AbsPath);
		if (Name.EndsWith(TEXT(".png"), ESearchCase::IgnoreCase) || Name.EndsWith(TEXT(".exr"), ESearchCase::IgnoreCase))
		{
			Name.LeftChopInline(4);
		}
		Name += Extension;
		FString Dir = FPaths::GetPath(AbsPath);
		return Dir.IsEmpty() ? Name : (Dir / Name);
	}

	// One camera pose of a capture_sequence_frames view.
	struct FCaptureSeqView
	{
		FVector Location;
		FRotator Rotation;
		double Fov = 90.0;
	};
}

// Headless scene capture via SceneCapture2D. Works unfocused and in PIE.
// captureSource picks what the frame holds (ldr tonemapped color by default,
// hdr linear radiance, depth in world units, normal, base_color), projection
// switches the camera to orthographic with a fixed orthoWidth, and format
// picks png (8-bit sRGB) or exr (linear float). Sources whose values PNG
// cannot hold are refused with an EXR pointer rather than written clipped.
TSharedPtr<FJsonValue> FEditorHandlers::CaptureScenePng(const TSharedPtr<FJsonObject>& Params)
{
	// Parameter validation runs before the world is resolved so a bad request
	// is refused on its own terms. The automated capture tests run under
	// -nullrhi with no renderable RHI, so they must never reach the capture
	// path - validation-only answers are what keeps that true.
	FString OutputPath;
	if (auto Err = RequireString(Params, TEXT("outputPath"), OutputPath)) return Err;

	const FString SourceName = OptionalString(Params, TEXT("captureSource"), TEXT("ldr"));
	const FCaptureSourceDesc* SourceDesc = FindCaptureSource(SourceName);
	if (!SourceDesc)
	{
		return MCPError(FString::Printf(
			TEXT("Unknown captureSource '%s'; valid values: ldr, hdr, depth, normal, base_color"),
			*SourceName));
	}

	const FString FormatName = OptionalString(Params, TEXT("format"),
		SourceDesc->bNeedsFloatTarget ? TEXT("exr") : TEXT("png"));
	const bool bPng = FormatName.Equals(TEXT("png"), ESearchCase::IgnoreCase);
	const bool bExr = FormatName.Equals(TEXT("exr"), ESearchCase::IgnoreCase);
	if (!bPng && !bExr)
	{
		return MCPError(FString::Printf(TEXT("Unknown format '%s'; valid values: png, exr"), *FormatName));
	}
	if (bPng && SourceDesc->bNeedsFloatTarget)
	{
		return MCPError(FString::Printf(
			TEXT("captureSource '%s' holds values an 8-bit PNG cannot represent and would be silently clipped; use format \"exr\""),
			*SourceName));
	}

	const FString ProjectionName = OptionalString(Params, TEXT("projection"), TEXT("perspective"));
	const bool bOrtho = ProjectionName.Equals(TEXT("orthographic"), ESearchCase::IgnoreCase);
	if (!bOrtho && !ProjectionName.Equals(TEXT("perspective"), ESearchCase::IgnoreCase))
	{
		return MCPError(FString::Printf(
			TEXT("Unknown projection '%s'; valid values: perspective, orthographic"), *ProjectionName));
	}
	// The engine default orthographic width for 2D captures (DEFAULT_ORTHOWIDTH).
	double OrthoWidth = 1536.0;
	if (Params->TryGetNumberField(TEXT("orthoWidth"), OrthoWidth) &&
		(OrthoWidth <= 0.0 || OrthoWidth > 1.0e7))
	{
		return MCPError(FString::Printf(
			TEXT("orthoWidth must be greater than 0 (got %s)"), *FString::SanitizeFloat(OrthoWidth)));
	}

	// #599: allow capturing the PIE world (not just the editor world) so a
	// framed shot reflects the running game.
	const FString WorldScope = OptionalString(Params, TEXT("world"), TEXT("editor"));
	UWorld* World = ResolveWorldFromParams(Params, *WorldScope);
	if (!World) return MCPError(FString::Printf(TEXT("World not available for scope '%s'"), *WorldScope));

	// Resolution
	int32 Width = OptionalInt(Params, TEXT("width"), 1280);
	int32 Height = OptionalInt(Params, TEXT("height"), 720);
	Width = FMath::Clamp(Width, 16, 8192);
	Height = FMath::Clamp(Height, 16, 8192);

	const double Fov = OptionalNumber(Params, TEXT("fov"), 90.0);

	FVector Location = OptionalVec3(Params, TEXT("location"));
	FRotator Rotation = OptionalRotator(Params, TEXT("rotation"));

	// #599: focusActorLabel frames the capture on a specific actor by computing
	// a camera position from the actor's bounds and looking at its center.
	const FString FocusLabel = OptionalString(Params, TEXT("focusActorLabel"));
	if (!FocusLabel.IsEmpty())
	{
		AActor* Focus = FindActorByLabelNameOrPath(World, FocusLabel);
		if (!Focus) return MCPError(FString::Printf(TEXT("focusActorLabel not found: %s"), *FocusLabel));
		FVector Origin, Extent;
		Focus->GetActorBounds(false, Origin, Extent);
		const double Radius = FMath::Max(Extent.Size(), 50.0);
		// Distance so the bounds fill the frame at the given FOV, with margin.
		const double Distance = (Radius / FMath::Tan(FMath::DegreesToRadians(Fov * 0.5))) * OptionalNumber(Params, TEXT("focusMargin"), 1.5);
		// Default framing direction (front-ish, slightly above); overridable.
		FVector Dir = OptionalVec3(Params, TEXT("focusDirection"), FVector(-1.0, -1.0, 0.6));
		if (!Dir.Normalize()) Dir = FVector(-1, -1, 0.6).GetSafeNormal();
		Location = Origin + Dir * Distance;
		Rotation = (Origin - Location).Rotation();
	}

	// Find or spawn the reusable capture actor.
	static const FString CaptureLabel = TEXT("__ClaudeSceneCapture");
	ASceneCapture2D* CaptureActor = nullptr;
	for (TActorIterator<ASceneCapture2D> It(World); It; ++It)
	{
		if (It->GetActorLabel() == CaptureLabel)
		{
			CaptureActor = *It;
			break;
		}
	}
	if (!CaptureActor)
	{
		FActorSpawnParameters SpawnParams;
		SpawnParams.ObjectFlags |= RF_Transient;
		CaptureActor = World->SpawnActor<ASceneCapture2D>(ASceneCapture2D::StaticClass(), Location, Rotation, SpawnParams);
		if (!CaptureActor) return MCPError(TEXT("Failed to spawn SceneCapture2D actor"));
		CaptureActor->SetActorLabel(CaptureLabel);
		CaptureActor->SetActorHiddenInGame(true);
	}
	CaptureActor->SetActorLocationAndRotation(Location, Rotation);

	USceneCaptureComponent2D* Comp = CaptureActor->GetCaptureComponent2D();
	if (!Comp) return MCPError(TEXT("SceneCapture2D has no capture component"));
	Comp->FOVAngle = (float)Fov;
	Comp->CaptureSource = SourceDesc->Source;
	Comp->bCaptureEveryFrame = false;
	Comp->bCaptureOnMovement = false;
	Comp->bAlwaysPersistRenderingState = true;
	Comp->ProjectionType = bOrtho ? ECameraProjectionMode::Orthographic : ECameraProjectionMode::Perspective;
	Comp->OrthoWidth = (float)OrthoWidth;
	if (SourceDesc->Source == ESceneCaptureSource::SCS_FinalColorHDR)
	{
		SetupCaptureComponentForHdr(Comp);
	}
	else
	{
		ResetCaptureComponent(Comp);
	}

	// 32-bit target for depth: half-float world-unit distances quantize past
	// ~650 m; radiance and normals fit a 16-bit target comfortably.
	ETextureRenderTargetFormat RTFormat = ETextureRenderTargetFormat::RTF_RGBA8_SRGB;
	if (bExr)
	{
		RTFormat = SourceDesc->Source == ESceneCaptureSource::SCS_SceneDepth
			? ETextureRenderTargetFormat::RTF_RGBA32f
			: ETextureRenderTargetFormat::RTF_RGBA16f;
	}

	// Transient render target
	UTextureRenderTarget2D* RT = UKismetRenderingLibrary::CreateRenderTarget2D(
		World, Width, Height, RTFormat, FLinearColor::Black, false);
	if (!RT) return MCPError(TEXT("Failed to create RenderTarget2D"));
	Comp->TextureTarget = RT;

	// #662: force-stream all textures to full resolution and flush the render
	// thread so the capture is a complete, resident frame rather than the
	// unloaded-texture checker or a stale cached image. Double-capture ensures
	// streamed mips that arrive after the first pass are present in the second.
	const bool bFullyLoadTextures = OptionalBool(Params, TEXT("fullyLoadTextures"), true);
	if (bFullyLoadTextures)
	{
		IStreamingManager::Get().StreamAllResources(0.0f);
		FlushRenderingCommands();
		Comp->CaptureScene();
		FlushRenderingCommands();
	}
	Comp->CaptureScene();
	FlushRenderingCommands();

	const FString AbsPath = CapturePathWithExtension(OutputPath, bExr ? TEXT(".exr") : TEXT(".png"));
	const FString OutDir = FPaths::GetPath(AbsPath);
	const FString OutName = FPaths::GetCleanFilename(AbsPath);
	IFileManager::Get().MakeDirectory(*OutDir, /*Tree*/ true);

	if (bExr)
	{
		FString SaveError;
		if (!WriteCaptureExr(RT, Width, Height, AbsPath, SaveError))
		{
			return MCPError(SaveError);
		}
	}
	else
	{
		UKismetRenderingLibrary::ExportRenderTarget(World, RT, OutDir, OutName);
	}

	const int64 Size = IFileManager::Get().FileSize(*AbsPath);
	if (Size < 0)
	{
		return MCPError(FString::Printf(TEXT("Export did not produce a file at %s"), *AbsPath));
	}

	auto Result = MCPSuccess();
	Result->SetStringField(TEXT("path"), AbsPath);
	Result->SetNumberField(TEXT("width"), Width);
	Result->SetNumberField(TEXT("height"), Height);
	Result->SetNumberField(TEXT("sizeBytes"), (double)Size);
	Result->SetStringField(TEXT("actorLabel"), CaptureLabel);
	Result->SetStringField(TEXT("captureSource"), SourceDesc->Name);
	Result->SetStringField(TEXT("projection"), bOrtho ? TEXT("orthographic") : TEXT("perspective"));
	Result->SetStringField(TEXT("format"), bExr ? TEXT("exr") : TEXT("png"));
	return MCPResult(Result);
}

// Renders one frame per camera view of a non-PIE world in a single call: the
// handler blocks the game thread while it renders, which is only safe where
// the editor is not simultaneously ticking the captured world. Frame series
// of a running PIE belong to a pie session instead. Each view writes
// <prefix>_NNN.png into outputDir.
TSharedPtr<FJsonValue> FEditorHandlers::CaptureSequenceFrames(const TSharedPtr<FJsonObject>& Params)
{
	// Parameter validation runs before the world scope is even looked at, so
	// a bad request is refused on its own terms and the render path is
	// unreachable for one.
	const TArray<TSharedPtr<FJsonValue>>* ViewsArray = nullptr;
	if (!Params->TryGetArrayField(TEXT("views"), ViewsArray) || !ViewsArray || ViewsArray->Num() == 0)
	{
		return MCPError(TEXT("views is required: a non-empty array of {location {x,y,z}, rotation? {pitch,yaw,roll}, fov?}"));
	}

	// Every view is a full render on the game thread inside one call, so the
	// series length is capped and extra entries are dropped.
	constexpr int32 MaxViews = 32;
	const int32 RequestedViews = ViewsArray->Num();
	const int32 ViewCount = FMath::Min(RequestedViews, MaxViews);

	TArray<FCaptureSeqView> Views;
	Views.Reserve(ViewCount);
	for (int32 Index = 0; Index < ViewCount; ++Index)
	{
		const TSharedPtr<FJsonValue>& Entry = (*ViewsArray)[Index];
		if (!Entry.IsValid() || Entry->Type != EJson::Object)
		{
			return MCPError(FString::Printf(TEXT("views[%d] must be an object with location {x,y,z}"), Index));
		}
		const TSharedPtr<FJsonObject> ViewObj = Entry->AsObject();
		FCaptureSeqView View;
		if (const TSharedPtr<FJsonValue> Err = RequireVec3(ViewObj, TEXT("location"), View.Location))
		{
			FString Reason;
			Err->AsObject()->TryGetStringField(TEXT("error"), Reason);
			return MCPError(FString::Printf(TEXT("views[%d] needs a location {x,y,z}: %s"), Index, *Reason));
		}
		View.Rotation = OptionalRotator(ViewObj, TEXT("rotation"));
		View.Fov = 90.0;
		ViewObj->TryGetNumberField(TEXT("fov"), View.Fov);
		View.Fov = FMath::Clamp(View.Fov, 1.0, 360.0);
		Views.Add(View);
	}

	FString OutputDir;
	if (auto Err = RequireString(Params, TEXT("outputDir"), OutputDir)) return Err;
	if (FPaths::IsRelative(OutputDir))
	{
		OutputDir = FPaths::Combine(FPaths::ProjectDir(), OutputDir);
	}

	int32 Width = FMath::Clamp(OptionalInt(Params, TEXT("width"), 1280), 16, 8192);
	int32 Height = FMath::Clamp(OptionalInt(Params, TEXT("height"), 720), 16, 8192);
	const FString FilenamePrefix = OptionalString(Params, TEXT("filenamePrefix"), TEXT("frame"));

	// A synchronous frame series only works outside PIE: the handler blocks
	// the game thread while it renders, which in PIE would stall a world the
	// editor is simultaneously ticking. Frame series of a running PIE belong
	// to a pie session instead.
	const FString WorldScope = OptionalString(Params, TEXT("world"), TEXT("editor"));
	const FString NonPieMessage = TEXT("capture_sequence_frames captures non-PIE worlds only; for a frame series of a running PIE use the pie session actions");
	if (WorldScope.Equals(TEXT("pie"), ESearchCase::IgnoreCase) || WorldScope.Equals(TEXT("game"), ESearchCase::IgnoreCase))
	{
		return MCPError(NonPieMessage);
	}

	UWorld* World = ResolveWorldFromParams(Params, TEXT("editor"));
	if (!World)
	{
		return MCPError(FString::Printf(TEXT("World not available for scope '%s'"), *WorldScope));
	}
	if (World->WorldType == EWorldType::PIE)
	{
		return MCPError(NonPieMessage);
	}

	IFileManager::Get().MakeDirectory(*OutputDir, /*Tree*/ true);

	// Same stale-frame guard as capture_scene_png: stream every texture to
	// full resolution once, up front, so no frame renders the unloaded
	// checker or a cached partial mip.
	if (OptionalBool(Params, TEXT("fullyLoadTextures"), true))
	{
		IStreamingManager::Get().StreamAllResources(0.0f);
		FlushRenderingCommands();
	}

	UTextureRenderTarget2D* RT = UKismetRenderingLibrary::CreateRenderTarget2D(
		World, Width, Height, ETextureRenderTargetFormat::RTF_RGBA8_SRGB, FLinearColor::Black, false);
	if (!RT)
	{
		return MCPError(TEXT("Failed to create RenderTarget2D"));
	}

	// Transient capture component, registered for this call only - nothing is
	// left behind in the world. Adapted from Monolith's preview captures.
	USceneCaptureComponent2D* Capture = NewObject<USceneCaptureComponent2D>(GetTransientPackage(), NAME_None, RF_Transient);
	if (!Capture)
	{
		return MCPError(TEXT("Failed to create capture component"));
	}
	Capture->bTickInEditor = false;
	Capture->SetComponentTickEnabled(false);
	Capture->bCaptureEveryFrame = false;
	Capture->bCaptureOnMovement = false;
	Capture->bAlwaysPersistRenderingState = true;
	Capture->TextureTarget = RT;
	Capture->CaptureSource = ESceneCaptureSource::SCS_FinalColorLDR;
	Capture->ProjectionType = ECameraProjectionMode::Perspective;
	Capture->RegisterComponentWithWorld(World);

	TArray<TSharedPtr<FJsonValue>> Frames;
	int32 SavedFrames = 0;
	const double StartTime = FPlatformTime::Seconds();

	for (int32 Index = 0; Index < Views.Num(); ++Index)
	{
		const FCaptureSeqView& View = Views[Index];
		Capture->FOVAngle = (float)View.Fov;
		Capture->SetWorldLocationAndRotation(View.Location, View.Rotation);
		Capture->CaptureScene();
		FlushRenderingCommands();

		TSharedPtr<FJsonObject> Frame = MakeShared<FJsonObject>();
		Frame->SetNumberField(TEXT("index"), Index);
		const FString FramePath = OutputDir / FString::Printf(TEXT("%s_%03d.png"), *FilenamePrefix, Index);

		bool bSaved = false;
		if (FTextureRenderTargetResource* RTResource = RT->GameThread_GetRenderTargetResource())
		{
			TArray<FColor> Pixels;
			if (RTResource->ReadPixels(Pixels) && Pixels.Num() >= (int64)Width * Height)
			{
				// A scene capture leaves alpha at 0 where nothing wrote it, and
				// viewers then show the frame as fully transparent.
				for (FColor& Pixel : Pixels)
				{
					Pixel.A = 255;
				}
				FImage Image;
				Image.Init(Width, Height, ERawImageFormat::BGRA8, EGammaSpace::sRGB);
				FMemory::Memcpy(Image.RawData.GetData(), Pixels.GetData(), (int64)Width * Height * sizeof(FColor));
				bSaved = FImageUtils::SaveImageAutoFormat(*FramePath, Image);
			}
		}
		if (bSaved)
		{
			++SavedFrames;
			Frame->SetStringField(TEXT("path"), FramePath);
			Frame->SetNumberField(TEXT("sizeBytes"), (double)IFileManager::Get().FileSize(*FramePath));
		}
		else
		{
			Frame->SetStringField(TEXT("error"), TEXT("Frame readback or PNG write failed"));
		}
		Frames.Add(MakeShared<FJsonValueObject>(Frame));
	}

	Capture->TextureTarget = nullptr;
	Capture->UnregisterComponent();

	auto Result = MCPSuccess();
	Result->SetNumberField(TEXT("count"), SavedFrames);
	Result->SetNumberField(TEXT("requestedViews"), RequestedViews);
	Result->SetStringField(TEXT("outputDir"), OutputDir);
	Result->SetNumberField(TEXT("elapsedMs"), (FPlatformTime::Seconds() - StartTime) * 1000.0);
	Result->SetArrayField(TEXT("frames"), Frames);
	if (SavedFrames < Views.Num())
	{
		Result->SetBoolField(TEXT("success"), false);
		Result->SetStringField(TEXT("error"),
			FString::Printf(TEXT("%d of %d frames failed to save"), Views.Num() - SavedFrames, Views.Num()));
	}
	return MCPResult(Result);
}
