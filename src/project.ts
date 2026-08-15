import * as fs from "node:fs";
import * as path from "node:path";
import yaml from "js-yaml";
import { deepMerge } from "@db-lyon/flowkit";
import { McpError, ErrorCode } from "./errors.js";
import { info, warn } from "./log.js";
import { UProjectSchema, UeMcpConfigSchema } from "./schemas.js";
import { findEngineInstall } from "./deployer.js";
import { readGlobalUeMcpBlock } from "./global-config.js";

export interface PluginInfo {
  name: string;
  contentDir: string;
  mountPoint: string;
}

export interface UeMcpConfig {
  /** Content roots to search by default (e.g. ["/Game/", "/GASP/", "/MyPlugin/"]) */
  contentRoots?: string[];
  /** Tool categories to disable (e.g. ["gas", "networking", "pcg"]) */
  disable?: string[];
  /** Native (Epic 5.8 ToolsetRegistry) tool surfacing. Enabled by default;
   *  `exclude` names ue-mcp categories that should not be enriched with Epic
   *  tools (they remain reachable via the `epic` gateway). */
  nativeTools?: {
    enabled?: boolean;
    exclude?: string[];
  };
  /** Editor bridge WebSocket. `port` pins the bridge port instead of deriving
   *  it from the project root path (see port.ts). Unset = derived per-worktree port. */
  bridge?: {
    port?: number;
    /** Per-project equivalent of UE_MCP_HOST (#817). Unset = 127.0.0.1. */
    host?: string;
  };
  /** Per-project equivalents of UE_EDITOR_PATH and UE_BUILD_TOOL_PATH (#817).
   *  Unset = the engine this project's EngineAssociation names. */
  editor?: {
    path?: string;
    buildToolPath?: string;
  };
  /** Per-project equivalent of UE_MCP_ENV (#817): the `ue-mcp.<env>.yml`
   *  overlay this project merges. The env var still wins. */
  env?: string;
  /** Per-asset exclusive locking for concurrent agents (see locking.ts).
   *  Opt-in; disabled by default. */
  locking?: {
    enabled?: boolean;
    ttlSeconds?: number;
  };
  /** Optional HTTP surface for flow.run (#144). Disabled by default. */
  http?: {
    enabled?: boolean;
    /** Default 7723. Bound to 127.0.0.1 only. */
    port?: number;
    /** Override bind host. Defaults to 127.0.0.1 - do not expose externally. */
    host?: string;
  };
  /** Context-seeding strategy. `full` (default) lists every action inline;
   *  `lean` keeps action names but serves descriptions on demand; `micro`
   *  collapses everything behind one gateway tool. See lean-context.ts. */
  context?: {
    strategy?: "full" | "lean" | "micro";
  };
  /** Play In Editor. `allowIgnoreBlueprintErrors` pre-authorizes
   *  editor(play_in_editor_ignore_blueprint_errors) so it stops asking for
   *  per-launch approval. Off by default. */
  pie?: {
    allowIgnoreBlueprintErrors?: boolean;
  };
  /** Per-plugin runtime config, keyed by plugin slug (package name minus
   *  `ue-mcp-`). `groups` toggles whole flow groups (opt-out). See
   *  plugin-groups.ts. */
  pluginConfig?: Record<string, { groups?: Record<string, boolean> } & Record<string, unknown>>;
}

/**
 * True when a path names a `.uproject` file, whatever case the extension is
 * written in.
 *
 * The extension is the only thing telling a project file from the directory
 * holding one, and every other project-keyed part of the server folds case
 * (the session key, the derived bridge port, the lockfile path). Reading it
 * case-sensitively here made `C:\PROJ\GAME.UPROJECT` resolve as a directory,
 * which fails as "project directory not found" on a path that exists.
 */
export function isUProjectPath(candidate: string): boolean {
  return path.extname(candidate).toLowerCase() === ".uproject";
}

/**
 * Resolve a user-supplied path (a .uproject, or a directory holding one) to an
 * absolute .uproject path. Pure: it touches no state, so a caller that has to
 * move several things at once can validate the target first and leave
 * everything where it was when the path is bad.
 */
