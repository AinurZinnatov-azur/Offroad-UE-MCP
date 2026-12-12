import fs from "node:fs";
import path from "node:path";
import { z } from "zod";
import type { ActionSpec, ToolContext, ToolDef } from "./types.js";

const name = z.string().trim().min(1);
const index = z.number().int().nonnegative();
const target = z.object({pieInstance:index, actorPath:name});
const part = z.object({mesh:name, socket:z.string().nullish(), owner:z.string().nullish(), constraint:z.boolean().optional()});
const plan = z.object({car:name, parts:z.array(part), bodies:z.array(name)});
const component = z.object({
  name, staticMesh:name.optional(), skeletalMesh:name.optional(), attachSocket:z.string().optional(),
  materials:z.array(z.string()).optional(), tags:z.array(z.string()).optional(),
});
const snapshot = z.object({
  actorPath:name, actorClass:name, pieInstance:index, netMode:name, netGuid:name.optional(),
  frame:index, componentCount:index, components:z.array(component),
});
type Tree = z.infer<typeof snapshot>;
type Args = Record<string, unknown>;

// Never accept arbitrary filesystem paths from a tool call.
function saved(ctx: ToolContext, folder: "CarCheck" | "MCPDiagnostics", stem:string) {
  if (!ctx.project.projectDir || !/^[a-zA-Z0-9_-]{1,120}$/.test(stem)) throw Error("Invalid report name or project");
  const root = fs.realpathSync(ctx.project.projectDir);
  const file = path.join(root,"Saved",folder,stem+".json");
  if (!fs.existsSync(file)) return undefined;
  if (path.relative(file,fs.realpathSync(file))) throw Error("Report symlinks are not supported");
  const stat = fs.statSync(file);
  if (!stat.isFile() || stat.size > 16*1024*1024) throw Error("Expected a JSON report <=16 MiB");
  return JSON.parse(fs.readFileSync(file,"utf8").replace(/^\uFEFF/,"")) as unknown;
}
function unknown(reason:string) { return {success:false, status:"not_checked", error:reason}; }
// Generated meshes can hide multiple original parts. Object names are local to one process.
function hasTransientMesh(t:Tree, ignore?:Set<string>) {
  return t.components.some(c=>!ignore?.has(c.name) &&
    (c.staticMesh?.startsWith("/Engine/Transient.") || c.skeletalMesh?.startsWith("/Engine/Transient.")));
}
function meshName(p:string) { return p.split("/").pop()!.split(".")[0]; }
function material(p:string) {
  const leaf = p.split(".").pop()!;
  return leaf.startsWith("MID_") ? leaf.slice(4).replace(/_\d+$/,"") : p;
}
async function tree(ctx:ToolContext, input:unknown) {
  const request = target.parse(input);
  const raw = await ctx.bridge.call("get_component_tree",{...request,world:"pie"});
  const parsed = snapshot.safeParse(raw);
  if (!parsed.success) throw Error("Missing component snapshot: "+String((raw as Args)?.error ?? "update the bridge"));
  const t = parsed.data;
  if (t.actorPath !== request.actorPath || t.pieInstance !== request.pieInstance)
    throw Error("The returned actor or PIE instance differs from the requested target");
  if (!t.componentCount || t.componentCount !== t.components.length) throw Error("Incomplete component tree");
  return t;
}

function summary(findings:Args[], args:Args) {
  const offset = index.default(0).parse(args.offset);
  const limit = z.number().int().min(1).max(100).default(20).parse(args.limit);
  return {count:findings.length, findings:findings.slice(offset,offset+limit),
    ...(offset+limit<findings.length ? {nextOffset:offset+limit} : {})};
}

export function auditVehicle(intent:z.infer<typeof plan>, t:Tree) {
  const findings:Args[] = [];
  const expected = new Map<string,number>();
  const observed = new Map<string,number>();
  for (const p of intent.parts) {
    expected.set(p.mesh,(expected.get(p.mesh)??0)+(p.constraint?2:1));
  }
  for (const c of t.components) {
    if (!c.staticMesh) continue;
    const mesh = meshName(c.staticMesh);
    observed.set(mesh,(observed.get(mesh)??0)+1);
    c.materials?.forEach((m,slot)=>{
      if (!m || m.startsWith("/Engine/") || /^(WorldGridMaterial|DefaultMaterial)$/.test(material(m).split(/[/.]/).pop()!))
        findings.push({kind:m?"engine-material":"empty_material",mesh,component:c.name,slot,actual:m});
    });
  }
  for (const [mesh,total] of expected) {
    const actual = observed.get(mesh)??0;
    const plans=intent.parts.filter(p=>p.mesh===mesh);
    const missingParents=plans.filter(p=>p.owner && p.owner!=="<body>" && !observed.has(p.owner) && !intent.bodies.includes(p.owner));
    if (missingParents.length) {
      findings.push({kind:"parent_not_observed",mesh,required:missingParents.map(p=>({owner:p.owner,socket:p.socket})),
        expected:total,actual,socketStatus:"not_checked"});
      continue;
    }
    if (actual!==total) findings.push({kind:actual<total?"missing":"duplicate",mesh,expected:total,actual,
      sockets:plans.map(p=>p.socket)});
  }
  for (const [mesh,actual] of observed) {
    if (!expected.has(mesh) && !intent.bodies.includes(mesh)) findings.push({kind:"unexpected",mesh,actual});
  }
  return findings;
}

