#!/usr/bin/env python3
import argparse
import ctypes
from ctypes import wintypes
from pathlib import Path
import subprocess
import tempfile
import time


TARGETS = ('first/a.hevc', 'second/b.hevc', 'second/c.yuv')
LOG_PREFIX = '.x265-abr-transaction-'


def setup(root, name, missing=()):
    case = root / name
    previous = {}
    for target in TARGETS:
        path = case / target
        path.parent.mkdir(parents=True, exist_ok=True)
        previous[target] = None if target in missing else f'old {target}\n'.encode('ascii')
        if previous[target] is not None:
            path.write_bytes(previous[target])
    return case, previous


def run(harness, case, operation, status, message=None, *, target=None):
    log = case / f'{operation}.log'
    command = [harness, operation]
    if target is not None:
        command.append(target)
    with log.open('wb') as stream:
        result = subprocess.run(command, cwd=case, stdin=subprocess.DEVNULL,
                                stdout=stream, stderr=subprocess.STDOUT, timeout=15, check=False)
    if result.returncode != status:
        raise RuntimeError(f'{operation}: expected exit {status}, got {result.returncode}. See {log}')
    if message and message not in log.read_text(encoding='ascii', errors='replace'):
        raise RuntimeError(f'{operation}: no {message!r}. See {log}')


def check_outputs(case, expected):
    for target, content in expected.items():
        path = case / target
        actual = path.read_bytes() if path.exists() else None
        if actual != content:
            raise RuntimeError(f'{path} does not match expected contents {content!r}: {actual!r}')


def check_clean(case):
    leftovers = list(case.rglob('.x265-abr-*'))
    if leftovers:
        raise RuntimeError(f'{case} retained transaction artifacts: {leftovers}')


