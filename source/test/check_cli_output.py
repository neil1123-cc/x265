#!/usr/bin/env python3
"""Check output preservation and streaming compatibility."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile
import threading


def check_windows_pipe(run, case, frame):
    import ctypes
    from ctypes import wintypes
    kernel = ctypes.WinDLL('kernel32', use_last_error=True)
    kernel.CreateNamedPipeW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD,
                                       wintypes.DWORD, wintypes.DWORD, wintypes.DWORD,
                                       wintypes.DWORD, ctypes.c_void_p]
    kernel.CreateNamedPipeW.restype = wintypes.HANDLE
    kernel.ConnectNamedPipe.argtypes = [wintypes.HANDLE, ctypes.c_void_p]
    kernel.WriteFile.argtypes = [wintypes.HANDLE, ctypes.c_void_p, wintypes.DWORD,
                                ctypes.POINTER(wintypes.DWORD), ctypes.c_void_p]
    kernel.FlushFileBuffers.argtypes = [wintypes.HANDLE]
    kernel.CloseHandle.argtypes = [wintypes.HANDLE]
    name = rf'\\.\pipe\x265-output-regression-{os.getpid()}'
    handle = kernel.CreateNamedPipeW(name, 2, 0, 1, len(frame) * 3, 0, 0, None)
    assert handle != wintypes.HANDLE(-1).value, ctypes.WinError(ctypes.get_last_error())
    errors = []

    def write():
        try:
            if not kernel.ConnectNamedPipe(handle, None) and ctypes.get_last_error() != 535:
                raise ctypes.WinError(ctypes.get_last_error())
            data = frame * 3
            written = wintypes.DWORD()
            if not kernel.WriteFile(handle, data, len(data), ctypes.byref(written), None):
                raise ctypes.WinError(ctypes.get_last_error())
            assert written.value == len(data)
            if not kernel.FlushFileBuffers(handle):
                raise ctypes.WinError(ctypes.get_last_error())
        except Exception as error:
            errors.append(error)

    writer = threading.Thread(target=write, daemon=True)
    writer.start()
    try:
        run(case, ['--input', name, '-o', 'named-pipe.hevc'], 0, 'named-pipe')
        writer.join(5)
        assert not writer.is_alive() and not errors, errors
    finally:
        kernel.CloseHandle(handle)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--encoder', type=Path, required=True)
    parser.add_argument('--output-dir', type=Path, required=True)
    args = parser.parse_args()
    encoder = args.encoder.resolve(strict=True)
    args.output_dir.mkdir(parents=True, exist_ok=True)
    root = Path(tempfile.mkdtemp(prefix='run-', dir=args.output_dir.resolve()))
    print(f'Single-pass output regression logs: {root}', flush=True)
    frame = bytes([64]) * (64 * 64) + bytes([128]) * (64 * 64 // 2)
    base = ['--input', 'input.yuv', '--input-res', '64x64', '--input-depth', '8',
            '--fps', '24', '--preset', 'ultrafast', '--pools', 'none',
            '--frame-threads', '1', '--no-progress']
    previous = {'result.hevc': b'previous bitstream\n', 'recon.yuv': b'previous recon\n'}

    def run(case, flags, expected, label='encode', *, options=(*base, '--frames', '3')):
        result = subprocess.run([str(encoder), *options, *flags], cwd=case,
                                capture_output=True, timeout=30)
        (case / f'{label}.log').write_bytes(result.stderr)
        assert result.returncode == expected, (case, expected, result.returncode, result.stderr)
        leftovers = [p for p in case.rglob('.x265-*') if p.name != '.x265-abr.lock']
        assert not leftovers, (case, leftovers)
        return result.stdout

    outputs = ['-o', 'result.hevc', '--recon', 'recon.yuv']
    for mode, extra, status in (
            ('invalid-option', ['--crf', 'not-a-number'], 1),
            ('encoder-open-fails', ['--nalu-file', 'missing.nalu'], 2),
            ('truncated-input', [], 4),
            ('success', [], 0)):
        case = root / mode
        case.mkdir()
        (case / 'input.yuv').write_bytes(frame + b'partial' if mode == 'truncated-input' else frame * 3)
        for name, data in previous.items():
            (case / name).write_bytes(data)
        run(case, outputs + extra, status)
        for name, data in previous.items():
            assert ((case / name).read_bytes() == data) == (status != 0), (mode, name)
        print(f'PASS {mode}', flush=True)

    y4m_prefix = b'YUV4MPEG2 W64 H64 F24:1 Ip A0:0 C420\n'
    y4m_frame = b'FRAME\n' + frame
    for mode, source, broken, diagnostic in (
            ('yuv-tail', 'input.yuv', frame * 6 + frame[:-1], b'frame payload truncated'),
            ('y4m-tail', 'input.y4m', y4m_prefix + y4m_frame * 6 + y4m_frame[:-1], b'frame payload truncated'),
            ('y4m-frame-tag', 'input.y4m', y4m_prefix + y4m_frame * 6 + b'FRA', b'frame header truncated')):
        for abr in (False, True):
            case = root / (mode + ('-abr' if abr else ''))
            case.mkdir()
            (case / source).write_bytes(broken)
            saved = dict(previous)
            if abr:
                saved['other.hevc'] = b'previous second bitrate\n'
                (case / 'other.yuv').write_bytes(frame * 6)
            for name, data in saved.items():
                (case / name).write_bytes(data)
            for limit, status in ((0, 4), (6, 0)):
                limit_args = ['--frames', str(limit)] if limit else []
                flags = ['--input', source, *limit_args, *outputs]
                options = base
                if abr:
                    first = ' '.join([*base, *flags, '--bitrate', '200'])
                    second = ' '.join([*base, '--input', 'other.yuv', *limit_args,
                                       '-o', 'other.hevc', '--bitrate', '150'])
                    (case / 'ladder.txt').write_text(
                        f'[base:0:nil] {first}\n[other:0:nil] {second}\n', encoding='utf-8')
                    flags = ['--abr-ladder', 'ladder.txt']
                    options = ()
                label = f'frames-{limit}'
                run(case, flags, status, label, options=options)
                report = (case / f'{label}.log').read_bytes()
                assert (diagnostic in report) == (status != 0), (case, report)
                for name, data in saved.items():
                    assert ((case / name).read_bytes() == data) == (status != 0), (case, name)
            print(f'PASS {case.name} EOF protection and explicit frame limit', flush=True)

    version = subprocess.run([str(encoder), '--version'], cwd=root, capture_output=True,
                             timeout=10, check=True)
    build_depth = re.search(rb'build info [^\r\n]*?\b(8|10|12)bit\b', version.stderr + version.stdout)
    assert build_depth, (version.stdout, version.stderr)
    depth = int(build_depth[1])
    # The ABR scaler supports 8- and 10-bit pictures.
    scale_sizes = ((64, 128), (128, 64)) if depth in (8, 10) else ()
    pixel_bytes = 1 if depth == 8 else 2
    for width, scaled_width in scale_sizes:
        case = root / f'abr-scale-{width}-to-{scaled_width}'
        case.mkdir()
        luma_samples = width * width
        luma = (64 << (depth - 8)).to_bytes(pixel_bytes, 'little')
        chroma = (128 << (depth - 8)).to_bytes(pixel_bytes, 'little')
        scale_frame = luma * luma_samples + chroma * (luma_samples // 2)
        (case / 'input.yuv').write_bytes(scale_frame * 20)
        options = ' '.join([*base, '--input-depth', str(depth), '--ctu', '16', '--mcstf', '--mcstf-ref-range', '4',
                            '--no-selective-mcstf'])
        for limit in (0, 11):
            scaled_limit = f'--frames {limit} ' if limit else ''
            (case / 'ladder.txt').write_text(
                f'[base:0:nil] {options} --input-res {width}x{width} --bitrate 250 -o base.hevc\n'
                f'[scaled:0:nil] {options} --input-res {scaled_width}x{scaled_width} {scaled_limit}'
                '--bitrate 200 -o scaled.hevc\n', encoding='utf-8')
            label = f'frames-{limit}'
            run(case, ['--abr-ladder', 'ladder.txt'], 0, label, options=())
            report = (case / f'{label}.log').read_bytes()
            encoded = sorted(map(int, re.findall(rb'encoded (\d+) frames', report)))
            assert encoded == [limit or 20, 20], (case, encoded)
            assert all((case / output).stat().st_size > 0 for output in ('base.hevc', 'scaled.hevc'))
        print(f'PASS {case.name} MCSTF frame counts', flush=True)

    case = root / 'input-alias'
    case.mkdir()
    (case / 'input.yuv').write_bytes(frame * 3)
    run(case, ['-o', 'input.yuv'], 3)
    assert (case / 'input.yuv').read_bytes() == frame * 3
    print('PASS input/output alias rejection', flush=True)

    case = root / 'streams'
    case.mkdir()
    (case / 'input.yuv').write_bytes(frame * 3)
    run(case, ['-o', 'regular.hevc'], 0, 'regular')
    expected = (case / 'regular.hevc').read_bytes()
    assert run(case, ['-o', '-'], 0, 'stdout') == expected
    run(case, ['-o', os.devnull], 0, 'null')
    if os.name == 'nt':
        assert not (case / 'NUL').is_file()
        check_windows_pipe(run, case, frame)
        assert (case / 'named-pipe.hevc').read_bytes() == expected
    else:
        fifo = case / 'stream.hevc'
        os.mkfifo(fifo)
        # A nonblocking reader keeps open() from waiting while communicate drains stdout.
        reader = os.open(fifo, os.O_RDONLY | os.O_NONBLOCK)
        try:
            run(case, ['-o', fifo.name], 0, 'fifo')
            assert os.read(reader, 65536) == expected
        finally:
            os.close(reader)
        if Path('/dev/full').exists():
            (case / 'recon.yuv').write_bytes(previous['recon.yuv'])
            run(case, ['-o', '/dev/full', '--recon', 'recon.yuv'], 3, 'write-fails')
            assert (case / 'recon.yuv').read_bytes() == previous['recon.yuv']
    print('PASS file, stdout and native stream outputs', flush=True)

    case = root / 'gop'
    case.mkdir()
    (case / 'input.yuv').write_bytes(frame * 3)
    run(case, ['-o', 'result.gop'], 0, 'initial')
    old_gop = {p.name: p.read_bytes() for p in case.iterdir() if p.name.startswith('result')}
    assert len(old_gop) >= 3, old_gop.keys()
    (case / 'input.yuv').write_bytes(frame + b'partial')
    run(case, ['-o', 'result.gop'], 4, 'failed')
    assert {p.name: p.read_bytes() for p in case.iterdir() if p.name.startswith('result')} == old_gop
    print('PASS GOP companion preservation', flush=True)


if __name__ == '__main__':
    main()
