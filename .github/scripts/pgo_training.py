#!/usr/bin/env python3
"""Run and verify the Windows baseline PGO training artifacts."""

import argparse
import hashlib
import json
import os
import re
import subprocess
import time
from pathlib import Path


DEPTHS = {"8b-lib": (8,), "12b-lib": (12,), "all": (8, 10, 12)}
CLIPS = {
    "4k_mandelbrot": ("mandelbrot=size=3840x2160:rate=30", 5, 150),
    "4k_30fps": ("testsrc=duration=5:size=3840x2160:rate=30", None, 150),
    "1080p_motion": (
        "testsrc=duration=6:size=1920x1080:rate=30,"
        "zoompan=z='min(zoom+0.0015,1.5)':d=1:x='iw/2-(iw/zoom/2)':y='ih/2-(ih/zoom/2)':s=1920x1080:fps=30",
        None, 180,
    ),
    "1080p_30fps": ("testsrc=duration=5:size=1920x1080:rate=30", None, 150),
    "1080p_grain": ("testsrc2=duration=4:size=1920x1080:rate=24,noise=alls=18:allf=t:all_seed=1,hue=s=0.85", None, 96),
    "1080p_anime": (
        "nullsrc=s=1920x1080:r=24,drawbox=x=0:y=0:w=1920:h=1080:color=0x9fc0ff:t=fill,"
        "drawbox=x=0:y=760:w=1920:h=320:color=0x38598c:t=fill,"
        "drawbox=x=220:y=180:w=420:h=720:color=0xffd7c2:t=fill,"
        "drawbox=x=900:y=220:w=200:h=200:color=0xffffff:t=fill,"
        "drawbox=x=940:y=280:w=28:h=28:color=0x202020:t=fill,"
        "drawbox=x=1025:y=280:w=28:h=28:color=0x202020:t=fill,"
        "drawbox=x=860:y=620:w=360:h=18:color=0xd51f2a:t=fill",
        4, 96,
    ),
    "1080p_tracking": (
        "testsrc2=duration=4:size=1920x1080:rate=60,"
        "zoompan=z='min(zoom+0.0020,1.6)':d=1:x='iw/2-(iw/zoom/2)':y='ih/2-(ih/zoom/2)':s=1920x1080:fps=60",
        None, 240,
    ),
    "720p_dark": (
        "nullsrc=s=1280x720:r=24,drawbox=x=0:y=0:w=1280:h=720:color=0x06090f:t=fill,"
        "drawbox=x=120:y=80:w=320:h=240:color=0x101722:t=fill,"
        "drawbox=x=620:y=140:w=220:h=420:color=0x141012:t=fill,"
        "drawbox=x=980:y=100:w=180:h=300:color=0x181820:t=fill,noise=alls=5:allf=t:all_seed=1",
        4, 96,
    ),
    "720p_film": ("testsrc=duration=4:size=1280x720:rate=24,noise=alls=15:allf=t:all_seed=1", None, 96),
    "720p_24fps": ("testsrc=duration=4:size=1280x720:rate=24", None, 96),
    "720p_color": ("testsrc=duration=4:size=1280x720:rate=30,hue=s=1:h='t*20'", None, 120),
    "noise_color": ("nullsrc=s=1280x720:r=30,geq=random(1)*255:random(1)*255:random(1)*255", 4, 120),
    "life_pattern": ("life=s=1280x720:r=30:mold=10:ratio=0.4:random_seed=1", 4, 120),
}