def check_cli_stats(encoder, root):
    case = root / 'cli-stats'
    case.mkdir()
    frame = bytes([64]) * (64 * 64) + bytes([128]) * (64 * 64 // 2)
    (case / 'input.yuv').write_bytes(frame * 12)
    options = ('--input input.yuv --input-res 64x64 --input-depth 8 --fps 24 --frames 12 '
               '--preset ultrafast --pools none --frame-threads 1 --no-progress '
               '--pass 1 --bitrate 200 --cutree --rc-lookahead 4 --bframes 0')
    old = {f'pass{i}.{suffix}': f'old {i} {suffix}'.encode()
           for i in range(2) for suffix in ('hevc', 'stats', 'stats.cutree')}
    for mode in ('csv-conflict', 'second-input-error', 'success'):
        for name, data in old.items():
            (case / name).write_bytes(data)
        lines = [f'[p{i}:0:nil] {options} --stats pass{i}.stats -o pass{i}.hevc' for i in range(2)]
        if mode == 'csv-conflict':
            lines[0] += ' --csv pass1.stats'
        elif mode == 'second-input-error':
            (case / 'bad.yuv').write_bytes(frame + b'partial')
            lines[1] = lines[1].replace('input.yuv', 'bad.yuv')
        (case / 'ladder.txt').write_text('\n'.join(lines) + '\n')
        result = subprocess.run([encoder, '--abr-ladder', 'ladder.txt'], cwd=case,
                                capture_output=True, timeout=30)
        (case / f'{mode}.log').write_bytes(result.stdout + result.stderr)
        if mode == 'success':
            if result.returncode or any((case / p).read_bytes() == data for p, data in old.items()):
                raise RuntimeError(f'CLI did not publish every stats/bitstream output: {result.stderr!r}')
        else:
            if not 0 < result.returncode < 128:
                raise RuntimeError(f'{mode} did not fail cleanly: {result.returncode}')
            check_outputs(case, old)
        check_clean(case)
        if list(case.glob('.x265-stats-*')):
            raise RuntimeError(f'{mode} retained owned temporary stats')

    # Single-output two-pass jobs use the same path protection and transaction.
    single = root / 'single-stats'
    single.mkdir()
    (single / 'input.yuv').write_bytes(frame * 12)
    base = options.split()
    for pass_number in (1, 2, 3):
        successful = subprocess.run([encoder, *base, '--stats', 'result.stats', '-o', 'result.hevc'],
                                    cwd=single, capture_output=True, timeout=30)
        if successful.returncode:
            raise RuntimeError(successful.stderr)
        previous = {p.name: p.read_bytes() for p in single.iterdir()
                    if p.name in ('result.stats', 'result.stats.cutree', 'result.hevc')}
        for flag, target in (('-o', 'result.stats'), ('--csv', 'result.stats'),
                             ('--log-file', 'result.stats'), ('--progress-file', 'result.stats'),
                             ('-o', 'result.stats.cutree')):
            command = [encoder, *base, '--pass', str(pass_number), '--stats', 'result.stats',
                       '-o', 'result.hevc', flag, target]
            result = subprocess.run(command, cwd=single, capture_output=True, timeout=30)
            if not 0 < result.returncode < 128:
                raise RuntimeError(f'pass {pass_number} {flag} {target} did not reject overlap')
            check_outputs(single, previous)
            check_clean(single)


def journal(case, state, require_backups=True):
    records = [path for path in case.rglob(f'{LOG_PREFIX}*') if (path / 'plan').is_file()]
    if len(records) != 1:
        raise RuntimeError(f'{case} expected one recovery directory: {records}')
    record = records[0]
    if require_backups and not list(case.rglob('old.*')):
        raise RuntimeError(f'{record} lost the plan or old files')
    for name in ('READY', 'COMMITTED', 'ROLLED_BACK'):
        if (record / name).is_file() != (name in state):
            raise RuntimeError(f'{record} has unexpected {name} state')
    return record


def check_lock(harness, root):
    case, previous = setup(root, 'lock')
    log = case / 'hold.log'
    with log.open('wb') as stream:
        with subprocess.Popen([harness, 'hold'], cwd=case, stdin=subprocess.PIPE,
                              stdout=stream, stderr=subprocess.STDOUT) as holder:
            try:
                for _ in range(150):
                    if b'locked' in log.read_bytes():
                        break
                    if holder.poll() is not None:
                        raise RuntimeError(f'Lock holder exited before starting. See {log}')
                    time.sleep(0.1)
                else:
                    raise RuntimeError(f'Lock holder timed out. See {log}')
                run(harness, case, 'recover-remote', 1)
                check_outputs(case, previous)
                holder.communicate(b'\n', timeout=15)
                if holder.returncode:
                    raise RuntimeError(f'Lock holder returned {holder.returncode}. See {log}')
            finally:
                if holder.poll() is None:
                    holder.kill()
    run(harness, case, 'recover-remote', 0)
    check_clean(case)


def check_dos_alias(harness, root, replacements):
    get_short_path = ctypes.WinDLL('kernel32', use_last_error=True).GetShortPathNameW
    get_short_path.argtypes = (wintypes.LPCWSTR, wintypes.LPWSTR, wintypes.DWORD)
    get_short_path.restype = wintypes.DWORD
    for operation in ('publish', 'fail-second'):
        case, previous = setup(root, f'dos-alias-{operation}')
        long_target = 'first/long rendition output.hevc'
        path = case / long_target
        previous[long_target] = b'old DOS alias target\n'
        path.write_bytes(previous[long_target])
        short = ctypes.create_unicode_buffer(32768)
        size = get_short_path(str(path), short, len(short))
        if not size:
            raise ctypes.WinError(ctypes.get_last_error())
        if size >= len(short):
            raise RuntimeError(f'Short path for {path} exceeded the test buffer')
        short_name = Path(short.value).name
        if short_name.casefold() == path.name.casefold():
            print(f'SKIP DOS alias {operation}: no short name on {path.drive}')
            continue
        alias = f'first/{short_name}'
        if (case / alias).read_bytes() != previous[long_target]:
            raise RuntimeError(f'{alias} did not resolve to {path}')
        if operation == 'publish':
            run(harness, case, operation, 0, target=alias)
            expected = {**previous, TARGETS[1]: replacements[TARGETS[1]], TARGETS[2]: replacements[TARGETS[2]],
                        long_target: f'replacement {alias}\n'.encode('ascii')}
        else:
            run(harness, case, operation, 3, 'injected failure: publish b.hevc', target=alias)
            expected = previous
        check_outputs(case, expected)
        if not any(child.name == path.name for child in path.parent.iterdir()):
            raise RuntimeError(f'{operation} did not preserve the real filename {path}')
        check_clean(case)
        print(f'DOS alias {operation} validated ({short_name})')


def check_cli_recovery(harness, encoder, root, single=False, stats_only=False):
    suffix = '-stats' if stats_only else '-single' if single else ''
    case, previous = setup(root, 'recover-before-input' + suffix)
    source = case / 'first/a.y4m'
    frame = b'FRAME\n' + bytes([16]) * (64 * 64) + bytes([128]) * (64 * 64 // 2)
    y4m = b'YUV4MPEG2 W64 H64 F24:1 Ip A0:0 C420\n' + frame * 4
    source.write_bytes(y4m)
    run(harness, case, 'crash-y4m', 90, 'after publishing a.y4m')
    journal(case, ('READY',))
    if source.read_bytes() != b'replacement first/a.y4m\n':
        raise RuntimeError(f'{source} did not receive the invalid replacement')

    config = case / 'ladder.txt'
    config.write_text('[recovered:0:nil] --input first/a.y4m --frames 4 --preset ultrafast '
                      '--pools none --frame-threads 1 --ctu 16 --bitrate 400 --no-progress -o second/b.hevc\n',
                      encoding='ascii')
    output = 'third/result.hevc' if stats_only else TARGETS[1]
    stats = 'second/run.stats'
    if stats_only:
        (case / output).parent.mkdir()
    log = case / 'encode.log'
    with log.open('wb') as stream:
        command = ([encoder, '--input', 'first/a.y4m', '--frames', '4', '--preset', 'ultrafast',
                    '--pools', 'none', '--frame-threads', '1', '--ctu', '16', '--bitrate', '400',
                    '--no-progress', '-o', output] if single else
                   [encoder, '--abr-ladder', config.name])
        if stats_only:
            command.extend(['--pass', '1', '--stats', stats])
        result = subprocess.run(command, cwd=case, stdin=subprocess.DEVNULL,
                                stdout=stream, stderr=subprocess.STDOUT, timeout=15, check=False)
    if result.returncode or b'encoded 4 frames' not in log.read_bytes():
        raise RuntimeError(f'CLI did not encode the recovered input. See {log}')
    if not (case / output).read_bytes().startswith(b'\x00\x00\x00\x01'):
        raise RuntimeError(f'{case / output} does not start with an Annex B start code')
    if stats_only and not (case / stats).stat().st_size:
        raise RuntimeError(f'{case / stats} did not receive encoded stats')
    previous[output] = (case / output).read_bytes()
    previous['first/a.y4m'] = y4m
    check_outputs(case, previous)
    check_clean(case)


def check_long_path(harness, root, replacements):
    case, previous = setup(root, 'long-path')
    relative = Path('first') / ('a' * 120) / ('b' * 120) / 'long.hevc'
    target = str(case / relative).replace('/', '\\')
    if len(target) < 260:
        raise RuntimeError(f'{target} is shorter than MAX_PATH')
    argument = '\\\\?\\' + target
    extended = Path(argument)
    extended.parent.mkdir(parents=True)
    previous[extended] = b'old long-path output\n'
    extended.write_bytes(previous[extended])
    new = {**replacements, extended: f'replacement {argument}\n'.encode('ascii')}
    new[TARGETS[0]] = previous[TARGETS[0]]

    run(harness, case, 'crash-after-second', 90, 'after publishing b.hevc', target=argument)
    check_outputs(case, {**new, TARGETS[2]: previous[TARGETS[2]]})
    run(harness, case, 'recover-remote', 0)
    check_outputs(case, previous)
    check_clean(case)
    check_clean(extended.parent)

    run(harness, case, 'publish', 0, target=argument)
    check_outputs(case, new)
    check_clean(case)
    check_clean(extended.parent)


def main():
    parser = argparse.ArgumentParser(description='Verify Windows ABR output transaction rollback and recovery')
    parser.add_argument('--harness', type=Path, required=True)
    parser.add_argument('--encoder', type=Path, required=True)
    parser.add_argument('--output-dir', type=Path, required=True)
    args = parser.parse_args()
    harness = args.harness.resolve(strict=True)
    encoder = args.encoder.resolve(strict=True)
    args.output_dir.mkdir(parents=True, exist_ok=True)
    root = Path(tempfile.mkdtemp(prefix='run-', dir=args.output_dir.resolve()))
    print(f'ABR transaction regression logs: {root}')
    replacements = {target: f'replacement {target}\n'.encode('ascii') for target in TARGETS}

    case, _ = setup(root, 'success', missing=(TARGETS[1],))
    run(harness, case, 'publish', 0)
    check_outputs(case, replacements)
    check_clean(case)

    case, previous = setup(root, 'case-alias', missing=(TARGETS[1],))
    run(harness, case, 'case-alias', 2, 'Duplicate ABR output path')
    check_outputs(case, {**previous, 'second/B.HEVC': None})
    check_clean(case)

    case, previous = setup(root, 'missing-dos-name')
    run(harness, case, 'missing-dos-name', 2, 'not-yet-existing DOS short-name output is ambiguous')
    check_outputs(case, {**previous, 'second/OUTPUT~2.YUV': None})
    check_clean(case)

    for operation, point, missing in (
        ('fail-backup', 'flush backup', ()),
        ('fail-second', 'publish b.hevc', ()),
        ('disk-full-after-first', 'publish b.hevc', ()),
        ('fail-third', 'publish c.yuv', (TARGETS[1],)),
    ):
        case, previous = setup(root, operation, missing=missing)
        run(harness, case, operation, 3, f'injected failure: {point}')
        check_outputs(case, previous)
        check_clean(case)

    for operation, point in (('gop-open-enospc', 'open'), ('gop-write-enospc', 'write')):
        case = root / operation
        case.mkdir()
        run(harness, case, operation, 0, f'injected disk full on GOP {point}')

    for operation in ('cancel-after-plan', 'cancel-after-first', 'cancel-after-last', 'cancel-after-committed'):
        case, previous = setup(root, operation, missing=(TARGETS[1],))
        committed = operation == 'cancel-after-committed'
        run(harness, case, operation, 0 if committed else 3, f'injected interruption: {operation}')
        check_outputs(case, replacements if committed else previous)
        check_clean(case)

    case, previous = setup(root, 'fail-rollback')
    run(harness, case, 'fail-rollback', 3, 'injected failure: restore a.hevc')
    journal(case, ('READY',))
    check_outputs(case, {**previous, TARGETS[0]: replacements[TARGETS[0]]})
    run(harness, case, 'recover-remote', 0)
    check_outputs(case, previous)
    check_clean(case)

    for operation, point in (('throw-during-backup', 'flush backup'), ('throw-after-first', 'after publishing a.hevc')):
        case, previous = setup(root, operation)
        run(harness, case, operation, 3, f'injected exception: {point}')
        check_outputs(case, previous)
        check_clean(case)

    case, previous = setup(root, 'throw-rollback')
    run(harness, case, 'throw-rollback', 3, 'injected exception: restore a.hevc')
    journal(case, ('READY',))
    check_outputs(case, {**previous, TARGETS[0]: replacements[TARGETS[0]]})
    run(harness, case, 'recover-remote', 0)
    check_outputs(case, previous)
    check_clean(case)

    for operation, point, state, expected in (
        ('throw-before-ready', 'before READY', (), None),
        ('throw-after-committed', 'after COMMITTED', ('READY', 'COMMITTED'), replacements),
    ):
        case, previous = setup(root, operation)
        run(harness, case, operation, 3, f'injected exception: {point}')
        journal(case, state)
        check_outputs(case, expected or previous)
        run(harness, case, 'recover-remote', 0)
        check_outputs(case, expected or previous)
        check_clean(case)

    for operation, state, point in (
        ('crash-before-ready', (), 'before READY'),
        ('crash-after-first', ('READY',), 'after publishing a.hevc'),
        ('crash-after-last', ('READY',), 'after publishing c.yuv'),
        ('crash-after-committed', ('READY', 'COMMITTED'), 'after COMMITTED'),
    ):
        case, previous = setup(root, operation)
        run(harness, case, operation, 90, f'injected crash: {point}')
        journal(case, state)
        if operation in ('crash-after-last', 'crash-after-committed'):
            check_outputs(case, replacements)
        elif 'READY' in state:
            check_outputs(case, {**previous, TARGETS[0]: replacements[TARGETS[0]]})
        else:
            check_outputs(case, previous)
        run(harness, case, 'recover-remote', 0)
        check_outputs(case, replacements if 'COMMITTED' in state else previous)
        check_clean(case)

    case, previous = setup(root, 'interrupted-rollback')
    run(harness, case, 'crash-after-second', 90, 'after publishing b.hevc')
    check_outputs(case, {**replacements, TARGETS[2]: previous[TARGETS[2]]})
    run(harness, case, 'crash-rollback', 90, 'after restoring b.hevc')
    record = journal(case, ('READY',))
    check_outputs(case, {**previous, TARGETS[0]: replacements[TARGETS[0]]})
    if (case / 'second' / record.name / 'old.1').exists():
        raise RuntimeError('restored output still has a separate old backup')
    # Older builds can leave a restoration copy behind after a failed rollback.
    (record / 'restore.0').write_bytes(previous[TARGETS[0]])
    run(harness, case, 'recover-remote', 0)
    check_outputs(case, previous)
    check_clean(case)

    case, previous = setup(root, 'crash-with-unused-stage')
    previous['first/optional.cutree'] = b'old optional stats'
    (case / 'first/optional.cutree').write_bytes(previous['first/optional.cutree'])
    run(harness, case, 'crash-with-unused-stage', 90, 'after publishing a.hevc')
    journal(case, ('READY',))
    check_outputs(case, {**previous, TARGETS[0]: replacements[TARGETS[0]]})
    run(harness, case, 'recover-remote', 0)
    check_outputs(case, previous)
    check_clean(case)

    for state, expected_operation in (('COMMITTED', 'crash-after-committed'),
                                      ('ROLLED_BACK', 'crash-after-rolled-back')):
        case, previous = setup(root, f'interrupted-cleanup-{state.lower()}')
        if state == 'ROLLED_BACK':
            run(harness, case, 'crash-after-first', 90, 'after publishing a.hevc')
        run(harness, case, expected_operation, 90, f'after {state}')
        record = journal(case, ('READY', state))
        # Reproduce the on-disk state after cleanup reaches the first participant.
        for path in case.rglob('old.*'):
            path.unlink()
        for stage in case.rglob('.x265-abr-[0-9]*'):
            for path in stage.iterdir():
                path.unlink()
            stage.rmdir()
        (case / 'second/.x265-abr-recovery').unlink()
        (case / 'second' / record.name).rmdir()
        journal(case, ('READY', state), require_backups=False)
        run(harness, case, 'recover-coordinator', 0)
        check_outputs(case, replacements if state == 'COMMITTED' else previous)
        check_clean(case)

    for name in ('corrupt-plan', 'modified-plan', 'missing-ready', 'external-change'):
        case, previous = setup(root, name)
        run(harness, case, 'crash-after-first', 90, 'after publishing a.hevc')
        record = journal(case, ('READY',))
        expected = {**previous, TARGETS[0]: replacements[TARGETS[0]]}
        if name == 'corrupt-plan':
            (record / 'plan').write_bytes(b'invalid plan\n')
        elif name == 'modified-plan':
            plan = record / 'plan'
            original = plan.read_bytes()
            lines = original.splitlines(keepends=True)
            target = Path(TARGETS[1]).name.encode('ascii').hex().encode('ascii')
            for index, line in enumerate(lines):
                fields = line.split()
                if len(fields) == 5 and fields[2] == target:
                    # The target is still old. A valid but changed new digest is otherwise invisible to rollback.
                    final_digit = b'1' if fields[-1].endswith(b'0') else b'0'
                    lines[index] = line[:-2] + final_digit + b'\n'
                    break
            altered = b''.join(lines)
            if altered == original:
                raise RuntimeError(f'{plan} did not contain the expected participant')
            plan.write_bytes(altered)
        elif name == 'missing-ready':
            (record / 'READY').unlink()
        else:
            expected[TARGETS[0]] = b'external change\n'
            (case / TARGETS[0]).write_bytes(expected[TARGETS[0]])
        backup_contents = {path: path.read_bytes() for path in case.rglob('old.*')}
        run(harness, case, 'recover-remote', 1)
        check_outputs(case, expected)
        journal(case, () if name == 'missing-ready' else ('READY',))
        for path, contents in backup_contents.items():
            if path.read_bytes() != contents:
                raise RuntimeError(f'Failed recovery modified {path}')

    for name in ('missing-backup', 'damaged-backup'):
        case, previous = setup(root, name)
        run(harness, case, 'crash-after-last', 90, 'after publishing c.yuv')
        record = journal(case, ('READY',))
        backups = list(case.rglob('old.*'))
        [backup] = [path for path in backups if path.read_bytes() == previous[TARGETS[0]]]
        if name == 'missing-backup':
            backup.unlink()
        else:
            backup.write_bytes(b'damaged backup\n')
        markers = list(case.rglob('.x265-abr-recovery'))
        recovery_files = [record / 'plan', record / 'READY', *markers, *backups]
        retained = {path.relative_to(case): path.read_bytes() if path.exists() else None for path in recovery_files}
        check_outputs(case, replacements)
        run(harness, case, 'recover-remote', 1, 'missing or changed recovery backup')
        check_outputs(case, {**replacements, **retained})
        journal(case, ('READY',))

    check_lock(harness, root)
    check_dos_alias(harness, root, replacements)
    check_cli_recovery(harness, encoder, root)
    check_cli_recovery(harness, encoder, root, single=True)
    check_cli_recovery(harness, encoder, root, single=True, stats_only=True)
    check_long_path(harness, root, replacements)
    check_cli_stats(encoder, root)
    print('ABR output transaction rollback and recovery validated')


if __name__ == '__main__':
    main()
