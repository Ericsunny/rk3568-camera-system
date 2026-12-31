#!/usr/bin/env python3
"""Replay two entrance30 runs. Never start services, touch hardware or contact a host."""

import argparse
import csv
import json
from pathlib import Path
import re
import struct
import sys

from manifest import FILES, HASH, S26, dump, parse, sha
from media_checks import (assess_events, assess_postroll, assess_rtsp, intervals,
                          read_json, require, uint)
from status_v4 import assess, assess_progress, decode, NS


MODEL = "722d3aca582872b1b9a22ccc7cb3fee48e4c97fe725fcd138655db5ff7d1210d"
PROFILE = dict(kernel="4.19.232 #68", profile="imx415-isp", mode="entrance30",
               main="1920x1080@30", side="640x360", policy="latest15", npu="dmabuf",
               encoder="dmabuf", backend="sdk", storage="emmc", model_sha256=MODEL,
               gop=15, kbps=4000, pre=3, post=2, cooldown=2, ring_mb=64,
               score=0.45, confirmations=3, segment_s=30, max_events=0,
               disk_min_mb=1000, frame_metrics=False)
CONDITIONS = ("boot_id", "aiq_instance", "media_sha256", "libraries_sha256",
              "unit_sha256", "governor", "cpu_list", "clients", "scene")
STEPS = ("guard_ready", "original_idle", "stop_requested", "original_released", "R_started", "R_released",
         "M_started", "M_released", "original_started", "original_ready", "guard_disarmed")


def result(status, reason="", **metrics):
    return dict(status=status, reasons=[reason] if reason else [], metrics=metrics)


def inspect(fn, *args):
    try:
        return fn(*args)
    except (KeyError, FileNotFoundError) as exc:
        return result("UNVERIFIED", str(exc))
    except (ValueError, OSError, TypeError, IndexError, AttributeError, OverflowError,
            struct.error, csv.Error, RecursionError) as exc:
        return result("FAIL", str(exc))


def load_status(folder, name):
    with (folder / name).open(encoding="utf-8") as stream:
        samples = []
        for line in stream:
            if len(samples) >= 3600 or len(line) > 8192:
                raise ValueError("oversized status capture")
            samples.append(json.loads(line))
        return samples


def provenance(locks, folder, role, kind):
    ref = role != "M"
    anchor = read_json(locks / ("reference.json" if ref else "candidate.json"))
    require(anchor["schema"] == 1 and set(anchor["files"]) == set(FILES), "invalid lock")
    if ref:
        require(anchor["release"] == "s26-ssrc-r1" and anchor["manifest_sha256"] == S26,
                "unexpected release")
    else:
        require(HASH.fullmatch(anchor["archive_sha256"]) and re.fullmatch("[0-9a-f]{40}", anchor["source"]),
                "invalid candidate lock")
    observed = (folder / "observed.sha256").read_bytes()
    require(parse(observed) == anchor["files"] and sha(observed) == anchor["manifest_sha256"],
            "mixed or changed package")
    ctx = read_json(folder / "context.json")
    require(ctx["role"] == role and ctx["kind"] == kind, "run provenance")
    require(ctx["schema"] == 1 and ctx["parameters"] == PROFILE and
            ctx["parameters"]["frame_metrics"] is False, "profile mismatch")
    require(ctx["port"] == (8554 if role == "restore" else 18596), "wrong port")
    for k in CONDITIONS:
        require(isinstance(ctx[k], str) and ctx[k].strip(), "empty " + k)
        if k.endswith("_sha256"):
            require(HASH.fullmatch(ctx[k]), "invalid " + k)
    return result("PASS", manifest_sha256=sha(observed))


def drained(row):
    return not any(row[k] for k in ("busy", "pending", "pending_bytes", "queued", "queue_bytes"))


