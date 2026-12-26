"""Summarize the unmodified getevent samples in this evidence directory."""
import collections
import hashlib
import json
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parent
EVENT = re.compile(
    r"^\[\s*([\d.]+)\]\s+(?:/dev/input/event\d+:\s+)?(EV_\w+)\s+(\w+)\s+(\S+)"
)


def summarize(path):
    raw = path.read_bytes()
    text = raw.decode("utf-8", errors="replace")
    header, events = text.split("# events_begin\n", 1)
    counts = collections.Counter()
    active, axes = {}, {}
    slots = set()
    slot = 0
    starts = ends = frames = maximum = replacements = 0
    first = last = None
    unparsed = []
    for number, line in enumerate(events.splitlines(), 1):
        match = EVENT.match(line)
        if not match:
            if line.strip() and not line.startswith("#"):
                unparsed.append(number)
            continue
        timestamp, kind, code, value = match.groups()
        timestamp = float(timestamp)
        first = timestamp if first is None else first
        last = timestamp
        counts[kind + "/" + code] += 1
        if code == "ABS_MT_SLOT":
            slot = int(value, 16)
            slots.add(slot)
        elif code == "ABS_MT_TRACKING_ID":
            tracking = int(value, 16)
            if tracking >= 0x80000000:
                tracking -= 0x100000000
            slots.add(slot)
            if tracking < 0:
                ends += 1
                active.pop(slot, None)
            else:
                starts += 1
                if slot in active:
                    replacements += 1
                active[slot] = tracking
        elif code in ("ABS_MT_POSITION_X", "ABS_MT_POSITION_Y"):
            position = int(value, 16)
            limits = axes.setdefault(code, [position, position])
            limits[0] = min(limits[0], position)
            limits[1] = max(limits[1], position)
        if code == "SYN_REPORT":
            frames += 1
            maximum = max(maximum, len(active))
    # This evidence has no SYN_DROPPED. Refuse state conclusions if a future
    # sample needs an ioctl resynchronization that a text log cannot provide.
    reliable = counts["EV_SYN/SYN_DROPPED"] == 0
    return {
        "file": path.name,
        "sha256": hashlib.sha256(raw).hexdigest(),
        "bytes": len(raw),
        "lines": len(text.splitlines()),
        "capture_start": re.search(r"^# capture_start=(.+)$", header, re.M).group(1),
        "capture_stop": re.search(r"^# capture_stop=(.+)$", events, re.M).group(1),
        "raw_events": sum(counts.values()),
        "syn_reports": frames,
        "syn_dropped": counts["EV_SYN/SYN_DROPPED"],
        "tracking_id_down_records": starts,
        "tracking_id_up_records": ends,
        "tracking_id_replaced_without_up": replacements,
        "max_contacts_observed_at_frame_end": maximum if reliable else None,
        "slots_observed": sorted(slots),
        "active_slots_at_end": sorted(active) if reliable else None,
        "position_ranges_observed": axes,
        "first_event_seconds": first,
        "last_event_seconds": last,
        "event_span_seconds": None if first is None else round(last - first, 6),
        "incomplete_markers": bool(re.search(r"^# INCOMPLETE", text, re.M)),
        "unparsed_noncomment_lines": unparsed,
        "event_counts": dict(sorted(counts.items())),
    }


if __name__ == "__main__":
    result = [summarize(ROOT / "logs" / name) for name in (
        "getevent-event11.log", "getevent-event9.log"
    )]
    (ROOT / "sample-summary.json").write_text(
        json.dumps(result, ensure_ascii=False, indent=2) + "\n", encoding="utf-8"
    )
    print(json.dumps(result, ensure_ascii=False, indent=2))
