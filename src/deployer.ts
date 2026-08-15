import * as fs from "node:fs";
import * as path from "node:path";
import { execSync } from "node:child_process";
import type { ProjectContext } from "./project.js";
import { debug, warn } from "./log.js";
import { UPluginSchema } from "./schemas.js";

export interface DeployResult {
  pythonPluginEnabled: boolean;
  cppPluginDeployed: boolean;
  cppPluginEnabled: boolean;
  error?: string;
}

export interface AttachResult {
  pythonPluginEnabled: boolean;
  cppPluginEnabled: boolean;
  cppPluginPresent: boolean;
  packagedVersion: string | null;
  installedVersion: string | null;
  versionMatch: boolean | null;
  error?: string;
}

/**
 * Azur fork: no-op wrapper kept for its callers' sake.
 *
 * Upstream copied plugin source from plugin/ue_mcp_bridge/ into the target
 * project's Plugins/UE_MCP_Bridge/ directory and wrote PythonScriptPlugin /
 * UE_MCP_Bridge into the .uproject here. Both are disabled: .uproject is
 * under version control and reviewed, and plugin copying is the project
 * sync script's job now (see ensurePythonPlugin / ensureCppPluginEnabled
 * below).
 */
export function deploy(context: ProjectContext): DeployResult {
  const result: DeployResult = {
    pythonPluginEnabled: false,
    cppPluginDeployed: false,
    cppPluginEnabled: false,
  };

  try {
    result.pythonPluginEnabled = ensurePythonPlugin(context.projectPath!);
    result.cppPluginEnabled = ensureCppPluginEnabled(context.projectPath!);
  } catch (e) {
    result.error = e instanceof Error ? e.message : String(e);
  }

  return result;
}

export function deploySummary(r: DeployResult): string {
  if (r.error) return `Bridge deployment failed: ${r.error}`;
  const changes: string[] = [];
  if (r.pythonPluginEnabled) changes.push("enabled PythonScriptPlugin");
  if (r.cppPluginDeployed) changes.push("deployed C++ bridge plugin");
  if (r.cppPluginEnabled) changes.push("enabled UE_MCP_Bridge in .uproject");
  if (changes.length === 0) return "Bridge already configured";
  return "Bridge setup: " + changes.join(", ");
}

/**
 * Non-destructive attach used on normal MCP server startup.
 *
 * Unlike `deploy()`, this NEVER overwrites bridge source under
 * `Plugins/UE_MCP_Bridge/Source/` - so local forks/edits and
 * project-tracked bridge revisions are preserved. It only:
 *   - detects whether the bridge plugin is installed in the project
 *   - reports plugin presence + version for a warning-level check
 *
 * Azur fork: no longer writes PythonScriptPlugin / UE_MCP_Bridge into the
 * .uproject (see ensurePythonPlugin / ensureCppPluginEnabled) - detection and
 * reporting are all this does now.
 *
 * If the plugin is missing or a version mismatch is detected, callers
 * should surface that to the user; installing or upgrading the plugin is the
 * project sync script's job, not this server's.
 */
export function attach(context: ProjectContext): AttachResult {
  const result: AttachResult = {
    pythonPluginEnabled: false,
    cppPluginEnabled: false,
    cppPluginPresent: false,
    packagedVersion: null,
    installedVersion: null,
    versionMatch: null,
  };

  try {
    const uprojectPath = context.projectPath!;
    const projectDir = path.dirname(uprojectPath);
    const installedUplugin = path.join(
      projectDir,
      "Plugins",
      "UE_MCP_Bridge",
      "UE_MCP_Bridge.uplugin",
    );

    result.cppPluginPresent = fs.existsSync(installedUplugin);
    result.installedVersion = readUpluginVersion(installedUplugin);
    result.packagedVersion = readUpluginVersion(packagedUpluginPath());

    if (result.installedVersion && result.packagedVersion) {
      result.versionMatch = result.installedVersion === result.packagedVersion;
    }

    if (!result.cppPluginPresent) return result;

    result.pythonPluginEnabled = ensurePythonPlugin(uprojectPath);
    result.cppPluginEnabled = ensureCppPluginEnabled(uprojectPath);
  } catch (e) {
    result.error = e instanceof Error ? e.message : String(e);
  }

  return result;
}

export function attachSummary(r: AttachResult): string {
  if (r.error) return `Bridge attach failed: ${r.error}`;

  const notes: string[] = [];
  if (r.pythonPluginEnabled) notes.push("enabled PythonScriptPlugin in .uproject");
  if (r.cppPluginEnabled) notes.push("enabled UE_MCP_Bridge in .uproject");

  if (!r.cppPluginPresent) {
    notes.push(
      `UE_MCP_Bridge plugin NOT installed (packaged v${r.packagedVersion ?? "?"}) - install it via the project sync script.`,
    );
  } else if (r.versionMatch === false) {
    notes.push(
      `bridge version mismatch - installed v${r.installedVersion}, packaged v${r.packagedVersion}. Source left untouched; upgrade it via the project sync script.`,
    );
  } else if (r.versionMatch === true) {
    notes.push(`bridge v${r.installedVersion} present (source untouched)`);
  } else {
    notes.push("bridge present (version unreadable, source untouched)");
  }

  return "Bridge attach: " + notes.join("; ");
}

