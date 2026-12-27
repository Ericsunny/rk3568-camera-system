"""Offline checks of #68 results. No hardware access or external packages."""
from pathlib import Path
import csv
import gzip
import hashlib
import io
import json
import math
import re
from statistics import median

ROOT = Path(__file__).resolve().parent


def require(ok, condition):
    if not ok:
        raise ValueError(condition)


def read(path):
    return (ROOT / path).read_text(encoding="utf-8")


def packed(path):
    return gzip.decompress((ROOT / path).read_bytes()).decode("utf-8")


def hashes():
    for folder in (ROOT.parent, ROOT.parent / "w01", ROOT):
        manifest = folder / "SHA256SUMS"
        if not manifest.exists() and folder == ROOT.parent:
            continue  # top-level packaging may be in progress
        entries = manifest.read_text(encoding="utf-8").splitlines()
        names = set()
        for line in entries:
            digest, name = line.split("  ", 1)
            obj = (folder / name).resolve()
            require(folder in obj.parents and name not in names, "manifest path")
            require(hashlib.sha256(obj.read_bytes()).hexdigest() == digest, name)
            names.add(name)
        require(entries, "empty manifest")


def read_run(name):
    return json.loads(packed("data/" + name + ".json.gz"))


def evaluate_clocks(c, fixed):
    require(c["gov"] == ["interactive", "rknpu_ondemand", "dmc_ondemand"], "governors")
    if fixed:
        require(c["cpu"] == [1800000] * 8 + [1800000000], "cpu")
        require(c["npu"] == [1000000000] * 6 and c["uv"] == 950000, "npu")
        require(c["dmc"] == [1560000000] * 5, "dmc")
    else:
        require(c["cpu"][:2] == [408000, 1992000], "cpu range")
        require(c["npu"][:2] == [200000000, 1000000000], "npu range")
        require(c["dmc"][:2] == [324000000, 1560000000], "dmc range")


def health(data, row):
    stamps = [json.loads(s) for s in data["samples.jsonl"].splitlines()]
    initial = json.loads(data["identity.json"])
    fixed = row["profile"] == "H"
    observe = row["kind"] == "observe"
    before, within, after = json.loads(data["state.json"])
    for state in (before, within, after):
        evaluate_clocks(state["clocks"], fixed)
    if fixed:
        require(before["clocks"]["steps"] == after["clocks"]["steps"], "DVFS transition")
    require(initial["cpu"] == ["0-3"] * len(initial["pids"]), "affinity")
    require(json.loads(data["launch.json"])["argv"] == initial["argv"][0], "command drift")
    require(json.loads(data["exit.json"])["rc"] == 0, "exit")
    for sample in stamps:
        require(max(sample["temp"]) < 72000 and sample["available"] >= 350000
                and sample["free"] >= 1032, "resource threshold")
        require(sample["pids"] == initial["pids"], "pid")
        evaluate_clocks(sample["clock"], fixed)
        v = sample["view"]
        if v is not None:
            f = v["frame"]
            require(not (v["errors"] or v["closing"] or v["conflicts"]), "supervisor")
            require(not any(f[k] for k in ("gaps", "failed", "encoder_failures",
                        "return_failures", "packet_alloc_failures", "recovery_count",
                        "throttled")), "pipeline")
            if observe:
                require(not v["delivered"] and not any(f[k] for k in
                        ("event", "segment", "opened", "admitted", "streak", "clients")),
                        "observation side effect")
    for a, b in zip(stamps, stamps[1:]):
        require([t["start"] for t in a["tasks"]] == [t["start"] for t in b["tasks"]], "restart")
        if a["view"] is not None:
            lo, hi = a["view"], b["view"]
            require(lo["instance"] == hi["instance"] and 0 < hi["now_ns"] - lo["now_ns"]
                    <= 2000000000 and hi["frame"]["completed"] > lo["frame"]["completed"],
                    "status timeline")
    return stamps


def pts_check(raw, count):
    require("#tb 0: 1/90000" in raw, "time base")
    pts = [int(l.split(",")[2]) for l in raw.splitlines() if l.startswith("0,")]
    diff = [y - x for x, y in zip(pts, pts[1:])]
    require(len(pts) == count and 2850 <= min(diff) <= max(diff) <= 3150, "decoder PTS")
    return min(diff), max(diff)


