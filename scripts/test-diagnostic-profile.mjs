import {Client} from "@modelcontextprotocol/sdk/client/index.js";
import {StdioClientTransport} from "@modelcontextprotocol/sdk/client/stdio.js";
import {WebSocketServer} from "ws";
import {once} from "node:events";
import os from "node:os";
import fs from "node:fs";
import path from "node:path";
import assert from "node:assert/strict";
const wss = new WebSocketServer({host:"127.0.0.1",port:0}); await once(wss,"listening");
const calls=[];
wss.on("connection",s=>s.on("message",m=>{
 const {id,method,params}=JSON.parse(m);
 calls.push(method);
 const result=method==="get_bridge_capabilities"?{protocolVersion:2}:method==="pie_session_start"?{success:false,error:"expected rejection",partial:"hello"}:{success:true};
 s.send(JSON.stringify({id,result}));
}));
const dir=fs.mkdtempSync(path.join(os.tmpdir(),"ue-profile-"));
const project=path.join(dir,"Test.uproject");
fs.writeFileSync(project,JSON.stringify({FileVersion:3,EngineAssociation:"5.5",Plugins:[]}));
fs.writeFileSync(path.join(dir,"ue-mcp.yml"),JSON.stringify({"ue-mcp":{version:1},flows:{failtest:{description:"Local readback",steps:{1:{task:"editor.pie_session_start"},2:{task:"editor.pie_release_input",options:{all:true}}}}}}));
try{for(const mode of ["full","lean","micro"]){
 const transport = new StdioClientTransport({command:process.execPath,args:[path.resolve(process.argv[2] || "dist/index.js"),project],cwd:dir,env:{...process.env,UE_MCP_PROFILE:"diagnostics",UE_MCP_PORT:String(wss.address().port),UE_MCP_CONTEXT_STRATEGY:mode,npm_config_audit:"false",npm_config_fund:"false",npm_config_offline:"true"},stderr:"inherit"});
 const client=new Client({name:"local-probe",version:"1.0"});
 try{
 await client.connect(transport,{timeout:145000});
 const {tools}=await client.listTools(); console.log(mode,tools.map(t=>t.name).join(" "));
 assert.ok(!tools.some(t=>t.name==="flow"));
 const invoke=(category,method,args={})=>client.callTool(mode==="micro"
   ? {name:"tools",arguments:{action:"call",category,method,args}}
   : {name:category,arguments:{action:method,...args}});
 const allowed=await invoke("editor","get_perf_stats");
 assert.ok(!allowed.isError && calls.includes("get_editor_performance_stats"));
 const setup={device:"dev",platform:"Win64",scenario:"garage",quality:"low",warmup:"60s"};
 const run={setup,source:"fixture",samples:[{frameMs:12}]};
 const comparison=await invoke("project","performance_compare",{diagnostic:{baseline:run,candidate:run}});
 assert.match(JSON.stringify(comparison.content),/frameMsP95/);
 calls.length=0;
 for(const [category,action] of [["editor","execute_python"],["project","set_config"],["level","delete_actor"],["flow","run"]]){
   let denied;
   try {denied=(await invoke(category,action)).isError;}
   catch(e){denied=/not found|unknown tool|not registered/i.test(String(e));}
   assert.equal(denied,true,category+"."+action);
 }
 assert.deepEqual(calls,[]);
 console.log(mode,"PASS read, compare, deny Python, config, delete and flow");
 }finally{await client.close()}
}}finally{
 for(const s of wss.clients)s.terminate();
 wss.close();
 for(const f of ["Test.uproject","ue-mcp.yml"])fs.unlinkSync(path.join(dir,f));
 assert.ok(!fs.existsSync(path.join(dir,"Saved","UE_MCP_Bridge","requested.json")));
 fs.rmdirSync(dir);
}
