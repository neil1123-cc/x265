"""Exercise the Windows CLI with Ctrl-C delivered to an isolated console."""

import argparse
import ctypes
from ctypes import wintypes
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time


SOURCE_ROOT = Path(__file__).resolve().parents[2]
OPTIONS = ["--preset", "ultrafast", "--pools", "none", "--frame-threads", "1", "--ctu", "16",
           "--bframes", "0", "--rc-lookahead", "0", "--no-progress"]
YUV = ["--input-res", "64x64", "--fps", "24", "--input-depth", "8"]
FRAME = bytes([64]) * 4096 + bytes([128]) * 2048
Y4M = b"YUV4MPEG2 W64 H64 F24:1 Ip A0:0 C420jpeg\n"
VPY_INIT_CASES = {
    "vpy-init-single": ("init", ["init"]),
    "vpy-evaluate-abr": ("evaluate", ["init", "api", "evaluate"]),
    "vpy-frame-single": ("frame", ["init", "api", "evaluate", "output", "frame"]),
    "vpy-parent-killed": ("evaluate", ["init", "api", "evaluate"]),
}


def wait_log(log, marker, child, seconds):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        if marker in log.read_bytes():
            return True
        if child.poll() is not None:
            return False
        time.sleep(0.02)
    return False


def raise_ctrl_c(child):
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.GetConsoleProcessList.argtypes = [ctypes.POINTER(wintypes.DWORD), wintypes.DWORD]
    kernel.GetConsoleProcessList.restype = wintypes.DWORD
    kernel.GenerateConsoleCtrlEvent.argtypes = [wintypes.DWORD, wintypes.DWORD]
    kernel.GenerateConsoleCtrlEvent.restype = wintypes.BOOL
    ids = (wintypes.DWORD * 8)()
    count = kernel.GetConsoleProcessList(ids, len(ids))
    if count != 2 or set(ids[:count]) != {os.getpid(), child.pid}:
        raise RuntimeError(f"refusing Ctrl-C outside isolated console ({count}, {ids[:count]})")
    if not kernel.GenerateConsoleCtrlEvent(0, 0):  # CTRL_C_EVENT for this private console
        raise ctypes.WinError(ctypes.get_last_error())


def open_vpy_worker(report, encoder):
    match = re.search(rb"^MOCK VS WORKER (\d+)\r?$", report.read_bytes(), re.MULTILINE)
    if not match or int(match[1]) == encoder.pid:
        raise RuntimeError("VapourSynth did not run in a separate worker")
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
    kernel.OpenProcess.restype = wintypes.HANDLE
    kernel.WaitForSingleObject.argtypes = [wintypes.HANDLE, wintypes.DWORD]
    kernel.WaitForSingleObject.restype = wintypes.DWORD
    kernel.CloseHandle.argtypes = [wintypes.HANDLE]
    kernel.CloseHandle.restype = wintypes.BOOL
    worker = kernel.OpenProcess(0x00100000, False, int(match[1]))  # SYNCHRONIZE
    if not worker:
        raise ctypes.WinError(ctypes.get_last_error())
    return kernel, worker


def run_case(exe, mock, name, case):
    uses_mock = name.startswith("vpy")
    stage, expected_stages = VPY_INIT_CASES.get(name, ("", []))
    during_parse = bool(stage) or "stream-header" in name or "skip" in name
    options = OPTIONS.copy()
    if name.startswith("yuv"):
        options += YUV
    elif name.startswith("y4m"):
        options += ["--y4m"]
    if "skip" in name:
        options += ["--seek", "1"]

    clip = f"[{mock.as_posix()}]://unused.vpy" if uses_mock else "-"
    old = {}
    if name.endswith("abr"):
        (case / "other.yuv").write_bytes(FRAME * 5)
        (case / "ladder.txt").write_text(
            f'[base:0:nil] {" ".join(options)} --input "{clip}" --bitrate 200 -o pass0.hevc\n'
            f'[other:0:nil] {" ".join(OPTIONS + YUV)} --input other.yuv --bitrate 150 -o pass1.hevc\n',
            encoding="utf-8",
        )
        args = ["--abr-ladder", "ladder.txt"]
        for index in range(2):
            path = case / f"pass{index}.hevc"
            old[path] = f"old output {index}".encode()
            path.write_bytes(old[path])
    else:
        args = [*options, "--input", clip, "-o", "single.hevc"]
        if not uses_mock:
            path = case / "single.hevc"
            old[path] = b"old single-pass output"
            path.write_bytes(old[path])

    gate = case / "complete.frame"
    report = case / "stderr.log"
    env = {**os.environ, "X265_INTERRUPT_GATE": str(gate), "X265_INTERRUPT_STAGE": stage}
    with report.open("wb") as stderr:
        child = subprocess.Popen([exe, *args], cwd=case, env=env,
                                 stdin=subprocess.DEVNULL if uses_mock else subprocess.PIPE,
                                 stdout=subprocess.DEVNULL, stderr=stderr)
    worker = None
    try:
        if not uses_mock:
            data = FRAME[:1024]
            if name.startswith("y4m"):
                if "stream-header" in name:
                    data = Y4M[:10]
                elif "frame-header" in name:
                    data = Y4M + b"FRA"
                else:
                    data = Y4M + b"FRAME\n" + data
            child.stdin.write(data)
            child.stdin.flush()

        ready = b"MOCK VS WAITING" if uses_mock else b"x265 [info]: tools:"
        if stage:
            ready = f"MOCK VS STAGE {stage}".encode()
        if (stage or not during_parse) and not wait_log(report, ready, child, 8):
            raise RuntimeError("never reached the input wait")
        if uses_mock:
            kernel, worker = open_vpy_worker(report, child)
            if not during_parse and not wait_log(report, b"x265 [info]: tools:", child, 8):
                raise RuntimeError("encoder never started with the asynchronous VPY frame blocked")
        if not stage:
            time.sleep(0.65 if during_parse else 0.4)
        if child.poll() is not None:
            raise RuntimeError("exited before Ctrl-C")
        if name == "vpy-parent-killed":
            child.kill()
        else:
            raise_ctrl_c(child)

        result = child.wait(timeout=5)
        if name != "vpy-parent-killed" and result != 4:
            raise RuntimeError(f"expected exit 4, got {child.returncode}")
        if worker and kernel.WaitForSingleObject(worker, 2000) != 0:
            raise RuntimeError("the VPY worker survived its encoder")
        log = report.read_bytes()
        if stage:
            prefix = b"MOCK VS STAGE "
            visited = [line[len(prefix):].decode() for line in log.splitlines() if line.startswith(prefix)]
            if visited != expected_stages:
                raise RuntimeError(f"unexpected VPY stages after interruption: {visited}")
        elif uses_mock and b"MOCK VS COMPLETED" in log:
            raise RuntimeError("the permanently blocked VPY callback unexpectedly completed")
        if gate.exists():
            raise RuntimeError("the test unexpectedly unblocked the VPY input")
        if any(message in log for message in (b"truncated", b"read failed", b"frame header missing")):
            raise RuntimeError("a stopped pipe was reported as truncated")
        for path, content in old.items():
            if path.read_bytes() != content:
                raise RuntimeError(f"old output changed ({path.name})")
        if old:
            allowed = {"ladder.txt", "stderr.log", "complete.frame", "other.yuv", ".x265-abr.lock",
                       *(path.name for path in old)}
            if {path.name for path in case.iterdir()} - allowed:
                raise RuntimeError("CLI left a staged output or recovery record")
    except Exception as error:
        raise RuntimeError(f"{name}: {error}\n{report.read_text(errors='replace')}") from error
    finally:
        if child.poll() is None:
            child.kill()
            child.wait()
        if child.stdin is not None:
            child.stdin.close()
        if worker:
            kernel.CloseHandle(worker)