def workload(folder):
    steady = load_status(folder, "steady.jsonl")
    load = load_status(folder, "load.jsonl")
    if not load or not steady:
        return result("UNVERIFIED", "missing workload window")
    # Keep the boundary sample: a restart or gap between windows is a failure.
    progress = assess_progress(steady[-1:] + load, required=4, idle=False)
    if progress["status"] != "PASS":
        return progress
    rows = list(map(decode, load))
    first, last = decode(steady[-1]), rows[-1]
    if not drained(last):
        return result("FAIL", "delivery did not drain")
    require(all(last[k] - first[k] == 3 for k in ("opened", "sealed", "delivered")),
            "expected exactly three delivered events")
    require(not first["opened"] and last["event"] == 3 and last["trigger_kind"] == 3,
            "expected a new selfpath run")
    sessions = read_json(folder / "rtsp/sessions.json")
    times = intervals(sessions)
    counts = {}
    for r in rows:
        ns = r["preview_ns"]
        # rtsp_sample may retain an old value when its lock is busy.
        if not (0 < ns <= r["sent_ns"] and r["sent_ns"] - ns <= NS):
            continue
        require(r["clients"] == sum(start <= ns < end for start, end in times),
                "PLAY count disagrees with v4 capture")
        counts[ns] = r["clients"]
    require(all(counts.get(s["ns"]) == s["clients"] for s in sessions["samples"]),
            "client samples not in v4 capture")
    require(all(first["mono_ns"] <= sessions[k]["play_ns"] < sessions[k]["end_ns"]
                <= last["mono_ns"] for k in ("primary", "secondary", "reconnect")),
            "RTSP outside recording window")
    events = read_json(folder / "events/index.json")["events"]
    for i, event in enumerate(events, 1):
        require(first["mono_ns"] < event["enter_ns"] < event["closed_ns"] <= last["mono_ns"],
                "event outside recording window")
        require(re.fullmatch(r"event_[0-9]{8}-[0-9]{6}-%02d" % i, event["stem"]),
                "invalid event name")
        meta = read_json(folder / "events" / (event["stem"] + ".json"))
        require((meta["epoch"], meta["detector_generation"]) ==
                (last["epoch"], last["generation"]), "event generation mismatch")
        if event.get("last_hit_ns") is not None:
            require(event["last_hit_ns"] >= meta["trigger_result_applied_ns"], "hit before trigger")
        observed = [ns for ns in counts if meta["opened_mono_ns"] <= ns < event["closed_ns"]]
        if not observed:
            return result("UNVERIFIED", "no fresh preview sample in event " + str(i))
        if i == 3 and not (any(ns < times[1][1] for ns in observed) and
                           any(ns >= times[2][0] for ns in observed)):
            return result("UNVERIFIED", "missing preview evidence around reconnect")
        if not any(r["event"] == i and r["cooldown_until_ns"] == event["closed_ns"] + 2*NS
                   for r in rows):
            return result("UNVERIFIED", "no closing cooldown in v4")
        require(any(r["event"] == i and r["trigger_kind"] == 3 and
                    r["trigger_seq"] == meta["trigger_source_frame_seq"] and
                    meta["opened_mono_ns"] <= r["mono_ns"] <= event["closed_ns"]
                    for r in rows), "missing trigger in v4")
    # A segment can close well before its MP4 and receipt become visible.
    # Use the first observed drained snapshot as a conservative lower bound.
    delivered = next(r for r in rows if r["delivered"] == last["delivered"] and drained(r))
    if not events or last["audited_ns"] < max(delivered["now_ns"], events[-1]["closed_ns"]):
        return result("UNVERIFIED", "no audit after final delivery")
    return progress


def recovery(folder):
    state = read_json(folder / "context.json")
    require(state["ready"] is True and state["inflight"] is False and
            state["armed"] == "default" and state["restart_delta"] == 0, "restore state")
    data = load_status(folder, "progress.jsonl")
    progress = assess_progress(data, required=63)
    if progress["status"] != "PASS":
        return progress
    require(data[-1]["mono_ns"] - data[0]["mono_ns"] >= 60 * NS, "recovery span")
    pts = []
    lines = (folder / "preview.framemd5").read_text(encoding="ascii").splitlines()
    require(any(re.fullmatch(r"#tb 0:\s*1/90000", line) for line in lines), "preview time base")
    for row in csv.reader(line for line in lines if not line.startswith("#")):
        require(len(row) == 6 and int(row[0]) == 0 and int(row[4]) > 0 and
                re.fullmatch("[a-fA-F0-9]{32}", row[5].strip()), "invalid framemd5")
        pts.append(int(row[2]))
    require(len(pts) == 31 and all(2850 <= b-a <= 3150 for a, b in zip(pts[1:], pts[2:])),
            "restore RTSP cadence")
    require(state["preview_exit"] == 0 and state["preview_instance"] ==
            progress["metrics"]["instance"], "restore preview instance")
    return progress


def sequence(root):
    rows = read_json(root / "transition.json")
    require(isinstance(rows, list), "invalid transition log")
    for index, row in enumerate(rows):
        require(index < len(STEPS) and row["step"] == STEPS[index], "unexpected transition")
        require(row["ok"] is True, row["step"] + " failed")
        uint(row["mono_ns"], "transition time", 1)
        if index:
            require(row["mono_ns"] > rows[index - 1]["mono_ns"], "transition clock")
    if len(rows) < len(STEPS):
        return result("UNVERIFIED", "incomplete recovery record")
    times = {row["step"]: row["mono_ns"] for row in rows}
    duration = times["guard_disarmed"] - times["guard_ready"]
    require(duration <= 2400 * NS, "maintenance deadline")
    require(times["M_released"] - times["guard_ready"] <= 1800 * NS, "recovery reserve")
    return result("PASS", outage_s=(times["original_ready"] - times["stop_requested"]) / NS)


