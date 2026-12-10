// Coverage for capture parameter validation, not for pixel output: the
// -nullrhi test run cannot render, so every case here must be answerable
// before any render target exists.
//
// capture_scene_png must reject capture sources that an 8-bit PNG cannot hold
// (hdr, depth, normal) with an error that names EXR, rather than writing a
// silently clipped image, and must reject unknown sources, formats and
// projections by name. capture_sequence_frames must validate its view list
// (non-empty, every view carries a location) and its output directory before
// it touches a world, and must refuse PIE worlds outright.
//
// Every request also sets world:"pie" while no PIE runs: validation is
// ordered before world resolution, so a failing case surfaces its own reason.
// A handler without that ordering instead fails at world resolution, which
// keeps the red run assertion-shaped without ever reaching the render path.

#if WITH_DEV_AUTOMATION_TESTS

#include "Handlers/EditorHandlers.h"
#include "HandlerRegistry.h"
#include "MaterialTestFixture.h"
#include "Misc/AutomationTest.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"

namespace
{
	TSharedPtr<FJsonObject> MakeCaptureRequest()
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		// Validation must run before world resolution, so the PIE scope (with
		// no PIE running) is never looked at on a request that fails params.
		Request->SetStringField(TEXT("world"), TEXT("pie"));
		return Request;
	}

	// Runs one capture action and asserts it answered with a non-empty error.
	void ExpectValidationError(FAutomationTestBase* Test, FMCPHandlerRegistry& Registry,
		const TCHAR* Method, const TSharedPtr<FJsonObject>& Request, const TCHAR* ExpectSubstring)
	{
		const TSharedPtr<FJsonObject> Response = MaterialTestActions::RunAction(Test, Registry, Method, Request);
		if (!Response)
		{
			return;
		}
		Test->TestFalse(FString::Printf(TEXT("%s rejects the bad params"), Method),
			MaterialTestActions::SuccessFlag(Response));
		FString Error;
		Test->TestTrue(FString::Printf(TEXT("%s error names a reason"), Method),
			Response->TryGetStringField(TEXT("error"), Error) && !Error.IsEmpty());
		if (!Error.IsEmpty())
		{
			const FString Expected(ExpectSubstring);
			Test->TestTrue(FString::Printf(TEXT("%s error mentions '%s' (got: %s)"),
					Method, *Expected, *Error),
				Error.Contains(ExpectSubstring));
		}
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCaptureSourceFormatValidationTest,
	"UE.MCP.Editor.Capture.SourceFormatValidation",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCaptureSourceFormatValidationTest::RunTest(const FString& Parameters)
{
	FMCPHandlerRegistry Registry;
	FEditorHandlers::RegisterHandlers(Registry);

	auto MakeSourceFormatRequest = [this](const TCHAR* CaptureSource, const TCHAR* Format) -> TSharedPtr<FJsonObject>
	{
		TSharedPtr<FJsonObject> Request = MakeCaptureRequest();
		Request->SetStringField(TEXT("outputPath"), TEXT("Saved/Screenshots/__uemcp_capture_validation.png"));
		if (CaptureSource)
		{
			Request->SetStringField(TEXT("captureSource"), CaptureSource);
		}
		if (Format)
		{
			Request->SetStringField(TEXT("format"), Format);
		}
		return Request;
	};

	// Sources beyond what 8-bit PNG can hold must be refused with an EXR
	// pointer, not saved as a silently clipped LDR image.
	ExpectValidationError(this, Registry, TEXT("capture_scene_png"),
		MakeSourceFormatRequest(TEXT("depth"), TEXT("png")), TEXT("exr"));
	ExpectValidationError(this, Registry, TEXT("capture_scene_png"),
		MakeSourceFormatRequest(TEXT("hdr"), TEXT("png")), TEXT("exr"));
	ExpectValidationError(this, Registry, TEXT("capture_scene_png"),
		MakeSourceFormatRequest(TEXT("normal"), TEXT("png")), TEXT("exr"));

	// Unknown enum values are refused by name, listing what is valid.
	ExpectValidationError(this, Registry, TEXT("capture_scene_png"),
		MakeSourceFormatRequest(TEXT("banana"), nullptr), TEXT("base_color"));
	ExpectValidationError(this, Registry, TEXT("capture_scene_png"),
		MakeSourceFormatRequest(TEXT("ldr"), TEXT("jpg")), TEXT("png"));

	// outputPath is required and is checked before anything else.
	ExpectValidationError(this, Registry, TEXT("capture_scene_png"),
		MakeCaptureRequest(), TEXT("outputPath"));

	TSharedPtr<FJsonObject> Request = MakeSourceFormatRequest(TEXT("ldr"), nullptr);
	Request->SetStringField(TEXT("projection"), TEXT("fisheye"));
	ExpectValidationError(this, Registry, TEXT("capture_scene_png"), Request, TEXT("orthographic"));

	Request = MakeSourceFormatRequest(TEXT("ldr"), nullptr);
	Request->SetStringField(TEXT("projection"), TEXT("orthographic"));
	Request->SetNumberField(TEXT("orthoWidth"), 0.0);
	ExpectValidationError(this, Registry, TEXT("capture_scene_png"), Request, TEXT("orthoWidth"));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FCaptureSequenceValidationTest,
	"UE.MCP.Editor.Capture.SequenceValidation",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCaptureSequenceValidationTest::RunTest(const FString& Parameters)
{
	FMCPHandlerRegistry Registry;
	FEditorHandlers::RegisterHandlers(Registry);

	// One valid view, for requests that test the other parameters.
	auto MakeOneView = []() -> TArray<TSharedPtr<FJsonValue>>
	{
		TSharedPtr<FJsonObject> View = MakeShared<FJsonObject>();
		TSharedPtr<FJsonObject> Location = MakeShared<FJsonObject>();
		Location->SetNumberField(TEXT("x"), 0.0);
		Location->SetNumberField(TEXT("y"), 0.0);
		Location->SetNumberField(TEXT("z"), 100.0);
		View->SetObjectField(TEXT("location"), Location);
		TArray<TSharedPtr<FJsonValue>> Views;
		Views.Add(MakeShared<FJsonValueObject>(View));
		return Views;
	};

	TSharedPtr<FJsonObject> Request = MakeCaptureRequest();
	ExpectValidationError(this, Registry, TEXT("capture_sequence_frames"), Request, TEXT("views"));

	Request = MakeCaptureRequest();
	Request->SetArrayField(TEXT("views"), {});
	ExpectValidationError(this, Registry, TEXT("capture_sequence_frames"), Request, TEXT("views"));

	// A view without a location is refused with the view's index.
	Request = MakeCaptureRequest();
	TSharedPtr<FJsonObject> NoLocation = MakeShared<FJsonObject>();
	NoLocation->SetObjectField(TEXT("rotation"), MakeShared<FJsonObject>());
	TArray<TSharedPtr<FJsonValue>> Views;
	Views.Add(MakeShared<FJsonValueObject>(NoLocation));
	Request->SetArrayField(TEXT("views"), Views);
	ExpectValidationError(this, Registry, TEXT("capture_sequence_frames"), Request, TEXT("location"));

	// Same, with the broken view second, so the index is visible in the error.
	Request = MakeCaptureRequest();
	Views = MakeOneView();
	Views.Add(MakeShared<FJsonValueObject>(MakeShared<FJsonObject>()));
	Request->SetArrayField(TEXT("views"), Views);
	ExpectValidationError(this, Registry, TEXT("capture_sequence_frames"), Request, TEXT("1"));

	// PIE is refused outright: a synchronous frame series is a non-PIE tool.
	Request = MakeCaptureRequest();
	Request->SetArrayField(TEXT("views"), MakeOneView());
	Request->SetStringField(TEXT("outputDir"), TEXT("Saved/Screenshots/__uemcp_capture_sequence"));
	Request->SetStringField(TEXT("world"), TEXT("pie"));
	ExpectValidationError(this, Registry, TEXT("capture_sequence_frames"), Request, TEXT("PIE"));

	Request = MakeCaptureRequest();
	Request->SetArrayField(TEXT("views"), MakeOneView());
	ExpectValidationError(this, Registry, TEXT("capture_sequence_frames"), Request, TEXT("outputDir"));

	return true;
}

#endif
