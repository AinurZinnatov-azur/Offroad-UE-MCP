"""Convert local UE 5.5 TraceAnalyzer output or showroom_memory CSV to diagnostic input.
Writes one new JSON file, never overwrites an earlier capture. Uses no MCP/UE editor connection.
"""
import argparse
import csv
import json
from pathlib import Path
import re
import subprocess


def memory(args):
    with args.input.open(encoding="utf-8-sig", newline="") as stream:
        rows = csv.DictReader(stream)
        fields = rows.fieldnames or []
        if "total_pss" in fields and args.platform == "Android":
            column, divisor = "total_pss", 1024
        elif "ws_mb" in fields and args.platform == "Win64":
            column, divisor = "ws_mb", 1
        else:
            raise ValueError("Expected Android total_pss or Win64 ws_mb in showroom_memory CSV")
        if "utc" not in fields:
            raise ValueError("Missing utc column")
        samples = []
        for row in rows:
            utc = row["utc"]
            if args.start and utc < args.start or args.end and utc >= args.end:
                continue
            if not row[column]:
                raise ValueError("Incomplete memory reading at " + utc)
            samples.append({"utc": utc, "memoryMiB": float(row[column]) / divisor})
    if not samples or len(samples) > 100000:
        raise ValueError("Choose a non-empty window up to 100000 samples")
    return {"setup": {k: getattr(args,k) for k in ("device","platform","scenario","quality","warmup")},
            "source": "showroom_memory." + column, "samples": samples}


def trace(args):
    # Limit output to object records. A debug engine can emit multiple GB of transport logs.
    proc = subprocess.Popen([str(args.analyzer.resolve(strict=True)), str(args.input.resolve(strict=True)),
                             "-no_new_event_log"], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    try:
        result = parse_trace(proc.stdout, args.world, args.clock)
        if proc.wait():
            raise ValueError("TraceAnalyzer failed")
        return result
    finally:
        if proc.poll() is None:
            proc.terminate()
            proc.wait()


def parse_trace(stream, world, clock):
    owners, paths, worlds, rows = {}, {}, set(), []
    complete = False
    current = None
    # Match the cycle converted by TraceAnalyzer to seconds since trace start.
    # RecordingTime is a different clock, resettable during recording.
    fields = re.compile(rb'(\w+)=("[^"]*"|[^ \r\n\t]+)')
    marker = re.compile(rb'Object\.(ObjectLifetimeBegin2?|ObjectLifetimeEnd2?|ObjectEvent|PawnPossess|World|Object)\b')
    def key(s):
        return hex(int(s, 0))
    for line in stream:
        if b"END conv2text" in line:
            complete = True
        if b"Object." in line and not line.startswith(b"\t"):
            match = marker.search(line)
            if match:
                current = match[1].decode()
        if current is None or b"Id=" not in line:
            continue
        data = {k.decode(): v.strip(b'"').decode("utf-8", "replace") for k,v in fields.findall(line)}
        if not ("Id" in data or "PawnId" in data):
            continue
        kind, current = current, None
        obj = key(data.get("Id", data.get("PawnId")))
        if kind == "Object" and "OuterId" in data:
            owners[obj] = key(data["OuterId"])
            paths[obj] = data.get("Path", "")
        elif kind == "World":
            worlds.add(obj)
        elif "Cycle" in data:
            t = re.search(r"\(([-0-9.]+)\)", data["Cycle"])
            if not t:
                continue
            rows.append((obj, float(t[1])*1000, data.get("Event",kind)))
    if not complete:
        raise ValueError("Missing TraceAnalyzer completion marker")
    if not worlds:
        raise ValueError("No Object.World records, cannot attribute events to a world")
    if world is None or key(world) not in worlds:
        raise ValueError("Choose --world from "+str({w:paths.get(w) for w in sorted(worlds)}))
    chosen = key(world)
    events = []
    for obj, at, event in rows:
        ancestor, seen = obj, set()
        while ancestor in owners and ancestor not in worlds and ancestor not in seen:
            seen.add(ancestor)
            ancestor = owners[ancestor]
        if ancestor == chosen:
            events.append({"objectId":obj,"timeMs":round(at,4),"channel":"Object","event":event,
                           "detail":paths.get(obj,"")[:512]})
    if not events or len(events)>100000:
        raise ValueError("Expected 1..100000 attributable object events")
    return {"world":chosen,"clock":clock,"channels":["Object"],"events":events}


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    commands = cli.add_subparsers(dest="command", required=True)
    for command in ("memory","trace"):
        parser = commands.add_parser(command)
        parser.add_argument("input",type=Path)
        parser.add_argument("output",type=Path)
        if command=="trace":
            parser.add_argument("--analyzer",type=Path,required=True)
            parser.add_argument("--clock",required=True)
            parser.add_argument("--world")
        else:
            for field in ("device","platform","scenario","quality","warmup"):
                parser.add_argument("--"+field,required=True)
            parser.add_argument("--start", help="inclusive UTC as in CSV")
            parser.add_argument("--end", help="exclusive UTC as in CSV")
    args = cli.parse_args()
    if args.output.exists():
        cli.error("Use a new report name")
    report = trace(args) if args.command=="trace" else memory(args)
    payload=json.dumps(report,ensure_ascii=False,separators=(",",":")).encode()
    if len(payload)>16*1024*1024:
        cli.error("Report exceeds 16 MiB")
    args.output.parent.mkdir(exist_ok=True,parents=True)
    with args.output.open("xb") as out:
        out.write(payload)
    print(args.output,len(report.get("samples",report.get("events"))))
