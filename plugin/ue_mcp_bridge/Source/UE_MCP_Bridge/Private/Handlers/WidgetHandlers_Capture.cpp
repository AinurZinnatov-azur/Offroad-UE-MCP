#include "WidgetHandlers.h"
#include "HandlerRegistry.h"
#include "HandlerUtils.h"

#include "Blueprint/WidgetBlueprintGeneratedClass.h"
#include "Blueprint/WidgetTree.h"
#include "Components/Widget.h"
#include "ContentStreaming.h"
#include "EditorScriptingUtilities/Public/EditorAssetLibrary.h"
#include "Engine/Texture.h"
#include "Styling/SlateBrush.h"
#include "Engine/TextureDefines.h"
#include "Engine/TextureRenderTarget2D.h"
#include "IImageWrapper.h"
#include "IImageWrapperModule.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "RHITypes.h"
#include "RenderDeferredCleanup.h"
#include "RenderingThread.h"
#include "Slate/WidgetRenderer.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"
#include "WidgetBlueprint.h"
#include "Widgets/SWidget.h"

/*
 * capture_widget renders a WidgetBlueprint off-screen into a render target this
 * handler owns. It deliberately does NOT go through FSlateApplication::TakeScreenshot,
 * which forces a redraw of a live window and reads that window's back buffer
 * (SlateApplication.cpp: PrepareToTakeScreenshot + PrivateDrawWindows) - that path
 * depends on window state and has been observed to hit the RHI format assert
 * check(GPixelFormats[Format].PlatformFormat == TextureDesc.Format). Here the
 * texture format is ours, so no window and no back buffer is involved: an
 * unfocused or minimised editor renders exactly the same.
 */

namespace
{
	constexpr int32 MCPWidgetCaptureMinSize = 8;
	constexpr int32 MCPWidgetCaptureMaxSize = 8192;
	constexpr int32 MCPWidgetCaptureFallbackWidth = 1920;
	constexpr int32 MCPWidgetCaptureFallbackHeight = 1080;

	/*
	 * The first pass populates the font atlas and asks the streamer for the
	 * textures the widget draws; a single pass yields a frame with no text, and
	 * one without the streaming wait yields a streamed texture at its lowest mip
	 * (T_Shield, neverStream=false, came out as a flat grey square).
	 */
	constexpr int32 MCPWidgetCapturePassCount = 2;


	/*
	 * Textures a widget draws are streamed, and an off-screen render gives the
	 * streamer no on-screen size to work from: it keeps a low mip, which shows up
	 * as a flat block (T_Shield) or a blurred icon. Blocking on the streamer is not
	 * enough - the mips have to be requested as resident first. So collect every
	 * texture referenced by a brush anywhere in the tree, including brushes nested
	 * inside style structs (FButtonStyle, FSliderStyle and friends).
	 */
	void MCPCollectBrushTextures(const UStruct* Struct, const void* Data, TSet<UTexture*>& OutTextures, int32 Depth = 0)
	{
		constexpr int32 MaxStructDepth = 5;
		if (!Struct || !Data || Depth > MaxStructDepth)
		{
			return;
		}
		for (TFieldIterator<FProperty> It(Struct); It; ++It)
		{
			FStructProperty* StructProp = CastField<FStructProperty>(*It);
			if (!StructProp)
			{
				continue;
			}
			const void* Inner = StructProp->ContainerPtrToValuePtr<void>(Data);
			if (StructProp->Struct == FSlateBrush::StaticStruct())
			{
				const FSlateBrush* Brush = static_cast<const FSlateBrush*>(Inner);
				if (UTexture* Texture = Cast<UTexture>(Brush->GetResourceObject()))
				{
					OutTextures.Add(Texture);
				}
				continue;
			}
			MCPCollectBrushTextures(StructProp->Struct, Inner, OutTextures, Depth + 1);
		}
	}

	/* Releases the Slate wrapper and the render target on every exit path. */
	struct FMCPWidgetCaptureScope
	{
		TStrongObjectPtr<UWidgetTree> Tree;
		TSharedPtr<SWidget> Slate;
		TStrongObjectPtr<UTextureRenderTarget2D> RenderTarget;
		FWidgetRenderer* Renderer = nullptr;

		~FMCPWidgetCaptureScope()
		{
			Slate.Reset();
			if (Tree.IsValid() && Tree->RootWidget)
			{
				Tree->RootWidget->ReleaseSlateResources(true);
			}
			if (Renderer)
			{
				BeginCleanup(Renderer);
			}
			RenderTarget.Reset();
			Tree.Reset();
		}
	};
}

