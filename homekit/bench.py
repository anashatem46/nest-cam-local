"""Mac synthetic codec costs and fragmented MP4 structural checks only."""
import resource
import subprocess
import struct
import tempfile
from pathlib import Path


def ff(*args, data=None):
    return subprocess.run(["ffmpeg", "-v", "error", "-nostdin", *args],
                          input=data, stdout=subprocess.PIPE, check=True).stdout


def cpu():
    r = resource.getrusage(resource.RUSAGE_CHILDREN)
    return r.ru_utime + r.ru_stime


def boxes(data):
    offset = 0
    while offset < len(data):
        size, kind = struct.unpack_from(">I4s", data, offset)
        assert 8 <= size <= len(data) - offset
        yield kind
        offset += size


pcm = ff("-f", "lavfi", "-i", "sine=frequency=660:sample_rate=8000:duration=60",
         "-f", "mulaw", "-")
assert len(pcm) == 480000
for codec, opts, mux in [
    ("libopus", ["-frame_duration", "20"], "ogg"),
    ("aac", ["-profile:a", "aac_low"], "adts"),
]:
    t = cpu()
    compressed = ff("-f", "mulaw", "-ar", "8000", "-ac", "1", "-i", "-",
                    "-ar", "16000", "-c:a", codec, "-b:a", "24k", *opts, "-f", mux, "-", data=pcm)
    encoded = cpu() - t
    t = cpu()
    back = ff("-i", "-", "-ar", "8000", "-ac", "1", "-f", "mulaw", "-", data=compressed)
    decoded = cpu() - t
    assert abs(len(back)-len(pcm)) <= 2048
    print(f"{codec} 60s bytes={len(compressed)} encode CPU={encoded:.3f}s decode CPU={decoded:.3f}s")
with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp) / "fragmented.mp4"
    ff("-f", "lavfi", "-i", "testsrc2=size=1280x720:rate=30:duration=6",
       "-f", "lavfi", "-i", "sine=sample_rate=16000:duration=6",
       "-c:v", "libopenh264", "-b:v", "1500k", "-g", "30",
       "-c:a", "aac", "-b:a", "32k", "-movflags", "frag_keyframe+empty_moov+default_base_moof",
       str(path))
    kinds = list(boxes(path.read_bytes()))
    assert kinds[:2] == [b"ftyp", b"moov"]
    assert kinds[2:14] == [b"moof", b"mdat"]*6
    ff("-xerror", "-i", str(path), "-f", "null", "-")
    print("PASS synthetic fMP4 six fragments, total bytes", path.stat().st_size)
