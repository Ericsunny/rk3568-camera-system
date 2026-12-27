#!/usr/bin/env python3
"""REOPEN-02. Recompute from the recorded rows with Python 3, no device access."""
import argparse
import csv
import json
import math
import re
import statistics
from pathlib import Path

HERE = Path(__file__).resolve().parent
ORDER = "A0 B0 A1 B1 B2 A2 A3 B3 B4 A4 A5 B5 B6 A6".split()
POS = [0, 120, 121, 121, 120, 120, 121]
MS = 1_000_000
NS = 1000 * MS


def check(test, name):
    if not test:
        raise ValueError(name)


def grouped(source):
    data = {name: [] for name in ORDER}
    with source.open(encoding="utf-8", newline="") as f:
        for row in csv.DictReader(f):
            data[row.pop("run")].append(row)
    return data


def stats(a):
    return statistics.median(a), sorted(a)[math.ceil(len(a) * .95) - 1], max(a)


def between(a, b, key):
    return int(b[key]) - int(a[key])


def rate(a, key):
    return (len(a) - 1) * NS / between(a[0], a[-1], key)


def stamp(log, pattern):
    found = re.findall(pattern, log, re.M)
    check(len(found) == 1, (pattern, found))
    m = found[0]
    return tuple(map(int, m if isinstance(m, tuple) else [m]))