TSharedPtr<FJsonValue> FWidgetHandlers::CaptureWidget(const TSharedPtr<FJsonObject>& Params)
{
	FString AssetPath;
	if (auto Err = RequireStringAlt(Params, TEXT("assetPath"), TEXT("path"), AssetPath)) return Err;

	UObject* LoadedAsset = UEditorAssetLibrary::LoadAsset(AssetPath);
	if (!LoadedAsset)
	{
		return MCPError(FString::Printf(TEXT("Failed to load asset at '%s'"), *AssetPath));
	}
	UWidgetBlueprint* WidgetBP = Cast<UWidgetBlueprint>(LoadedAsset);
	if (!WidgetBP)
	{
		return MCPError(FString::Printf(
			TEXT("Asset '%s' is a %s, not a WidgetBlueprint - capture renders UMG assets"),
			*AssetPath,
			*LoadedAsset->GetClass()->GetName()));
	}

	const double DpiScaleParam = OptionalNumber(Params, TEXT("dpiScale"), 1.0);
	if (DpiScaleParam <= 0.0)
	{
		return MCPError(TEXT("'dpiScale' must be greater than zero"));
	}
	const float DpiScale = static_cast<float>(DpiScaleParam);

	const bool bHasWidth = Params->HasField(TEXT("width"));
	const bool bHasHeight = Params->HasField(TEXT("height"));
	if (bHasWidth != bHasHeight)
	{
		return MCPError(TEXT("'width' and 'height' go together - pass both or neither"));
	}

	// WidgetTree is the designer's own tree (UBaseWidgetBlueprint::WidgetTree); the
	// generated class keeps an archetype copy, which is the fallback for an asset
	// whose blueprint-side tree was not loaded.
	UWidgetTree* SourceTree = WidgetBP->WidgetTree;
	if (!SourceTree || !SourceTree->RootWidget)
	{
		if (UWidgetBlueprintGeneratedClass* GenClass = Cast<UWidgetBlueprintGeneratedClass>(WidgetBP->GeneratedClass))
		{
			SourceTree = GenClass->GetWidgetTreeArchetype();
		}
	}
	if (!SourceTree || !SourceTree->RootWidget)
	{
		return MCPError(FString::Printf(
			TEXT("WidgetBlueprint '%s' has no layout to render - its widget tree is empty"),
			*AssetPath));
	}

	FMCPWidgetCaptureScope Scope;

	// Render a duplicate: TakeWidget() on the asset's own tree leaves a Slate
	// wrapper bound to the asset's widgets, and the designer paints from that.
	Scope.Tree.Reset(DuplicateObject<UWidgetTree>(SourceTree, GetTransientPackage()));
	if (!Scope.Tree.IsValid() || !Scope.Tree->RootWidget)
	{
		return MCPError(TEXT("Could not duplicate the widget tree for rendering"));
	}

	/*
	 * Mark the duplicate as design time, as the UMG designer marks its preview
	 * (FWidgetBlueprintEditor::GetCurrentDesignerFlags). Without it every UserWidget
	 * nested in the tree runs its runtime NativeConstruct on TakeWidget
	 * (UUserWidget::OnWidgetRebuilt) inside a transient package with no world and
	 * no game instance, and a widget that reads its game instance there takes the
	 * editor down. Panels hand the flag to their children, UUserWidget::Initialize
	 * to the widgets it instances.
	 */
	Scope.Tree->RootWidget->SetDesignerFlags(EWidgetDesignFlags::Designing);

	TSharedRef<SWidget> SlateWidget = Scope.Tree->RootWidget->TakeWidget();
	Scope.Slate = SlateWidget;
	SlateWidget->SlatePrepass(DpiScale);

	FIntPoint Size = FIntPoint::ZeroValue;
	FString SizeSource;
	if (bHasWidth)
	{
		Size.X = OptionalInt(Params, TEXT("width"), 0);
		Size.Y = OptionalInt(Params, TEXT("height"), 0);
		SizeSource = TEXT("explicit");
		if (Size.X < MCPWidgetCaptureMinSize || Size.Y < MCPWidgetCaptureMinSize
			|| Size.X > MCPWidgetCaptureMaxSize || Size.Y > MCPWidgetCaptureMaxSize)
		{
			return MCPError(FString::Printf(
				TEXT("'width'/'height' must be between %d and %d, got %dx%d"),
				MCPWidgetCaptureMinSize,
				MCPWidgetCaptureMaxSize,
				Size.X,
				Size.Y));
		}
	}
	else
	{
		const FVector2D Desired = SlateWidget->GetDesiredSize();
		Size.X = FMath::RoundToInt(Desired.X);
		Size.Y = FMath::RoundToInt(Desired.Y);
		SizeSource = TEXT("desired");
		// A widget whose root fills its parent (full-screen HUDs) reports next to
		// nothing, so fall back rather than render a 0x0 target.
		if (Size.X < MCPWidgetCaptureMinSize || Size.Y < MCPWidgetCaptureMinSize)
		{
			Size.X = MCPWidgetCaptureFallbackWidth;
			Size.Y = MCPWidgetCaptureFallbackHeight;
			SizeSource = TEXT("fallback");
		}
		Size.X = FMath::Min(Size.X, MCPWidgetCaptureMaxSize);
		Size.Y = FMath::Min(Size.Y, MCPWidgetCaptureMaxSize);
	}

	const FVector2D DrawSize(Size.X, Size.Y);
	// Gamma belongs to the renderer, NOT to the target, and the pair is not
	// symmetric. The renderer's shader applies the display curve
	// (SlateRHIRenderingPolicy.cpp: DisplayGamma = bAllowGammaCorrection ? EngineGamma : 1),
	// which is the single conversion these pixels need. Asking CreateTargetFor for
	// gamma correction as well marks the target non-sRGB and the result comes back
	// converted twice. Measured on a 0.5 linear tint over a white texture:
	//   renderer on  + target on   -> 225 (twice)
	//   renderer off + target off  -> 128 (not at all)
	//   renderer on  + target off  -> 188, which is how UE shows 0.5 linear.
	// Cross-checked the texture path too: an sRGB texture drawn at white tint comes
	// back matching its exported pixels.
	Scope.Renderer = new FWidgetRenderer(/*bUseGammaCorrection=*/true, /*bInClearTarget=*/true);
	Scope.Renderer->SetIsPrepassNeeded(true);
	Scope.RenderTarget.Reset(FWidgetRenderer::CreateTargetFor(DrawSize, TF_Bilinear, /*bUseGammaCorrection=*/false));
	if (!Scope.RenderTarget.IsValid())
	{
		return MCPError(FString::Printf(TEXT("Could not create a %dx%d render target"), Size.X, Size.Y));
	}

	// Streamed brush textures are the reason a first capture used to show a flat
	// block where an icon belongs: an off-screen render gives the streamer no
	// on-screen size, so it keeps a low mip. Pin them resident, then keep drawing
	// and pumping the streamer until every one reports fully streamed in - one
	// round of pin-and-wait is not enough, because a texture the streamer has not
	// considered yet has no pending request for WaitForStreaming to wait on.
	TSet<UTexture*> BrushTextures;
	Scope.Tree->ForEachWidget([&BrushTextures](UWidget* Widget)
	{
		if (Widget)
		{
			MCPCollectBrushTextures(Widget->GetClass(), Widget, BrushTextures);
		}
	});
	constexpr float ForceResidentSeconds = 30.0f;
	for (UTexture* Texture : BrushTextures)
	{
		Texture->SetForceMipLevelsToBeResident(ForceResidentSeconds);
	}

	int32 TexturesPending = 0;
	int32 PassesDrawn = 0;
	for (UTexture* Texture : BrushTextures)
	{
		Texture->WaitForStreaming();
	}
	IStreamingManager::Get().StreamAllResources(0.0f);
	IStreamingManager::Get().BlockTillAllRequestsFinished();
	FlushRenderingCommands();

	/*
	 * Two rounds: draw, wait for the streamer, rebuild the widget, draw again.
	 * This covers a texture whose mips were not resident at build time.
	 *
	 * It does NOT cover a texture met for the first time in an editor session -
	 * that one renders from a low mip no matter what is done inside a single
	 * handler call (pinning mips, flushing the streamer, rebuilding the widget and
	 * ticking Slate were all measured and all failed). Only returning from the
	 * call and letting the editor complete a frame fixes it, so the server-side
	 * action calls this handler twice and keeps the second frame.
	 */
	constexpr int32 MCPWidgetCaptureRoundCount = 2;
	for (int32 Round = 0; Round < MCPWidgetCaptureRoundCount; ++Round)
	{
		if (Round > 0)
		{
			Scope.Slate.Reset();
			Scope.Tree->RootWidget->ReleaseSlateResources(true);
			FlushRenderingCommands();
			SlateWidget = Scope.Tree->RootWidget->TakeWidget();
			Scope.Slate = SlateWidget;
			SlateWidget->SlatePrepass(DpiScale);
		}
		for (int32 Pass = 0; Pass < MCPWidgetCapturePassCount; ++Pass)
		{
			Scope.Renderer->DrawWidget(Scope.RenderTarget.Get(), SlateWidget, DpiScale, DrawSize, /*DeltaTime=*/0.f);
			FlushRenderingCommands();
			++PassesDrawn;
		}
		IStreamingManager::Get().StreamAllResources(0.0f);
		IStreamingManager::Get().BlockTillAllRequestsFinished();
		for (UTexture* Texture : BrushTextures)
		{
			Texture->WaitForStreaming();
		}
		FlushRenderingCommands();
	}
	for (UTexture* Texture : BrushTextures)
	{
		if (!Texture->IsFullyStreamedIn())
		{
			++TexturesPending;
		}
	}

	FRenderTarget* TargetResource = Scope.RenderTarget->GameThread_GetRenderTargetResource();
	if (!TargetResource)
	{
		return MCPError(TEXT("Render target has no resource to read back"));
	}

	const int32 ExpectedPixels = Size.X * Size.Y;
	TArray<FColor> Pixels;
	// The shader already applied the curve, so the readback must not add one.
	// FReadSurfaceDataFlags defaults bLinearToGamma to true (RHITypes.h); it is a
	// no-op on an 8-bit target and the difference that matters should the
	// recommended colour format ever be float.
	FReadSurfaceDataFlags ReadFlags(RCM_UNorm);
	ReadFlags.SetLinearToGamma(false);
	if (!TargetResource->ReadPixels(Pixels, ReadFlags) || Pixels.Num() < ExpectedPixels)
	{
		return MCPError(FString::Printf(
			TEXT("Reading the render target back failed - expected %d pixels, got %d"),
			ExpectedPixels,
			Pixels.Num()));
	}

	// Match the existing Slate capture path, which writes opaque pixels unless asked otherwise.
	if (!OptionalBool(Params, TEXT("preserveAlpha"), false))
	{
		for (FColor& Pixel : Pixels)
		{
			Pixel.A = 255;
		}
	}

	FString Filename = OptionalString(Params, TEXT("filename"), FString());
	if (Filename.IsEmpty())
	{
		Filename = WidgetBP->GetName() + TEXT(".png");
	}
	if (!Filename.EndsWith(TEXT(".png")))
	{
		Filename += TEXT(".png");
	}
	FString FullPath = Filename;
	if (FPaths::IsRelative(FullPath))
	{
		FullPath = FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("Screenshots"), Filename);
	}

	IImageWrapperModule& ImageWrapperModule =
		FModuleManager::LoadModuleChecked<IImageWrapperModule>(FName("ImageWrapper"));
	TSharedPtr<IImageWrapper> PngWrapper = ImageWrapperModule.CreateImageWrapper(EImageFormat::PNG);
	if (!PngWrapper.IsValid()
		|| !PngWrapper->SetRaw(
			Pixels.GetData(),
			ExpectedPixels * sizeof(FColor),
			Size.X,
			Size.Y,
			ERGBFormat::BGRA,
			8))
	{
		return MCPError(TEXT("PNG encode failed"));
	}
	const TArray64<uint8> PngData = PngWrapper->GetCompressed(100);
	if (!FFileHelper::SaveArrayToFile(PngData, *FullPath))
	{
		return MCPError(FString::Printf(TEXT("Could not write %s"), *FullPath));
	}

	auto Result = MCPSuccess();
	Result->SetStringField(TEXT("filename"), FullPath);
	Result->SetStringField(TEXT("assetPath"), AssetPath);
	Result->SetNumberField(TEXT("width"), Size.X);
	Result->SetNumberField(TEXT("height"), Size.Y);
	Result->SetNumberField(TEXT("dpiScale"), DpiScale);
	Result->SetStringField(TEXT("sizeSource"), SizeSource);
	Result->SetNumberField(TEXT("brushTextures"), BrushTextures.Num());
	Result->SetNumberField(TEXT("renderPasses"), PassesDrawn);
	if (TexturesPending > 0)
	{
		// Say it rather than ship a quietly blurry image.
		Result->SetNumberField(TEXT("texturesNotResident"), TexturesPending);
		Result->SetStringField(
			TEXT("textureWarning"),
			FString::Printf(
				TEXT("%d brush texture(s) were still not fully streamed in after %d passes, so they may render at a lower mip."),
				TexturesPending,
				PassesDrawn));
	}
	Result->SetStringField(
		TEXT("note"),
		SizeSource == TEXT("fallback")
			? FString::Printf(
				TEXT("The widget's root reported no usable desired size, so %dx%d was substituted. Pass width/height to control the canvas."),
				MCPWidgetCaptureFallbackWidth,
				MCPWidgetCaptureFallbackHeight)
			: FString(TEXT("Off-screen render of the designer tree: bindings and Construct of this widget do not run, so texts are the authored defaults.")));
	return MCPResult(Result);
}
