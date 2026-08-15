# Getting Started

<Badge variant="time">⏱ ~5 minutes</Badge>

UE-MCP lets you tell an AI assistant what you want done in Unreal. It can place actors, write blueprints, author materials, configure Niagara, build lighting, generate PCG systems, blah, blah, blah.

## Prerequisites

1. Install [**Unreal Engine 5.4 to 5.8**](https://www.unrealengine.com/en-US/download "Free download via the Epic Games Launcher.")
2. Install [**Node.js 18 or newer**](https://nodejs.org/ "JavaScript runtime that UE-MCP needs to run.")
3. Install an MCP-capable AI client (e.g. [**Claude Code**](https://docs.anthropic.com/en/docs/claude-code "Anthropic's official CLI agent."))

## 1. Installation

1. If your Unreal Editor is open, close it.
2. Copy the C++ bridge plugin into `<YourProject>/Plugins/UE_MCP_Bridge/`.
3. Enable `UE_MCP_Bridge` and `PythonScriptPlugin` in your `.uproject`.
4. Point your MCP client at the server, passing the `.uproject` as a positional
   argument (see [Manual configuration](#manual-configuration) below).

The positional argument is what binds the server to your project. Without it
the server starts unbound and can attach to whichever editor it finds first.

## 2. Open the Editor

1. Open your project.
2. When the editor asks whether to compile `UE_MCP_Bridge`, say yes. First-time compile takes ~30-60 seconds.

The bridge starts automatically once the editor finishes loading, listening on `ws://localhost:9877`.

### Verify the bridge

1. Open **Window → Output Log**.
2. Filter on `LogMCPBridge`.
3. Confirm this line appears:

   ```
   LogMCPBridge: [UE-MCP] Bridge listening on ws://localhost:9877
   ```

If it's not there, see [Troubleshooting](troubleshooting.md).

## 3. Verify the connection

1. Open your AI client.
2. Paste:

   ```text
   Run project(action="get_status").
   ```

3. Look for `"editorConnected": true` in the response.

## 4. Try things

Good first prompts:

```text
What's in my level right now?
```

```text
List all blueprints under /Game/Blueprints.
```

```text
Place a directional light at (0, 0, 500), a SkyLight at the origin, then build lighting at preview quality.
```

```text
Run the Neon Shrine demo so I can see what you can build.
```

```text
Read the Blueprint at /Game/Blueprints/BP_Player and explain what it does.
```

Direct tool-call syntax also works:

```text
level(action="get_outliner")
asset(action="list", directory="/Game/")
reflection(action="reflect_class", className="StaticMeshActor")
```

See the [Tool Reference](tool-reference.md) for everything available.

## Updating

Always update with `--build`, from a **plain terminal** (not your MCP client):

```bash
ue-mcp update --build          # update npm package, deploy plugin, rebuild editor
```

The editor half is a C++ plugin that has to be recompiled, which `--build` handles. A bare `ue-mcp update` only bumps the npm package, so editor-side fixes never load until you rebuild.

Then quit your MCP client and relaunch so it picks up the new server, and restart the editor so the rebuilt plugin loads.

### `ue-mcp doctor`

If an update "succeeds" but the running server keeps reporting an old version, run:

```bash
ue-mcp doctor
```

It prints every version source - registry latest, npm global, the running server(s), the deployed bridge plugin - and, crucially, flags a project-local `node_modules/ue-mcp` that **shadows** the global install. With `ue-mcp` pinned in a project's `package.json`, `npx ue-mcp` runs the local copy, so global updates do nothing. `doctor` surfaces that one-line root cause (and suggests pinning `.mcp.json` to `npx -y ue-mcp@latest` so the server self-heals on each launch). `ue-mcp update --build` aligns a stale local copy automatically.

## Building the project

To build your project's C++ code from the command line:

```bash
npx ue-mcp build
```

Stop the editor first. Pass a `.uproject` path if you're not in the project directory. AI agents can also trigger builds via `editor(action="build_project")`.

## Switching projects

To point ue-mcp at a different `.uproject` without restarting your AI client, ask:

```text
Switch to the project at C:/path/to/Other.uproject.
```

UE-MCP redeploys the bridge and reconnects. (Calls `project(action="set_project")` under the hood.)

Path resolution and the editor connection move as one. The connection to the previous project's editor is dropped before the new project is loaded, so nothing can execute in the project you switched away from. If the new project's editor is not running, the switch still completes and the response reports the connection as unavailable: filesystem tools work, bridge actions wait for that editor. See [Switching Projects](configuration.md#switching-projects) for how the new project's port is chosen.

## Manual configuration

Edit the MCP client config yourself:

!!! tip "Use forward slashes on Windows"
    `C:/Users/...`, not `C:\Users\...`. Backslashes need escaping inside JSON.

=== "Claude Code"

    `.mcp.json` in your project root:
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

=== "Claude Desktop"

    `claude_desktop_config.json`:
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

=== "Cursor"

    `.cursor/mcp.json`:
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

=== "Codex"

    `~/.codex/config.toml`:
    ```toml
    [mcp_servers.ue-mcp]
    command = "npx"
    args = ["ue-mcp", "C:/path/to/MyGame.uproject"]
    cwd = "C:/path/to"
    enabled = true
    ```

The first run auto-deploys the C++ plugin. To deploy explicitly: `npx ue-mcp deploy`, then restart the editor.

## Where to next

- **[Tool Reference](tool-reference.md)** - every tool and every action
- **[Flows](flows.md)** - chain actions into reusable YAML workflows with rollback and retries
- **[Architecture](architecture.md)** - what's actually happening when you call a tool
- **[Configuration](configuration.md)** - `ue-mcp.yml` options and per-client config
- **[Troubleshooting](troubleshooting.md)** - connection errors, build errors, asset path errors
