"""Offline synthetic 1080p and speech-band marker test through native RTSP + HAP.
Use FFMPEG with libx264. NEST_BIN and NEST_RUNNER work as in test-talkback.js.
"""
from pathlib import Path
import array
import json
import math
import os
import re
import subprocess as sp
import tempfile
import wave

FF = os.environ.get("FFMPEG", "ffmpeg")
HERE = Path(__file__).resolve().parent
BUILD = HERE.parent / "build/native"
CASES = [(677, 47), (692, 39), (748, 44), (863, 47)]
TONES = (650, 950, 1250, 1550, 1850, 2150)
SOURCE = 'testsrc2=s=1920x1080:r=30'


def ff(*args, data=None):
    return sp.run([FF, '-nostdin', '-hide_banner', *args], input=data, check=True,
                  stdout=sp.PIPE, stderr=sp.PIPE)


def make_video(kbps, frames):
    # Single-thread, matched motion and cadence, one IDR/s. No binary fixture committed.
    result = ff('-f', 'lavfi', '-i', SOURCE, '-frames:v', str(frames), '-an',
                '-c:v', 'libx264', '-preset', 'veryfast', '-tune', 'zerolatency',
                '-profile:v', 'main', '-threads', '1', '-g', '30', '-sc_threshold', '0',
                '-b:v', f'{kbps}k', '-maxrate', f'{kbps}k', '-bufsize', f'{kbps}k',
                '-x264-params', 'aud=1:nal-hrd=cbr', '-f', 'h264', '-')
    return result.stdout


def compare(clip, frames):
    # Confirm actual decoded geometry/count and measure decoded frames against generator.
    probe = sp.check_output(['ffprobe', '-v', 'error', '-count_frames',
                             '-show_entries', 'stream=width,height,nb_read_frames',
                             '-of', 'csv=p=0', '-f', 'h264', '-'], input=clip)
    assert probe.strip() == f'1920,1080,{frames}'.encode(), probe
    metrics = ff('-f', 'h264', '-r', '30', '-i', '-', '-f', 'lavfi', '-i', SOURCE,
                 '-lavfi', '[0:v]split[a][b];[1:v]split[c][d];[a][c]ssim=shortest=1[x];'
                 '[b][d]psnr=shortest=1[y]', '-map', '[x]', '-map', '[y]',
                 '-f', 'null', '-', data=clip).stderr.decode()
    return (float(re.search(r'All:([.\d]+)', metrics)[1]),
            float(re.search(r'average:([.\d]+)', metrics)[1]))


def markers(raw):
    pcm = array.array('h', ff('-f', 'mulaw', '-ar', '8000', '-i', '-', '-f', 's16le', '-',
                              data=raw).stdout)
    # Require at least two dominant 20 ms frames for each detected cue.
    detected = []
    for pos in range(0, len(pcm), 160):
        block = pcm[pos:pos+160]
        energy = sum(x*x for x in block)
        best = (0, None)
        for tone in TONES:
            coeff = 2 * math.cos(2*math.pi*tone/8000)
            a = b = 0
            for sample in block:
                a, b = sample + coeff*a - b, a
            best = max(best, (a*a + b*b - coeff*a*b, tone), key=lambda pair: pair[0])
        tone = best[1] if energy and best[0] > 24 * energy else None
        if not detected or detected[-1][0] != tone:
            detected.append([tone, 0])
        detected[-1][1] += 1
    return [tone for tone, n in detected if tone and n >= 2]


def nals(data):
    return re.split(b'\\x00{2,3}\\x01', data)[1:]


def speech_sample(folder, build, size):
    folder.mkdir(mode=0o700)
    voice = build / 'synthetic.aiff'
    sp.run(['say', '-v', 'Samantha', '-r', '145', '-o', voice,
            'The parcel is safe. Please leave it by the door. Thank you.'], check=True)
    samples = ff('-i', voice, '-ac', '1', '-ar', '24000', '-f', 's16le', '-').stdout
    assert len(samples) <= size
    return samples.ljust(size, b'\0')


def render_mock(folder, mode, tmp):
    # Insert silence on mock sink starvation. This is not an ALSA capture.
    pcm = ff('-f', 'mulaw', '-ar', '8000', '-i', '-', '-f', 's16le', '-',
             data=(tmp / 'speaker.ulaw').read_bytes()).stdout
    output = bytearray()
    for i, ms in enumerate(json.loads((tmp / 'times.json').read_text())):
        offset = round(ms * 8) * 2
        if offset > len(output) + 320:
            output.extend(bytes(offset - len(output)))
        output.extend(pcm[320*i:320*(i+1)])
    with wave.open(str(folder / (mode + '.wav')), 'wb') as wav:
        wav.setparams((1, 2, 8000, 0, 'NONE', ''))
        wav.writeframes(output)


