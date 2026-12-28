#!/usr/bin/env python3
"""Prints where Turin's programs crashed on this Mac, from the reports macOS keeps: the exception
and the crashed thread's frames. For CI, where nobody can open Console.

Usage: scripts/macos/crashes.py [PROGRAM...]   Turin's own unless named
"""

import json
import sys
import time
from pathlib import Path

names = tuple(sys.argv[1:]) or ("Turin", "turin")
time.sleep(5)  # macOS writes a report a moment after the crash
reports = sorted((Path.home() / "Library/Logs/DiagnosticReports").glob("*.ips"), key=lambda f: f.stat().st_mtime)
for report in [r for r in reports if r.name.startswith(names)][-6:]:
    crash = json.loads(report.read_text().split("\n", 1)[1])
    print(f"== {report.name}: {crash.get('exception')}")
    images = crash.get("usedImages", [])
    for frame in crash["threads"][crash.get("faultingThread", 0)]["frames"][:40]:
        image = images[frame["imageIndex"]].get("name", "?")
        print(f"   {image:28} {frame.get('symbol', hex(frame['imageOffset']))} + {frame.get('symbolLocation', '')}")
