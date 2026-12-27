#!/usr/bin/env python3
"""Offline verification. No SDK, code build, network or camera required.
Run python3 -IB verify.py. Exit 0 = accepted, 1 = gate failure, 2 = invalid evidence.
"""
import argparse
import csv
import hashlib
import io
import json
from pathlib import Path
import re
import sys
import tarfile

ROOT=Path(__file__).resolve().parent
PRIOR="4eb2c7d65247c5e17938f66bc68ec0d2dcc96eb67fd68b60743303b91d877e24"
EDGES=["M0","F0","M1","F1","F2","M2"]


def check(ok,note):
    if not ok:
        raise ValueError(note)


def text(file):
    return (ROOT/file).read_text(encoding="utf-8")


def table(path):
    return list(csv.DictReader(io.StringIO(text(path))))


def jsonl(path):
    return [json.loads(s) for s in text(path).splitlines() if s]


def digest(data):
    return hashlib.sha256(data).hexdigest()


def sha(file):
    return digest((ROOT/file).read_bytes())


def sums(file):
    manifest={}
    for line in text(file).splitlines():
        value,name=line.split("  ",1)
        check(re.fullmatch("[0-9a-f]{64}",value) and name not in manifest and
              not Path(name).is_absolute() and ".." not in Path(name).parts and
              ROOT in (ROOT/name).resolve().parents,name)
        manifest[name]=value
    return manifest


def sources(archive):
    index=sums("source.sha256")
    info=json.loads(text("recovery.json"))
    check(len(index)==info["controller_retrieved"] and index["kernel.records"]==sha("kernel.log"),
          "raw index and kernel data")
    for name in ("edge.py","retry.py","assess.py","targets.sha256"):
        check(index[name]==sha(name),name)
    for name in EDGES+["R1","R2"]:
        for p in (ROOT/"trials"/name).iterdir():
            check(sha(p)==index[name+"/"+p.name],p.name)
    if archive:
        check(digest(archive.read_bytes())==info["archive"],"return archive")
        with tarfile.open(archive,"r:gz") as tf:
            members=tf.getmembers()
            check(len(members)==1+len(index) and {p.name for p in members}==
                  set(index)|{"ARCHIVE.sha256"},"return file set")
            for p in members:
                check(p.isfile(),p.name)
                value=digest(tf.extractfile(p).read())
                check(value==index.get(p.name,sha("source.sha256")),p.name)
    return index


def check_stream(k,folder,nominal):
    frames=table(folder/"main.csv")
    side=table(folder/"main.csv.side.csv")
    accepted=[v for v in side if v["result"]=="accepted"]
    meta=json.loads(text(folder/"main.csv.meta"))
    proc=json.loads(text(folder/"exit.json"))
    log=text(folder/"service.log")
    check(meta["clock"]=="CLOCK_MONOTONIC" and not meta["truncated"] and not meta["write_error"] and
          meta["seen"]==meta["stored"]==meta["completed_total"]==len(frames)==int(nominal["frames"]) and
          len(accepted)==int(nominal["accepted"]) and proc["rc"]==int(nominal["exit"]),k+" totals")
    check(log.count("[fault-sim]")==1 and log.count("DQBUF: Input/output error")==1 and
          "recording=disabled" in log and "writer sealed=0 failed=0 refused=0" in log and
          "gaps=0 missing=0" in log and "copy_bytes=0 returned=%d"%len(frames) in log and
          log.count("selfpath released gen=1 ")==1 and
          not any(s in log for s in ("IDR unavailable","RKNN cleanup failed","selfpath failure ",
                                      "capture shutdown pid=","synchronous recovery")),k+" CLI")
    for i,f in enumerate(frames):
        check(i==int(f["frame_seq"]) and int(f["epoch"])==1+int(i>=int(nominal["dqbuf"])-1) and
              f["completed"]==f["input_dmabuf"]=="1" and
              0<int(f["driver_timestamp_ns"])<=int(f["dq_mono_ns"])<=int(f["encode_done_mono_ns"])<=
              int(f["input_return_mono_ns"])<=int(f["qbuf_done_mono_ns"]),k+" ownership")
        if i and f["epoch"]==frames[i-1]["epoch"]:
            check((int(f["driver_sequence"])-int(frames[i-1]["driver_sequence"]))%2**32==1,k+" sequence")
    for row in accepted:
        f=frames[int(row["frame_seq"])]
        check(row["policy"]=="latest15" and row["driver_seq"]==f["driver_sequence"] and
              row["stamp_ns"]==f["driver_timestamp_ns"] and row["epoch"]==row["generation"]==
              row["packet_generation"]==f["epoch"] and row["dq_total"]==row["q_total"] and
              int(row["stamp_ns"])<=int(row["dq_ns"])<=int(row["scale_done_ns"])<=int(row["qbuf_ns"])<=
              int(row["ready_ns"])<=int(row["apply_ns"]),k+" identity")
    check({v["epoch"] for v in accepted}=={v["epoch"] for v in frames},k+" generations")
    return len(frames),len(accepted)


