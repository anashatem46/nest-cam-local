#!/usr/bin/env python3
"""Verify WM8974 simple mixer control names, mode gates, overrides, and diagnostics."""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]

# Simple mixer controls exposed by ALSA simple_none.c for the WM8974 card (DROPCAM):
# raw CTL suffixes "Switch", "Volume", and "Playback Volume/Switch" are stripped by sset.
SIMPLE_CONTROLS = {
    "ALC Enable": ("bool", ("on", "off")),
    "Capture Boost(+20dB)": ("bool", ("on", "off")),
    "Capture PGA": ("int", (0, 63)),
    "PCM": ("int", (0, 255)),
    "Speaker": ("int", (0, 63)),
}

_JS_ESCAPES = {"n": "\n", "r": "\r", "t": "\t", "\\": "\\", "'": "'", '"': '"'}


def _unescape_js(raw: str) -> str:
    return re.sub(r"\\(.)", lambda m: _JS_ESCAPES.get(m.group(1), m.group(1)), raw)


def extract_payload_local_start() -> str:
    payload_ts = (ROOT / "web/src/flasher/payload.ts").read_text(encoding="utf-8")
    m = re.search(
        r"export function buildLocalStartSh\(config\?: CameraConfig\): string \{.*?return \[\n(.*?)\n  \]\.join\('\\n'\);\n\}",
        payload_ts,
        re.S,
    )
    assert m, "Could not locate buildLocalStartSh() array in payload.ts"
    lines = []
    for raw_line in m.group(1).splitlines():
        item = raw_line.strip()
        assert item.endswith(","), f"Unexpected line in buildLocalStartSh: {raw_line}"
        item = item[:-1]
        if item.startswith("`") and item.endswith("`"):
            val = (
                item[1:-1]
                .replace("${mirror}", "3")
                .replace("${maxBps}", "2200000")
                .replace("${minBps}", "600000")
                .replace("${statusLed}", "on")
            )
            assert "${" not in val, f"Unsubstituted template expression: {raw_line}"
        elif (item.startswith("'") and item.endswith("'")) or (
            item.startswith('"') and item.endswith('"')
        ):
            val = _unescape_js(item[1:-1])
        else:
            raise AssertionError(f"Unsupported string literal: {item}")
        lines.append(val)
    return "\n".join(lines)


def adapt_for_single_iteration(script_text: str, sandbox: Path) -> Path:
    """Redirect fixed camera paths into an isolated temp root and stop after one RTSP launch."""
    adapted = script_text
    # Keep PATH starting with our mock bin directory so mock commands win over system binaries.
    adapted = adapted.replace(
        "export PATH=/sbin:/usr/sbin:/usr/local/bin:/usr/bin:/bin",
        f'export PATH="{sandbox / "bin"}:/usr/bin:/bin"',
    )
    adapted = adapted.replace("/sys/class/leds", str(sandbox / "sys/leds"))
    adapted = adapted.replace("/sys/class/gpio", str(sandbox / "sys/gpio"))
    adapted = adapted.replace("/mnt/dropcam", str(sandbox / "dropcam"))
    adapted = adapted.replace("/proc/devices", str(sandbox / "proc_devices"))
    adapted = adapted.replace("sleep 2\ndone", "break\ndone")
    out = sandbox / "run_local_start.sh"
    out.write_text(adapted, encoding="utf-8")
    out.chmod(0o755)
    return out


def run_case(script_text: str, *, mode=None, conf=None, missing_controls=()):
    with tempfile.TemporaryDirectory(prefix="nest-mixer-test-") as td:
        sb = Path(td)
        (sb / "bin").mkdir()
        (sb / "dropcam").mkdir()
        (sb / "proc_devices").write_text("248 iav\n", encoding="utf-8")

        if mode is not None:
            (sb / "dropcam/audio.mode").write_text(f"{mode}\n", encoding="utf-8")
        if conf is not None:
            (sb / "dropcam/camera.conf").write_text(conf, encoding="utf-8")

        amixer_log = sb / "amixer.log"
        rtsp_log = sb / "rtsp.log"
        missing_csv = ",".join(missing_controls)

        mock_amixer = sb / "bin/amixer"
        mock_amixer.write_text(
            f"""#!{sys.executable}
import sys

SIMPLE = {SIMPLE_CONTROLS!r}
MISSING = set({missing_csv!r}.split(",")) if {bool(missing_csv)!r} else set()
args = sys.argv[1:]
quiet = False
while args and args[0] == "-q":
    quiet = True
    args = args[1:]
if len(args) != 3 or args[0] != "sset":
    sys.stderr.write(f"amixer: unexpected arguments: {{args!r}}\\n")
    sys.exit(2)
_, ctrl, val = args
if ctrl in MISSING or ctrl not in SIMPLE:
    sys.stderr.write(f"amixer: Unable to find simple control '{{ctrl}}',0\\n")
    sys.exit(1)
kind, bounds = SIMPLE[ctrl]
if kind == "bool":
    if val not in bounds:
        sys.stderr.write(f"amixer: Invalid boolean '{{val}}' for '{{ctrl}}'\\n")
        sys.exit(1)
else:
    try:
        iv = int(val)
    except ValueError:
        sys.stderr.write(f"amixer: Invalid integer '{{val}}' for '{{ctrl}}'\\n")
        sys.exit(1)
    if not (bounds[0] <= iv <= bounds[1]):
        sys.stderr.write(f"amixer: Out of range {{iv}} for '{{ctrl}}'\\n")
        sys.exit(1)
with open({str(amixer_log)!r}, "a", encoding="utf-8") as fh:
    fh.write(f"{{ctrl}}={{val}}\\n")
if not quiet:
    print(f"Simple mixer control '{{ctrl}}',0 -> {{val}}")
""",
            encoding="utf-8",
        )
        mock_amixer.chmod(0o755)

        mock_rtsp = sb / "dropcam/nest_rtsp"
        mock_rtsp.write_text(
            f'#!/bin/sh\nprintf "%s\\n" "$*" > "{rtsp_log}"\n',
            encoding="utf-8",
        )
        mock_rtsp.chmod(0o755)

        runner = adapt_for_single_iteration(script_text, sb)
        proc = subprocess.run(
            ["/bin/sh", str(runner)],
            capture_output=True,
            text=True,
            check=False,
        )
        calls = amixer_log.read_text(encoding="utf-8").splitlines() if amixer_log.exists() else []
        rtsp_args = rtsp_log.read_text(encoding="utf-8").strip() if rtsp_log.exists() else None
        return proc.returncode, calls, rtsp_args, proc.stdout, proc.stderr