def per_run(name, frames, side, log, irqs, sensors, observe):
    fault = POS[int(name[1])]
    candidate = name[0] == "B"
    n = 1 + int(bool(fault))
    ep = list(map(str, range(1, n + 1)))
    tag = name + " "
    check(len(frames) >= 300 and len(irqs) == 2 and bool(observe), tag + "input")
    check([int(x["frame_seq"]) for x in frames] == list(range(len(frames))), tag + "index")
    check(all(x["completed"] == x["input_dmabuf"] == "1" and
              int(x["driver_timestamp_ns"]) <= int(x["dq_mono_ns"]) <= int(x["encode_done_mono_ns"]) <=
              int(x["input_return_mono_ns"]) <= int(x["qbuf_done_mono_ns"]) for x in frames), tag + "owner")
    check([x["epoch"] for x in frames] == (["1"] * (fault-1) + ["2"] * (len(frames)-fault+1)
          if fault else ["1"] * len(frames)), tag + "epochs")
    check(all("latest15" == x["policy"] for x in side), tag + "policy")
    accepted = [x for x in side if x["result"] == "accepted"]
    for x in accepted:
        f = frames[int(x["frame_seq"])]
        check(x["generation"] == x["packet_generation"] == x["epoch"] == f["epoch"] and
              x["driver_seq"] == f["driver_sequence"] and x["stamp_ns"] == f["driver_timestamp_ns"],
              tag + "accepted identity")
        check(int(x["dq_total"]) == int(x["q_total"]) and
              int(x["stamp_ns"]) <= int(x["dq_ns"]) <= int(x["scale_done_ns"]) <= int(x["qbuf_ns"]) <=
              int(x["ready_ns"]) <= int(x["apply_ns"]), tag + "side ownership")
    check(all(between(a,b,"apply_ns") > 0 for a,b in zip(accepted,accepted[1:])), tag+"order")
    check("copy_bytes=0 returned=%d" % len(frames) in log and "worker_fault=0" in log
          and "observation accepted=%d " % len(accepted) in log
          and "writer sealed=0 failed=0 refused=0" in log and "recording=disabled" in log
          and "IDR unavailable" not in log and "selfpath exit" not in log
          and log.count("[fault-sim]") == n-1 and log.count("capture reopened ") == n-1
          and log.count("selfpath start gen=") == log.count("selfpath retire gen=") == n,
          tag + "process, output and recovery count")
    check("reopen_boundaries=%d incomplete=0" % (n-1) in log and
          "capture_gap_summary gaps=0 missing=0" in log, tag + "accounting")
    check(len(re.findall(r"selfpath detector cleanup pid=\d+ begin_ns=\d+ end_ns=\d+ status=0",log))
          == (n if candidate else 0),tag+"detector exit")
    check(all(x["policy_ok"]=="1" for x in observe),tag+"frequency policy")
    groups = []
    fgs, sgs = [], []
    for e in ep:
        f = [x for x in frames if x["epoch"] == e]
        a = [x for x in accepted if x["epoch"] == e]
        fgs.append(f)
        sgs.append(a)
        check(len(f)>1 and len(a)>1,tag+"empty generation")
        gaps = sum(between(x, y, "driver_sequence") % 2**32 != 1 for x,y in zip(f,f[1:]))
        max_dt = max(between(x, y, "driver_timestamp_ns") for x,y in zip(f,f[1:]))
        check(all(between(x,y,"driver_timestamp_ns")>0 for x,y in zip(f,f[1:])),tag+"monotonic")
        ages = [(int(x["apply_ns"])-int(x["stamp_ns"]))/MS for x in a]
        hz = rate(a, "apply_ns")
        groups.append(dict(run=name,epoch=e,frames=len(f),first_seq=f[0]["driver_sequence"],
            last_seq=f[-1]["driver_sequence"],gaps=gaps,fps=rate(f,"driver_timestamp_ns"),
            max_interval_ms=max_dt/MS,accepted=len(a),accepted_hz=hz,coverage_pct=100*len(a)/len(f),
            age_p50_ms=stats(ages)[0],age_p95_ms=stats(ages)[1],age_max_ms=stats(ages)[2],
            side_breaks=max(int(x["driver_breaks"]) for x in a),send_lost=max(int(x["send_lost"]) for x in a)))
    ages = [(int(x["apply_ns"])-int(x["stamp_ns"]))/MS for x in accepted]
    row = dict(run=name,inject=fault,frames=len(frames),gaps=sum(x["gaps"] for x in groups),
               completed=sum(int(x["completed"]) for x in frames),returned=stamp(log,r"copy_bytes=0 returned=(\d+)")[0],
               accepted=len(accepted),other_results=len(side)-len(accepted),coverage_pct=100*len(accepted)/len(frames),
               age_p50_ms=stats(ages)[0],age_p95_ms=stats(ages)[1],age_max_ms=max(ages),
               rkvenc_irq=between(*irqs,"rkvenc"),rga_irq=between(*irqs,"rga"),npu_irq=between(*irqs,"npu"),
               preready=log.count("预录就绪"),compat=log.count("Compatibility mode will be enabled"),
               ack=log.count("selfpath released gen=1 "),fallback=log.count("selfpath synchronous recovery"))
    check([x["point"] for x in irqs]==["before","after"],tag+"IRQ points")
    check(row["completed"] == row["returned"] == len(frames),tag+"completions")
    if not fault:
        return row,groups,None
    a,b = fgs[0][-1],fgs[1][0]
    x,y = sgs[0][-1],sgs[1][0]
    end,begin = int(a["driver_timestamp_ns"]),int(b["driver_timestamp_ns"])
    apply1,apply2 = map(int,(x["apply_ns"],y["apply_ns"]))
    check((end,begin)==stamp(log,r"capture_gap reason=reopen epoch=2 .*from_ns=(\d+) to_ns=(\d+)"),
          tag+"independent gap")
    old,ret = stamp(log,r"selfpath retire gen=1 pid=(\d+) reason=stop ns=(\d+)")
    new,start = stamp(log,r"selfpath start gen=2 pid=(\d+) ns=(\d+)")
    idx,on = stamp(log,r"capture reopened epoch=2 next_seq=(\d+) used=1 stream_on_ns=(\d+)")
    check(old!=new and idx==fault-1 and int(a["qbuf_done_mono_ns"])<=ret<on<begin and
          apply1<=ret and int(b["dq_mono_ns"])<=start<=apply2,tag+"restart timeline")
    trans = [(t,v) for t,v in sensors if ret<=t<=on]
    check(len(trans)==2 and [v for _,v in trans]==[0,1],tag+"sensor transition")
    t0,t1 = [t for t,_ in trans]
    r = dict(run=name,inject=fault,last_ns=end,first_ns=begin,apply_old_ns=apply1,apply_new_ns=apply2,
        main_ms=(begin-end)/MS,dq_ms=between(a,b,"dq_mono_ns")/MS,apply_ms=(apply2-apply1)/MS,
        last_to_retire_ms=(ret-end)/MS,retire_to_sensor_off_ms=(t0-ret)/MS,
        sensor_off_to_on_ms=(t1-t0)/MS,sensor_on_to_streamon_ms=(on-t1)/MS,
        streamon_to_first_ms=(begin-on)/MS,retire_to_streamon_ms=(on-ret)/MS,
        first_to_apply_ms=(apply2-begin)/MS,ack_ms="",side_close_ms="",main_close_open_ms="",
        detector_finish_ms="",overlap_ms="",open_to_reap_ms="")
    if candidate and row["ack"] == 1:
        u,v,w = stamp(log,r"selfpath released gen=1 begin_ns=(\d+) end_ns=(\d+) received_ns=(\d+)")
        d,e = stamp(log,r"selfpath detector cleanup pid=%d begin_ns=(\d+) end_ns=(\d+) status=0" % old)
        i,j,k = stamp(log,r"capture recovery main_close_ns=(\d+) released_ns=(\d+) open_done_ns=(\d+) rc=0")
        z, = stamp(log,r"capture recovery old_gen=1 reap_done_ns=(\d+) rc=0")
        check(ret<=u<=v<=w<=i<=t0<=j<=t1<=on<=k<=z<int(b["dq_mono_ns"]) and
              v<=d<=e<=z and z<start and row["fallback"]==0,tag+"confirmed release and reap")
        r.update(ack_ms=(w-ret)/MS,side_close_ms=(v-u)/MS,main_close_open_ms=(k-i)/MS,
                 detector_finish_ms=(e-d)/MS,overlap_ms=max(0,min(k,e)-max(i,d))/MS,open_to_reap_ms=(z-k)/MS)
    return row,groups,r