export function resolveUProjectPath(inputPath: string): string {
  if (isUProjectPath(inputPath)) {
    const resolved = path.resolve(inputPath);
    if (!fs.existsSync(resolved)) {
      throw new McpError(ErrorCode.NOT_FOUND, `No .uproject file at ${resolved}`);
    }
    return resolved;
  }

  let entries: string[];
  try {
    entries = fs.readdirSync(inputPath);
  } catch {
    throw new McpError(ErrorCode.NOT_FOUND, `Project directory not found: ${inputPath}`);
  }
  const files = entries.filter(isUProjectPath);
  if (files.length === 0) {
    throw new McpError(ErrorCode.NOT_FOUND, `No .uproject file found in ${inputPath}`);
  }
  return path.resolve(inputPath, files[0]);
}

/**
 * Read the merged `ue-mcp:` config for a project directory without loading the
 * project. Lets a caller learn a project's settings (its pinned bridge port,
 * say) before committing to the switch.
 */
export function readUeMcpConfig(projectDir: string): UeMcpConfig {
  const block = loadLayeredUeMcpBlock(projectDir);
  const parsed = UeMcpConfigSchema.safeParse(block);
  if (!parsed.success) {
    warn("project", `merged ue-mcp: config did not match expected shape - using defaults`, parsed.error);
    return {};
  }
  return parsed.data;
}

export class ProjectContext {
  projectPath: string | null = null;
  projectName: string | null = null;
  contentDir: string | null = null;
  engineAssociation: string | null = null;
  config: UeMcpConfig = {};

  get isLoaded(): boolean {
    return this.projectPath !== null;
  }

  setProject(inputPath: string): void {
    this.projectPath = resolveUProjectPath(inputPath);
    // Strip whatever case the extension actually carries: basename() compares
    // the suffix byte for byte, so a hardcoded ".uproject" leaves the whole
    // "Game.UPROJECT" standing as the project name.
    this.projectName = path.basename(this.projectPath, path.extname(this.projectPath));
    this.contentDir = path.join(path.dirname(this.projectPath), "Content");
    // The cache is keyed to nothing but the process, so a switch would keep
    // resolving /MyPlugin/ paths against the project we just left.
    this._pluginCache = null;
    this.parseUProject();
    this.loadConfig();
  }

  ensureLoaded(): void {
    if (!this.isLoaded) {
      throw new McpError(
        ErrorCode.PROJECT_NOT_LOADED,
        'No project loaded. Pass the .uproject path as an argument in your MCP config, e.g. "args": ["C:/path/to/MyGame.uproject"]',
      );
    }
  }

  resolveContentPath(assetPath: string): string {
    this.ensureLoaded();
    // A trailing slash is an unambiguous directory hint; resolve as a dir
    // rather than a file so "/Game/MyFolder/" does not become
    // "/Game/MyFolder.uasset".
    if (assetPath.endsWith("/") || assetPath.endsWith("\\")) {
      return this.resolveContentDir(assetPath);
    }
    if (isGamePath(assetPath)) {
      let stripped = stripGamePrefix(assetPath);
      if (!stripped.endsWith(".uasset") && !stripped.endsWith(".umap")) {
        stripped += ".uasset";
      }
      return path.join(this.contentDir!, ...stripped.split("/"));
    }
    if (path.isAbsolute(assetPath)) return assetPath;
    let normalized = assetPath.replace(/\\/g, "/");
    if (!normalized.endsWith(".uasset") && !normalized.endsWith(".umap")) {
      normalized += ".uasset";
    }
    return path.join(this.contentDir!, ...normalized.split("/"));
  }

  resolveContentDir(dirPath: string): string {
    this.ensureLoaded();
    if (isGamePath(dirPath)) {
      const stripped = stripGamePrefix(dirPath).replace(/\/+$/, "");
      return path.join(this.contentDir!, ...stripped.split("/"));
    }
    const pluginResolved = this.resolvePluginPath(dirPath);
    if (pluginResolved) return pluginResolved;
    if (path.isAbsolute(dirPath)) return dirPath;
    return path.join(this.contentDir!, ...dirPath.replace(/\\/g, "/").replace(/\/+$/, "").split("/"));
  }

  getRelativeContentPath(absolutePath: string): string {
    if (!this.contentDir) return absolutePath;
    const normalized = absolutePath.replace(/\\/g, "/");
    const contentNorm = this.contentDir.replace(/\\/g, "/");
    if (normalized.startsWith(contentNorm)) {
      const relative = normalized.slice(contentNorm.length + 1).replace(".uasset", "");
      return "/Game/" + relative;
    }
    const pluginPath = this.getRelativePluginPath(absolutePath);
    if (pluginPath) return pluginPath;
    return absolutePath;
  }

