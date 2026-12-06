#!/usr/bin/env python3
"""Exercise real two-pass CU-tree files across compatible and incompatible QG grids."""
import argparse
from pathlib import Path
import re
import shutil
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--encoder', type=Path, required=True)
    parser.add_argument('--input', type=Path, required=True)
    parser.add_argument('--output-dir', type=Path, default=Path('.tmp-cutree-stats-qg'))
    args = parser.parse_args()
    root = args.output_dir.resolve()
    root.mkdir(parents=True, exist_ok=True)
    base = [str(args.encoder.resolve()), '--input', str(args.input.resolve()),
            '--preset', 'ultrafast', '--ctu', '64', '--min-cu-size', '8', '--aq-strength', '1',
            '--frames', '4', '--bitrate', '500',
            '--cutree', '--bframes', '0', '--rc-lookahead', '5', '--frame-threads', '1',
            '--pools', 'none', '--no-wpp', '--no-info', '--no-progress']

    def run(name, options, expected_error=None):
        with (root / f'{name}.log').open('wb') as log:
            result = subprocess.run(base + options + ['--output', str(root / f'{name}.hevc')],
                                    stdout=log, stderr=log, timeout=30)
        text = (root / f'{name}.log').read_text(encoding='utf-8', errors='replace')
        if expected_error is None:
            if result.returncode or 'encoded 4 frames' not in text:
                raise SystemExit(f'{name} failed: see {root / (name + ".log")}')
        elif result.returncode == 0 or expected_error not in text:
            raise SystemExit(f'{name} did not reject invalid CU-tree stats: see {root / (name + ".log")}')

    for first in (8, 16, 32, 64):
        stats = root / f'qg-{first}.stats'
        run(f'first-{first}', ['--pass', '1', '--qg-size', str(first), '--stats', str(stats)])
        if f' qg-size={first} ' not in stats.read_text(encoding='utf-8'):
            raise SystemExit(f'First pass did not preserve requested QG size {first}')
        for second in (8, 16, 32, 64):
            mismatch = (first == 8) != (second == 8)
            run(f'{first}-to-{second}', ['--pass', '2', '--qg-size', str(second), '--stats', str(stats)],
                'CU-tree qg-size layout mismatch' if mismatch else None)

    # Older encoders accept non-power-of-two QG values and use the same non-8 grid.
    legacy = root / 'qg-9.stats'
    run('first-9', ['--pass', '1', '--qg-size', '9', '--stats', str(legacy)])
    run('9-to-9', ['--pass', '2', '--qg-size', '9', '--stats', str(legacy)])
    original = (root / 'qg-8.stats').read_text(encoding='utf-8')
    for label, field in (('missing', ''), ('invalid', ' qg-size=7'),
                         ('suffix', ' qg-size=8x'), ('overflow', ' qg-size=2147483648')):
        stats = root / f'{label}.stats'
        changed, count = re.subn(r' qg-size=\S+', field, original, count=1)
        if count != 1:
            raise SystemExit('First pass did not serialize its QG size')
        stats.write_text(changed, encoding='utf-8')
        shutil.copyfile(root / 'qg-8.stats.cutree', str(stats) + '.cutree')
        run(label, ['--pass', '2', '--qg-size', '8', '--stats', str(stats)],
            'CU-tree qg-size specified in stats file not valid')
    run('no-cutree-missing-qg', ['--pass', '2', '--no-cutree', '--qg-size', '32',
                                '--stats', str(root / 'missing.stats')])
    print('CU-tree QG stats passed: 16 layout pairs, legacy QG 9, 4 malformed headers, no-CU-tree compatibility.')


if __name__ == '__main__':
    main()