const checkReport = z.object({
  totals:z.record(z.object({items_checked:index,findings:index})),
  findings:z.array(z.object({car:name,kind:name}).passthrough()),
});
async function vehicle(ctx:ToolContext,p:Args) {
  const car = name.regex(/^[a-zA-Z0-9_-]+$/).parse(p.car);
  const input = p.intent ?? saved(ctx,"CarCheck","intent_"+car);
  if(!input) return unknown("Missing Saved/CarCheck/intent_"+car+".json");
  const intent = plan.parse(input);
  if (intent.car!==car || !intent.bodies.length) return unknown("No matching vehicle plan with body meshes");
  const t = await tree(ctx,p);
  if (hasTransientMesh(t)) return unknown("Transient meshes do not identify their source parts. Inspect the unmerged vehicle in the garage.");
  if (!t.components.some(c=>intent.bodies.includes(meshName(c.staticMesh??c.skeletalMesh??""))))
    return unknown("Vehicle body does not match intent. Verify car, actorPath and PIE instance");
  const report = p.intent ? undefined : checkReport.optional().parse(saved(ctx,"CarCheck","car_check"));
  const offline = report?.findings.filter(f=>f.car===car)??[];
  const totals = report?.totals[car];
  const checked = totals && totals.items_checked>0 && totals.findings===offline.length;
  const findings = auditVehicle(intent,t);
  const missingMaterials = t.components.some(c=>c.staticMesh && !c.materials?.length);
  return {success:true, car, target:target.parse(p), netMode:t.netMode, frame:t.frame,
    status:!checked || missingMaterials || !intent.parts.length?"partial":findings.length+offline.length?"review":"clean",
    coverage:{plannedParts:intent.parts.length,components:t.componentCount,upgrades:checked?totals.items_checked:"not_checked",
      materials:missingMaterials?"partial":"observed",layout:"mesh multiplicity; socket ownership from offline report only"},
    sources:[p.intent?"inline intent":"Saved/CarCheck/intent_"+car+".json", "get_component_tree",
      ...(report?["Saved/CarCheck/car_check.json"]:[])],
    ...summary([...findings.map(f=>({...f,source:"get_component_tree"})),...offline.map(f=>({...f,source:"car_check"}))],p)};
}

function slots(t:Tree, ignore:Set<string>) {
  const result = new Map<string,string[]>();
  for (const c of t.components) {
    const mesh = c.staticMesh ?? c.skeletalMesh;
    if (!mesh || ignore.has(c.name)) continue;
    const key = [c.attachSocket??"",mesh].join("|");
    const values = result.get(key)??[];
    values.push(JSON.stringify(c.materials?.map(material)??null));
    result.set(key,values.sort());
  }
  return result;
}
export function comparePlayers(server:Tree, client:Tree, p:Args) {
  if (!["listenServer","dedicatedServer"].includes(server.netMode) || client.netMode!=="client" ||
      server.pieInstance===client.pieInstance || !server.netGuid || server.netGuid!==client.netGuid ||
      server.actorClass!==client.actorClass) return unknown("Require distinct server/client worlds and the same replicated actor class and NetGUID");
  const ignore = new Set(z.array(name).default([]).parse(p.ignoreComponents));
  if (hasTransientMesh(server,ignore) || hasTransientMesh(client,ignore))
    return unknown("Transient mesh names cannot be compared across worlds. Inspect unmerged actors or exclude known local components.");
  const left=slots(server,ignore), right=slots(client,ignore);
  if (!left.size || !right.size) return unknown("Missing comparable mesh data");
  const differences:Args[]=[];
  for(const key of new Set([...left.keys(),...right.keys()])) {
    const a=left.get(key)??[], b=right.get(key)??[];
    if (JSON.stringify(a)!==JSON.stringify(b)) differences.push({
      slot:key,server:a.map(v=>JSON.parse(v)),client:b.map(v=>JSON.parse(v))});
  }
  const partial = [...left.values(),...right.values()].some(list=>list.some(v=>v==="null" || v==="[]" || v.includes('""')));
  return {success:true, status:partial?"partial":differences.length?"different":"equal",
    netGuid:server.netGuid,frames:[server.frame,client.frame],pieInstances:[server.pieInstance,client.pieInstance],
    scope:"mesh, attachment socket, material assets (MID names normalized); sequential snapshots",
    ignored:[...ignore],...summary(differences,p)};
}
async function multiplayer(ctx:ToolContext,p:Args) {
  const [a,b]=await Promise.all([tree(ctx,p.server),tree(ctx,p.client)]);
  return comparePlayers(a,b,p);
}