def evaluate(path):
    frames = grouped(path/"raw.csv")
    results = grouped(path/"side.csv")
    irqs = grouped(path/"irq.csv")
    sample = grouped(path/"conditions.csv")
    sensors = [(int(t)*1000,int(v)) for t,v in re.findall(
        r"^\d+,\d+,(\d+),[^;]*;imx415 1-001a: s_stream: ([01])\.",(path/"kernel.log").read_text(encoding="utf-8"),re.M)]
    logs = (path/"board.log").read_text(encoding="utf-8").split("=== ")
    service = {z[:2]:z[3:] for z in logs[1:] if z[:2] in ORDER and z[2]=='\n'}
    counts,epochs,reopen = [],[],[]
    for name in ORDER:
        row,parts,gap = per_run(name,frames[name],results[name],service[name],irqs[name],sensors,sample[name])
        counts.append(row)
        epochs.extend(parts)
        if gap:
            reopen.append(gap)
    check(len(reopen)==12 and len(epochs)==26,"matrix size")
    index = {r["run"]:r for r in reopen}
    pairs = []
    for pos in range(1,7):
        a,b = (index[c+str(pos)] for c in "AB")
        r = dict(pair=pos,inject=POS[pos])
        for k in ("main_ms","dq_ms","apply_ms","retire_to_sensor_off_ms"):
            r["base_"+k],r["candidate_"+k],r["gain_"+k] = a[k],b[k],a[k]-b[k]
        pairs.append(r)
    summary = []
    for label in "AB":
        for metric in list(reopen[0])[6:]:
            data = [r[metric] for r in reopen if r["run"][0]==label and r[metric]!=""]
            if not data:
                continue
            p50,p95,mx = stats(data)
            summary.append(dict(group=label,metric=metric,n=len(data),p50=p50,p95=p95,maximum=mx))
    def val(label,metric,key):
        return next(r[key] for r in summary if r["group"]==label and r["metric"]==metric)
    gain = val("A","main_ms","p50")-val("B","main_ms","p50")
    gates = {
        "main_p50_gain_ge_50ms":gain>=50,
        "main_p95_no_higher":val("B","main_ms","p95")<=val("A","main_ms","p95"),
        "accepted_p50_no_higher":val("B","apply_ms","p50")<=val("A","apply_ms","p50"),
        "in_epoch_continuity":not any(row["gaps"] for row in counts),
        "owner_and_generation":all(row["completed"]==row["returned"]==row["frames"] for row in counts),
        "all_six_confirmed":all(row["ack"]==int(row["run"][0]=="B" and bool(row["inject"]))
                                and row["fallback"]==0 for row in counts),
        "observed_overlap":all(r["overlap_ms"]!="" and r["overlap_ms"]>0 for r in reopen if r["run"][0]=="B"),
    }
    return {"runs":counts,"epochs":epochs,"reopen":reopen,"pairs":pairs,"summary":summary},gates


def csv_rows(p):
    with p.open(encoding="utf-8",newline="") as fd:
        return list(csv.DictReader(fd))


