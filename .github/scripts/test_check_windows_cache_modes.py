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
cygpath() { printf '%s\n' "${@: -1}"; }
clang() { printf '23.1.6\n'; }
gcc() { printf '16.1.0\n'; }
ccache() { printf 'ccache version 4.14.3\n'; }
'''


class WindowsCacheModesTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.steps = {step.get('id'): step for step in load_yaml(REPO, ACTION)['runs']['steps']}
        cls.bash = bash_path(None)

    def cache_requests(self, kind, event, ref, full_event=None):
        config = self.steps['config']
        env = os.environ.copy()
        env.update(GITHUB_EVENT_NAME=event, GITHUB_REF=ref, GITHUB_WORKSPACE='.',
                   GITHUB_ACTION_PATH='.', GITHUB_OUTPUT='step-output', GITHUB_ENV='step-env',
                   NASM_INPUTS_HASH='', RUNNER_OS='Windows')
        if full_event is None:
            env.pop('CI_FULL_EVENT', None)
        else:
            env['CI_FULL_EVENT'] = full_event
        inputs = {'compiler': 'gcc' if kind == 'diagnostics-gcc' else 'clang',
                  'kind': kind, 'target-cpu': 'x86-64'}
        for variable, name in (('CACHE_COMPILER', 'compiler'), ('CACHE_KIND', 'kind'), ('CACHE_CPU', 'target-cpu')):
            self.assertEqual(config['env'][variable], '${{ inputs.' + name + ' }}')
            env[variable] = inputs[name]
        if os.name == 'nt':
            env['PATH'] = str(Path(self.bash).resolve().parent) + os.pathsep + env['PATH']
        with tempfile.TemporaryDirectory() as temporary:
            result = subprocess.run([self.bash, '-c', MOCK_TOOLCHAIN + config['run']], cwd=temporary,
                                    env=env, capture_output=True, encoding='utf-8', timeout=30)
            self.assertEqual(result.returncode, 0, result.stderr)
            root = Path(temporary)
            environment = (root / 'step-env').read_text(encoding='utf-8').splitlines()
            self.assertIn('CCACHE_COMPILERCHECK=content', environment)
            outputs = dict(line.split('=', 1) for line in (root / 'step-output').read_text(encoding='utf-8').splitlines())

        def expand(template):
            template = template.replace('${{ github.sha }}', SHA)
            for name in ('compiler-cache-prefix', 'legacy-restore-prefix'):
                template = template.replace('${{ steps.config.outputs.' + name + ' }}', outputs.get(name, ''))
            self.assertNotIn('${{', template)
            return template

        restore = self.steps['restore']['with']
        return expand(restore['key']), expand(restore['restore-keys']).split()

    def test_build_cache_uses_the_mode_of_the_actual_build(self):
        build = load_yaml(REPO, Path('.github/workflows/build.yml'))
        self.assertEqual(build['env']['CI_FULL_EVENT'],
                         "${{ (github.event_name == 'workflow_dispatch' || startsWith(github.ref, 'refs/tags/')) "
                         "&& 'true' || 'false' }}")
        cases = (
            ('push', 'refs/heads/master', 'false', 'daily'),
            ('push', 'refs/tags/4.3', 'true', 'full'),
            ('workflow_dispatch', 'refs/heads/master', 'true', 'full'),
            ('pull_request', 'refs/pull/5/merge', 'false', 'daily'),
        )
        for kind in ('release', 'diagnostics-clang'):
            for event, ref, full_event, mode in cases:
                with self.subTest(kind=kind, event=event, ref=ref):
                    prefix = f'x265-build-v1-Windows-23.1.6-4.14.3-{kind}-x86-64-{mode}-'
                    self.assertEqual(self.cache_requests(kind, event, ref, full_event), (prefix + SHA, [prefix]))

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
                self.assertEqual(self.cache_requests(kind, event, ref, full_event), (prefix + SHA, [prefix, base]))


if __name__ == '__main__':
    unittest.main()
