#!/usr/bin/env python3
import argparse
from collections import Counter
from pathlib import Path
import re
import subprocess


WIDTH, HEIGHT = 64, 36
FRAME_BYTES = WIDTH * HEIGHT * 3
BASE_FRAMES = 4
LONG_FRAMES = 264


def check_ladder(encoder, output, name, frames, source, expected_exit, expected_log,
                 preset='medium', pool_options='--pools none', frame_options='', labels=None,
                 child_source=None, child_options='', gop=False, recon=True):
    case = output / name
    case.mkdir(parents=True, exist_ok=True)
    config = case / 'ladder.txt'
    malformed_input = source.endswith('.y4m')
    raw_height = HEIGHT * 2 if malformed_input else HEIGHT
    raw_options = f'--input-res {WIDTH}x{raw_height} --input-depth 10'
    child_source = child_source or ('tall.yuv' if malformed_input else source)
    common = f'--preset {preset} {pool_options} {frame_options} --frame-threads 1 --ctu 16 --fps 24 --no-progress'
    entries = []
    artifacts = {}
    for index, frame_count in enumerate(frames):
        source_name = child_source if index else source
        input_path = Path('..') / source_name
        input_options = '--y4m' if input_path.suffix == '.y4m' else raw_options
        label = labels[index] if labels else ('base:0:nil' if index == 0 else f'child{index}:10:base')
        bitstream = f'pass{index}.gop' if gop and index == 0 else f'pass{index}.hevc'
        recon_file = f'pass{index}.yuv'
        options = f' --recon {recon_file}' if recon else ''
        if index:
            options += f' {child_options}'
        entries.append(f'[{label}] {common} {input_options} --input {input_path.as_posix()} '
                       f'--bitrate {400 + 100 * index} --frames {frame_count} -o {bitstream}{options}')
        artifacts[bitstream] = None
        if recon:
            artifacts[recon_file] = None
    gop_files = ('pass0.options', 'pass0.headers', 'pass0-000000.hevc-gop-data')
    if gop:
        artifacts.update(dict.fromkeys(gop_files))
    config.write_text('\n'.join(entries) + '\n', encoding='ascii')

    for filename in artifacts:
        artifacts[filename] = f'existing ABR output {filename}\n'.encode('ascii')
        (case / filename).write_bytes(artifacts[filename])

    log = case / 'encoder.log'
    with log.open('wb') as stream:
        try:
            result = subprocess.run(
                [str(encoder), '--abr-ladder', config.name], cwd=case,
                stdin=subprocess.DEVNULL, stdout=stream, stderr=subprocess.STDOUT,
                timeout=20, check=False,
            )
        except subprocess.TimeoutExpired as exc:
            raise RuntimeError(f'{name} timed out after {exc.timeout}s. See {log}') from exc

    content = log.read_text(encoding='utf-8', errors='replace')
    if result.returncode != expected_exit:
        raise RuntimeError(f'{name} returned {result.returncode}, expected {expected_exit}. See {log}')
    if list(case.glob('.x265-abr-*')):
        raise RuntimeError(f'{name} left ABR staging files in {case}. See {log}')
    if expected_exit:
        if expected_log not in content:
            raise RuntimeError(f'{name} did not report {expected_log!r}. See {log}')
        for filename, existing in artifacts.items():
            path = case / filename
            if not path.is_file() or path.read_bytes() != existing:
                raise RuntimeError(f'{name} changed existing output {path}. See {log}')
        print(f'{name}: exit {result.returncode}, {expected_log}')
    else:
        actual_frames = Counter(map(int, re.findall(r'^encoded (\d+) frames?\b', content, re.MULTILINE)))
        if actual_frames != Counter(frames):
            raise RuntimeError(f'{name} reported frame totals {dict(actual_frames)}, expected '
                               f'{dict(Counter(frames))}. See {log}')
        for filename, existing in artifacts.items():
            path = case / filename
            if not path.is_file() or path.read_bytes() in (b'', existing):
                raise RuntimeError(f'{name} did not replace {path} with an output. See {log}')
        if gop:
            manifest = (case / 'pass0.gop').read_text(encoding='ascii').splitlines()
            for entry in (f'#options {gop_files[0]}', f'#headers {gop_files[1]}', gop_files[2]):
                if entry not in manifest:
                    raise RuntimeError(f'{name} has no manifest entry {entry!r}. See {log}')
        print(f'{name}: encoded {frames} frames')


