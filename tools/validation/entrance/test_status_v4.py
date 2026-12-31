"""Host simulation of supervisor v4 packets, including Linux kernel peer checks."""
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import unittest

from status_v4 import FIELDS, NS, PACKET, assess, assess_progress, decode, observe


def patch(sample, **overrides):
    """Change one raw record in place, without relying on derived fields."""
    values = dict(zip(FIELDS, PACKET.unpack(bytes.fromhex(sample['packet_hex']))))
    for key, value in overrides.items():
        if key in sample:
            sample[key] = value
        if key in values:
            values[key] = value
        elif key not in sample:
            raise KeyError(key)
    sample['packet_hex'] = PACKET.pack(*(values[k] for k in FIELDS)).hex()
    return sample


def samples(n=115, **overrides):
    """Synthetic 1 Hz idle observations. No footage or device access."""
    records = []
    for i in range(n):
        t = (100 + i) * NS
        record = dict(boot_id='00000000-0000-4000-8000-000000000001', mono_ns=t, wall_ns=t,
                      owner=101, reader_uid=0, peer_pid=101, peer_uid=0, packet_hex=bytes(616).hex())
        fields = dict(schema_version=4, length=616, recorder=102, version=3, size=448,
                      owner=101, instance=123, serial=1 + i, phase=2, epoch=1, generation=1,
                      completed=30 * (1 + i), driver_seq=30 * (1 + i) + 1, health=1,
                      accepted=15 * (1 + i), received=15 * (1 + i), volume_state=1, free_mb=1800,
                      volume_sample_ms=t // 1000000, preroll_ready=1, now_ns=t, sent_ns=t,
                      complete_ns=t, valid_ns=t, writer_ns=t, audited_ns=t,
                      result_source_ns=t - 50000000, result_ready_ns=t - 1000000)
        fields.update(overrides)
        fields.setdefault('frame_instance', fields['instance'])
        fields.setdefault('peer_pid', fields['owner'])
        fields.setdefault('peer_uid', fields.get('reader_uid', 0))
        records.append(patch(record, **fields))
    return records


