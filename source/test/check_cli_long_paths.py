#!/usr/bin/env python3
import argparse
from pathlib import Path
import subprocess
import sys
import tempfile


def check_case(encoder, case, long_parent):
    case.mkdir()
    leaf = 'result.stats'
    if long_parent:
        relative = Path('d' * (280 - len(str(case / leaf)) - 1)) / leaf
    else:
        relative = Path('=' + 's' * (280 - len(str(case)) - 2))
    plain = str(case / relative)
    if len(plain) != 280 or max(map(len, relative.parts)) > 240:
        raise RuntimeError(f'Test root must allow a 280-character path: {plain}')
    stats_arg_extended = '\\\\?\\' + plain.replace('/', '\\')
    stats = Path(stats_arg_extended)
    stats.parent.mkdir(parents=True, exist_ok=True)
    cutree = stats.with_name(stats.name + '.cutree')
    stats_arg = f'--stats={relative}' if long_parent else f'--stats=={stats_arg_extended}'
    output = case / 'result.hevc'
    output.write_bytes(b'old bitstream')
    if not long_parent:
        stats.write_bytes(b'old stats')
        cutree.write_bytes(b'old CU-tree')
    frame = bytes([64]) * (64 * 64) + bytes([128]) * (64 * 64 // 2)
    (case / 'input.yuv').write_bytes(frame * 12)
    base = [str(encoder), '--input', 'input.yuv', '--input-res', '64x64',
            '--input-depth', '8', '--fps', '24', '--frames', '12',
            '--preset', 'ultrafast', '--pools', 'none', '--frame-threads', '1',
            '--no-progress', '--bitrate', '200', '--cutree', '--rc-lookahead', '4',
            '--bframes', '0', stats_arg, '-o', output.name, '--pass']

    def run(pass_number):
        result = subprocess.run([*base, str(pass_number)], cwd=case,
                                capture_output=True, timeout=30)
        log = case / f'pass-{pass_number}.log'
        log.write_bytes(result.stdout + result.stderr)
        if result.returncode or b'encoded 12 frames' not in log.read_bytes():
            raise RuntimeError(f'Pass {pass_number} returned {result.returncode}. See {log}')
        if not output.read_bytes().startswith(b'\x00\x00\x00\x01'):
            raise RuntimeError(f'{output} was not replaced by a bitstream')
        for directory in {Path('\\\\?\\' + str(case)), stats.parent}:
            remnants = [path for path in directory.iterdir()
                        if path.name.startswith(('.x265-abr-', '.x265-stats-', '.x265-abr-recovery'))]
            if remnants:
                raise RuntimeError(f'{directory} retained transaction artifacts: {remnants}')

    run(1)
    pass1 = stats.read_bytes(), cutree.read_bytes()
    if any(not data or data.startswith(b'old ') for data in pass1):
        raise RuntimeError(f'{stats} and {cutree} did not receive complete pass 1 stats')
    output.write_bytes(b'old pass 2 bitstream')
    run(2)
    if (stats.read_bytes(), cutree.read_bytes()) != pass1:
        raise RuntimeError('Pass 2 modified its input stats')

    old_output = output.read_bytes()

    def reject_stats(label, invalid):
        result = subprocess.run([*base, '1', '--stats', invalid], cwd=case,
                                capture_output=True, timeout=30)
        log = case / f'{label}.log'
        log.write_bytes(result.stdout + result.stderr)
        if (result.returncode != 1 or b'--stats path exceeds' not in result.stderr or
                (stats.read_bytes(), cutree.read_bytes()) != pass1 or output.read_bytes() != old_output):
            raise RuntimeError(f'{label} was not rejected cleanly. See {log}')

    if long_parent:
        oversized = Path('d' * 140) / ('s' * 140)
        old_stats = Path('\\\\?\\' + str(case / oversized).replace('/', '\\'))
        old_stats.parent.mkdir()
        old_stats.write_bytes(b'old oversized stats')
        reject_stats('oversized', str(oversized))
        if old_stats.read_bytes() != b'old oversized stats':
            raise RuntimeError('Oversized path modified the old stats')
        reject_stats('dos-device', stats_arg_extended.rsplit('\\', 1)[0] + r'\nUl.log')
    else:
        reject_stats('trailing-dot', stats_arg_extended + '.')
        reject_stats('trailing-space', stats_arg_extended + ' ')
        reject_stats('alternate-data-stream', stats_arg_extended + ':stream')


def main():
    parser = argparse.ArgumentParser(description='Verify Windows long two-pass CLI paths')
    parser.add_argument('--encoder', type=Path, required=True)
    parser.add_argument('--output-dir', type=Path, required=True)
    args = parser.parse_args()
    if sys.platform != 'win32':
        parser.error('This test requires Windows')
    args.output_dir.mkdir(parents=True, exist_ok=True)
    root = Path(tempfile.mkdtemp(prefix='run-', dir=args.output_dir.resolve()))
    print(f'Long path regression logs: {root}', flush=True)
    encoder = args.encoder.resolve(strict=True)
    check_case(encoder, root / 'relative-parent', long_parent=True)
    check_case(encoder, root / 'extended-file', long_parent=False)


if __name__ == '__main__':
    main()
