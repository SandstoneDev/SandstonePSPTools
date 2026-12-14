#!/usr/bin/env python3
"""hwcheck.py - static check of a linked PSP ELF against write-table item K3 (sprof2_hw.c).

Usage: psp-objdump -d GAME.elf > GAME.dis; python hwcheck.py GAME.dis

Rules (SandstonePSPTools docs/PROFILER_V2_KERNEL_WRITE_TABLE.md, K3):
  - no mtc0 / ctc0 / eret / cache instruction anywhere;
  - an address built from 0xBC00.... (lui 0xbc00) only in k_open / k_close; only its word 0x30 (0xBC000030) is
    loaded or stored, as a word;
  - an address built from 0xBC40.... (lui 0xbc40) only in k_open / k_close / k_reenable / k_snap / k_clear;
    stores only to word 0 (the enable); no access at offset >= 0x50;
  - an address built from 0x5C40.... (lui 0x5c40: the user window) only in sprof2_hw.c's user functions; never a
    store through it; no load at offset >= 0x50.
Analysis: per function, a may-dataflow over the control-flow graph (branch delay slots and branch-likely
included): a register "may hold" a base after `lui r,0x....`; addiu / addu / ori / or / move from such a register
keep it; any other write clears it; a call (jal/jalr) clears the caller-saved registers. Every load and store whose
base register may hold a base is checked. Over-approximation only makes the check stricter.
Exit code 0 = pass, 1 = a violation (each printed).
"""
import re
import sys

BASES = {"bc00": "bus", "bc40": "perf", "5c40": "window"}
ALLOWED_FN = {
    "bus": {"k_open", "k_close"},
    "perf": {"k_open", "k_close", "k_reenable", "k_snap", "k_clear"},
    "window": {"hw_zone_begin", "hw_zone_end", "hw_frame_begin", "hw_frame_end", "open_window", "calibrate",
               "snap20", "attach", "sprof_hw_attach", "sprof_hw__attach_kernel", "power_cb", "power_thread"},
}
PRIV = re.compile(r"\s(mtc0|ctc0|eret|cache)\s")
FN = re.compile(r"^([0-9a-f]+) <([^>]+)>:$")
INS = re.compile(r"^\s*([0-9a-f]+):\s+[0-9a-f]{8}\s+(\S+)\s*(.*)$")
MEM = re.compile(r"^(-?\d+)\(([a-z0-9]+)\)$")
TGT = re.compile(r"\b([0-9a-f]+)\s*<")
CALLER_SAVED = {"at", "v0", "v1", "a0", "a1", "a2", "a3", "t0", "t1", "t2", "t3", "t4", "t5", "t6", "t7", "t8",
                "t9", "ra"}
LOADS = ("lw", "lh", "lhu", "lb", "lbu", "lwl", "lwr", "ll")
STORES = ("sw", "sh", "sb", "swl", "swr", "sc")
COND_BR = {"beq", "bne", "beqz", "bnez", "blez", "bgtz", "bltz", "bgez", "bc1t", "bc1f", "bltzal", "bgezal",
           "bvf", "bvt", "bvtl", "bvfl"}
LIKELY = {"beql", "bnel", "beqzl", "bnezl", "blezl", "bgtzl", "bltzl", "bgezl", "bc1tl", "bc1fl"}


def parse(path):
    funcs, cur = [], None
    for line in open(path, encoding="utf-8", errors="replace"):
        line = line.rstrip("\n")
        m = FN.match(line)
        if m:
            cur = (m.group(2), [])
            funcs.append(cur)
            continue
        m = INS.match(line)
        if m and cur is not None:
            a = m.group(3).split("#")[0].strip()
            args = [x.strip() for x in a.split(",")] if a else []
            cur[1].append((int(m.group(1), 16), m.group(2), args, line.strip()))
    return funcs


def base_name(fn):
    return fn.split(".")[0]


def succ(ins, i):
    """successor indices of instruction i (delay slots modelled)"""
    n = len(ins)
    _, op, args, _ = ins[i]
    def idx_of(addr):
        for k, x in enumerate(ins):
            if x[0] == addr:
                return k
        return None
    def target():
        if args:
            m = TGT.search(args[-1]) or re.match(r"^([0-9a-f]+)$", args[-1])
            if m:
                return idx_of(int(m.group(1), 16))
        return None
    # the instruction in a delay slot: its successor is decided by the branch before it
    if i > 0:
        _, pop, pargs, _ = ins[i - 1]
        if pop in COND_BR or pop in LIKELY or pop in ("b", "j", "jr", "jal", "jalr", "bal"):
            res = []
            t = None
            if pargs:
                m = TGT.search(pargs[-1]) or re.match(r"^([0-9a-f]+)$", pargs[-1])
                if m:
                    t = idx_of(int(m.group(1), 16))
            if pop in ("jr",):
                return []                      # return (or computed jump: leave the function)
            if pop in ("jal", "jalr", "bal"):
                return [i + 1] if i + 1 < n else []
            if t is not None:
                res.append(t)
            if pop in COND_BR and i + 1 < n:
                res.append(i + 1)
            return res
    if op in LIKELY:
        res = [i + 1]                          # taken: the slot runs, then the target (slot rule above)
        if i + 2 < n:
            res.append(i + 2)                  # not taken: the slot is skipped
        return res
    return [i + 1] if i + 1 < n else []


