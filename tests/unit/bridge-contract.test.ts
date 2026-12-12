import { expect, it } from "vitest";
import { z } from "zod";
import { ALL_TOOLS } from "../../src/tools.js";
import { applyLeanContext, buildMicroGateway } from "../../src/lean-context.js";
import { buildFlowRegistry } from "../../src/flow/registry.js";
import type { FlowContext } from "../../src/flow/context.js";

const failure = { success: false, error: "compile failed", erroredBlueprints: ["BP_Bad"] };
for (const mode of ["full", "lean", "micro"]) {
  const micro = mode === "micro";
  const tools = micro ? [buildMicroGateway(ALL_TOOLS)] : mode === "lean" ? applyLeanContext(ALL_TOOLS) : ALL_TOOLS;
  const tool = tools.find(t => t.name === (micro ? "tools" : "editor"))!;
  const registry = buildFlowRegistry(tools);
  async function invoke(method: string, args: Record<string, unknown> = {}) {
    const raw = micro ? { action: "call", category: "editor", method, args, fields: ["sessionId"] } : { action: method, ...args };
    const { action, ...params } = z.object(tool.schema).parse(raw);
    let request: unknown;
    const ctx = { bridge: { call: async (name: string, body: unknown, timeout?: number) => {
      request = { name, body, timeout };
      return failure;
    } } } as unknown as FlowContext;
    const task = await registry.create(tool.name + "." + action, ctx, params);
    return { result: await task.run(), request };
  }
  it(mode + " propagates engine errors before projection", async () => {
    const { result } = await invoke("pie_session_start");
    expect(result.success).toBe(false);
    expect(result.error?.message).toContain(failure.error);
    expect(result.data).toEqual(failure);
  });
  it(mode + " passes the registered deadline", async () => {
    expect((await invoke("pie_session_start")).request).toMatchObject({ timeout: 300000 });
  });
  it(mode + " keeps input names distinct from dispatch", async () => {
    for (const method of ["pie_inject_input_action", "pie_release_input"]) {
      const args = micro ? { action: "IA_Test" } : { inputAction: "IA_Test" };
      expect((await invoke(method, args)).request).toMatchObject({ name: method, body: { action: "IA_Test" } });
    }
  });
}

it("bounds discovery pages without dropping methods or details", async () => {
  const gateway = buildMicroGateway(ALL_TOOLS);
  const describe = gateway.actions.describe.handler!;
  for (const tool of ALL_TOOLS) {
    const names: string[] = [];
    let offset = 0;
    do {
      const page = await describe({} as FlowContext, { category: tool.name, offset }) as { actions: string[], nextOffset?: number };
      expect(Buffer.byteLength(JSON.stringify({ content: [{ type: "text", text: JSON.stringify(page, null, 2) }] }))).toBeLessThanOrEqual(8192);
      names.push(...page.actions.map(line => line.split(":")[0]));
      if (page.nextOffset == null) break;
      expect(page.nextOffset).toBeGreaterThan(offset);
      offset = page.nextOffset;
    } while (offset <= Object.keys(tool.actions).length);
    expect(names).toEqual(Object.keys(tool.actions));
  }
  const detail = await describe({} as FlowContext, { category: "editor", method: "pie_session_start" });
  expect(detail).toMatchObject({ description: ALL_TOOLS.find(t => t.name === "editor")!.actions.pie_session_start.description });
});

it("keeps a nested user success field separate from bridge status", async () => {
  const registry = buildFlowRegistry(ALL_TOOLS);
  const ctx = { bridge: { call: async () => ({ success: true, result: { success: false } }) } } as unknown as FlowContext;
  const task = await registry.create("editor.pie_session_start", ctx, {});
  expect(await task.run()).toMatchObject({ success: true, data: { result: { success: false } } });
});
