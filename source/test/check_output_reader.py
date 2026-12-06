#!/usr/bin/env python3
import argparse
import contextlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time


TARGETS = ('first/a.hevc', 'second/b.hevc', 'second/c.yuv')
OLD = {name: f'old {name}\n'.encode() for name in TARGETS}
TIMEOUT = 15
LOCK_ERROR = b'could not lock output directory'
CHECK_READER = """\
import json, os, sys
from pathlib import Path
targets = sys.argv[1:]
def snapshot():
    return {path: Path(path).read_bytes().hex() for path in targets}
print(json.dumps(snapshot()), flush=True)
Path('ready.tmp').write_text(str(os.getpid()), encoding='ascii')
Path('ready.tmp').replace('ready')
if sys.stdin.buffer.read(1) != b'x':
    sys.exit(9)
print(json.dumps(snapshot()), flush=True)
"""
CHECK_ARGS = "import json, sys; print(json.dumps(sys.argv[1:])); sys.exit(27)"
MARK_STARTED = "from pathlib import Path; Path('reader-ran').touch()"


def command(encoder, paths, program, *args):
    return [encoder, '--with-output-lock', *paths, '--', program, *args]


def run(case, argv, status, error=None):
    result = subprocess.run(argv, cwd=case, stdin=subprocess.DEVNULL,
                            capture_output=True, timeout=TIMEOUT)
    if result.returncode != status or (error and error not in result.stderr):
        raise RuntimeError(f'{case.name}: expected exit {status} / {error!r}, '
                           f'got {result.returncode}: {result.stderr!r}')
    return result


def setup(root, name):
    case = root / name
    for path, data in OLD.items():
        target = case / path
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(data)
    return case


def require_old(case):
    for path, data in OLD.items():
        if (case / path).read_bytes() != data:
            raise RuntimeError(f'{case.name}: unexpectedly changed {path}')