def proof(path, tables, gates):
    kernel = (path/"kernel.log").read_text(encoding="utf-8")
    events = [json.loads(line) for line in (path/"events.jsonl").read_text(encoding="utf-8").splitlines()]
    def events_of(action):
        return [e for e in events if e["action"]==action]
    def only(action):
        e, = events_of(action)
        return e
    segments = csv_rows(path/"segments.csv")
    counts = tables["runs"]
    check([s["run"] for s in segments] == ORDER == only("matrix_complete")["runs"],"schedule")
    check([e["run"] for e in events_of("diagnostic")]==ORDER and
          [e["run"] for e in events_of("stopped") if e["rc"]==0]==ORDER,"exit")
    check([e["run"] for e in events_of("launch")]==ORDER,"launch order")
    for row, seg, start, done in zip(counts,segments,events_of("launch"),events_of("diagnostic")):
        check(row["frames"]==int(seg["stored"])==int(seg["completed"])==done["completed"]
              and row["accepted"]==int(seg["accepted"])==done["accepted"]
              and row["inject"]==int(seg["inject"])==start["fault"]
              and int(seg["epochs"])==row["preready"]==1+int(start["fault"]>0)
              and start["seconds"]==int(seg["requested_s"])==(26 if row["inject"] else 23)
              and int(seg["exit"])==0, "count/injection "+row["run"])
        if row["inject"]:
            gap = next(z for z in tables["reopen"] if z["run"]==row["run"])
            check(gap["main_ms"]==done["gap_ms"] and gap["apply_ms"]==done["apply_ms"] and
                  row["ack"]==done["ack"],"live / replay consistency")
    info = json.loads((path/"recovery.json").read_text(encoding="utf-8"))
    check(info["media_before"]==info["media_after"] and info["same_boot"] and
          info["old_pair_before"]==info["old_pair_after_stop"] and info["aiq_before"]==info["aiq_after"]
          and info["before"]==info["after"] and info["before"]["gov"]==["interactive","rknpu_ondemand","dmc_ondemand"],
          "topology, boot, old files, 3A, clocks")
    prod = only("production")
    check(only("guarded")["ns"]<info["armed"]<=only("pause")["ns"]<info["stopped"]<
          only("matrix_complete")["ns"]<only("restore_started")["ns"]<only("start_production")["ns"]
          <prod["ns"]<=info["finished"] and not prod["errors"] and prod["state"]=="active"
          and int(prod["restarts"])==0,"restore order")
    restore = (path/"restore.log").read_text(encoding="utf-8")
    check(restore.count("armed=default")>=2 and restore.count("CURRENT_READY")>=2 and
          restore.count("owner_verified")>=2 and restore.count("old_pair_verified")>=2 and
          restore.count("ActiveState=active")==3 and restore.count("NRestarts=0")==3 and
          "[service] capture exit=0" in restore and "AFTERCARE_OK" in restore and
          "original_service_active_no_test_processes" in restore, "service and slot")
    samples = [json.loads(l) for l in (path/"progress.jsonl").read_text(encoding="utf-8").splitlines()]
    fs = [s["frame"] for s in samples]
    check(len(samples)==63 and all(s["owner"]==int(prod["main"]) and s["instance"]==samples[0]["instance"]
          and s["orphans"]==1 and s["orphan_bytes"]==0 and not any(s[k] for k in
          ["pending","queued","errors","conflicts","closing"]) for s in samples),"restored supervisor")
    check(all(f["health"]==f["preroll_ready"]==1 and f["opened"]==f["sealed"]==0 and
          not any(f[k] for k in ("clients","event","segment","stale","recovery_count","gaps",
          "failed","encoder_failures","return_failures","packet_alloc_failures")) for f in fs),"restored frames")
    check(all(b["completed"]>a["completed"] and b["accepted"]>a["accepted"] for a,b in zip(fs,fs[1:])),"live progress")
    pts = [int(l.split(",")[2]) for l in (path/"preview.log").read_text(encoding="utf-8").splitlines() if l.startswith("0,")]
    diffs = [b-a for a,b in zip(pts,pts[1:])]
    check(len(pts)==31 and 2850<=min(diffs)<=max(diffs)<=3150, "decoded PTS")
    def hz(key,clock):
        return between(fs[0],fs[-1],key)*NS/between(fs[0],fs[-1],clock)
    klog = [x for x in kernel.splitlines() if re.match(r"^\d+,\d+,\d+,",x)]
    seq = [int(l.split(",")[1]) for l in klog]
    check(seq==list(range(seq[0],seq[-1]+1)), "kmsg overrun")
    last = int(csv_rows(path/"irq.csv")[-1]["ns"])
    links = [int(l.split(",")[2])*1000 for l in klog if "No link between dphy and sensor" in l]
    check(all(t>last and t>only("start_production")["ns"] for t in links),"dphy warning in test")
    tables["restoration"] = [dict(window_s=(info["finished"]-info["armed"])/NS,decoded=len(pts),
        min_pts_step=min(diffs),max_pts_step=max(diffs),samples=len(fs),
        first_completed=fs[0]["completed"],last_completed=fs[-1]["completed"],
        first_accepted=fs[0]["accepted"],last_accepted=fs[-1]["accepted"],
        complete_span_s=between(fs[0],fs[-1],"complete_ns")/NS,
        valid_span_s=between(fs[0],fs[-1],"valid_ns")/NS,
        fps=hz("completed","complete_ns"),accepted_hz=hz("accepted","valid_ns"),
        kmsg_records=len(seq),compat_ioctls=kernel.count("rga2: unknown ioctl cmd!"),
        isp_zero=kernel.count("lose frame:0"),dphy_after=len(links))]
    gates["service_restored"] = 29.9<hz("completed","complete_ns")<30.1 and 14.9<hz("accepted","valid_ns")<15.1
    combined = []
    side = csv_rows(path/"side.csv")
    conditions = csv_rows(path/"conditions.csv")
    for label in "AB":
        def group(rows):
            return [x for x in rows if x["run"][0]==label]
        run = group(counts)
        ep = group(tables["epochs"])
        c = group(conditions)
        check(len(c)==sum(int(x["samples"]) for x in group(segments)) and all(
              [x[k+"_gov"] for k in ["cpu","npu","dmc"]]==info["before"]["gov"] for x in c),"frequency samples")
        ages = [(int(x["apply_ns"])-int(x["stamp_ns"]))/MS for x in group(side) if x["result"]=="accepted"]
        nr = sum(x["frames"] for x in run)
        a,b,mx = stats(ages)
        def values(key):
            return "/".join(map(str,sorted({int(x[key]) for x in c if x[key]})))
        combined.append(dict(group=label,frames=nr,accepted=len(ages),coverage_pct=100*len(ages)/nr,
            min_fps=min(x["fps"] for x in ep),max_fps=max(x["fps"] for x in ep),
            min_hz=min(x["accepted_hz"] for x in ep),max_hz=max(x["accepted_hz"] for x in ep),
            age_p50_ms=a,age_p95_ms=b,age_max_ms=mx,max_intra_ms=max(x["max_interval_ms"] for x in ep),
            compat=sum(x["compat"] for x in run),venc_irq=sum(x["rkvenc_irq"] for x in run),
            extra_irq_runs=sum(x["rkvenc_irq"]>x["frames"] for x in run),
            rga_irq=sum(x["rga_irq"] for x in run),npu_irq=sum(x["npu_irq"] for x in run),
            samples=len(c),cpu_khz=values("cpu_khz"),npu_hz=values("npu_hz"),dmc_hz=values("dmc_hz"),
            main_threads=values("main_threads"),worker_threads=values("worker_threads")))
    tables["combined"] = combined

