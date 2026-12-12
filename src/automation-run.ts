import { setTimeout as sleep } from "node:timers/promises";
import type { ToolContext } from "./types.js";

export async function automationRun({bridge}: ToolContext, p: Record<string, unknown>) {
  const {filter, maxTests, jobId, timeoutSeconds, testCommand = "start"} = p;
  if (testCommand !== "start" && testCommand !== "poll" && testCommand !== "cancel")
    throw new Error("testCommand must be start, poll or cancel");
  if (testCommand === "start" ? jobId !== undefined : typeof jobId !== "string" || !jobId)
    throw new Error("Only poll and cancel require jobId");
  const call = (params: Record<string, unknown>) =>
    bridge.call("run_automation_tests", params) as Promise<Record<string, unknown>>;
  let result = await call({filter, maxTests, jobId, timeoutSeconds, testCommand});
  if (testCommand !== "start" || p.background || result.status !== "running") return result;
  const id = result.jobId;
  if (typeof id !== "string" || !id) throw new Error("Missing automation jobId");
  const deadline = Date.now() + (Number(timeoutSeconds ?? 300) + 10) * 1000;
  try {
    while (result.status === "running") {
      if (Date.now() >= deadline) throw new Error("Poll deadline exceeded");
      await sleep(200);
      result = await call({testCommand: "poll", jobId: id});
      if (result.jobId !== id) throw new Error(String(result.error ?? "Job changed"));
    }
    return result;
  } catch (e) {
    return {success:false, jobId:id, status:"unknown", error:`Automation outcome unknown. Poll jobId ${id} before retrying. ${String(e)}`};
  }
}