# Each workload name is also its profile identity within one bit-depth shard.
WORKLOADS = (
    ("4k_mandelbrot", "4k_mandelbrot", "--crf 22 --preset medium"),
    ("4k_30fps", "4k_30fps", "--crf 24 --preset fast"),
    ("1080p_motion_medium", "1080p_motion", "--crf 22 --preset medium"),
    ("1080p_motion_aq2", "1080p_motion", "--crf 24 --preset medium --aq-mode 2"),
    ("1080p_motion_psy", "1080p_motion", "--crf 22 --preset medium --psy-rd 1.0 --psy-rdoq 0.15 --aq-mode 3"),
    ("1080p_motion_bframe", "1080p_motion", "--crf 22 --preset medium --bframes 8 --b-adapt 2"),
    ("1080p_motion_lookahead", "1080p_motion", "--crf 22 --preset medium --rc-lookahead 40 --bframes 8 --b-adapt 2"),
    ("1080p_grain", "1080p_grain", "--crf 20 --preset slow --psy-rd 1.5 --psy-rdoq 0.2 --aq-mode 3"),
    ("1080p_anime", "1080p_anime", "--crf 22 --preset medium --aq-mode 3"),
    ("1080p_tracking", "1080p_tracking", "--crf 22 --preset medium --frame-threads 3 --wpp --lookahead-threads 3"),
    ("720p_film", "720p_film", "--crf 22 --preset medium"),
    ("720p_dark", "720p_dark", "--crf 24 --preset medium --aq-mode 2"),
    ("noise_color_aq3", "noise_color", "--crf 22 --preset slow --aq-mode 3 --limit-modes --rect --amp"),
    ("noise_color_hme", "noise_color", "--crf 22 --preset slow --hme --hme-search umh,umh,umh --hme-range 24,32,48 "
     "--limit-refs 3 --limit-modes --rect --amp --subme 5 --merange 44"),
    ("life_pattern", "life_pattern", "--crf 22 --preset medium --hist-scenecut --rc-lookahead 60 --lookahead-slices 4 "
     "--lookahead-threads 2 --bframes 8 --b-adapt 2 --radl 2"),
    ("720p_color_dispatch", "720p_color", "--crf 24 --preset medium --asm AVX2 --aq-mode 3 --qg-size 8"),
    ("preset_1080p_ultrafast", "1080p_30fps", "--crf 28 --preset ultrafast"),
    ("preset_1080p_fast", "1080p_30fps", "--crf 24 --preset fast"),
    ("preset_720p_slower", "720p_24fps", "--crf 22 --preset slower"),
    ("mt_1080p_motion", "1080p_motion", "--crf 20 --preset slow --frame-threads 2 --lookahead-threads 2"),
    ("mt_720p_24fps", "720p_24fps", "--crf 22 --preset medium --frame-threads 3 --wpp --lookahead-threads 3"),
)


def file_digest(path):
    if not path.is_file() or path.stat().st_size == 0:
        raise ValueError(f"Missing or empty file: {path}")
    with path.open("rb") as file:
        return hashlib.file_digest(file, "sha256").hexdigest()


def read_manifest(path):
    return json.loads(path.read_text(encoding="utf-8"))


def write_manifest(path, data):
    path.write_text(json.dumps(data, indent=2, sort_keys=True) + "\n", encoding="utf-8")


def build_identity():
    generation = os.environ["BUNDLE_GENERATION"]
    run_id = os.environ["GITHUB_RUN_ID"]
    if not re.fullmatch(rf"{re.escape(run_id)}-[1-9][0-9]*", generation):
        raise ValueError(f"Invalid PGO build generation: {generation}")
    return {
        "generation": generation,
        "source_commit": os.environ["GITHUB_SHA"],
        "profile_target": os.environ["PROFILE_TARGET"],
    }


def inspect_tools(tools):
    files = {path.name: file_digest(path) for path in tools.iterdir() if path.name != "build.json"}
    required = {"x265.exe", "ffmpeg.exe", "llvm-profdata.exe"}
    if not required <= files.keys():
        raise ValueError(f"Missing PGO tools: {sorted(required - files.keys())}")
    version = subprocess.check_output([tools / "llvm-profdata.exe", "--version"], text=True)
    match = re.search(r"LLVM version ([0-9]+\.[0-9]+(?:\.[0-9]+)?)", version)
    if not match:
        raise ValueError(f"Unknown llvm-profdata version: {version}")
    return build_identity() | {"files": files, "llvm_profdata_version": match[1]}


