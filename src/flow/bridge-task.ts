import type { TaskResult } from "@db-lyon/flowkit";
import { liftRollback } from "./rollback.js";
import { UeMcpTask } from "../task.js";
import { stripEditorTarget } from "../types.js";

/**
 * Generic task for bridge-delegation actions.
 *
 * Used two ways:
 *
 * 1. **YAML-defined tasks** (`class_path: flow.bridge`):
 *    The `method` option specifies the bridge method to call.
 *    Remaining options are passed as bridge params.
 *
 * 2. **Built-in tasks** via `bridgeTaskClass()` factory:
 *    The bridge method is baked into the class closure.
 *    Options are passed through as bridge params.
 *
 * Handlers may attach a `rollback: { method, payload }` to their response.
 * When present, it is lifted onto `TaskResult.rollback` so the flow runner
 * can invoke the inverse on failure when `rollback_on_failure` is enabled.
 */
export class BridgeTask extends UeMcpTask {
  get taskName() {
    return `bridge:${(this.options as Record<string, unknown>).method ?? "unknown"}`;
  }

  async execute(): Promise<TaskResult> {
    const { method, ...rest } = this.options as Record<string, unknown>;
    // `editor` selects the session the step runs in, so it must not travel
    // on to the editor as a bridge parameter.
    const params = stripEditorTarget(rest);
    if (!method || typeof method !== "string") {
      throw new Error('BridgeTask requires a "method" option');
    }
    const raw = await this.bridge.call(method as string, params);

    return bridgeResult(raw);
  }
}

/** A JSON-RPC result can still be an editor refusal. Keep partial data. */
export function bridgeResult(raw: unknown): TaskResult {
  const data = typeof raw === "object" && raw !== null
    ? raw as Record<string, unknown> : { result: raw };
  if (data.success === false) {
    return { success: false, data, error: new Error(typeof data.error === "string" ? data.error : "Editor reported failure") };
  }
  const result: TaskResult = { success: true, data };
  const record = liftRollback(data.rollback);
  if (record) result.rollback = record;
  return result;
}
