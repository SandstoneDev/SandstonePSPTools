#!/usr/bin/env python3
"""sprof2.py - read a SandstoneProfiler v2 capture (profNNN.spr) on the PC.

    python tools/sprof2.py summary prof000.spr [--frames A:B] [--warmup N]
    python tools/sprof2.py trace   prof000.spr -o trace.json        (open in https://ui.perfetto.dev)
    python tools/sprof2.py funcs   prof000.spr game.sym [--folded out.txt] [--top 30]   (psp-nm -n game.elf > game.sym,
                                                                                       or a GNU linker map)
    python tools/sprof2.py compare a.spr b.spr                         (bN against bN+1)

summary: frames (median, p95, max), the verdict per frame, waits by kind, the profiler's own cost, and a
zone table in the style of Unity's Profile Analyzer: calls per frame, inclusive and self time per frame
(median and p95), raw and with the profiler's own cost subtracted. A compensated time is shown only for
zones longer than 5 x the calibrated zone cost; a parent gets an uncertainty of its descendants x 2% of that
cost (PROFCAL build 3: 50 children were 0.03 us off at 333 MHz, 0.8 us at 220).

funcs: the sampled function table (self = top of the shadow stack, total = anywhere on it) per thread,
with the 95% error of each share (1.96 x sqrt(p(1-p)/n)), symbolized with the GNU linker map of the same
build; --folded writes "a;b;c count" lines for speedscope or flamegraph.pl.

Format (profiler/sprof2.c): header "SPR2", version, build, 0; then chunks {tag[4], u32 bytes, payload}:
ENVI, CALB, ZONE, CNTR, THRD, FRAM (164-byte records), EVNT (12-byte events), SMPL (36-byte samples), END.
"""
import argparse
import bisect
import json
import math
import struct
import sys
from collections import defaultdict
from pathlib import Path

WAITS = ["GE", "vblank", "IO", "other"]
VERDICTS = ["balanced", "CPU", "GE", "present", "IO"]
FRAME_FMT = "<9I4I5I4II16i2I"
FRAME_SIZE = struct.calcsize(FRAME_FMT)
FRAME_FMT2 = FRAME_FMT + "10I"          # capture version 2: memory and I/O counters, heap state
FRAME_SIZE2 = struct.calcsize(FRAME_FMT2)
FRAME_FMT3 = FRAME_FMT2 + "5I"          # capture version 3: the port's GE time, GEDIAG step, free heap bytes
FRAME_SIZE3 = struct.calcsize(FRAME_FMT3)
VBLANK_US = 16683                       # 59.94 Hz, as sprof2.c
FR_PIPELINED = 2                        # frame flag: GE done came before the list was built (CPU/GE pipeline)
REATTR_US = 100                         # see reattribute()
EV_FMT = "<IIHBB"
SMP_FMT = "<IIBBH6I"
TRK_NONE = 0xFF


def _str(b, o):
    n = b[o]
    return b[o + 1:o + 1 + n].decode("utf-8", "replace"), o + 1 + n