def verify_tools(tools):
    manifest = inspect_tools(tools)
    if manifest != read_manifest(tools / "build.json"):
        raise ValueError("PGO tools do not match their build manifest")
    if (manifest["source_commit"] != os.environ["EXPECTED_BUILD_SHA"] or
            manifest["llvm_profdata_version"] != os.environ["EXPECTED_PROFDATA_VERSION"]):
        raise ValueError("PGO tools do not match the source and LLVM outputs from the build job")
    return file_digest(tools / "build.json")


def generate_clips(ffmpeg, directory):
    directory.mkdir()
    for name, (expression, duration, _) in CLIPS.items():
        command = [ffmpeg, "-hide_banner", "-loglevel", "error", "-nostdin", "-cpucount", "4",
                   "-filter_threads", "1", "-f", "lavfi", "-i", expression]
        if duration:
            command += ["-t", str(duration)]
        command += ["-threads", "1", "-c:v", "rawvideo", "-pix_fmt", "yuv420p", directory / f"{name}.y4m"]
        subprocess.run(command, check=True)
    return {name: file_digest(directory / f"{name}.y4m") for name in CLIPS}


def profile_name(depth, workload):
    return f"{depth}bit-{workload}.profraw"


def train(tools, depth, output):
    bundle_digest = verify_tools(tools)
    if depth not in DEPTHS[os.environ["PROFILE_TARGET"]]:
        raise ValueError(f"Unexpected workload depth: {depth}")
    start = time.monotonic()
    clips = output.with_name("pgo-clips")
    clip_digests = generate_clips(tools / "ffmpeg.exe", clips)
    print(f"Generated and hashed {len(clip_digests)} clips in {time.monotonic() - start:.1f}s", flush=True)
    output.mkdir()
    profiles = {}
    for name, clip, options in WORKLOADS:
        profile = output / profile_name(depth, name)
        command = [tools / "x265.exe", "--output-depth", str(depth), *options.split(), clips / f"{clip}.y4m", "-o", os.devnull]
        print(f">>> [{depth}bit-{name}] {' '.join(map(str, command))}", flush=True)
        result = subprocess.run(command, env=os.environ | {"LLVM_PROFILE_FILE": str(profile.resolve())},
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, encoding="utf-8", errors="replace")
        frames = re.findall(r"\bencoded (\d+) frames\b", result.stdout)
        asm = re.findall(r"using cpu capabilities: ([^\r\n]+)", result.stdout)
        if result.returncode != 0 or frames != [str(CLIPS[clip][2])] or not asm:
            raise ValueError(f"PGO workload failed validation: {name} (exit {result.returncode})\n{result.stdout}")
        if name == "720p_color_dispatch" and "AVX2" not in asm[0].split():
            raise ValueError(f"PGO dispatch workload did not use AVX2: {asm[0]}")
        print(result.stdout, end="", flush=True)
        print(f"[{depth}bit-{name}] {frames[0]} frames, CPU capabilities: {asm[0]}", flush=True)
        profiles[profile.name] = {"sha256": file_digest(profile), "frames": int(frames[0]), "asm": asm[0]}
    write_manifest(output / "shard.json", build_identity() | {
        "build_sha256": bundle_digest, "depth": depth, "clips": clip_digests, "profiles": profiles,
    })