def private_console(args):
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    handler_type = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.DWORD)
    kernel.SetConsoleCtrlHandler.argtypes = [handler_type, wintypes.BOOL]
    kernel.SetConsoleCtrlHandler.restype = wintypes.BOOL
    handler = handler_type(lambda _kind: True)
    if not kernel.SetConsoleCtrlHandler(handler, True):
        raise ctypes.WinError(ctypes.get_last_error())
    # MSYS2 can pass an inherited Ctrl-C ignore flag into this private console.
    if not kernel.SetConsoleCtrlHandler(handler_type(), False):
        raise ctypes.WinError(ctypes.get_last_error())
    run_case(args.exe, args.vpy_mock, args.private_case, args.work_dir)


def run_in_private_console(command):
    startup = subprocess.STARTUPINFO()
    startup.dwFlags |= subprocess.STARTF_USESHOWWINDOW
    startup.wShowWindow = subprocess.SW_HIDE
    runner = subprocess.Popen(command, creationflags=subprocess.CREATE_NEW_CONSOLE,
                              startupinfo=startup, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    try:
        output, _ = runner.communicate(timeout=45)
    except subprocess.TimeoutExpired as error:
        # Kill this test runner and its encoder while the runner PID is still live.
        if runner.poll() is None:
            subprocess.run([Path(os.environ["SystemRoot"]) / "System32" / "taskkill.exe",
                            "/PID", str(runner.pid), "/T", "/F"], creationflags=subprocess.CREATE_NO_WINDOW,
                           capture_output=True, timeout=5)
        output, _ = runner.communicate(timeout=5)
        return False, (output or error.output or b"") + b"\nprivate console timed out\n"
    return runner.returncode == 0, output


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("--vpy-mock", type=Path)
    parser.add_argument("--work-dir", type=Path, default=SOURCE_ROOT / ".tmp-console-interrupt")
    parser.add_argument("--case", action="append", help="select a named case for local diagnosis")
    parser.add_argument("--private-case", help=argparse.SUPPRESS)
    args = parser.parse_args()
    if os.name != "nt":
        parser.error("requires a Windows console")
    if args.private_case:
        private_console(args)
        return

    args.work_dir.mkdir(parents=True, exist_ok=True)
    cases = args.case or ["yuv-payload-single", "yuv-skip-single", "y4m-stream-header-single",
                         "y4m-frame-header-single", "y4m-payload-single", "y4m-skip-single", "yuv-payload-abr"]
    if not args.case and args.vpy_mock:
        cases += ["vpy-single", "vpy-abr", *VPY_INIT_CASES]
    work_dir = args.work_dir.resolve()
    with tempfile.NamedTemporaryFile(prefix="summary-", suffix=".log", dir=work_dir, delete=False) as summary, \
            tempfile.TemporaryDirectory(prefix="interrupt-", dir=work_dir) as temp:
        for case in cases:
            case_dir = Path(temp) / case
            case_dir.mkdir()
            command = [sys.executable, __file__, str(args.exe.resolve()), "--private-case", case,
                       "--work-dir", str(case_dir)]
            if args.vpy_mock:
                command += ["--vpy-mock", str(args.vpy_mock.resolve())]
            passed, output = run_in_private_console(command)
            expected = "worker reaped" if case == "vpy-parent-killed" else "exit 4"
            result = f"{case}: {expected if passed else 'FAILED'}"
            summary.write(result.encode("utf-8") + b"\n" + output)
            summary.flush()
            if not passed:
                print(output.decode("utf-8", errors="replace"), file=sys.stderr, end="")
                raise SystemExit(f"{result}, see {summary.name}")
            print(result, flush=True)


if __name__ == "__main__":
    main()
