#!/usr/bin/env python3
"""Name the frames of the kernel's stack snapshots (stacks=NAME[,NAME] [stacks_every=N]) in a run log.

    tools/stacksym.py LOG CACHE [--proc configd] [--from HH:MM:SS] [--count N]

LOG is a staged run log; CACHE the dyld shared cache's main file (e.g. ~/ios27/dyld/dyld_shared_cache_arm64e).
Each snapshot ("hakios: stacks of P (slide S)") is printed with every frame inside the shared cache taken
back by its slide and named through `ipsw dyld a2s` (one lookup per address, kept in CACHE.a2s.json next to
the log, so a second run is quick). A snapshot is placed in time by the last os_log timestamp before it.
"""
import argparse
import json
import os
import re
import subprocess
import sys

ADDR_LO, ADDR_HI = 0x180000000, 0x300000000  # where an arm64e shared cache sits, unslid
ANSI = re.compile(r"\x1b\[[0-9;]*m")
STAMP = re.compile(r"^\d{4}-\d\d-\d\d (\d\d:\d\d:\d\d)")


def name_of(cache, addr, memo):
    key = "%x" % addr
    if key not in memo:
        try:
            out = subprocess.run(["ipsw", "dyld", "a2s", cache, hex(addr)], capture_output=True, text=True,
                                 timeout=60).stdout
            line = ANSI.sub("", out).strip().splitlines()[-1] if out.strip() else "?"
            memo[key] = line.split(": ", 1)[1] if ": " in line else line
        except (subprocess.TimeoutExpired, IndexError):
            memo[key] = "?"
    return memo[key]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("log")
    ap.add_argument("cache")
    ap.add_argument("--proc", help="only this process's snapshots")
    ap.add_argument("--from", dest="since", help="only snapshots after this os_log time (HH:MM:SS)")
    ap.add_argument("--count", type=int, default=0, help="at most this many snapshots")
    a = ap.parse_args()

    memo_path = a.log + ".a2s.json"
    memo = json.load(open(memo_path)) if os.path.exists(memo_path) else {}
    when, shown, cur, slide = "?", 0, None, 0
    with open(a.log, "rb") as f:
        for raw in f:
            line = raw.decode("utf-8", "replace").rstrip("\n")
            m = STAMP.match(line)
            if m:
                when = m.group(1)
                continue
            m = re.match(r"hakios: stacks of (\S+) \(slide ([0-9a-f]+)\)", line)
            if m:
                cur = None
                if (a.proc and m.group(1) != a.proc) or (a.since and when != "?" and when < a.since):
                    continue
                if a.count and shown >= a.count:
                    break
                cur, slide, shown = m.group(1), int(m.group(2), 16), shown + 1
                print("\n== %s at ~%s (slide %x)" % (cur, when, slide))
                continue
            if cur is None:
                continue
            m = re.match(r"hakios:   thread (\S+) pc (\S+) lr (\S+):(.*)", line)
            if not m:
                continue
            print("thread %s" % m.group(1))
            for i, h in enumerate([m.group(2), m.group(3)] + m.group(4).split()):
                v = int(h, 16)
                u = v - slide
                if v == 0:
                    continue
                label = name_of(a.cache, u, memo) if ADDR_LO <= u < ADDR_HI else "(not in the cache)"
                print("  %2d %s %s" % (i, h, label))
    json.dump(memo, open(memo_path, "w"))


if __name__ == "__main__":
    sys.exit(main())