  get projectDir(): string | null {
    return this.projectPath ? path.dirname(this.projectPath) : null;
  }

  get configDir(): string | null {
    return this.projectDir ? path.join(this.projectDir, "Config") : null;
  }

  get pluginsDir(): string | null {
    return this.projectDir ? path.join(this.projectDir, "Plugins") : null;
  }

  /**
   * Cache for discoverPlugins(). Engine-tree scans walk hundreds of dirs;
   * caching for the lifetime of the server is fine because plugin layouts
   * don't change while the editor is running.
   */
  private _pluginCache: PluginInfo[] | null = null;

  discoverPlugins(): PluginInfo[] {
    if (this._pluginCache) return this._pluginCache;
    const plugins: PluginInfo[] = [];
    const seen = new Set<string>();
    function scan(dir: string): void {
      let entries: fs.Dirent[];
      try { entries = fs.readdirSync(dir, { withFileTypes: true }); } catch { return; }
      const hasUplugin = entries.some((f) => f.isFile() && f.name.endsWith(".uplugin"));
      if (hasUplugin) {
        const upluginEntry = entries.find((f) => f.isFile() && f.name.endsWith(".uplugin"))!;
        const pluginName = path.basename(upluginEntry.name, ".uplugin");
        const contentDir = path.join(dir, "Content");
        if (fs.existsSync(contentDir) && !seen.has(pluginName)) {
          seen.add(pluginName);
          plugins.push({ name: pluginName, contentDir, mountPoint: `/${pluginName}/` });
        }
        return; // don't recurse into a plugin directory
      }
      for (const entry of entries) {
        if (entry.isDirectory()) scan(path.join(dir, entry.name));
      }
    }
    if (this.pluginsDir && fs.existsSync(this.pluginsDir)) scan(this.pluginsDir);
    // Engine plugins (PCGBiomeCore, Niagara extras, etc.) - required for #253.
    const engineRoot = findEngineInstall(this.engineAssociation);
    if (engineRoot) {
      const enginePluginsRoot = path.join(engineRoot, "Engine", "Plugins");
      if (fs.existsSync(enginePluginsRoot)) scan(enginePluginsRoot);
    }
    this._pluginCache = plugins;
    return plugins;
  }

  resolvePluginPath(mountPath: string): string | null {
    const plugins = this.discoverPlugins();
    const normalized = mountPath.replace(/\\/g, "/");
    for (const plugin of plugins) {
      if (normalized.startsWith(plugin.mountPoint)) {
        const rest = normalized.slice(plugin.mountPoint.length);
        return path.join(plugin.contentDir, ...rest.split("/").filter(Boolean));
      }
      if (normalized === `/${plugin.name}` || normalized === `/${plugin.name}/`) {
        return plugin.contentDir;
      }
    }
    return null;
  }

  getRelativePluginPath(absolutePath: string): string | null {
    const normalized = absolutePath.replace(/\\/g, "/");
    for (const plugin of this.discoverPlugins()) {
      const contentNorm = plugin.contentDir.replace(/\\/g, "/");
      if (normalized.startsWith(contentNorm)) {
        const relative = normalized.slice(contentNorm.length + 1).replace(".uasset", "");
        return plugin.mountPoint + relative;
      }
    }
    return null;
  }

  private parseUProject(): void {
    if (!this.projectPath) return;
    try {
      const raw = JSON.parse(fs.readFileSync(this.projectPath, "utf-8"));
      const parsed = UProjectSchema.safeParse(raw);
      if (!parsed.success) {
        warn("project", `.uproject at ${this.projectPath} did not match expected shape - engine association unknown`, parsed.error);
        this.engineAssociation = null;
        return;
      }
      this.engineAssociation = parsed.data.EngineAssociation ?? null;
    } catch (e) {
      warn("project", `.uproject at ${this.projectPath} was not valid JSON - engine association unknown`, e);
      this.engineAssociation = null;
    }
  }

  private loadConfig(): void {
    if (!this.projectDir) return;

    this.config = readUeMcpConfig(this.projectDir);
    if (Object.keys(this.config).length > 0) {
      info("project", `loaded config from ue-mcp.yml (merged with any global / env / local layers)`);
    }
  }
}

