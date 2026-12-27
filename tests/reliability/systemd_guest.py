"""Boot a diskless x86_64 TCG guest. Never contact the host service manager."""
from pathlib import Path
import argparse
import hashlib
import re
import shutil
import subprocess
import tempfile

DROPIN = Path(__file__).resolve().parents[2] / "deploy/entrance30/recovery.conf.example"
TARGET = """[Unit]
Description=Check restart rates
DefaultDependencies=no
Wants=sample@75.service sample@1.service sample@0.service verdict.service
"""
SAMPLE = """[Unit]
Description=Emit exit code %i
DefaultDependencies=no
[Service]
Type=exec
StandardOutput=null
StandardError=null
Restart=no
ExecStart=/bin/busybox sh /sample %i
"""
VERDICT = """[Unit]
Description=Report observed starts
DefaultDependencies=no
After=sample@75.service sample@1.service sample@0.service
[Service]
Type=oneshot
StandardOutput=null
StandardError=null
ExecStart=/bin/busybox sh /verdict
"""
INIT = """#!/bin/busybox sh
[ "$$" = 1 ] || exit 2
/bin/busybox mount -t devtmpfs devtmpfs /dev
exec </dev/console >/dev/console 2>&1
exec /lib/systemd/systemd --system
"""
PROBE = """#!/bin/busybox sh
echo "$1" >> /run/count-$1
echo "GUEST EXIT=$1 POLICY=$CAMERA_RECOVERY" >/dev/console
exit "$1"
"""
REPORT = """#!/bin/busybox sh
exec >/dev/console 2>&1
/bin/busybox sleep 50
limit=$(/bin/systemctl show -p StartLimitIntervalUSec --value sample@75.service)
echo "GUEST START BUDGET $limit"
for i in 75 1 0; do
    n=$(/bin/busybox wc -l </run/count-$i)
    result=$(/bin/systemctl show -p Result --value sample@$i.service)
    echo "GUEST RESULT $i $n $result"
done
echo 'GUEST END'
/bin/busybox poweroff -f
"""


def build(root):
    for name in ("dev", "proc", "sys", "tmp", "run", "etc", "var", "usr", "root", "bin"):
        (root / name).mkdir()
    files = {"/lib/systemd/systemd", "/bin/systemctl", "/bin/busybox"}
    for binary in tuple(files):
        # Explicit trusted host executables only.
        result = subprocess.run(["ldd", binary], capture_output=True, text=True)
        if result.returncode and "not a dynamic executable" not in result.stdout + result.stderr:
            raise RuntimeError(result.stderr)
        files.update(re.findall(r"\s(/[^ \n]+) \(0x", result.stdout))
    for name in files:
        path = root / name.lstrip("/")
        path.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy(name, path)
    system = root / "etc/systemd/system"
    (system / "sample@.service.d").mkdir(parents=True)
    for path, content in (("probe.target", TARGET), ("sample@.service", SAMPLE),
                          ("verdict.service", VERDICT)):
        (system / path).write_text(content)
    shutil.copyfile(DROPIN, system / "sample@.service.d/95-guarded.conf")
    for name, content in (("init", INIT), ("sample", PROBE), ("verdict", REPORT)):
        (root / name).write_text(content)
        (root / name).chmod(0o755)
    (root / "etc/os-release").write_text("ID=isolated\nNAME=Test\n")
    (root / "etc/passwd").write_text("root:x:0:0:root:/root:/bin/busybox\n")
    (root / "etc/group").write_text("root:x:0:\n")
    (root / "etc/machine-id").touch()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kernel", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "root"
        root.mkdir()
        build(root)
        print("kernel", hashlib.sha256(args.kernel.read_bytes()).hexdigest())
        print("drop-in", hashlib.sha256(DROPIN.read_bytes()).hexdigest())
        archive = root.parent / "image.cpio"
        names = subprocess.check_output(["find", ".", "-print0"], cwd=root)
        with archive.open("wb") as f:
            subprocess.run(["cpio", "--null", "-o", "-H", "newc", "--owner", "0:0"],
                           cwd=root, input=names, stdout=f, check=True)
        cmd = ["qemu-system-x86_64", "-nodefaults", "-accel", "tcg", "-display", "none",
               "-no-reboot", "-m", "384M", "-nic", "none", "-serial", "stdio",
               "-kernel", args.kernel.resolve(), "-initrd", archive,
               "-append", "console=ttyS0 rdinit=/init panic=1 quiet systemd.unit=probe.target "
                          "systemd.log_color=0 systemd.log_target=console systemd.show_status=0"]
        try:
            p = subprocess.run(cmd, timeout=100, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        except subprocess.TimeoutExpired as exc:
            print((exc.stdout or b"").decode(errors="replace"))
            raise
        text = p.stdout.decode(errors="replace").replace("\r", "")
        print(text)
        lines = text.splitlines()
        # systemd 245 retains the previous exit-code after refusing the next start.
        limited = ("GUEST RESULT 75 3 start-limit-hit" in lines or
                   ("GUEST RESULT 75 3 exit-code" in lines and
                    "sample@75.service: Start request repeated too quickly." in text))
        expected = ["GUEST RESULT 1 1 exit-code", "GUEST RESULT 0 1 success", "GUEST END",
                    "GUEST START BUDGET 10min"]
        if (p.returncode or not limited or any(line not in lines for line in expected)
                or any(text.count(f"GUEST EXIT={code} POLICY=guarded") != count
                       for code, count in [(75, 3), (1, 1), (0, 1)])):
            raise SystemExit("guest restart policy rejected")


if __name__ == "__main__":
    main()