def main():
    parser = argparse.ArgumentParser(description='Check ABR ladder references and analysis queue shutdown')
    parser.add_argument('--encoder', type=Path, required=True)
    parser.add_argument('--input', type=Path, required=True, help='64x36 10-bit i420 raw video, four frames')
    parser.add_argument('--output-dir', type=Path, required=True)
    args = parser.parse_args()
    encoder = args.encoder.resolve(strict=True)
    output = args.output_dir.resolve()
    output.mkdir(parents=True, exist_ok=True)
    data = args.input.read_bytes()
    if len(data) != BASE_FRAMES * FRAME_BYTES:
        parser.error(f'expected {BASE_FRAMES} frames of {FRAME_BYTES} bytes in --input')
    (output / 'input.yuv').write_bytes(data)
    (output / 'long.yuv').write_bytes(data * (LONG_FRAMES // BASE_FRAMES))
    tall = data * 2
    (output / 'tall.yuv').write_bytes(tall)
    malformed = f'YUV4MPEG2 W{WIDTH} H{HEIGHT * 2} F24:1 Ip A0:0 C420p10\n'.encode('ascii')
    tall_frame_bytes = FRAME_BYTES * 2
    for index in range(BASE_FRAMES):
        malformed += b'WRONG\n' if index == 1 else b'FRAME\n'
        malformed += tall[index * tall_frame_bytes:(index + 1) * tall_frame_bytes]
    (output / 'bad-input.y4m').write_bytes(malformed)
    (output / 'bad-scenecut.txt').write_text('missing options\n', encoding='ascii')

    missing_anchor = 'Analysis reuse requires a non-B frame after the final B-frames'
    cases = (
        ('reuse', (4, 4), 'input.yuv', 0, None),
        ('reuse-wrap', (LONG_FRAMES, LONG_FRAMES), 'long.yuv', 0, None, 'ultrafast'),
        ('reuse-complete-b-group', (8, 5), 'long.yuv', 0, None, 'ultrafast'),
        ('short-producer', (2, 4), 'input.yuv', 4, 'Analysis producer finished before frame 2'),
        ('short-consumers', (LONG_FRAMES, 4, LONG_FRAMES), 'long.yuv', 4,
         'Analysis consumer finished with no reusable queue slot', 'medium', '--pools none', '--bframes 0'),
        ('input-error', (4, 4), 'bad-input.y4m', 4, 'Reader input failed for view 0'),
        ('missing-anchor', (8, 4), 'long.yuv', 4, missing_anchor, 'ultrafast'),
        ('missing-anchor-pooled', (8, 4), 'long.yuv', 4, missing_anchor, 'ultrafast',
         '--pools 2 --lookahead-threads 1'),
    )
    for case in cases:
        check_ladder(encoder, output, *case)

    independent = ('base:0:nil', 'peer:0:nil')
    check_ladder(encoder, output, 'late-invalid-argument', (4, 4), 'input.yuv', 1,
                 'invalid argument: bitrate = invalid', labels=independent,
                 child_options='--log-file pass0.hevc --bitrate invalid')
    check_ladder(encoder, output, 'late-missing-input', (4, 4), 'input.yuv', 1,
                 'unable to open input file', labels=independent, child_source='missing.yuv',
                 child_options='--log-file pass0.hevc')
    check_ladder(encoder, output, 'late-empty-recon', (4, 4), 'input.yuv', 1,
                 'ABR recon filename must not be empty', labels=independent, child_options='--recon=')
    check_ladder(encoder, output, 'late-invalid-scenecut-config', (4, 4), 'input.yuv', 1,
                 'Missing scenecut-aware QP config arguments at line 1', labels=independent,
                 child_options='--pass 2 --scenecut-qp-config ../bad-scenecut.txt')
    check_ladder(encoder, output, 'replace-gop-outputs', (4, 4), 'input.yuv', 0, None,
                 labels=independent, gop=True)
    check_ladder(encoder, output, 'preserve-gop-on-late-read-error', (4, 4), 'tall.yuv', 4,
                 'Reader input failed for view 0', labels=independent, child_source='bad-input.y4m', gop=True)
    conflicts = (
        ('log', '--log-file pass0.hevc', 'pass0.hevc', False),
        ('csv', '--csv pass0.yuv', 'pass0.yuv', False),
        ('progress', '--progress-file pass0.headers', 'pass0.headers', True),
        ('stats', '--pass 1 --stats pass0.options', 'pass0.options', True),
    )
    for kind, options, artifact, gop in conflicts:
        check_ladder(encoder, output, f'conflicting-{kind}-output', (4, 4), 'input.yuv', 3,
                     f"ABR auxiliary output '{artifact}' conflicts with a protected output",
                     labels=independent, gop=gop, child_options=options)
    check_ladder(encoder, output, 'duplicate-primary-output', (4, 4), 'input.yuv', 3,
                 "Duplicate ABR output path './pass0.hevc'", labels=independent,
                 child_options='--output ./pass0.hevc')

    check_ladder(encoder, output, 'reuse-level-one', (4, 4), 'input.yuv', 0, None,
                 labels=('base:0:nil', 'child:1:base'))
    check_ladder(encoder, output, 'reuse-chain', (4, 4, 4), 'input.yuv', 0, None,
                 labels=('base:0:nil', 'middle:10:base', 'top:10:middle'))
    check_ladder(encoder, output, 'independent-encodes', (4, 4), 'input.yuv', 0, None,
                 labels=('base:0:nil', 'peer:0:nil'))
    check_ladder(encoder, output, 'reuse-two-consumers', (4, 4, 4), 'input.yuv', 0, None)
    max_name = 'x' * 255
    check_ladder(encoder, output, 'reuse-max-length-name', (4, 4), 'input.yuv', 0, None,
                 labels=(f'{max_name}:0:nil', f'child:10:{max_name}'))
    reuse_level_error = 'requires reuse level 1..10 with a reference, or 0 with nil'
    long_name_error = 'ABR encode or reference name exceeds 255 bytes'
    too_many_encodes = 'ABR ladder supports at most 255 encodes'
    independent_entries = tuple(f'pass{i}:0:nil' for i in range(256))
    invalid_refs = (
        ('self-reference', ('base:10:base',), 'Reference encode (base) must precede base in ABR ladder'),
        ('self-reference-with-peer', ('base:10:base', 'peer:0:nil'),
         'Reference encode (base) must precede base in ABR ladder'),
        ('forward-reference', ('base:10:child', 'child:0:nil'),
         'Reference encode (child) must precede base in ABR ladder'),
        ('reference-cycle', ('base:10:child', 'child:10:base'),
         'Reference encode (child) must precede base in ABR ladder'),
        ('three-encode-cycle', ('base:10:top', 'middle:10:base', 'top:10:middle'),
         'Reference encode (top) must precede base in ABR ladder'),
        ('missing-reference', ('base:0:nil', 'child:10:missing'), 'Reference encode (missing) not found for child'),
        ('duplicate-name', ('base:0:nil', 'base:0:nil'), 'Duplicate ABR encode name (base)'),
        ('missing-reuse-level', ('base:0:nil', 'child:0:base'), reuse_level_error),
        ('reuse-without-reference', ('base:1:nil',), reuse_level_error),
        ('reuse-level-too-high', ('base:0:nil', 'child:11:base'), reuse_level_error),
        ('malformed-header', ('base:0:nil', 'broken'), 'Incorrect number of arguments in ABR CLI header at line 2'),
        ('long-encode-name', ('base:0:nil', f'{max_name}a:0:nil'), long_name_error),
        ('long-reference-name', (f'{max_name}:0:nil', f'child:10:{max_name}b'), long_name_error),
        ('encode-count-255', independent_entries[:254] + ('last:10:missing',),
         'Reference encode (missing) not found for last'),
        ('encode-count-256', independent_entries[:255] + ('last:10:missing',), too_many_encodes),
        ('encode-count-257', independent_entries + ('last:10:missing',), too_many_encodes),
    )
    for name, labels, expected_log in invalid_refs:
        check_ladder(encoder, output, name, (BASE_FRAMES,) * len(labels), 'input.yuv', 1,
                     expected_log, labels=labels, recon=len(labels) <= 3)


if __name__ == '__main__':
    main()