def prior_failure():
    folder=Path("previous-B2")
    for key,val in sums(folder/"source.sha256").items():
        check(sha(folder/key)==val,key)
    msg=text(folder/"service.log")
    check("observation worker stop gen=2 status=256" in msg and
          "worker_fault=1" in msg and "RKNN cleanup failed" not in msg and
          json.loads(text(folder/"exit.json"))["rc"]==1 and
          len(table(folder/"main.csv"))==765 and len(table(folder/"main.csv.side.csv"))==376,
          "original non-instrumented failure")


def validate_offline():
    cases=["before_last_check","closing_during_send","streamoff_error","release_queue_error","release_pool_error"]
    tests={}
    for line in text("comparison.log").splitlines():
        if line.startswith("BUILD "):
            _,role,platform,n=line.split()
            key=role,platform,int(n)
            check(key not in tests,key)
            tests[key]=[]
        if line.startswith("TRIAL "):
            match=re.fullmatch(r"TRIAL (\w+)\s+parent_rc=(-?\d+) worker_fault=(\d+) reaped=(\d+)",line)
            check(match,line)
            case,rc,wf,done=match.groups()
            failure=int(case in cases[2:] or (role=="merged" and case==cases[1]))
            check(int(rc)==-failure and int(wf)==failure and done=="1",line)
            tests[key].append(case)
    check(set(tests)=={(role,arch,i) for role in ["merged","fixed"] for arch in ["host","qemu"]
                       for i in range(1,6 if arch=="host" else 2)} and all(v==cases for v in tests.values()),
          "fixture matrix")
    log=text("comparison-events.log")
    check(log.count("fixture system_send rc=-1 errno=32")==6 and log.count("fixture system_send rc=144 errno=0")==6
          and log.count("status=256")==42,"host actual sends and cleanup failures")

def check_frames(index,order):
    # The exporter adds just one column. Rebuild the 28 original files, with their exact bytes.
    for label,name in (("raw.csv","main.csv"),("side.csv","main.csv.side.csv")):
        lines=(ROOT/label).read_bytes().splitlines(keepends=True)
        check(lines[0].startswith(b"run,"),label)
        buckets={k:[lines[0][4:]] for k in order}
        for line in lines[1:]:
            key,body=line.split(b",",1)
            buckets[key.decode("ascii")].append(body)
        for key,rows in buckets.items():
            check(digest(b"".join(rows))==index[key+"/"+name],"source data "+key+" "+label)