const runtime = z.object({pieInstance:index,netMode:name,truncated:z.boolean(),instances:z.array(z.object({
  path:name,inViewport:z.boolean(),owningPlayer:z.unknown(),directCalls:z.unknown(),nodesTruncated:z.boolean(),
  nodes:z.array(z.object({name, hierarchyPath:name,properties:z.record(z.unknown()),hasSlate:z.boolean(),
    visibilityBinding:name,enabledBinding:name,hasWindow:z.boolean().optional(),centerHit:z.boolean().optional(),centerTarget:name.optional(),blockers:z.array(z.unknown())})),
}))});
async function garage(ctx:ToolContext,p:Args) {
  const query = z.object({pieInstance:index,classFilter:name,childName:name}).parse(p);
  const raw = await ctx.bridge.call("inspect_runtime_instances",{...query,world:"pie",diagnose:true,
    propertyNames:["Visibility","bIsEnabled"],maxInstances:32,maxNodesPerInstance:64});
  if ((raw as Args)?.error) return unknown(String((raw as Args).error));
  const result = runtime.parse(raw);
  if(result.pieInstance!==query.pieInstance) return unknown("PIE instance mismatch");
  // IsInViewport is false on nested user widgets. Their Slate window still proves attachment.
  const rows=result.instances.flatMap(i=>i.nodes.filter(n=>n.name===query.childName).map(n=>({
    instance:i.path,owner:i.owningPlayer,inViewport:i.inViewport,directCalls:i.directCalls,...n,
    status:!n.hasSlate || !(n.hasWindow ?? i.inViewport) ? "not_checked"
      : n.blockers.length ? "blocked"
      : n.centerHit===false ? "center_missed"
      : n.centerHit ? "center_hit" : "no_hierarchy_blocker",
  })));
  if(!rows.length) return unknown("No matching child in the inspected widget instances");
  return {success:true, ...query,netMode:result.netMode, matches:rows.slice(0,32),
    truncated:rows.length>32 || result.truncated || result.instances.some(i=>i.nodesTruncated),
    scope:"Reflected state and current Slate ancestry. Bindings and directly linked Blueprint setters are possible writers. No execution history or indirect calls. A center sample cannot prove full occlusion or event execution."};
}

const positive = z.number().finite().positive();
const setup = z.object({device:name,platform:name,quality:name,scenario:name,warmup:name}).strict();
const sample = z.object({frameMs:positive.optional(),memoryMiB:positive.optional(),gpuMs:positive.optional()});
const recording = z.object({
  setup, source:name,intervalMs:positive.optional(), samples:z.array(sample).min(1).max(100000),
});
async function sampleEditor(ctx:ToolContext,p:Args) {
  const config=setup.parse(p.setup);
  const count=z.number().int().min(2).max(100).default(10).parse(p.count);
  const intervalMs=z.number().int().min(50).max(500).default(100).parse(p.intervalMs);
  if(count*intervalMs>20000) return unknown("Limit sampling to 20 seconds");
  const frames = new Set<number>();
  const samples = [];
  for(let i=0;i<count;i++) {
    if(i) await new Promise(resolve=>setTimeout(resolve,intervalMs));
    const s=z.object({frame:index,deltaTime:positive,gpuMs:positive.optional(),memory:z.object({usedPhysical:positive})})
      .parse(await ctx.bridge.call("get_editor_performance_stats",{}));
    if(frames.has(s.frame)) continue;
    frames.add(s.frame);
    samples.push({frame:s.frame,frameMs:s.deltaTime*1000,memoryMiB:s.memory.usedPhysical/1048576,gpuMs:s.gpuMs});
  }
  if(samples.length<2) return unknown("Too few distinct editor frames");
  return {success:true,source:"editor-process",setup:config,samples,requested:count,intervalMs};
}
function report(ctx:ToolContext,input:unknown) {
  return typeof input==="string" ? saved(ctx,"MCPDiagnostics",input) : input;
}
async function performance(ctx:ToolContext,p:Args) {
  const [a,b]=[p.baseline,p.candidate].map(x=>recording.parse(report(ctx,x)));
  const mismatches=(Object.keys(a.setup) as (keyof typeof a.setup)[]).filter(k=>a.setup[k]!==b.setup[k]) as string[];
  if(a.source!==b.source) mismatches.push("source");
  if(a.intervalMs!==b.intervalMs) mismatches.push("intervalMs");
  if(mismatches.length) return {success:false,status:"incomparable",mismatches,error:"Different measurement conditions"};
  function metric(key:keyof z.infer<typeof sample>,q:number) {
    function value(r:typeof a) {
      const values=r.samples.map(s=>s[key]).filter((n):n is number=>n!==undefined).sort((l,r)=>l-r);
      return values.length===r.samples.length ? values[Math.ceil(values.length*q)-1] : undefined;
    }
    const before=value(a), after=value(b);
    return before===undefined || after===undefined ? "not_checked" :
      {baseline:before,candidate:after,delta:after-before,percent:100*(after-before)/before};
  }
  const metrics={frameMsP95:metric("frameMs",.95),gpuMsP95:metric("gpuMs",.95),peakMemoryMiB:metric("memoryMiB",1)};
  if(Object.values(metrics).every(m=>m==="not_checked")) return unknown("No complete shared metric");
  return {success:true,setup:a.setup,source:a.source,counts:[a.samples.length,b.samples.length],...metrics};
}