def verify_shards(shards, bundle_digest):
    identity = build_identity()
    generation = identity["generation"]
    depths = DEPTHS[identity["profile_target"]]
    expected_directories = {f"pgo-raw-{generation}-{depth}" for depth in depths}
    if {path.name for path in shards.iterdir()} != expected_directories:
        raise ValueError("Missing or unexpected PGO shard artifacts")
    inputs = []
    clip_digests = None
    manifests = {}
    for depth in depths:
        directory = shards / f"pgo-raw-{generation}-{depth}"
        manifest = read_manifest(directory / "shard.json")
        expected = identity | {"build_sha256": bundle_digest, "depth": depth}
        if any(manifest.get(key) != value for key, value in expected.items()):
            raise ValueError(f"PGO shard does not match the tool build: {directory.name}")
        clips = manifest["clips"]
        if set(clips) != set(CLIPS) or not all(re.fullmatch(r"[0-9a-f]{64}", digest) for digest in clips.values()):
            raise ValueError(f"Invalid clip digests for depth {depth}")
        if clip_digests is not None and clips != clip_digests:
            raise ValueError(f"PGO shards encoded different source material at depth {depth}")
        clip_digests = clips
        profiles = manifest["profiles"]
        expected_profiles = {profile_name(depth, workload): CLIPS[clip][2] for workload, clip, _ in WORKLOADS}
        if set(profiles) != set(expected_profiles) or {path.name for path in directory.iterdir()} != {*expected_profiles, "shard.json"}:
            raise ValueError(f"Missing or unexpected raw profiles at depth {depth}")
        for name, frames in expected_profiles.items():
            raw_profile = directory / name
            profile = profiles[name]
            if profile["frames"] != frames or not profile["asm"] or profile["sha256"] != file_digest(raw_profile):
                raise ValueError(f"Invalid raw profile provenance: {raw_profile}")
            if name == profile_name(depth, "720p_color_dispatch") and "AVX2" not in profile["asm"].split():
                raise ValueError(f"PGO dispatch provenance lacks AVX2: {raw_profile}")
            inputs.append(raw_profile)
        manifests[str(depth)] = manifest
    return inputs, manifests


def merge(tools, shards, output):
    bundle_digest = verify_tools(tools)
    inputs, manifests = verify_shards(shards, bundle_digest)
    output.mkdir()
    profdata = output / "x265.profdata"
    llvm_profdata = tools / "llvm-profdata.exe"
    print(f"Merging {len(inputs)} validated raw profiles", flush=True)
    subprocess.run([llvm_profdata, "merge", "--failure-mode=any", "-o", profdata, *inputs], check=True)
    subprocess.run([llvm_profdata, "show", profdata], check=True)
    write_manifest(output / "merged.json", build_identity() | {
        "build_sha256": bundle_digest, "llvm_profdata_version": read_manifest(tools / "build.json")["llvm_profdata_version"],
        "profdata_sha256": file_digest(profdata), "shards": manifests,
    })


def verify_merged(tools, output):
    expected = build_identity() | {
        "build_sha256": verify_tools(tools),
        "llvm_profdata_version": read_manifest(tools / "build.json")["llvm_profdata_version"],
        "profdata_sha256": file_digest(output / "x265.profdata"),
    }
    manifest = read_manifest(output / "merged.json")
    if any(manifest.get(key) != value for key, value in expected.items()):
        raise ValueError("PGO merged profile does not match its manifest or tool build")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    for command in ("record-tools", "train", "merge", "verify-merged"):
        subcommand = commands.add_parser(command)
        subcommand.add_argument("tools", type=Path)
        if command == "train":
            subcommand.add_argument("depth", type=int)
        if command == "merge":
            subcommand.add_argument("shards", type=Path)
        if command != "record-tools":
            subcommand.add_argument("output", type=Path)
    args = parser.parse_args()
    if args.command == "record-tools":
        manifest = inspect_tools(args.tools)
        write_manifest(args.tools / "build.json", manifest)
        print(manifest["llvm_profdata_version"])
    elif args.command == "train":
        train(args.tools, args.depth, args.output)
    elif args.command == "merge":
        merge(args.tools, args.shards, args.output)
    else:
        verify_merged(args.tools, args.output)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, KeyError, subprocess.SubprocessError) as error:
        raise SystemExit(f"PGO training failed: {error}") from error
