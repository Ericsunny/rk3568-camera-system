#!/usr/bin/env python3
"""One-way Linux v4 status capture. Offline checks use the recorded bytes."""

import argparse
import json
import os
from pathlib import Path
import socket
import struct
import sys
import time
import uuid


NS = 1_000_000_000
FRESH = 1_500_000_000
AGE = 200_000_000

# src/health/status.h, channel.h. Explicit little-endian layout, independent
# of the decoding host. The nested progress_sample remains v3.
_LAYOUT = [
    ('IIii', 'schema_version length owner recorder'),
    ('6Q', 'instance now_ns pending pending_bytes oldest_s conflicts'),
    ('8I', 'queued peak delivered errors retries closing admission scanning'),
    ('II', 'version size'),
    ('6Q', 'frame_instance serial sent_ns completed dq_ns complete_ns'),
    ('4I', 'phase epoch driver_seq recovery_count'),
    ('6Q', 'gaps writer_progress queue_bytes queue_peak sealed failed'),
    ('4I', 'busy generation health streak'),
    ('4Q', 'received accepted positive valid_ns'),
    ('6Q', 'reject_generation reject_age reject_order reject_unmatched reject_timestamp reject_clock'),
    ('4I', 'event segment trigger_seq frame_admission'),
    ('q', 'free_mb'),
    ('7Q', 'admitted opened refused first_us last_us seal_ns preview_stop_ns'),
    ('5Q', 'skipped lag_packets volume_sample_ms preview_ns writer_ns'),
    ('4I', 'clients preview_alloc_failures trigger_kind volume_state'),
    ('4I', 'encoder_failures return_failures packet_alloc_failures preroll_ready'),
    ('2Q', 'result_source_ns result_ready_ns'),
    ('6Q', 'block_backlog block_writer block_space block_preroll block_cooldown block_capacity'),
    ('2Q', 'cooldown_until_ns throttled'),
    ('4Q', 'blocked_since_ns orphans orphan_bytes orphan_oldest_s'),
    ('5Q', 'audited_ns invalid_receipts invalid_media failed_receipts holds'),
]
PACKET = struct.Struct('<' + ''.join(fmt for fmt, _ in _LAYOUT))
FIELDS = ' '.join(names for _, names in _LAYOUT).split()
assert PACKET.size == 616 and len(set(FIELDS)) == len(FIELDS) == len(PACKET.unpack(bytes(616)))

IDENTITY = 'boot_id reader_uid owner instance recorder epoch generation'.split()
CLOCKS = 'mono_ns now_ns serial sent_ns completed complete_ns accepted valid_ns'.split()
FAULTS = ('gaps recovery_count encoder_failures return_failures packet_alloc_failures '
          'preview_alloc_failures failed refused reject_age errors block_backlog block_writer '
          'block_space block_preroll block_capacity').split()
# event and segment retain their most recent identifiers after a close.
IDLE = 'clients busy queue_bytes pending pending_bytes queued'.split()
NO_LOAD = 'opened admitted sealed delivered positive'.split()


def decode(sample):
    """Validate transport metadata and unpack a single original observation."""
    if not isinstance(sample, dict):
        raise ValueError('invalid envelope')
    for key in ('reader_uid', 'peer_uid', 'peer_pid', 'owner', 'mono_ns', 'wall_ns'):
        if type(sample.get(key)) is not int or sample[key] < 0:
            raise ValueError('invalid ' + key)
    boot = sample.get('boot_id')
    if not isinstance(boot, str) or not uuid.UUID(boot).int or str(uuid.UUID(boot)) != boot:
        raise ValueError('invalid boot_id')
    if (sample['owner'] < 2 or sample['peer_pid'] != sample['owner']
            or sample['peer_uid'] != sample['reader_uid']):
        raise ValueError('peer credentials')
    raw = sample.get('packet_hex')
    if not isinstance(raw, str) or len(raw) != PACKET.size * 2 or any(c.isspace() for c in raw):
        raise ValueError('packet length')
    data = dict(zip(FIELDS, PACKET.unpack(bytes.fromhex(raw))))
    if (data['schema_version'], data['length'], data['version'], data['size']) != (4, 616, 3, 448):
        raise ValueError('packet ABI')
    if (data['owner'] != sample['owner'] or not data['instance'] or
            data['frame_instance'] != data['instance'] or data['recorder'] <= 0):
        raise ValueError('packet identity')
    for key in ('boot_id', 'reader_uid', 'mono_ns', 'wall_ns'):
        data[key] = sample[key]
    return data