const event = z.object({timeMs:z.number().finite(),objectId:name,channel:name,event:name,detail:z.string().max(512).optional()});
const capture = z.object({clock:name,world:name,channels:z.array(name),events:z.array(event).max(100000)});
async function events(ctx:ToolContext,p:Args) {
  const data=capture.parse(report(ctx,p.capture));
  const query=z.object({channel:name,objectId:name,clock:name,world:name,atMs:z.number().finite(),
    radiusMs:positive.max(60000).default(1000)}).parse(p);
  if(data.clock!==query.clock || data.world!==query.world) return unknown("World or clock mismatch");
  if(!data.channels.includes(query.channel)) return unknown("Channel not recorded");
  const hits=data.events.filter(e=>e.objectId===query.objectId && e.channel===query.channel &&
    Math.abs(e.timeMs-query.atMs)<=query.radiusMs).sort((a,b)=>a.timeMs-b.timeMs);
  if(!hits.length) return unknown("No recorded events in this window for this object");
  return {success:true,...query,...summary(hits,p)};
}

function diagnostic(description:string,fn:(ctx:ToolContext,p:Args)=>Promise<unknown>):ActionSpec {
  return {description,handler:async(ctx,params)=>{
    try {return await fn(ctx,z.record(z.unknown()).parse(params.diagnostic));}
    catch(e) {return unknown(e instanceof z.ZodError ? e.issues.slice(0,3).map(i=>i.path.join(".")+" "+i.message).join(", ") : String(e));}
  }};
}
export const diagnostics:Record<string,ActionSpec>={
  vehicle_audit:diagnostic("Compare live assembly against Saved/CarCheck. Params: diagnostic {car,actorPath,pieInstance,intent?,offset?,limit?}",vehicle),
  multiplayer_diff:diagnostic("Compare replicated mesh/material slots. Params: diagnostic {server:{actorPath,pieInstance},client:{actorPath,pieInstance},ignoreComponents?,offset?,limit?}",multiplayer),
  garage_button:diagnostic("Inspect live widget bindings, visibility and Slate blockers. Params: diagnostic {pieInstance,classFilter,childName}",garage),
  performance_sample:diagnostic("Sample editor process only. Params: diagnostic {setup:{device,platform,quality,scenario,warmup},count?,intervalMs?}",sampleEditor),
  performance_compare:diagnostic("Matched A/B p95 and peak memory. Params: diagnostic {baseline,candidate} as sample results or Saved/MCPDiagnostics JSON stems",performance),
  object_events:diagnostic("Window in one normalized event export. Params: diagnostic {capture,clock,world,objectId,channel,atMs,radiusMs?,offset?,limit?}, capture inline or Saved/MCPDiagnostics JSON stem",events),
};

export function diagnosticGraph(tools:ToolDef[]):ToolDef[] {
  const allow:Record<string,string[]> = {
    project:["get_status",...Object.keys(diagnostics)],editor:["list_pie_instances","get_perf_stats"],
    level:["get_component_tree"],widget:["inspect_runtime_instances"],
  };
  return tools.flatMap(tool=>{
    const names=allow[tool.name];
    if(!names || !tool.rebuild) return [];
    const subset=Object.fromEntries(Object.entries(tool.actions).filter(([a])=>names.includes(a)));
    if(!Object.keys(subset).length) return [];
    // Rebuild the dispatcher as well as the schema. Never retain the full handler closure.
    const result=tool.rebuild(subset);
    result.description="Read-only diagnostics.\n\nActions:\n"+Object.keys(subset).map(k=>k+": "+subset[k].description).join("\n");
    return [result];
  });
}
