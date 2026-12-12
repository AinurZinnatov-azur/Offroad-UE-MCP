#!/usr/bin/env node
import fs from "node:fs";
import { tsImport } from "tsx/esm/api";
import path from "node:path";

const ROOT = path.resolve(import.meta.dirname, "..");
const DOC = fs.readFileSync(path.join(ROOT, "docs/tool-reference.md"), "utf8").replace(/\r\n/g, "\n");

const { ALL_TOOLS } = await tsImport("../src/tools.ts", import.meta.url);

function docActions(section) {
  const start = DOC.indexOf(`\n## ${section}\n`);
  if (start === -1) return [];
  const after = DOC.slice(start + 1);
  const end = after.indexOf("\n## ");
  const chunk = end === -1 ? after : after.slice(0, end);
  const rows = [];
  for (const line of chunk.split("\n")) {
    const rm = line.match(/^\|\s+`([a-z_][a-z0-9_]*)`/);
    if (rm) rows.push(rm[1]);
  }
  return rows;
}

let totalMissing = 0;
let totalExtra = 0;
for (const { name: c, actions } of ALL_TOOLS) {
  const src = Object.keys(actions);
  const doc = docActions(c);
  const missing = src.filter(a => !doc.includes(a));
  const extra = doc.filter(a => !src.includes(a));
  if (missing.length || extra.length) {
    console.log(`--- ${c} (src=${src.length}, doc=${doc.length}) ---`);
    if (missing.length) { console.log(`  MISSING from docs: ${missing.join(", ")}`); totalMissing += missing.length; }
    if (extra.length)   { console.log(`  EXTRA in docs:     ${extra.join(", ")}`);   totalExtra += extra.length; }
  } else {
    console.log(`${c}: OK (${src.length})`);
  }
}
console.log(`\nTotal: ${totalMissing} missing, ${totalExtra} extra`);
if (totalMissing || totalExtra) process.exitCode = 1;
