"""Generate fully synthetic status and action timelines. No SSH, services or footage."""
import io
import json
from pathlib import Path
import tarfile
import tempfile
import unittest

import compare
from manifest import FILES, PROFILES, S26, dump, parse, sha, verify_tar, verify_tree
from status_v4 import NS, decode
from test_status_v4 import patch, samples
from test_media_checks import write_media


def save_lines(path, rows):
    path.write_bytes(b"".join((json.dumps(r, sort_keys=True) + "\n").encode() for r in rows))


def shifted(records, seconds):
    for r in records:
        d = decode(r)
        fields = {k: v + seconds * NS for k, v in d.items() if k.endswith("_ns") and v}
        patch(r, **fields, volume_sample_ms=d["volume_sample_ms"] + seconds * 1000)
    return records


def fixture(root, locks):
    """Use the frozen manifests only as simulated observations."""
    root.mkdir()
    dump(root / "run.json", {"kind": "host-simulation"})
    times = (80, 81, 82, 83, 99, 285, 299, 485, 490, 499, 565)
    dump(root / "transition.json", [dict(step=key, ok=True, mono_ns=t * NS)
                                    for key, t in zip(compare.STEPS, times)])
    for i, name in enumerate(("R", "M", "restore")):
        folder = root / name
        folder.mkdir()
        ref = "candidate" if name == "M" else "reference"
        lock = json.loads((locks / (ref + ".json")).read_text())
        observed = "".join(lock["files"][k] + "  " + k + "\n" for k in FILES).encode()
        assert sha(observed) == lock["manifest_sha256"]
        (folder / "observed.sha256").write_bytes(observed)
        rows = shifted(samples(180, instance=123+i, owner=101+2*i, recorder=102+2*i), 200*i)
        ctx = dict(schema=1, kind="host-simulation", role=name, instance=123+i,
                   port=18596, parameters=compare.PROFILE, boot_id=rows[0]["boot_id"],
                   governor="default", cpu_list="0-3", aiq_instance="sim-1",
                   media_sha256="a"*64, libraries_sha256="b"*64, unit_sha256="c"*64,
                   clients="two simulated TCP clients", scene="script 1")
        if name == "restore":
            ctx.update(port=8554, ready=True, inflight=False, armed="default",
                       restart_delta=0, preview_exit=0, preview_instance=125)
            save_lines(folder / "progress.jsonl", rows[:63])
            frames = ["0, {0}, {0}, 3000, 384, {1:032x}\n".format(i*3000, i) for i in range(31)]
            (folder / "preview.framemd5").write_bytes(("#tb 0: 1/90000\n" + "".join(frames)).encode())
        else:
            save_lines(folder / "steady.jsonl", rows[:115])
            load = rows[115:]
            write_media(folder, offset=load[0]["mono_ns"])
            for j, row in enumerate(load):
                opened = sum(j > k for k in (10, 20, 30))
                sealed = sum(j > k for k in (16, 26, 36))
                clients = int(17 <= j < 40) + int(17 <= j < 32 or 33 <= j < 39)
                cool = (load[0]["mono_ns"] + (10*sealed+8)*NS + 1000000
                        if sealed and j <= 10*sealed+8 else 0)
                patch(row, clients=clients, busy=int(opened > sealed), event=opened,
                      preview_ns=row["mono_ns"], cooldown_until_ns=cool,
                      positive=opened*3, trigger_kind=3 if opened else 0,
                      trigger_seq=opened*300-1 if opened else 0,
                      opened=opened, sealed=sealed, delivered=sealed)
            save_lines(folder / "load.jsonl", load)
        dump(folder / "context.json", ctx)


def pack(path, data, duplicate=False):
    with tarfile.open(path, "w:gz") as tar:
        for k, v in list(data.items()) + ([(FILES[0], b"x")] if duplicate else []):
            item = tarfile.TarInfo(k)
            item.size, item.mode = len(v), 0o755
            tar.addfile(item, io.BytesIO(v))


class InputTests(unittest.TestCase):
    def test_package_boundary(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "config").mkdir()
            data = {k: b"\x7fELF\x02\x01" + bytes(12) + b"\xb7\x00" + k.encode() for k in FILES}
            expected = {k: sha(v) for k, v in data.items()}
            for k, v in data.items():
                (root / k).write_bytes(v)
            verify_tree(root, expected)
            (root / "evrec").write_bytes(b"mixed")
            with self.assertRaisesRegex(ValueError, "drift"):
                verify_tree(root, expected)
            for filename, keys in (("SHA256SUMS", FILES), ("config.sha256", PROFILES)):
                data[filename] = "".join(expected[k] + "  " + k + "\n" for k in keys).encode()
            path = root / "bundle.tar.gz"
            pack(path, data)
            verify_tar(path, expected)
            for malformed in (dict(data, evrec=b"mixed"), dict(data, **{"../x": b"x"}),
                              {k: v for k, v in data.items() if k != "camera_ready"}):
                pack(path, malformed)
                with self.assertRaises(ValueError):
                    verify_tar(path, expected)
            pack(path, data, True)
            with self.assertRaises(ValueError):
                verify_tar(path, expected)

    def test_manifest(self):
        valid = (Path(__file__).parent / "s26.sha256").read_bytes()
        self.assertEqual(sha(valid), S26)
        for bad in (valid[:-120], valid + valid, valid.replace(b"evrec", b"../evrec")):
            with self.assertRaises(ValueError):
                parse(bad)


class ComparisonTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name) / "run"
        self.locks = Path(temp.name) / "locks"
        self.locks.mkdir()
        r = parse((Path(__file__).parent / "s26.sha256").read_bytes())
        dump(self.locks / "reference.json",
             dict(schema=1, files=r, manifest_sha256=S26, release="s26-ssrc-r1"))
        m = dict(r, evrec=sha(b"simulated build"))
        manifest = "".join(m[k] + "  " + k + "\n" for k in FILES).encode()
        dump(self.locks / "candidate.json",
             dict(schema=1, files=m, manifest_sha256=sha(manifest), source="d"*40,
                  archive_sha256=sha(b"simulation")))
        fixture(self.root, self.locks)

    def check(self, status, name=None):
        r = compare.evaluate(self.locks, self.root)
        errors = {k: v for k, v in r["checks"].items() if v["status"] != "PASS"}
        self.assertEqual(r["status"], status, errors)
        if name:
            self.assertEqual(r["checks"][name]["status"], status, errors)
        return r

    def test_determinism(self):
        for name in ("out1", "out2"):
            compare.report(self.check("PASS"), self.root / name)
        for name in ("report.md", "results.json", "summary.csv"):
            self.assertEqual((self.root / "out1" / name).read_bytes(),
                             (self.root / "out2" / name).read_bytes())
        with self.assertRaises(FileExistsError):
            compare.report(self.check("PASS"), self.root / "out1")

    def test_no_silent_recovery(self):
        path = self.root / "transition.json"
        rows = json.loads(path.read_text())
        dump(path, rows[:-1])
        self.check("UNVERIFIED", "transition")
        for step in ("R_released", "M_released", "original_ready", "guard_disarmed"):
            dump(path, [dict(r, ok=r["step"] != step) for r in rows])
            self.check("FAIL", "transition")
        rows[-1]["mono_ns"] += 2400 * NS
        dump(path, rows)
        self.check("FAIL", "transition")

    def test_limits(self):
        path = self.root / "restore/context.json"
        ctx = json.loads(path.read_text())
        dump(path, dict(ctx, governor="different"))
        self.check("UNVERIFIED", "conditions")
        dump(path, dict(ctx, armed="trial"))
        self.check("FAIL", "restore/health")
        dump(path, ctx)
        (self.root / "restore/preview.framemd5").write_bytes(b"")
        self.check("FAIL", "restore/health")

    def test_wrong_package(self):
        (self.root / "M/observed.sha256").write_bytes((self.root / "R/observed.sha256").read_bytes())
        self.check("FAIL", "M/identity")

    def test_missing_anchor_keeps_delivery(self):
        path = self.root / "M/events/index.json"
        obj = json.loads(path.read_text())
        del obj["events"][0]["last_hit_ns"]
        dump(path, obj)
        r = self.check("UNVERIFIED", "M/postroll")
        self.assertEqual(r["checks"]["M/events"]["status"], "PASS")

    def test_stale_preview(self):
        folder = self.root / "M"
        rows = compare.load_status(folder, "load.jsonl")
        patch(rows[19], preview_ns=rows[18]["mono_ns"])
        save_lines(folder / "load.jsonl", rows)
        self.check("FAIL", "M/load")

    def test_preview_outside_exported_subset(self):
        folder = self.root / "M"
        rows = compare.load_status(folder, "load.jsonl")
        # sessions.samples covers seconds 18..22 only. Check all other
        # captured PLAY counts too, including the no-preview event.
        for second, clients in ((12, 1), (25, 0), (34, 1)):
            with self.subTest(second=second):
                bad = [r.copy() for r in rows]
                patch(bad[second], clients=clients)
                save_lines(folder / "load.jsonl", bad)
                self.check("FAIL", "M/load")

    def test_preview_requires_observation_in_each_event(self):
        folder = self.root / "M"
        rows = compare.load_status(folder, "load.jsonl")
        for row in rows[10:17]:
            patch(row, preview_ns=0)
        save_lines(folder / "load.jsonl", rows)
        self.check("UNVERIFIED", "M/load")

    def test_audit_must_follow_final_delivery(self):
        folder = self.root / "M"
        rows = compare.load_status(folder, "load.jsonl")
        for i in range(37, len(rows)):
            patch(rows[i], delivered=2 if i < 58 else 3, audited_ns=rows[37]["mono_ns"])
        save_lines(folder / "load.jsonl", rows)
        self.check("UNVERIFIED", "M/load")
        patch(rows[-1], audited_ns=rows[-1]["mono_ns"])
        save_lines(folder / "load.jsonl", rows)
        self.check("PASS")

    def test_sample_gap_and_restart(self):
        rows = compare.load_status(self.root / "M", "load.jsonl")
        path = self.root / "M/load.jsonl"
        save_lines(path, rows[4:])
        self.check("FAIL", "M/load")
        patch(rows[0], instance=777, frame_instance=777)
        save_lines(path, rows)
        self.check("FAIL", "M/load")


if __name__ == "__main__":
    unittest.main()