def writer_command(encoder, case):
    (case / 'input.yuv').write_bytes(bytes([128]) * (64 * 64 * 3 // 2) * 4)
    opts = ('--input input.yuv --input-res 64x64 --fps 24 --frames 4 --preset ultrafast '
            '--pools none --frame-threads 1 --ctu 16 --bitrate 400 --no-progress')
    (case / 'ladder.txt').write_text(
        ''.join(f'[p{i}:0:nil] {opts} -o {path}\n' for i, path in enumerate(TARGETS[:2])),
        encoding='ascii')
    return [encoder, '--abr-ladder', 'ladder.txt']


def require_published(case):
    for path in TARGETS[:2]:
        if not (case / path).read_bytes().startswith(b'\x00\x00\x00\x01'):
            raise RuntimeError(f'{case.name}: writer did not publish {path}')


def require_snapshot(output, reads):
    expected = {name: data.hex() for name, data in OLD.items()}
    snapshots = [json.loads(line) for line in output.splitlines()]
    if snapshots != [expected] * reads:
        raise RuntimeError(f'expected {reads} consistent snapshots, got {snapshots!r}')


@contextlib.contextmanager
def holding_reader(encoder, case):
    argv = command(encoder, TARGETS[:2], sys.executable, '-c', CHECK_READER, *TARGETS)
    with (case / 'reader.stdout').open('wb') as stdout, (case / 'reader.stderr').open('wb') as stderr:
        with subprocess.Popen(argv, cwd=case, stdin=subprocess.PIPE, stdout=stdout, stderr=stderr) as reader:
            try:
                ready = case / 'ready'
                deadline = time.monotonic() + TIMEOUT
                while not ready.exists():
                    if reader.poll() is not None or time.monotonic() >= deadline:
                        raise RuntimeError(f'{case.name}: reader never started, exit {reader.returncode}; '
                                           f'{(case / "reader.stderr").read_bytes()!r}')
                    time.sleep(0.025)
                require_snapshot((case / 'reader.stdout').read_bytes(), 1)
                yield reader, int(ready.read_text(encoding='ascii'))
            finally:
                reader.stdin.close()
                if reader.poll() is None:
                    reader.kill()


def check_launch(encoder, root):
    case = setup(root, 'launch')
    values = ['', 'with space', 'a"b', 'trailing space \\', '\\\\"', '\u753b\u8cea',
              '--help', '--abr-ladder', '--']
    read_path = '\u753b \u8cea/a.hevc'
    (case / read_path).parent.mkdir()
    result = run(case, command(encoder, [read_path, TARGETS[1]], sys.executable, '-c',
                               CHECK_ARGS, *values), 27)
    if json.loads(result.stdout) != values:
        raise RuntimeError(f'reader received different argv: {result.stdout!r}')

    run(case, command(encoder, [], sys.executable, '-c', MARK_STARTED), 1)
    run(case, command(encoder, TARGETS[:2], case / 'no-such-program', 'reader-ran'), 3,
        b'Could not start locked reader')
    marker = case / 'second/.x265-abr-recovery'
    marker.write_bytes(b'invalid record\n')
    run(case, command(encoder, TARGETS[:2], sys.executable, '-c', MARK_STARTED),
        3, b'invalid recovery record')
    if (case / 'reader-ran').exists() or marker.read_bytes() != b'invalid record\n':
        raise RuntimeError('invalid recovery launched the reader or discarded evidence')
    require_old(case)
    print('PASS argument quoting, exit status, and launch errors')


def check_contention(encoder, root):
    case = setup(root, 'contention')
    writer = writer_command(encoder, case)
    with holding_reader(encoder, case) as (reader, _):
        run(case, command(encoder, [TARGETS[1]], sys.executable, '-c', MARK_STARTED),
            3, LOCK_ERROR)
        if (case / 'reader-ran').exists():
            raise RuntimeError('directory contention launched a second reader')
        run(case, writer, 1, LOCK_ERROR)
        require_old(case)
        reader.stdin.write(b'x')
        reader.stdin.flush()
        if reader.wait(timeout=TIMEOUT):
            raise RuntimeError('reader failed while releasing the lock')
        require_snapshot((case / 'reader.stdout').read_bytes(), 2)
    run(case, writer, 0)
    require_published(case)
    print('PASS writer exclusion and publication after the reader exits')


def check_wrapper_kill(encoder, root):
    case = setup(root, 'wrapper-kill')
    writer = writer_command(encoder, case)
    with holding_reader(encoder, case) as (reader, child_pid):
        if os.name == 'nt':
            import ctypes
            from ctypes import wintypes

            kernel = ctypes.WinDLL('kernel32', use_last_error=True)
            kernel.OpenProcess.argtypes = (wintypes.DWORD, wintypes.BOOL, wintypes.DWORD)
            kernel.OpenProcess.restype = wintypes.HANDLE
            kernel.WaitForSingleObject.argtypes = (wintypes.HANDLE, wintypes.DWORD)
            kernel.WaitForSingleObject.restype = wintypes.DWORD
            kernel.CloseHandle.argtypes = (wintypes.HANDLE,)
            child = kernel.OpenProcess(0x00100000, False, child_pid)  # SYNCHRONIZE
            if not child:
                raise ctypes.WinError(ctypes.get_last_error())
            try:
                reader.kill()
                reader.wait(timeout=TIMEOUT)
                if kernel.WaitForSingleObject(child, TIMEOUT * 1000) != 0:
                    raise RuntimeError('Windows reader survived wrapper termination')
            finally:
                kernel.CloseHandle(child)
            require_snapshot((case / 'reader.stdout').read_bytes(), 1)
        else:
            reader.kill()
            reader.wait(timeout=TIMEOUT)
            run(case, writer, 1, LOCK_ERROR)
            require_old(case)
            reader.stdin.write(b'x')
            reader.stdin.flush()
            # The reader is orphaned, so wait for the inherited locks rather than waitpid().
            deadline = time.monotonic() + TIMEOUT
            while True:
                probe = subprocess.run(command(encoder, TARGETS[:2], sys.executable, '-c', ''),
                                       cwd=case, capture_output=True, timeout=TIMEOUT)
                if probe.returncode == 0:
                    break
                if probe.returncode != 3 or LOCK_ERROR not in probe.stderr or time.monotonic() >= deadline:
                    raise RuntimeError(f'orphaned reader locks were not released: {probe.stderr!r}')
                time.sleep(0.025)
            require_snapshot((case / 'reader.stdout').read_bytes(), 2)
    run(case, writer, 0)
    require_published(case)
    print('PASS lock lifetime when the wrapper is killed')


def check_recovery(encoder, harness, root):
    case = setup(root, 'recover')
    run(case, [harness, 'crash-after-first'], 90, b'after publishing a.hevc')
    if (case / TARGETS[0]).read_bytes() != b'replacement first/a.hevc\n':
        raise RuntimeError('fault harness did not leave partially published output')
    if any((case / path).read_bytes() != OLD[path] for path in TARGETS[1:]):
        raise RuntimeError('fault harness published more than the first output')
    read = ('import json, sys; from pathlib import Path; '
            'print(json.dumps({p: Path(p).read_bytes().hex() for p in sys.argv[1:]}))')
    # Naming only the remote directory must discover and recover the other participants.
    result = run(case, command(encoder, [TARGETS[1]], sys.executable, '-c', read, *TARGETS), 0)
    require_snapshot(result.stdout, 1)
    if list(case.rglob('.x265-abr-*')):
        raise RuntimeError('reader left recovered transaction artifacts behind')
    print('PASS reader starts only after interrupted publication is recovered')


def main():
    parser = argparse.ArgumentParser(description='Verify transactional output reader locks')
    parser.add_argument('--encoder', type=Path, required=True)
    parser.add_argument('--harness', type=Path)
    parser.add_argument('--output-dir', type=Path, required=True)
    args = parser.parse_args()
    encoder = args.encoder.resolve(strict=True)
    args.output_dir.mkdir(parents=True, exist_ok=True)
    root = Path(tempfile.mkdtemp(prefix='run-', dir=args.output_dir.resolve()))
    print(f'Output reader regression logs: {root}', flush=True)
    check_launch(encoder, root)
    check_contention(encoder, root)
    check_wrapper_kill(encoder, root)
    if args.harness:
        check_recovery(encoder, args.harness.resolve(strict=True), root)
    else:
        print('SKIP crash recovery: OutputStagingTest harness not supplied')


if __name__ == '__main__':
    main()