def recovery():
    info = json.loads(read("restore-summary.json"))
    snaps = [json.loads(s) for s in packed("restore-status.jsonl.gz").splitlines()]
    require(len(snaps) == info["n"] == 63, "recovery length")
    require(len({(s["owner"], s["recorder"], s["instance"]) for s in snaps}) == 1,
            "production instance")
    frames = [s["frame"] for s in snaps]
    for s, f in zip(snaps, frames):
        require(s["orphans"] == 1 and not any(s[k] for k in ("errors", "pending", "queued",
                "admission", "orphan_bytes", "closing")), "production queue")
        require(f["health"] == f["epoch"] == f["generation"] == f["volume_state"]
                == f["preroll_ready"] == 1 and not any(f[k] for k in ("gaps", "failed",
                "encoder_failures", "return_failures", "packet_alloc_failures",
                "recovery_count", "stale", "throttled")), "production health")
    for a, b in zip(frames, frames[1:]):
        require(0 < b["complete_ns"] - a["complete_ns"] <= 2000000000 and
                b["completed"] > a["completed"] and b["accepted"] > a["accepted"], "stall")

    def delta(k):
        return frames[-1][k] - frames[0][k]

    fps = delta("completed") * 1e9 / delta("complete_ns")
    hz = delta("accepted") * 1e9 / delta("valid_ns")
    require(fps == info["fps"] and 29.9 <= fps <= 30.1 and hz == info["hz"]
            and 14.9 <= hz <= 15.1, "formal rate")
    lo, hi = pts_check(read("restore-preview.log"), 31)
    require((lo, hi) == (info["pts_min"], info["pts_max"]), "production PTS")
    events = [json.loads(s) for s in read("events.jsonl").splitlines()]
    end = next(s for s in events if s["action"] == "production")
    require(end["state"] == "active" and not end["errors"] and int(end["restarts"]) == 0
            and int(end["main"]) == snaps[0]["owner"], "service")
    require(not any(s["action"] in ("restore_error", "aftercare_error",
            "restore_warnings") for s in events), "recovery issue")
    for key in ("default", "aftercare"):
        e = next(s for s in events if s["action"] == key)
        evaluate_clocks(e["clocks"], False)
        if key == "default":
            require(e["clocks"]["npu"][2:] == [600000000] * 4
                    and e["clocks"]["uv"] == 825000, "NPU restoration")
        else:
            require(e["topology"], "media graph")
    raw = read("board.log")
    require(all(k in raw for k in ("CURRENT_READY", "armed=default", "old_pair_verified",
            "AFTERCARE_OK", "NRestarts=0", "capture exit=0")), "boot or restore proof")
    print("RESTORED %.6f FPS %.6f Hz, 31 preview frames, 63 status samples" % (fps, hz))


def validate_players(data):
    players = json.loads(data["players.json"])
    require(len(players) == 2 and data["addr"].split()[0] == "lo", "local namespace")
    for idx, result in enumerate(players):
        require(pts_check(data["decode%d" % idx], 180) ==
                (result["min_delta"], result["max_delta"]), "preview")
        require(result["rc"] == 0 and result["regular"], "preview status")


