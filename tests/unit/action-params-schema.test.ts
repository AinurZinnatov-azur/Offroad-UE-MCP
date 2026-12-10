import { describe, expect, it } from "vitest";
import { ALL_TOOLS } from "../../src/tools.js";

/**
 * The MCP server builds each category tool's input schema from `tool.schema`
 * (src/index.ts), and zod drops keys the schema does not declare. A parameter
 * an action's mapParams reads but the schema lacks therefore never reaches the
 * bridge when the call comes through MCP, while a direct bridge call still
 * works - so the gap only shows up for real clients.
 */
describe("action params are declared in the category schema", () => {
  it("every p.<key> a mapParams reads is a schema key", () => {
    const gaps: string[] = [];
    for (const tool of ALL_TOOLS) {
      const keys = new Set(Object.keys(tool.schema));
      for (const [name, spec] of Object.entries(tool.actions)) {
        if (!spec.mapParams) continue;
        const used = new Set([...spec.mapParams.toString().matchAll(/\bp\.(\w+)/g)].map((m) => m[1]));
        for (const key of used) {
          if (!keys.has(key)) gaps.push(`${tool.name}.${name}: ${key}`);
        }
      }
    }
    expect(gaps).toEqual([]);
  });
});
