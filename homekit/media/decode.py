"""Synthetic Annex B -> Nest RTP -> relay -> Annex B -> pixel equality."""
import ctypes as c
import pathlib
import re
import os
import shlex
import struct
import subprocess
import tempfile


def ffmpeg(*args, data=None):
    return subprocess.run(["ffmpeg", "-loglevel", "error", *args, "-"],
                          input=data, stdout=subprocess.PIPE, check=True).stdout


def decode(data):
    return ffmpeg("-f", "h264", "-i", "-", "-pix_fmt", "yuv420p",
                  "-f", "rawvideo", data=data)


def packetize(nal):
    if len(nal) <= 1400:
        yield nal
        return
    for i in range(1, len(nal), 1398):
        flags = (128 if i == 1 else 0) | (64 if i + 1398 >= len(nal) else 0)
        yield bytes([(nal[0] & 224) | 28, flags | (nal[0] & 31)]) + nal[i:i+1398]


def test(lib):
    encoded = ffmpeg("-f", "lavfi", "-i", "testsrc2=s=320x240:r=30",
                     "-frames:v", "30", "-c:v", "libopenh264", "-g", "10",
                     "-bsf:v", "h264_metadata=aud=insert", "-f", "h264")
    source = c.c_void_p.in_dll(lib, "source_ptr")
    client = c.c_void_p.in_dll(lib, "client_ptr")
    packets = []

    @c.CFUNCTYPE(c.c_bool, c.c_void_p, c.c_void_p, c.c_size_t)
    def collect(_, p, n):
        packets.append(c.string_at(p, n))
        return True

    frames = []
    for nal in re.split(b"\\x00{2,3}\\x01", encoded)[1:]:
        if nal[0] & 31 == 9:
            frames.append([])
        frames[-1].extend(packetize(nal))
    assert len(frames) == 30
    incoming = bytearray()
    seq = 0
    for i, frame in enumerate(frames):
        for j, chunk in enumerate(frame):
            end = j + 1 == len(frame)
            rtp = struct.pack(">BBHII", 128, 96 | (128 if end else 0), seq, i*3000, 9)
            incoming.extend(struct.pack(">BBH",36,0,len(rtp+chunk))+rtp+chunk)
            seq += 1
            assert lib.relay_feed(source, rtp+chunk, c.c_size_t(12+len(chunk))) == int(end)
        assert lib.relay_emit(source, client, collect, None) & 1

    program = pathlib.Path(__file__).resolve().parents[1] / "build/replay"
    command = shlex.split(os.environ["REPLAY"]) if "REPLAY" in os.environ else [str(program)]
    expected = b"".join(struct.pack(">BBH",36,0,len(p))+p for p in packets)
    assert subprocess.check_output(command,input=incoming) == expected
    for bad in (b"", incoming[:-1], b"$\0\xff\xff", b"$\1\0\x01x"):
        assert subprocess.run(command,input=bad,stdout=subprocess.DEVNULL).returncode in range(1,6)
    reconstructed = bytearray()
    markers = 0
    for i, p in enumerate(packets):
        assert len(p) <= 1024
        assert struct.unpack(">HII", p[2:12]) == (i, markers*3000, 22)
        markers += p[1] >> 7
        if p[12] & 31 == 28:
            if p[13] & 128:
                reconstructed.extend(b"\0\0\0\1")
                reconstructed.append((p[12] & 224) | (p[13] & 31))
            reconstructed.extend(p[14:])
        else:
            reconstructed.extend(b"\0\0\0\1" + p[12:])
    pixels = decode(encoded)
    assert markers == 30 and len(pixels) == 320*240*3//2*30
    assert decode(reconstructed) == pixels
    print(f"PASS 30 decoded frames match, {seq} input and {len(packets)} output packets")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        library = tmp + "/relay.so"
        subprocess.run(["clang", "-shared", "-fPIC", "-o", library, "relay.c",
                        "-x", "c", "-"], cwd=pathlib.Path(__file__).resolve().parent,
                       text=True, check=True, input="""
#include "relay.h"
static relay_source source;
static relay_client client={.ssrc=22,.mtu=1024,.pt=99};
void *source_ptr=&source, *client_ptr=&client;
""")
        test(c.CDLL(library))