def main():
    local_start = (ROOT / "local_start.sh").read_text(encoding="utf-8")
    payload_start = extract_payload_local_start()

    # Verify both scripts have identical mixer blocks and valid POSIX shell syntax.
    for label, text in (("local_start.sh", local_start), ("payload.ts", payload_start)):
        with tempfile.NamedTemporaryFile("w", suffix=".sh", delete=False) as tf:
            tf.write(text)
            tf_path = tf.name
        try:
            subprocess.run(["/bin/sh", "-n", tf_path], check=True)
        finally:
            os.unlink(tf_path)
        assert "ALC Enable Switch" not in text, label
        assert "Capture PGA Volume" not in text, label

    mixer_re = re.compile(r"  if command -v amixer.*?\n  fi", re.S)
    m_local = mixer_re.search(local_start)
    m_payload = mixer_re.search(payload_start)
    assert m_local and m_payload and m_local.group(0) == m_payload.group(0), (
        "Mixer blocks differ between local_start.sh and web/src/flasher/payload.ts"
    )

    for label, script in (("local_start.sh", local_start), ("payload.ts", payload_start)):
        # 1. Mode gate: audio disabled / omitted -> zero amixer calls
        rc, calls, rtsp, out, err = run_case(script, mode=None)
        assert rc == 0 and calls == [] and err == "" and out == "", (label, rc, calls, err)
        assert rtsp and "--mic" not in rtsp and "--speaker" not in rtsp, (label, rtsp)

        rc, calls, rtsp, _, err = run_case(script, mode="off")
        assert rc == 0 and calls == [] and err == "", (label, rc, calls, err)

        # 2. Mode gate: mic -> 3 simple mic controls with unchanged defaults, quiet stderr
        rc, calls, rtsp, _, err = run_case(script, mode="mic")
        assert rc == 0 and err == "", (label, rc, err)
        assert calls == [
            "ALC Enable=on",
            "Capture Boost(+20dB)=on",
            "Capture PGA=32",
        ], (label, calls)
        assert rtsp.endswith("--mic"), (label, rtsp)

        # 3. Mode gate: speaker -> 2 simple speaker controls with unchanged defaults
        rc, calls, rtsp, _, err = run_case(script, mode="speaker")
        assert rc == 0 and err == "", (label, rc, err)
        assert calls == ["PCM=255", "Speaker=57"], (label, calls)
        assert rtsp.endswith("--speaker"), (label, rtsp)

        # 4. Mode gate: two-way -> all 5 simple controls
        rc, calls, rtsp, _, err = run_case(script, mode="two-way")
        assert rc == 0 and err == "", (label, rc, err)
        assert calls == [
            "ALC Enable=on",
            "Capture Boost(+20dB)=on",
            "Capture PGA=32",
            "PCM=255",
            "Speaker=57",
        ], (label, calls)
        assert rtsp.endswith("--mic --speaker"), (label, rtsp)

        # 5. Empty overrides and explicit tuning in camera.conf
        rc, calls, rtsp, _, err = run_case(
            script,
            mode="two-way",
            conf='MIC_ALC=off\nMIC_BOOST=""\nMIC_GAIN=24\nSPEAKER_PCM=""\nSPEAKER_VOL=50\n',
        )
        assert rc == 0 and err == "", (label, rc, err)
        assert calls == ["ALC Enable=off", "Capture PGA=24", "Speaker=50"], (label, calls)

        # 6. Missing controls emit nonfatal diagnostics (to /tmp/local_start.log) and still start RTSP
        rc, calls, rtsp, _, err = run_case(
            script,
            mode="two-way",
            missing_controls=("ALC Enable", "Speaker"),
        )
        assert rc == 0, (label, rc)
        assert calls == ["Capture Boost(+20dB)=on", "Capture PGA=32", "PCM=255"], (label, calls)
        assert "Unable to find simple control 'ALC Enable',0" in err, (label, err)
        assert "Unable to find simple control 'Speaker',0" in err, (label, err)
        assert rtsp and rtsp.endswith("--mic --speaker"), (label, rtsp)

    print("PASS ALSA simple mixer controls, parity, mode gates, empty overrides, and nonfatal diagnostics")


if __name__ == "__main__":
    main()
