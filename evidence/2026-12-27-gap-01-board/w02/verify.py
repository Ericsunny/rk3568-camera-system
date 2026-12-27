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


def validate_capture(row, bundle):
    name = row["id"]
    split = name == "G02"
    telemetry = health(bundle, row)
    table = list(csv.DictReader(io.StringIO(bundle["main.csv"])))
    data = [{k: int(v) for k, v in r.items()} for r in table]
    log = bundle["service.log"]
    verdict = json.loads(bundle["result.json"])
    meta = json.loads(bundle["main.csv.meta"])
    require(meta["stored"] == meta["completed_total"] == meta["seen"] == len(data)
            == verdict["frames"] <= 4096 and meta["capacity"] == 4096 and
            not (meta["truncated"] or meta["write_error"]) and
            meta["clock"] == "CLOCK_MONOTONIC" and meta["schema"] == 1, "incomplete")
    require(not verdict["issues"] and len(data) >= (665 if split else 500), "short or failed")
    require("copy_bytes=0 returned=%d" % len(data) in log
            and "failed=0 refused=0" in log, "return accounting")
    epochs = {}
    for i, entry in enumerate(data):
        t = [entry[k] for k in ("driver_timestamp_ns", "dq_mono_ns", "encode_done_mono_ns",
                                "input_return_mono_ns", "qbuf_done_mono_ns")]
        require(t == sorted(t) and t[0] > 0 and entry["completed"] == entry["input_dmabuf"]
                == 1 and i == entry["frame_seq"] and not entry["buffer_flags"] & 64, "order")
        if i:
            require(entry["epoch"] in (data[i-1]["epoch"], data[i-1]["epoch"]+1), "epoch jump")
        epochs.setdefault(entry["epoch"], []).append(entry)
    require(list(epochs) == ([1, 2] if split else [1]) and len(epochs)
            == len(verdict["epochs"]) == meta["epochs"], "epochs")
    for epoch, group in epochs.items():
        for lo, hi in zip(group, group[1:]):
            require((hi["driver_sequence"]-lo["driver_sequence"]) % (2**32) == 1
                    and hi["driver_timestamp_ns"] > lo["driver_timestamp_ns"], "lost frame")
        dt = group[-1]["driver_timestamp_ns"]-group[0]["driver_timestamp_ns"]
        fps = (len(group)-1)*10**9/dt
        hold = sorted((r["qbuf_done_mono_ns"]-r["dq_mono_ns"])/10**6 for r in group)
        metrics = {("p%d" % p): hold[math.ceil(p*len(hold)/100)-1] for p in (50, 95, 99)}
        metrics.update(count=len(hold), maximum=max(hold))
        v = verdict["epochs"][epoch-1]
        require(v["fps"] == fps and v["hold"] == metrics and len(hold) > 60
                and 29.9 <= fps <= 30.1 and metrics["p99"] < 33.33, "epoch metrics")
        print("%s epoch=%d frames=%d fps=%.6f hold99=%.6f ms" %
              (name, epoch, len(group), fps, metrics["p99"]))
    opts = json.loads(bundle["launch.json"])
    require(opts["env"].get("CAMERA_GAP_KMSG") == (None if name == "G00" else "rkisp-vir0"),
            "evidence setup")
    require(re.findall(r"capture_gap evidence=(\S+)", log) ==
            ([] if name == "G00" else ["rkisp-vir0"] * len(epochs)), "evidence on reopen")
    counts = re.findall(r"capture_gap_summary ([^\n]+)", log)
    require(counts, "summary")
    fields = dict.fromkeys(("gaps", "missing", "isp_pressure_hint", "link_error_hint", "conflict",
                            "unknown", "duplicate", "backward", "reopen_boundaries", "incomplete"), 0)
    fields["reopen_boundaries"] = int(split)
    require({k: int(n) for k, n in re.findall(r"(\w+)=(\d+)", counts[-1])}
            == fields == verdict["counts"], "ledger")
    require(log.count("[fault-sim]") == log.count("capture reopened") ==
            log.count("capture_gap reason=reopen") == int(split), "fault count")
    if name == "G01":
        require(telemetry[-1]["view"]["frame"]["gaps"] == 0, "published gaps")
    if split:
        left, right = epochs[1][-1], epochs[2][0]
        t0, t1 = left["driver_timestamp_ns"], right["driver_timestamp_ns"]
        require("dqbuf:120" in opts["argv"] and "DQBUF: Input/output error" in log
                and len(epochs[1]) == 119 and len(epochs[2]) >= 480 and t1 > t0, "injection")
        marker = ("capture_gap reason=reopen epoch=2 prev_epoch=1 seq=%d prev_seq=%d "
                  "missing=0 missing_known=0 from_ns=%d to_ns=%d")
        require(marker % (right["driver_sequence"], left["driver_sequence"], t0, t1)
                in log, "reopen boundary")
        print("G02 reopen=1 interval=%.6f ms missing_known=0" % ((t1-t0)/1e6))
    return len(data)


if __name__ == "__main__":
    hashes()
    matrix = list(csv.DictReader(io.StringIO(read("matrix.csv"))))
    require([r["id"] for r in matrix] == ["G00", "G01", "G02"], "GAP matrix")
    total = sum(validate_capture(r, read_run(r["id"])) for r in matrix)
    recovery()
    print("PASS GAP-01 total=%d" % total)
