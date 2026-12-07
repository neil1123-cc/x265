#!/usr/bin/env python3
"""Exercise the daily scan's real shell scheduling with bounded fake builds."""
import os
from pathlib import Path
import subprocess
import tempfile

from check_ci_guards_helpers import bash_path, load_yaml


ROOT = Path(__file__).resolve().parents[2]
STUBS = r'''
source "$X265_SCAN_HELPER"
nproc() { echo 4; }
configure_cxx20_scan() {
  local depth=8
  [[ "$2" != *12bit ]] || depth=12
  touch "started-$depth"
  for ((attempt=0; attempt<200; attempt++)); do
    if [[ -f started-8 && -f started-12 ]]; then break; fi
    sleep 0.01
  done
  [[ -f started-8 && -f started-12 ]]
  [[ "$FAIL_AT" != "configure-$depth" ]] || return 17
  touch "configured-$depth"
}
check_cxx20_commands_clang() {
  local depth=8
  [[ "$1" != *12bit ]] || depth=12
  test -f "configured-$depth"
  [[ "$FAIL_AT" != "check-$depth" ]] || return 19
  touch "checked-$depth"
}
ninja() {
  local depth=8
  [[ "$2" != *12bit ]] || depth=12
  test "$1 $3 $4 $5" = '-C cli -j 2'
  test -f "checked-$depth"
  [[ "$FAIL_AT" != "build-$depth" ]] || return 23
  touch "built-$depth"
}
'''


def main():
    workflow = load_yaml(ROOT, Path('.github/workflows/build.yml'))
    step = next(step for step in workflow['jobs']['cxx20-warning-scan']['steps']
                if step.get('name') == 'Run C++20 CLI and dependency warning scans')
    script = step['run'].split("python - <<'PY'", 1)[0]
    script = script.replace('source x265/.github/scripts/cxx20_scan_helpers.sh', STUBS)
    script += '\ntouch smokes-ready\n'
    env = dict(os.environ, CI_FULL_EVENT='false',
               X265_SCAN_HELPER=(ROOT / '.github/scripts/cxx20_scan_helpers.sh').as_posix())
    failures = [''] + [f'{stage}-{depth}' for depth in (8, 12)
                     for stage in ('configure', 'check', 'build')]
    for failure in failures:
        with tempfile.TemporaryDirectory(prefix='cxx20-parallel-') as directory:
            result = subprocess.run([bash_path(None), '-c', script], cwd=directory,
                                    env=dict(env, FAIL_AT=failure), text=True,
                                    capture_output=True, timeout=15)
            assert (result.returncode == 0) == (not failure), result.stdout + result.stderr
            files = {path.name for path in Path(directory).iterdir()}
            assert {'started-8', 'started-12'} <= files, files
            assert ('smokes-ready' in files) == (not failure), files
            for depth in (8, 12):
                assert (f'built-{depth}' in files) == (not failure.endswith(f'-{depth}')), files
                if failure == f'configure-{depth}':
                    assert f'checked-{depth}' not in files, files
    print('Daily scan parallelism and failure propagation passed (7 scenarios)')


if __name__ == '__main__':
    main()
