"""Verify that the POSIX CLI can stop a blocked VapourSynth worker."""

import argparse
import os
from pathlib import Path
import re
import signal
import subprocess
import tempfile
import time


OPTIONS = ["--preset", "ultrafast", "--pools", "none", "--frame-threads", "1",
           "--ctu", "16", "--bframes", "0", "--rc-lookahead", "4", "--no-progress",
           "--frames", "8"]
FRAME = bytes([64]) * 4096 + bytes([128]) * 2048
RAW_OPTIONS = ["--input-res", "64x64", "--fps", "24/1", "--input-depth", "8"]


def wait_for(predicate, seconds):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        result = predicate()
        if result:
            return result
        time.sleep(0.02)
    raise RuntimeError("timed out waiting for the VapourSynth process")


def worker_stopped(pid):
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return True
    # A container's PID 1 may not immediately reap a worker orphan.
    proc = Path("/proc") / str(pid) / "stat"
    try:
        return proc.read_text().rsplit(")", 1)[1].split()[0] == "Z"
    except FileNotFoundError:
        return not proc.parent.exists() and Path("/proc/self/stat").exists()


def run_case(exe, clip, case, stage, forced=False, worker_crash=False):
    case.mkdir()
    gate = case / "blocked"
    report = case / "stderr.log"
    env = {**os.environ, "X265_INTERRUPT_GATE": str(gate),
           "X265_INTERRUPT_STAGE": stage if stage != "async" else ""}
    holder_gate = case / "release-holder"
    if worker_crash:
        env["X265_INTERRUPT_HOLDER_GATE"] = str(holder_gate)
    stats = ["--bitrate", "200", "--pass", "1", "--stats", "result.stats", "--cutree"]
    original = {"result.hevc": b"old stream", "result.stats": b"old stats",
                "result.stats.cutree": b"old cutree"}
    if stage == "async":
        (case / "other.yuv").write_bytes(FRAME * 8)
        (case / "ladder.txt").write_text(
            f'[base:0:nil] {" ".join(OPTIONS + stats)} --input "{clip}" -o result.hevc\n'
            f'[other:0:nil] {" ".join(OPTIONS + RAW_OPTIONS)} --input other.yuv --bitrate 150 -o sibling.hevc\n',
            encoding="utf-8",
        )
        original["sibling.hevc"] = b"old sibling stream"
        args = ["--abr-ladder", "ladder.txt"]
    else:
        args = [*OPTIONS, *stats, "--input", clip, "-o", "result.hevc"]
    for name, content in original.items():
        (case / name).write_bytes(content)
    baseline = {path.name for path in case.iterdir()} | {"stderr.log", ".x265-abr.lock"}
    with report.open("wb") as error_log:
        encoder = subprocess.Popen([exe, *args], cwd=case, env=env, stdin=subprocess.DEVNULL,
                                   stdout=subprocess.DEVNULL, stderr=error_log, start_new_session=True)
    worker = None
    holder = None
    try:
        def reached_stage():
            log = report.read_bytes()
            async_marker = b"MOCK VS PIPE HOLDER " if worker_crash else b"MOCK VS WAITING"
            marker = (async_marker if stage == "async"
                      else f"MOCK VS STAGE {stage}".encode())
            match = re.search(rb"^MOCK VS WORKER (\d+)$", log, re.MULTILINE)
            if match and marker in log and (stage != "async" or b"x265 [info]: tools:" in log):
                return int(match[1])
            if encoder.poll() is not None:
                raise RuntimeError(f"encoder exited before reaching {stage}")
            return None

        worker = wait_for(reached_stage, 8)
        if worker == encoder.pid or os.getpgid(worker) != encoder.pid:
            raise RuntimeError("the mock did not run in the encoder's worker process")
        if worker_crash:
            holder = int(re.search(rb"^MOCK VS PIPE HOLDER (\d+)$", report.read_bytes(), re.MULTILINE)[1])
            if os.getpgid(holder) != encoder.pid:
                raise RuntimeError("the pipe holder did not belong to this test")
            gate.touch()
        else:
            encoder.send_signal(signal.SIGKILL if forced else signal.SIGINT)
        exit_code = encoder.wait(timeout=3 if worker_crash else 5)
        expected = -signal.SIGKILL if forced else 4
        if exit_code != expected:
            raise RuntimeError(f"encoder exit {exit_code}, expected {expected}")
        wait_for(lambda: worker_stopped(worker), 3)
        if (not worker_crash and gate.exists()) or b"MOCK VS COMPLETED" in report.read_bytes():
            raise RuntimeError("the blocked operation unexpectedly completed")
        if holder is not None:
            if worker_stopped(holder):
                raise RuntimeError("the descendant stopped before the encoder did")
            gate.unlink()
        for name, content in original.items():
            if (case / name).read_bytes() != content:
                raise RuntimeError(f"{name} changed after interruption")
        if {path.name for path in case.iterdir()} - baseline:
            raise RuntimeError("staged output or recovery record remained after interruption")
    except (RuntimeError, subprocess.TimeoutExpired) as error:
        raise RuntimeError(f"{case.name}: {error}\n{report.read_text(errors='replace')}") from error
    finally:
        if holder is not None:
            holder_gate.touch()
        if encoder.poll() is None or worker and not worker_stopped(worker):
            try:
                os.killpg(encoder.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
        encoder.wait(timeout=5)
        if holder is not None:
            wait_for(lambda: worker_stopped(holder), 3)
    print(f"{case.name}: exit {exit_code}, worker stopped, old bytes retained")


def compare_stdout(exe, clip, case):
    case.mkdir()
    gate = case / "unblocked"
    gate.touch()
    env = {**os.environ, "X265_INTERRUPT_GATE": str(gate), "X265_INTERRUPT_STAGE": ""}
    raw = case / "same.yuv"
    raw.write_bytes(FRAME * 8)
    common = [exe, *OPTIONS, "-o", "-"]
    reference = subprocess.run([*common, *RAW_OPTIONS, "--input", raw], cwd=case, capture_output=True,
                               check=True, timeout=15)
    result = subprocess.run([*common, "--input", clip], cwd=case, env=env, capture_output=True,
                            check=True, timeout=15)
    if not result.stdout or result.stdout != reference.stdout or b"encoded 8 frames" not in result.stderr:
        raise RuntimeError(f"VPY stdout differs from the eight-frame raw reference\n{result.stderr!r}")
    print("stdout: VPY and raw reference match after eight frames")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("mock", type=Path)
    parser.add_argument("--work-dir", type=Path, default=Path(".tmp-vpy-process-posix"))
    args = parser.parse_args()
    if os.name != "posix":
        parser.error("requires POSIX process signals")
    args.work_dir.mkdir(parents=True, exist_ok=True)
    exe = args.exe.resolve()
    clip = f"[{args.mock.resolve()}]://unused.vpy"
    with tempfile.TemporaryDirectory(prefix="vpy-", dir=args.work_dir.resolve()) as temp:
        folder = Path(temp)
        for stage in ("init", "evaluate", "frame", "async"):
            run_case(exe, clip, folder / stage, stage)
        run_case(exe, clip, folder / "parent-killed", "evaluate", forced=True)
        run_case(exe, clip, folder / "worker-crashed", "async", worker_crash=True)
        compare_stdout(exe, clip, folder / "stdout")


if __name__ == "__main__":
    main()
