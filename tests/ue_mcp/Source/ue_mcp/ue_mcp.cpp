#include "ue_mcp.h"
#include "Modules/ModuleManager.h"

#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMCPFixtureFrames, "BridgeFixture.Frames",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FMCPFixtureFrames::RunTest(const FString& Parameters)
{
    const uint64 Start = GFrameCounter;
    ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([Start]()
    {
        return GFrameCounter >= Start + 2;
    }));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMCPFixtureSlow, "BridgeFixture.Slow",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FMCPFixtureSlow::RunTest(const FString& Parameters)
{
    if (FParse::Param(FCommandLine::Get(), TEXT("MCPFixtureSlow")))
    {
        const double Until = FPlatformTime::Seconds() + 8.0;
        ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([Until]()
        {
            return FPlatformTime::Seconds() >= Until;
        }));
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMCPFixtureError, "BridgeFixture.Error",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FMCPFixtureError::RunTest(const FString& Parameters)
{
    if (FParse::Param(FCommandLine::Get(), TEXT("MCPFixtureFail")))
    {
        AddError(TEXT("Intentional fixture error"));
    }
    return true;
}
#endif

IMPLEMENT_PRIMARY_GAME_MODULE( FDefaultGameModuleImpl, ue_mcp, "ue_mcp" );