def extra_checks(orders,events,measurements):
    service=table("service.csv")
    recovery=json.loads(text("recovery.json"))
    check(recovery["old_pair_before"]==recovery["old_pair_after_restore"] and
          recovery["capture_exit"]==0 and recovery["before"]==recovery["after"],"original service")
    check(recovery["targets"]==sha("targets.sha256"),"target manifest")
    check([r["point"] for r in service]==["read01","restored","livefinal"] and
          all(r["health"]==r["preroll_ready"]=="1" and r["orphans"]=="1" and
              all(r[k]=="0" for k in ("clients","event","errors","gaps","stale","orphan_bytes",
                                       "recovery_count","encoder_failures","return_failures"))
              for r in service),"service telemetry")
    check(service[0]["owner"]!=service[1]["owner"]==service[2]["owner"] and
          int(service[2]["completed"])>int(service[1]["completed"]),"new service")
    for action in ("pause","start_production","production","restore_started"):
        check(sum(ev["action"]==action for ev in events)==1,action)
    cpu=table("controls.csv")
    check([r["run"] for r in cpu]==orders and all(int(r["samples"])>0 and int(r["peak_mC"])<72000
          for r in cpu),"conditions")
    check(all(row["gaps"]==row["side_breaks"]==row["send_lost"]==0 for row in measurements["epochs"]),
          "per-generation counters")
    for row in measurements["runs"]:
        check(row["returned"]==row["frames"]==row["completed"] and
              row["preready"]==1+int(row["inject"]!=0),"return and preroll "+row["run"])

