#!/usr/bin/env python3

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from check_ci_guards_helpers import bash_path, load_yaml
from test_check_workflow_concurrency import EXPRESSION, evaluate


REPO = Path(__file__).resolve().parents[2]
GCC = 'cxx20-linux-gcc-compile-commands'
SANITIZER = 'linux-clang-sanitizers'
BUILD_STEPS = {
    GCC: 'Run Linux GCC C++20 compile command diagnostics',
    SANITIZER: 'Build and smoke-test with ASan and UBSan',
}
MOCK_DIAGNOSTICS = r'''
ccache() { test "$1" = --zero-stats; }
cmake() { printf 'cmake %s\n' "$*" >> calls; }
g++() { :; }
clang++() { :; }
ld.lld() { :; }
python() {
  if [ "$1" = - ]; then cat >/dev/null; fi
  printf 'python %s\n' "$*" >> calls
}
ninja() {
  printf 'ninja %s\n' "$*" >> calls
  if [ "$1" != -C ] || [ "$3" != cli ]; then return 0; fi
  mkdir -p "$2"
  cat > "$2/x265" <<'X265'
#!/usr/bin/env bash
while (( $# )); do
  case "$1" in
    --recon|--csv|--output) printf 'fixture\n' > "$2"; shift ;;
  esac
  shift
done
echo 'encoded 1 frames'
if [ "${INJECT_SANITIZER_ERROR:-0}" = 1 ]; then echo 'runtime error: injected'; fi
X265
  chmod +x "$2/x265"
}
'''


class LinuxDiagnosticCacheTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.jobs = load_yaml(REPO, Path('.github/workflows/build.yml'))['jobs']
        cls.bash = bash_path(None)

    def run_bash(self, root, command, **variables):
        env = dict(os.environ, **variables)
        if os.name == 'nt':
            env['PATH'] = str(Path(self.bash).resolve().parent) + os.pathsep + env['PATH']
        return subprocess.run([self.bash, '-c', command], cwd=root, env=env,
                              capture_output=True, encoding='utf-8', timeout=30)

    def cache_requests(self, job, event='push', *, image='image.1', changed_tool=None):
        steps = self.jobs[job]['steps']
        prepare = next(step for step in steps if step.get('id') == 'compiler-cache')
        cache = next(step for step in steps if step.get('uses') == 'actions/cache@v5')
        build = next(step for step in steps if step.get('name') == BUILD_STEPS[job])
        self.assertLess(steps.index(prepare), steps.index(cache))
        self.assertLess(steps.index(cache), steps.index(build))
        self.assertNotIn('if', build)
        self.assertEqual(self.jobs[job]['env']['CCACHE_COMPILERCHECK'], 'content')
        self.assertNotIn('CCACHE_SLOPPINESS', self.jobs[job]['env'])
        context = {'github.event_name': event}
        environment = {name: evaluate(EXPRESSION.fullmatch(value)[1], context)
                       for name, value in prepare.get('env', {}).items()}
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            fixture_tools = root / 'toolchain'
            fixture_tools.mkdir()
            for name in ('cc', 'g++', 'ccache', 'clang', 'clang++', 'ld.lld', 'ninja'):
                tool = fixture_tools / name
                tool.write_text(f'#!/bin/sh\n# {name}\n# changed: {name == changed_tool}\n', encoding='utf-8', newline='\n')
                tool.chmod(0o755)
            scripts = root / 'x265/.github/scripts'
            scripts.mkdir(parents=True)
            shutil.copyfile(REPO / '.github/scripts/ensure_linux_sanitizer_toolchain.sh',
                            scripts / 'ensure_linux_sanitizer_toolchain.sh')
            result = self.run_bash(root, 'export PATH="$PWD/toolchain:$PATH"\n' + prepare['run'],
                                   RUNNER_OS='Linux', RUNNER_ARCH='X64', ImageOS='ubuntu', ImageVersion=image,
                                   GITHUB_OUTPUT='cache-output', **environment)
            self.assertEqual(result.returncode, 0, result.stderr)
            prefix = (root / 'cache-output').read_text(encoding='utf-8').strip().removeprefix('prefix=')

        cache_dir = self.jobs[job]['env']['CCACHE_DIR'].replace('${{ github.workspace }}', '/workspace')
        context.update({'steps.compiler-cache.outputs.prefix': prefix, 'github.sha': 'a' * 40,
                        'env.CCACHE_DIR': cache_dir})
        return {name: EXPRESSION.sub(lambda match: context[match[1]], value)
                for name, value in cache['with'].items()}

    def test_restore_keys_are_isolated_by_tools_image_and_diagnostic_recipe(self):
        gcc = self.cache_requests(GCC)
        clang = self.cache_requests(SANITIZER)
        clang_pr = self.cache_requests(SANITIZER, 'pull_request')
        self.assertNotEqual(gcc['path'], clang['path'])
        self.assertEqual(gcc, self.cache_requests(GCC, 'workflow_dispatch'))
        for current in (gcc, clang, clang_pr):
            self.assertEqual(current['key'], current['restore-keys'] + 'a' * 40)
        for old, current in (
            (gcc, clang), (clang, clang_pr),
            (gcc, self.cache_requests(GCC, image='image.2')),
            (gcc, self.cache_requests(GCC, changed_tool='g++')),
            (clang, self.cache_requests(SANITIZER, changed_tool='ccache')),
            (clang, self.cache_requests(SANITIZER, changed_tool='ld.lld')),
        ):
            self.assertFalse(old['key'].startswith(current['restore-keys']))

    def test_sanitizer_preparation_uses_one_package_transaction(self):
        prepare = next(step for step in self.jobs[SANITIZER]['steps'] if step.get('id') == 'compiler-cache')
        setup = prepare['run'].split('toolchain=$(', 1)[0].replace('source x265/', 'source ')
        mocks = r'''
command() {
  if [ "$1" = -v ]; then
    case " $MISSING_TOOLS " in *" $2 "*) return 1;; esac
    return 0
  fi
  builtin command "$@"
}
sudo() {
  printf 'sudo %s\n' "$*"
  if [ "$1" = env ]; then return "${PACKAGE_EXIT:-0}"; fi
  return "${UPDATE_EXIT:-0}"
}
'''
        for missing in ('', 'ccache', 'ld.lld ccache'):
            with self.subTest(missing=missing):
                result = self.run_bash(REPO, mocks + setup, MISSING_TOOLS=missing)
                self.assertEqual(result.returncode, 0, result.stderr)
                calls = [line for line in result.stdout.splitlines() if line.startswith('sudo ')]
                self.assertEqual(calls, ['sudo apt-get update', 'sudo env NEEDRESTART_SUSPEND=1 apt-get install -y clang lld ninja-build ccache'] if missing else [])
        for failure in ('UPDATE_EXIT', 'PACKAGE_EXIT'):
            result = self.run_bash(REPO, mocks + setup, MISSING_TOOLS='ccache', **{failure: '7'})
            self.assertEqual(result.returncode, 7)
            self.assertNotIn('Installed fallback', result.stdout)

    def replay_diagnostics(self, job, event='push', sanitizer_error='0'):
        step = next(step for step in self.jobs[job]['steps'] if step.get('name') == BUILD_STEPS[job])
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            scripts = root / 'x265/.github/scripts'
            scripts.mkdir(parents=True)
            shutil.copyfile(REPO / '.github/scripts/cxx20_scan_helpers.sh', scripts / 'cxx20_scan_helpers.sh')
            (scripts / 'ensure_cmake4.sh').write_text('ensure_cmake4() { :; }\n', encoding='utf-8')
            run = step['run'].replace('${{ github.event_name }}', event)
            result = self.run_bash(root, MOCK_DIAGNOSTICS + run, INJECT_SANITIZER_ERROR=sanitizer_error)
            return result, (root / 'calls').read_text(encoding='utf-8').splitlines()

    def test_compiler_launchers_preserve_diagnostic_targets_and_sanitizer_smoke(self):
        for job, event, targets in (
            (GCC, 'push', ('cli', 'x265-static')),
            (SANITIZER, 'push', ('cli',)),
            (SANITIZER, 'pull_request', ('cli',)),
        ):
            with self.subTest(job=job, event=event):
                result, calls = self.replay_diagnostics(job, event)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                configs = [call.split() for call in calls if call.startswith('cmake -GNinja ')]
                self.assertEqual(len(configs), len(targets))
                self.assertEqual([call.split()[-1] for call in calls if call.startswith('ninja -C ')], list(targets))
                for config in configs:
                    self.assertIn('-DCMAKE_C_COMPILER_LAUNCHER=ccache', config)
                    self.assertIn('-DCMAKE_CXX_COMPILER_LAUNCHER=ccache', config)
                if job == SANITIZER:
                    self.assertIn('-DFSANITIZE=address,undefined', configs[0])
                    hdr10 = 'OFF' if event == 'pull_request' else 'ON'
                    self.assertIn(f'-DENABLE_HDR10_PLUS={hdr10}', configs[0])
                self.assertIn('encoded 1 frames', result.stdout)

        result, _ = self.replay_diagnostics(SANITIZER, sanitizer_error='1')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('Sanitizer reported a runtime issue', result.stderr)


if __name__ == '__main__':
    unittest.main()
