#!/usr/bin/env python3
import argparse
from pathlib import Path
import subprocess
import sys


def main():
    parser = argparse.ArgumentParser(description='Check that a short encode drains the default lookahead.')
    parser.add_argument('--encoder', type=Path, required=True)
    parser.add_argument('--input', type=Path, required=True)
    parser.add_argument('--iterations', type=int, default=16)
    parser.add_argument('--timeout', type=int, default=30, help='Per-command timeout in seconds')
    args = parser.parse_args()
    if min(args.iterations, args.timeout) < 1:
        parser.error('--iterations and --timeout must be positive')

    frames = 12
    output = Path('smoke_raw.hevc')
    log_path = Path('smoke_lookahead_flush.log')
    encode = [args.encoder.resolve(), '--input', args.input, '--input-res', '160x90', '--fps', '24',
              '--frames', str(frames), '--no-info', '--output', output]
    decode = ['ffmpeg', '-nostdin', '-v', 'error', '-xerror', '-i', output, '-f', 'null', '-']
    probe = ['ffprobe', '-v', 'error', '-count_frames', '-select_streams', 'v:0',
             '-show_entries', 'stream=nb_read_frames', '-of', 'csv=p=0', output]

    # A 12-frame clip fits inside the default 20-frame lookahead and exercises EOF flush.
    for attempt in range(1, args.iterations + 1):
        output.unlink(missing_ok=True)
        with log_path.open('wb') as log:
            options = dict(check=True, timeout=args.timeout, stderr=log)
            try:
                subprocess.run(encode, stdout=log, **options)
                subprocess.run(decode, stdout=log, **options)
                result = subprocess.run(probe, stdout=subprocess.PIPE, **options)
            except (subprocess.TimeoutExpired, subprocess.CalledProcessError, OSError) as error:
                log.flush()
                print(log_path.read_text(encoding='utf-8', errors='replace')[-8000:], file=sys.stderr)
                detail = (f'{Path(error.cmd[0]).name} timed out after {args.timeout}s'
                          if isinstance(error, subprocess.TimeoutExpired) else str(error))
                raise SystemExit(f'Lookahead flush attempt {attempt}: {detail}. '
                                 f'See {log_path.resolve()}.') from None
            if result.stdout.strip() != str(frames).encode('ascii'):
                raise SystemExit(f'Lookahead flush attempt {attempt}: expected {frames} decoded frames, '
                                 f'got {result.stdout.strip()!r}. See {log_path.resolve()}.')

    print(f'Lookahead flush passed {args.iterations} times with {frames} decoded frames each.')


if __name__ == '__main__':
    main()