def check_media(data):
    start = data["media.json"].index("{")
    stream = json.JSONDecoder().raw_decode(data["media.json"][start:])[0]["streams"][0]
    check = json.loads(data["media-check.json"])
    names = {x["name"]: x for x in json.loads(data["files.json"])}
    files = json.loads(read("delivery.json"))
    delivery = json.loads(files["delivery"])
    meta = json.loads(files["metadata"])
    size = int(stream["nb_read_packets"])
    require(stream["codec_name"] == "h264" and (stream["width"], stream["height"]) ==
            (1920, 1080) and size >= 120, "MP4 format")
    require(check["rc"] == 0 and "progress=end" in check["log"] and
            int(re.findall(r"^frame=(\d+)$", check["log"], re.M)[-1]) == size and
            int(re.findall(r"^drop_frames=(\d+)$", check["log"], re.M)[-1]) == 0, "decode")
    require(not meta["write_error"] and not meta["source_gap_count"]
            and not meta["detection_pipeline"] and meta["actual_preroll_ms"] >= 3000
            and meta["last_driver_seq"] - meta["first_driver_seq"] + 1 == size, "event")
    require(delivery["status"] == "complete" and delivery["video_frames"] == size,
            "delivery")
    for index, key in (("source_json", "metadata_sha256"), ("source_video", "source_sha256"),
                       ("output_video", "output_sha256")):
        require(names[delivery[index]]["sha256"] == delivery[key], key)
    raw = files["packets"]
    require(hashlib.sha256(raw.encode()).hexdigest() == delivery["packet_log_sha256"],
            "packet list hash")
    packets = list(csv.DictReader(io.StringIO(raw)))
    require(sum(int(p["bytes"]) for p in packets) == meta["bytes"]
            == names[delivery["source_video"]]["size"], "size")
    require(packets[0]["decodable_start"] == "1" and len(packets) == size and
            all(int(b["frame_seq"]) == int(a["frame_seq"]) + 1 and
                float(b["capture_ms"]) > float(a["capture_ms"])
                for a, b in zip(packets, packets[1:])), "packet order")
    print("M01 frames=%d stream=%s s lead=%.1f ms" %
          (size, stream["duration"], meta["actual_preroll_ms"]))


