"""Exercise the actual delivery helper with a path change at exec time."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
from unittest import TestCase, main

from sample import DELIVERY, EXT, generate, intent, sha


def identity(path):
    fd = os.open(path, os.O_RDONLY | os.O_DIRECTORY)
    try:
        info = Path(f"/proc/self/fdinfo/{fd}").read_text().splitlines()
        mount = next(line.split()[1] for line in info if line.startswith("mnt_id:"))
        st = os.fstat(fd)
        return f"{mount}/{st.st_dev}/{st.st_ino}"
    finally:
        os.close(fd)


class DeliveryPaths(TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.root = Path(cls.tmp.name).resolve()
        cls.ref = cls.root / "ref"
        generate(cls.root, cls.ref, split=False)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def fixture(self):
        root = self.root / self._testMethodName
        root.mkdir()
        active = root / "active"
        active.mkdir()
        jobs = active / ".jobs"
        jobs.mkdir()
        (jobs / "event-01.lock").touch()
        for ext in EXT[:3]:
            name = "event-01" + ext
            shutil.copyfile(self.ref / name, active / name)
        (jobs / "event-01.raw").write_text(intent(active, "event-01"))
        return root, active

    def attempt(self, replace=False, same_name=False):
        root, active = self.fixture()
        alternate = root / "alternate"
        alternate.mkdir()
        held = root / "held"
        if same_name:
            shutil.copyfile(active / "event-01.h264", alternate / "event-01.h264")
        (alternate / "sentinel").write_text("keep")
        before = {p.name: sha(p) for p in alternate.iterdir()}
        wrapper = root / "ffmpeg"
        wrapper.write_text("""#!/bin/sh
set -eu
if [ "$SWAP" = 1 ]; then
    mv "$CASE/active" "$CASE/held"
    mv "$CASE/alternate" "$CASE/active"
fi
exec "$REAL_FFMPEG" "$@"
""")
        wrapper.chmod(0o700)
        env = dict(os.environ, CASE=str(root), REAL_FFMPEG=shutil.which("ffmpeg"),
                   PATH=str(root) + ":" + os.environ["PATH"], SWAP=str(int(replace)),
                   ENTRANCE_RUN_IDENTITY=identity(active))
        env.pop("ENTRANCE_ARCHIVE_IDENTITY", None)
        result = subprocess.run([DELIVERY, active / "event-01.json"], env=env,
                                capture_output=True, text=True, timeout=30)
        if not replace:
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(sha(active / "event-01.mp4"), sha(self.ref / "event-01.mp4"))
            self.assertTrue((active / "event-01.delivery.json").exists())
            return
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertEqual({p.name: sha(p) for p in active.iterdir()}, before)
        self.assertFalse((held / "event-01.delivery.json").exists())
        self.assertTrue((held / ".jobs/event-01.raw").is_file())
        self.assertEqual(sha(held / "event-01.pending.mp4"), sha(self.ref / "event-01.mp4"))

    def managed(self, previous=False, replace=False):
        root, source = self.fixture()
        archive = root / "recordings"
        archive.mkdir()
        active = archive / "run-00000002"
        target = archive / "run-00000001" if previous else active
        if previous:
            active.mkdir()
            (active / ".camera-retention-v1").touch()
        source.rename(target)
        (target / ".camera-retention-v1").touch()
        env = dict(os.environ, CAMERA_STORAGE="emmc", CAMERA_RETENTION_ROOT=str(archive),
                   ENTRANCE_ARCHIVE_IDENTITY=identity(archive), ENTRANCE_RUN_NAME=active.name,
                   ENTRANCE_RUN_IDENTITY=identity(active))
        env.pop("CAMERA_SD_UUID", None)
        if replace:
            target.rename(root / "original")
            shutil.copytree(root / "original", target)
            (target / ".jobs/event-01.lock").unlink()
            before = {p.relative_to(target): sha(p) for p in target.rglob("*") if p.is_file()}
        result = subprocess.run([DELIVERY, target / "event-01.json"], env=env,
                                capture_output=True, text=True, timeout=30)
        if replace:
            self.assertEqual(result.returncode, 1, result.stderr)
            self.assertIn("recording volume changed", result.stderr)
            self.assertEqual({p.relative_to(target): sha(p) for p in target.rglob("*") if p.is_file()}, before)
        else:
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(sha(target / "event-01.mp4"), sha(self.ref / "event-01.mp4"))
            self.assertTrue((target / "event-01.delivery.json").exists())

    def test_emmc_current_run(self):
        self.managed()

    def test_emmc_previous_enrolled_run(self):
        self.managed(previous=True)

    def test_emmc_current_run_replaced_before_lease(self):
        self.managed(replace=True)

    def test_control(self):
        self.attempt()

    def test_empty_replacement(self):
        self.attempt(replace=True)

    def test_same_name_replacement(self):
        self.attempt(replace=True, same_name=True)


if __name__ == "__main__":
    main(verbosity=2)