def render(rows):
    import io
    output = io.StringIO()
    writer = csv.DictWriter(output,fieldnames=list(rows[0]),lineterminator="\n")
    writer.writeheader()
    for row in rows:
        writer.writerow({key:("%.6f"%item if isinstance(item,float) else item) for key,item in row.items()})
    return output.getvalue().encode("utf-8")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out",type=Path,help="write recomputed tables into a new directory")
    opt = ap.parse_args()
    tables, gates = evaluate(HERE)
    proof(HERE, tables, gates)
    data = {k+".csv":render(v) for k,v in tables.items()}
    data["gates.json"] = (json.dumps(gates,indent=2)+"\n").encode("utf-8")
    if opt.out:
        opt.out.mkdir(parents=True,exist_ok=False)
    for name,b in data.items():
        if opt.out:
            (opt.out/name).write_bytes(b)
        else:
            check((HERE/name).read_bytes().replace(b"\r\n",b"\n")==b,"changed result "+name)
    for r in tables["summary"]:
        if r["metric"] in ["main_ms","apply_ms","overlap_ms"]:
            print("{group} {metric} n={n} P50={p50:.6f} P95={p95:.6f} max={maximum:.6f}".format(**r))
    print(json.dumps(gates,sort_keys=True))
    if not all(gates.values()):
        raise SystemExit(1)


if __name__ == "__main__":
    main()