function selfDir(): string {
  return import.meta.dirname ?? path.dirname(new URL(import.meta.url).pathname.replace(/^\/([A-Za-z]:)/, "$1"));
}

function packagedUpluginPath(): string {
  return path.resolve(
    selfDir(),
    "..",
    "plugin",
    "ue_mcp_bridge",
    "UE_MCP_Bridge.uplugin",
  );
}

function readUpluginVersion(upluginPath: string): string | null {
  try {
    if (!fs.existsSync(upluginPath)) return null;
    const raw = fs.readFileSync(upluginPath, "utf-8");
    const parsed = UPluginSchema.safeParse(JSON.parse(raw));
    if (!parsed.success) return null;
    return parsed.data.VersionName ?? null;
  } catch (e) {
    warn("deployer", `could not read VersionName from ${upluginPath}`, e);
    return null;
  }
}

/* ------------------------------------------------------------------ */
/*  .uproject writes - disabled in the Azur fork                      */
/*                                                                    */
/*  Upstream rewrote the whole .uproject file (PythonScriptPlugin +   */
/*  UE_MCP_Bridge entries) on every server start. Here .uproject is   */
/*  under version control and goes through review, so these are      */
/*  no-ops; the plugins are enabled by hand, see spec                 */
/*  2026-08-14-ue-mcp-integration-design.md. Plugin source copying    */
/*  (former deployCppPlugin) is likewise removed - the sync script    */
/*  owns that now.                                                    */
/* ------------------------------------------------------------------ */

function ensurePythonPlugin(uprojectPath: string): boolean {
  // Azur fork: правка .uproject запрещена: файл под контролем и в ревью.
  // Плагины включены вручную, см. spec 2026-08-14-ue-mcp-integration-design.md.
  return false;
}

function ensureCppPluginEnabled(uprojectPath: string): boolean {
  // Azur fork: см. комментарий выше.
  return false;
}

/* ------------------------------------------------------------------ */
/*  Engine discovery (used by editor-control)                         */
/* ------------------------------------------------------------------ */

/**
 * Characters allowed in an engine association before it may be used in a
 * `reg query` command line: letters, digits, hyphen, underscore, dot. This
 * covers both GUIDs (`0f3208c0-...`) and human-readable build names (`Azur`,
 * `UE_5.5`) while rejecting anything a shell would treat specially - the
 * association ultimately comes from `.uproject` (EngineAssociation), a value
 * we do not fully trust.
 */
const SAFE_ENGINE_ASSOCIATION = /^[A-Za-z0-9._-]+$/;

export function findEngineInstall(
  engineAssociation: string | null,
): string | null {
  if (!engineAssociation) return null;
  const normalizedAssociation = engineAssociation.replace(/^\{|\}$/g, "");

  return (
    findEngineInRegistry(normalizedAssociation) ??
    findLauncherEngine(normalizedAssociation)
  );
}

/**
 * `HKCU\SOFTWARE\Epic Games\Unreal Engine\Builds` is what Unreal itself reads
 * to resolve an EngineAssociation to an install path, for both GUID-keyed
 * launcher registrations and human-readable source-build names (e.g. a fork
 * registered as `Azur` via `GenerateProjectFiles`/`SetupEditor`). There is
 * nothing GUID-specific about the lookup, so a single function serves both.
 */
function findEngineInRegistry(association: string): string | null {
  if (!SAFE_ENGINE_ASSOCIATION.test(association)) {
    debug(
      "deployer",
      `refusing registry lookup for engine association '${association}': contains characters outside [A-Za-z0-9._-]`,
    );
    return null;
  }
  try {
    const output = execSync(
      `reg query "HKCU\\SOFTWARE\\Epic Games\\Unreal Engine\\Builds" /v "${association}"`,
      { stdio: "pipe", encoding: "utf-8" },
    );
    const match = output.match(/REG_SZ\s+(.+)/);
    if (match) {
      const p = match[1].trim();
      if (fs.existsSync(p)) return p;
    }
  } catch (e) {
    debug("deployer", `no registry entry for engine association '${association}'`, e);
  }
  return null;
}

function findLauncherEngine(association: string): string | null {
  const launcherDat = path.join(
    process.env.PROGRAMDATA || "C:\\ProgramData",
    "Epic",
    "UnrealEngineLauncher",
    "LauncherInstalled.dat",
  );

  if (fs.existsSync(launcherDat)) {
    try {
      const data = JSON.parse(fs.readFileSync(launcherDat, "utf-8"));
      for (const entry of data.InstallationList ?? []) {
        if (
          entry.AppName?.toLowerCase() ===
          `ue_${association}`.toLowerCase()
        ) {
          if (fs.existsSync(entry.InstallLocation)) {
            return entry.InstallLocation;
          }
        }
      }
    } catch (e) {
      warn("deployer", `LauncherInstalled.dat at ${launcherDat} could not be parsed - falling back to drive-letter scan`, e);
    }
  }

  for (const root of [
    "C:\\Program Files\\Epic Games",
    "D:\\Program Files\\Epic Games",
    "C:\\Epic Games",
    "D:\\Epic Games",
  ]) {
    const candidate = path.join(root, `UE_${association}`);
    if (fs.existsSync(candidate)) return candidate;
  }

  return null;
}
