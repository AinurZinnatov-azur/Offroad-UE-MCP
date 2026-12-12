// Run only on an isolated fixture started with -MCPFixtureFail -MCPFixtureSlow.
import assert from "node:assert/strict";
import fs from "node:fs";
import path from "node:path";
import {EditorBridge} from "../dist/bridge.js";
import {ProjectContext} from "../dist/project.js";
import {editorTool} from "../dist/tools/editor.js";
import {projectTool} from "../dist/tools/project.js";
import {assertLiveTestProjectDir, extractReportedProjectDir, PROJECT_IDENTITY_PYTHON} from "./bridge-target.mjs";

const dir = fs.realpathSync("tests/ue_mcp");
const lock = JSON.parse(fs.readFileSync(path.join(dir,"Saved/UE_MCP_Bridge/port.json")));
assert.equal(lock.pid, Number(process.argv[2]));
const bridge = new EditorBridge("127.0.0.1",lock.port);
const project = new ProjectContext();
project.setProject(path.join(dir,"ue_mcp.uproject"));
const ctx = {project,bridge};
let ours = false;
try {
  await bridge.connect(10000);
  const reported = extractReportedProjectDir(await bridge.call("execute_python",{code:PROJECT_IDENTITY_PYTHON},60000));
  assertLiveTestProjectDir(reported,[dir]);
  const status = await projectTool.handler(ctx,{action:"get_status"});
  assert.equal(status.editorConnected,true);
  console.log("Verified project",reported,lock.pid);
  ours = true;
  async function run(filter, args={}) {
    const res = await editorTool.handler(ctx,{action:"run_automation_tests",filter,...args});
    console.log(JSON.stringify(res));
    return res;
  }
  const frames = "BridgeFixture.Frames";
  assert.equal((await run(frames)).passed,1);
  assert.equal((await run("BridgeFixture.Error")).failed,1);
  assert.equal((await run("BridgeFixture.Nothing")).status,"no_matches");
  const cap = await run("BridgeFixture.",{maxTests:1});
  assert.equal(cap.matched,3);
  assert.equal(cap.truncated,true);
  assert.equal(cap.ran,1);
  const slow = await run("BridgeFixture.Slow",{background:true});
  assert.equal(slow.status,"running");
  assert.match((await run(frames)).error,/busy/i);
  assert.equal((await run(undefined,{jobId:"invalid",testCommand:"cancel"})).success,false);
  assert.equal((await run(undefined,{jobId:slow.jobId,testCommand:"cancel"})).status,"cancelled");
  assert.equal((await run("BridgeFixture.Slow",{timeoutSeconds:1})).status,"timeout");
  assert.equal((await run(frames)).passed,1);
  console.log("PASS fixture");
} finally {
  if (ours && bridge.isConnected && JSON.parse(fs.readFileSync(path.join(dir,"Saved/UE_MCP_Bridge/port.json"))).pid===lock.pid)
    await bridge.call("execute_python",{code:"import unreal; unreal.SystemLibrary.quit_editor()"}).catch(console.error);
  bridge.disconnect();
}
