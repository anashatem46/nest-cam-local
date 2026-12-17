"""Run the actual camera ONVIF formatter and inspect synthetic HAP event frames."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET

from motion import MotionState, alarms, hap_event, pull_body


def main():
    here = Path(__file__).resolve().parent
    dead_strip = "-Wl,-dead_strip" if sys.platform == "darwin" else "-Wl,--gc-sections"
    with tempfile.TemporaryDirectory() as dest:
        fixture = Path(dest) / "onvif-fixture"
        subprocess.run(["clang", "-std=gnu99", "-O1", "-ffunction-sections", dead_strip,
                        str(here / "fixture.c"), "-o", str(fixture)], check=True)
        soap = subprocess.check_output([str(fixture)])
    assert len(alarms(soap)) == 5
    assert "PT5S" in pull_body() and "MessageLimit>8" in pull_body()
    motion = MotionState()
    assert motion.ingest(soap) == [True, False]
    assert motion.active is False
    assert motion.ingest(soap) == []
    assert hap_event(1, 13, True, {(1, 14)}) is None
    for value in (True, False):
        wire = hap_event(1, 13, value, {(1, 13)})
        head, body = wire.split(b"\r\n\r\n")
        assert head.startswith(b"EVENT/1.0 200 OK\r\n")
        assert head.endswith(f"Content-Length: {len(body)}".encode("ascii"))
        assert json.loads(body)["characteristics"] == [{"aid": 1, "iid": 13, "value": value}]
    for bad in (b"<!DOCTYPE x>" + soap, b"x" * 17000, soap[:30]):
        try:
            motion.ingest(bad)
            raise AssertionError("malformed SOAP accepted")
        except (ValueError, ET.ParseError):
            pass
    print("PASS unchanged ONVIF formatter, motion initialization/dedup/stale state, subscribed HAP event framing")


if __name__ == "__main__":
    main()
