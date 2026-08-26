import * as fs from "node:fs";
import * as path from "node:path";
import { parseIni } from "./config-parser.js";

/*
 * A save through the bridge checks the package out first, and with Git LFS
 * locking that is a network round trip per file plus a lock the rest of the
 * team can see. Nothing in the session said whether that was going to happen,
 * so agents locked maps for everyone without knowing it. The settings live in
 * a per-platform editor INI, so this is a plain file read and works with no
 * editor running.
 */

export interface SourceControlSettings {
  /** Provider name as the editor wrote it, e.g. "Git LFS 2". "None" means disabled. */
  provider: string;
  enabled: boolean;
  /** True when the Git provider is configured to take LFS locks on checkout. */
  lfsLocking?: boolean;
  /** Where the values came from, for when the report looks wrong. */
  settingsFile?: string;
}

const SETTINGS_FILE = "SourceControlSettings.ini";

/** Reads Saved/Config/<Platform>/SourceControlSettings.ini for this project. */
export function readSourceControlSettings(projectDir: string | null): SourceControlSettings | null {
  if (!projectDir) return null;

  const configRoot = path.join(projectDir, "Saved", "Config");
  let candidates: string[];
  try {
    candidates = fs
      .readdirSync(configRoot, { withFileTypes: true })
      .filter((entry) => entry.isDirectory())
      .map((entry) => path.join(configRoot, entry.name, SETTINGS_FILE))
      .filter((file) => fs.existsSync(file));
  } catch {
    return null;
  }
  if (candidates.length === 0) return null;

  // More than one platform folder can carry the file; the freshest one is the
  // editor session that actually wrote a provider choice.
  candidates.sort((a, b) => statMs(b) - statMs(a));
  const file = candidates[0];

  let ini: Record<string, Record<string, string>>;
  try {
    ini = parseIni(fs.readFileSync(file, "utf8"));
  } catch {
    return null;
  }

  const provider = ini["SourceControl.SourceControlSettings"]?.["Provider"]?.trim() ?? "None";
  const enabled = provider.length > 0 && provider.toLowerCase() !== "none";
  const lfsRaw = ini["GitSourceControl.GitSourceControlSettings"]?.["UsingGitLfsLocking"]?.trim();

  return {
    provider: enabled ? provider : "None",
    enabled,
    lfsLocking: lfsRaw === undefined ? undefined : lfsRaw.toLowerCase() === "true",
    settingsFile: file,
  };
}

function statMs(file: string): number {
  try {
    return fs.statSync(file).mtimeMs;
  } catch {
    return 0;
  }
}
