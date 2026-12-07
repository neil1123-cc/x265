#!/usr/bin/env python3

import os
import subprocess
import tempfile
import unittest
from pathlib import Path

from check_ci_guards_helpers import bash_path, load_yaml


REPO = Path(__file__).resolve().parents[2]
ACTION = Path('.github/actions/cache-windows-build/action.yml')
SHA = 'a' * 40
MOCK_TOOLCHAIN = r'''
export PATH="$PWD:$PATH"
cygpath() {
  case "${@: -1}" in
    */nasm.exe) printf '%s\n' /toolchain/nasm.exe ;;
    *) printf '%s\n' "${@: -1}" ;;
  esac
}
clang() { printf '23.1.6\n'; }
gcc() { printf '16.1.0\n'; }
ccache() { printf 'ccache version 4.14.3\n'; }
'''


class WindowsCacheModesTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.steps = {step.get('id'): step for step in load_yaml(REPO, ACTION)['runs']['steps']}
        cls.bash = bash_path(None)

    def cache_requests(self, kind, event, ref, full_event=None, cpu='x86-64', isolate=False):
        config = self.steps['config']
        env = os.environ.copy()
        env.update(GITHUB_EVENT_NAME=event, GITHUB_REF=ref, GITHUB_WORKSPACE='.',
                   GITHUB_ACTION_PATH='.', GITHUB_OUTPUT='step-output', GITHUB_ENV='step-env',
                   NASM_INPUTS_HASH='b' * 64, RUNNER_OS='Windows')
        if full_event is None:
            env.pop('CI_FULL_EVENT', None)
        else:
            env['CI_FULL_EVENT'] = full_event
        inputs = {'compiler': 'gcc' if kind == 'diagnostics-gcc' else 'clang',
                  'kind': kind, 'target-cpu': cpu, 'isolate-compiler-cache': str(isolate).lower()}
        for variable, name in (('CACHE_COMPILER', 'compiler'), ('CACHE_KIND', 'kind'), ('CACHE_CPU', 'target-cpu'),
                               ('ISOLATE_COMPILER_CACHE', 'isolate-compiler-cache')):
            self.assertEqual(config['env'][variable], '${{ inputs.' + name + ' }}')
            env[variable] = inputs[name]
        if os.name == 'nt':
            env['PATH'] = str(Path(self.bash).resolve().parent) + os.pathsep + env['PATH']
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            nasm = root / 'nasm.exe'
            nasm.write_bytes(b'nasm fixture')
            nasm.chmod(0o755)
            result = subprocess.run([self.bash, '-c', MOCK_TOOLCHAIN + config['run']], cwd=temporary,
                                    env=env, capture_output=True, encoding='utf-8', timeout=30)
            self.assertEqual(result.returncode, 0, result.stderr)
            environment = dict(line.split('=', 1) for line in (root / 'step-env').read_text(encoding='utf-8').splitlines())
            self.assertEqual(environment['CCACHE_COMPILERCHECK'], 'content')
            before, after = (root / 'step-output').read_text(encoding='utf-8').split('compiler-paths<<EOF\n')
            paths, after = after.split('\nEOF\n', 1)
            outputs = dict(line.split('=', 1) for line in (before + after).splitlines())
            outputs['compiler-paths'] = paths

        def expand(template):
            template = template.replace('${{ github.sha }}', SHA)
            template = template.replace('${{ runner.os }}', 'Windows').replace('${{ inputs.kind }}', kind)
            for name, value in {'legacy-restore-prefix': '', **outputs}.items():
                template = template.replace('${{ steps.config.outputs.' + name + ' }}', value)
            self.assertNotIn('${{', template)
            return template

        restore = self.steps['restore']['with']
        restore_nasm = self.steps['restore-nasm']['with']
        return {
            'key': expand(restore['key']), 'restore-keys': expand(restore['restore-keys']).split(),
            'paths': expand(restore['path']).splitlines(), 'nasm-key': expand(restore_nasm['key']),
            'nasm-mode': outputs['nasm-mode'], 'environment': environment,
        }

    def test_build_cache_uses_the_mode_of_the_actual_build(self):
        build = load_yaml(REPO, Path('.github/workflows/build.yml'))
        for name in ('build', 'cxx20-warning-scan'):
            self.assertEqual(build['jobs'][name]['env']['CI_FULL_EVENT'],
                             '${{ needs.validate-deps-cache-suffix.outputs.full }}')
        cases = (
            ('push', 'refs/heads/master', 'false', 'daily'),
            ('push', 'refs/tags/4.3', 'true', 'full'),
            ('workflow_dispatch', 'refs/heads/master', 'true', 'full'),
            ('workflow_dispatch', 'refs/heads/master', 'false', 'daily'),
            ('pull_request', 'refs/pull/5/merge', 'false', 'daily'),
        )
        for kind in ('release', 'diagnostics-clang'):
            for event, ref, full_event, mode in cases:
                with self.subTest(kind=kind, event=event, ref=ref):
                    prefix = f'x265-build-v1-Windows-23.1.6-4.14.3-{kind}-x86-64-{mode}-'
                    result = self.cache_requests(kind, event, ref, full_event)
                    self.assertEqual((result['key'], result['restore-keys']), (prefix + SHA, [prefix]))
                    self.assertEqual(result['nasm-mode'], 'full' if mode == 'full' else 'push')

    def test_other_cache_callers_use_their_existing_event_prefixes(self):
        cases = (
            ('profiling', 'push', 'refs/tags/4.3', '23.1.6', None),
            ('pgo', 'workflow_dispatch', 'refs/heads/master', '23.1.6', None),
            ('diagnostics-gcc', 'pull_request', 'refs/pull/5/merge', '16.1.0', 'false'),
            ('diagnostics-gcc', 'workflow_dispatch', 'refs/heads/master', '16.1.0', 'true'),
        )
        for kind, event, ref, compiler, full_event in cases:
            with self.subTest(kind=kind, event=event):
                base = f'x265-build-v1-Windows-{compiler}-4.14.3-{kind}-x86-64-'
                prefix = base + event + '-'
                result = self.cache_requests(kind, event, ref, full_event)
                self.assertEqual((result['key'], result['restore-keys']), (prefix + SHA, [prefix, base]))
                self.assertEqual(result['nasm-mode'], 'push' if event == 'pull_request' else 'full')

    def test_daily_cpus_isolate_compiler_paths_and_share_nasm(self):
        baseline = self.cache_requests('release', 'push', 'refs/heads/master', 'false')
        self.assertEqual(baseline['paths'], ['.ccache', '.thinlto-cache'])
        for cpu in ('haswell', 'znver4'):
            with self.subTest(cpu=cpu):
                auto = self.cache_requests('release', 'push', 'refs/heads/master', 'false', cpu, True)
                manual = self.cache_requests('release', 'workflow_dispatch', 'refs/heads/master', 'false', cpu, True)
                self.assertEqual(manual, auto)
                self.assertEqual(auto['paths'], [f'.ccache/{cpu}', f'.thinlto-cache/{cpu}'])
                self.assertEqual(auto['environment']['CCACHE_DIR'], f'./.ccache/{cpu}')
                self.assertIn(f'"./.thinlto-cache/{cpu}"', auto['environment']['X265_THINLTO_FLAGS'])
                self.assertEqual(auto['nasm-key'], baseline['nasm-key'])


if __name__ == '__main__':
    unittest.main()