def check_equivalence():
    # Raw pixels, private annotations and tensor bytes stay out of this package.
    inputs = json.loads(read("inputs.json"))
    gates = json.loads(packed("probes.json.gz"))
    heads = list(csv.DictReader(io.StringIO(packed("heads.csv.gz"))))
    baseline = None
    require(len(gates) == 4 and len(heads) == 4*414, "probe size")
    for i, label in enumerate(("sdk-full", "sdk-sampled", "nc8-full", "nc8-sampled")):
        blob = gates[label]
        summary = blob["validated"]["summary"]
        require(blob["exit"]["status"] == 0 and summary["variant"] == label, "probe exit")
        require(summary["hash"] == inputs["tensors"] and
                summary["tsv_hash"] == summary["reference_digest"] == inputs["boxes"] and
                summary["exact_tsv"] and summary["max_delta"] == 0, "matching outputs")
        rows = [r for r in heads if r["variant"] == label]
        require([(int(x["frame"]), int(x["head"])) for x in rows] ==
                [(j, k) for j in range(46) for k in range(9)], "head order")
        for r in rows:
            h = int(r["head"])
            c, grid = [64, 80, 1][h % 3], 80 >> (h//3)
            require([int(r[k]) for k in ("channels", "grid", "bytes")] ==
                    [c, grid, c*grid*grid], "tensor shape")
        require(sum(int(r["bytes"]) for r in rows) == summary["bytes"] == 56028000,
                "output bytes")
        frames = [line.split("\t") for line in blob["frames"].splitlines()]
        require(len(frames) == 46 and sum(int(row[3]) for row in frames) == 153 and
                [240+2*int(row[1]) for row in frames if row[5] == "1"] ==
                [292, 294, 296, 298, 300], "detections")
        sample = ([r["sha256"] for r in rows], frames)
        if baseline is None:
            baseline = sample
        require(sample == baseline, "variant hashes")
        marker = ("gate ok variant=%d frames=46 tensors=414 boxes=153 hits=5 mean=%d "
                  "input_sync=46/46 bind=%d sdk=%s")
        require(marker % (i, 6 if i%2 else 46, 9 if i >= 2 else 0, "0/0" if i >= 2
                           else "46/46") in blob["raw"], "instrumented counters")
    print("MATCH 4 variants, 46 frames, 414 tensors and 153 boxes per variant")


def score(row, data, module):
    from tempfile import TemporaryDirectory
    files = {"samples.jsonl", "service.log", "exit.json", "main.csv", "main.csv.meta",
             "main.csv.side.csv", "main.csv.side.1.csv", "main.csv.side.2.csv", "players.json"}
    with TemporaryDirectory() as tmp:
        folder = Path(tmp)
        for name in files.intersection(data):
            (folder / name).write_bytes(data[name].encode("utf-8"))
        verdict = module.assess_run(folder, row)
    require(verdict == json.loads(data["result.json"]), "replay mismatch " + row["id"])
    return verdict


def production_accounting(row, data, verdict):
    log = data["service.log"]
    held = re.findall(r"copy_bytes=0 returned=(\d+)", log)
    done = re.findall(r"capture exit=0 last_completed=(\d+)", log)
    require(len(held) == 1 and held == done, "capture returns")
    if row["csv"] == "1":
        require(int(held[0]) == json.loads(data["main.csv.meta"])["seen"], "all frames")
    if row["preview"] == "1":
        validate_players(data)
    if row["id"] == "M01":
        check_media(data)
    if row["kind"] == "observe":
        o = verdict["observation"]
        require(o["worker_fault"] == 0 and not verdict["delivered"], "observation")
    return int(held[0])

def extra_timing(data, verdict):
    """Independent check on sequential jobs and pending vs applied time."""
    stamps = [json.loads(l)["view"]["frame"] for l in data["samples.jsonl"].splitlines()]
    rate = verdict["rates"]
    i, j = rate["view_start"], rate["view_end"]
    delta = stamps[j]["accepted"] - stamps[i]["accepted"]
    elapsed = stamps[j]["valid_ns"] - stamps[i]["valid_ns"]
    rate2 = delta*10**9/elapsed
    require(rate["accepted_hz"] == rate2 and elapsed >= 90*10**9, "acceptance timestamps")
    region = stamps[i:j+1]
    require(all(x["accepted"] <= x["received"] and x["health"] == 1
                and x["generation"] == x["epoch"] == 1 for x in region), "view")
    out = dict(id=verdict["id"], ns_delta=elapsed, delta=delta, hz=rate2, legacy_hz=rate["old_hz"],
               snapshots=len(region), valid_later_than_main=sum(x["valid_ns"] > x["complete_ns"]
                                                                for x in region))
    if "frames" not in verdict:
        return out
    f = verdict["frames"]
    main = list(csv.DictReader(io.StringIO(data["main.csv"])))
    t0 = int(main[0]["driver_timestamp_ns"]) + 20*10**9
    t1 = t0+90*10**9
    src = [(int(r["epoch"]), int(r["driver_sequence"]), int(r["driver_timestamp_ns"]))
           for r in main if t0 <= int(r["driver_timestamp_ns"]) < t1]
    valid = []
    for k in ("main.csv.side.csv", "main.csv.side.1.csv", "main.csv.side.2.csv"):
        if k in data:
            valid.extend(r for r in csv.DictReader(io.StringIO(data[k])) if r["result"] == "accepted")
    have = {(int(s["epoch"]), int(s["driver_seq"]), int(s["stamp_ns"])) for s in valid}
    batch = [s for s in valid if t0 <= int(s["apply_ns"]) < t1]
    require(len(src) == f["N"] and sum(key in have for key in src) == f["V"]
            and len(batch) == f["M"], "independent counts")
    valid_times = [int(x["apply_ns"]) for x in valid]
    for idx in range(i, j+1):
        sample = stamps[idx]
        n = sample["accepted"]
        require(n > 0 and n <= len(valid_times) and sample["valid_ns"] == valid_times[n-1],
                "timestamp does not match accepted counter")
    require(all(b > a for a, b in zip(valid_times, valid_times[1:])), "application order")
    services = [int(r["ready_ns"])-int(r["dq_ns"]) for r in batch]
    tail = sorted(services[1:])
    require(tail[0] > 0, "job duration")
    ages = sorted(int(x["apply_ns"])-int(x["stamp_ns"]) for x in batch)
    holds = sorted(int(x["qbuf_done_mono_ns"])-int(x["dq_mono_ns"]) for x in main
                   if t0 <= int(x["driver_timestamp_ns"]) < t1)
    p99 = lambda a: a[(len(a)*99+99)//100-1]/1e6
    require(p99(ages) == f["age99"] and p99(holds) == f["main99"], "latency")
    out.update(M=len(batch), N=len(src), V=f["V"], jobs=len(tail), mean_ms=sum(tail)/len(tail)/1e6,
               p50_ms=tail[(len(tail)+1)//2-1]/1e6, p95_ms=tail[(len(tail)*95+99)//100-1]/1e6,
               p99_ms=p99(tail), maximum_ms=tail[-1]/1e6,
               over_budget_all=sum(3*x > 100000000 for x in services), main99=f["main99"])
    return out


def paired(stats):
    pairs = []
    for i in "1234":
        x, y = stats["SB"+i], stats["SF"+i]
        pairs.append(dict(pair=i, mean_saved_ms=x["mean_ms"]-y["mean_ms"],
                          p99_saved_ms=x["p99_ms"]-y["p99_ms"],
                          main_hold_delta=y["main99"]/x["main99"]-1,
                          coverage_gain=y["V"]/y["N"]-x["V"]/x["N"]))
    gain = median(x["mean_saved_ms"] for x in pairs)
    tail = median(x["p99_saved_ms"] for x in pairs)
    hold = median(x["main_hold_delta"] for x in pairs)
    n = sum(x["mean_saved_ms"] > 0 for x in pairs)
    controls = {}
    for tag in ("B", "F"):
        reference = median(stats["S"+tag+str(i)]["hz"] for i in range(1,5))
        for j in ("1", "2"):
            k = "C" + tag + j
            obs = stats[k]["hz"]
            controls[k] = dict(hz=obs, ref=reference, drift=obs-reference,
                               crossed=(obs >= 29.9) != (reference >= 29.9))
    result = dict(pairs=pairs, mean_ms=gain, p99_ms=tail, hold_ratio=hold, faster=n,
                  controls=controls, timing_pass=n >= 3 and gain > 0 and tail > 0 and hold <= 0.1)
    return result



def assess_all():
    # sys.path narrowed through -I. Import the frozen board scorer after hashes.
    import sys
    sys.path.insert(0, str(ROOT))
    import review

    check_equivalence()
    records = list(csv.DictReader(io.StringIO(read("matrix.csv"))))
    events = [json.loads(s) for s in read("events.jsonl").splitlines()]
    verdicts = [e["run"] for e in events if e["action"] == "verdict"
                and not e["run"].startswith("G")]
    results = {}
    stats = {}
    total = 0
    for row in records:
        k = row["id"]
        if k not in verdicts:
            continue
        require(re.fullmatch("[A-Z]{1,2}[0-9]{1,2}", k) and k not in results, "duplicate")
        data = read_run(k)
        health(data, row)
        d = results[k] = score(row, data, review)
        total += production_accounting(row, data, d)
        if "rates" in d:
            stats[k] = extra_timing(data, d)
        if "frames" in d:
            f = d["frames"]
            print("%s N=%d V=%d M=%d plan=%.6f main99=%.6f age99=%.6f issues=%s" %
                  (k, f["N"], f["V"], f["M"], f["plan"], f["main99"], f["age99"], d["issues"]))
        elif "rates" in d:
            print("%s valid=%.6f Hz issues=%s" % (k, d["rates"]["accepted_hz"], d["issues"]))
    require(list(results) == verdicts, "missing verdict")
    print("ALL_STREAMS %d frames returned including baseline, warmup and tails" % total)
    recovery()
    if (ROOT / "short.json").exists():
        short = review.gates({k: v for k, v in results.items() if k != "LF1"})
        require(short == json.loads(read("short.json")), "short decision")
        timing = paired(stats)
        require(timing == json.loads(read("paired.json")), "timing mismatch")
        require({k: v["drift"] for k, v in timing["controls"].items()} == short["controls"], "drift")
        print("SHORT", short)
        print("PAIRED %.6f ms mean, %.6f ms P99 saved" % (timing["mean_ms"], timing["p99_ms"]))
        if "LF1" in results:
            require(short["passed"], "invalid long measurement")
            d = results["LF1"]
            print("LONG", d["rates"])
    else:
        short = {"passed": False}
    require(stats == json.loads(read("timing.json")), "auxiliary timings")
    accepted = (short["passed"] and timing["timing_pass"] and "LF1" in results and not results["LF1"]["issues"]
                and len(verdicts) == len(records) == 20
                and not any(e["action"] == "abort" for e in events))
    print("ARCH-02", "PASS" if accepted else "NOT ACCEPTED")
    return accepted


if __name__ == "__main__":
    hashes()
    raise SystemExit(0 if assess_all() else 1)
