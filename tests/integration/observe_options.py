"""Check an evrec CLI under QEMU. Never supply a usable model or camera."""
import itertools
from pathlib import Path
import subprocess
import sys
import tempfile


def run(argv, case, args, status, *expected):
    p = subprocess.run(argv + args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                       timeout=12, encoding='utf-8')
    if p.returncode != status or any(s not in p.stdout for s in expected):
        raise RuntimeError((case, p.returncode, p.stdout))
    print(f'{case}: rc={p.returncode} {p.stdout.strip().splitlines()[-1:]}')


def check(argv, out):
    setup = ['-d', '/dev/null', '-o', str(out / 'event'), '--model', 'Makefile']
    detect = ['--detect', '--npu-input', 'dmabuf', '--detect-selfpath', '/dev/zero']
    base = setup + detect + ['--selfpath-contiguous']
    obs = ['--selfpath-observe']
    half = ['--selfpath-policy', 'latest15']
    reject = 'observation requires'
    mismatch = 'observation model missing or digest mismatch'
    run(argv, 'help', ['--help'], 0, '--selfpath-observe', '--selfpath-output', '--selfpath-mean')
    run(argv, 'bad-private-count', ['--selfpath-worker'], 1)
    run(argv, 'observe-only', setup + obs, 1, reject)
    run(argv, 'noncontiguous', setup + detect + half + obs, 1, reject)
    run(argv, 'explicit-fifo', base + obs + ['--selfpath-policy', 'fifo'], 1, reject)
    run(argv, 'age-policy', base + obs + ['--selfpath-policy', 'deadline100'], 1, reject)
    run(argv, 'double-observe', base + half + obs + obs, 1, 'duplicate observation')
    run(argv, 'manual', base + half + obs + ['--trigger', '/dev/null'], 1, 'no manual trigger')
    run(argv, 'every-two', base + half + obs + ['--detect-every', '2'], 1, 'every=1')
    run(argv, 'two-slots', base + half + obs + ['--detect-pipeline'], 1)
    for name, options in [('output', ('sdk', 'nc8')), ('mean', ('full', 'sampled'))]:
        option = '--selfpath-' + name
        run(argv, name + '-missing', base + half + obs + [option], 1, '缺少参数值')
        run(argv, name + '-invalid', base + half + obs + [option, 'unexpected'], 1, 'invalid')
        run(argv, name + '-twice', base + half + obs + [option, options[0]] * 2, 1, 'duplicate')
        for value in options:
            run(argv, value + '-recording', base + half + [option, value], 1, reject)
    for mode, backend, mean in itertools.product(('latest', 'latest15'), ('sdk', 'nc8'),
                                                  ('full', 'sampled')):
        opts = ['--selfpath-policy', mode, '--selfpath-output', backend, '--selfpath-mean', mean]
        label = f'policy={mode} output={backend} mean={mean} recording=disabled'
        run(argv, label, base + opts + obs, 1, label, mismatch)
    run(argv, 'reference', base + half + obs, 1, 'output=sdk mean=full recording=disabled', mismatch)
    run(argv, 'duplicate-policy', base + half + half + obs, 1, 'duplicate selfpath policy')
    run(argv, 'duplicate-device', base + half + obs + ['--detect-selfpath', '/dev/zero'], 1,
        'duplicate selfpath device')
    empty = setup + detect[:-1] + ['', '--selfpath-contiguous']
    run(argv, 'empty-device', empty + half + obs, 1, reject)
    if list(out.iterdir()):
        raise RuntimeError('admission failure reached storage')
    print('PASS observation CLI, no camera or output files')


if __name__ == '__main__':
    if len(sys.argv) < 2:
        raise SystemExit('usage: observe_options.py [qemu-aarch64-static ...] path/to/evrec')
    with tempfile.TemporaryDirectory(prefix='evrec-options-') as directory:
        check(sys.argv[1:], Path(directory))
