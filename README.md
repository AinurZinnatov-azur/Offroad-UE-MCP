# UE-MCP
[![npm version](https://img.shields.io/npm/v/ue-mcp)](https://www.npmjs.com/package/ue-mcp)
[![npm downloads](https://img.shields.io/npm/dt/ue-mcp)](https://www.npmjs.com/package/ue-mcp)
[![CI](https://github.com/db-lyon/ue-mcp/actions/workflows/ci.yml/badge.svg)](https://github.com/db-lyon/ue-mcp/actions/workflows/ci.yml)
[![stars](https://img.shields.io/github/stars/db-lyon/ue-mcp)](https://github.com/db-lyon/ue-mcp/stargazers)
[![MIT](https://img.shields.io/npm/l/ue-mcp)](LICENSE)

**Unreal Engine Model Context Protocol Server** - gives AI assistants deep read/write access to the Unreal Editor through <!-- count:tools -->14<!-- /count --> category tools covering <!-- count:actions -->669+<!-- /count --> actions, plus a YAML flow engine for multi-step workflows.

On UE 5.8+ it also wraps Epic's entire native AI Toolset Registry - 830 official Unreal tools, called in-process and surfaced as `epic_*` actions in the matching category, e.g. static meshes in `asset`.

```mermaid
flowchart LR
    AI[AI Assistant] -->|stdio| MCP[MCP Server<br/>TypeScript / Node.js]
    MCP -->|WebSocket<br/>JSON-RPC| Plugin[C++ Bridge Plugin<br/>inside Unreal Editor]
    Plugin -->|UE API| Editor[Editor Subsystems]
    MCP -->|direct fs| FS[Config INI<br/>C++ Headers<br/>Asset Listing]
```

Blueprints, materials, levels, actors, VFX, foliage, UI, physics, navigation, AI, StateTree, networking, build pipeline - all programmable through natural language.

Filesystem reads (INI config, C++ headers, asset listing) work with the editor closed, so an agent can explore the project before anything is running.

## Quick Start

1. Copy `plugin/ue_mcp_bridge/` into `<YourProject>/Plugins/UE_MCP_Bridge/`.
2. Enable `UE_MCP_Bridge` and `PythonScriptPlugin` in your `.uproject`.
3. Point your MCP client at the server, passing the `.uproject` as a
   positional argument (see the config block below).

Restart the editor once after setup to load the bridge plugin.

Then talk to your AI in plain English:

```
"Check the UE-MCP connection and tell me what's in the current level."
"Place a point light 300 units above the player start, intensity 5000, warm white."
"Create an emissive material that pulses, and apply it to every cube in the level."
"Build the project in Development and report any compile errors."
```

### If it doesn't connect

```bash
npx ue-mcp doctor
```

Most first-run failures are one of three things: the editor hasn't been restarted since `init`, the bridge plugin failed to compile (check the editor's Output Log for `UE_MCP_Bridge`), or the editor is open on a different project than the one configured. See [Troubleshooting](https://ue-mcp.com/docs/troubleshooting/).

### Manual Configuration

If you prefer to configure manually, add to your MCP client config:

```json
{
  "mcpServers": {
    "ue-mcp": {
      "command": "npx",
      "args": ["ue-mcp", "C:/path/to/MyGame.uproject"]
    }
  }
}
```

## What Can It Do?

| Category | Examples |
|----------|----------|
| **Levels** | Place/move/delete actors, spawn lights and volumes, manage splines, actor bounds, water bodies |
| **Blueprints** | Read/write graphs, add nodes, connect pins, compile, CDO and component property access |
| **Materials** | Create materials and instances, author expression graphs, set parameters |
| **Assets** | CRUD, import meshes/textures/animations, datatables, mesh bounds/collision/nav |
| **Animation** | Sequences, bone tracks, curves, notifies, skeletons and Control Rig |
| **VFX** | Niagara systems, emitters, modules, renderers, parameters |
| **Foliage** | Painting, foliage types, instance queries |
| **UI** | UMG widgets, editor utility widgets and blueprints, runtime delegate inspection |
| **Gameplay** | Physics, collision, navigation, navmesh inspection, behavior trees, EQS, perception, input |
| **StateTree** | States, tasks, conditions, transitions, bindings, evaluators, parameters |
| **Networking** | Replication, dormancy, relevancy, net priority |
| **Editor** | Console, Python, PIE, viewport, sequencer, build pipeline, logs, editor lifecycle |
| **Reflection** | Class/struct/enum introspection, gameplay tags, SaveGame inspection |
| **Project** | Status, INI config, C++ source/header parsing, build |

Use describe in lean mode (describeOffset, describeMethod) or micro mode
(offset, method). Continue from nextOffset. For get_bone_track_keys resume at
startFrame=nextFrame. Without an explicit endFrame the default page is 20 frames.
Use inputAction for PIE injection and release, and dialogAction for Slate dialogs.
Native message boxes require an operator. A bridge failure stops a normal flow
and returns diagnostics including any partial result.

## Flows

Any sequence of actions can be captured as a YAML flow in `ue-mcp.yml` next to your `.uproject`, then run as one call. Config is hot-reloaded, so you edit and re-run without restarting anything.

```yaml
ue-mcp:
  version: 1

flows:
  build_and_check:
    description: Build the project and verify the editor is connected
    steps:
      1:
        task: project.build
        options:
          configuration: Development
      2:
        task: project.get_status
```

```
flow(action="run", flowName="build_and_check")
```

Every one of the <!-- count:actions -->669+<!-- /count --> actions is also a flow task. Flows support step references, retries, rollback, custom tasks in your own `.js`/`.ts`, and shell steps. See [Flows](https://ue-mcp.com/docs/flows/).

## Plugins

UE-MCP is extensible through npm. A plugin can inject new actions into existing categories, or provision an entirely new category backed by its own C++ handlers.

```bash
npm install ue-mcp-<plugin>
```

Injected actions appear inside the `pcg`/`landscape`/etc. tools the agent is already using, so there is nothing extra for it to discover. See [Plugins](https://ue-mcp.com/docs/plugins/) for the consumer view and [Plugin Authoring](https://ue-mcp.com/docs/plugins-authoring/) for the contract.

## Agent Skills

The package ships skills that teach agents the non-obvious parts of driving the editor, and they load automatically in clients that support them:

| Skill | Covers |
|-------|--------|
| `ue-mcp-workflow` | Required order of operations, editor lifecycle, project scoping |
| `ue-mcp-blueprint` | Graph authoring, node discovery, pin wiring, compile loops |
| `ue-mcp-niagara` | Emitter/module stack authoring and renderer setup |
| `ue-mcp-native-cpp` | Writing and building native C++ against the bridge |

## Safety

An agent with write access to your project is a real risk, so the bridge is built with brakes:

- **Write guards** - configurable rules can block or require confirmation on mutating methods before they reach the editor.
- **Source control guard** - writes to checked-in assets can be gated on source control state instead of silently overwriting.
- **Flow rollback** - handlers report `created`/`existed`/`updated` and flows can snapshot git state before a run, so a failed multi-step flow doesn't leave debris.
- **Idempotency by convention** - re-running an action that already applied is a no-op rather than a duplicate.

Details: [Guards](https://ue-mcp.com/docs/plugins-guards/) and [Handler Conventions](https://ue-mcp.com/docs/handler-conventions/).

## Requirements

| | |
|---|---|
| **Unreal Engine** | 5.4-5.8 (Windows), 5.6+ (Linux and macOS). `epic` category needs 5.8+. |
| **Node.js** | 18 or newer |
| **UE plugins** | `PythonScriptPlugin` (ships with the engine); `init` enables the rest for you |
| **C++ toolchain** | Required - the bridge is a C++ plugin and compiles on first editor launch. On Windows that means Visual Studio with the C++ workload; on macOS, Xcode command line tools. |

Editor process control (`editor(start_editor)` / `stop_editor` / `restart_editor`) works on Windows, macOS and Linux. Set `UE_EDITOR_PATH` if the engine is installed somewhere non-standard.

## Documentation

**[https://ue-mcp.com/docs](https://ue-mcp.com/docs)**

- [Getting Started](https://ue-mcp.com/docs/getting-started/) - Zero-knowledge walkthrough, install to first actor placed
- [Tool Reference](https://ue-mcp.com/docs/tool-reference/) - Every tool, action, and parameter
- [Architecture](https://ue-mcp.com/docs/architecture/) - How the server, bridge, and editor fit together
- [Flows](https://ue-mcp.com/docs/flows/) - Multi-step YAML workflows, custom tasks, rollback
- [Plugins](https://ue-mcp.com/docs/plugins/) - Extending the surface through npm
- [Configuration](https://ue-mcp.com/docs/configuration/) - `ue-mcp.yml` and MCP client config
- [Troubleshooting](https://ue-mcp.com/docs/troubleshooting/) - Connection, build, and asset path issues
- [Development](https://ue-mcp.com/docs/development/) - Building from source, testing, contributing

## Sponsor

Thanks for using UE-MCP. It's free and MIT licensed. If it helps your work,
[sponsorship](https://github.com/sponsors/db-lyon) is appreciated.

## Contributing

Issues and pull requests welcome. Start with [Development](https://ue-mcp.com/docs/development/).

Install [git-lfs](https://git-lfs.com) before cloning - the bundled test project stores `.uasset` / `.umap` via LFS, and a plain `git clone` leaves them as pointer files.

If an AI agent had to fall back to `execute_python` during your session, it will offer to submit structured feedback automatically. That is how we prioritize which native handlers to add next.

## License

UE-MCP is licensed under the **MIT License**. Use it freely in personal, educational, and commercial projects. See [LICENSE](LICENSE).

Contributions are accepted under the same MIT License (inbound contributions are licensed under the project's outbound license).

## UE 5.5 diagnostics

Set UE_MCP_PROFILE=diagnostics on a separate server for a read-only action list. It supports full, lean and micro and excludes flow, plugin injection and Python. This limits MCP dispatch only. The default profile is unchanged. For project actions see docs/tool-reference.md and scripts/import-diagnostics.py --help. Sample setup values are operator-supplied strings for device, platform, scenario, quality and warmup. Each event capture represents one world and one trace clock. Exporting a large trace takes several minutes.

For a built source editor set UE_MCP_TEST_ENGINE_ROOT to the directory containing Engine and run scripts/build-test55.ps1. The isolated fixture lives in tests/ue_mcp. scripts/test-automation55.mjs expects the PID of that fixture launched with -nullrhi -MCPFixtureFail -MCPFixtureSlow and optionally the log from a clean UE.MCP command-line automation run. It closes the verified fixture. Never point it at a game project.