class StatusTest(unittest.TestCase):
    @unittest.skipUnless(sys.platform == 'linux', 'Linux C++ publisher')
    def test_production_publisher(self):
        self.check_publisher([])

    @unittest.skipUnless(sys.platform == 'linux', 'Linux C++ publisher')
    def test_production_publisher_asan_ubsan(self):
        self.check_publisher(['-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                              '-fno-omit-frame-pointer', '-fno-pie', '-no-pie', '-g'])

    def check_publisher(self, flags):
        source = Path(__file__).resolve().with_name('test_status_publisher.cpp')
        with tempfile.TemporaryDirectory() as tmp:
            exe = str(Path(tmp) / 'publisher')
            subprocess.run(['g++', '-std=c++17', '-Wall', '-Wextra', '-Werror', *flags,
                            '-I', str(source.parents[3]), str(source), '-o', exe], check=True)
            with subprocess.Popen([exe], stdout=subprocess.PIPE) as process:
                self.assertEqual(process.stdout.readline(), b'ready\n')
                data = decode(observe(process.pid))
                self.assertEqual(process.wait(timeout=5), 0)
            self.assertEqual([data[k] for k in ('instance', 'serial', 'free_mb', 'reject_age',
                              'block_cooldown', 'writer_ns', 'audited_ns', 'holds')],
                             [12345678901234, 19, -23, 7, 11, 4000000001, 31, 35])

    def test_layout(self):
        record = samples(1)[0]
        raw = bytearray.fromhex(record['packet_hex'])
        self.assertEqual(len(raw), 616)
        self.assertEqual(struct.unpack_from('<IIQ', raw, 96), (3, 448, 123))
        self.assertEqual(struct.unpack_from('<Q', raw, 576)[0], 100 * NS)
        struct.pack_into('<q', raw, 328, -1024)
        struct.pack_into('<Q', raw, 272, 11)
        struct.pack_into('<Q', raw, 512, 12)
        struct.pack_into('<Q', raw, 608, 13)
        record['packet_hex'] = raw.hex()
        d = decode(record)
        self.assertEqual((d['free_mb'], d['reject_age'], d['block_cooldown'], d['holds']),
                         (-1024, 11, 12, 13))

    def test_nominal_and_short(self):
        rows = samples(111)
        self.assertEqual(assess(rows)['status'], 'PASS')
        metrics = assess(rows)['metrics']
        self.assertEqual((metrics['fps'], metrics['accepted_hz']), (30, 15))
        self.assertEqual((metrics['start_index'], metrics['end_index']), (20, 110))
        for n in (0, 20, 110):
            self.assertEqual(assess(rows[:n])['status'], 'UNVERIFIED')
        self.assertEqual(assess_progress(rows[:62])['status'], 'UNVERIFIED')
        self.assertEqual(assess_progress(rows[:63])['status'], 'PASS')

    def test_distinct_clocks(self):
        rows = samples(111)
        t = rows[20]['mono_ns']
        patch(rows[20], valid_ns=t - 20000000, result_ready_ns=t - 21000000)
        # The independent warm-up must finish for both complete_ns and valid_ns.
        self.assertEqual(assess(rows)['status'], 'UNVERIFIED')
        rows = samples(111)
        t = rows[0]['mono_ns']
        patch(rows[0], valid_ns=t - 30000000, result_ready_ns=t - 31000000)
        t = rows[20]['mono_ns']
        patch(rows[20], valid_ns=t - 20000000, result_ready_ns=t - 21000000)
        self.assertAlmostEqual(assess(rows)['metrics']['accepted_hz'], 1350 / 90.02)

    def test_rate_gate_and_wrap(self):
        rows = samples(111)
        for i, record in enumerate(rows):
            patch(record, driver_seq=(2**32 - 31 + i * 30) % 2**32)
        self.assertEqual(assess(rows)['status'], 'PASS')
        patch(rows[-1], completed=3320, driver_seq=3259)
        self.assertIn('fps out of range', assess(rows)['reasons'])
        rows = samples(111)
        patch(rows[-1], accepted=1655)
        self.assertIn('accepted_hz out of range', assess(rows)['reasons'])

    def test_invalid_observations(self):
        for key, bad in dict(schema_version=3, length=576, version=2, size=432,
                             peer_uid=2, peer_pid=200, frame_instance=456, epoch=2,
                             generation=2, recorder=303, mono_ns=0, wall_ns=5,
                             gaps=1, driver_seq=991, encoder_failures=2, packet_alloc_failures=1,
                             failed=1, recovery_count=1, reject_age=1, refused=1, block_writer=1,
                             return_failures=1, volume_sample_ms=1, free_mb=999, volume_state=2,
                             preroll_ready=0, writer_ns=1, result_source_ns=1, sent_ns=1,
                             audited_ns=1, holds=1, invalid_media=1, orphans=1).items():
            with self.subTest(key=key):
                rows = samples(3)
                patch(rows[1], **{key: bad})
                self.assertEqual(assess(rows)['status'], 'FAIL')
        for bad in ('xx' * 616, '00' * 615, '00' * 617, '', None):
            row = samples(1)[0]
            row['packet_hex'] = bad
            self.assertEqual(assess([row])['status'], 'FAIL')

    def test_missed_samples_and_contamination(self):
        rows = samples()
        self.assertEqual(assess(rows[:2] + rows[5:])['status'], 'FAIL')
        patch(rows[10], clients=2, event=1)
        self.assertEqual(assess(rows)['status'], 'UNVERIFIED')
        self.assertEqual(assess_progress(rows)['status'], 'UNVERIFIED')
        self.assertEqual(assess_progress(rows, idle=False)['status'], 'PASS')
        patch(rows[-1], gaps=1)
        self.assertEqual(assess_progress(rows, idle=False)['status'], 'FAIL')

    @unittest.skipUnless(sys.platform == 'linux', 'Linux SO_PEERCRED and abstract sockets')
    def test_local_seqpacket(self):
        pid = os.getpid()
        uid = os.geteuid()
        raw = bytes.fromhex(samples(1, owner=pid, reader_uid=uid)[0]['packet_hex'])
        with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as listener:
            listener.settimeout(2)
            listener.bind('\0entrance.status.v4.{}.{}'.format(uid, pid))
            listener.listen(1)

            def publish():
                for payload in (raw, raw + b'x', raw[:-1]):
                    with listener.accept()[0] as conn:
                        conn.send(payload)

            thread = threading.Thread(target=publish)
            thread.start()
            try:
                self.assertEqual(decode(observe(pid))['owner'], pid)
                for _ in range(2):
                    with self.assertRaisesRegex(ValueError, 'wrong-sized'):
                        observe(pid)
            finally:
                thread.join(3)


if __name__ == '__main__':
    unittest.main()
