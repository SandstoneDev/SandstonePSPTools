#!/usr/bin/env python3
"""Converts a SandstoneProfiler or compatible PSP capture
into Chrome/Perfetto trace JSON and prints a per-frame summary.

    python tools/prof2chrome.py prof000.bin [-o prof000.json]

Open the JSON in https://ui.perfetto.dev or chrome://tracing. Tracks:
  CPU (main thread)  - zones, nested
  GE                 - one slice per pass (signal -> next signal / FINISH)
  Frame              - whole frames plus "built" / "ge done" markers
Counters (draws, triangles, vertices, texture binds) are "C" events.

Format (profiler/sprof.cpp): header 8 x u32 {"WPRF", version,
build, 0, zoneCount, passCount, eventCount, frames}, zone names then pass
names as {u8 len, bytes}, events 12 bytes {u32 t0, u32 t1, u16 id, u8 depth,
u8 kind}; kind 0 zone, 1 GE pass, 2 frame, 3 phase, 4 counter (t0 = value).
Timestamps are sceKernelGetSystemTimeLow microseconds (u32, may wrap).
"""
import argparse
import json
import struct
from pathlib import Path
from collections import defaultdict

COUNTERS = ["draws", "triangles", "vertices", "tex_binds"]


def read(path):
    with open(path, "rb") as source:
        data = source.read(1024 * 1024 + 1)
    if len(data) < 32 or len(data) > 1024 * 1024:
        raise ValueError("invalid capture size")
    magic, ver, build, _, nz, npass, nev, frames = struct.unpack_from("<8I", data)
    if magic != 0x46525057 or ver != 1:
        raise ValueError("expected a WPRF v1 capture")
    if nz > 128 or npass > 32 or nev > 40000:
        raise ValueError("capture exceeds format limits")

    off = 32
    names = []
    for _ in range(nz + npass):
        if off >= len(data):
            raise ValueError("truncated name table")
        size = data[off]
        off += 1
        if off + size > len(data):
            raise ValueError("truncated name")
        names.append(data[off:off + size].decode("utf-8", "replace"))
        off += size
    if len(data) - off != nev * 12:
        raise ValueError("unexpected event data size")
    events = list(struct.iter_unpack("<IIHBB", data[off:]))
    if any(kind > 4 for _, _, _, _, kind in events):
        raise ValueError("unknown event kind")
    return build, frames, names[:nz], names[nz:], events


def unwrap(events):
    """Lift the PSP's wrapping microsecond clock onto a relative timeline."""
    timed = [event for event in events if event[4] != 4]
    if not timed:
        raise ValueError("capture has no timed events")
    base = next((event[0] for event in timed if event[4] == 2), timed[0][0])
    modulus = 1 << 32
    half = modulus // 2

    def relative(value):
        return (value - base + half) % modulus - half

    first = min(relative(event[0]) for event in timed)
    out = []
    for t0, t1, i, depth, kind in events:
        if kind == 4:
            out.append((t0, t1, i, depth, kind))
            continue
        start = relative(t0) - first
        duration = (t1 - t0) % modulus
        if duration >= half:
            raise ValueError("invalid event duration")
        out.append((start, start + duration, i, depth, kind))
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("capture")
    ap.add_argument("-o", "--out")
    args = ap.parse_args()
    source = Path(args.capture)
    out = Path(args.out) if args.out else source.with_suffix(".json")
    if out.resolve() == source.resolve():
        ap.error("output path must differ from the input capture")
    try:
        build, frames, zones, passes, events = read(source)
        events = unwrap(events)
    except (OSError, ValueError) as exc:
        ap.error(str(exc))
    trace = []
    meta = [("CPU (main)", 1), ("GE", 2), ("Frame", 3)]
    for name, tid in meta:
        trace.append({"ph": "M", "name": "thread_name", "pid": 1, "tid": tid, "args": {"name": name}})
    self_us = defaultdict(float)
    incl_us = defaultdict(float)
    calls = defaultdict(int)
    ge_us = defaultdict(float)
    frame_us = []
    last_frame_end = 0
    for t0, t1, i, depth, kind in events:
        if kind == 0:
            name = zones[i] if i < len(zones) else f"zone{i}"
            trace.append({"ph": "X", "pid": 1, "tid": 1, "name": name, "ts": t0, "dur": max(t1 - t0, 0)})
            incl_us[name] += t1 - t0
            calls[name] += 1
        elif kind == 1:
            name = passes[i] if i < len(passes) else f"pass{i}"
            trace.append({"ph": "X", "pid": 1, "tid": 2, "name": name, "ts": t0, "dur": max(t1 - t0, 0)})
            ge_us[name] += t1 - t0
        elif kind == 2:
            trace.append({"ph": "X", "pid": 1, "tid": 3, "name": f"frame {i}", "ts": t0, "dur": max(t1 - t0, 0)})
            frame_us.append(t1 - t0)
            last_frame_end = t1
        elif kind == 3:
            trace.append({"ph": "i", "pid": 1, "tid": 3, "s": "t", "name": ["built", "ge done"][i & 1], "ts": t0})
        elif kind == 4:
            name = COUNTERS[i] if i < len(COUNTERS) else f"counter{i}"
            trace.append({"ph": "C", "pid": 1, "name": name, "ts": last_frame_end, "args": {name: t0}})
    # Self time: inclusive minus direct children, from the nesting (depth).
    stack = []
    for t0, t1, i, depth, kind in sorted((e for e in events if e[4] == 0), key=lambda e: (e[0], -e[1])):
        name = zones[i] if i < len(zones) else f"zone{i}"
        while stack and stack[-1][1] <= t0:
            stack.pop()
        dur = t1 - t0
        self_us[name] += dur
        if stack:
            self_us[stack[-1][2]] -= dur
        stack.append((t0, t1, name))
    with out.open("w", encoding="utf-8") as output:
        json.dump({"traceEvents": trace, "displayTimeUnit": "ms",
                   "otherData": {"build": build, "frames": frames}}, output)
    n = max(len(frame_us), 1)
    frame_us.sort()
    print(f"build {build}, {len(frame_us)} frames -> {out}")
    if frame_us:
        pct = lambda p: frame_us[min(len(frame_us) - 1, int(p * len(frame_us)))] / 1000
        print(f"frame ms: avg {sum(frame_us) / n / 1000:.2f}  p50 {pct(.5):.2f}  p90 {pct(.9):.2f}  max {frame_us[-1] / 1000:.2f}")
    print("\nGE pass            ms/frame")
    for name, us in sorted(ge_us.items(), key=lambda kv: -kv[1]):
        print(f"  {name:16s} {us / n / 1000:8.3f}")
    print("\nCPU zone           self ms  incl ms  calls/frame")
    for name in sorted(incl_us, key=lambda k: -self_us[k]):
        print(f"  {name:16s} {self_us[name] / n / 1000:8.3f} {incl_us[name] / n / 1000:8.3f} {calls[name] / n:10.1f}")


if __name__ == "__main__":
    main()
