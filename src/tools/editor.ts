import { automationRun } from "../automation-run.js";
import { z } from "zod";
import { categoryTool, bp, type ToolDef, type ToolContext } from "../types.js";
import { startEditor, stopEditor, restartEditor, buildProject } from "../editor-control.js";
import { readEngineState } from "../engine-observer.js";
import { progressRenderingNote } from "../client-quirks.js";
import { pushWorkaround } from "../workaround-tracker.js";
import { searchTools } from "../tool-search.js";
import { Vec3, Rotator } from "../schemas.js";
import { FunctionArgs, normalizeFunctionArgs, normalizePythonArgs } from "../function-args.js";

/** Where a caller declares a standing opt-in to the Blueprint-error bypass.
 *  Rides the normal global < project < env < local config cascade, so a
 *  developer can enable it in the untracked ue-mcp.local.yml without
 *  committing the relaxed behavior for the whole team. */
const IGNORE_BLUEPRINT_ERRORS_CONFIG_KEY = "ue-mcp.pie.allowIgnoreBlueprintErrors";

export const editorTool: ToolDef = categoryTool(
  "editor",
  "Editor commands, Python execution, PIE, undo/redo, hot reload, viewport, performance, sequencer, build pipeline, logs, editor control.",
  {
    start_editor: {
      description: "Launch Unreal Editor and BLOCK until it is fully ready (not merely until the socket answers), rendering a startup progress bar in the terminal. Returns the phase timeline it waited through. Do NOT poll get_engine_state or get_status afterwards: this call already waited, and a ready editor is the only way it returns success. Params: timeout? (seconds, default 300)",
      handler: async (ctx: ToolContext, p: Record<string, unknown>) => {
        const timeout = typeof p?.timeout === "number" && p.timeout > 0 ? p.timeout : 300;
        const result = await startEditor(ctx.project, timeout, ctx.onProgress);

        // The call blocks for as long as the editor takes, so when its progress
        // is not visible the user is left to conclude the tool hung. Say which
        // of the two possible reasons applied, in the result, once.
        const note = progressRenderingNote(ctx.client);
        if (note) return { ...result, progressDisplayNote: note };
        if (!ctx.onProgress) {
          // Progress is opt-in per request: no token, no stream. This is the
          // client declining it, not the server withholding it.
          return {
            ...result,
            progressDisplayNote:
              `Note: ${ctx.client?.name ?? "this client"}${ctx.client?.version ? ` ${ctx.client.version}` : ""} ` +
              "did not send a progressToken with this call, so no live progress could be streamed - " +
              "MCP progress is opt-in per request. The phase timeline above is what the live view would have shown. " +
              "Clients that request progress (the reference SDK client, MCP Inspector) render it throughout the wait.",
          };
        }
        if (result.success) {
          try { await ctx.bridge.connect(5000); } catch { /* reconnect timer handles it */ }
        }
        return result;
      },
    },
    get_engine_state: {
      description: "What the engine is REALLY doing, read from outside the game thread: startup phase from the editor's own log, process table (PID, command line, responding), the plugin's status snapshot (slow-task name and percent, active modal dialog, game-thread stall), and native dialog windows. Call this ONCE when something is already wrong (handlers timing out, an editor that will not come up). Never call it in a wait loop: start_editor blocks until ready on its own, and polling this during startup burns tokens re-reading state that is already tracked. Params: probeWindows? (default true; scans native windows, costs ~2s)",
      handler: async (ctx: ToolContext, p: Record<string, unknown>) => {
        const probeWindows = p?.probeWindows !== false;
        const state = await readEngineState(ctx.project.projectPath ?? null, { probeWindows });

        // The bridge answers this one on its socket thread without scheduling
        // any game-thread work, so it stays reachable while every other handler
        // is timing out. Prefer it over the on-disk snapshot when it replies,
        // and never let it block the rest of the report.
        let live: unknown = null;
        if (ctx.bridge.isConnected) {
          try {
            live = await ctx.bridge.call("get_engine_state", {});
          } catch {
            live = null;
          }
        }
        return live ? { ...state, snapshot: live, snapshotSource: "bridge" } : { ...state, snapshotSource: "status.json" };
      },
    },
    stop_editor: {
      description: "Close Unreal Editor gracefully (asks the editor to quit itself via the bridge; never an OS kill). Acts only on the editor for the loaded project, resolved from the port lockfile that editor published at <project>/Saved/UE_MCP_Bridge/port.json. With no lockfile there is no port to aim at and the call refuses, naming the file it checked, rather than probing a default port that another project's editor could answer on (#819).",
      handler: async (ctx: ToolContext) => {
        return stopEditor(false, ctx.project.projectDir ?? undefined);
      },
    },
    restart_editor: {
      description: "Stop then start the editor for the loaded project. Editors for other projects are left alone: the stop is aimed by this project's port lockfile, and the decision to start is made from the process holding this project's .uproject open, never from whether some editor is running (#819).",
      handler: async (ctx: ToolContext) => {
        return restartEditor(ctx.project, ctx.bridge);
      },
    },
    build_project: {
      description: "Build the project's C++ code using Unreal Build Tool. Editor should be stopped first.",
      handler: async (ctx: ToolContext) => {
        ctx.project.ensureLoaded();
        const lines: string[] = [];
        const result = await buildProject(ctx.project.projectPath!, {
          onOutput: (text) => lines.push(text),
        });
        return { ...result, output: lines.join("") };
      },
    },
    execute_command: bp("Run console command. Params: command", "execute_command"),
    execute_python: {
      description: "GATED LAST RESORT. execute_python is unreachable until a semantic tool search over your taskSummary has been run AND every candidate it returns is EXPLICITLY ruled out with a stated reason. Flow: (1) call with taskSummary (+code) - it returns the candidate actions; (2) re-call with the same taskSummary/code PLUS ruledOut=[{action, reason}] giving a specific reason each candidate does not fit. Python runs only once every candidate is ruled out. Params: code, taskSummary (required), ruledOut?, resultVariable? (name of a top-level variable to return as `result`, separate from print()/log; #732) (#704)",
      handler: async (ctx: ToolContext, params: Record<string, unknown>) => {
        const code = (params.code as string) ?? "";
        const taskSummary = ((params.taskSummary as string) ?? "").trim();

        // #704: hard gate. Require an intent statement, run the semantic search,
        // and refuse to run Python until EVERY candidate action is explicitly
        // ruled out with a stated reason.
        if (!taskSummary) {
          return {
            blocked: true,
            reason: "missing_task_summary",
            message: "execute_python requires a 'taskSummary' (plain-words intent). It is searched against the tool registry and gated behind ruling out every candidate. Re-call with taskSummary.",
          };
        }

        // Candidates = meaningful matches (a name/phrase hit), capped at 5.
        const candidates = (await searchTools(taskSummary, 5)).filter((h) => h.score >= 4);
        if (candidates.length > 0) {
          const ruledRaw = Array.isArray(params.ruledOut) ? (params.ruledOut as Array<Record<string, unknown>>) : [];
          const ruled = new Map<string, string>();
          for (const r of ruledRaw) {
            const action = String(r?.action ?? "").trim();
            const reason = String(r?.reason ?? "").trim();
            if (action && reason.length >= 12) ruled.set(action, reason); // non-trivial reason required
          }
          const unresolved = candidates.filter((c) => !ruled.has(c.action));
          if (unresolved.length > 0) {
            pushWorkaround({ code, timestamp: new Date().toISOString(), taskSummary, suggestedTool: candidates.map((c) => `${c.tool}(${c.action})`).join(", ") }, ctx);
            return {
              blocked: true,
              reason: "candidates_not_ruled_out",
              taskSummary,
              candidates,
              needReasonFor: unresolved.map((c) => `${c.tool}(${c.action})`),
              message: `execute_python is GATED. A tool search for "${taskSummary}" returned ${candidates.length} candidate action(s). Rule out EACH with a specific reason (>=12 chars) via ruledOut:[{action, reason}], then re-call. Still need a reason for: ${unresolved.map((c) => c.action).join(", ")}. If one of these actually does the task, call it instead of Python.`,
            };
          }
        }

        // Gate passed (no candidates, or every candidate ruled out) - run Python.
        // #732: forward an optional resultVariable so scripts can return a value
        // through a first-class `result` channel instead of print()/log.
        const result = await ctx.bridge.call("execute_python", { code, resultVariable: params.resultVariable });

        // Track this workaround in memory (feeds project(execute_python_report),
        // see #704), and side-channel to a tmp log for local diagnostics.
        const snippet = typeof result === "object" && result !== null
          ? JSON.stringify(result).slice(0, 200)
          : String(result).slice(0, 200);
        const entry = { code, timestamp: new Date().toISOString(), resultSnippet: snippet, taskSummary };
        pushWorkaround(entry, ctx);
        try {
          const os = await import("node:os");
          const fs = await import("node:fs");
          const path = await import("node:path");
          fs.appendFileSync(
            path.join(os.tmpdir(), "ue-mcp-workarounds.log"),
            JSON.stringify(entry) + "\n",
          );
        } catch {
          // side-channel is best-effort; primary tracking is the in-memory stack
        }

        return result;
      },
    },
    run_python_file: bp("Run a Python file from disk with __file__/__name__ populated (#142). Params: filePath, args?, resultVariable? (name of a top-level variable to return as `result`, separate from logs; #732)", "run_python_file", (p) => ({ filePath: p.filePath, args: normalizePythonArgs(p.args), resultVariable: p.resultVariable })),
    purge_python_modules: bp("Purge cached embedded-Python modules whose name starts with a prefix, so the editor drops stale code after you edit a Python tool on disk. Returns the purged module names + count. Params: prefix (required, non-empty) (#719)", "purge_python_modules", (p) => ({ prefix: p.prefix })),
    close_sequence: bp("Close the currently open Level Sequence editor (Sequencer). Do this before bulk-deleting actors a sequence may possess - open sequences re-resolve possessables by name during destruction and can mis-bind. Returns wasOpen + closedSequence (#718)", "close_sequence"),
    open_tab: bp("Open a registered editor tab by ID so its UI can be screenshotted as evidence (e.g. 'ProjectSettings', 'OutputLog', 'ContentBrowserTab1'). Params: tabId (#727)", "open_tab", (p) => ({ tabId: p.tabId })),
    open_settings: bp("Open (and navigate) a settings viewer for visual settings evidence. Params: container? (Project|Editor; default Project), category? (e.g. 'Engine'), section? (e.g. 'Physics', or a combined 'Engine.Physics') (#727)", "open_settings", (p) => ({ container: p.container, category: p.category, section: p.section })),
    set_property: bp("Set UObject property. Saves the package to disk by default; pass save=false to leave it dirty in-memory (batch many writes, then editor(save_dirty)/asset(save)) (#674). TMap values take either { \"Key\": value } or, for struct keys, [{ key: {...}, value: ... }] - exactly what get_property/describe_object return under `value`. A write that cannot store every entry it was given fails and leaves the old value in place; containers report elementCount on success (#820). Params: objectPath, propertyName, value, save? (default true)", "set_property"),
    get_property: bp("Read UObject property. `value` is structured JSON and is always safe to write straight back with set_property; `valueText` is UE export text and for a struct-keyed TMap does not read back, so valueTextRoundTrips reports whether it can be reused (#820). Params: objectPath, propertyName", "get_property"),
    describe_object: bp("Describe a UObject and optionally list/read properties. Per property, `value` is the round-trippable structured form and valueTextRoundTrips flags export text that is not (#820). Params: objectPath, includeProperties?, includeValues?, propertyNames?", "describe_object"),
    play_in_editor: bp("PIE control. Params: pieAction (start|stop|status), waitForAssetRegistry? (start only; default true - block until the AssetRegistry initial scan completes before requesting PIE, otherwise PIE silently no-ops on cold editor starts), assetRegistryTimeoutSeconds? (default 180) (#406)", "pie_control", (p) => ({ action: p.pieAction ?? "status", waitForAssetRegistry: p.waitForAssetRegistry, assetRegistryTimeoutSeconds: p.assetRegistryTimeoutSeconds })),
    play_in_editor_ignore_blueprint_errors: {
      description: `Start PIE for one launch with the editor's unresolved-Blueprint-error prompt suppressed. PIE then runs whatever bytecode those Blueprints last compiled to, so the launch is authorized per call: set ${IGNORE_BLUEPRINT_ERRORS_CONFIG_KEY} to true in your ue-mcp config to pre-authorize it, otherwise the user answers an MCP approval prompt. The bridge refuses the launch when a Blueprint would have to be recompiled first (dirty non-data Blueprints, errored Level Blueprints) and lists every errored Blueprint it suppressed in loadedErroredBlueprints. Params: waitForAssetRegistry? (default true), assetRegistryTimeoutSeconds? (default 180).`,
      handler: async (ctx: ToolContext, p: Record<string, unknown>) => {
        const preauthorized = ctx.project.config.pie?.allowIgnoreBlueprintErrors === true;
        let authorizationSource = "config";

        if (!preauthorized) {
          authorizationSource = "user_approval";
          if (!ctx.elicit) {
            return {
              success: false,
              blocked: true,
              code: "approval_required",
              message: `This action needs a user approval prompt, and the connected MCP client did not advertise the elicitation capability. Set ${IGNORE_BLUEPRINT_ERRORS_CONFIG_KEY} to true in ue-mcp.local.yml to pre-authorize it instead.`,
            };
          }

          let approval;
          try {
            approval = await ctx.elicit({
              message: [
                "Start Play In Editor while bypassing unresolved Blueprint compiler-error dialogs?",
                "",
                "PIE may run stale or invalid Blueprint bytecode. Runtime behavior and validation results may be unreliable until those Blueprint errors are fixed.",
                "",
                "Approve only for this PIE launch.",
              ].join("\n"),
              requestedSchema: {
                type: "object",
                properties: {},
              },
            });
          } catch (error) {
            return {
              success: false,
              blocked: true,
              code: "approval_prompt_failed",
              message: error instanceof Error ? error.message : String(error),
            };
          }

          if (approval.action !== "accept") {
            return {
              success: false,
              blocked: true,
              code: approval.action === "decline" ? "user_declined" : "user_cancelled",
              message: "PIE was not started because bypass approval was not granted.",
            };
          }
        }

        return ctx.bridge.call("pie_control", {
          action: "start",
          ignoreBlueprintErrors: true,
          authorizationSource,
          waitForAssetRegistry: p.waitForAssetRegistry,
          assetRegistryTimeoutSeconds: p.assetRegistryTimeoutSeconds,
        });
      },
    },
    get_runtime_value: bp("Read PIE actor property. Params: actorLabel, propertyName (supports dotted paths: component.field or component.struct.field for nested reads on component subobjects, #344/#381)", "get_runtime_value"),
    get_pie_pawn: bp("Resolve the controlled pawn in the active PIE world. Params: playerIndex? (default 0). Returns actorLabel/class/location/rotation (#228/#229)", "get_pie_pawn", (p) => ({ playerIndex: p.playerIndex })),
    list_pie_instances: bp("List the running PIE worlds with their instance id, net mode (standalone|listenServer|dedicatedServer|client), player count and whether they own a game viewport. In a multiplayer PIE session every other runtime action resolves the primary world (the server) unless you pass pieInstance, so this is how you discover that a client exists and what id addresses it. Params: none (#778)", "list_pie_instances"),
    pie_inject_key: bp("Send a raw key event into the running PIE session, as if a physical key were pressed. key takes an EKeys name (SpaceBar, E, LeftShift, LeftMouseButton, Gamepad_FaceButton_Bottom, MouseX); a 2D/3D axis key such as Mouse2D is refused, since a press/release cannot represent it - use pie_inject_input_action for analog input. event=press|release|tap (pressed/released accepted; default tap: a tap presses now and releases on a later frame so the game actually sees a key-down). Reports consumed (whether the controller's PlayerInput processed the event) and the input device/platform user it was stamped with. Requires PIE. Params: key, event?, playerIndex?, pieInstance?", "pie_inject_key", (p) => ({ key: p.key, event: p.event, playerIndex: p.playerIndex, pieInstance: p.pieInstance })),
    pie_inject_input_action: bp("Inject a value straight into an Enhanced Input action in the running PIE session, as if the mapped keys were actuated. inputAction takes a UInputAction asset name (IA_...) or a /Game/ path; an unknown name fails with availableActions listing what exists. value's shape follows the action's type: true/false for Boolean, a number for Axis1D, [x,y] for Axis2D, [x,y,z] for Axis3D. holdSeconds re-injects the value every frame for up to 60s (a held move/look) and injects the zero value once it expires; without it the value is injected once. Release early with pie_release_input. Held actions clear automatically when PIE ends. Requires PIE and a player whose input settings use Enhanced Input. Params: inputAction, value, holdSeconds?, playerIndex?, pieInstance?", "pie_inject_input_action", (p) => ({ action: p.inputAction ?? (p.action === "pie_inject_input_action" ? undefined : p.action), value: p.value, holdSeconds: p.holdSeconds, playerIndex: p.playerIndex, pieInstance: p.pieInstance })),
    pie_release_input: bp("Release Enhanced Input actions held by pie_inject_input_action(holdSeconds) and inject their zero value, so nothing stays stuck down after an early stop. all=true releases every held action in the session; inputAction= (name or /Game/ path) releases one. Reports released (count) and the action paths. Requires PIE. Params: all? | inputAction?, pieInstance?", "pie_release_input", (p) => ({ all: p.all, action: p.inputAction ?? (p.action === "pie_release_input" ? undefined : p.action), pieInstance: p.pieInstance })),
    pie_session_start: {
      description: "Run a scripted PIE session and record telemetry: starts PIE itself when none is running (or attaches to a running one via pieInstance), fires a timed input timeline once the PIE world is ready, samples pawn/actor properties on a tick cadence, optionally captures viewport frames, and accumulates the PIE session's Error/Fatal log lines. The call returns immediately with a sessionId; pie_session_poll reports state (starting until the PIE world has begun play), elapsed seconds, per-input outcomes, sample rows and log errors - no PIE frames are ever burned inside a bridge call. The session finishes on its own at maxSeconds (default 60) and PIE it launched is ended then. Refuses to start when a loaded Blueprint would block play with compile errors (see list_errored_blueprints), since compile-on-play would raise a modal the bridge cannot click. Params: inputs? [{atSeconds, action|key, value?, holdSeconds?}], sample? {actorLabel | pawn:true, properties[], everyTicks?}, maxSeconds?, captureEveryTicks?, frameOutputDir?, world?, pieInstance? (attach)",
      bridge: "pie_session_start",
      timeoutMs: 300_000,
      mapParams: (p) => ({
        inputs: p.inputs,
        sample: p.sample,
        maxSeconds: p.maxSeconds,
        captureEveryTicks: p.captureEveryTicks,
        frameOutputDir: p.frameOutputDir,
        world: p.world,
        pieInstance: p.pieInstance,
      }),
    },
    pie_session_poll: bp("Read a PIE session's accumulated data without advancing it: state (starting|running|finished|failed|stopped), elapsedSeconds, ticks, each input's fired flag and outcome (a held key adds released and releaseOutcome), sampled property rows (paged; a missing sample target is a row with targetFound=false, not a skip), captured frames (last few; the PNG files are on disk), and the session's Error/Fatal log lines. Data accumulates in the editor until pie_session_stop or eviction (the 10 oldest finished sessions are kept), so poll at your own pace. Params: sessionId, maxResults? (default 200, sample rows), offset?", "pie_session_poll", (p) => ({ sessionId: p.sessionId, maxResults: p.maxResults, offset: p.offset })),
    pie_session_stop: bp("End a PIE session early. Marks it stopped (pie_session_poll keeps answering with everything accumulated so far); PIE that this session launched is ended when the last live session goes. Idempotent for already-finished sessions. Params: sessionId", "pie_session_stop", (p) => ({ sessionId: p.sessionId })),
    list_errored_blueprints: bp("List loaded Blueprints that would block play with compile errors: BS_Error assets, and dirty non-data-only Blueprints whose last compile left error annotations - the shapes compile-on-play recompiles and fails, raising a blocking modal. Run before play_in_editor(pieAction=start) or pie_session_start; the session start refuses with this same list under erroredBlueprints. Reports path/name/status/error per asset. Params: none", "list_errored_blueprints"),
    invoke_object_function: bp("Call a UFUNCTION on any UObject, not just a placed actor. Target it with objectPath, or target=gameinstance|gamemode|gamestate|playercontroller|playerpawn|subsystem (subsystem also needs subsystemClass; playercontroller/playerpawn accept playerIndex). The GameInstance, GameMode and subsystems have no actor label, so invoke_function could never reach them. Returns output and return params under returnValues; an unknown function name lists the available ones. Params: functionName, objectPath? | target?, subsystemClass?, playerIndex?, args?, world? (editor|pie|auto), pieInstance? (#739)", "invoke_object_function", (p) => ({ functionName: p.functionName, objectPath: p.objectPath, target: p.target, subsystemClass: p.subsystemClass, playerIndex: p.playerIndex, args: normalizeFunctionArgs(p.args), world: p.world, pieInstance: p.pieInstance })),
    invoke_object_functions: {
      description: "Call 1-64 UFUNCTIONs in order without yielding to the editor tick loop. Each call independently targets a UObject using the same fields as invoke_object_function, so one sequence can span an actor and its components. Calls stop at the first failure; earlier calls are not rolled back. Returns results[] in call order plus completedCalls/requestedCalls, and failedIndex when it stops early, so a retry can resume instead of replaying mutations. Params: calls[] ({functionName, objectPath? | target?, subsystemClass?, playerIndex?, args?}), world? (editor|pie|auto), pieInstance?",
      bridge: "invoke_object_functions",
      timeoutMs: 300_000,
      mapParams: (p) => ({
        calls: Array.isArray(p.calls)
          ? (p.calls as Record<string, unknown>[]).map((c, i) => ({ ...c, args: normalizeFunctionArgs(c.args, `calls[${i}].args`) }))
          : p.calls,
        world: p.world,
        pieInstance: p.pieInstance,
      }),
    },
    read_bone_transforms: bp("Read live skeletal bone and socket transforms off an actor, once. This is a point-in-time read, NOT a time series - for per-frame capture over a window use the pie category's observe actions. Pass bones (bone OR socket names) or omit for every bone up to limit. space=world (default) or component; component space is independent of where the actor is standing. Pass relativeTo (bone OR socket name) to express every sample in that live reference frame; relativeTo supersedes space and is calculated in component space. Also reports the AnimInstance class/path. Params: actorLabel, componentName?, bones?, relativeTo?, space?, limit?, world? (editor|pie|auto), pieInstance? (#756/#757/#761/#764)", "read_bone_transforms", (p) => ({ actorLabel: p.actorLabel, componentName: p.componentName, bones: p.bones, relativeTo: p.relativeTo, space: p.space, limit: p.limit, world: p.world, pieInstance: p.pieInstance })),
    get_object_properties: bp("Read reflected properties off any UObject, with the same targeting as invoke_object_function. Blueprint-declared variables are reflected properties, so they read the same way as native ones. Pass propertyNames to filter; entries may use the Details-panel spelling ('World Context Object' finds WorldContextObject, 'Is Active' finds bIsActive). Names that do not exist come back under missingProperties instead of silently returning nothing. Properties holding a TMap are also reported under `values` in the structured form set_property accepts, because export text cannot carry a struct-keyed map back (#820). Params: objectPath? | target?, subsystemClass?, playerIndex?, propertyNames?, world? (editor|pie|auto), pieInstance? (#739/#802)", "get_object_properties", (p) => ({ objectPath: p.objectPath, target: p.target, subsystemClass: p.subsystemClass, playerIndex: p.playerIndex, propertyNames: p.propertyNames, world: p.world, pieInstance: p.pieInstance, limit: p.limit, maxValueLength: p.maxValueLength })),
    set_movement_mode: bp("Set a live PIE character's movement mode and/or velocity on its CharacterMovementComponent. Modes are named (none|walking|navwalking|falling|swimming|flying|custom) rather than raw enum numbers, because a wrong number reads as success and then behaves as None. Reports previousMode/previousVelocity and reads the mode back afterwards, since SetMovementMode can refuse a mode the character cannot enter (flying with bCanFly off, swimming outside a volume). Params: actorLabel, mode?, customMode? (only with mode='custom'), velocity? {x,y,z}, world? (default pie), pieInstance? (#757)", "set_movement_mode", (p) => ({ actorLabel: p.actorLabel, mode: p.mode, customMode: p.customMode, velocity: p.velocity, world: p.world, pieInstance: p.pieInstance })),
    set_object_property: bp("Write a reflected property on a live UObject instance, with the same targeting as invoke_object_function. Use this for a PIE actor, a spawned widget or any runtime instance: editor(set_property) is the asset path and marks the package dirty and saves it, which a live instance has no business doing. propertyName accepts dotted/indexed paths and the Details-panel spelling. Reports previousValue plus the value read back after the write, so a coerced or clamped write is visible. Nothing is saved; pass postEditChange=true to fire PostEditChangeProperty. Params: propertyName, value, objectPath? | target?, subsystemClass?, playerIndex?, postEditChange?, world? (editor|pie|auto), pieInstance? (#802)", "set_object_property", (p) => ({ propertyName: p.propertyName, value: p.value, objectPath: p.objectPath, target: p.target, subsystemClass: p.subsystemClass, playerIndex: p.playerIndex, postEditChange: p.postEditChange, world: p.world, pieInstance: p.pieInstance })),
    find_object: bp("Resolve or search for a live UObject instance and report the objectPath that addresses it, which is what invoke_object_function / get_object_properties / set_object_property need. Pass objectPath to check one path (returns found/isValid rather than failing when it is gone), or className and/or nameContains to search every loaded object. className takes a short name (StaticMeshActor), a /Script path, a generated class name (WBP_Hud_C) or a Blueprint asset path. This is how you get the path of something spawned at runtime, an editor utility widget or a UMG widget, which no naming convention predicts. Pass properties to read values off the results in the same call: every match then reports the exported value of each requested dotted/indexed path under properties, and paths that did not resolve on that instance under missingProperties. Params: objectPath? | className?, nameContains?, outerPath?, exactClass?, includeDefaults?, properties?, world? (any (default)|editor|pie), pieInstance?, limit? (default 50) (#802)", "find_object", (p) => ({ objectPath: p.objectPath, className: p.className, nameContains: p.nameContains, outerPath: p.outerPath, exactClass: p.exactClass, includeDefaults: p.includeDefaults, properties: p.properties, world: p.world, pieInstance: p.pieInstance, limit: p.limit })),
    teleport_runtime_actor: bp("Move a live PIE actor and have it STAY moved. A plain SetActorLocation on a Character is undone by CharacterMovement on the next tick, so this stops the movement component, teleports, and stops it again. Reports actualLocation read back from the actor rather than what was requested. Params: actorLabel, location?, rotation?, stopMovement? (default true), sweep? (default false), world? (default pie), pieInstance? (#770/#777)", "teleport_runtime_actor", (p) => ({ actorLabel: p.actorLabel, location: p.location, rotation: p.rotation, stopMovement: p.stopMovement, sweep: p.sweep, world: p.world, pieInstance: p.pieInstance })),
    invoke_static_function: bp("Call a static UFUNCTION on a UBlueprintFunctionLibrary (no actor instance). invoke_function needs an actor/component target; this targets the library class CDO instead, so it reaches static *_BlueprintOnly libraries (Voxel sculpt/query/stamp), GeometryScript, Kismet math, any function library. Params: className (short name or /Script/Module.Class path), functionName, args? (name -> JSON value, same marshalling as invoke_function), actorArgs? (name -> actor label for UObject* params that are actors, e.g. the sculpt actor), worldContextParam? (name of a UObject* param to fill with the editor/PIE world; auto-detected for params named WorldContextObject), world? (editor|pie). Returns return/out params under returnValues. Discover libraries + functions with list_function_libraries.", "invoke_static_function", (p) => ({ className: p.className, functionName: p.functionName, args: normalizeFunctionArgs(p.args), actorArgs: p.actorArgs, worldContextParam: p.worldContextParam, world: p.world, pieInstance: p.pieInstance })),
    invoke_function: bp("Call a BlueprintCallable / Exec UFUNCTION on a target actor or one of its components. world=editor (the default) runs the function on the actor placed in the level, no PIE session needed, and reports which instance ran it as resolvedActorLabel/resolvedActorPath. actorLabel is matched against placed actors by editor label first, then internal object name, then full object path; a miss is an error naming what was searched (#806). Params: actorLabel, functionName, component? (component subobject name; redirects target from the actor to that component, #382), args? (object; struct values accept a JSON object such as {X,Y,Z} as well as an export-text string), actorArgs? (object mapping UObject* parameter name to actor label, resolved against live actors in the active world; #383), world? (editor|pie). Returns out/return params (#228/#229)", "invoke_function", (p) => ({ actorLabel: p.actorLabel, functionName: p.functionName, component: p.component, args: normalizeFunctionArgs(p.args), actorArgs: p.actorArgs, world: p.world, pieInstance: p.pieInstance })),
    list_function_libraries: bp("Enumerate UBlueprintFunctionLibrary subclasses on this build. Filter by name (case-insensitive substring, e.g. 'GeometryScript' / 'Kismet' / 'Animation'). Returns name, module, and (by default) every static BlueprintCallable function on the library with its tooltip. Use to discover what's available for editor.invoke_function (#455). Params: pattern?, includeFunctions?", "list_function_libraries", (p) => ({ pattern: p.pattern, includeFunctions: p.includeFunctions })),
    set_pie_time_scale: bp("Fast-forward PIE game time. Params: factor (>0). Raises WorldSettings caps and calls SetGlobalTimeDilation.", "set_pie_time_scale"),
    hot_reload: bp("Hot reload C++", "hot_reload"),
    undo: bp("Undo last transaction", "undo"),
    redo: bp("Redo last transaction", "redo"),
    get_perf_stats: bp("Editor performance stats", "get_editor_performance_stats"),
    run_stat: bp("Run a stat overlay. Params: name (bare stat name, e.g. 'unit','fps','game','gpu') OR command (full console command). A bare name is prefixed with 'stat ' (#722).", "run_stat_command", (p) => ({ command: p.command, name: p.name })),
    set_scalability: bp("Set rendering quality via the Scalability system (actually applies + persists, not just sg.* cvars). Params: level (Low|Medium|High|Epic|Cinematic). Returns appliedLevels (#591)", "set_scalability"),
    set_cvars: bp("Bulk-set console variables. Params: cvars ({name: value} object OR [{name, value}] array). Returns per-cvar old/new values and any notFound names (#591)", "set_cvars", (p) => ({ cvars: p.cvars })),
    get_cvars: bp("Read console variables by exact name or by prefix: rows of {name, value, type (bool|int|float|string), help}, read live from the console manager so a value just written with set_cvars reads back current. Names that are not registered are reported under missing instead of failing the call. Prefix pages alphabetically - the response reports totalMatches and hasMore - and lists variables only, not console commands. Params: names? (array of cvar names) OR prefix?, maxResults? (prefix page size, default 100), offset? (prefix first index)", "get_cvars", (p) => ({ names: p.names, prefix: p.prefix, maxResults: p.maxResults, offset: p.offset })),
    capture_screenshot: bp("Screenshot. target=pie synchronously captures the selected PIE client game viewport with UMG/Slate UI; target=editor captures the level viewport; target=window is REFUSED by default: it reads a live window's back buffer and has crashed the editor on the RHI pixel-format assert - use widget(capture) for UMG, or pass allowWindowCapture=true to accept the risk deliberately. Multi-instance PIE automatically prefers a world with a game viewport; pass pieInstance or worldPath to select explicitly, which for target=window is what picks the PIE client window instead of the active editor window. Every mode captures at the source viewport/window size - use capture_scene_png for a chosen output size. Params: filename?, target? (auto|pie|editor|window), pieInstance?, worldPath?, allowWindowCapture?. Returns the resolved PIE instance/world and image dimensions (#226/#724).", "capture_screenshot", (p) => ({ filename: p.filename, target: p.target, pieInstance: p.pieInstance, worldPath: p.worldPath, allowWindowCapture: p.allowWindowCapture })),
    capture_scene_png: bp("Headless scene capture via SceneCapture2D (works unfocused). captureSource: ldr (default, tonemapped color), hdr (linear radiance), depth (world units), normal, base_color; projection: perspective (default) | orthographic with orthoWidth; format png|exr - hdr/depth/normal keep their values only in EXR and refuse png. focusActorLabel auto-frames the camera on an actor's bounds; world:pie captures the running game world (#599). For several frames from different camera poses in one call use capture_sequence_frames. Params: outputPath, captureSource?, projection?, orthoWidth?, format?, location?, rotation?, focusActorLabel?, focusDirection?, focusMargin?, world? (editor|pie), width? (default 1280), height? (default 720), fov? (default 90, perspective only) (#148/#599)", "capture_scene_png", (p) => ({ pieInstance: p.pieInstance, outputPath: p.outputPath, captureSource: p.captureSource, projection: p.projection, orthoWidth: p.orthoWidth, format: p.format, location: p.location, rotation: p.rotation, focusActorLabel: p.focusActorLabel, focusDirection: p.focusDirection, focusMargin: p.focusMargin, world: p.world, width: p.width, height: p.height, fov: p.fov, fullyLoadTextures: p.fullyLoadTextures })),
    capture_sequence_frames: bp("Render one frame per camera view of the editor world in a single synchronous call (non-PIE worlds only - a frame series of a running PIE belongs to a pie session). Writes <filenamePrefix>_NNN.png per view. Params: views [{location, rotation?, fov?}] (up to 32), outputDir, world? (editor), width? (default 1280), height? (default 720), filenamePrefix? (default frame), fullyLoadTextures? (default true)", "capture_sequence_frames", (p) => ({ views: p.views, outputDir: p.outputDir, world: p.world, width: p.width, height: p.height, filenamePrefix: p.filenamePrefix, fullyLoadTextures: p.fullyLoadTextures })),
    set_realtime: bp("Toggle realtime update on the level editor viewports so the editor-world sim (Niagara, anims) ticks - otherwise capture_scene_png renders an unticked, empty sim. Params: enabled (default true) (#537)", "set_realtime", (p) => ({ enabled: p.enabled })),
    get_viewport: bp("Get viewport camera", "get_viewport_info"),
    hit_test_viewport_pixel: bp("Ray-cast from a screen pixel through the active editor viewport and return the first hit. Builds the ray from the live viewport's projection matrix (no FOV/aspect guessing). Returns hit + actorLabel/actorClass/componentName/componentClass/materialPath/location/impactPoint/normal/distance/faceIndex/boneName/physicalMaterial. Params: x, y (pixel coords), width? height? (override viewport size when picking from a different-resolution screenshot), maxDistance? (default 200000), ignoreActors? (array of actor labels) (#418)", "hit_test_viewport_pixel", (p) => ({ x: p.x, y: p.y, width: p.width, height: p.height, maxDistance: p.maxDistance, ignoreActors: p.ignoreActors })),
    get_runtime_values: bp("Bulk runtime read across the active world. For each actor/component matching classFilter, resolves every path against the (actor|component) root and returns rows of {actorLabel, actorClass, componentName?, componentClass?, values, errors?}. Paths support property hops, sub-object hops, and zero-arg BlueprintCallable getter calls at any segment (e.g. 'PowerConnector.GetRequired' reaches a UFUNCTION on a UObject sub-object). classFilter matches actor class OR component class - omit to match everything. World defaults to PIE if running, else editor. Params: classFilter?, paths[], world? (editor|pie) (#414)", "get_runtime_values", (p) => ({ classFilter: p.classFilter, paths: p.paths, world: p.world, pieInstance: p.pieInstance })),
    set_viewport: bp("Set viewport camera. Params: location?, rotation?", "set_viewport_camera"),
    focus_on_actor: bp("Focus on actor. Params: actorLabel", "focus_viewport_on_actor"),
    create_sequence: bp("Create Level Sequence. Params: name, packagePath?", "create_level_sequence"),
    add_sequence_binding: bp("Bind an actor, or one of its components, into a sequence. Idempotent. Params: sequencePath, actorLabel, componentName?", "add_sequence_binding", (p) => ({ sequencePath: p.sequencePath ?? p.assetPath, actorLabel: p.actorLabel, componentName: p.componentName })),
    get_sequence_info: bp("Read sequence: bindings (possessable/spawnable) with their Sequencer tags (#556), tracks, and optional section detail. Params: assetPath, includeSectionDetails? (attach sockets, first transform key values per track)", "get_sequence_info"),
    add_sequence_track: bp("Add an empty track. Params: assetPath, trackType, actorLabel?", "add_sequence_track"),
    add_sequence_section: bp("Add a section to a track (creating the track if needed), set its start/end in seconds, and for a CameraCut track bind it to a camera. Returns the section index + channel names to key. Params: sequencePath, trackType (Transform|Float|Fade|CameraCut|Audio|Event|SkeletalAnimation), actorLabel? (binding scope), startSeconds?, endSeconds?, cameraActorLabel? (CameraCut), animationPath? (SkeletalAnimation; reported back read from the section) (#548)", "add_sequence_section", (p) => ({ sequencePath: p.sequencePath ?? p.assetPath, trackType: p.trackType, actorLabel: p.actorLabel, startSeconds: p.startSeconds, endSeconds: p.endSeconds, cameraActorLabel: p.cameraActorLabel, animationPath: p.animationPath })),
    set_sequence_keyframes: bp("Add keyframes to a section channel. Transform channels: Location.X/Y/Z, Rotation.X/Y/Z (or friendly x/y/z, yaw/pitch/roll); Fade/Float: the float channel. Params: sequencePath, trackType, actorLabel?, sectionIndex? (default 0), channel, keyframes ([{seconds, value}]), interpolation? (cubic|linear) (#548)", "set_sequence_keyframes", (p) => ({ sequencePath: p.sequencePath ?? p.assetPath, trackType: p.trackType, actorLabel: p.actorLabel, sectionIndex: p.sectionIndex, channel: p.channel, keyframes: p.keyframes, interpolation: p.interpolation })),
    set_sequence_playback_range: bp("Set a Level Sequence's playback range in seconds. Params: sequencePath, startSeconds, endSeconds (#548)", "set_sequence_playback_range", (p) => ({ sequencePath: p.sequencePath ?? p.assetPath, startSeconds: p.startSeconds, endSeconds: p.endSeconds })),
    play_sequence: bp("Play/stop/pause a Level Sequence in Sequencer. Pass sequencePath (or assetPath) to target a specific sequence - it is opened first, because the underlying Sequencer commands act on whatever is currently open. Omit it and the call applies to the open sequence and says so. Params: sequencePath? (or assetPath), sequenceAction? (play|pause|stop, default play)", "play_sequence", (p) => ({ sequencePath: p.sequencePath ?? p.assetPath, assetPath: p.assetPath, action: p.sequenceAction ?? "play" })),
    add_control_rig_track: bp("Add a Control Rig track to an actor's sequence binding and bind the rig to the actor, so the track carries the actor's controls. Idempotent per rig class: the same call again answers existed and adds no second track. Params: sequencePath, actorLabel, controlRigClass ('FKControlRig' or a Control Rig Blueprint asset path). Returns trackName, controlCount, existed.", "add_control_rig_track", (p) => ({ sequencePath: p.sequencePath ?? p.assetPath, actorLabel: p.actorLabel, controlRigClass: p.controlRigClass })),
    list_control_rig_controls: bp("List the controls of a sequence's Control Rigs, each {name, type}. Narrow to one binding with actorLabel (an actor placed in the level) or bindingName (a binding name from dump_sequence, for a spawnable binding that has no level actor) - a miss is an error, and give one or the other, not both; with neither, every rig of the sequence is listed. Filter by control-name substring with nameFilter. Paginated like asset.list. Params: sequencePath, actorLabel? | bindingName?, nameFilter?, maxResults? (default 100), offset?.", "list_control_rig_controls", (p) => ({ sequencePath: p.sequencePath ?? p.assetPath, actorLabel: p.actorLabel, bindingName: p.bindingName, nameFilter: p.nameFilter, maxResults: p.maxResults, offset: p.offset })),
    set_control_rig_keys: bp("Key a Control Rig control in its sequence section at display-rate frames and read the keyed values back; no Sequencer needs to be open. The binding is named by actorLabel (an actor placed in the level) or bindingName (a binding name from dump_sequence, for a spawnable binding that has no level actor) - exactly one of the two is required, both or neither is an error. Params: sequencePath, actorLabel | bindingName, controlName (from list_control_rig_controls), keys ([{frame, value}]).", "set_control_rig_keys", (p) => ({ sequencePath: p.sequencePath ?? p.assetPath, actorLabel: p.actorLabel, bindingName: p.bindingName, controlName: p.controlName, keys: p.keys })),
    bake_sequence_to_anim: bp("Bake a sequence binding's evaluation into an AnimSequence over the sequence's playback range, without opening Sequencer. The binding is named by actorLabel (an actor placed in the level) or bindingName (a binding name from dump_sequence, for a spawnable binding that has no level actor - the export spawns it through its own player) - exactly one of the two is required, both or neither is an error. The asset is created when animPath is missing and overwritten when it exists; recordInWorldSpace records component-world transforms instead of local ones. numFrames is read back from the recorded asset. Params: sequencePath, actorLabel | bindingName, animPath, recordInWorldSpace? (default false).", "bake_sequence_to_anim", (p) => ({ sequencePath: p.sequencePath ?? p.assetPath, actorLabel: p.actorLabel, bindingName: p.bindingName, animPath: p.animPath, recordInWorldSpace: p.recordInWorldSpace })),
    get_anim_pose: bp("Read the bone poses of an animation at one display-rate frame, each {bone, location:[x,y,z], rotation:[roll,pitch,yaw], scale:[x,y,z]}. bones defaults to every bone track; a requested name without a track is left out, not an error. space is local (default) or world. Paginated like asset.list. Params: animPath, frame, bones?, space?, maxResults? (default 50), offset?.", "get_anim_pose", (p) => ({ animPath: p.animPath, frame: p.frame, bones: p.bones, space: p.space, maxResults: p.maxResults, offset: p.offset })),
    dump_sequence: bp("Dump a sequence compactly for merges and review without opening Sequencer: displayRate, playbackRange, shots (CameraCuts), bindings with tracks and sections, and keys only inside a fromFrame..toFrame window (maxKeys per channel, truncated when a channel holds more). Frames are display-rate; bindings paginated like asset.list. Params: sequencePath, fromFrame?, toFrame?, maxKeys? (default 10), maxResults? (default 20), offset?.", "dump_sequence", (p) => ({ sequencePath: p.sequencePath ?? p.assetPath, fromFrame: p.fromFrame, toFrame: p.toFrame, maxKeys: p.maxKeys, maxResults: p.maxResults, offset: p.offset })),
    build_all: bp("Build all (geometry, lighting, paths, HLOD)", "build_all"),
    build_geometry: bp("Rebuild BSP geometry", "build_geometry"),
    build_hlod: bp("Build HLODs", "build_hlod"),
    validate_assets: bp("Run data validation. Params: directory?", "validate_assets"),
    get_build_status: bp("Get build/map status", "get_build_status"),
    cook_content: bp("Cook content. Params: platform?", "cook_content"),
    get_log: bp("Read output log. Params: maxLines?, filter?, category?", "get_output_log"),
    search_log: bp("Search log. Params: query", "search_log"),
    get_message_log: bp("Read a Message Log listing (MapCheck, AssetCheck, PIE, LoadErrors, LightingResults...). Call with NO logName to list the registered listings with their error/warning counts, then read one. Counts come from the listing itself; message bodies come from the current page and honour the Message Log tab's severity checkboxes, so when fewer are readable than exist the response says so instead of reading clean. An unknown logName is an error, not an empty log. Blueprint COMPILE results are not here - the compiler makes a listing per Blueprint; use blueprint(compile). Params: logName?, maxLines? (default 200), severity? (severity-name substring)", "get_message_log", (p) => ({ logName: p.logName, maxLines: p.maxLines, severity: p.severity })),
    list_crashes: bp("List crash reports", "list_crashes"),
    get_crash_info: bp("Get crash details. Params: crashFolder", "get_crash_info"),
    check_for_crashes: bp("Check for recent crashes", "check_for_crashes"),
    set_dialog_policy: bp("Auto-respond to dialogs matching a pattern. Params: pattern, response", "set_dialog_policy"),
    clear_dialog_policy: bp("Clear dialog policies. Params: pattern?", "clear_dialog_policy"),
    get_dialog_policy: bp("Get current dialog policies", "get_dialog_policy"),
    list_dialogs: bp("List Slate dialogs. Native dialogs require an operator. Check get_engine_state.", "list_dialogs"),
    respond_to_dialog: bp("Answer a Slate dialog by buttonIndex, buttonLabel or dialogAction (close/escape). Native dialogs require an operator.", "respond_to_dialog"),
    open_asset: bp("Open asset in its editor. Params: assetPath", "open_asset"),
    reload_bridge: bp("Hot-reload Python bridge handlers from disk", "reload_handlers"),
    save_dirty: bp("Flush every dirty package and return a per-package saved/failed map. Use after multi-step CDO/component edits when set_class_default leaves the asset dirty without persisting (#378). Params: includeMaps? (default true), includeContent? (default true)", "save_dirty", (p) => ({ includeMaps: p.includeMaps, includeContent: p.includeContent })),
    configure_pie: bp("Set ULevelEditorPlaySettings - multi-client PIE, net mode, single-process flag, Play-in-New-Window resolution. Params: numClients?, netMode? (standalone|listen|client), runUnderOneProcess?, launchSeparateServer?, newWindowWidth?, newWindowHeight? (#384/#671)", "configure_pie", (p) => ({ numClients: p.numClients, netMode: p.netMode, runUnderOneProcess: p.runUnderOneProcess, launchSeparateServer: p.launchSeparateServer, newWindowWidth: p.newWindowWidth, newWindowHeight: p.newWindowHeight })),
    get_pie_config: bp("Read current ULevelEditorPlaySettings (numClients, netMode, single-process, separate-server) (#384)", "get_pie_config"),
    pie_set_player_view: bp("Point the running PIE player's view (control rotation) at a pitch/yaw/roll so a capture frames the intended direction. Requires PIE. Params: pitch?, yaw?, roll? (#671)", "pie_set_player_view", (p) => ({ pitch: p.pitch, yaw: p.yaw, roll: p.roll })),
    stage_game_input: bp("Stage input for the running game: set input mode (gameOnly|gameAndUI|uiOnly) and mouse cursor so injected/simulated input reaches the pawn. This only sets the mode - the injection itself lives in pie_inject_key / pie_inject_input_action, not here. Requires PIE. Params: inputMode? (default gameOnly), showMouseCursor? (#671)", "stage_game_input", (p) => ({ inputMode: p.inputMode, showMouseCursor: p.showMouseCursor })),
    run_automation_tests: {
      description: "Run UE tests across frames. Wait by default or use background=true then testCommand=poll/cancel with jobId. Check truncated, matched, failed, skipped and unfinished. Params: filter?, maxTests?, timeoutSeconds?, background?, jobId?, testCommand?",
      bridge: "run_automation_tests",
      handler: automationRun,
    },
    list_dirty_packages: bp("Enumerate currently-dirty content + map packages, read from the editor's own dirty-package lists (the same ones Save All uses). Includes a never-saved /Temp world, because an unsaved new map is exactly the unsaved work a caller needs to see before closing or reloading (#340)", "list_dirty_packages"),
    request_editor_shutdown: bp("Ask the editor to close itself from inside the engine, after it has checked that closing is safe. Refuses by default when any content or map package is dirty (including an unsaved /Temp world) and reports which ones, so nothing is lost to a silent discard. Ends an active PIE/SIE session first and closes only once play has actually stopped. The response is returned before the process exits. Use editor(stop_editor) for the full stop-and-confirm flow; this action is the in-engine half of it. Params: requireClean? (default true), endPIE? (default true)", "request_editor_shutdown", (p) => ({ requireClean: p.requireClean, endPIE: p.endPIE })),
  },
  undefined,
  {
    command: z.string().optional(),
    code: z.string().optional(),
    resultVariable: z.string().optional().describe("execute_python/run_python_file: name of a top-level Python variable to return as `result`, separate from print()/log output (#732)"),
    prefix: z.string().optional().describe("purge_python_modules: purge sys.modules entries starting with this prefix (#719). get_cvars: case-insensitive console variable name prefix"),
    tabId: z.string().optional().describe("open_tab: registered editor tab ID, e.g. 'ProjectSettings' (#727)"),
    container: z.string().optional().describe("open_settings: settings container - Project | Editor (#727)"),
    section: z.string().optional().describe("open_settings: settings section, e.g. 'Physics' or 'Engine.Physics' (#727)"),
    taskSummary: z.string().optional().describe("execute_python: plain-words intent, searched against the tool registry to gate the call (#704)"),
    ruledOut: z.array(z.object({ action: z.string(), reason: z.string() })).optional().describe("execute_python: reason each searched candidate action does not fit; every candidate must be ruled out before Python runs (#704)"),
    filePath: z.string().optional().describe("Absolute path to a .py file for run_python_file"),
    args: FunctionArgs.optional().describe('run_python_file: array of positional args. invoke_function / invoke_object_function / invoke_static_function: object mapping parameter name to value, e.g. {"bEnabled": true}. An entry list ([{"name","value"}]) or a JSON string of either is accepted and normalized (#811)'),
    calls: z.array(z.object({
      functionName: z.string().min(1),
      objectPath: z.string().optional(),
      target: z.string().optional(),
      subsystemClass: z.string().optional(),
      playerIndex: z.number().int().optional(),
      args: FunctionArgs.optional(),
    })).min(1).max(64).optional().describe("invoke_object_functions: ordered UObject calls executed in one game-thread dispatch"),
    objectPath: z.string().optional(),
    target: z.string().optional().describe("capture_screenshot: auto (default) | pie | editor | window. invoke_object_function/get_object_properties: gameinstance | gamemode | gamestate | playercontroller | playerpawn | subsystem (#739)"),
    worldPath: z.string().optional().describe("capture_screenshot: select an exact PIE UWorld path or name"),
    allowWindowCapture: z.boolean().optional().describe("capture_screenshot target=window: opt in to the back-buffer read that has crashed the editor. Prefer widget(capture) for UMG"),
    playerIndex: z.number().optional().describe("get_pie_pawn: 0-based player index (default 0)"),
    functionName: z.string().optional(),
    timeout: z.number().optional().describe("start_editor: seconds to wait for the bridge (default 120) (#758)"),
    probeWindows: z.boolean().optional().describe("get_engine_state: also enumerate native windows to catch pre-Slate dialogs (default true, costs ~2s)"),
    requireClean: z.boolean().optional().describe("request_editor_shutdown: refuse to close while any content or map package is dirty (default true)"),
    endPIE: z.boolean().optional().describe("request_editor_shutdown: end an active PIE/SIE session before closing (default true); false refuses to close while play is running"),
    pieInstance: z.number().optional().describe("Select which PIE world to target: 0 = server/primary, 1..N = clients. See list_pie_instances (#778)"),
    subsystemClass: z.string().optional().describe("invoke_object_function/get_object_properties: subsystem class name or /Script path (#739)"),
    bones: z.array(z.string()).optional().describe("read_bone_transforms: bone OR socket names; omit for every bone (#756). get_anim_pose: bone names to report, omit for every bone track; a name without a track is left out"),
    componentName: z.string().optional().describe("read_bone_transforms: SkeletalMeshComponent to read, omit for first; add_sequence_binding: component to bind (#756)"),
    relativeTo: z.string().optional().describe("read_bone_transforms: express every sample relative to this live bone OR socket; supersedes space"),
    limit: z.number().optional().describe("read_bone_transforms: max bones when 'bones' is omitted (default 200). get_object_properties: max properties returned (default 200). find_object: max matches returned (default 50) (#756/#739/#802)"),
    maxValueLength: z.number().optional().describe("get_object_properties: truncate each exported value past this many characters (default 2000) (#739)"),
    postEditChange: z.boolean().optional().describe("set_object_property: fire PostEditChangeProperty after the write (default false) (#802)"),
    nameContains: z.string().optional().describe("find_object: case-insensitive substring of the object name (#802)"),
    outerPath: z.string().optional().describe("find_object: only objects somewhere under this outer, e.g. one level or world (#802)"),
    exactClass: z.boolean().optional().describe("find_object: match className exactly instead of including subclasses (default false) (#802)"),
    includeDefaults: z.boolean().optional().describe("find_object: include class default objects and archetypes (default false) (#802)"),
    space: z.string().optional().describe("read_bone_transforms: world (default) | component (#756). get_anim_pose: local (default) | world"),
    stopMovement: z.boolean().optional().describe("teleport_runtime_actor: stop the movement component so the move is not undone (default true) (#777)"),
    mode: z.string().optional().describe("set_movement_mode: none|walking|navwalking|falling|swimming|flying|custom (#757)"),
    customMode: z.number().int().optional().describe("set_movement_mode: 0-255, only with mode='custom' (#757)"),
    velocity: z.object({ x: z.number(), y: z.number(), z: z.number() }).optional().describe("set_movement_mode: velocity written to the movement component (#757)"),
    sweep: z.boolean().optional().describe("teleport_runtime_actor: collide on the way (default false) (#777)"),
    component: z.string().optional().describe("invoke_function: optional component subobject name to call the function on instead of the actor (#382)"),
    actorArgs: z.record(z.string()).optional().describe("invoke_function: map of UObject* parameter name to actor label, resolved against live actors in the active world (#383)"),
    className: z.string().optional().describe("invoke_static_function: UBlueprintFunctionLibrary class - short name or /Script/Module.Class path. find_object: class to search for, including Blueprint generated classes (#802)"),
    worldContextParam: z.string().optional().describe("invoke_static_function: name of a UObject* param to fill with the editor/PIE world (auto-detected for params named WorldContextObject)"),
    world: z.string().optional().describe("invoke_function world scope: editor (default) | pie"),
    propertyName: z.string().optional(),
    propertyNames: z.array(z.string()).optional().describe("describe_object: dotted/indexed property paths. get_object_properties: only these properties (#739)"),
    includeProperties: z.boolean().optional().describe("describe_object: include reflected property metadata (default true)"),
    includeValues: z.boolean().optional().describe("describe_object: include current property values (default false)"),
    value: z.unknown().optional(),
    save: z.boolean().optional().describe("set_property: save package to disk after the write (default true; false leaves it dirty) (#674)"),
    pieAction: z.enum(["start", "stop", "status"]).optional(),
    waitForAssetRegistry: z.boolean().optional().describe("play_in_editor start: block until AssetRegistry finishes the initial scan (default true)"),
    assetRegistryTimeoutSeconds: z.number().optional().describe("play_in_editor start: wait budget for the AssetRegistry scan (default 180s)"),
    actorLabel: z.string().optional(),
    bindingName: z.string().optional().describe("A sequence binding's display name, the name dump_sequence reports under bindings[].name - use it for a binding that has no actor in the level (a spawnable, or a 5.5 custom binding such as MovieSceneSpawnableActorBinding), which appears only while the sequence plays. Give actorLabel or bindingName, not both; neither is searched among the other's names. Only top-level bindings match; a miss lists the binding names the sequence does have, several sharing a name are reported as ambiguous."),
    level: z.string().optional(),
    filename: z.string().optional(),
    location: Vec3.optional(),
    rotation: Rotator.optional(),
    name: z.string().optional(),
    packagePath: z.string().optional(),
    assetPath: z.string().optional(),
    trackType: z.string().optional(),
    sequencePath: z.string().optional().describe("Level Sequence asset path for sequencer authoring (#548)"),
    startSeconds: z.number().optional().describe("Section/playback range start in seconds (#548)"),
    endSeconds: z.number().optional().describe("Section/playback range end in seconds (#548)"),
    cameraActorLabel: z.string().optional().describe("add_sequence_section CameraCut: camera actor to bind (#548)"),
    animationPath: z.string().optional().describe("add_sequence_section SkeletalAnimation: animation asset the section plays; read back in the response"),
    sectionIndex: z.number().optional().describe("set_sequence_keyframes: target section index (default 0) (#548)"),
    channel: z.string().optional().describe("set_sequence_keyframes: channel name (Location.X, Rotation.Z, yaw, fade...) (#548)"),
    keyframes: z.array(z.object({ seconds: z.number(), value: z.number() })).optional().describe("set_sequence_keyframes: [{seconds, value}] (#548)"),
    interpolation: z.string().optional().describe("set_sequence_keyframes: cubic (default) or linear (#548)"),
    sequenceAction: z.enum(["play", "stop", "pause"]).optional(),
    controlRigClass: z.string().optional().describe("add_control_rig_track: 'FKControlRig' or a Control Rig Blueprint asset path the track's rig is created from"),
    controlName: z.string().optional().describe("set_control_rig_keys: control name from list_control_rig_controls"),
    keys: z.array(z.object({ frame: z.number(), value: z.unknown() })).optional().describe("set_control_rig_keys: [{frame, value}]; frame is a display-rate frame number. Value by control type: Float/ScaleFloat a number, Bool a boolean, Integer a number, Vector2D [x,y], Position/Scale [x,y,z], Rotator [roll,pitch,yaw], Transform/EulerTransform/TransformNoScale {location:[x,y,z], rotation:[roll,pitch,yaw], scale?:[x,y,z]}"),
    nameFilter: z.string().optional().describe("list_control_rig_controls: case-insensitive substring of the control name"),
    maxResults: z.number().optional().describe("list_control_rig_controls: page size (default 100); dump_sequence: page size in bindings (default 20); get_anim_pose: page size in bones (default 50); get_cvars: prefix-mode page size (default 100)"),
    offset: z.number().optional().describe("list_control_rig_controls: first control index to return (default 0); dump_sequence: first binding index (default 0); get_anim_pose: first bone index (default 0); get_cvars: prefix-mode first index (default 0)"),
    names: z.array(z.string()).optional().describe("get_cvars: exact console variable names to read; names that are not registered come back under missing"),
    properties: z.array(z.string()).optional().describe("find_object: dotted/indexed property paths whose exported values are reported on every match; paths that do not resolve on an instance come back under that match's missingProperties"),
    fromFrame: z.number().optional().describe("dump_sequence: first display-rate frame of the keys window (unset bound is unbounded)"),
    toFrame: z.number().optional().describe("dump_sequence: last display-rate frame of the keys window (unset bound is unbounded)"),
    maxKeys: z.number().optional().describe("dump_sequence: max reported keys per channel inside the window (default 10)"),
    animPath: z.string().optional().describe("bake_sequence_to_anim: target AnimSequence asset path (created when missing, overwritten when it exists); get_anim_pose: animation asset to read poses from"),
    recordInWorldSpace: z.boolean().optional().describe("bake_sequence_to_anim: record component-world transforms instead of local ones (default false)"),
    frame: z.number().optional().describe("get_anim_pose: display-rate frame to evaluate the pose at"),
    directory: z.string().optional(),
    platform: z.string().optional(),
    maxLines: z.number().optional(),
    filter: z.string().optional(),
    testCommand: z.enum(["start","poll","cancel"]).optional(),
    jobId: z.string().optional().describe("Automation handle returned by background=true"),
    background: z.boolean().optional().describe("Return an automation jobId without waiting"),
    timeoutSeconds: z.number().positive().max(3600).optional(),
    maxTests: z.number().int().min(1).max(10000).optional().describe("run_automation_tests: cap on tests to run (default 50) (#693)"),
    category: z.string().optional(),
    query: z.string().optional(),
    logName: z.string().optional().describe("get_message_log: listing name; omit to enumerate the registered listings"),
    severity: z.string().optional().describe("get_message_log: severity-name substring (Error|Warning|PerformanceWarning|Info)"),
    crashFolder: z.string().optional(),
    pattern: z.string().optional().describe("Substring filter - dialog title/message, or library name for list_function_libraries (#455)"),
    includeFunctions: z.boolean().optional().describe("list_function_libraries: include each library's function listing (default true) (#455)"),
    response: z.enum(["yes", "no", "ok", "cancel", "retry", "continue", "yesall", "noall"]).optional().describe("Auto-response for matched dialogs"),
    dialogAction: z.enum(["close", "escape"]).optional().describe("respond_to_dialog: close a Slate dialog"),
    buttonIndex: z.number().optional().describe("Index of button to click in active dialog"),
    buttonLabel: z.string().optional().describe("Label of button to click in active dialog"),
    factor: z.number().optional().describe("Time-scale factor for set_pie_time_scale (e.g. 500)"),
    includeSectionDetails: z.boolean().optional().describe("Include attach sockets + first-key transform values in get_sequence_info"),
    outputPath: z.string().optional().describe("Absolute or project-relative output path for capture_scene_png (e.g. \"Saved/Screenshots/cap.png\")"),
    enabled: z.boolean().optional().describe("set_realtime: enable/disable viewport realtime update (#537)"),
    width: z.number().optional().describe("Capture width in pixels"),
    height: z.number().optional().describe("Capture height in pixels"),
    fov: z.number().optional().describe("Capture FOV in degrees"),
    focusActorLabel: z.string().optional().describe("capture_scene_png: auto-frame the camera on this actor's bounds (#599)"),
    focusDirection: Vec3.optional().describe("capture_scene_png: framing direction from the actor (default front/above) (#599)"),
    focusMargin: z.number().optional().describe("capture_scene_png: bounds fill margin, higher pulls back (default 1.5) (#599)"),
    fullyLoadTextures: z.boolean().optional().describe("capture_scene_png: force-stream textures + flush render thread before capture to avoid the checker/stale frame (default true) (#662)"),
    captureSource: z.enum(["ldr", "hdr", "depth", "normal", "base_color"]).optional().describe("capture_scene_png: ldr (default, tonemapped color) | hdr (linear radiance) | depth (world units) | normal | base_color"),
    projection: z.enum(["perspective", "orthographic"]).optional().describe("capture_scene_png: perspective (default) | orthographic"),
    orthoWidth: z.number().optional().describe("capture_scene_png orthographic projection: view width in world units (default 1536)"),
    format: z.enum(["png", "exr"]).optional().describe("capture_scene_png: png (default for ldr/base_color) | exr (default for hdr/depth/normal)"),
    views: z.array(z.object({ location: Vec3, rotation: Rotator.optional(), fov: z.number().optional() })).optional().describe("capture_sequence_frames: camera poses, one frame per view (up to 32)"),
    outputDir: z.string().optional().describe("capture_sequence_frames: directory for the frame files, absolute or project-relative"),
    filenamePrefix: z.string().optional().describe("capture_sequence_frames: frame filename prefix (default frame)"),
    x: z.number().optional().describe("hit_test_viewport_pixel: viewport pixel X"),
    y: z.number().optional().describe("hit_test_viewport_pixel: viewport pixel Y"),
    maxDistance: z.number().optional().describe("hit_test_viewport_pixel: max ray length in cm (default 200000)"),
    ignoreActors: z.array(z.string()).optional().describe("hit_test_viewport_pixel: actor labels to skip"),
    classFilter: z.string().optional().describe("get_runtime_values: actor or component class name (omit for all)"),
    paths: z.array(z.string()).optional().describe("get_runtime_values: dotted property/function paths to evaluate per match"),
    includeMaps: z.boolean().optional().describe("save_dirty: include map packages (default true)"),
    includeContent: z.boolean().optional().describe("save_dirty: include content packages (default true)"),
    cvars: z.union([z.record(z.unknown()), z.array(z.object({ name: z.string(), value: z.unknown() }))]).optional().describe("set_cvars: {name: value} object or [{name, value}] array of console variables (#591)"),
    numClients: z.number().optional().describe("configure_pie: number of PIE clients"),
    netMode: z.string().optional().describe("configure_pie: standalone | listen | client"),
    runUnderOneProcess: z.boolean().optional().describe("configure_pie: single-process flag"),
    launchSeparateServer: z.boolean().optional().describe("configure_pie: separate dedicated server"),
    newWindowWidth: z.number().optional().describe("configure_pie: Play-in-New-Window width (#671)"),
    newWindowHeight: z.number().optional().describe("configure_pie: Play-in-New-Window height (#671)"),
    pitch: z.number().optional().describe("pie_set_player_view: control-rotation pitch (#671)"),
    yaw: z.number().optional().describe("pie_set_player_view: control-rotation yaw (#671)"),
    roll: z.number().optional().describe("pie_set_player_view: control-rotation roll (#671)"),
    inputMode: z.string().optional().describe("stage_game_input: gameOnly|gameAndUI|uiOnly (#671)"),
    showMouseCursor: z.boolean().optional().describe("stage_game_input: show mouse cursor (#671)"),
    key: z.string().optional().describe("pie_inject_key: FKey EKeys name (SpaceBar, E, LeftShift, LeftMouseButton, Gamepad_FaceButton_Bottom, MouseX)"),
    event: z.string().optional().describe("pie_inject_key: press|release|tap (pressed/released accepted; default tap)"),
    inputAction: z.string().optional().describe("pie_inject_input_action/pie_release_input: UInputAction asset name (IA_...) or /Game/ path"),
    holdSeconds: z.number().optional().describe("pie_inject_input_action: re-inject the value every frame for up to 60s, zero-value injected at expiry; omit for a one-shot injection"),
    all: z.boolean().optional().describe("pie_release_input: release every held action in the session instead of the one named by inputAction"),
    inputs: z.array(z.object({
      atSeconds: z.number().describe("pie_session_start: fire this entry once elapsedSeconds reaches it (relative to the moment the PIE world became ready)"),
      action: z.string().optional().describe("pie_session_start: UInputAction asset name (IA_...) or /Game/ path - exactly one of action|key per entry"),
      key: z.string().optional().describe("pie_session_start: raw EKeys name (SpaceBar, E, ...) - exactly one of action|key per entry"),
      value: z.unknown().optional().describe("pie_session_start: value for action entries, shaped like pie_inject_input_action's (bool/number/[x,y]/[x,y,z]); omitted means a full press of the action's own type"),
      holdSeconds: z.number().optional().describe("pie_session_start: hold the key or action (a held key releases itself at atSeconds+holdSeconds; a held action uses the pie_inject_input_action hold registry)"),
    })).optional().describe("pie_session_start: scripted input timeline, fired once each in order"),
    sample: z.object({
      actorLabel: z.string().optional().describe("pie_session_start: actor to sample by label - exactly one of actorLabel|pawn"),
      pawn: z.boolean().optional().describe("pie_session_start: sample the player pawn - exactly one of actorLabel|pawn"),
      properties: z.array(z.string()).describe("pie_session_start: dotted property paths to export each sample tick (e.g. Health, Mesh.RelativeLocation)"),
      everyTicks: z.number().optional().describe("pie_session_start: sample every N session ticks (default 1)"),
    }).optional().describe("pie_session_start: telemetry spec; a sample tick whose target is missing is recorded with targetFound=false"),
    sessionId: z.string().optional().describe("pie_session_poll/pie_session_stop: the session id pie_session_start returned"),
    maxSeconds: z.number().optional().describe("pie_session_start: session duration cap in seconds (default 60, max 600); a stuck start fails after 60s of waiting for the PIE world"),
    captureEveryTicks: z.number().optional().describe("pie_session_start: capture a PIE viewport frame every N session ticks; requires frameOutputDir"),
    frameOutputDir: z.string().optional().describe("pie_session_start: directory for captured frame_NNN.png files, absolute or project-relative (relative resolves under Saved/)"),
  },
);
