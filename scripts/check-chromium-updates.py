#!/usr/bin/env python3
"""Check a Libra or standalone engine pin against deployed Chrome releases on Apple silicon."""

import argparse
from datetime import datetime, timezone
import json
from pathlib import Path
import re
import sys
import urllib.request

# Keep the standalone engine copy identical. Neither checkout requires its sibling.
ROOT = Path(__file__).resolve().parents[1]
if ROOT.name == "tools":
    PIN = ROOT.parent / "crates/systems/web/ENGINE_VERSION"
else:
    PIN = ROOT / "CHROMIUM_VERSION"
API = "https://versionhistory.googleapis.com/v1/chrome/platforms/mac_arm64/channels"
VERSION = r"[0-9]+(?:\.[0-9]+){3}"


def version(text):
    if not re.fullmatch(VERSION, text):
        raise ValueError(f"invalid version {text!r}")
    return tuple(map(int, text.split(".")))


def read_pin(path):
    text = path.read_text().strip()
    match = re.search(r"\(Chromium (" + VERSION + r")\)", text)
    return version(match[1] if match else text)


def fetch(url, timeout):
    with urllib.request.urlopen(url, timeout=timeout) as response:
        return json.load(response)["releases"]


def deployed(entries):
    for entry in entries:
        fraction = entry["fraction"]
        if type(fraction) not in (float, int) or not 0 <= fraction <= 1:
            raise ValueError("invalid rollout fraction")
        if fraction:
            yield version(entry["version"]), entry["serving"]


def check(pin, channel, timeout, limit, now, get=fetch):
    base = f"{API}/{channel}/versions/all/releases"
    current = {v for v, serving in deployed(get(base + "?filter=endtime=none", timeout))
               if not serving.get("endTime")}
    if not current:
        raise ValueError("no active releases with positive rollout")
    latest = max(current)
    print(f"Pinned {'.'.join(map(str, pin))} / latest deployed {channel} {'.'.join(map(str, latest))}")
    if pin == latest:
        return 0
    if pin > latest:
        raise ValueError("pin is ahead of the active rollout and cannot be verified")
    # New releases must not restart the clock for an older missed update.
    history = get(base + "?order_by=starttime%20desc&pageSize=500", timeout)
    first = min(datetime.fromisoformat(s["startTime"].replace("Z", "+00:00"))
                for v, s in deployed(history) if pin < v <= latest)
    if first > now:
        raise ValueError("release time is in the future")
    age = (now - first).days
    print(f"Behind since {first.date()} ({age} days, limit {limit})")
    return int(age >= limit)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--engine-version", type=Path, default=PIN)
    parser.add_argument("--channel", choices=("stable", "extended"), default="extended")
    parser.add_argument("--timeout", type=float, default=15)
    parser.add_argument("--max-age-days", type=int, default=7, help="0 requires the current deployed version")
    parser.add_argument("--warn-only", action="store_true", help="informational comparison only")
    args = parser.parse_args()
    try:
        result = check(read_pin(args.engine_version), args.channel, args.timeout,
                       args.max_age_days, datetime.now(timezone.utc))
    except (OSError, KeyError, TypeError, ValueError, AttributeError) as exc:
        print(f"Unable to verify browser update status: {exc}", file=sys.stderr)
        result = 2
    return 0 if args.warn_only else result


if __name__ == "__main__":
    sys.exit(main())