/**
 * Load the `ue-mcp:` block with the full layered cascade, each
 * layer deep-merged over the one before (low -> high precedence):
 *
 *     ~/.ue-mcp/config.yml   (user-global, untracked)
 *     <project>/ue-mcp.yml   (project, tracked)
 *     ue-mcp.{env}.yml       (env overlay, when UE_MCP_ENV is set)
 *     ue-mcp.local.yml       (per-machine, untracked)
 *
 * Env vars (UE_MCP_CONTEXT_STRATEGY, ...) still win over the merged result;
 * they are applied where each setting is consumed, not here.
 */
function loadLayeredUeMcpBlock(projectDir: string): Record<string, unknown> {
  const global = readGlobalUeMcpBlock();
  const project = readUeMcpBlock(path.join(projectDir, "ue-mcp.yml"));

  const layers: Record<string, unknown>[] = [global, project];
  const overlayName = overlayFor(projectDir, global, project);
  if (overlayName) layers.push(readUeMcpBlock(path.join(projectDir, `ue-mcp.${overlayName}.yml`)));
  layers.push(readUeMcpBlock(path.join(projectDir, "ue-mcp.local.yml")));

  return layers.reduce(
    (acc, layer) => deepMerge(acc, layer) as Record<string, unknown>,
    {} as Record<string, unknown>,
  );
}

/**
 * Which `ue-mcp.<env>.yml` overlay this project merges (#817).
 *
 * UE_MCP_ENV is one value for the whole process, so with more than one project
 * it puts every one of them on the same overlay. `env:` lets a project name its
 * own. The variable still wins, which keeps a single-project user on exactly
 * the behaviour they have.
 *
 * One caveat is worth a warning rather than silence: the editor plugin reads
 * `bridge.port` out of these same files, and it selects its overlay from
 * UE_MCP_ENV and nothing else. An overlay chosen by `env:` that pins the port
 * would leave the client connecting to one port while the editor bound
 * another.
 */
function overlayFor(
  projectDir: string,
  global: Record<string, unknown>,
  project: Record<string, unknown>,
): string | undefined {
  const fromVariable = firstString(process.env.UE_MCP_ENV);
  if (fromVariable) return fromVariable;

  const local = readUeMcpBlock(path.join(projectDir, "ue-mcp.local.yml"));
  const named = firstString(local.env, project.env, global.env);
  if (!named) return undefined;

  const overlay = readUeMcpBlock(path.join(projectDir, `ue-mcp.${named}.yml`));
  if ((overlay.bridge as { port?: unknown } | undefined)?.port !== undefined) {
    warn(
      "project",
      `ue-mcp.${named}.yml pins bridge.port and that overlay is selected by 'env: ${named}' in this project's ` +
        `config. The editor plugin selects its overlay from UE_MCP_ENV only, so it will not read that pin and ` +
        `the two would use different ports. Move the pin into ue-mcp.yml or ue-mcp.local.yml, or select the ` +
        `overlay with UE_MCP_ENV.`,
    );
  }
  return named;
}

function firstString(...values: unknown[]): string | undefined {
  for (const v of values) {
    if (typeof v === "string" && v.trim() !== "") return v.trim();
  }
  return undefined;
}

/**
 * Extract the `ue-mcp:` block from a YAML file. Returns {} if the file
 * doesn't exist, doesn't parse, or doesn't have the block. Caller validates.
 */
function readUeMcpBlock(filePath: string): Record<string, unknown> {
  if (!fs.existsSync(filePath)) return {};
  try {
    const raw = yaml.load(fs.readFileSync(filePath, "utf-8")) as
      | { "ue-mcp"?: Record<string, unknown> }
      | null
      | undefined;
    return (raw && typeof raw === "object" && raw["ue-mcp"] && typeof raw["ue-mcp"] === "object")
      ? (raw["ue-mcp"] as Record<string, unknown>)
      : {};
  } catch (e) {
    warn("project", `failed to parse ${filePath} - skipping ue-mcp: block from this file`, e);
    return {};
  }
}

function isGamePath(p: string): boolean {
  return (
    p.startsWith("/Game/") || p.toLowerCase() === "/game"
  );
}

function stripGamePrefix(p: string): string {
  if (p.startsWith("/Game/")) return p.slice(6);
  if (p.toLowerCase() === "/game") return "";
  return p;
}
