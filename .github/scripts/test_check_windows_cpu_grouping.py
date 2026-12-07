#!/usr/bin/env python3
import os
import shlex
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from check_ci_guards_helpers import bash_path, load_yaml
from test_check_workflow_concurrency import EXPRESSION, evaluate


REPO = Path(__file__).resolve().parents[2]
ARTIFACT = 'all/x265.exe'
MOCK_PGO = r'''
llvm-profdata() { printf 'LLVM version 20.1.8\n'; }
mkdir -p 'clang64 bin'
cat > 'clang64 bin/llvm-profdata' <<'PROFDATA'
#!/bin/sh
printf 'LLVM version 23.1.6\n'
exit "${MOCK_LLVM_PROFDATA_STATUS:-0}"
PROFDATA
chmod +x 'clang64 bin/llvm-profdata'
export X265_LLVM_PROFDATA="$PWD/clang64 bin/llvm-profdata"
timeout() { shift; "$@"; }
git() {
  if [[ "$*" == *' fetch '* ]]; then
    local branch="${@: -2:1}"
    printf '%s\n' "$branch" >> ../branches
    if [[ "$branch" == profdata-znver4-all ]]; then
      echo "couldn't find remote ref $branch"
      return 1
    fi
    printf '%s\n' "$branch" > ../fetch-head
  else
    cat ../fetch-head
  fi
}
python() { return 0; }
'''
MOCK_COMPILERS = r'''
cmake() {
  local dir
  while (( $# )); do
    if [[ "$1" == -B ]]; then dir="$2"; shift; fi
    shift
  done
  printf 'CMAKE_CXX_COMPILER:FILEPATH=clang++\n' > "$dir/CMakeCache.txt"
}
ninja() {
  if [[ "$CPU" == "$FAIL_CPU" ]]; then
    echo "injected Ninja failure for $CPU"
    return 23
  fi
  printf '%s\n' "$CPU" > "$2/x265.exe"
}
'''


class WindowsCpuGroupingTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        workflow = load_yaml(REPO, Path('.github/workflows/build.yml'))
        cls.steps = workflow['jobs']['build']['steps']
        cls.primary = next(step for step in cls.steps if step.get('id') == 'primary-cpu')
        cls.secondary = next(step for step in cls.steps if step.get('id') == 'secondary-cpu')
        cls.verify = next(step for step in cls.steps if step.get('name') == 'Verify both grouped CPU builds')
        cls.action = load_yaml(REPO, Path('.github/actions/build-x265-windows/action.yml'))
        cls.bash = bash_path(None)

    def run_bash(self, workspace, command, fail_cpu='', event='workflow_dispatch', ref='refs/heads/master'):
        env = dict(os.environ, GITHUB_WORKSPACE='.', GITHUB_SHA='a' * 40, GITHUB_STEP_SUMMARY='summary.md',
                   CI_FULL_EVENT='false', FAIL_CPU=fail_cpu, GITHUB_EVENT_NAME=event, GITHUB_REF=ref)
        if os.name == 'nt':
            env['PATH'] = str(Path(self.bash).resolve().parent) + os.pathsep + env['PATH']
        return subprocess.run([self.bash, '-c', command], cwd=workspace, env=env,
                              capture_output=True, encoding='utf-8', timeout=30)

    def grouped_step_runs(self, step, mode='daily-grouped', cpu='haswell', deps='success', cancelled=False):
        return evaluate(EXPRESSION.fullmatch(step['if'])[1], {
            'needs.validate-deps-cache-suffix.outputs.build-mode': mode,
            'matrix.target_cpu': cpu, 'steps.shared-deps.outcome': deps, 'cancelled()': cancelled,
        })

    def cpu_inputs(self, step, full_event='false', cpu='haswell'):
        context = {'env.CI_FULL_EVENT': full_event, 'matrix.target_cpu': cpu}
        result = {}
        for name, value in step['with'].items():
            expression = EXPRESSION.fullmatch(value)
            result[name] = evaluate(expression[1], context) if expression else value
        return result

    def test_haswell_and_znver4_use_stable_paths_in_either_daily_mode(self):
        primary_znver4 = self.cpu_inputs(self.primary, cpu='znver4')
        secondary_znver4 = self.cpu_inputs(self.secondary)
        self.assertEqual(secondary_znver4, {**primary_znver4, 'isolate-compiler-cache': 'true'})
        for cpu, full_event, expected_root in (
            ('haswell', 'false', 'build/haswell'), ('znver4', 'false', 'build/znver4'),
            ('x86-64', 'false', 'build'), ('alderlake', 'false', 'build'),
            ('haswell', 'true', 'build'), ('znver4', 'true', 'build'),
        ):
            with self.subTest(cpu=cpu, full=full_event):
                inputs = self.cpu_inputs(self.primary, full_event, cpu)
                self.assertEqual(inputs['build-root'], expected_root)
                self.assertEqual(inputs['isolate-compiler-cache'], expected_root != 'build')
        self.assertFalse(self.grouped_step_runs(self.secondary, mode='daily'))
        self.assertFalse(self.grouped_step_runs(self.secondary, mode='full'))
        self.assertFalse(self.grouped_step_runs(self.secondary, cpu='alderlake'))
        for step in (self.secondary, self.verify):
            self.assertFalse(self.grouped_step_runs(step, deps='failure'))
            self.assertFalse(self.grouped_step_runs(step, deps='skipped'))
            self.assertFalse(self.grouped_step_runs(step, cancelled=True))

    def test_znver4_builds_when_haswell_compile_fails(self):
        with tempfile.TemporaryDirectory() as temporary:
            workspace = Path(temporary)
            for relative in (
                '.github/actions/setup-windows-deps/action.yml', '.github/scripts/fetch_windows_pgo.sh',
                '.github/scripts/build_x265_windows.sh',
            ):
                target = workspace / 'x265' / relative
                target.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(REPO / relative, target)
            scan = workspace / 'x265/.github/scripts/cxx20_scan_helpers.sh'
            scan.write_text('check_cxx20_commands_pgo_consume() { [[ "$2" == "-fprofile-instr-use=./$build_root/x265-all.profdata" ]]; }\n',
                            encoding='utf-8')

            action_steps = {step['name']: step for step in self.action['runs']['steps']}

            def build_cpu(step):
                inputs = self.cpu_inputs(step)
                with self.subTest(cpu=inputs['target-cpu']):
                    args = f'{shlex.quote(inputs["target-cpu"])} {shlex.quote(inputs["build-root"])}'
                    for name, mock in (('Fetch PGO Profdata', MOCK_PGO), ('Compile X265', MOCK_COMPILERS)):
                        run = action_steps[name]['run'].replace('bash ', 'source ', 1)
                        command = f'read -r TARGET_CPU BUILD_ROOT <<< {shlex.quote(args)}\n{mock}\n{run}'
                        result = self.run_bash(workspace, command, fail_cpu='haswell')
                        if name == 'Fetch PGO Profdata':
                            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                            self.assertIn('Resolved local llvm-profdata toolchain: llvm-23.1', result.stdout)
                    return result

            failed = build_cpu(self.primary)
            self.assertEqual(failed.returncode, 23, failed.stdout + failed.stderr)
            self.assertNotIn('continue-on-error', self.primary)
            self.assertNotIn('continue-on-error', self.secondary)
            self.assertTrue(self.grouped_step_runs(self.secondary))
            success = build_cpu(self.secondary)
            self.assertEqual(success.returncode, 0, success.stdout + success.stderr)

            haswell = workspace / 'build/haswell'
            znver4 = workspace / 'build/znver4'
            self.assertIn('injected Ninja failure', (haswell / 'logs/10b.log').read_text(encoding='utf-8'))
            self.assertFalse((haswell / ARTIFACT).exists())
            self.assertEqual((znver4 / ARTIFACT).read_text(encoding='utf-8').strip(), 'znver4')
            self.assertEqual((workspace / 'branches').read_text(encoding='utf-8').splitlines(), [
                'profdata-haswell-all', 'profdata-znver4-all', 'profdata-x86-64-all',
            ])
            self.assertEqual((haswell / 'x265-all.profdata').read_text(encoding='utf-8').strip(), 'profdata-haswell-all')
            self.assertEqual((znver4 / 'x265-all.profdata').read_text(encoding='utf-8').strip(), 'profdata-x86-64-all')
            self.assertTrue(self.grouped_step_runs(self.verify))
            verification = self.run_bash(workspace, self.verify['run'])
            self.assertNotEqual(verification.returncode, 0, 'missing haswell output must fail even with znver4 present')

            for probe in ('unset X265_LLVM_PROFDATA', 'export MOCK_LLVM_PROFDATA_STATUS=23'):
                with self.subTest(probe=probe):
                    command = (
                        f'{MOCK_PGO}\n{probe}\n'
                        'source x265/.github/scripts/fetch_windows_pgo.sh x86-64 build/probe'
                    )
                    result = self.run_bash(workspace, command)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    self.assertIn('Unable to resolve CLANG64 llvm-profdata toolchain', result.stdout)
                    self.assertNotIn('Resolved local llvm-profdata toolchain:', result.stdout)

    def test_build_mode_selects_package_version(self):
        helper = (REPO / '.github/scripts/ci_version_helpers.sh').read_text(encoding='utf-8')
        with tempfile.TemporaryDirectory() as temporary:
            for event, ref, args, version in (
                ('workflow_dispatch', 'refs/heads/master', 'false', '4.3+1-gdeadbee'),
                ('workflow_dispatch', 'refs/heads/master', 'true', '4.3'),
                ('workflow_dispatch', 'refs/heads/master', '', '4.3'),
                ('push', 'refs/heads/master', '', '4.3+1-gdeadbee'),
                ('push', 'refs/tags/4.3', '', '4.3'),
            ):
                with self.subTest(event=event, ref=ref, full=args):
                    command = f'{helper}\nx265_package_version_for_event 4.3 4.3+1-gdeadbee {args}'
                    result = self.run_bash(temporary, command, event=event, ref=ref)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual(result.stdout.strip(), version)


if __name__ == '__main__':
    unittest.main()
