#!/usr/bin/env python3

import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import benchmark_pgo as benchmark
import pgo_training as pgo


class PgoBenchmarkTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.tools = self.root / "tools"
        self.clips = self.root / "clips"
        self.output = self.root / "results"
        self.tools.mkdir()
        files = {}
        for name in ("x265.exe", "ffmpeg.exe", "llvm-profdata.exe", "runtime.dll"):
            path = self.tools / name
            path.write_text(name, encoding="utf-8")
            files[name] = pgo.file_digest(path)
        pgo.write_manifest(self.tools / "build.json", {
            "profile_target": "all", "files": files, "generation": "123-1", "source_commit": "a" * 40,
            "llvm_profdata_version": "21.1.0",
        })

    def prepare_clips(self):
        def ffmpeg(command, *, check, timeout):
            self.assertTrue(check)
            self.assertEqual(timeout, 120)
            self.assertEqual(command[0], self.tools / "ffmpeg.exe")
            self.assertEqual(command[command.index("-i") + 1], pgo.CLIPS[command[-1].stem][0])
            self.assertEqual(command[command.index("-frames:v") + 1], "24")
            command[-1].write_bytes(b"test frames")

        with patch.object(benchmark.subprocess, "run", side_effect=ffmpeg):
            benchmark.prepare(self.tools, self.clips)

    def test_runs_same_clips_in_forward_and_reverse_depth_order(self):
        self.prepare_clips()
        invoked = []

        def encode(command, **kwargs):
            self.assertEqual(command[command.index("--pools") + 1], "4")
            self.assertEqual(command[command.index("--frame-threads") + 1], "2")
            self.assertEqual(kwargs["timeout"], 300)
            frames = int(command[command.index("--frames") + 1])
            depth = int(command[command.index("--output-depth") + 1])
            invoked.append((depth, command[-3].stem, frames))
            Path(kwargs["env"]["LLVM_PROFILE_FILE"]).write_bytes(b"raw profile")
            return subprocess.CompletedProcess(command, 0, stdout=(
                "x265 [info]: using cpu capabilities: SSE4.2 AVX2\n"
                "x265 [info]: Thread pool created using 4 threads\n"
                f"encoded {frames} frames in 2.00s (4.00 fps), 30.00 kb/s\n"
            ))

        with patch.object(benchmark.subprocess, "run", side_effect=encode), patch("builtins.print"):
            benchmark.run_benchmark(self.tools, self.clips, self.output, (10, 12, 8))
        samples = (("1080p_motion", 24), ("1080p_grain", 8), ("noise_color", 8))
        self.assertEqual(invoked, [(depth, clip, frames) for order in ((10, 12, 8), (8, 12, 10))
                                   for clip, frames in samples for depth in order])
        results = pgo.read_manifest(self.output / "results.json")
        self.assertEqual(results["inputs"], pgo.read_manifest(self.clips / "clips.json"))
        self.assertEqual(len(results["samples"]), 18)
        self.assertEqual(results["samples"][0]["fps"], 4.0)
        self.assertIn("4 threads", results["samples"][0]["thread_summary"][0])
        self.assertEqual(len(list(self.output.glob("*.profraw"))), 18)

    def test_rejects_missing_or_changed_tools_and_clips_before_encoding(self):
        self.prepare_clips()
        files = (self.tools / "runtime.dll", self.clips / "1080p_motion.y4m")
        for path in files:
            contents = path.read_bytes()
            for missing in (True, False):
                with self.subTest(path=path.name, missing=missing), patch.object(benchmark.subprocess, "run") as run:
                    if missing:
                        path.unlink()
                    else:
                        path.write_bytes(b"changed contents")
                    try:
                        with self.assertRaisesRegex(ValueError, "Missing or empty|do not match"):
                            benchmark.run_benchmark(self.tools, self.clips, self.output, benchmark.DEPTHS)
                        run.assert_not_called()
                    finally:
                        path.write_bytes(contents)

    def test_rejects_another_build_manifest_even_with_identical_tools(self):
        self.prepare_clips()
        path = self.tools / "build.json"
        manifest = pgo.read_manifest(path)
        manifest["generation"] = "123-2"
        pgo.write_manifest(path, manifest)
        with self.assertRaisesRegex(ValueError, "tool bundle"), patch.object(benchmark.subprocess, "run") as run:
            benchmark.run_benchmark(self.tools, self.clips, self.output, benchmark.DEPTHS)
        run.assert_not_called()

    def test_failures_keep_full_logs_and_partial_results(self):
        self.prepare_clips()
        prefix = "x265 [info]: using cpu capabilities: AVX2\n"
        cases = (
            ("exit", subprocess.CompletedProcess([], 2, stdout=prefix + "external failure\n"), "external failure"),
            ("frames", subprocess.CompletedProcess([], 0, stdout=prefix + "encoded 1 frames in 1.00s (1.00 fps)\n"),
             "encoded 1 frames"),
            ("timeout", subprocess.TimeoutExpired([], 300, output=b"output before timeout\r\n"), "output before timeout"),
            ("profile", subprocess.CompletedProcess([], 0, stdout=prefix + "encoded 24 frames in 1.00s (24.00 fps)\n"),
             "encoded 24 frames"),
        )
        for name, result, expected_log in cases:
            with self.subTest(name=name), patch("builtins.print"):
                output = self.root / name
                with patch.object(benchmark.subprocess, "run", side_effect=[result]):
                    with self.assertRaises(ValueError):
                        benchmark.run_benchmark(self.tools, self.clips, output, benchmark.DEPTHS)
                sample, = pgo.read_manifest(output / "results.json")["samples"]
                self.assertIn("error", sample)
                self.assertIn(expected_log, (output / sample["log"]).read_text(encoding="utf-8"))


if __name__ == "__main__":
    unittest.main()
