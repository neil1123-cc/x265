#!/usr/bin/env python3

import os
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import pgo_training as pgo


class PgoArtifactTests(unittest.TestCase):
    def setUp(self):
        workspace = self.enterContext(tempfile.TemporaryDirectory())
        self.root = Path(workspace)
        self.shards = self.root / "shards"
        self.shards.mkdir()
        self.identity = {"generation": "123-2", "source_commit": "a" * 40, "profile_target": "all"}
        self.bundle_digest = "b" * 64
        self.enterContext(patch.dict(os.environ, {
            "BUNDLE_GENERATION": self.identity["generation"],
            "GITHUB_RUN_ID": "123",
            "GITHUB_SHA": self.identity["source_commit"],
            "PROFILE_TARGET": self.identity["profile_target"],
            "EXPECTED_BUILD_SHA": self.identity["source_commit"],
            "EXPECTED_PROFDATA_VERSION": "20.1.8",
        }))

    def create_shard(self, depth):
        directory = self.shards / f"pgo-raw-123-2-{depth}"
        directory.mkdir()
        profiles = {}
        for workload, clip, _ in pgo.WORKLOADS:
            profile = directory / pgo.profile_name(depth, workload)
            profile.write_text(f"{depth}-{workload}", encoding="utf-8")
            profiles[profile.name] = {
                "frames": pgo.CLIPS[clip][2], "asm": "SSE4.2 AVX2", "sha256": pgo.file_digest(profile),
            }
        manifest = self.identity | {
            "build_sha256": self.bundle_digest,
            "depth": depth,
            "clips": {clip: "c" * 64 for clip in pgo.CLIPS},
            "profiles": profiles,
        }
        pgo.write_manifest(directory / "shard.json", manifest)
        return directory

    def test_merge_uses_each_of_the_63_raw_profiles(self):
        for depth in (8, 10, 12):
            self.create_shard(depth)
        expected, manifests = pgo.verify_shards(self.shards, self.bundle_digest)
        self.assertEqual(set(manifests), {"8", "10", "12"})
        self.assertEqual(len({profile.name for profile in expected}), 63)
        tools = self.root / "tools"
        tools.mkdir()
        pgo.write_manifest(tools / "build.json", {"llvm_profdata_version": "20.1.8"})
        output = self.root / "merged"

        def run(command, *, check):
            self.assertTrue(check)
            if command[1] == "merge":
                self.assertEqual(command[2:5], ["--failure-mode=any", "-o", output / "x265.profdata"])
                self.assertEqual(command[5:], expected)
                command[4].write_bytes(b"fresh profdata")

        with patch.object(pgo, "verify_tools", return_value=self.bundle_digest), patch.object(pgo.subprocess, "run", side_effect=run):
            pgo.merge(tools, self.shards, output)
            pgo.verify_merged(tools, output)
            (output / "x265.profdata").write_bytes(b"corrupt")
            with self.assertRaisesRegex(ValueError, "merged profile"):
                pgo.verify_merged(tools, output)

    def test_standalone_targets_require_one_correct_depth(self):
        for target, depth in (("8b-lib", 8), ("12b-lib", 12)):
            with self.subTest(target=target):
                self.identity["profile_target"] = target
                os.environ["PROFILE_TARGET"] = target
                self.shards = self.root / target
                self.shards.mkdir()
                directory = self.create_shard(depth)
                profiles, _ = pgo.verify_shards(self.shards, self.bundle_digest)
                self.assertEqual(len(profiles), 21)
                directory.rename(self.shards / "pgo-raw-123-2-10")
                with self.assertRaisesRegex(ValueError, "shard artifacts"):
                    pgo.verify_shards(self.shards, self.bundle_digest)

    def test_rejects_different_clip_material(self):
        for depth in (8, 10, 12):
            directory = self.create_shard(depth)
        manifest_path = directory / "shard.json"
        data = pgo.read_manifest(manifest_path)
        data["clips"]["life_pattern"] = "d" * 64
        pgo.write_manifest(manifest_path, data)
        with self.assertRaisesRegex(ValueError, "different source material"):
            pgo.verify_shards(self.shards, self.bundle_digest)

    def test_rejects_a_missing_profile_or_changed_profile_bytes(self):
        for depth in (8, 10, 12):
            directory = self.create_shard(depth)
        profile = directory / pgo.profile_name(12, "noise_color_hme")
        profile.write_bytes(b"corrupt")
        with self.assertRaisesRegex(ValueError, "Invalid raw profile provenance"):
            pgo.verify_shards(self.shards, self.bundle_digest)
        profile.unlink()
        with self.assertRaisesRegex(ValueError, "Missing or unexpected raw profiles"):
            pgo.verify_shards(self.shards, self.bundle_digest)

    def test_rejects_profiles_from_another_build(self):
        for depth in (8, 10, 12):
            self.create_shard(depth)
        with self.assertRaisesRegex(ValueError, "does not match the tool build"):
            pgo.verify_shards(self.shards, "f" * 64)


if __name__ == "__main__":
    unittest.main()
