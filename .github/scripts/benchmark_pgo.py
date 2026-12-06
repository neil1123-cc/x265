#!/usr/bin/env python3
"""Compare short PGO workloads across bit depths using the same tools and clips."""

import argparse
import os
import re
import subprocess
import time
from pathlib import Path

import pgo_training as pgo


DEPTHS = (8, 10, 12)
CLIP_FRAMES = 24
SAMPLE_TIMEOUT = 300
SAMPLE_FRAMES = {"1080p_motion_medium": 24, "noise_color_hme": 8, "1080p_grain": 8}
SAMPLES = tuple((name, clip, options, SAMPLE_FRAMES[name]) for name, clip, options in pgo.WORKLOADS
                if name in SAMPLE_FRAMES)
CLIPS = tuple(clip for _, clip, _, _ in SAMPLES)
ENCODED = re.compile(r"^encoded (\d+) frames in (\d+\.\d+)s \((\d+\.\d+) fps\)[^\r\n]*", re.MULTILINE)


def verify_inputs(tools):
    manifest_path = tools / "build.json"
    manifest = pgo.read_manifest(manifest_path)
    if manifest["profile_target"] != "all":
        raise ValueError("PGO benchmark requires the all tool bundle")
    files = {path.name: pgo.file_digest(path) for path in tools.iterdir() if path != manifest_path}
    if not {"x265.exe", "ffmpeg.exe", "llvm-profdata.exe"} <= files.keys() or files != manifest["files"]:
        raise ValueError("PGO tools do not match build.json")
    return {"build_sha256": pgo.file_digest(manifest_path), "generation": manifest["generation"],
            "source_commit": manifest["source_commit"], "llvm_profdata_version": manifest["llvm_profdata_version"]}


def clip_manifest(clips, identity):
    return identity | {"frames_per_clip": CLIP_FRAMES,
                       "clips": {clip: pgo.file_digest(clips / f"{clip}.y4m") for clip in CLIPS}}


def prepare(tools, clips):
    identity = verify_inputs(tools)
    clips.mkdir()
    for clip in CLIPS:
        expression, _, _ = pgo.CLIPS[clip]
        command = [tools / "ffmpeg.exe", "-hide_banner", "-loglevel", "error", "-nostdin", "-cpucount", "4",
                   "-filter_threads", "1", "-f", "lavfi", "-i", expression, "-frames:v", str(CLIP_FRAMES),
                   "-threads", "1", "-c:v", "rawvideo", "-pix_fmt", "yuv420p", clips / f"{clip}.y4m"]
        subprocess.run(command, check=True, timeout=120)
    pgo.write_manifest(clips / "clips.json", clip_manifest(clips, identity))


def run_sample(command, output, sample_name, frames):
    log = output / f"{sample_name}.log"
    profile = (output / f"{sample_name}.profraw").resolve()
    stdout = ""
    error = None
    returncode = None
    started = time.monotonic()
    try:
        result = subprocess.run(command, env=os.environ | {"LLVM_PROFILE_FILE": str(profile)},
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, encoding="utf-8", errors="replace",
                                timeout=SAMPLE_TIMEOUT)
        stdout = result.stdout
        returncode = result.returncode
        if returncode:
            error = f"x265 exited with code {returncode}"
    except subprocess.TimeoutExpired as timeout:
        stdout = (timeout.output or b"").decode("utf-8", errors="replace")
        error = f"x265 timed out after {SAMPLE_TIMEOUT}s"
    except OSError as failure:
        error = str(failure)
    elapsed = time.monotonic() - started
    log.write_text(stdout if error is None else f"{stdout}\n{error}\n", encoding="utf-8", newline="\n")

    encoded = list(ENCODED.finditer(stdout))
    asm = re.search(r"using cpu capabilities: ([^\r\n]+)", stdout)
    encoded_frames = [int(match[1]) for match in encoded]
    if error is None and (encoded_frames != [frames] or not asm):
        error = f"expected {frames} frames and a CPU capability summary, got frames {encoded_frames}"
    if error is None and (not profile.is_file() or profile.stat().st_size == 0):
        error = "x265 produced no raw profile"

    summary = {
        "command": list(map(str, command)), "log": log.name, "returncode": returncode,
        "elapsed_seconds": elapsed, "expected_frames": frames, "frames": encoded_frames,
        "asm": asm[1] if asm else None, "encoded_summary": [match[0] for match in encoded],
        "thread_summary": [line for line in stdout.splitlines()
                           if re.search(r"\b(?:threads?|pools?)\b", line, re.IGNORECASE)],
    }
    if len(encoded) == 1:
        summary["encode_seconds"] = float(encoded[0][2])
        summary["fps"] = float(encoded[0][3])
    if error is None:
        summary["profile"] = profile.name
    else:
        summary["error"] = error
    return summary


def run_benchmark(tools, clips, output, order):
    manifest = clip_manifest(clips, verify_inputs(tools))
    if manifest != pgo.read_manifest(clips / "clips.json"):
        raise ValueError("PGO clips do not match clips.json or the tool bundle")
    output.mkdir()
    results = {"inputs": manifest, "order": order, "samples": []}
    results_path = output / "results.json"
    pending_results = output / "results.json.tmp"
    for round_number, depths in enumerate((order, order[::-1]), 1):
        for name, clip, options, frames in SAMPLES:
            for depth in depths:
                sample_name = f"round{round_number}-{depth}bit-{name}"
                command = [tools / "x265.exe", "--output-depth", str(depth), *options.split(), "--pools", "4",
                           "--frame-threads", "2", "--frames", str(frames), clips / f"{clip}.y4m", "-o", os.devnull]
                print(f"Starting {sample_name}", flush=True)
                summary = run_sample(command, output, sample_name, frames)
                results["samples"].append({"round": round_number, "depth": depth, "workload": name, **summary})
                pgo.write_manifest(pending_results, results)
                pending_results.replace(results_path)
                if "error" in summary:
                    raise ValueError(f"{sample_name}: {summary['error']} (see {summary['log']})")
                print(f"{sample_name}: {summary['elapsed_seconds']:.2f}s wall, "
                      f"{summary['encoded_summary'][0]}, CPU capabilities: {summary['asm']}", flush=True)


def depth_order(value):
    try:
        order = tuple(int(depth) for depth in value.split(","))
    except ValueError:
        order = ()
    if tuple(sorted(order)) != DEPTHS:
        raise argparse.ArgumentTypeError("order must contain 8,10,12 exactly once")
    return order


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    phases = parser.add_subparsers(dest="phase", required=True)
    for phase in ("prepare", "run"):
        subparser = phases.add_parser(phase)
        subparser.add_argument("tools", type=Path)
        subparser.add_argument("clips", type=Path)
        if phase == "run":
            subparser.add_argument("output", type=Path)
            subparser.add_argument("--order", type=depth_order, default=DEPTHS)
    args = parser.parse_args()
    if args.phase == "prepare":
        prepare(args.tools.resolve(), args.clips.resolve())
    else:
        run_benchmark(args.tools.resolve(), args.clips.resolve(), args.output, args.order)


if __name__ == "__main__":
    try:
        main()
    except (KeyError, OSError, ValueError, subprocess.SubprocessError) as error:
        raise SystemExit(f"PGO benchmark failed: {error}") from error