def observe(owner):
    """Read one local snapshot as the supervisor's effective UID. Send nothing."""
    if sys.platform != 'linux' or sys.byteorder != 'little':
        raise ValueError('capture requires little-endian Linux')
    if not 2 <= owner <= 2147483647:
        raise ValueError('invalid supervisor PID')
    uid = os.geteuid()
    boot = Path('/proc/sys/kernel/random/boot_id').read_text().strip()
    with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as sock:
        sock.settimeout(0.6)
        sock.connect('\0entrance.status.v4.{}.{}'.format(uid, owner))
        peer, euid, _ = struct.unpack('=iII', sock.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
        if peer != owner or euid != uid:
            raise ValueError('peer credentials')
        raw, _, flags, _ = sock.recvmsg(PACKET.size)
        mono = time.monotonic_ns()
        wall = time.time_ns()
        if flags & socket.MSG_TRUNC or len(raw) != PACKET.size:
            raise ValueError('truncated or wrong-sized status packet')
    return dict(owner=owner, boot_id=boot, reader_uid=uid, peer_pid=peer, peer_uid=euid,
                mono_ns=mono, wall_ns=wall, packet_hex=raw.hex())


def _health(d):
    """Steady-state subset of product.h plus readiness.h and the idle gate."""
    now, sent, valid = d['mono_ns'], d['sent_ns'], d['valid_ns']
    if (d['phase'] != 2 or d['health'] != 1 or d['preroll_ready'] != 1
            or not all(d[k] for k in ('epoch', 'generation', 'serial', 'completed', 'accepted', 'wall_ns'))
            or any(d[k] for k in ('closing', 'admission', 'frame_admission', 'throttled'))):
        return 'not ready'
    if not (0 < sent <= d['now_ns'] <= now and now - sent <= FRESH
            and d['dq_ns'] <= sent and 0 < d['complete_ns'] <= sent
            and now - d['complete_ns'] <= FRESH and 0 < d['writer_ns'] <= sent
            and now - d['writer_ns'] <= FRESH):
        return 'stale snapshot or invalid time'
    if not (0 < d['result_source_ns'] <= d['result_ready_ns'] <= valid <= sent
            and valid - d['result_source_ns'] <= AGE and sent - valid <= AGE
            and now - valid <= FRESH and d['positive'] <= d['accepted'] <= d['received']):
        return 'invalid or stale detection'
    if (d['free_mb'] < 1000 or d['volume_state'] != 1 or not 0 < d['volume_sample_ms'] <= sent // 1_000_000
            or now // 1_000_000 - d['volume_sample_ms'] > 20_000):
        return 'volume unavailable'
    if (not 0 < d['audited_ns'] <= d['now_ns'] or d['now_ns'] - d['audited_ns'] > 90 * NS
            or any(d[k] for k in ('invalid_receipts', 'invalid_media', 'failed_receipts',
                                  'holds', 'conflicts', 'orphans', 'errors'))):
        return 'archive unhealthy or stale'
    for key in ('encoder_failures', 'return_failures', 'packet_alloc_failures', 'failed'):
        if d[key]:
            return key


def assess(samples):
    """Evaluate a continuous idle run, including health during the warm-up."""
    return _assess(samples, required=2, require_idle=True, steady=True)


def assess_progress(samples, required=63, idle=True):
    """Check recovery or loaded progress. Rates here are descriptive only."""
    if type(required) is not int or required < 2 or type(idle) is not bool:
        raise ValueError('need at least two samples and an explicit idle policy')
    return _assess(samples, required=required, require_idle=idle, steady=False)


def _assess(samples, required, require_idle, steady):
    metrics = {}

    def result(status, *reasons):
        return dict(status=status, reasons=list(reasons), metrics=metrics)

    if not isinstance(samples, list) or not samples:
        return result('UNVERIFIED', 'missing samples')
    metrics['samples'] = len(samples)
    rows = []
    idle = True
    for i, sample in enumerate(samples):
        try:
            d = decode(sample)
        except (ValueError, struct.error) as exc:
            return result('FAIL', 'sample {}: {}'.format(i, exc))
        issue = _health(d)
        if issue:
            return result('FAIL', 'sample {}: {}'.format(i, issue))
        if any(d[k] for k in IDLE) or d['cooldown_until_ns'] > d['mono_ns']:
            idle = False
        if rows:
            a = rows[-1]
            if any(a[k] != d[k] for k in IDENTITY):
                return result('FAIL', 'sample {}: identity changed'.format(i))
            if any(a[k] >= d[k] for k in CLOCKS) or d['received'] < a['received']:
                return result('FAIL', 'sample {}: stalled or reversed'.format(i))
            dt = d['mono_ns'] - a['mono_ns']
            if dt > 3 * NS or d['now_ns'] - a['now_ns'] > 3 * NS:
                return result('FAIL', 'sample {}: sampling gap'.format(i))
            if d['wall_ns'] <= a['wall_ns'] or abs(d['wall_ns'] - a['wall_ns'] - dt) > NS:
                return result('FAIL', 'sample {}: wall clock jump'.format(i))
            for key in FAULTS:
                if a[key] != d[key]:
                    return result('FAIL', 'sample {}: {} changed'.format(i, key))
            if (d['driver_seq'] - a['driver_seq']) % (1 << 32) != d['completed'] - a['completed']:
                return result('FAIL', 'sample {}: driver_seq discontinuity'.format(i))
            if any(d[k] < a[k] for k in NO_LOAD):
                return result('FAIL', 'sample {}: counter rollback'.format(i))
            if any(d[k] != a[k] for k in NO_LOAD):
                idle = False
        else:
            metrics.update({k: d[k] for k in IDENTITY})
        rows.append(d)
    if require_idle and not idle:
        return result('UNVERIFIED', 'non-idle workload')
    if len(rows) < required:
        return result('UNVERIFIED', 'too few samples')
    metrics.update(first_mono_ns=rows[0]['mono_ns'], last_mono_ns=rows[-1]['mono_ns'],
                   max_clients=max(d['clients'] for d in rows),
                   dual_samples=sum(d['clients'] == 2 for d in rows))
    if not steady:
        return result('PASS', *_rates(metrics, rows, 0, len(rows) - 1, False))
    # Use the first qualifying interval, never search for a passing one.
    clocks = ('mono_ns', 'complete_ns', 'valid_ns')
    start = next((i for i, d in enumerate(rows)
                  if all(d[k] - rows[0][k] >= 20 * NS for k in clocks)), None)
    if start is None:
        return result('UNVERIFIED', 'short warm-up')
    a = rows[start]
    end = next((i for i in range(start + 1, len(rows))
                if all(rows[i][k] - a[k] >= 90 * NS for k in clocks)), None)
    if end is None:
        return result('UNVERIFIED', 'short steady window')
    failures = _rates(metrics, rows, start, end, True)
    return result('FAIL' if failures else 'PASS', *failures)


def _rates(metrics, rows, start, end, enforce):
    a, b = rows[start], rows[end]
    metrics.update(start_index=start, end_index=end)
    failures = []
    for name, count, stamp, target in (('fps', 'completed', 'complete_ns', 30),
                                       ('accepted_hz', 'accepted', 'valid_ns', 15)):
        n, dt = b[count] - a[count], b[stamp] - a[stamp]
        metrics.update({name: n * NS / dt, 'delta_' + count: n, 'delta_' + stamp: dt})
        if enforce and abs(n * NS - target * dt) * 10 > dt:
            failures.append(name + ' out of range')
    return failures


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('pid', type=int, help='camera_service PID')
    cli.add_argument('--count', type=int, default=115)
    args = cli.parse_args()
    if not 1 <= args.count <= 3600:
        cli.error('--count must be 1..3600')
    try:
        for i in range(args.count):
            start = time.monotonic()
            sample = observe(args.pid)
            print(json.dumps(sample, sort_keys=True), flush=True)
            decode(sample)
            if i + 1 < args.count:
                time.sleep(max(0, start + 1 - time.monotonic()))
    except (OSError, ValueError, struct.error) as exc:
        cli.exit(1, 'capture failed: {}\n'.format(exc))


if __name__ == '__main__':
    main()
