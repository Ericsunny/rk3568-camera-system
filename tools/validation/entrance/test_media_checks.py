"""Synthetic wire prefixes and sanitized delivery exports. No video is generated."""
import hashlib
import json
import struct
import tempfile
import unittest
from pathlib import Path

from media_checks import assess_events, assess_rtsp, assess_postroll

NS = 10**9


def save(path, obj):
    path.write_bytes((json.dumps(obj, sort_keys=True) + "\n").encode("ascii"))


def decoded(count):
    return dict(strict_software=True, rc=0, errors=0, frames=count)


def headers(source, count):
    yield "header_hex,payload_len\n"
    seq = 65532
    for i in range(count):
        stamp = (0xffff0000 + 3000 * i) % 2**32
        packets = [(b"\x41", 400)]
        if not i % 15:
            packets = [(b"\x67", 21), (b"\x68", 8),
                       (b"\x7c\x85", 1400), (b"\x7c\x45", 64)]
        for j, (prefix, length) in enumerate(packets):
            pt = 224 if j + 1 == len(packets) else 96
            raw = struct.pack("!BBHII", 128, pt, seq, stamp, source)
            yield (raw + prefix).hex() + "," + str(length) + "\n"
            seq = (seq + 1) % 65536


def write_media(root, offset=0):
    """Write a good three-event sample with sequence and timestamp wraparound."""
    folder = Path(root) / "rtsp"
    folder.mkdir(parents=True, exist_ok=True)
    sessions = {"samples": [{"ns": i * NS, "clients": 2} for i in range(18, 23)]}
    for n, name, start, end in ((1, "primary", 17, 40), (2, "secondary", 17, 32),
                                (3, "reconnect", 33, 39)):
        count = (end - start) * 30
        sessions[name] = dict(play_ns=start * NS, end_ns=end * NS,
                              transport="RTP/AVP/TCP;unicast;interleaved=0-1;ssrc=%08X" % n,
                              decode=decoded(count))
        (folder / (name + ".csv")).write_bytes("".join(headers(n, count)).encode("ascii"))
    for sample in sessions["samples"]:
        sample["ns"] += offset
    for name in ("primary", "secondary", "reconnect"):
        for key in ("play_ns", "end_ns"):
            sessions[name][key] += offset
    save(folder / "sessions.json", sessions)

    folder = Path(root) / "events"
    folder.mkdir(parents=True, exist_ok=True)
    events = []
    for i in range(1, 4):
        stem = "event_20261231-120000-%02d" % i
        start, first_seq = i * 10000 - 3000, i * 300 - 90
        rows = ["frame_seq,packet_index,media_ms,capture_ms,bytes,decodable_start\n"]
        for j in range(271):
            stamp = start + j * 1000 / 30
            rows.append("%d,0,%.3f,%.3f,100,%d\n" % (first_seq + j, stamp, stamp, j % 15 == 0))
            if not j:
                rows.append("%d,1,%.3f,%.3f,10,0\n" % (first_seq, stamp, stamp))
        log = "".join(rows).encode("ascii")
        (folder / (stem + ".packets.csv")).write_bytes(log)
        shared = dict(event_id=i, segment_index=0, close_reason="target_left")
        meta = dict(schema=2, file=stem + ".h264", write_error=False, bytes=27110,
                    timestamp_source="v4l2-monotonic", first_ts_ms=start, last_ts_ms=start + 9000,
                    actual_preroll_ms=3000, requested_pre_sec=3, requested_post_sec=2,
                    trigger_seq=first_seq + 90, trigger_ts_ms=start + 3000, epoch=1,
                    detector_generation=1, trigger_source_epoch=1, trigger_source_frame_seq=first_seq + 89,
                    trigger_result_applied_ns=i * 10 * NS, opened_mono_ns=i * 10 * NS + 1000000,
                    first_driver_seq=first_seq, last_driver_seq=first_seq + 270, source_gap_count=0,
                    **shared)
        path = folder / (stem + ".json")
        for key in ("trigger_result_applied_ns", "opened_mono_ns"):
            meta[key] += offset
        save(path, meta)
        hashes = dict(source_sha256=hashlib.sha256((stem + ".h264").encode()).hexdigest(),
                      output_sha256=hashlib.sha256((stem + ".mp4").encode()).hexdigest())
        receipt = dict(schema=1, status="complete", source_json=stem + ".json", video_frames=271,
                       source_video=stem + ".h264", output_video=stem + ".mp4",
                       metadata_sha256=hashlib.sha256(path.read_bytes()).hexdigest(),
                       packet_log_sha256=hashlib.sha256(log).hexdigest(), **shared, **hashes)
        save(folder / (stem + ".delivery.json"), receipt)
        events.append(dict(stem=stem, trigger_kind=3, first_frame_idr=True, source_bytes=27110,
                           enter_ns=(i * 10 - 1) * NS, leave_ns=(i * 10 + 4) * NS,
                           last_hit_ns=(i * 10 + 4) * NS, closed_ns=(i * 10 + 6) * NS + 1000000,
                           source_decode=decoded(271), output_decode=decoded(271), **hashes))
    for event in events:
        for key in ("enter_ns", "leave_ns", "last_hit_ns", "closed_ns"):
            event[key] += offset
    save(folder / "index.json", dict(pending=0, temporary_files=0, events=events))


class MediaTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        write_media(self.root)
        self.rtsp = self.root / "rtsp"
        self.events = self.root / "events"

    def test_nominal(self):
        for func in (assess_rtsp, assess_events):
            result = func(self.root)
            self.assertEqual(result["status"], "PASS", result)
        self.assertEqual(assess_events(self.root)["metrics"]["event_1_frames"], 271)

    def test_wire_damage(self):
        path = self.rtsp / "primary.csv"
        lines = path.read_text().splitlines()
        # Corrupt SSRC, sequence, timestamp, FU start/end and marker.
        for row, byte in ((1, 9), (2, 3), (4, 7), (3, 13), (4, 13), (3, 1)):
            with self.subTest(row=row, byte=byte):
                changed = lines[:]
                raw, length = lines[row].split(",")
                data = bytearray.fromhex(raw)
                data[byte] ^= 128 if byte in (1, 13) else 1
                changed[row] = data.hex() + "," + length
                path.write_bytes("\n".join(changed).encode())
                self.assertEqual(assess_rtsp(self.root)["status"], "FAIL")
        path.write_bytes("\n".join(lines[:-1]).encode())
        self.assertEqual(assess_rtsp(self.root)["status"], "FAIL")

    def test_session_errors(self):
        path = self.rtsp / "sessions.json"
        original = path.read_bytes()
        for field, value in (("transport", "ssrc=1"), ("play_ns", NS), ("decode", decoded(1))):
            sessions = json.loads(original)
            sessions["reconnect"][field] = value
            save(path, sessions)
            self.assertEqual(assess_rtsp(self.root)["status"], "FAIL")
        sessions = json.loads(original)
        sessions["samples"] = sessions["samples"][:2]
        save(path, sessions)
        self.assertEqual(assess_rtsp(self.root)["status"], "UNVERIFIED")

    def test_hash_mismatches(self):
        path = next(self.events.glob("*.delivery.json"))
        raw = path.read_bytes()
        for field in ("metadata", "packet_log", "source", "output"):
            obj = json.loads(raw)
            obj[field + "_sha256"] = "0" * 64
            save(path, obj)
            self.assertEqual(assess_events(self.root)["status"], "FAIL")

    def test_packet_cursor_with_updated_digest(self):
        path = next(self.events.glob("*.packets.csv"))
        log = path.read_bytes().replace(b",1,", b",2,", 1)
        path.write_bytes(log)
        path = path.with_name(path.name.replace(".packets.csv", ".delivery.json"))
        obj = json.loads(path.read_bytes())
        obj["packet_log_sha256"] = hashlib.sha256(log).hexdigest()
        save(path, obj)
        self.assertIn("packet cursor", assess_events(self.root)["reasons"][0])

    def test_event_inputs(self):
        path = self.events / "index.json"
        original = path.read_bytes()
        for field, value in (("trigger_kind", 1), ("output_decode", decoded(270)),
                             ("stem", "../bad")):
            obj = json.loads(original)
            obj["events"][0][field] = value
            save(path, obj)
            self.assertEqual(assess_events(self.root)["status"], "FAIL")
        obj = json.loads(original)
        obj["events"][0]["last_hit_ns"] = 15 * NS
        save(path, obj)
        self.assertEqual(assess_postroll(self.root)["status"], "FAIL")
        del obj["events"][0]["last_hit_ns"]
        save(path, obj)
        self.assertEqual(assess_events(self.root)["status"], "PASS")
        self.assertEqual(assess_postroll(self.root)["status"], "UNVERIFIED")


if __name__ == "__main__":
    unittest.main()
