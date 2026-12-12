# Build the isolated fixture against a pre-built Win64 source engine.
# Full-target UBT also schedules writes to the engine's shared module manifests.
$ErrorActionPreference = 'Stop'
$engine = Join-Path $env:UE_MCP_TEST_ENGINE_ROOT 'Engine'
$project = (Resolve-Path "$PSScriptRoot/../tests/ue_mcp/ue_mcp.uproject").Path
$bin = Join-Path (Split-Path $project) 'Binaries/Win64'
function Get-FixtureEngineId {
    $version = Get-Content "$engine/Binaries/Win64/UnrealEditor.version" -Raw | ConvertFrom-Json
    $manifest = Get-Content "$engine/Binaries/Win64/UnrealEditor.modules" -Raw | ConvertFrom-Json
    if ($version.MajorVersion -ne 5 -or $version.MinorVersion -ne 5 -or !$version.BuildId -or $version.BuildId -ne $manifest.BuildId) {
        throw 'Expected a built UE 5.5 editor with matching version and module manifests'
    }
    return $version.BuildId
}
$id = Get-FixtureEngineId
$modules = @('ue_mcp','UE_MCP_Bridge','UE_MCP_BridgeStatus')
$targets = $modules | ForEach-Object { "-Module=$_" }
& "$engine/Build/BatchFiles/Build.bat" ue_mcpEditor Win64 Development "-Project=$project" -WaitMutex -NoEngineChanges -NoHotReloadFromIDE @targets
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
if ($id -ne (Get-FixtureEngineId)) { throw 'Editor changed during build' }

# UBT omits the project manifest in -Module mode. Register only its three outputs.
$files = @{}
foreach ($name in $modules) {
    $file = "UnrealEditor-$name.dll"
    if (!(Test-Path -LiteralPath "$bin/$file" -PathType Leaf)) { throw "Missing $file" }
    $files[$name] = $file
}
$json = ConvertTo-Json @{BuildId=$id; Modules=$files}
[IO.File]::WriteAllText("$bin/UnrealEditor.modules", $json)
