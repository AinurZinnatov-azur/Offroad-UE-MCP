import {describe,it,expect,vi} from "vitest";
import {diagnostics, diagnosticGraph, comparePlayers, auditVehicle} from "../../src/diagnostics.js";
import {ALL_TOOLS} from "../../src/tools.js";
import {applyLeanContext,buildMicroGateway} from "../../src/lean-context.js";
import {automationRun} from "../../src/automation-run.js";
import type {ToolContext} from "../../src/types.js";

const ctxFor=(call=vi.fn())=>({project:{},bridge:{call}} as unknown as ToolContext);
const run=(action:string,diagnostic:unknown,call=vi.fn())=>diagnostics[action].handler!(ctxFor(call),{diagnostic});
const body={name:"body",staticMesh:"/Game/Body.Body",materials:["X.MID_MI_Blue_523"]};
const server={actorPath:"server.car",actorClass:"Car",netMode:"listenServer",pieInstance:0,
  netGuid:"1",frame:2,components:[body],componentCount:1};
const client={...server,actorPath:"client.car",netMode:"client",pieInstance:1};
describe("PIE evidence",()=>{
  it("counts constraint copies and reports omitted and repeated parts",()=>{
    const plan={car:"X",bodies:["Body"],parts:[{mesh:"Door",constraint:true}]};
    const tree=(n:number)=>({...server,components:[body,...Array(n).fill({...body,staticMesh:"Door"})]});
    expect(auditVehicle(plan,tree(0))).toMatchObject([{kind:"missing",expected:2,actual:0}]);
    expect(auditVehicle(plan,tree(2))).toEqual([]);
    expect(auditVehicle(plan,tree(3))).toMatchObject([{kind:"duplicate",actual:3}]);
  });
  it("does not blame the child socket when a required upgrade is absent",()=>{
    expect(auditVehicle({car:"X",bodies:["Body"],parts:[{mesh:"Body",owner:"<body>"}]},server)).toEqual([]);
    const plan={car:"X",bodies:["Body"],parts:[{mesh:"Lamp",socket:"Top",owner:"Rack"}]};
    expect(auditVehicle(plan,server)).toMatchObject([{kind:"parent_not_observed",socketStatus:"not_checked"}]);
    const fitted={...server,components:[body,{...body,staticMesh:"Rack"}]};
    expect(auditVehicle(plan,fitted)[0]).toMatchObject({kind:"missing",mesh:"Lamp"});
  });
  it("refuses a wrong actor or incomplete tree",async()=>{
    for(const result of [{...server,actorPath:"other"},{...server,componentCount:2}]){
      expect(await run("vehicle_audit",{...server,car:"X",intent:{car:"X",bodies:["Body"],parts:[]}},
        vi.fn().mockResolvedValue(result))).toMatchObject({status:"not_checked"});
    }
  });
  it("preserves incomplete material coverage for both players",()=>{
    const a={...server,components:[{...body,materials:[""]}]};
    expect(comparePlayers(a,{...client,components:a.components},{})).toMatchObject({status:"partial"});
  });
  it("uses replicated identity, compares material slots and ignores only explicit exclusions",()=>{
    const modified={...client,components:[{...body,materials:["Y.MID_MI_Red_0"]}]};
    expect(comparePlayers(server,modified,{})).toMatchObject({status:"different",count:1});
    expect(comparePlayers(server,modified,{ignoreComponents:["body"]})).toMatchObject({status:"not_checked"});
    expect(comparePlayers(server,{...client,netGuid:"2"},{})).toMatchObject({status:"not_checked"});
    expect(comparePlayers(server,{...client,components:[{...body,materials:["Y.MID_MI_Blue_8"]}]},{})).toMatchObject({status:"equal"});
  });
  it("uses the child's Slate window for nested widgets that are not viewport roots",async()=>{
    for (const [hasWindow,centerHit,blocked,status] of [
      [true,true,false,"center_hit"], [true,false,false,"center_missed"],
      [true,false,true,"blocked"], [false,false,false,"not_checked"],
      [undefined,undefined,false,"not_checked"],
    ] as const) {
      const call=vi.fn().mockResolvedValue({pieInstance:0,netMode:"standalone",truncated:false,
        instances:[{path:"Overlay.WidgetTree.Garage",inViewport:false,nodesTruncated:false,
          nodes:[{name:"Ride",properties:{},hierarchyPath:"Garage/Ride",hasSlate:true,hasWindow,centerHit,
            visibilityBinding:"None",enabledBinding:"None",blockers:blocked?[{enabled:false}]:[]}]}]});
      expect(await run("garage_button",{pieInstance:0,classFilter:"Garage",childName:"Ride"},call))
        .toMatchObject({matches:[{inViewport:false,status}]});
    }
  });
  it("does not compare transient mesh object names as asset identities",async()=>{
    const generated={name:"VehicleBody",staticMesh:"/Engine/Transient.StaticMesh_0:StaticMesh_8",materials:["X"]};
    const tree={...server,components:[body,generated],componentCount:2};
    const intent={car:"X",bodies:["Body"],parts:[{mesh:"Door"}]};
    expect(await run("vehicle_audit",{...server,car:"X",intent},vi.fn().mockResolvedValue(tree)))
      .toMatchObject({status:"not_checked",error:expect.stringContaining("unmerged")});
    const second={...client,components:[body,generated],componentCount:2};
    expect(comparePlayers(tree,second,{})).toMatchObject({status:"not_checked"});
    expect(comparePlayers(tree,second,{ignoreComponents:["VehicleBody"]})).toMatchObject({status:"equal"});
  });
  it("distinguishes a blocker on one player and no Slate evidence on the other",async()=>{
    const call=vi.fn().mockImplementation(async(_,p)=>({pieInstance:p.pieInstance,netMode:"client",truncated:false,
      instances:[{path:"UI",inViewport:true,owningPlayer:p.pieInstance,nodesTruncated:false,
        nodes:[{name:"Ride",properties:{},hierarchyPath:"UI/Ride",hasSlate:p.pieInstance===1,
         visibilityBinding:"Check",enabledBinding:"None",blockers:[{enabled:false}]}]}]}));
    for(const [pieInstance,status] of [[1,"blocked"],[2,"not_checked"]])
      expect(await run("garage_button",{pieInstance,classFilter:"UI",childName:"Ride"},call))
        .toMatchObject({matches:[{owner:pieInstance,status}]});
  });
});
describe("bounded reports",()=>{
  const setup={device:"A",quality:"low",platform:"Android",scenario:"Garage",warmup:"60s"};
  const baseline={setup,source:"device",samples:[{frameMs:12,memoryMiB:700},{frameMs:10,memoryMiB:711}]};
  it("keeps memory separate and never invents GPU timing",async()=>{
    expect(await run("performance_compare",{baseline,candidate:{...baseline,samples:[{frameMs:15,memoryMiB:700}]}}))
      .toMatchObject({frameMsP95:{delta:3},peakMemoryMiB:{delta:-11},gpuMsP95:"not_checked"});
  });
  it("rejects cross-platform A/B and invalid report names",async()=>{
    expect(await run("performance_compare",{baseline,candidate:{...baseline,setup:{...setup,platform:"Windows"}}}))
      .toMatchObject({status:"incomparable"});
    expect(await run("object_events",{capture:"../test"})).toMatchObject({status:"not_checked"});
  });
  it("filters by object, channel, world, clock and time, then paginates",async()=>{
    const opts={channel:"object",world:"PIE1",clock:"client",objectId:"12",atMs:10,radiusMs:5,limit:1};
    const capture={...opts,channels:["object"],events:[12,10,35].map(timeMs=>({...opts,timeMs,event:"move"}))};
    const get=(p:object)=>run("object_events",{...opts,capture,...p});
    expect(await get({})).toMatchObject({count:2,nextOffset:1,findings:[{timeMs:10}]});
    for(const p of [{world:"PIE2"},{clock:"server"},{objectId:"1"},{channel:"absent"}])
      expect(await get(p)).toMatchObject({status:"not_checked"});
  });
});
it("restricts both discovery and actual dispatch in full, lean and micro",async()=>{
  const graph=diagnosticGraph(ALL_TOOLS);
  const call=vi.fn(),ctx=ctxFor(call);
  expect(graph.map(t=>t.name).sort()).toEqual(["editor","level","project","widget"]);
  for(const tools of [graph,applyLeanContext(graph)]){
    const tool=tools.find(t=>t.name==="project")!;
    expect(tool.actions.vehicle_audit).toBeDefined();
    await expect(tool.handler(ctx,{action:"set_config"})).rejects.toThrow();
  }
  const gateway=buildMicroGateway(graph);
  await expect(gateway.handler(ctx,{action:"call",category:"editor",method:"execute_python"})).rejects.toThrow();
  expect(call).not.toHaveBeenCalled();
});
it("does not restart a job after losing its poll response",async()=>{
  const call=vi.fn().mockResolvedValueOnce({status:"running",jobId:"x"}).mockRejectedValueOnce(Error("offline"));
  expect(await automationRun(ctxFor(call),{filter:"Demo"})).toMatchObject({status:"unknown",jobId:"x"});
  expect(call.mock.calls.map(c=>c[1].testCommand)).toEqual(["start","poll"]);
});
