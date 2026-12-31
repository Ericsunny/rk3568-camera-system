"""Offline entrance30 evidence readers. No subprocesses, video or network access.

See write_media in test_media_checks.py for the complete export format.
Board CLOCK_MONOTONIC nanoseconds are used for PLAY/exit, status samples,
actions and detector timestamps. Packet log milliseconds have their own origin.
"""
import csv
import hashlib
import json
import re
import struct
from pathlib import Path


class MissingEvidence(Exception):
    pass


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def uint(value, name, minimum=0):
    require(type(value) is int and minimum <= value < 2**64, name)
    return value


def read_json(path):
    def unique(pairs):
        obj = dict(pairs)
        require(len(obj) == len(pairs), "duplicate JSON key")
        return obj

    return json.loads(path.read_text(encoding="utf-8"), object_pairs_hook=unique)


def check_folder(root, name, check):
    folder = Path(root) / name
    metrics = {}
    try:
        require(not folder.is_symlink(), "redirected directory")
        for member in folder.iterdir():
            require(not member.is_symlink() and member.is_file(), "unexpected member")
        check(folder, metrics)
        return dict(status="PASS", reasons=[], metrics=metrics)
    except (FileNotFoundError, KeyError, MissingEvidence) as exc:
        status, reason = "UNVERIFIED", str(exc)
    except (ValueError, TypeError, OSError, csv.Error, OverflowError, RecursionError) as exc:
        status, reason = "FAIL", str(exc)
    return dict(status=status, reasons=[name + ": " + reason], metrics=metrics)


def decode(report, count):
    require(report["strict_software"] is True and uint(report["rc"], "decode rc") == 0
            and uint(report["errors"], "decode errors") == 0, "decoder failure")
    require(uint(report["frames"], "decoded frames", 1) == count, "decoded frame count")


def ssrc(session):
    match = re.fullmatch(r"RTP/AVP/TCP;unicast;interleaved=\d+-\d+;ssrc=([0-9A-Fa-f]{8})",
                         session["transport"])
    require(match and int(match[1], 16), "invalid Transport SSRC")
    return int(match[1], 16)


def packets(path, expected):
    """Read wire headers, not sender logs. Only the first 13/14 bytes are exported."""
    previous, timestamp, fragment = None, None, None
    frames = singles = fragments = 0
    marked = vcl = False
    with path.open("r", encoding="ascii", newline="") as f:
        rows = csv.reader(f, strict=True)
        require(next(rows, None) == ["header_hex", "payload_len"], "RTP CSV header")
        for header, length in rows:
            raw = bytes.fromhex(header)
            require(len(raw) in (13, 14), "RTP prefix length")
            first, pt, seq, ts, source, nal = struct.unpack("!BBHIIB", raw[:13])
            require(first == 0x80 and pt & 127 == 96 and not nal & 128, "RTP/NAL header")
            require(source == expected, "RTP SSRC mismatch")
            require(previous is None or seq == (previous + 1) % 65536, "RTP sequence gap")
            if timestamp is not None:
                delta = (ts - timestamp) % 2**32
                require((0 < delta < 2**31) if marked else delta == 0, "RTP timestamp/marker")
            previous, timestamp, marked = seq, ts, bool(pt & 128)
            kind = nal & 31
            require(1 <= int(length) <= 1400, "RTP payload length")
            if kind == 28:
                require(len(raw) == 14 and int(length) > 2, "truncated FU-A")
                fu = raw[13]
                start, end, kind = bool(fu & 128), bool(fu & 64), fu & 31
                require(not fu & 32 and not (start and end) and 1 <= kind <= 23, "FU-A flags")
                require(start == (fragment is None), "FU-A start")
                require(start or fragment == (nal, kind), "FU-A type changed")
                require(end or int(length) == 1400, "short intermediate FU-A")
                fragment = None if end else (nal, kind)
                fragments += int(end)
            else:
                require(len(raw) == 13 and 1 <= kind <= 23 and fragment is None, "single NAL")
                singles += 1
            vcl |= kind in (1, 5)
            if marked:
                require(fragment is None and vcl, "incomplete access unit")
                frames += 1
                vcl = False
    if previous is None:
        raise MissingEvidence("empty RTP trace")
    require(marked and fragment is None, "unterminated access unit")
    if not singles or not fragments:
        raise MissingEvidence("single NAL and FU-A coverage required")
    return frames