def load(path):
    data = Path(path).read_bytes()
    magic, ver, build, _ = struct.unpack_from("<4I", data, 0)
    if magic != 0x32525053 or ver not in (1, 2, 3):
        raise ValueError(f"{path}: not a SPR2 v1/v2/v3 capture")
    cap = {"build": build, "version": ver, "zones": [], "counters": [], "threads": [], "frames": [], "events": [],
           "samples": [], "twaits": []}
    ffmt, fsize = ((FRAME_FMT3, FRAME_SIZE3) if ver >= 3 else (FRAME_FMT2, FRAME_SIZE2) if ver >= 2
                   else (FRAME_FMT, FRAME_SIZE))
    o = 16
    while o + 8 <= len(data):
        tag = data[o:o + 4].decode("ascii", "replace")
        n = struct.unpack_from("<I", data, o + 4)[0]
        p = data[o + 8:o + 8 + n]
        o += 8 + n
        if tag == "ENVI":
            v = struct.unpack_from("<12I", p)
            cap["env"] = dict(mhz=v[0] / 100.0, getter_cpu=v[1], getter_bus=v[2], fw=v[3], total_free=v[4],
                              max_free=v[5], prof_bytes=v[6], sampler_hz=v[7], init_addr=v[8], threads=v[9],
                              frames=v[10], run_clocks=v[11])
        elif tag == "CALB":
            v = struct.unpack_from("<%dI" % (n // 4), p)
            cap["cal"] = dict(timer=v[0], zone=v[1], inner=v[2], hook=v[3], sample=v[4], wait=v[5], runclk=v[6],
                              zone_best=v[7] if len(v) > 8 else 0, sample_mem=v[8] if len(v) > 8 else 0,
                              est_ver=v[9] if len(v) > 9 else 0)
        elif tag == "ZONE":
            cnt = struct.unpack_from("<I", p)[0]
            q = 4
            for _ in range(cnt):
                line = struct.unpack_from("<I", p, q)[0]
                name, q = _str(p, q + 4)
                file, q = _str(p, q)
                cap["zones"].append((name, file, line))
        elif tag == "CNTR":
            cnt = struct.unpack_from("<I", p)[0]
            q = 4
            for _ in range(cnt):
                kind = p[q]
                name, q = _str(p, q + 1)
                cap["counters"].append((name, kind))
        elif tag == "THRD":
            cnt = struct.unpack_from("<I", p)[0]
            q = 4
            for _ in range(cnt):
                thid = struct.unpack_from("<I", p, q)[0]
                name, q = _str(p, q + 4)
                cap["threads"].append((name, thid))
        elif tag == "FRAM":
            for q in range(0, n - fsize + 1, fsize):
                v = struct.unpack_from(ffmt, p, q)
                cap["frames"].append(dict(
                    index=v[0], t_begin=v[1], t_built=v[2], t_ge=v[3], t_end=v[4], ev_first=v[5], ev_count=v[6],
                    smp_first=v[7], smp_count=v[8], wait=list(v[9:13]), vblanks=v[13], prof_us=v[14], zones=v[15],
                    waits=v[16], hook_calls=v[17], run_us=list(v[18:22]), idle_us=v[22], counters=list(v[23:39]),
                    verdict=v[39], flags=v[40]))
                if ver >= 2:
                    cap["frames"][-1].update(allocs=v[41], frees=v[42], alloc_bytes=v[43], live_blocks=v[44],
                                             heap_used=v[45], max_free=v[46], io_calls=v[47], io_bytes=v[48],
                                             io_us=v[49], io_main_us=v[50])
                if ver >= 3:
                    cap["frames"][-1].update(ge_busy=v[51], ge_replay=v[52], gediag=v[53], heap_free=v[54])
        elif tag == "EVNT":
            cap["events"] = [struct.unpack_from(EV_FMT, p, q) for q in range(0, n - 11, 12)]
        elif tag == "SMPL":
            cap["samples"] = [struct.unpack_from(SMP_FMT, p, q) for q in range(0, n - 35, 36)]
        elif tag == "TWAI":
            cap["twaits"] = [struct.unpack_from("<IIBBH", p, q)[:4] for q in range(0, n - 11, 12)]
        elif tag == "RUNH":                    # version 3: run header
            v = struct.unpack_from("<8I", p)
            cap["runh"] = dict(heap_free_min=v[1], max_free_min=v[2], battery=v[3], battery_mv=v[4], ac=v[5],
                               reason=v[6])
        elif tag == "SCEN":
            cap["scene"] = p.decode("utf-8", "replace")
        elif tag == "NOTE":
            cap["notes"] = [ln for ln in p.decode("utf-8", "replace").split("\n") if ln]
        elif tag == "GDIA":
            cnt, fps, rounds = struct.unpack_from("<3I", p)
            q, names = 12, []
            for _ in range(cnt):
                nm, q = _str(p, q)
                names.append(nm)
            cap["gdia"] = dict(names=names, fps=fps, rounds=rounds)
        elif tag == "HWCF":                    # hardware counters (sprof2_hw.c), chunk version 1
            v = struct.unpack_from("<16I", p)
            fp_s = struct.unpack_from("<20i", p, 64)
            fp_z = struct.unpack_from("<20i", p, 144)
            fw = struct.unpack_from("<8I", p, 224)
            zw = struct.unpack_from("<4I", p, 256)
            cap["hw"] = dict(ver=v[0], state=v[1], frame_mask=v[2], zone_mask=v[3], bus_seen=v[4], enable_orig=v[5],
                             c_snap=v[6], c_zone=v[7], c_ksnap=v[8], fp_samples=v[9], reenables=v[10],
                             invalid=v[11], fw=list(fw[:v[12]]), zw=list(zw[:v[13]]), zone_on=v[14],
                             kernel_fallback=v[15], fp_sample=[x / 10.0 for x in fp_s],
                             fp_zone=[x / 10.0 for x in fp_z], events=[], frames=[], zones=[])
        elif tag == "HWEV" and "hw" in cap:
            cap["hw"]["events"] = [struct.unpack_from("<5I", p, q) for q in range(0, n - 19, 20)]
        elif tag == "HWFR" and "hw" in cap:
            cap["hw"]["frames"] = [struct.unpack_from("<9I", p, q) for q in range(0, n - 35, 36)]
        elif tag == "HWZN" and "hw" in cap:
            cap["hw"]["zones"] = [struct.unpack_from("<5I", p, q) for q in range(0, n - 19, 20)]
        elif tag == "END ":
            break
    hw = cap.get("hw")
    if hw:
        if len(hw["frames"]) == len(cap["frames"]):
            for f, h in zip(cap["frames"], hw["frames"]):
                f["hw"] = h
        hw["by_event"] = {z[0]: z[1:1 + len(hw["zw"])] for z in hw["zones"]}
    reattribute(cap, REATTRIBUTE)
    return cap


GAP_US = 2000         # a frame that begins later than this after the previous one ended: its run clocks span a gap
REATTRIBUTE = True    # on by default since 2026-12-10 (PSP-1000 and PSP-3008 agree); --raw turns it off


def reattribute(cap, enabled):
    """Diagnose, and with --reattribute correct, the samples that a registered thread's wake pulls in.

    PROFV2 b5 on the PSP-1000 (THREADS: a worker at priority 0x18 spins 3 ms, then sleeps 7 ms in
    sceKernelDelayThread inside a marked wait). Over 600 wakes, 243 samples fell 40-60 us before the worker's
    sprof_wait_end, where a uniform spread would put about 12. The sampler's VTimer and the sleep's wake share
    the system timer, and the sample is taken at the wake instead of on its own schedule. At that moment the
    worker has not run yet, so the sample reads main or "nobody", and the worker comes out 1.7 points under its
    run clocks (28.6% against 30.4%). Around the main thread's waits (woken by vblank and GE interrupts) the
    "nobody" samples lie flat, and moving them was wrong (+2.4 points to main).
    Rule: a "nobody" sample within REATTR_US before the end of a wait of a registered thread other than main
    goes to that thread. Fitted on the PSP-1000 capture (all three shares within 0.6 points of the run clocks),
    then checked on the PSP-3008's b5 capture, which it had not seen: the same 40-60 us cluster (204 samples at
    610 wakes), worker 29.08% raw -> 30.46% corrected against 30.40% run clocks, all shares within 0.5 points.
    Single-thread captures are untouched (no other thread wakes). On by default since 2026-12-10; --raw skips it.
    Each sample keeps its original slot as its last field; the corrected slot replaces field 2."""
    ends = sorted((t1, slot) for t0, t1, slot, _kind in cap["twaits"] if slot != 0)
    times = [e[0] for e in ends]
    out, moved, near = [], 0, 0
    for s_ in cap["samples"]:
        s_ = tuple(s_)
        slot = s_[2]
        if slot == TRK_NONE and times:
            i = bisect.bisect_left(times, s_[0])
            if i < len(times) and ((times[i] - s_[0]) & 0xFFFFFFFF) <= REATTR_US:
                near += 1
                if enabled:
                    slot = ends[i][1]
                    moved += 1
        out.append(s_[:2] + (slot,) + s_[3:] + (s_[2],))
    cap["samples"] = out
    cap["reattributed"] = moved
    none = sum(1 for s_ in out if s_[-1] == TRK_NONE)
    cover = 0.0
    if out:
        span = (out[-1][0] - out[0][0]) & 0xFFFFFFFF or 1
        cover = min(1.0, len(ends) * REATTR_US / span)
    cap["near_boundary"] = (near, none, cover)


def pct(values, q):
    if not values:
        return 0.0
    s = sorted(values)
    return s[min(len(s) - 1, int(q * len(s)))]


def frame_slice(cap, spec, warmup):
    frames = cap["frames"][warmup:]
    if spec:
        a, b = (spec.split(":") + [""])[:2]
        frames = frames[int(a) if a else 0:int(b) if b else None]
    return frames


def zone_stats(cap, frames):
    """per zone: per-frame inclusive and self sums (raw) and descendant counts, from the events"""
    nz = len(cap["zones"])
    incl = [defaultdict(float) for _ in range(nz)]
    selfs = [defaultdict(float) for _ in range(nz)]
    calls = [defaultdict(int) for _ in range(nz)]
    desc = [defaultdict(int) for _ in range(nz)]
    ev = cap["events"]
    for fi, f in enumerate(frames):
        evs = [e for e in ev[f["ev_first"]:f["ev_first"] + f["ev_count"]]]
        zones = [e for e in evs if e[4] == 0 and e[2] < nz]
        # children of a zone: events at depth + 1 inside its window (waits included as children of time)
        for e in zones:
            t0, t1, zid, d, _ = e
            dur = (t1 - t0) & 0xFFFFFFFF
            inside = [c for c in evs if c[3] == d + 1 and ((c[0] - t0) & 0xFFFFFFFF) <= dur and
                      ((t1 - c[1]) & 0xFFFFFFFF) <= dur]
            child_time = sum((c[1] - c[0]) & 0xFFFFFFFF for c in inside)
            n_desc = sum(1 for c in zones if c[3] > d and ((c[0] - t0) & 0xFFFFFFFF) <= dur and
                         ((t1 - c[1]) & 0xFFFFFFFF) <= dur)
            incl[zid][fi] += dur
            selfs[zid][fi] += max(0, dur - child_time)
            calls[zid][fi] += 1
            desc[zid][fi] += n_desc
    return incl, selfs, calls, desc



HW_NAMES = {1: "systemck", 2: "cycles", 3: "internal", 4: "mem stall", 5: "copz", 6: "vfpu", 7: "sleep", 8: "bus",
            9: "unc load", 10: "unc store", 11: "load", 12: "store", 13: "I-miss", 14: "D-miss", 15: "D-wback",
            16: "cop0", 17: "FPU", 18: "VFPU", 19: "local bus"}
HW_STATES = ["off", "window", "kernel"]
HW_REASONS = {1: "opened", 2: "refused: bus register not 0", 3: "word 0 not 1 after opening", 4: "re-enabled",
              5: "closed before suspend", 6: "re-opened after resume", 7: "resume: bus register not 0, not opened",
              8: "closed", 9: "kuKernelCall failed", 10: "emulator", 11: "forced kernel snapshots",
              12: "enable cleared (bench test)"}
MEM_BOUND = 0.40                        # stall share of the cycles above which a CPU frame is called memory-bound


def hw_report(cap, frames, per=None):
    """hardware counters: state and transitions, per-frame medians and ratios, per-zone table"""
    hw = cap.get("hw")
    if not hw:
        return
    st = HW_STATES[hw["state"]] if hw["state"] < 3 else hw["state"]
    print()
    print(f"hardware counters: state {st}; bus register seen 0x{hw['bus_seen']:08X}, enable original "
          f"0x{hw['enable_orig']:08X}; snapshot {hw['c_snap']} ns, zone +{hw['c_zone']} ns, kernel snapshot "
          f"{hw['c_ksnap']} ns; re-enables {hw['reenables']}, invalid frames {hw['invalid']}")
    for t, a, b, why, val in hw["events"]:
        print(f"  event t {t / 1e6:9.3f} s: {HW_STATES[a] if a < 3 else a} -> {HW_STATES[b] if b < 3 else b}: "
              f"{HW_REASONS.get(why, why)} (0x{val:08X})")
    fw = hw["fw"]
    good = [f for f in frames if "hw" in f and not (f["hw"][0] & 5)]
    if good and fw:
        med = {w: pct([f["hw"][1 + k] for f in good], .5) for k, w in enumerate(fw)}
        kern = sum(1 for f in good if f["hw"][0] & 2)
        print(f"  per frame (median of {len(good)} valid frames{', kernel snapshots' if kern else ''}): " +
              "  ".join(f"{HW_NAMES.get(w, w)} {med[w]}" for w in fw))
        if 2 in fw and 4 in fw:
            ratio = [f["hw"][1 + fw.index(4)] / f["hw"][1 + fw.index(2)] for f in good if f["hw"][1 + fw.index(2)]]
            cpu = [f for f in good if f["verdict"] == 1 and f["hw"][1 + fw.index(2)]]
            mb = sum(1 for f in cpu if f["hw"][1 + fw.index(4)] / f["hw"][1 + fw.index(2)] > MEM_BOUND)
            print(f"  memory stall share of the cycles: median {100 * pct(ratio, .5):.1f}%; CPU frames memory-bound "
                  f"(stall > {100 * MEM_BOUND:.0f}%): {mb} of {len(cpu)}")
    zw = hw["zw"]
    by = hw["by_event"]
    if not zw or not by:
        return
    ev = cap["events"]
    # samples per zone instance (main thread, that zone open), and other threads' wait edges (mixed zones)
    sm = sorted((s_[0], s_[3]) for s_ in cap["samples"] if s_[-1] == 0 or s_[2] == 0)
    st_t = [x[0] for x in sm]
    edges = sorted([w[0] for w in cap["twaits"] if w[2] != 0] + [w[1] for w in cap["twaits"] if w[2] != 0])
    fps, fpz = hw["fp_sample"], hw["fp_zone"]
    acc = defaultdict(lambda: [0] * len(zw))
    rows = defaultdict(list)
    per_frame = defaultdict(dict)        # zone -> frame index -> summed self counters (for --per)
    ev_frame = {}
    for fi, f in enumerate(frames):
        for i in range(f["ev_first"], f["ev_first"] + f["ev_count"]):
            ev_frame[i] = fi
    first = frames[0]["ev_first"] if frames else 0
    last = frames[-1]["ev_first"] + frames[-1]["ev_count"] if frames else 0
    for i, e in enumerate(ev):
        t0, t1, zid, depth, kind = e
        if kind != 0:
            continue
        d = by.get(i)
        child = acc.pop(depth + 1, [0] * len(zw))
        if d is None:
            acc[depth] = acc[depth]           # this zone has no record: its parent's self stays inclusive of it
            continue
        incl = [((x - fpz[w]) if x > fpz[w] else 0) for x, w in zip(d, zw)]
        a, b = bisect.bisect_left(st_t, t0), bisect.bisect_right(st_t, t1)
        nsmp = sum(1 for k in range(a, b) if sm[k][1] == zid)
        incl = [max(0, x - nsmp * fps[w]) for x, w in zip(incl, zw)]
        self_ = [max(0, x - c) for x, c in zip(incl, child)]
        acc[depth] = [x + y for x, y in zip(acc[depth], incl)]
        if first <= i < last:
            j = bisect.bisect_left(edges, t0)
            mixed = j < len(edges) and edges[j] <= t1
            rows[zid].append((self_, mixed))
            fi = ev_frame.get(i)
            if fi is not None:
                fsum = per_frame[zid].setdefault(fi, [0] * len(zw))
                for k in range(len(zw)):
                    fsum[k] += self_[k]
    if not rows:
        return
    names = [z[0] for z in cap["zones"]]
    head = "  ".join(f"{HW_NAMES.get(w, w):>9s}" for w in zw)
    print(f"  per zone, self, median per call (minus the empty-zone and per-sample footprints):")
    print(f"    {'zone':28s} {'calls':>6s}  {head}  {'stall%':>6s} {'D/kcyc':>6s} {'I/kcyc':>6s} {'mixed':>6s}")
    for zid, rs in sorted(rows.items(), key=lambda kv: -pct([r[0][0] for r in kv[1]], .5)):
        meds = [pct([r[0][k] for r in rs], .5) for k in range(len(zw))]
        cyc = meds[zw.index(2)] if 2 in zw else 0
        if cyc < 1000:                    # too few cycles for a meaningful share
            cyc = 0
        def per_k(w):
            return f"{1000 * meds[zw.index(w)] / cyc:6.1f}" if cyc and w in zw else f"{'-':>6s}"
        stall = f"{100 * meds[zw.index(4)] / cyc:5.1f}%" if cyc and 4 in zw else f"{'-':>6s}"
        mixed = sum(1 for r in rs if r[1])
        nm = names[zid] if zid < len(names) else str(zid)
        print(f"    {nm[:28]:28s} {len(rs):6d}  " + "  ".join(f"{v:9.0f}" for v in meds) +
              f"  {stall:>6s} {per_k(14)} {per_k(13)} {100 * mixed / len(rs):5.0f}%")
    if per:
        cn = [c[0] for c in cap["counters"]]
        if per not in cn:
            print(f"  --per {per}: no such counter (have: {', '.join(cn) or 'none'})")
            return
        ci = cn.index(per)
        print(f"  per {per} (a zone's counters summed over the frame / {per} in that frame, median over frames):")
        print(f"    {'zone':28s} {'frames':>6s}  {head}")
        for zid, fr in sorted(per_frame.items(), key=lambda kv: kv[0]):
            vals = [(sums, frames[fi]["counters"][ci]) for fi, sums in fr.items() if frames[fi]["counters"][ci] > 0]
            if not vals:
                continue
            meds = [pct([sm_[k] / c for sm_, c in vals], .5) for k in range(len(zw))]
            nm = names[zid] if zid < len(names) else str(zid)
            print(f"    {nm[:28]:28s} {len(vals):6d}  " + "  ".join(f"{v:9.1f}" for v in meds))



def accounting(frames, fus):
    """CPU / GE split. With the GE time from the port (sprof_ge_time) the overlap formula applies, which stays right
    with a CPU/GE pipeline: CPU work = frame - GE wait - vblank wait; GE busy = the port's value; overlap = CPU work
    + GE busy - frame (both busy at once); GE idle = frame - GE busy. Signed arithmetic, clamped at 0; a GE busy up to 5% over
    the frame is taken as the whole frame (measurement noise); beyond that the frame is counted as invalid. Without the GE time only the waits are known."""
    pipe = sum(1 for f in frames if f.get("flags", 0) & FR_PIPELINED)
    have = [(f, fu) for f, fu in zip(frames, fus) if f.get("ge_busy")]
    if not have:
        print(f"CPU/GE: waits only (the port gave no GE time: sprof_ge_time); CPU work = frame - GE wait - vblank "
              f"wait; {pipe} frames pipelined (GE done before the list was built)")
        return
    cw, gb, ov, gi, rp = [], [], [], [], []
    invalid = gebound = vsync = 0
    for f, fu in have:
        g = f["ge_busy"]
        if g > fu * 1.05:
            invalid += 1                       # more than 5% over the frame: not a measurement error
            continue
        g = min(g, fu)                         # within 5%: the GE was busy the whole frame (PROFV2 b8 P1: a serial
                                               # calibration of 19.87 ms against 19.80 ms frames)
        c = max(0, fu - f["wait"][0] - f["wait"][1])
        cw.append(c)
        gb.append(g)
        ov.append(max(0, c + g - fu))
        gi.append(fu - g)
        if fu <= VBLANK_US * 1.05 and f["wait"][1] > 500:
            vsync += 1                         # fits one vblank and waits for it: neither CPU nor GE limits it
        else:
            gebound += g > c
        if f.get("ge_replay"):
            rp.append(f["ge_replay"])
    n = len(cw)
    print(f"CPU/GE: overlap formula (GE time given in {len(have)} of {len(frames)} frames; {invalid} invalid: GE busy > "
          f"frame + 5%; {pipe} pipelined)")
    if n:
        print(f"  median ms: CPU work {pct(cw, .5) / 1000:.2f}  GE busy {pct(gb, .5) / 1000:.2f}  overlap "
              f"{pct(ov, .5) / 1000:.2f}  GE idle {pct(gi, .5) / 1000:.2f}" +
              (f"  GE by replay {pct(rp, .5) / 1000:.2f} ({len(rp)} frames)" if rp else ""))
        print(f"  limited by: GE {gebound} frames, CPU {n - gebound - vsync} frames (the longer of CPU work and GE "
              f"busy), vsync {vsync} frames (fit one vblank and wait for it)")


def gediag_report(cap, frames, args):
    """GE cause breakdown: each toggle's GE time against the baselines next to it (the first frames of every step
    are dropped: a toggle reaches the GE one frame later with a pipeline)"""
    gd = cap.get("gdia")
    if not gd:
        return
    skip = getattr(args, "gediag_skip", 3)
    names = gd["names"]
    def ge_of(f):
        return f.get("ge_replay") or f.get("ge_busy") or 0
    steps = defaultdict(list)          # (round, code) -> GE times
    frame_ms = defaultdict(list)
    for f in frames:
        g = f.get("gediag", 0)
        code, idx, rnd = g & 0xFF, (g >> 8) & 0xFF, g >> 16
        if not code or idx < skip:
            continue
        steps[(rnd, code)].append(ge_of(f))
        frame_ms[(rnd, code)].append((f["t_end"] - f["t_begin"]) & 0xFFFFFFFF)
    if not steps:
        return                         # the GEDIAG run is in another capture
    src = "GE replay" if any(f.get("ge_replay") for f in frames) else ("GE busy" if any(f.get("ge_busy") for f in frames)
                                                                       else "nothing (no sprof_ge_time): frame time only")
    print(f"GEDIAG ({len(names)} toggles, {gd['fps']} frames per step, {gd['rounds']} rounds, first {skip} frames of "
          f"each step dropped; GE time from {src}):")
    base = [pct(v, .5) for (r, c), v in steps.items() if c == 1 and v]
    base_frame = [pct(v, .5) for (r, c), v in frame_ms.items() if c == 1 and v]
    b = pct(base, .5) if base else 0
    bf = pct(base_frame, .5) if base_frame else 0
    print(f"  {'toggle':20s} {'GE ms':>8s} {'delta':>8s} {'% of GE':>8s} {'frame ms':>9s} {'delta':>8s}")
    print(f"  {'(baseline)':20s} {b / 1000:8.2f} {'':>8s} {'':>8s} {bf / 1000:9.2f}")
    for k, nm in enumerate(names):
        vs = [pct(v, .5) for (r, c), v in steps.items() if c == 2 + k and v]
        fs = [pct(v, .5) for (r, c), v in frame_ms.items() if c == 2 + k and v]
        if not vs:
            continue
        g, fm = pct(vs, .5), pct(fs, .5)
        share = 100.0 * (b - g) / b if b else 0.0
        print(f"  {nm[:20]:20s} {g / 1000:8.2f} {(g - b) / 1000:+8.2f} {share:7.1f}% {fm / 1000:9.2f} {(fm - bf) / 1000:+8.2f}")
        if "scissor" in nm.lower() and b and share > 0:
            print(f"    -> the 1-pixel scissor removes almost all pixel work: fill (pixels) is about {share:.0f}% of the "
                  f"GE time, the rest is vertices, state and commands")

def cmd_summary(cap, args):
    frames = frame_slice(cap, args.frames, args.warmup)
    env, cal = cap.get("env", {}), cap.get("cal", {})
    print(f"build {cap['build']}  clock {env.get('mhz', 0):.1f} MHz (getters {env.get('getter_cpu')}/"
          f"{env.get('getter_bus')})  frames {len(frames)}  profiler RAM {env.get('prof_bytes', 0) // 1024} KB  "
          f"sampler {env.get('sampler_hz', 0)} Hz")
    print(f"calibration ns: timer {cal.get('timer')}  zone {cal.get('zone')} (best {cal.get('zone_best')})  zone inner "
          f"{cal.get('inner')}  hook pair {cal.get('hook')}  sample {cal.get('sample')} register-only / "
          f"{cal.get('sample_mem')} memory workload  wait pair {cal.get('wait')}  run clocks {cal.get('runclk')}")
    rh = cap.get("runh")
    if rh or cap.get("scene") or cap.get("notes"):
        why = {0: "saved by the port", 1: "scene change", 2: "shutdown"}.get(rh["reason"], rh["reason"]) if rh else "-"
        print(f"scene '{cap.get('scene', '')}' ({why})" + (
            f"; lowest free space inside the malloc arena {rh['heap_free_min'] / 1024:.0f} KB, lowest largest free block "
            f"{rh['max_free_min'] / 1024:.0f} KB" if rh and rh["heap_free_min"] != 0xFFFFFFFF else "") + (
            f"; battery {rh['battery']}% {rh['battery_mv']} mV, external power {rh['ac']}"
            if rh and rh["battery"] != 0xFFFFFFFF else ""))
        for ln in cap.get("notes", []):
            print(f"  note: {ln}")
    if not frames:
        return
    fus = [(f["t_end"] - f["t_begin"]) & 0xFFFFFFFF for f in frames]
    act = [max(0, fu - sum(f["wait"])) for fu, f in zip(fus, frames)]
    # the profiler's cost on the frame's work: its non-sampler terms plus only the samples that interrupted a
    # running registered thread (samples during waits cost idle time); recomputed here, so older captures that
    # counted every sample are corrected too
    sm = cap["samples"]
    cs = cal.get("sample", 0) / 1000.0
    cm = (cal.get("sample_mem") or cal.get("sample", 0)) / 1000.0
    prof, prof_hi = [], []
    for f in frames:
        ss = sm[f["smp_first"]:f["smp_first"] + f["smp_count"]]
        on = sum(1 for s in ss if s[2] != TRK_NONE and not (s[3] & 1))
        counted = on if cal.get("est_ver", 0) >= 1 else f["smp_count"]   # older captures counted every sample
        base = f["prof_us"] - counted * cs
        prof.append(base + on * cs)
        prof_hi.append(base + on * cm)
    extra_ns = cm > cs
    print(f"\nframe ms     median {pct(fus, .5) / 1000:.2f}  p95 {pct(fus, .95) / 1000:.2f}  max {max(fus) / 1000:.2f}")
    print(f"CPU active   median {pct(act, .5) / 1000:.2f}  p95 {pct(act, .95) / 1000:.2f}  (frame minus marked waits)")
    for k, name in enumerate(WAITS):
        w = [f["wait"][k] for f in frames]
        if any(w):
            print(f"wait {name:7s} median {pct(w, .5) / 1000:.2f}  p95 {pct(w, .95) / 1000:.2f}")
    vb = [f["vblanks"] for f in frames]
    print(f"vblanks per frame: " + ", ".join(f"{v}: {vb.count(v)}" for v in sorted(set(vb))))
    vc = defaultdict(int)
    for f in frames:
        vc[f["verdict"]] += 1
    print("verdict: " + ", ".join(f"{VERDICTS[v] if v < len(VERDICTS) else v}: {n}" for v, n in sorted(vc.items())))
    accounting(frames, fus)
    gediag_report(cap, frames, args)
    print(f"profiler's own cost per frame: median {pct(prof, .5):.0f} us  p95 {pct(prof, .95):.0f} us  "
          f"({100 * pct(prof, .5) / max(1, pct(fus, .5)):.1f}% of the median frame)"
          + (f"; up to {pct(prof_hi, .5):.0f} us if the code refills its cache after each sample" if extra_ns else ""))
    if cap.get("env", {}).get("run_clocks") and cap["threads"]:
        # A frame's run clocks are the change since the previous reading, which the device takes at frame end.
        # The first frame of a capture, and a frame after a stretch with no recorded frames (an A/B off block, a
        # load screen, the save of a capture), carry that whole stretch: PROFV2 b5 THREADS had 13.3 s of idle in
        # its first frame. Compare samples and run clocks over the frames that follow a recorded frame directly.
        all_frames = frames
        frames = [f for p_, f in zip(all_frames, all_frames[1:])
                  if ((f["t_begin"] - p_["t_end"]) & 0xFFFFFFFF) <= GAP_US]
        if not frames:
            frames = all_frames
        print(f"run clocks over {len(frames)} of {len(all_frames)} frames (left out: the first, and any that "
              f"begins more than {GAP_US} us after the previous recorded frame ended)")
        for i, (name, _) in enumerate(cap["threads"]):
            r = [f["run_us"][i] for f in frames]
            print(f"thread {name:12s} run median {pct(r, .5) / 1000:.2f} ms  p95 {pct(r, .95) / 1000:.2f}")
        idle = [f["idle_us"] for f in frames]
        print(f"idle thread          median {pct(idle, .5) / 1000:.2f} ms")
        # sampled shares against the run clocks (the kernel's own accounting), raw and after reattribution
        sm = cap["samples"]
        tot_run = sum(sum(f["run_us"]) + f["idle_us"] for f in frames) or 1
        ns = sum(f["smp_count"] for f in frames) or 1
        near, none, cover = cap.get("near_boundary", (0, 0, 0.0))
        print(f"samples vs run clocks: {near} of {none} 'nobody' samples lie within {REATTR_US} us before another "
              f"thread's wake (a uniform spread would put {100 * cover:.1f}% there); "
              f"{cap.get('reattributed', 0)} given back ('corrected'; --raw keeps them)")
        names = {i: n for i, (n, _) in enumerate(cap["threads"])}
        for i in list(names) + [TRK_NONE]:
            raw = sum(1 for f in frames for s_ in sm[f["smp_first"]:f["smp_first"] + f["smp_count"]] if s_[-1] == i)
            cor = sum(1 for f in frames for s_ in sm[f["smp_first"]:f["smp_first"] + f["smp_count"]] if s_[2] == i)
            run = sum(f["idle_us"] for f in frames) if i == TRK_NONE else sum(f["run_us"][i] for f in frames)
            label = "nobody / idle" if i == TRK_NONE else names[i]
            print(f"  {label:14s} samples raw {100 * raw / ns:6.2f}%  corrected {100 * cor / ns:6.2f}%  "
                  f"run clocks {100 * run / tot_run:6.2f}%")
        frames = all_frames
    if cap.get("version", 1) >= 2:
        def m(k):
            return pct([f[k] for f in frames], .5)
        print(f"memory per frame (median): allocs {m('allocs')}  frees {m('frees')}  bytes {m('alloc_bytes')}  live "
              f"blocks {m('live_blocks')}; heap used {m('heap_used') / 1024:.0f} KB (max {max(f['heap_used'] for f in frames) / 1024:.0f}), "
              f"largest free block {min(f['max_free'] for f in frames) / 1024:.0f} KB at its lowest")
        io_frames = [f for f in frames if f["io_calls"]]
        if io_frames:
            print(f"Memory Stick: {len(io_frames)} frames with I/O; per such frame median {pct([f['io_calls'] for f in io_frames], .5)} "
                  f"calls, {pct([f['io_bytes'] for f in io_frames], .5) / 1024:.0f} KB, "
                  f"{pct([f['io_us'] for f in io_frames], .5) / 1000:.2f} ms ({pct([f['io_main_us'] for f in io_frames], .5) / 1000:.2f} ms on the main thread); "
                  f"worst {max(f['io_us'] for f in io_frames) / 1000:.2f} ms")

    hw_report(cap, frames, getattr(args, "per", None))
    incl, selfs, calls, desc = zone_stats(cap, frames)
    cz = cal.get("zone", 0) / 1000.0
    ci = cal.get("inner", 0) / 1000.0
    n = len(frames)
    rows = []
    for zid, (name, file, line) in enumerate(cap["zones"]):
        if not calls[zid]:
            continue
        per_inc = [incl[zid].get(i, 0.0) for i in range(n)]
        per_self = [selfs[zid].get(i, 0.0) for i in range(n)]
        per_calls = [calls[zid].get(i, 0) for i in range(n)]
        per_desc = [desc[zid].get(i, 0) for i in range(n)]
        mc = pct(per_calls, .5)
        md = pct(per_desc, .5)
        inc50 = pct(per_inc, .5)
        comp_inc = inc50 - mc * ci - md * cz
        avg_call = inc50 / mc if mc else 0
        ok = avg_call > 5 * cz
        unc = md * cz * 0.02
        self50 = pct(per_self, .5)
        comp_self = self50 - mc * ci
        rows.append((inc50, name, mc, inc50, pct(per_inc, .95), comp_inc if ok else None, self50,
                     comp_self if ok else None, unc))
    rows.sort(reverse=True)
    print(f"\n{'zone':28s} {'calls':>6s} {'incl ms':>8s} {'p95':>8s} {'comp':>8s} {'self ms':>8s} {'comp':>8s}  "
          f"(median per frame; comp = minus the profiler's cost; '-' = zone under 5 x c_zone)")
    for _, name, mc, i50, i95, ci_, s50, cs, unc in rows:
        c1 = f"{ci_ / 1000:8.3f}" if ci_ is not None else f"{'-':>8s}"
        c2 = f"{cs / 1000:8.3f}" if cs is not None else f"{'-':>8s}"
        u = f" +-{unc / 1000:.3f}" if unc >= 1 else ""
        print(f"{name[:28]:28s} {mc:6.0f} {i50 / 1000:8.3f} {i95 / 1000:8.3f} {c1} {s50 / 1000:8.3f} {c2}{u}")


def cmd_trace(cap, args):
    out = []
    pid = 1
    for i, (name, _) in enumerate(cap["threads"] or [("main", 0)]):
        out.append({"ph": "M", "pid": pid, "tid": i, "name": "thread_name", "args": {"name": name}})
    out.append({"ph": "M", "pid": pid, "tid": 100, "name": "thread_name", "args": {"name": "frames"}})
    zones = cap["zones"]
    ev = cap["events"]
    base = cap["frames"][0]["t_begin"] if cap["frames"] else 0

    def ts(t):
        return ((t - base) & 0xFFFFFFFF)

    for f in cap["frames"]:
        fu = (f["t_end"] - f["t_begin"]) & 0xFFFFFFFF
        out.append({"ph": "X", "pid": pid, "tid": 100, "name": f"frame {f['index']} ({VERDICTS[f['verdict']]})",
                    "ts": ts(f["t_begin"]), "dur": fu,
                    "args": {"vblanks": f["vblanks"], "prof_us": f["prof_us"], "zones": f["zones"],
                             "hook_calls": f["hook_calls"]}})
        out.append({"ph": "C", "pid": pid, "name": "profiler us", "ts": ts(f["t_begin"]),
                    "args": {"prof": f["prof_us"]}})
        for c, (cname, _) in enumerate(cap["counters"]):
            out.append({"ph": "C", "pid": pid, "name": cname, "ts": ts(f["t_begin"]), "args": {cname: f["counters"][c]}})
        for e in ev[f["ev_first"]:f["ev_first"] + f["ev_count"]]:
            t0, t1, zid, d, kind = e
            name = ("wait " + WAITS[zid]) if kind == 1 else (zones[zid][0] if zid < len(zones) else f"zone {zid}")
            out.append({"ph": "X", "pid": pid, "tid": 0, "name": name, "ts": ts(t0), "dur": (t1 - t0) & 0xFFFFFFFF,
                        "cat": "wait" if kind == 1 else "zone"})
    for s in cap["samples"]:
        t, frame, slot, flags, zone, *fns = s
        out.append({"ph": "i", "pid": pid, "tid": slot if slot != TRK_NONE else 99, "s": "t", "name": "sample",
                    "ts": ts(t), "args": {"top": hex(fns[0]), "wait": flags & 1}})
    Path(args.out).write_text(json.dumps({"traceEvents": out, "displayTimeUnit": "ms"}))
    print(f"{args.out}: {len(out)} events")


def load_map(path):
    """Symbols from a GNU linker map (globals only) or from `psp-nm -n` output (statics too: preferred)."""
    import re
    pat_map = re.compile(r"^\s+0x0*([0-9a-fA-F]{8,16})\s+(\S+)\s*$")
    pat_nm = re.compile(r"^([0-9a-fA-F]{8})\s+([tTwW])\s+(\S+)\s*$")
    syms = []
    for line in open(path, encoding="utf-8", errors="replace"):
        m = pat_nm.match(line)
        if m:
            syms.append((int(m.group(1), 16), m.group(3)))
            continue
        m = pat_map.match(line)
        if m and not m.group(2).startswith((".", "0x")) and "=" not in m.group(2):
            syms.append((int(m.group(1), 16), m.group(2)))
    syms.sort()
    return syms


def cmd_funcs(cap, args):
    syms = load_map(args.map) if args.map else []
    addrs = [a for a, _ in syms]
    shift = 0
    if syms and cap.get("env"):
        init = dict((n, a) for a, n in syms).get("sprof_init")
        if init is not None:
            shift = cap["env"]["init_addr"] - init      # a PRX is relocated; an EBOOT gives 0

    def name(a):
        if not a:
            return None
        a -= shift
        i = bisect.bisect_right(addrs, a) - 1
        return syms[i][1] if i >= 0 else hex(a)

    by_thread = defaultdict(list)
    for s in cap["samples"]:
        by_thread[s[2]].append(s)
    tnames = {i: n for i, (n, _) in enumerate(cap["threads"])}
    folded = defaultdict(int)
    total = len(cap["samples"])
    print(f"{total} samples")
    for slot, ss in sorted(by_thread.items()):
        n = len(ss)
        tname = tnames.get(slot, "no registered thread" if slot == TRK_NONE else f"slot {slot}")
        waits = sum(1 for s in ss if s[3] & 1)
        print(f"\n{tname}: {n} samples ({100 * n / max(1, total):.1f}%), marked waiting {waits}")
        selfc, totc = defaultdict(int), defaultdict(int)
        for s in ss:
            fns = [name(a) for a in s[5:11] if a]
            moved = len(s) > 11 and s[-1] == TRK_NONE and s[2] != TRK_NONE
            top = fns[0] if fns else ("(kernel, entering or leaving a wait)" if moved else "(not instrumented)")
            selfc[top] += 1
            for f in set(fns) or {top}:
                totc[f] += 1
            folded[";".join([tname] + list(reversed(fns or [top])))] += 1
        print(f"  {'function':40s} {'self %':>8s} {'+-':>6s} {'total %':>8s}")
        for f, c in sorted(selfc.items(), key=lambda x: -x[1])[:args.top]:
            p = c / n
            print(f"  {f[:40]:40s} {100 * p:8.2f} {196 * math.sqrt(p * (1 - p) / n):6.2f} {100 * totc[f] / n:8.2f}")
    if args.folded:
        Path(args.folded).write_text("".join(f"{k} {v}\n" for k, v in sorted(folded.items())))
        print(f"\n{args.folded}: {len(folded)} stacks")


def cmd_compare(a, b, args):
    for label, cap in (("A", a), ("B", b)):
        fr = frame_slice(cap, None, args.warmup)
        fus = [(f["t_end"] - f["t_begin"]) & 0xFFFFFFFF for f in fr]
        print(f"{label}: build {cap['build']} frames {len(fr)} median {pct(fus, .5) / 1000:.2f} ms p95 "
              f"{pct(fus, .95) / 1000:.2f}")
    za = zone_stats(a, frame_slice(a, None, args.warmup))[0]
    zb = zone_stats(b, frame_slice(b, None, args.warmup))[0]
    names_b = {n: i for i, (n, _, _) in enumerate(b["zones"])}
    print(f"\n{'zone':28s} {'A ms':>8s} {'B ms':>8s} {'diff':>8s} {'diff %':>7s}")
    for i, (n, _, _) in enumerate(a["zones"]):
        j = names_b.get(n)
        va = pct(list(za[i].values()), .5) / 1000 if za[i] else 0
        vb = pct(list(zb[j].values()), .5) / 1000 if j is not None and zb[j] else 0
        d = vb - va
        print(f"{n[:28]:28s} {va:8.3f} {vb:8.3f} {d:+8.3f} {100 * d / va if va else 0:+7.1f}")


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    s = sub.add_parser("summary"); s.add_argument("capture"); s.add_argument("--frames"); s.add_argument("--warmup", type=int, default=0)
    s.add_argument("--per", help="also give each zone's hardware counters per unit of this counter (e.g. draws): "
                   "the zone's sum in a frame / the counter's value in that frame, median over frames")
    s.add_argument("--gediag-skip", type=int, default=3, dest="gediag_skip",
                   help="frames dropped at the start of every GEDIAG step (default 3)")
    s.add_argument("--raw", action="store_true", help="keep 'nobody' samples just before another thread's wake as they are "
                   "(by default they go to that thread, see reattribute())")
    s.add_argument("--reattribute", action="store_true", help=argparse.SUPPRESS)   # the default since 2026-12-10
    t = sub.add_parser("trace"); t.add_argument("capture"); t.add_argument("-o", "--out", default="trace.json")
    f = sub.add_parser("funcs"); f.add_argument("capture"); f.add_argument("map", nargs="?"); f.add_argument("--folded"); f.add_argument("--top", type=int, default=25)
    c = sub.add_parser("compare"); c.add_argument("a"); c.add_argument("b"); c.add_argument("--warmup", type=int, default=0)
    args = ap.parse_args(argv)
    global REATTRIBUTE
    REATTRIBUTE = not getattr(args, "raw", False)
    if args.cmd == "compare":
        cmd_compare(load(args.a), load(args.b), args)
        return
    cap = load(args.capture)
    {"summary": cmd_summary, "trace": cmd_trace, "funcs": cmd_funcs}[args.cmd](cap, args)


if __name__ == "__main__":
    main()
