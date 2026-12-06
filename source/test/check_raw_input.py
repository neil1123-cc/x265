"""Verify raw file and fragmented pipe input through the CLI."""

import argparse
from pathlib import Path
import subprocess
import tempfile
import threading
import time


OPTIONS = ["--preset", "ultrafast", "--pools", "none", "--frame-threads", "1",
           "--ctu", "16", "--bframes", "0", "--rc-lookahead", "0", "--no-info", "--no-progress"]
YUV = ["--input-res", "64x64", "--fps", "24", "--input-depth", "8"]
Y4M = b"YUV4MPEG2 W64 H64 F24:1 Ip A0:0 C420\n"
FRAMES = [bytes([level]) * 4096 + bytes([128]) * 2048 for level in (32, 96, 160)]


def encode(exe, directory, kind, name, input_name, data=None, seek=0, frames=0):
    output = directory / f"{name}.hevc"
    report = directory / f"{name}.log"
    raw_options = YUV if kind == "yuv" else ["--y4m"]
    command = [exe, *OPTIONS, *raw_options, "--seek", str(seek), "--frames", str(frames),
               "--input", input_name, "-o", output]
    with report.open("wb") as error_log:
        with subprocess.Popen(command, cwd=directory, stdout=subprocess.DEVNULL,
                              stderr=error_log, stdin=subprocess.PIPE if data is not None
                              else subprocess.DEVNULL, bufsize=0) as child:
            if data is not None:
                # Split the stream and frame headers as well as the payload.
                def write():
                    try:
                        with child.stdin as pipe:
                            offsets = (0, 9, len(Y4M) + 3, 512, len(data))
                            for start, end in zip(offsets, offsets[1:]):
                                pending = memoryview(data)[start:end]
                                while pending:
                                    pending = pending[pipe.write(pending):]
                                if end < len(data):
                                    time.sleep(0.03)
                    except BrokenPipeError:
                        pass

                writer = threading.Thread(target=write)
                writer.start()
            try:
                child.wait(timeout=15)
            finally:
                if child.poll() is None:
                    child.kill()
                    child.wait()
                if data is not None:
                    writer.join()
    return child.returncode, output.read_bytes() if output.exists() else b"", report.read_bytes()


def check(exe, directory, kind):
    prefix = Y4M if kind == "y4m" else b""
    header = b"FRAME\n" if kind == "y4m" else b""
    clip = directory / f"clip.{kind}"
    for seek in (0, 1):
        frame_header = b"FRAME Xtest=1\n" if kind == "y4m" and not seek else header
        data = prefix + b"".join(frame_header + frame for frame in FRAMES)
        clip.write_bytes(data)
        file_ret, file_stream, file_log = encode(exe, directory, kind, f"file-{seek}", clip, seek=seek)
        pipe_ret, pipe_stream, pipe_log = encode(exe, directory, kind, f"pipe-{seek}", "-", data, seek)
        if file_ret or pipe_ret or not file_stream or pipe_stream != file_stream:
            raise RuntimeError(f"{kind}, seek={seek}: file and pipe output differ\n{file_log!r}\n{pipe_log!r}")

    ret, _, log = encode(exe, directory, kind, "truncated", "-", prefix + header + FRAMES[0][:-1])
    if not ret or b"frame payload truncated" not in log:
        raise RuntimeError(f"{kind}: wanted a truncated input error, got exit {ret}\n{log!r}")

    limited = prefix + header + FRAMES[0]
    clip.write_bytes(limited)
    file_ret, file_stream, file_log = encode(exe, directory, kind, "limited-file", clip, frames=1)
    pipe_ret, pipe_stream, pipe_log = encode(
        exe, directory, kind, "limited-pipe", "-", limited + header + FRAMES[1][:-1], frames=1)
    if file_ret or pipe_ret or not file_stream or pipe_stream != file_stream:
        raise RuntimeError(f"{kind}: limited input differs with an unused partial frame\n{file_log!r}\n{pipe_log!r}")

    if kind == "y4m":
        for name, data, diagnostic in (
            ("stream-header", Y4M[:-1], b"stream header truncated"),
            ("frame-header", Y4M + b"FRA", b"frame header truncated"),
            ("frame-header-token", Y4M + b"FRAME Xtest=1", b"frame header truncated"),
            ("overflow-width", Y4M.replace(b"W64", b"W2147483648"), b"header value exceeds"),
            ("overflow-framerate", Y4M.replace(b"F24:1", b"F2147483648:2147483648"), b"header value exceeds"),
            ("overflow-length", Y4M.replace(b" C420", b" C420 XLENGTH=2147483648"), b"header value exceeds"),
            ("zero-framerate-denominator", Y4M.replace(b"F24:1", b"F24:0"), b"unable to open input"),
        ):
            ret, _, log = encode(exe, directory, kind, name, "-", data)
            if not ret or diagnostic not in log:
                raise RuntimeError(f"{name}: wanted {diagnostic!r}, got exit {ret}\n{log!r}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("encoder", type=Path)
    parser.add_argument("--work-dir", type=Path, default=Path(__file__).resolve().parents[2] / ".tmp-raw-input")
    args = parser.parse_args()
    args.work_dir.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="raw-", dir=args.work_dir.resolve()) as temp:
        for kind in ("yuv", "y4m"):
            directory = Path(temp) / kind
            directory.mkdir()
            check(args.encoder.resolve(), directory, kind)
            print(f"{kind}: pipe output and seek match file input, true truncation rejected")


if __name__ == "__main__":
    main()