CLIENTS = ("primary", "secondary", "reconnect")


def intervals(sessions):
    times = []
    for name in CLIENTS:
        s = sessions[name]
        start = uint(s["play_ns"], "PLAY", 1)
        end = uint(s["end_ns"], "exit", start + 1)
        times.append((start, end))
    (a, b), (c, d), (e, f) = times
    require(max(a, c) < d <= e < min(b, f), "concurrency/reconnect timeline")
    return times


def check_rtsp(folder, metrics):
    sessions = read_json(folder / "sessions.json")
    times = intervals(sessions)
    require(set(sessions) == set(CLIENTS) | {"samples"}, "unexpected session")
    require(ssrc(sessions["primary"]) not in
            (ssrc(sessions["secondary"]), ssrc(sessions["reconnect"])), "concurrent SSRC collision")
    previous = run = longest = 0
    for sample in sessions["samples"]:
        ns = uint(sample["ns"], "sample time", previous + 1)
        online = sum(start <= ns < end for start, end in times)
        require(uint(sample["clients"], "client count") == online, "client count mismatch")
        if ns - previous > 3_000_000_000:
            run = 0
        run = run + 1 if online == 2 and ns < times[1][1] else 0
        longest, previous = max(longest, run), ns
    metrics["concurrent_samples"] = longest
    if longest < 3:
        raise MissingEvidence("need three consecutive dual-client samples")
    for name in CLIENTS:
        session = sessions[name]
        frames = packets(folder / (name + ".csv"), ssrc(session))
        metrics[name + "_frames"] = frames
        decode(session["decode"], frames)
        if name != "reconnect":
            require(frames >= 180, "fewer than 180 decoded frames")


def assess_rtsp(root):
    return check_folder(root, "rtsp", check_rtsp)


def table(data, meta):
    """Match the ENTRANCE_NEXT camera_delivery packet cursor, including multi-packet frames."""
    rows = csv.reader(data.decode("ascii").splitlines(), strict=True)
    expected = "frame_seq,packet_index,media_ms,capture_ms,bytes,decodable_start"
    require(next(rows, None) == expected.split(","), "packet log header")
    last_seq = last_index = last_time = trigger = None
    total = frames = 0
    for seq, index, media, capture, size, key in rows:
        seq, index, size = int(seq), int(index), int(size)
        media, capture = float(media), float(capture)
        require(0 <= seq < 2**32 and 0 <= index < 2**32 and size > 0 and key in ("0", "1"),
                "packet fields")
        require(capture >= 0 and abs(capture - media) <= .001, "packet timing")
        if last_seq is None:
            require(key == "1" and index == 0, "decodable start")
            first = media
        elif seq == last_seq:
            require(index == last_index + 1 and capture == last_time, "packet cursor")
        else:
            require(seq == last_seq + 1 and index == 0 and 0 < capture - last_time <= 100.001,
                    "frame discontinuity")
        if seq == meta["trigger_seq"]:
            trigger = media
        frames += int(seq != last_seq)
        total += size
        last_seq, last_index, last_time = seq, index, capture
    require(frames >= 2 and trigger is not None and total == meta["bytes"], "packet size/trigger")
    require(abs(first - meta["first_ts_ms"]) <= .051 and abs(last_time - meta["last_ts_ms"]) <= .051
            and abs(trigger - meta["trigger_ts_ms"]) <= .051, "time anchors")
    require(trigger - first >= 3000 and abs(trigger - first - meta["actual_preroll_ms"]) <= .051,
            "short or inconsistent preroll")
    first_driver = uint(meta["first_driver_seq"], "driver sequence")
    require(first_driver < 2**32 and (first_driver + frames - 1) % 2**32 == meta["last_driver_seq"]
            and uint(meta["source_gap_count"], "source gaps") == 0, "driver discontinuity")
    return frames