def recompute(archive):
    check(sha("recompute.py")==PRIOR,"the original gates were modified")
    index=sources(archive)
    sys.path.insert(0,str(ROOT))
    import recompute as frozen
    from edge import check_edge
    from retry import series
    prior_failure()
    validate_offline()
    measures,gates=frozen.evaluate(ROOT)
    frozen.proof(ROOT,measures,gates)
    orders=EDGES+frozen.ORDER+["R1","R2"]
    check_frames(index,frozen.ORDER)
    matrix=table("matrix.csv")
    check(orders==[r["run"] for r in matrix],"22-run sequence")
    events=jsonl("events.jsonl")
    extra_checks(orders,events,measures)
    launches=[e for e in events if e["action"] in ("edge_launch","launch","retry_launch")]
    stops=[e for e in events if e["action"] in ("edge_stopped","stopped","retry_stopped")]
    observations=[e for e in events if e["action"] in ("edge_diagnostic","diagnostic","retry_diagnostic")]
    check(all([e["run"] for e in group]==orders for group in (launches,stops,observations)), "controller")
    check(sum(int(r["dqbuf"])>0 for r in matrix)==20 and
          sum(int(r["format_failures"]) for r in matrix)==3,"injection counts")
    versions=sums("targets.sha256")
    prior=sums("prior-targets.sha256")
    check(all(prior[k]==v for k,v in versions.items() if k.startswith("base/")) and
          all(prior["main/"+k[5:]]==v for k,v in versions.items() if k.startswith("orig/")),
          "previous packages")
    group={r:{k.split("/",1)[1]:v for k,v in versions.items() if k.startswith(r+"/")}
           for r in ("base","orig","main")}
    check(all(len(v)==13 for v in group.values()) and
          all({k for k,v in group["main"].items() if v!=group[r][k]}=={"evrec","SHA256SUMS"}
              for r in ("base","orig")),"build scope")
    check(len({v["evrec"] for v in group.values()})==3,"different binaries")
    logs=text("board.log").split("=== ")[1:]
    check([s[:2] for s in logs]==frozen.ORDER and all(
          digest(s[3:].encode("utf-8"))==index[s[:2]+"/service.log"] for s in logs),"main logs")
    inst=[]
    attempts=[]
    for row,start,stop,obs in zip(matrix,launches,stops,observations):
        k=row["run"]
        role="base" if k[0]=="A" else "orig" if k[0]=="M" else "main"
        check(row["role"]==role and row["sha256"]==group[role]["evrec"] and
              int(row["seconds"])==start["seconds"] and int(row["dqbuf"])==start["fault"] and
              int(row["exit"])==stop["rc"] and int(row["frames"])==obs["completed"] and
              int(row["accepted"])==obs["accepted"] and start["ns"]<stop["ns"]<=obs["ns"],k+" controller")
        check(("boundary.so" in row["command"])==(k in EDGES) and
              ("fmt.so" in row["command"])==k.startswith("R") and
              ("LD_PRELOAD=" in row["command"])==(k not in frozen.ORDER),k+" library scope")
        if k in frozen.ORDER:
            continue
        folder=ROOT/"trials"/k
        n,a=check_stream(k,folder,row)
        result=json.loads(text(folder/"result.json"))
        check(result=={z:v for z,v in obs.items() if z not in ("action","run","ns")},k+" result vs events")
        if k in EDGES:
            edge=check_edge(folder)
            check(all(result[key]==v for key,v in edge.items()),k+" send timeline")
            inst.append(dict(run=k,frames=n,accepted=a,serial=edge["serial"],late_driver=edge.get("driver",""),
                        last_accepted=edge.get("last_adopted",""),poll=edge.get("poll",""),
                        eof=edge.get("eof",""),sent=edge.get("sent",""),errno=edge.get("error",""),
                        worker_fault=edge["worker_fault"],exit=edge["exit"],hold_ns=edge.get("hold_ns",""),
                        retire_ns=edge["retire_ns"],send_ns=edge.get("send_ns","")))
        else:
            trial=series(folder)
            check({z:v for z,v in trial.items() if z!="run"}==result,k+" retry")
            attempts.append(trial)
    check([t["serial"] for t in inst]==[0,0,110,110,320,320],"probe selection")
    gates["controlled_send"]=all(t["exit"]==int(t["run"] in ("M1","M2")) for t in inst)
    gates["retry_and_exhaustion"]=[t["process_rc"] for t in attempts]==[0,2]
    before=jsonl("before.jsonl")
    check(len(before)==63 and all(v["frame"]["health"]==v["frame"]["preroll_ready"]==1 and
          not any(v["frame"][k] for k in ("return_failures","encoder_failures","gaps","clients","event","busy"))
          for v in before),"initial health")
    check(all(a["frame"]["completed"]<b["frame"]["completed"] for a,b in zip(before,before[1:])),"initial progress")
    check(all(x["gaps"]==0 for x in measures["epochs"]),
          "sequence across all matrix epochs")
    gates["host_stop_cases"]=True
    data={k+".csv":frozen.render(v) for k,v in measures.items()}
    data["gates.json"]=(json.dumps({k:v for k,v in gates.items() if k not in
        ("controlled_send","retry_and_exhaustion","host_stop_cases")},indent=2)+"\n").encode()
    data["timing.csv"]=frozen.render(inst)
    data["retries.csv"]=frozen.render(attempts)
    outcome=dict(acceptance="PASS" if all(gates.values()) else "FAIL",gates=gates,
                 diagnostics=len(inst),matrix=len(frozen.ORDER),retry=len(attempts),injected_dqbuf=20,injected_s_fmt=3,
                 matrix_frames=sum(x["frames"] for x in measures["runs"]),
                 matrix_accepted=sum(x["accepted"] for x in measures["runs"]),
                 frames_all=sum(int(x["frames"]) for x in matrix),accepted_all=sum(int(x["accepted"]) for x in matrix),
                 restored=measures["restoration"][0])
    data["result.json"]=(json.dumps(outcome,indent=2)+"\n").encode()
    return data,outcome


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("--archive",type=Path,help="also check all files in the private board capture archive")
    p.add_argument("--out",type=Path,help="recompute into a new directory")
    args=p.parse_args()
    if args.out is None or (ROOT/"SHA256SUMS").exists():
        files=sums("SHA256SUMS")
        for key,value in files.items():
            check(sha(key)==value,"file digest "+key)
        check(all(k in files for k in ("verify.py","recompute.py","report.md","raw.csv","side.csv","result.json",
                                       "matrix.csv","gates.json","timing.csv","retries.csv")),"evidence index")
        print("SHA256 verified",len(files))
    results,summary=recompute(args.archive)
    if args.out:
        args.out.mkdir()
    for key,data in results.items():
        if args.out:
            (args.out/key).write_bytes(data)
        else:
            check((ROOT/key).read_bytes().replace(b"\r\n",b"\n")==data,"replay differs: "+key)
    print(json.dumps(summary,sort_keys=True))
    return 0 if summary["acceptance"]=="PASS" else 1


if __name__=="__main__":
    sys.dont_write_bytecode=True
    try:
        sys.exit(main())
    except Exception as exc:
        print("Evidence verification error:",repr(exc),file=sys.stderr)
        sys.exit(2)
