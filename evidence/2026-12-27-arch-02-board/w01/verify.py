"""Run with Python 3.8+ in this directory. No device access."""
import csv
import gzip
import hashlib
import json
import math
import re
from pathlib import Path

root = Path(__file__).resolve().parent


def read(name):
    return (root / name).read_text(encoding="utf-8")


def validate(value, message):
    if not value:
        raise ValueError(message)


def source(name):
    return json.loads(read(name))


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


for row in read("SHA256SUMS").splitlines():
    expected, path = row.split("  ", 1)
    validate(digest(root / path) == expected, path)
meta = source("identity.json")
validate(digest(root / "package.sha256") == meta["package_manifest"], "package")
artifacts = {k: v for v, k in [r.split("  ", 1) for r in read("package.sha256").splitlines()]}
validate(len(artifacts) == 12 and artifacts["evrec"] == meta["executable"], "binary")
timeline = [json.loads(row) for row in read("events.jsonl").splitlines()]
events = {s["action"]: s for s in timeline}
validate(events["stopped"]["rc"] == 0 and events["stopped"]["run"] == "G00", "capture status")
validate("AttributeError" in events["abort"]["trace"], "expected controller failure")
validate("high" not in events and "temporary_clock_write" not in events, "unexpected tuning")
validate(events["production"]["state"] == "active" and not events["production"]["errors"], "restart")
validate(events["aftercare"]["topology"], "media graph")
validate("orphan=1" in read("after-stop.log") and "capture exit=0" in read("after-stop.log"), "old orphan")
validate(read("board.log").count("old_pair_verified") >= 3, "orphan check")
status = [json.loads(line) for line in gzip.decompress((root / "restore-status.jsonl.gz").read_bytes()).splitlines()]
frames = [v["frame"] for v in status]
validate(len(frames) == 63 and len({(v["owner"], v["recorder"], v["instance"]) for v in status}) == 1, "progress")
validate(all(not v["errors"] and v["orphans"] == 1 and not v["orphan_bytes"] for v in status), "supervisor")
validate(all(v["epoch"] == v["generation"] == v["health"] == v["preroll_ready"] == 1 and
             all(v[field] == 0 for field in ["gaps", "encoder_failures", "return_failures", "failed", "recovery_count"])
             for v in frames), "stream health")


def difference(key):
    return frames[-1][key] - frames[0][key]


fps = difference("completed") * 1e9 / difference("complete_ns")
rate = difference("accepted") * 1e9 / difference("valid_ns")
preview = read("restore-preview.log").splitlines()
pts = [int(line.split(",")[2]) for line in preview
       if re.fullmatch(r"0,\s*-?\d+,\s*-?\d+,\s*\d+,\s*\d+,\s*[0-9a-f]{32}", line)]
validate("#tb 0: 1/90000" in preview and len(pts) == 31 and
         all(2850 <= b - a <= 3150 for a, b in zip(pts, pts[1:])), "preview")
summary = source("restore-summary.json")
validate(fps == summary["fps"] and rate == summary["hz"] and 29.9 <= fps <= 30.1
         and 14.9 <= rate <= 15.1, "restoration")
validate("armed=default" in read("board.log") and "CURRENT_READY" in read("board.log"), "boot")
print("RESTORED frames=%d fps=%.6f accepted=%d hz=%.6f decode=%d" %
      (difference("completed"), fps, difference("accepted"), rate, len(pts)))
rows = list(csv.DictReader(read("raw.csv").splitlines()))
if meta["task"] == "GAP-01":
    info = source("main.csv.meta")
    validate(not info["truncated"] and not info["write_error"] and
             len(rows) == info["completed_total"] == info["stored"] == info["seen"] == 626, "CSV")
    times, holds = [], []
    for i, m in enumerate(rows):
        data = {k: int(v) for k, v in m.items()}
        seq = [data[v] for v in ["driver_timestamp_ns", "dq_mono_ns", "encode_done_mono_ns",
                                  "input_return_mono_ns", "qbuf_done_mono_ns"]]
        validate(data["frame_seq"] == i and data["epoch"] == data["completed"] == data["input_dmabuf"] == 1
                 and data["driver_sequence"] == i + 2 and seq == sorted(seq), "frame %d" % i)
        times.append(seq[0])
        holds.append((seq[-1] - seq[1]) / 1e6)
    measured = (len(rows) - 1) * 1e9 / (times[-1] - times[0])
    tail = sorted(holds)[math.ceil(.99 * len(rows)) - 1]
    expect = source("result.json")
    validate(measured == expect["epochs"][0]["fps"] and tail == expect["epochs"][0]["hold"]["p99"], "sample")
    validate(all(v == 0 for v in expect["counts"].values()) and "returned=626" in read("service.log"), "gap summary")
    state = source("capture-state.json")
    for irq in csv.DictReader(read("irq.csv").splitlines()):
        n = irq["irq"]
        validate(state[-1]["irq"][n] - state[0]["irq"][n] == int(irq["delta"]), "IRQ " + n)
    total = [r for r in csv.DictReader(read("replay.csv").splitlines()) if r["scenario"] == "forward"]
    validate([r["managed"] for r in total] == ["0", "1"] and all((r["gaps"], r["missing"], r["reopen"]) ==
             ("7", "8", "1") for r in total), "board scripted replay")
    print("G00 frames=%d fps=%.6f hold_p99_ms=%.6f" % (len(times), measured, tail))
else:
    validate(meta["task"] == "ARCH-02" and len(rows) == 2 and
             all(r["rc"] == "1" and r["camera"] == r["model_execution"] == "0"
                 and r["case"] + "_rc=1" in read("test.log") for r in rows), "invalid arguments")
    validate("PASS_SYNTHETIC" in read("qemu.log"), "synthetic SDK control")
    print("ARCH-02 CLI rejection cases=2. Live model tests were not reached in this window.")
print("Verified the incomplete window. No branch acceptance is implied.")
