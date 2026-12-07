from concurrent.futures import ThreadPoolExecutor
from pathlib import Path, PurePosixPath, PureWindowsPath
import subprocess
import tempfile
from threading import Barrier
import unittest
from unittest.mock import patch

import cache_nasm


class NasmCacheTest(unittest.TestCase):
    def setUp(self):
        fixture = tempfile.TemporaryDirectory(prefix='.tmp-nasm-cache-', dir=Path.cwd())
        self.addCleanup(fixture.cleanup)
        env = patch.dict('os.environ', NASMENV='')
        env.start()
        self.addCleanup(env.stop)
        self.root = Path(fixture.name)
        self.cache = self.root / 'cache'
        self.compiler = self.root / 'nasm.exe'
        self.compiler.write_bytes(b'NASM binary')
        assembly = self.root / 'asm sources'
        assembly.mkdir()
        self.include = assembly / 'x86inc.asm'
        self.include.write_bytes(b'; shared definitions\n')
        self.source = assembly / 'input.asm'
        self.source.write_bytes(b'%include "x86inc.asm"\n')
        self.object = self.root / 'object.obj'
        self.depfile = self.root / 'object.d'
        self.command = [
            str(self.compiler), '-f', 'win64', '-I', str(assembly),
            '-DHIGH_BIT_DEPTH=0', '-DBIT_DEPTH=8', '-DX265_NS=x265',
            '-o', str(self.object), '--reproducible', '-MD', str(self.depfile),
            '-MT', str(self.object), str(self.source),
        ]
        self.dependencies = 'object.obj : \\\n  ' + ' \\\n  '.join(
            path.as_posix().replace(' ', r'\ ') for path in (self.source, self.include)
        )

    def compile_object(self, command, *, capture_output):
        object_file = Path(command[command.index('-o') + 1])
        dependency_flag = '-MF' if '-MF' in command else '-MD'
        depfile = Path(command[command.index(dependency_flag) + 1])
        if '-M' not in command:
            object_file.write_bytes(b'compiled object')
        depfile.write_text(self.dependencies + '\n\n', encoding='utf-8')
        return subprocess.CompletedProcess(command, 0, b'', b'')

    def assemble(self):
        return cache_nasm.assemble(self.command, str(self.cache))

    def test_dependency_path_separators_use_the_same_cache_entry(self):
        with (
            patch('cache_nasm.cache_inputs') as inputs,
            patch('cache_nasm.read_entry', return_value=(b'object', b'depfile')) as entry,
        ):
            for path in (PurePosixPath('C:/src/input.asm'), PureWindowsPath('C:/src/input.asm')):
                inputs.return_value = (self.object, self.depfile, {path: 'digest'})
                self.assertEqual(self.assemble(), 0)
            first, second = entry.call_args_list
            self.assertEqual(first, second)

    def test_restore_and_invalidation(self):
        with patch('cache_nasm.subprocess.run', side_effect=self.compile_object) as nasm:
            self.assertEqual(self.assemble(), 0)
            self.object.unlink()
            self.depfile.unlink()
            self.assertEqual(self.assemble(), 0)
            self.assertEqual(nasm.call_count, 1)
            self.assertEqual(self.object.read_bytes(), b'compiled object')
            self.assertEqual(self.depfile.read_text(), self.dependencies + '\n\n')

            self.include.write_bytes(b'; changed include\n')
            self.assertEqual(self.assemble(), 0)
            self.compiler.write_bytes(b'changed NASM binary')
            self.assertEqual(self.assemble(), 0)
            for flag, changed in (
                ('-DX265_NS=x265', '-DX265_NS=x265_8bit'),
                ('-DHIGH_BIT_DEPTH=0', '-DHIGH_BIT_DEPTH=1'),
                ('-DBIT_DEPTH=8', '-DBIT_DEPTH=10'),
            ):
                self.command[self.command.index(flag)] = changed
                self.assertEqual(self.assemble(), 0)
            self.assertEqual(nasm.call_count, 6)
            self.assertEqual(len(list(self.cache.iterdir())), 6)

    def test_elf64_restore_and_include_invalidation(self):
        self.command.insert(self.command.index('-o'), '-DPIC')
        with patch('cache_nasm.subprocess.run', side_effect=self.compile_object) as nasm:
            self.assertEqual(self.assemble(), 0)
            self.command[2] = 'elf64'
            self.assertEqual(self.assemble(), 0)
            self.assertEqual(nasm.call_count, 2)
            self.object.unlink()
            self.depfile.unlink()
            self.assertEqual(self.assemble(), 0)
            self.assertEqual(nasm.call_count, 2)
            self.assertEqual(self.object.read_bytes(), b'compiled object')
            self.assertEqual(self.depfile.read_text(), self.dependencies + '\n\n')

            self.include.write_bytes(b'; changed include\n')
            self.assertEqual(self.assemble(), 0)
            self.assertEqual(nasm.call_count, 3)

    def test_failed_assembly_and_unknown_dependency_are_not_saved(self):
        def fail(command, *, capture_output):
            self.compile_object(command, capture_output=capture_output)
            return subprocess.CompletedProcess(command, 1, b'', b'')

        with patch('cache_nasm.subprocess.run', side_effect=fail):
            self.assertEqual(self.assemble(), 1)
        self.assertFalse(self.cache.exists())

        self.dependencies += ' \\\n  unexpected.inc'
        with patch('cache_nasm.subprocess.run', side_effect=self.compile_object) as nasm:
            self.assertEqual(self.assemble(), 0)
            self.assertEqual(nasm.call_count, 1)
        self.assertFalse(self.cache.exists())

    def test_incomplete_depfile_is_regenerated_before_caching(self):
        self.command[2] = 'elf64'
        def nasm216(command, *, capture_output):
            result = self.compile_object(command, capture_output=capture_output)
            if '-M' not in command:
                self.depfile.write_text('object.obj : ' + self.source.as_posix().replace(' ', r'\ ') + '\n')
            return result

        with patch('cache_nasm.subprocess.run', side_effect=nasm216) as nasm:
            self.assertEqual(self.assemble(), 0)
            self.assertEqual(nasm.call_count, 2)
            self.assertIn('-M', nasm.call_args.args[0])
            self.assertIn('-MF', nasm.call_args.args[0])
            self.assertEqual(self.depfile.read_text(), self.dependencies + '\n\n')
            self.object.unlink()
            self.depfile.unlink()
            self.assertEqual(self.assemble(), 0)
            self.assertEqual(nasm.call_count, 2)
            self.include.write_bytes(b'; changed include\n')
            self.assertEqual(self.assemble(), 0)
            self.assertEqual(nasm.call_count, 4)

    def test_dependency_pass_failure_preserves_original_depfile(self):
        self.command[2] = 'elf64'
        incomplete = 'object.obj : ' + self.source.as_posix().replace(' ', r'\ ') + '\n'

        def nasm216(command, *, capture_output):
            if '-M' in command:
                Path(command[command.index('-MF') + 1]).write_text('invalid dependency output\n')
                return subprocess.CompletedProcess(command, 1, b'', b'')
            result = self.compile_object(command, capture_output=capture_output)
            self.depfile.write_text(incomplete)
            return result

        with patch('cache_nasm.subprocess.run', side_effect=nasm216):
            self.assertEqual(self.assemble(), 0)
        self.assertEqual(self.depfile.read_text(), incomplete)
        self.assertFalse(self.cache.exists())

    def test_rebuilds_and_replaces_damaged_entries(self):
        with patch('cache_nasm.subprocess.run', side_effect=self.compile_object) as nasm:
            self.assertEqual(self.assemble(), 0)
            entry, = self.cache.iterdir()
            incomplete_depfile = (self.dependencies.rsplit(' \\\n  ', 1)[0] + '\n').encode()
            for damaged_file, replacement in (
                ('object', b''),
                ('depfile', incomplete_depfile),
                ('depfile', None),
            ):
                with self.subTest(damaged_file=damaged_file, replacement=replacement):
                    path = entry / damaged_file
                    if replacement is None:
                        path.unlink()
                    else:
                        path.write_bytes(replacement)
                    self.object.unlink()
                    self.depfile.unlink()
                    previous_calls = nasm.call_count
                    self.assertEqual(self.assemble(), 0)
                    self.assertEqual(nasm.call_count, previous_calls + 1)
                    self.assertEqual(list(self.cache.iterdir()), [entry])
                    self.object.unlink()
                    self.depfile.unlink()
                    self.assertEqual(self.assemble(), 0)
                    self.assertEqual(nasm.call_count, previous_calls + 1)
                    self.assertEqual(self.object.read_bytes(), b'compiled object')
                    self.assertEqual(self.depfile.read_text(), self.dependencies + '\n\n')

    def test_unknown_flags_and_sources_defer_to_nasm(self):
        with patch('cache_nasm.subprocess.call', return_value=0) as nasm:
            self.command[1:1] = ['-p', 'extra.asm']
            self.assertEqual(self.assemble(), 0)
            del self.command[1:3]
            self.source.write_bytes(b'%include "other.asm"\n')
            self.assertEqual(self.assemble(), 0)
            self.source.write_bytes(b'db __?DATE?__\n')
            self.assertEqual(self.assemble(), 0)
            self.source.write_bytes(b'%if\\\nfile "local-options.asm"\n%endif\n')
            self.assertEqual(self.assemble(), 0)
            for source in (b'%require "hidden.asm"', b'%if __?PASS?__ == 2', b'%if __PASS__ == 2',
                           b'%if __?BITS?__ == 64', b'%if __PTR__ == 8'):
                self.source.write_bytes(source + b'\n')
                self.assertEqual(self.assemble(), 0)
            self.assertEqual(nasm.call_count, 9)
        self.assertFalse(self.cache.exists())

    def test_concurrent_publish(self):
        self.compile_object(self.command, capture_output=True)
        started = Barrier(4, timeout=5)

        def compile_concurrently(command, *, capture_output):
            started.wait()
            return subprocess.CompletedProcess(command, 0, b'', b'')

        with patch('cache_nasm.subprocess.run', side_effect=compile_concurrently):
            with ThreadPoolExecutor(4) as pool:
                results = [pool.submit(self.assemble) for _ in range(4)]
                self.assertEqual([result.result() for result in results], [0] * 4)
        entries = list(self.cache.iterdir())
        self.assertEqual(len(entries), 1)
        self.assertEqual({path.name for path in entries[0].iterdir()}, {'object', 'depfile', 'sha256'})


if __name__ == '__main__':
    unittest.main()
