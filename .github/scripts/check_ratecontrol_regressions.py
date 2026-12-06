"""Exercise two-pass stats, scenecut masking, and zonefile changes through the CLI."""

import argparse
from array import array
import csv
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory


WIDTH, HEIGHT, FPS, CUT, FRAMES = 128, 96, 25, 18, 36
STAT_ORDER = re.compile(rb"\bin:(\d+) out:(\d+)")
STAT_ENTRY = re.compile(rb"\bin:(\d+) out:(\d+) type:([A-Za-z]).*?\bsc:(\d+)")


def make_input(path):
    with path.open("wb") as stream:
        chroma = (array("H", [512]) * (WIDTH * HEIGHT // 2)).tobytes()
        for n in range(FRAMES):
            if n < CUT:
                luma = array("H", (128 + 9 * ((x // 3 + y // 7 + n) % 21) +
                                   150 * (((x + n * 2) // 12 + y // 12) % 2)
                                   for y in range(HEIGHT) for x in range(WIDTH)))
            else:
                luma = array("H", (470 + 9 * ((x // 7 + y // 3 - n) % 21) +
                                   150 * ((x // 10 + (y + n * 2) // 10) % 2)
                                   for y in range(HEIGHT) for x in range(WIDTH)))
            stream.write(luma.tobytes())
            stream.write(chroma)


def encode(exe, work, name, frames, bframes, pass_number, stats, *opts, error=None,
           fps=FPS, lookahead=18, threads=1, pools="none", csv_index="POC", pipe=False, output_frames=None):
    args = [str(exe), "--input", "-" if pipe else "input.yuv", "--input-res", f"{WIDTH}x{HEIGHT}",
            "--input-depth", "10", "--input-csp", "i420", "--fps", str(fps),
            *([] if pipe else ["--frames", str(frames)]), "--preset", "fast", "--pools", pools, "--frame-threads", str(threads),
            "--rc-lookahead", str(lookahead), "--keyint", "96", "--min-keyint", "1", "--bframes", str(bframes),
            "--no-cutree", "--aq-mode", "0", "--bitrate", "160", "--no-info", "--no-progress",
            "--csv", f"{name}.csv", "--csv-log-level", "1", "-o", f"{name}.hevc",
            "--pass", str(pass_number), "--stats", stats, *opts]
    result = subprocess.run(args, cwd=work, capture_output=True, timeout=30,
                            input=(work / "input.yuv").read_bytes() if pipe else None)
    if error is not None:
        assert 0 < result.returncode < 128 and error in result.stderr, (name, result.returncode, result.stderr)
        return
    assert result.returncode == 0, (name, result.returncode, result.stderr)
    with (work / f"{name}.csv").open(newline="", encoding="utf-8", errors="replace") as stream:
        qps = {int(row[csv_index]): float(row["QP"]) for row in csv.DictReader(stream, skipinitialspace=True)
               if (row[csv_index] or "").strip().isdigit()}
    assert len(qps) == (frames if output_frames is None else output_frames), (name, qps)
    return qps


def masking(deltas, milliseconds=40):
    return ",".join(f"{milliseconds},{delta},{delta}" for delta in deltas)


def check_masking(exe, work):
    no_cut = "no-cut.stats"
    encode(exe, work, "no-cut-first", CUT, 0, 1, no_cut)
    flags = [flag for _, _, _, flag in STAT_ENTRY.findall((work / no_cut).read_bytes())]
    assert flags == [b"0"] * CUT
    encode(exe, work, "no-cut-off", CUT, 0, 2, no_cut)
    encode(exe, work, "no-cut-forward", CUT, 0, 2, no_cut, "--scenecut-aware-qp", "1",
           "--masking-strength", masking([10, 8, 6, 4, 2, 1]))
    assert (work / "no-cut-off.hevc").read_bytes() == (work / "no-cut-forward.hevc").read_bytes(), \
        "forward masking changed the stream without a scene cut"

    cut = "cut.stats"
    encode(exe, work, "cut-first", FRAMES, 0, 1, cut)
    assert [int(poc) for poc, _, _, flag in STAT_ENTRY.findall((work / cut).read_bytes()) if flag != b"0"] == [CUT]
    base = encode(exe, work, "cut-off", FRAMES, 0, 2, cut)
    masked = encode(exe, work, "cut-backward", FRAMES, 0, 2, cut, "--scenecut-aware-qp", "2",
                    "--masking-strength", masking([10, 8, 6, 4, 2, 1]))
    assert masked[CUT - 7] == base[CUT - 7], "backward masking changed a frame outside the window"
    assert 0.6 <= masked[CUT - 6] - base[CUT - 6] <= 0.8, "the farthest frame must use the sixth window"
    assert masked[CUT - 1] - base[CUT - 1] > 6, "the closest frame must use the first window"

    encode(exe, work, "truncated-off", CUT, 0, 2, cut)
    encode(exe, work, "truncated-backward", CUT, 0, 2, cut, "--scenecut-aware-qp", "2",
           "--masking-strength", masking([10, 8, 6, 4, 2, 1]))
    assert (work / "truncated-off.hevc").read_bytes() == (work / "truncated-backward.hevc").read_bytes(), \
        "backward masking used a scene cut beyond the truncated encode"

    encode(exe, work, "pipe-off", FRAMES, 0, 2, cut, pipe=True)
    encode(exe, work, "pipe-backward", FRAMES, 0, 2, cut, "--scenecut-aware-qp", "2",
           "--masking-strength", masking([10, 8, 6, 4, 2, 1]), pipe=True)
    assert (work / "pipe-off.hevc").read_bytes() != (work / "pipe-backward.hevc").read_bytes(), \
        "backward masking must still use a scene cut present in input of unknown length"

    with (work / "input.yuv").open("r+b") as stream:
        stream.truncate(CUT * WIDTH * HEIGHT * 3)
    try:
        encode(exe, work, "pipe-truncated-off", CUT, 0, 2, cut, pipe=True)
        encode(exe, work, "pipe-truncated-backward", CUT, 0, 2, cut, "--scenecut-aware-qp", "2",
               "--masking-strength", masking([10, 8, 6, 4, 2, 1]), pipe=True)
        assert (work / "pipe-truncated-off.hevc").read_bytes() == (work / "pipe-truncated-backward.hevc").read_bytes(), \
            "backward masking used a scene cut beyond the end of input of unknown length"
    finally:
        make_input(work / "input.yuv")


def check_fractional_masking(exe, work):
    stats = "fractional.stats"
    fps = "24000/1001"
    encode(exe, work, "fractional-first", FRAMES, 0, 1, stats, fps=fps)
    flags = STAT_ENTRY.findall((work / stats).read_bytes())
    assert [int(poc) for poc, _, _, flag in flags if flag != b"0"] == [CUT]
    base = encode(exe, work, "fractional-off", FRAMES, 0, 2, stats, fps=fps)
    for mode, step in [("1", 1), ("2", -1)]:
        masked = encode(exe, work, f"fractional-{mode}", FRAMES, 0, 2, stats,
                        "--scenecut-aware-qp", mode,
                        "--masking-strength", masking([10, 8, 6, 4, 2, 1], 20), fps=fps)
        first = masked[CUT + step] - base[CUT + step]
        second = masked[CUT + 2 * step] - base[CUT + 2 * step]
        assert 5.2 <= first <= 6.0 and 2.2 <= second <= 3.4, (mode, first, second)


def check_reordered_masking(exe, work):
    stats = "mask-b3.stats"
    strength = masking([10, 8, 6, 4, 2, 1])
    encode(exe, work, "mask-b3-first", FRAMES, 3, 1, stats, "--b-adapt", "0", lookahead=6)
    entries = STAT_ENTRY.findall((work / stats).read_bytes())
    assert [int(poc) for poc, _, _, flag in entries if flag != b"0"] == [CUT]
    types = {int(poc): pic for poc, _, pic, _ in entries}
    assert types[CUT - 4] == types[CUT + 2] == b"B"
    assert types[CUT - 3] == types[CUT + 1] == b"b"

    for threads in (1, 3):
        case = f"mask-b3-{threads}"
        options = dict(lookahead=6, threads=threads, pools="2")
        base = encode(exe, work, f"{case}-off", FRAMES, 3, 2, stats, **options)
        both = encode(exe, work, f"{case}-both", FRAMES, 3, 2, stats,
                      "--scenecut-aware-qp", "3", "--masking-strength", f"{strength},{strength}", **options)
        edge = both[CUT - 6] - base[CUT - 6]
        assert 0.6 <= edge <= 0.8, (case, edge)
        assert both[CUT - 4] - base[CUT - 4] > 6, case
        assert both[CUT - 3] - base[CUT - 3] > 10, case
        assert both[CUT + 2] - base[CUT + 2] > 9, case
        assert both[CUT + 1] - base[CUT + 1] > 17, case


def check_stats(exe, work, case, *options):
    stats = f"{case}.stats"
    encode(exe, work, f"{case}-first", FRAMES, 3, 1, stats, *options)
    original = (work / stats).read_bytes()
    entries = STAT_ORDER.findall(original)
    assert len(entries) == FRAMES and any(poc != order for poc, order in entries)
    assert (b" deltapoc:" in original) == ("--multi-pass-opt-rps" in options)
    encode(exe, work, f"{case}-valid", FRAMES, 3, 2, stats, *options)

    for field, poc, order, error in [("in", 34, 35, b"duplicate frame number"),
                                     ("out", 35, 34, b"duplicate encode order")]:
        fixture = f"{case}-duplicate-{field}.stats"
        prefix = b"in:35 out:35 "
        assert original.count(prefix) == 1
        (work / fixture).write_bytes(original.replace(prefix, f"in:{poc} out:{order} ".encode("ascii")))
        encode(exe, work, f"{case}-duplicate-{field}", FRAMES, 3, 2, fixture, *options, error=error)


def check_zonefile(exe, work):
    (work / "zones.txt").write_text("0 --qp 17\n12 --qp 29\n24 --qp 41\n", encoding="ascii")
    expected = [17] * 12 + [29] * 12 + [41] * 12
    for mode, extra in [("reset", []), ("keep", ["--no-zonefile-rc-init"])]:
        args = [str(exe), "--input", "input.yuv", "--input-res", f"{WIDTH}x{HEIGHT}",
                "--input-depth", "10", "--fps", str(FPS), "--frames", str(FRAMES),
                "--preset", "ultrafast", "--pools", "none", "--frame-threads", "3",
                "--rc-lookahead", "4", "--bframes", "0", "--keyint", "100", "--no-scenecut",
                "--qp", "23", "--ipratio", "1", "--pbratio", "1", "--no-progress",
                "--zonefile", "zones.txt", "--csv", f"zones-{mode}.csv", "--csv-log-level", "1",
                "-o", f"zones-{mode}.hevc", *extra]
        result = subprocess.run(args, cwd=work, capture_output=True, timeout=30)
        assert result.returncode == 0, (mode, result.returncode, result.stderr)
        with (work / f"zones-{mode}.csv").open(newline="", encoding="utf-8", errors="replace") as stream:
            qps = [float(row["QP"]) for row in csv.DictReader(stream, skipinitialspace=True)
                   if (row["Encode Order"] or "").strip().isdigit()]
        assert qps == expected, (mode, qps)


def check_two_pass_zonefile(exe, work):
    zones = work / "zones-abr.txt"
    common = ["--zonefile", "zones-abr.txt", "--no-open-gop", "--no-scenecut", "--slow-firstpass",
              "--b-adapt", "0", "--aq-mode", "2", "--cutree", "--bitrate", "120", "--level-idc", "2"]
    for mode, extra in [("reset", []), ("keep", ["--no-zonefile-rc-init"])]:
        case = f"zones-abr-{mode}"
        stats = f"{case}.stats"
        execution = dict(lookahead=12, threads=3, pools="2", csv_index="Encode Order")
        zones.write_text("0 --bitrate 120\n12 --bitrate 120\n24 --bitrate 120\n", encoding="ascii")
        encode(exe, work, f"{case}-first", FRAMES, 3, 1, stats, *common, *extra, **execution)
        entries = STAT_ORDER.findall((work / stats).read_bytes())
        assert len(entries) == FRAMES and any(poc != order for poc, order in entries)
        assert (work / f"{stats}.cutree").stat().st_size > 0
        base = encode(exe, work, f"{case}-second", FRAMES, 3, 2, stats, *common, *extra, **execution)
        zones.write_text("0 --bitrate 120\n12 --bitrate 220\n24 --bitrate 340\n", encoding="ascii")
        varied = encode(exe, work, f"{case}-varied", FRAMES, 3, 2, stats, *common, *extra, **execution)
        for start in (12, 24):
            region = range(start, start + 12)
            assert sum(varied[i] for i in region) < sum(base[i] for i in region), (case, start, base, varied)

    zones.write_text("0 --bitrate 120\n12 --bitrate 220\n30 --bitrate 340\n", encoding="ascii")
    for mode, extra in [("plain", []), ("rps", ["--multi-pass-opt-rps"])]:
        stats = f"zones-short-{mode}.stats"
        encode(exe, work, f"zones-short-{mode}-first", 24, 3, 1, stats, *common, *extra, **execution)
        encode(exe, work, f"zones-short-{mode}-second", FRAMES, 3, 2, stats, *common, *extra,
               **execution, pipe=True, error=b"2nd pass has more frames than 1st pass (24)")


def check_stats_publish(exe, work):
    stats = work / "protected.stats"
    cutree = stats.with_suffix(".stats.cutree")
    options = ("--aq-mode", "2", "--cutree")
    old_stats = b"old text statistics\n"
    old_cutree = b"old CU-tree statistics\n"
    stats.write_bytes(old_stats)
    cutree.write_bytes(old_cutree)

    orphan = work / ".x265-stats-orphan"
    orphan.mkdir()
    orphaned_stats = orphan / "protected.stats.temp"
    orphaned_stats.write_bytes(old_stats)
    old_staging = set(work.glob(".x265-stats-*"))

    stats.unlink()
    stats.mkdir()
    encode(exe, work, "stats-target-is-directory", FRAMES, 3, 1, stats.name, *options,
           error=b"must be a regular file")
    assert stats.is_dir() and cutree.read_bytes() == old_cutree
    assert set(work.glob(".x265-stats-*")) == old_staging
    stats.rmdir()
    stats.write_bytes(old_stats)

    encode(exe, work, "stats-publish-success", FRAMES, 3, 1, stats.name, *options)
    assert stats.read_bytes() != old_stats and cutree.read_bytes() != old_cutree
    assert set(work.glob(".x265-stats-*")) == old_staging
    assert orphaned_stats.read_bytes() == old_stats
    encode(exe, work, "stats-publish-reopen", FRAMES, 3, 2, stats.name, *options)

    chunk_stats = "chunk.stats"
    encode(exe, work, "stats-chunk", FRAMES, 3, 1, chunk_stats, *options,
           "--chunk-start", "2", "--chunk-end", "12", "--no-open-gop", output_frames=11)
    assert len(STAT_ENTRY.findall((work / chunk_stats).read_bytes())) == 12

    stats_without_cutree = "optional-cutree.stats"
    encode(exe, work, "stats-without-cutree", FRAMES, 0, 1, stats_without_cutree, *options, lookahead=0)
    assert len(STAT_ENTRY.findall((work / stats_without_cutree).read_bytes())) == FRAMES
    assert not (work / f"{stats_without_cutree}.cutree").exists()
    assert set(work.glob(".x265-stats-*")) == old_staging


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--encoder", type=Path, required=True)
    args = parser.parse_args()
    if sys.byteorder != "little":
        parser.error("the raw 10-bit fixture requires a little-endian host")
    with TemporaryDirectory(prefix=".tmp-x265-ratecontrol-", dir=Path.cwd()) as temp_dir:
        work = Path(temp_dir)
        make_input(work / "input.yuv")
        exe = args.encoder.resolve(strict=True)
        check_stats(exe, work, "stats")
        check_stats(exe, work, "stats-rps", "--multi-pass-opt-rps")
        check_masking(exe, work)
        check_fractional_masking(exe, work)
        check_reordered_masking(exe, work)
        check_zonefile(exe, work)
        check_two_pass_zonefile(exe, work)
        check_stats_publish(exe, work)
    print("rate control regressions passed")


if __name__ == "__main__":
    main()
