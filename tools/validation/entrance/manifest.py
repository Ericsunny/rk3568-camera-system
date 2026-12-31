#!/usr/bin/env python3
"""Freeze an entrance-next build against two independently trusted manifests."""

import argparse
import csv
import hashlib
import json
from pathlib import Path
import re
import sys
import tarfile


PROGRAMS = ("camera_demo", "resolve_camera", "camera_service", "camera_delivery",
            "camera_retention", "evrec", "rkcammon", "camera_ready")
PROFILES = tuple("config/" + n + ".env" for n in
                 ("final-demo", "imx415-isp", "imx415-isp-30", "ov8858-isp"))
FILES = PROGRAMS + PROFILES
HASH = re.compile("[a-f0-9]{64}")
S26 = "03ec33343a65cd2798daaf846f3db6d79e710a97d6048061e37449c6a9224f68"


def sha(data):
    return hashlib.sha256(data).hexdigest()


def parse(data, expected=FILES):
    rows = {}
    for line in data.decode("ascii").splitlines():
        digest, sep, name = line.partition("  ")
        if not sep or not HASH.fullmatch(digest) or name in rows or name not in expected:
            raise ValueError("invalid, unexpected or duplicate manifest entry: " + name)
        rows[name] = digest
    if set(rows) != set(expected):
        raise ValueError("incomplete manifest")
    return rows


def verify_tree(root, expected):
    """Only inspect release inputs. Never traverse recordings or call the binaries."""
    if root.is_symlink() or not root.is_dir() or (root / "config").is_symlink():
        raise ValueError("redirected or missing release directory")
    for name in FILES:
        path = root / name
        if path.is_symlink() or not path.is_file() or path.stat().st_size > 64 << 20:
            raise ValueError("invalid release file: " + name)
        if sha(path.read_bytes()) != expected[name]:
            raise ValueError("release drift: " + name)


def verify_tar(path, trusted):
    # An archive is inspected in memory. No extraction or execution.
    wanted = set(FILES) | {"SHA256SUMS", "config.sha256"}
    data = {}
    with tarfile.open(path, "r:gz") as archive:
        for member in archive:
            if (member.name not in wanted or not member.isfile() or member.name in data
                    or not 0 < member.size <= 64 << 20):
                raise ValueError("invalid member: " + member.name)
            if member.name in PROGRAMS and not member.mode & 0o100:
                raise ValueError("non-executable: " + member.name)
            data[member.name] = archive.extractfile(member).read()
    if set(data) != wanted:
        raise ValueError("missing package files")
    sums = parse(data["SHA256SUMS"])
    if sums != trusted or parse(data["config.sha256"], PROFILES) != {k: sums[k] for k in PROFILES}:
        raise ValueError("unexpected build or profile manifest")
    for name in FILES:
        if sha(data[name]) != sums[name]:
            raise ValueError("package drift: " + name)
        if name in PROGRAMS:
            raw = data[name]
            if not (raw[:6] == b"\x7fELF\x02\x01" and raw[18:20] == b"\xb7\x00"):
                raise ValueError("not AArch64: " + name)
    return sha(data["SHA256SUMS"])


def dump(path, obj):
    path.write_bytes((json.dumps(obj, sort_keys=True, indent=2, ensure_ascii=False,
                                 allow_nan=False) + "\n").encode("utf-8"))


def freeze(reference, archive, approved, source, out):
    base = reference.read_bytes()
    if sha(base) != S26:
        raise ValueError("S26 release manifest digest mismatch")
    if not re.fullmatch("[0-9a-f]{40}", source):
        raise ValueError("full source commit required")
    r, m = parse(base), parse(approved.read_bytes())
    package_list = verify_tar(archive, m)
    if any(r[name] != m[name] for name in PROFILES):
        raise ValueError("comparison profile changed")
    out.mkdir(parents=True, exist_ok=False)
    dump(out / "reference.json", dict(schema=1, release="s26-ssrc-r1",
                                      manifest_sha256=S26, files=r))
    dump(out / "candidate.json", dict(schema=1, source=source, files=m,
                                      manifest_sha256=package_list,
                                      archive_sha256=sha(archive.read_bytes())))
    with (out / "manifest-diff.csv").open("w", encoding="ascii", newline="") as output:
        writer = csv.writer(output)
        writer.writerow(("file", "reference", "candidate", "changed"))
        for name in FILES:
            writer.writerow((name, r[name], m[name], int(r[name] != m[name])))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="action", required=True)
    create = sub.add_parser("freeze")
    for key in ("reference", "archive", "approved", "out"):
        create.add_argument(key, type=Path)
    create.add_argument("--source", required=True)
    inspect = sub.add_parser("verify")
    inspect.add_argument("root", type=Path)
    inspect.add_argument("trusted", type=Path, help="independent SHA256SUMS")
    args = parser.parse_args()
    try:
        if args.action == "freeze":
            freeze(args.reference, args.archive, args.approved, args.source, args.out)
        else:
            verify_tree(args.root, parse(args.trusted.read_bytes()))
    except (OSError, ValueError, tarfile.TarError, EOFError) as exc:
        print("FAIL", exc, file=sys.stderr)
        return 1
    print("PASS", args.action, len(FILES), "files")
    return 0


if __name__ == "__main__":
    sys.exit(main())
