import os
from pathlib import Path
import subprocess
import tempfile
import unittest

from check_ci_guards_helpers import bash_path


SMOKE_SCRIPT = Path(__file__).with_name('profiling_smoke_package_verify.sh').resolve()
MOCK_COMMANDS = r'''
ffmpeg() {
  printf 'FRAME\n%.0s' {1..12} > "${@: -1}"
}
strip() {
  [[ $1 == -s ]]
}
source "$1" "$2"
'''
X265 = '''#!/bin/bash
printf 'encoded video\\n' > "${@: -1}"
if [[ -n ${LLVM_PROFILE_FILE:-} ]]; then
  printf 'raw profile\\n' > "$LLVM_PROFILE_FILE"
fi
'''
LLVM_PROFDATA = '''#!/bin/bash
printf '%s %s\\n' "${0%/*}" "$1" >> calls
case "$1" in
  merge) printf 'merged profile\\n' > "$3" ;;
  show) test -s "$2" ;;
  *) exit 1 ;;
esac
'''


class ProfilingToolSelectionTests(unittest.TestCase):
    def run_smoke(self, target_cpu, profile_class, packaged_tool, stage_exe=True):
        bash = bash_path(None)
        env = os.environ.copy()
        if os.name == 'nt':
            env['PATH'] = str(Path(bash).resolve().parent) + os.pathsep + env['PATH']
        env.pop('LLVM_PROFILE_FILE', None)
        env.update(TARGET_CPU=target_cpu, PROFILING_CPU_UNSUPPORTED='0', GITHUB_OUTPUT='step-output')

        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            if stage_exe:
                (root / 'dist').mkdir()
            build_dir = '8b' if profile_class == '8b-lib' else '10b'
            exe = root / 'build' / build_dir / 'x265-profiling.exe'
            exe.parent.mkdir(parents=True)
            exe.write_text(X265, newline='\n')
            exe.chmod(0o755)

            tool = root / 'toolchain' / 'llvm-profdata.exe'
            env['PROFILING_LLVM_PROFDATA'] = tool.as_posix()
            if packaged_tool:
                tool = root / 'profdata-dist' / tool.name
            tool.parent.mkdir()
            tool.write_text(LLVM_PROFDATA, newline='\n')
            tool.chmod(0o755)

            result = subprocess.run(
                [bash, '-c', MOCK_COMMANDS, 'test-profiling-smoke', SMOKE_SCRIPT.as_posix(), profile_class],
                cwd=root, env=env, capture_output=True, text=True, encoding='utf-8', timeout=30,
            )
            calls_file = root / 'calls'
            output_file = root / 'step-output'
            calls = calls_file.read_text().splitlines() if calls_file.exists() else []
            output = output_file.read_text(encoding='utf-8') if output_file.exists() else ''
            return result, calls, output

    def test_baseline_roundtrip_uses_packaged_profdata(self):
        result, calls, output = self.run_smoke('x86-64', '8b-lib', packaged_tool=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(calls, ['./profdata-dist merge', './profdata-dist show'])
        self.assertIn('row=| 8b-lib | 12 | 不适用 | 不适用 |', output)

    def test_nonbaseline_all_uses_validated_tool_and_checks_linked_depths(self):
        result, calls, output = self.run_smoke('haswell', 'all', packaged_tool=False)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual([Path(call).name for call in calls], ['toolchain merge', 'toolchain show'])
        self.assertIn('row=| all | 已跳过 | 通过 | 通过 |', output)

    def test_failed_staging_writes_no_success_row(self):
        result, calls, output = self.run_smoke('haswell', 'all', packaged_tool=False, stage_exe=False)
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual([Path(call).name for call in calls], ['toolchain merge', 'toolchain show'])
        self.assertIn('dist/x265-profiling-win64-haswell-all.exe', result.stderr)
        self.assertEqual(output, '')


if __name__ == '__main__':
    unittest.main()
