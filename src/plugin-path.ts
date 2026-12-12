import { existsSync } from "node:fs";
import { dirname, resolve } from "node:path";
import { fileURLToPath } from "node:url";

const root = resolve(dirname(fileURLToPath(import.meta.url)), "..");
export const syncedDelivery = existsSync(resolve(root, ".ue-mcp-source"));

// Azur/sync-ue-mcp.py installs the bridge beside the game, outside the server.
export const packagedPluginRoot = syncedDelivery
  ? resolve(root, "../../Plugins/UE_MCP_Bridge")
  : resolve(root, "plugin/ue_mcp_bridge");