def delivery(folder, entry, number):
    stem = entry["stem"]
    require(re.fullmatch(r"event_[0-9]{8}-[0-9]{6}-%02d" % number, stem), "event stem")
    receipt = read_json(folder / (stem + ".delivery.json"))
    meta_path = folder / (stem + ".json")
    meta = read_json(meta_path)
    log = (folder / (stem + ".packets.csv")).read_bytes()
    require(receipt["schema"] == 1 and receipt["status"] == "complete" and
            receipt["source_json"] == stem + ".json" and receipt["source_video"] == stem + ".h264"
            and receipt["output_video"] == stem + ".mp4", "delivery receipt")
    require(meta["schema"] == 2 and meta["write_error"] is False and
            Path(meta["file"]).name == stem + ".h264" and
            meta["timestamp_source"] in ("v4l2-monotonic", "dqbuf-monotonic"), "metadata")
    for record in (meta, receipt):
        require(uint(record["event_id"], "event id") == number
                and uint(record["segment_index"], "segment index") == 0
                and record["close_reason"] == "target_left", "segment identity/close")
    for field, digest in (("metadata_sha256", hashlib.sha256(meta_path.read_bytes()).hexdigest()),
                          ("packet_log_sha256", hashlib.sha256(log).hexdigest()),
                          ("source_sha256", entry["source_sha256"]),
                          ("output_sha256", entry["output_sha256"])):
        require(re.fullmatch("[a-f0-9]{64}", digest) and receipt[field] == digest, field)
    require(uint(entry["source_bytes"], "source bytes", 1) == meta["bytes"], "source size")
    require(meta["requested_pre_sec"] == 3 and meta["requested_post_sec"] == 2, "event profile")
    frames = table(log, meta)
    require(uint(receipt["video_frames"], "receipt frames") == frames, "receipt frame count")
    for side in ("source", "output"):
        decode(entry[side + "_decode"], frames)
    return frames, meta


def check_events(folder, metrics):
    index = read_json(folder / "index.json")
    require(uint(index["pending"], "pending") == uint(index["temporary_files"], "temporary") == 0,
            "unfinished deliveries")
    require(len(index["events"]) == 3, "expected three actions")
    files = {"index.json"}
    previous = generation = None
    windows = []
    for i, entry in enumerate(index["events"], 1):
        frames, meta = delivery(folder, entry, i)
        files.update(entry["stem"] + ext for ext in (".json", ".delivery.json", ".packets.csv"))
        metrics["event_%d_frames" % i] = frames
        require(entry["trigger_kind"] == 3 and entry["first_frame_idr"] is True
                and meta["trigger_source_epoch"] == uint(meta["epoch"], "epoch", 1)
                and meta["trigger_source_frame_seq"] <= meta["trigger_seq"], "selfpath trigger/IDR")
        identity = (meta["epoch"], uint(meta["detector_generation"], "generation", 1))
        require(generation is None or generation == identity, "detector restarted")
        generation = identity
        enter = uint(entry["enter_ns"], "enter", 1)
        applied = uint(meta["trigger_result_applied_ns"], "accepted", enter)
        opened = uint(meta["opened_mono_ns"], "opened", applied)
        leave = uint(entry["leave_ns"], "leave", opened)
        closed = uint(entry["closed_ns"], "closed", leave)
        require(previous is None or enter >= previous + 2_000_000_000, "cooldown")
        windows.append((opened, closed))
        previous = closed
    require(files == {p.name for p in folder.iterdir()}, "unexpected event files")
    metrics["events"] = 3
    # The same two clients must span event 2, with the second reconnecting in event 3.
    sessions = folder.parent / "rtsp"
    require(not sessions.is_symlink() and not (sessions / "sessions.json").is_symlink(),
            "redirected sessions")
    (a, b), (c, d), (e, f) = intervals(read_json(sessions / "sessions.json"))
    require(windows[0][1] <= min(a, c) and max(a, c) <= windows[1][0]
            and windows[2][0] < d <= e < windows[2][1] <= min(b, f), "action/preview overlap")


def assess_events(root):
    return check_folder(root, "events", check_events)


def check_postroll(folder, metrics):
    entries = read_json(folder / "index.json")["events"]
    require(len(entries) == 3, "event count")
    missing = []
    for i, entry in enumerate(entries, 1):
        # target_left does not give an exact last-hit timestamp. Neither the
        # person's exit time nor the writer's seal duration is a substitute.
        if entry.get("last_hit_ns") is None:
            missing.append(str(i))
            continue
        hit = uint(entry["last_hit_ns"], "last hit", uint(entry["enter_ns"], "enter", 1))
        duration = uint(entry["closed_ns"], "closed", hit) - hit
        metrics["postroll_%d_ns" % i] = duration
        require(duration > 2_000_000_000, "short postroll")
    if missing:
        raise MissingEvidence("missing last_hit_ns for event(s) " + ", ".join(missing))


def assess_postroll(root):
    return check_folder(root, "events", check_postroll)
