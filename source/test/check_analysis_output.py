#!/usr/bin/env python3
import argparse
import ctypes
from ctypes import wintypes
from pathlib import Path
import subprocess
import tempfile


def check_clean(case):
    if list(case.glob('*.temp')) or list(case.glob('.x265-abr-*')) or list(case.glob('.x265-stats-*')):
        raise RuntimeError(f'{case} retained temporary outputs')


def main():
    parser = argparse.ArgumentParser(description='Verify CLI handling of a blocked analysis replacement on Windows')
    parser.add_argument('--encoder', type=Path, required=True)
    parser.add_argument('--output-dir', type=Path, required=True)
    args = parser.parse_args()
    encoder = args.encoder.resolve(strict=True)
    args.output_dir.mkdir(parents=True, exist_ok=True)
    root = Path(tempfile.mkdtemp(prefix='analysis-', dir=args.output_dir.resolve()))
    print(f'Analysis publication regression logs: {root}')

    kernel32 = ctypes.WinDLL('kernel32', use_last_error=True)
    create_file = kernel32.CreateFileW
    create_file.argtypes = (wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID,
                            wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE)
    create_file.restype = wintypes.HANDLE
    close_handle = kernel32.CloseHandle
    close_handle.argtypes = (wintypes.HANDLE,)
    close_handle.restype = wintypes.BOOL

    frame = bytes([64]) * (64 * 64) + bytes([128]) * (64 * 64 // 2)
    options = ('--input input.yuv --input-res 64x64 --fps 24 --frames 3 --preset ultrafast '
               '--pools none --frame-threads 1 --no-progress')
    multipass = '--multi-pass-opt-analysis --pass 1 --bitrate 100'
    for mode in ('single', 'multi', 'abr'):
        case = root / mode
        case.mkdir()
        (case / 'input.yuv').write_bytes(frame * 3)
        outputs = ['a.hevc', 'a.analysis']
        if mode == 'single':
            flags = f'{options} -o a.hevc --analysis-save a.analysis'.split()
        elif mode == 'multi':
            flags = f'{options} -o a.hevc {multipass} --stats a.stats --analysis-reuse-file a.analysis'.split()
            outputs += ['a.stats']
        else:
            (case / 'ladder.txt').write_text(''.join(
                f'[{name}:0:nil] {options} -o {name}.hevc {multipass} '
                f'--stats {name}.stats --analysis-reuse-file {name}.analysis\n' for name in ('a', 'b')
            ), encoding='ascii')
            flags = ['--abr-ladder', 'ladder.txt']
            outputs += ['a.stats', 'b.hevc', 'b.analysis', 'b.stats']
        previous = {case / name: f'old {name}\n'.encode() for name in outputs}
        for path, data in previous.items():
            path.write_bytes(data)

        # Permit reading/writing but deny the delete access needed by replacement.
        handle = create_file(str(case / 'a.analysis'), 0x80000000, 3, None, 3, 0x80, None)
        if handle in (None, ctypes.c_void_p(-1).value):
            raise ctypes.WinError(ctypes.get_last_error())
        try:
            failed = subprocess.run([encoder, *flags], cwd=case, capture_output=True, timeout=30)
        finally:
            if not close_handle(handle):
                raise ctypes.WinError(ctypes.get_last_error())
        (case / 'locked.log').write_bytes(failed.stdout + failed.stderr)
        if failed.returncode != 3 or b'failed to replace analysis stats file "a.analysis"' not in failed.stderr:
            raise RuntimeError(f'{mode} returned {failed.returncode} after replacement failure. See {case / "locked.log"}')
        if any(path.read_bytes() != data for path, data in previous.items()):
            raise RuntimeError(f'{mode} replaced an existing output after analysis replacement failed')
        check_clean(case)

        success = subprocess.run([encoder, *flags], cwd=case, capture_output=True, timeout=30)
        (case / 'success.log').write_bytes(success.stdout + success.stderr)
        if success.returncode or any(path.read_bytes() == data for path, data in previous.items()):
            raise RuntimeError(f'{mode} did not publish every output after unlocking analysis. See {case / "success.log"}')
        check_clean(case)
        print(f'{mode} analysis failure and success validated')


if __name__ == '__main__':
    main()
