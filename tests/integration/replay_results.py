"""Replay S12 observations through the recorder's actual admission policy.
No SDK, experimental libraries, raw video or access to a device is needed.
"""
import argparse
import csv
import gzip
import hashlib
import io
import json
from pathlib import Path
import subprocess

R03 = '9664acee0cad403de402f1729bd4be0e9367122209ae6e5f778cefd15dabd670'
MANIFEST = 'bb28d8d91c31130a07c04e0c13c0351426236b6468d9e8840e7d755402cd7598'


def require(test, message):
    if not test:
        raise ValueError(message)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def run(tool, mode, gen, main, packets, observe=False):
    events = [(clock, 'M', row) for clock, row in main]
    events.extend((row[4], 'R', row) for row in packets)
    # Main DQ before result application for ties. Source stamps alone do
    # not tell us when a frame became visible to the recorder.
    events.sort(key=lambda x: x[:2])
    stream = [str(gen)] + [op + ' ' + ' '.join(map(str, row)) for _, op, row in events]
    args = [str(tool), mode] + (['--observe'] if observe else [])
    output = subprocess.run(args, input='\n'.join(stream) + '\n',
                            stdout=subprocess.PIPE, text=True, check=True, timeout=15)
    results = [tuple(map(int, line.split())) for line in output.stdout.splitlines()]
    require(len(results) == len(packets), 'missing or duplicate admission')
    return results


def numbers(row, fields):
    return tuple(int(row[k]) for k in fields.split())


def live(tool, name, frames, results, observe=False):
    main = [(int(r['dq_mono_ns']), numbers(r, 'epoch frame_seq driver_sequence driver_timestamp_ns'))
            for r in frames]
    packets = [numbers(r, 'packet_generation driver_seq stamp_ns ready_ns apply_ns '
                          'serial skipped driver_breaks hit') for r in results]
    gen = int(results[0]['generation'])
    require(all(int(r['generation']) == gen and r['policy'] == 'latest' and
                r['result'] == 'accepted' and r['hit'] == '0' for r in results), name)
    actual = run(tool, 'latest', gen, main, packets, observe)
    selected = windows = anchor = 0
    for i, (r, got) in enumerate(zip(results, actual)):
        expected = numbers(r, 'epoch frame_seq driver_seq ready_ns restart') + (0,)
        if observe:
            # Frozen r03 has one epoch and generation per segment, no hits.
            require(r['epoch'] == results[0]['epoch'], name + ' changed epoch')
            selected += (packets[i][1] - packets[0][1]) % 2 == 0
            dt = packets[i][4] - packets[anchor][4]
            count = i - anchor
            if dt >= 5000000000:
                anchor = i
                windows += 1
            else:
                dt = count = 0
            expected += (selected, 0, count, dt)
        require(got == expected, (name, r['serial'], got, expected))
    summary = dict(main=len(main), accepted=len(actual),
                   skipped=sum(p[6] for p in packets), restarts=sum(r[4] for r in actual))
    if observe:
        summary.update(phase_samples=selected, rate_windows=windows)
    return summary


def historical(tool, rows):
    # Only the source sequence and frame decisions are historical. The
    # main timeline and the arrival times are a deterministic fixture.
    seq = [int(r['source_seq']) for r in rows]
    require(seq == list(range(240, 331, 2)), 'incorrect historical sample set')

    def stamp(i):
        return 1000000000 + (i - seq[0]) * 1000000000 // 30

    main = [(stamp(i) + 6000000, (7, i - seq[0], i, stamp(i))) for i in range(seq[0], seq[-1]+1)]
    packets = [(1, i, stamp(i), stamp(i)+43000000, stamp(i)+50000000, k+1, int(k > 0),
                0, int(rows[k]['hit'])) for k, i in enumerate(seq)]
    admitted = run(tool, 'latest15', 1, main, packets)
    hits = [p[1] for p in packets if p[-1]]
    threshold = [r[2] for r in admitted if r[-1] == 3]
    require(hits == [292, 294, 296, 298, 300] and threshold == [296], 'streak changed')
    require([r[2] for r in admitted] == seq and sum(r[4] for r in admitted) == 1,
            'sampled source or continuity changed')
    return dict(samples=len(seq), hits=hits, three_hits=threshold, clock='synthetic')


def full_phase_fixture(tool, rows):
    # Keep the 46 recorded decisions. All interleaved negatives, all clocks,
    # and the 30 Hz source schedule are synthetic. No recall claim.
    hit = {int(r['source_seq']): int(r['hit']) for r in rows}
    main, packets = [], []
    for serial, seq in enumerate(range(240, 331), 1):
        t = 1000000000 + (serial - 1) * 1000000000 // 30
        main.append((t + 6000000, (7, serial, seq, t)))
        packets.append((1, seq, t, t+43000000, t+50000000, serial, 0, 0, hit.get(seq, 0)))
    actual = run(tool, 'latest', 1, main, packets, True)
    require(all(len(r) == 10 and r[6] == (r[2]-240)//2+1 and r[7] == int(r[2]>=296)
                for r in actual) and max(r[5] for r in actual) == 1, 'phase changed')
    return dict(clock='synthetic', inserted_negatives=45, selected=actual[-1][6],
                all_result_max_streak=1, phase_confirmation=296)


def replay(tool, source, revision='r02'):
    data = (source / 'SHA256SUMS').read_bytes()
    require(revision in ('r02', 'r03'), 'unsupported revision')
    observe = revision == 'r03'
    digest = R03 if observe else MANIFEST
    require(sha(data) == digest, 'not the frozen S12 ' + revision + ' manifest')
    digests = {p: h for h, p in (s.split('  ', 1) for s in data.decode().splitlines())}

    def read(path):
        content = (source / path).read_bytes()
        require(sha(content) == digests[path], 'input mismatch ' + path)
        if path.endswith('.gz'):
            content = gzip.decompress(content)
        return list(csv.DictReader(io.StringIO(content.decode('utf-8'))))

    segments = {}
    for row in read('segments.csv'):
        if row['frame_log'] != 'on':
            continue
        name = row['run']
        prefix = 'observations/' + name + '/main.csv'
        segments[name] = live(tool, name, read(prefix + '.gz'), read(prefix + '.side.csv.gz'), observe)
    totals = {k: sum(r[k] for r in segments.values()) for k in ('main', 'accepted', 'skipped', 'restarts')}
    expected = (dict(main=52308, accepted=52185, skipped=53, restarts=15) if observe else
                dict(main=41849, accepted=41711, skipped=82, restarts=12))
    require(len(segments) == expected['restarts'] and totals == expected, 'incomplete logs')
    decisions = read('decisions.csv')
    result = dict(s12_manifest=digest, full_segments=segments, totals=totals,
                  historical_decisions=historical(tool, decisions))
    if observe:
        result['full_phase_fixture'] = full_phase_fixture(tool, decisions)
        for key in ('phase_samples', 'rate_windows'):
            totals[key] = sum(s[key] for s in segments.values())
    return result


if __name__ == '__main__':
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('evidence', type=Path)
    cli.add_argument('--revision', choices=('r02', 'r03'), default='r02')
    cli.add_argument('--tool', type=Path, default=Path('build/host-next/replay_results'))
    args = cli.parse_args()
    print(json.dumps(replay(args.tool.resolve(), args.evidence, args.revision), indent=2, sort_keys=True))
