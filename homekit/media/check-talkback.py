"""Model the negotiated Opus return path with real FFmpeg and a mock speaker."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
import shutil
FF_DIR = os.environ.get("NEST_FFMPEG_DIR")
FF_BIN = str(Path(FF_DIR) / "ffmpeg") if FF_DIR else (shutil.which("ffmpeg") or "ffmpeg")


def ffmpeg(*args, data=None):
    env = dict(os.environ)
    lib_dir = os.environ.get("NEST_FFMPEG_LIB_DIR") or FF_DIR
    if lib_dir:
        env["DYLD_LIBRARY_PATH"] = lib_dir
    return subprocess.run([FF_BIN, "-v", "error", *args, "-"], input=data,
                          stdout=subprocess.PIPE, check=True, env=env).stdout


def main():
    opus = ffmpeg("-f", "lavfi", "-i", "sine=frequency=880:sample_rate=16000",
                  "-t", "0.4", "-c:a", "libopus", "-b:a", "24k", "-f", "ogg")
    mulaw = ffmpeg("-f", "ogg", "-i", "-", "-f", "mulaw", "-acodec", "pcm_mulaw",
                   "-ar", "8000", "-ac", "1", data=opus)
    assert len(mulaw) == 3200 and len(set(mulaw)) > 30
    with tempfile.TemporaryDirectory() as temp:
        fixture = Path(temp) / "speaker"
        dead_strip = "-Wl,-dead_strip" if sys.platform == "darwin" else "-Wl,--gc-sections"
        subprocess.run(["clang", "-std=gnu99", "-O1", "-ffunction-sections",
                        "-fsanitize=address,undefined", dead_strip,
                        str(HERE / "talkback.c"), str(HERE / "talkback_fixture.c"),
                        "-o", str(fixture)], check=True)
        observed = subprocess.check_output([str(fixture)], input=mulaw)
    assert observed == mulaw
    print("PASS synthetic Opus to PCMU, 20 RTP frames, original Camera speaker receiver bytes match")


if __name__ == "__main__":
    main()