with tempfile.TemporaryDirectory() as folder:
    tmp = Path(folder)
    (tmp / 'cases.json').write_text(json.dumps(CASES))
    opus = BUILD / 'opus-1.5.2'
    encoder = tmp / 'hybrid'
    sp.run(['clang', '-DFIXED_POINT=1', '-DUSE_ALLOCA=1', '-DOPUS_BUILD=1',
            *('-I'+str(opus / d) for d in ('include','src','celt','silk')),
            HERE / 'test-hybrid.c', *sorted((BUILD / 'intel').glob('opus_*.o')),
            '-lm', '-o', encoder], check=True)
    tones = [f for _, n in CASES for f in [440]*12 + [TONES[min(i//6, 5)] for i in range(n)]]
    samples = array.array('h', (round(9000 * math.sin(2*math.pi*f*i/24000))
                               for f in tones for i in range(480)))
    speech = Path(os.environ['NEST_SPEECH_DIR']) if os.environ.get('NEST_SPEECH_DIR') else None
    raw = speech_sample(speech, tmp, len(samples)*2) if speech else samples.tobytes()
    packets = sp.check_output([encoder], input=raw).decode().splitlines()
    assert len(packets) == len(tones)
    (tmp / 'input.json').write_text(json.dumps(packets))
    clips = []
    for phase, old, new, frames in [('preview',400,600,90), ('live',900,2000,90), ('talk',700,1200,180)]:
        scores = []
        for target in ([new] if speech else [old, new]):
            video = make_video(target, frames)
            if speech:
                continue
            ssim, psnr = compare(video, frames)
            scores.append((ssim, psnr))
            print(f'{phase} target={target} encoded={len(video)*8*30/frames/1000:.1f} kbps '
                  f'1920x1080 frames={frames} SSIM={ssim:.5f} PSNR={psnr:.2f} dB', flush=True)
        if not speech:
            assert scores[1][0] > scores[0][0] and scores[1][1] > scores[0][1]
        clips.append(video)
    stream = b''.join(clips)
    (tmp / 'input.h264').write_bytes(stream)
    runs = [(m, None) for m in ('baseline', 'full', 'half')]
    if not speech and os.environ.get('NEST_ARM_REFERENCES'):
        arm = Path(os.environ['NEST_ARM_REFERENCES']).resolve()
        runs += [('baseline', arm / ('nest-hap-cam.' + suffix))
                 for suffix in ('step2-known-good', 'idr-paced')]
        runs += [(m, BUILD / 'arm/nest-hap-cam') for m in ('full', 'half')]
    for mode, binary in runs:
        print('1080p encrypted loopback:', binary.name if binary else mode, flush=True)
        for name in ('received.h264', 'speaker.ulaw'):
            (tmp / name).unlink(missing_ok=True)
        if binary:
            assert binary.is_file()
            sp.run(['docker', 'run', '--rm', '--pull=never', '--network=none',
                    '-v', f'{HERE}:/test/native:ro', '-v', f'{BUILD}/controller:/test/build/native/controller:ro',
                    '-v', f'{binary}:/reference:ro', '-v', f'{tmp}:/case',
                    *(arg for f in ('fixture_640x360.h264', 'fixture_16k_440hz.opus')
                      for arg in ('-v', f'{BUILD}/{f}:/test/build/native/{f}:ro')),
                    '-e', 'NEST_RUNNER=qemu-arm -cpu arm1176', '-e', 'NEST_BIN=/reference',
                    '-e', 'NEST_QUALITY_DIR=/case', '-e', f'NEST_QUALITY_MODE={mode}',
                    'nest-qemu-arm1176:alpine', 'node', '/test/native/test-talkback.js'], check=True)
        else:
            sp.run(['node', HERE / 'test-talkback.js'], check=True,
                   env=dict(os.environ, NEST_QUALITY_DIR=folder, NEST_QUALITY_MODE=mode))
        # Recovery may send cached SPS/PPS ahead of AUD on its first IDR.
        received = nals((tmp / 'received.h264').read_bytes())
        for types in ({1, 5}, {7}, {8}):
            assert [n for n in received if n[0]&31 in types] == [n for n in nals(stream) if n[0]&31 in types]
        if speech:
            render_mock(speech, mode, tmp)
            continue
        cues = markers((tmp / 'speaker.ulaw').read_bytes())
        print(f'{mode}: {len(cues)}/24 spectral cues {cues}', flush=True)
        if mode != 'baseline':
            assert cues == list(TONES) * len(CASES)