def equivalent(root):
    contexts = [read_json(root / role / "context.json") for role in ("R", "M", "restore")]
    for k in CONDITIONS:
        if any(ctx[k] != contexts[0][k] for ctx in contexts):
            return result("UNVERIFIED", "incomparable " + k)
    log = {row["step"]: row["mono_ns"] for row in read_json(root / "transition.json")}
    ids = set()
    for role, ctx in zip(("R", "M", "restore"), contexts):
        folder = root / role
        if role == "restore":
            samples = load_status(folder, "progress.jsonl")
            lo, hi = log["original_ready"], log["guard_disarmed"]
        else:
            samples = load_status(folder, "steady.jsonl") + load_status(folder, "load.jsonl")
            lo, hi = log[role + "_started"], log[role + "_released"]
        if not samples:
            return result("UNVERIFIED", "no samples in " + role)
        a = decode(samples[0])
        require(ctx["boot_id"] == a["boot_id"] and ctx["instance"] == a["instance"],
                "context identity mismatch")
        require(lo <= a["mono_ns"] < samples[-1]["mono_ns"] <= hi, "outside service interval")
        require(a["instance"] not in ids, "reused instance")
        ids.add(a["instance"])
    return result("PASS")


def evaluate(locks, root):
    kind = read_json(root / "run.json")["kind"]
    require(kind in ("host-simulation", "board"), "invalid provenance")
    checks = {}
    for role in ("R", "M", "restore"):
        folder = root / role
        checks[role + "/identity"] = inspect(provenance, locks, folder, role, kind)
        if role == "restore":
            checks["restore/health"] = inspect(recovery, folder)
        else:
            checks[role + "/steady"] = inspect(lambda: assess(load_status(folder, "steady.jsonl")))
            checks[role + "/load"] = inspect(workload, folder)
            checks[role + "/rtsp"] = inspect(assess_rtsp, folder)
            checks[role + "/events"] = inspect(assess_events, folder)
            checks[role + "/postroll"] = inspect(assess_postroll, folder)
    checks["transition"] = inspect(sequence, root)
    checks["conditions"] = inspect(equivalent, root)
    statuses = {check["status"] for check in checks.values()}
    overall = next(s for s in ("FAIL", "UNVERIFIED", "PASS") if s in statuses)
    return dict(schema=1, kind=kind, status=overall, checks=checks)


def report(data, out):
    out.mkdir(parents=True, exist_ok=False)
    dump(out / "results.json", data)
    label = "host 模拟" if data["kind"] == "host-simulation" else "board"
    lines = ["# entrance30 · " + label + " · " + data["status"], "",
             "Scope: isolated 18596 comparison and S26 restoration. No deployment approval.", "",
             "| Scene | R (S26) | M (candidate) |", "| --- | --- | --- |"]
    for scene in ("identity", "steady", "load", "rtsp", "events", "postroll"):
        cells = []
        for role in ("R", "M"):
            item = data["checks"][role + "/" + scene]
            m = item["metrics"]
            note = item["status"]
            if "fps" in m:
                note += " · {:.3f} FPS · {:.3f} Hz".format(m["fps"], m["accepted_hz"])
            cells.append(note)
        lines.append("| {} | {} | {} |".format(scene, *cells))
    lines.extend(["", "| Check | Status | Reason |", "| --- | --- | --- |"])
    with (out / "summary.csv").open("w", encoding="utf-8", newline="") as f:
        writer = csv.writer(f)
        writer.writerow(("kind", "check", "status", "fps", "accepted_hz", "reason"))
        for name, item in data["checks"].items():
            note = ", ".join(item["reasons"]).replace("\n", " ").replace("|", "/")
            m = item["metrics"]
            writer.writerow((data["kind"], name, item["status"], m.get("fps"), m.get("accepted_hz"), note))
            lines.append("| {} | {} | {} |".format(name, item["status"], note))
    (out / "report.md").write_bytes(("\n".join(lines) + "\n").encode("utf-8"))


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    for arg in ("locks", "run", "out"):
        cli.add_argument(arg, type=Path)
    args = cli.parse_args()
    try:
        data = evaluate(args.locks, args.run)
        report(data, args.out)
    except (OSError, ValueError, TypeError, KeyError) as exc:
        print("invalid input:", exc, file=sys.stderr)
        return 2
    print(data["kind"], data["status"])
    return {"PASS": 0, "FAIL": 1, "UNVERIFIED": 2}[data["status"]]


if __name__ == "__main__":
    sys.exit(main())
