"""Offline ONVIF-to-HomeKit motion adapter. No sockets or credentials."""
import json
import xml.etree.ElementTree as ET
from datetime import datetime, timezone

SOAP = "{http://www.w3.org/2003/05/soap-envelope}"
WSN = "{http://docs.oasis-open.org/wsn/b-2}"
EVENTS = "{http://www.onvif.org/ver10/events/wsdl}"
SCHEMA = "{http://www.onvif.org/ver10/schema}"
ALARM_TOPIC = "tns1:VideoSource/MotionAlarm"
MAX_RESPONSE = 16 * 1024


def pull_body():
    """Body for the existing authenticated ONVIF PullPoint transport."""
    return (f'<tev:PullMessages xmlns:tev="{EVENTS[1:-1]}">'
            '<tev:Timeout>PT5S</tev:Timeout><tev:MessageLimit>8</tev:MessageLimit>'
            '</tev:PullMessages>')


def alarms(response):
    if not 0 < len(response) <= MAX_RESPONSE:
        raise ValueError("ONVIF response size")
    text = response.decode("utf-8")
    if "<!DOCTYPE" in text.upper() or "<!ENTITY" in text.upper() or "\0" in text:
        raise ValueError("ONVIF XML declaration")
    envelope = ET.fromstring(text)
    if envelope.tag != SOAP + "Envelope":
        raise ValueError("invalid ONVIF envelope")
    pull = envelope.find(f"{SOAP}Body/{EVENTS}PullMessagesResponse")
    if pull is None:
        raise ValueError("missing ONVIF PullMessagesResponse")
    results = []
    for notification in pull.findall(WSN + "NotificationMessage"):
        # Camera 1 reports the same movement on a second analytics topic.
        # Use its VideoSource alarm only, so one event becomes one state change.
        if notification.findtext(WSN + "Topic", "").strip() != ALARM_TOPIC:
            continue
        message = notification.find(f"{WSN}Message/{SCHEMA}Message")
        if message is None:
            continue
        source = message.findall(f"{SCHEMA}Source/{SCHEMA}SimpleItem")
        if not any(item.get("Name") == "Source" and item.get("Value") == "VideoSource_1"
                   for item in source):
            continue
        values = [item.get("Value") for item in message.findall(f"{SCHEMA}Data/{SCHEMA}SimpleItem")
                  if item.get("Name") == "State"]
        operation = message.get("PropertyOperation")
        if operation not in ("Initialized", "Changed") or values not in (["true"], ["false"]):
            continue
        utc = message.get("UtcTime", "")
        if not utc.endswith("Z"):
            continue
        try:
            when = datetime.fromisoformat(utc[:-1]).replace(tzinfo=timezone.utc)
        except ValueError:
            continue
        results.append((when, operation, values[0] == "true"))
    return results


class MotionState:
    """One state per accessory. The transport serializes PullMessages replies."""
    def __init__(self):
        self.active = None
        self.last = None
        self.initialized = False

    def new_subscription(self):
        # Keep the last observed value for reads until the new source seeds it.
        self.last = None
        self.initialized = False

    def ingest(self, response):
        transitions = []
        for when, operation, active in alarms(response):
            if not self.initialized:
                if operation != "Initialized":
                    continue
                self.initialized = True
                previous = self.active
                self.active = active
                self.last = when
                # Initial seed is a read value. A resync of known state may
                # also end motion that was active before the old lease died.
                if previous is not None and previous != active:
                    transitions.append(active)
                continue
            if operation != "Changed" or when < self.last:
                continue
            # Preserve message order within a UTC second. The camera uses
            # second precision and a pull consumes its queue in order.
            self.last = when
            if self.active != active:
                self.active = active
                transitions.append(active)
        return transitions


def hap_event(aid, iid, state, subscribed):
    """Frame one boolean change. The caller must use an authenticated HAP session."""
    if (aid, iid) not in subscribed:
        return None
    body = json.dumps({"characteristics": [{"aid": aid, "iid": iid, "value": state}]},
                      separators=(",", ":")).encode("ascii")
    return (b"EVENT/1.0 200 OK\r\nContent-Type: application/hap+json\r\n"
            + f"Content-Length: {len(body)}\r\n\r\n".encode("ascii") + body)
