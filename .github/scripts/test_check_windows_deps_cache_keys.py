import json
import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest

from check_ci_guards_helpers import load_yaml
from test_check_workflow_concurrency import EXPRESSION, evaluate
from windows_deps_cache_keys import dependency_cache_keys


ACTION_PATH = Path(__file__).resolve().parents[1] / 'actions' / 'setup-windows-deps'


class WindowsDependencyCacheKeyTests(unittest.TestCase):
    def setUp(self):
        temporary_directory = self.enterContext(TemporaryDirectory())
        self.workspace = Path(temporary_directory)
        patches = self.workspace / 'x265' / '.github' / 'patches'
        patches.mkdir(parents=True)
        self.lsmash_patch = patches / 'lsmash.patch'
        self.lsmash_patch.write_bytes(b'L-SMASH patch\n')
        self.gop_patch = patches / 'gop.patch'
        self.gop_patch.write_bytes(b'GOP muxer patch\n')
        self.action = (ACTION_PATH / 'action.yml').read_text(encoding='utf-8')
        self.inputs = {
            'ffmpeg-ref': 'n9.1',
            'ffmpeg-cache-suffix': 'profiling-v1-clang',
            'ffmpeg-configure': './configure --enable-avformat\n',
            'obuparse-ref': 'v2.0.2',
            'obuparse-cache-suffix': 'clang-v1',
            'lsmash-ref': 'a' * 40,
            'lsmash-cache-suffix': 'clang-coff-refptr-v2',
            'lsmash-repository': 'vimeo/l-smash',
            'lsmash-path': 'l-smash',
            'lsmash-patch-path': '../x265/.github/patches/lsmash.patch',
            'lsmash-install-prefix': '/usr/local',
            'lsmash-cc': 'clang',
            'lsmash-extra-cflags': '-I/usr/local/include -O3',
            'lsmash-extra-ldflags': '-L/usr/local/lib',
            'gop-muxer-ref': 'b' * 40,
            'gop-muxer-cache-suffix': 'lsmash-add-box-v2-clang-gnu20',
            'gop-muxer-repository': 'msg7086/gop_muxer',
            'gop-muxer-path': 'gop_muxer',
            'gop-muxer-patch-path': '../x265/.github/patches/gop.patch',
            'extra-msys2-packages': '',
            'use-ffmpeg': 'true',
            'use-obuparse': 'true',
            'use-lsmash': 'true',
            'use-gop-muxer': 'true',
        }
        self.original = self.keys()

    def keys(self):
        return dependency_cache_keys(self.inputs, self.workspace, self.action)

    def assert_changed_keys(self, *expected):
        current = self.keys()
        self.assertEqual(current.keys(), self.original.keys())
        self.assertEqual({name for name in current if current[name] != self.original[name]}, set(expected))

    def test_ffmpeg_configure_in_same_suffix_changes_only_ffmpeg(self):
        self.inputs['ffmpeg-configure'] += './configure --enable-ffprobe\n'
        self.assert_changed_keys('ffmpeg')

    def test_build_and_warning_scan_share_the_library_only_ffmpeg_cache(self):
        repo = ACTION_PATH.parents[2]
        workflow = load_yaml(repo, Path('.github/workflows/build.yml'))
        defaults = {**self.inputs, 'use-gop-muxer': 'false'}

        def dependency_keys(job, cpu, full):
            context = {f'env.{key}': value for key, value in workflow['env'].items()}
            context.update({'matrix.target_cpu': cpu, 'env.CI_FULL_EVENT': full})
            steps = workflow['jobs'][job]['steps']
            setup = next(step for step in steps if step.get('name') == 'Setup Shared Dependencies')
            inputs = defaults.copy()
            for name, value in setup['with'].items():
                expression = EXPRESSION.fullmatch(value)
                inputs[name] = evaluate(expression[1], context) if expression else value
            return dependency_cache_keys(inputs, self.workspace, self.action)

        runtime = dependency_keys('build', 'x86-64', 'false')
        self.assertEqual(runtime, dependency_keys('build', 'x86-64', 'true'))
        self.assertEqual(set(runtime), {'ffmpeg', 'obuparse', 'lsmash', 'gop-muxer'})
        self.assertEqual(dependency_keys('cxx20-warning-scan', 'x86-64', 'false'), {})
        library = dependency_keys('build', 'haswell', 'true')
        self.assertEqual(set(library), {'ffmpeg', 'obuparse', 'lsmash'})
        self.assertEqual(library, dependency_keys('cxx20-warning-scan', 'x86-64', 'true'))
        self.assertEqual({'ffmpeg': library['ffmpeg']}, dependency_keys('build', 'haswell', 'false'))
        self.assertNotEqual(library['ffmpeg'], runtime['ffmpeg'])

    def test_patch_bytes_change_keys_along_the_dependency_chain(self):
        for patch, expected in (
            (self.lsmash_patch, ('lsmash', 'gop-muxer')),
            (self.gop_patch, ('gop-muxer',)),
        ):
            with self.subTest(patch=patch.name):
                previous = patch.read_bytes()
                patch.write_bytes(previous + b'changed\n')
                self.assert_changed_keys(*expected)
                patch.write_bytes(previous)

    def test_same_patch_bytes_at_different_path_keep_key(self):
        relocated = self.lsmash_patch.with_name('relocated.patch')
        self.lsmash_patch.rename(relocated)
        self.inputs['lsmash-path'] = 'vendor/l-smash'
        self.inputs['lsmash-patch-path'] = '../../x265/.github/patches/relocated.patch'
        self.assert_changed_keys()

    def test_lsmash_compile_option_changes_lsmash_and_gop_keys(self):
        self.inputs['lsmash-extra-cflags'] += ' -fno-pie'
        self.assert_changed_keys('lsmash', 'gop-muxer')

    def test_obuparse_ref_propagates_to_both_consumers(self):
        self.inputs['obuparse-ref'] = 'v2.0.3'
        self.assert_changed_keys('obuparse', 'lsmash', 'gop-muxer')

    def test_fixed_gop_link_recipe_changes_only_gop_key(self):
        self.action = self.action.replace('-static-libgcc -static-libstdc++', '-static-libgcc', 1)
        self.assert_changed_keys('gop-muxer')

    def test_shared_toolchain_recipe_changes_all_keys(self):
        self.action = self.action.replace('        update: true', '        update: false', 1)
        self.assert_changed_keys('ffmpeg', 'obuparse', 'lsmash', 'gop-muxer')

    def test_unrelated_mimalloc_inputs_and_recipe_do_not_change_keys(self):
        self.inputs.update({'mimalloc-ref': 'v4.0.0', 'use-mimalloc': 'false'})
        self.action = self.action.replace('-DMI_BUILD_TESTS=OFF', '-DMI_BUILD_TESTS=ON', 1)
        self.assert_changed_keys()

    def test_enable_inputs_follow_case_insensitive_actions_comparison(self):
        self.inputs.update({f'use-{dependency}': 'TrUe' for dependency in self.original})
        self.assertEqual(self.keys(), self.original)

    def test_disabled_patches_are_not_read(self):
        self.lsmash_patch.unlink()
        self.gop_patch.unlink()
        self.inputs.update({'use-lsmash': 'FALSE', 'use-gop-muxer': 'False'})
        self.assertEqual(self.keys(), {name: self.original[name] for name in ('ffmpeg', 'obuparse')})

    def test_missing_enabled_patch_fails_without_writing_any_outputs(self):
        self.lsmash_patch.unlink()
        output = self.workspace / 'output.txt'
        result = subprocess.run(
            [sys.executable, '-B', str(Path(__file__).with_name('windows_deps_cache_keys.py'))],
            env={
                **os.environ,
                'X265_WINDOWS_DEPS_INPUTS': json.dumps(self.inputs),
                'GITHUB_WORKSPACE': str(self.workspace),
                'GITHUB_ACTION_PATH': str(ACTION_PATH),
                'GITHUB_OUTPUT': str(output),
            },
            capture_output=True, text=True, check=False,
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('Cannot read lsmash patch', result.stderr)
        self.assertFalse(output.exists())

    def test_missing_and_duplicate_recipe_steps_fail(self):
        self.action = self.action.replace('    - name: Compile GOP muxer\n', '    - name: Other\n', 1)
        with self.assertRaisesRegex(KeyError, 'Compile GOP muxer'):
            self.keys()
        self.action += '\n    - name: Other\n      run: true\n'
        with self.assertRaisesRegex(ValueError, 'Duplicate Windows dependency action step: Other'):
            self.keys()


if __name__ == '__main__':
    unittest.main()