def transfer(state, ins, i, calls_clear):
    _, op, args, _ = ins[i]
    s = {r: set(v) for r, v in state.items()}
    if op == "lui" and len(args) == 2:
        v = args[1].lower().replace("0x", "").zfill(4)
        kind = BASES.get(v)
        if kind:
            s[args[0]] = {kind}
        else:
            s.pop(args[0], None)
    elif op in LOADS or op in ("lwc1", "lv.s", "lv.q", "ulv.q"):
        if args and op in LOADS:
            s.pop(args[0], None)
    elif op in STORES or op.startswith(("b", "j")) or op in ("nop", "sync", "teq", "break", "syscall"):
        pass
    elif op in ("addiu", "addu", "ori", "or", "move") and args:
        kinds = set()
        for a in args[1:]:
            kinds |= s.get(a, set())
        if kinds:
            s[args[0]] = kinds
        else:
            s.pop(args[0], None)
    elif args and re.match(r"^[a-z][a-z0-9]*$", args[0]):
        s.pop(args[0], None)
    # a call clears the caller-saved registers after its delay slot
    if i > 0 and ins[i - 1][1] in ("jal", "jalr", "bal"):
        for r in CALLER_SAVED:
            s.pop(r, None)
    return s


def merge(a, b):
    out = {r: set(v) for r, v in a.items()}
    changed = False
    for r, v in b.items():
        if not v <= out.get(r, set()):
            out.setdefault(r, set()).update(v)
            changed = True
    return out, changed


def check_function(name, ins, bad, seen):
    n = len(ins)
    instate = [None] * n
    if not n:
        return
    instate[0] = {}
    work = [0]
    while work:
        i = work.pop()
        out = transfer(instate[i], ins, i, True)
        for j in succ(ins, i):
            if j is None or j >= n:
                continue
            if instate[j] is None:
                instate[j] = {r: set(v) for r, v in out.items()}
                work.append(j)
            else:
                instate[j], ch = merge(instate[j], out)
                if ch:
                    work.append(j)
    fn = base_name(name)
    for i, (_, op, args, line) in enumerate(ins):
        st = instate[i] if instate[i] is not None else {}
        if op == "lui" and len(args) == 2:
            kind = BASES.get(args[1].lower().replace("0x", "").zfill(4))
            if kind:
                seen[kind].add(fn)
                if fn not in ALLOWED_FN[kind]:
                    bad.append(f"{name}: builds a {kind} base outside its allowed functions: {line}")
        if (op in LOADS or op in STORES) and len(args) == 2:
            mm = MEM.match(args[1])
            if not mm:
                continue
            off, base = int(mm.group(1)), mm.group(2)
            store = op in STORES
            for kind in st.get(base, ()):
                if kind == "bus":
                    if off != 0x30 or op not in ("sw", "lw"):
                        bad.append(f"{name}: {op} at 0xBC00xxxx{off:+#x} (only a word at +0x30): {line}")
                    if fn not in ALLOWED_FN["bus"]:
                        bad.append(f"{name}: bus register access outside k_open/k_close: {line}")
                elif kind == "perf":
                    if off >= 0x50 or off < 0:
                        bad.append(f"{name}: counter-block access at {off:+#x} (>= 0x50 or negative): {line}")
                    if store and off != 0:
                        bad.append(f"{name}: store to counter word {off // 4} (only the enable, word 0): {line}")
                    if fn not in ALLOWED_FN["perf"]:
                        bad.append(f"{name}: counter-block access outside the k_* functions: {line}")
                elif kind == "window":
                    if store:
                        bad.append(f"{name}: store through the user window: {line}")
                    if off >= 0x50 or off < 0:
                        bad.append(f"{name}: window load at {off:+#x} (>= 0x50 or negative): {line}")


def main(path):
    bad, seen = [], {k: set() for k in BASES.values()}
    for line in open(path, encoding="utf-8", errors="replace"):
        if PRIV.search(line):
            bad.append(f"privileged instruction: {line.strip()}")
    for name, ins in parse(path):
        check_function(name, ins, bad, seen)
    for kind, fns in seen.items():
        print(f"{kind:6s} base built in: {', '.join(sorted(fns)) or '(none)'}")
    if bad:
        print(f"FAIL: {len(bad)} violation(s)")
        for b in bad:
            print("  " + b)
        return 1
    print("PASS: only the K3 accesses (0xBC000030 word in k_open/k_close; stores to the enable word only; reads "
          "below 0x50; no store through the window; no privileged instruction)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1]))
