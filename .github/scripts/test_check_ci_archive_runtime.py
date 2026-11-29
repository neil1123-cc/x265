import os
from pathlib import Path
import subprocess
import tempfile
import unittest

from check_ci_guards_helpers import bash_path


ARCHIVE_CHECK = Path(__file__).with_name('verify_ci_archive.sh').resolve()
MOCK_COMMANDS = r'''
7z() {
  if [[ $1 == t ]]; then
    printf 'archive-test\n' >> calls
    return
  fi
  [[ $1 == x ]] || return 1
  printf 'extract\n' >> calls
  local extract_dir=${2#-o} variant exe
  local variants=(all)
  if [[ $fixture_count == 4 ]]; then
    variants+=(8bit 10bit 12bit)
  fi
  for variant in "${variants[@]}"; do
    exe="$extract_dir/x265-win64-$fixture_cpu-$variant.exe"
    printf '#!/bin/bash\nprintf "run %%s %%s\\n" "${0##*/}" "$1" >> calls\n' > "$exe"
    chmod +x "$exe"
  done
}
objdump() {
  [[ $1 == -p ]] || return 1
  printf 'imports %s\n' "${2##*/}" >> calls
  printf '  DLL Name: %s\n' "$fixture_dll"
}

archive_checker=$1
shift
fixture_dll=$1
shift
fixture_cpu=$4
fixture_count=$5
source "$archive_checker" "$@"
'''


class VerifyCiArchiveRuntimeTests(unittest.TestCase):
    def check_release(self, cpu, count, dll_name):
        env = os.environ.copy()
        if os.name == 'nt':
            bash_dir = Path(bash_path(None)).resolve().parent
            env['PATH'] = str(bash_dir) + os.pathsep + env['PATH']
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / 'package.7z').write_bytes(b'mock package')
            result = subprocess.run(
                [bash_path(None), '-c', MOCK_COMMANDS, 'test-ci-archive', ARCHIVE_CHECK.as_posix(),
                 dll_name, 'x265-release', 'package.7z', 'extracted', cpu, str(count)],
                cwd=root, env=env, capture_output=True, text=True, timeout=30,
            )
            calls = (root / 'calls').read_text().splitlines() if (root / 'calls').exists() else []
        return result, calls

    def test_baseline_executes_each_member_in_full_archive(self):
        result, calls = self.check_release('x86-64', 4, 'mock-unavailable.dll')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(calls, ['archive-test', 'extract'] + [
            f'run x265-win64-x86-64-{variant}.exe --version'
            for variant in ('all', '8bit', '10bit', '12bit')
        ])

    def test_specialized_cpu_checks_imports_for_each_member(self):
        result, calls = self.check_release('znver4', 4, 'api-ms-win-crt-runtime-l1-1-0.dll')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(calls, ['archive-test', 'extract'] + [
            f'imports x265-win64-znver4-{variant}.exe'
            for variant in ('all', '8bit', '10bit', '12bit')
        ])

    def test_specialized_cpu_rejects_missing_system_dll(self):
        result, calls = self.check_release('znver4', 4, 'mock-unavailable.dll')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('Unresolved DLL import in extracted/x265-win64-znver4-all.exe: mock-unavailable.dll',
                      result.stderr)
        self.assertEqual(calls, ['archive-test', 'extract', 'imports x265-win64-znver4-all.exe'])


if __name__ == '__main__':
    unittest.main()
