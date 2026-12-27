#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Compare Android 11 SensorService inventories without recording raw dumps.

Select --adb explicitly to query a device, or use --stdin for an offline dump.
Exit 0 means a nonempty inventory was saved or matched, 1 means no sensors
or an inventory difference, and 2 means the measurement was unavailable.
The running counter and recent event counts are observations only.
"""
import argparse
from collections import Counter
import json
from pathlib import Path
import re
import subprocess
import sys


ENTRY = re.compile(
    r"^\s*0x([0-9a-fA-F]+)\)\s*([^|]+?)\s*\|[^|]*\|[^|]*\|"
    r"\s*type:\s*([\w.-]+)\(\d+\)\s*\|")
EVENT = re.compile(r"^\s*([^:]+):\s*last (\d+) events?\s*$")


def parse(text):
    # AOSP 11 SensorService omits both the HAL totals and the list for this
    # response. A missing service, a denied query or a truncated dump is
    # different and must not be recorded as a successful measurement of zero.
    empty = re.search(r"^No Sensors on the device\s*$", text, re.M)
    if empty:
        inventory, hardware, running = "", None, None
    else:
        hw = re.search(r"^Total (\d+) h/w sensors, (\d+) running\b", text, re.M)
        _, start, body = text.partition("Sensor List:")
        inventory, end, _ = body.partition("Fusion States:")
        if not hw or not start or not end:
            raise ValueError("Incomplete SensorService dump")
        hardware, running = map(int, hw.groups())

    handles = {}
    for line in inventory.splitlines():
        if not line.lstrip().startswith("0x"):
            continue
        match = ENTRY.match(line)
        if not match:
            raise ValueError("Unrecognized sensor row")
        handle, name, kind = match.groups()
        handle = int(handle, 16)
        if handle in handles:
            raise ValueError("Duplicate sensor handle")
        handles[handle] = (" ".join(name.split()), kind)

    # Only accept event *headings* for sensors in this inventory. Never emit
    # handles, time stamps, samples, client names, permissions or registrations.
    names = {name for name, _ in handles.values()}
    events = Counter()
    section = text.partition("Recent Sensor events:")[2].partition("Active sensors:")[0]
    for line in section.splitlines():
        match = EVENT.fullmatch(line)
        if match:
            name = " ".join(match[1].split())
            if name in names:
                events[name] += int(match[2])

    return {
        "status": "ok" if handles and hardware else "no_sensors",
        "hardware_sensors": hardware,
        "hardware_running": running,
        "unique_handles": len(handles),
        "list_hex_fields": len(re.findall(r"\b0x[0-9a-fA-F]+\b", inventory)),
        "list_flag_fields": len(re.findall(r"\bflags:\s*0x[0-9a-fA-F]+", inventory)),
        "sensors": [{"name": name, "type": kind} for name, kind in sorted(handles.values())],
        "recent_events_by_name": dict(sorted(events.items())),
    }


def compare(stock, current):
    def inventory(data):
        return Counter((sensor["name"], sensor["type"]) for sensor in data["sensors"])

    def entries(counter):
        return [{"name": name, "type": kind} for name, kind in sorted(counter.elements())]

    before, now = inventory(stock), inventory(current)
    if (not before or not stock["hardware_sensors"]
            or len(stock["sensors"]) != stock["unique_handles"]):
        raise ValueError("Empty or inconsistent reference inventory")
    return {
        "matches_inventory": before == now and all(
            stock[k] == current[k] for k in ("unique_handles", "hardware_sensors")),
        "missing": entries(before - now),
        "added": entries(now - before),
        "hardware_running_stock": stock["hardware_running"],
        "hardware_running_current": current["hardware_running"],
        "recent_events_stock": stock["recent_events_by_name"],
        "recent_events_current": current["recent_events_by_name"],
    }


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--adb", action="store_true", help="query sensorservice once via ADB")
    source.add_argument("--stdin", action="store_true", help="parse a dump from standard input")
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument("--save", type=Path, help="save a new snapshot")
    action.add_argument("--compare", type=Path, help="compare against a saved snapshot")
    parser.add_argument("--out", type=Path, help="save comparison and current snapshot")
    args = parser.parse_args(argv)
    if args.save and args.out:
        parser.error("--out requires --compare")
    path = args.save or args.out
    if path and path.exists():
        parser.error("choose a new output file to preserve previous measurements")

    try:
        stock = json.loads(args.compare.read_text()) if args.compare else None
        if args.adb:
            raw = subprocess.run(["adb", "shell", "dumpsys", "sensorservice"],
                                 capture_output=True, text=True, check=True, timeout=20).stdout
        else:
            raw = sys.stdin.read()
        snapshot = parse(raw)
        summary = {k: v for k, v in snapshot.items() if k != "sensors"}
        result = snapshot
        if args.compare:
            report = compare(stock, snapshot)
            result = {"current": snapshot, "comparison": report}
            summary.update(report)
        if path:
            with path.open("x") as f:
                json.dump(result, f, indent=2)
                f.write("\n")
    except (OSError, subprocess.SubprocessError, ValueError, KeyError, TypeError) as error:
        # Raw diagnostics can include device identifiers, paths and app names.
        print(json.dumps({"status": "unavailable", "error": type(error).__name__}),
              file=sys.stderr)
        return 2
    print(json.dumps(summary, indent=2))
    return 0 if snapshot["status"] == "ok" and summary.get("matches_inventory", True) else 1


if __name__ == "__main__":
    sys.exit(main())
