#!/usr/bin/env python3
"""Static recompiler: Mario Kart DS ARM9 code (static module, ITCM, overlay 1) -> C.

    python3 tools/recomp/recomp.py extracted/code build/gen [--seeds functions.csv]

Reads the code extracted from the player's ROM by tools/nds/rom.py and writes C into build/gen
(gitignored: generated code is derived from the game). One C function per guest function; guest
registers are C locals, synced to the context at calls, returns and system instructions.
"""
import argparse
import csv
import json
import os
import re
import struct
import sys
from collections import defaultdict

sys.path.insert(0, os.path.dirname(__file__))
import cpu  # noqa: E402
from cpu import REG, COND, hexc  # noqa: E402

# Overlay 0 (online play) and 3 (Wi-Fi setup) are not part of the port.
OVERLAYS = {1: "ov1"}


SHARED = {}


def shared(s):
    """The one copy of a register or flag set (never changed in place). There are few different ones and millions of
    uses; with a set for each, the browser builder took more memory than a phone gives a page."""
    s = frozenset(s)
    return SHARED.setdefault(s, s)


NONE = shared(())


class Space:
    """A set of memory segments that can be executed together (static code + at most one overlay)."""

    def __init__(self, name, segs, own):
        self.name = name
        self.segs = segs  # [(addr, bytes)]
        self.own = own  # [(lo, hi)] ranges whose functions belong to this space

    def mem(self, addr, size):
        for base, data in self.segs:
            if base <= addr and addr + size <= base + len(data):
                o = addr - base
                return int.from_bytes(data[o : o + size], "little")
        return None

    def owns(self, addr):
        return any(lo <= addr < hi for lo, hi in self.own)

    def in_code(self, addr):
        return any(base <= addr < base + len(d) for base, d in self.segs)


class Func:
    def __init__(self, space, addr, thumb):
        self.space = space
        self.addr = addr
        self.thumb = thumb
        self.insns = {}  # addr -> Insn
        self.succ = {}  # addr -> [addr] intra-function successors
        self.tail = {}  # addr -> (target, thumb) for branches that leave the function
        self.calls = []
        self.bad = []

    @property
    def name(self):
        return f"{'F' if self.space.name == 'main' else 'F' + self.space.name[2:]}_{self.addr:08X}"


def find_jt_bound(f, ins):
    """For `add pc, pc, rX, lsl #2`: CodeWarrior puts a table of B instructions after the default
    branch, so the run of B instructions is the table. Without one (computed entry into unrolled
    code) any instruction up to the next exit can be the target."""
    n = 0
    while n < 1024:
        w = f.space.mem(ins.addr + 8 + 4 * n, 4)
        if w is None or (w & 0x0F000000) != 0x0A000000 or (w >> 28) == 0xF:
            break
        n += 1
    if n:
        return n - 1
    a = ins.addr + 8
    while n < 512:
        i2 = cpu.decode(f.space.mem, a, False)
        if i2 is None or i2.kind == "halt":
            return None
        n += 1
        if i2.terminal():
            return n - 1
        a += 4
    return None


def thumb_switch(space, ins):
    """CodeWarrior Thumb switch:  cmp rI,#N; bhi; adds rX,rI,rI; add rX,pc; ldrh rX,[rX,#o];
    lsls rX,rX,#16; asrs rX,rX,#16; add rX,pc; bx rX  ->  (rI, [targets])."""
    rx = ins.treg
    if rx is None or rx > 7:
        return None
    h = lambda a: space.mem(a, 2)
    a = ins.addr - 2
    if h(a) != (0x4478 | rx):
        return None
    base2 = a + 4
    a -= 2
    if h(a) == (0x1400 | (rx << 3) | rx) and h(a - 2) == (0x0400 | (rx << 3) | rx):
        a -= 4
    w = h(a)
    if (w & 0xF800) != 0x8800 or (w & 7) != rx or ((w >> 3) & 7) != rx:
        return None
    off = ((w >> 6) & 31) * 2
    a -= 2
    if h(a) != (0x4478 | rx):
        return None
    base1 = a + 4
    a -= 2
    w = h(a)
    if (w & 0xFE00) == 0x1800 and (w & 7) == rx and ((w >> 3) & 7) == ((w >> 6) & 7):
        ri = (w >> 3) & 7
    elif (w & 0xFFC0) == 0x0040 and (w & 7) == rx:
        ri = (w >> 3) & 7
    else:
        return None
    n = None
    for back in range(1, 8):
        w = h(a - 2 * back)
        if w is not None and (w & 0xFF00) == (0x2800 | (ri << 8)):
            # `cmp rI,#0; blt default` is the lower bound of a signed switch: the upper one is before it
            nxt = h(a - 2 * back + 2)
            if nxt is not None and (nxt & 0xFF00) in (0xDB00, 0xD400):
                continue
            n = w & 0xFF
            break
    if n is None:
        return None
    targets = []
    for k in range(n + 1):
        v = h(base1 + off + 2 * k)
        v = v - 0x10000 if v & 0x8000 else v
        targets.append((base2 + v) & ~1)
    return ri, targets


TRAVERSED = {}  # (space, addr, thumb) -> (Func, [(target, mode, was it an entry in that mode)])


def traverse(space, addr, thumb, entries):
    """Collects the instructions of the function at addr. Branches to other entries are tail calls.
    Discovery walks every function again each round; one whose answers from entries did not change is
    the same function, so it is kept."""
    k = (space.name, addr, thumb)
    hit = TRAVERSED.get(k)
    if hit is not None:
        get = entries.get
        for t, th, was in hit[1]:
            if (get(t) == th) != was:
                break
        else:
            return hit[0]
    asked = []
    f = traverse_new(space, addr, thumb, entries, asked)
    TRAVERSED[k] = (f, asked)
    return f


def traverse_new(space, addr, thumb, entries, asked):
    f = Func(space, addr, thumb)
    work = [(addr, thumb)]
    while work:
        a, th = work.pop()
        if a in f.insns:
            continue
        ins = cpu.decode(space.mem, a, th)
        if ins is None:
            f.bad.append((a, "outside code"))
            continue
        ins.fuse, ins.fdef, ins.wregs = shared(ins.fuse), shared(ins.fdef), shared(ins.wregs)
        f.insns[a] = ins
        succ = []
        # `mov lr, pc` + `bx rX` (ARMv4 indirect call)
        if ins.kind == "jreg" and not th and ins.treg is not None and space.mem(a - 4, 4) == 0xE1A0E00F:
            ins.kind = "callr"
            ins.wregs = shared({14})
        if ins.kind == "jreg" and th and ins.cond == 14:
            sw = thumb_switch(space, ins)
            if sw:
                # the index register may be the one holding the target: switch on the target
                ins.kind = "jt"
                ins.jt_targets = sw[1]
                ins.jt_reg = ("addr", ins.treg)
        if ins.kind == "halt":
            f.bad.append((a, ins.text))
        if ins.kind == "jt" and ins.jt_targets is not None:
            succ += ins.jt_targets
        elif ins.kind == "jt":
            n = find_jt_bound(f, ins)
            if n is None:
                f.bad.append((a, "jump table without bound"))
                ins.kind = "halt"
                ins.gen = lambda live, a=a: [f"cpu_fault(c, {hexc(a)}, \"jump table\");"]
            else:
                ins.jt_targets = [a + 8 + 4 * k for k in range(n + 1)]
                succ += ins.jt_targets
        if ins.kind == "b":
            t = ins.target
            # a known entry in the same mode is a tail call; one recorded in the other mode is a
            # wrong guess about that entry, so the code is followed inline here
            if t != addr:
                asked.append((t, ins.tthumb, entries.get(t) == ins.tthumb))
            if (t in entries and t != addr and entries[t] == ins.tthumb) or not space.owns(t):
                f.tail[a] = (t, ins.tthumb)
            else:
                succ.append(t)
                work.append((t, ins.tthumb))
        if ins.kind == "call":
            f.calls.append((ins.target, ins.tthumb))
        if not ins.terminal():
            n = ins.end
            if n != addr:
                asked.append((n, th, entries.get(n) == th))
            if n in entries and n != addr and entries[n] == th:
                f.tail[("fall", a)] = (n, th)
            else:
                succ.append(n)
                work.append((n, th))
        for t in (ins.jt_targets or []):
            work.append((t, th))
        f.succ[a] = succ
    return f


OVL_LO, OVL_HI = 0x021804C0, 0x021E0000


def overlay_addr(a, space):
    return space.name != "main" and space.owns(a)


# --- Dataflow ---------------------------------------------------------------------------------

def preds_of(f):
    p = defaultdict(list)
    for a, ss in f.succ.items():
        for s in ss:
            p[s].append(a)
    return p


def flag_liveness(f):
    """live_out[a] = flags that may be read after instruction a (before being redefined)."""
    live_in = {a: NONE for a in f.insns}
    live_out = {a: NONE for a in f.insns}
    changed = True
    order = sorted(f.insns, reverse=True)
    while changed:
        changed = False
        for a in order:
            ins = f.insns[a]
            out = set()
            for s in f.succ[a]:
                out |= live_in.get(s, set())
            if ins.kind in ("call", "callr", "swi"):
                out = set()  # callee's flags are not relied on
            kill = ins.fdef if ins.cond == 14 else set()
            new_in = ins.uses() | (out - kill)
            if ins.sys:
                new_in |= cpu.NZCV
            if out != live_out[a] or new_in != live_in[a]:
                live_out[a], live_in[a] = shared(out), shared(new_in)
                changed = True
    return live_out


ALL15 = frozenset(range(15))


def dirty_regs(f, native_entry=False, is_native=lambda t: False, need=lambda t: None):  # noqa: C901
    """dirty_in[a] = registers possibly modified since entry or the last sync, before a. A function
    with the native calling convention has nothing in the context at entry; a call to one is not a
    sync point, and leaves the context with whatever its own legacy calls put there."""
    dirty_in = {a: set() for a in f.insns}
    dirty_out = {a: set() for a in f.insns}
    preds = preds_of(f)
    changed = True
    order = sorted(f.insns)
    while changed:
        changed = False
        for a in order:
            ins = f.insns[a]
            din = set()
            for p in preds.get(a, []):
                din |= dirty_out[p]
            if native_entry and a == f.addr:
                din |= ALL15
            if ins.kind == "call" and is_native(ins.target & ~1):
                dout = set(ALL15)
            elif ins.kind in ("call", "callr", "swi") or ins.sys:
                nd = need(ins.target & ~1) if ins.kind == "call" else None
                # synced at the call (only what the callee needs: the rest stays dirty); reloaded after it
                dout = set() if nd is None else din - nd - {0, 1, 2, 3, 12, 14}
                if ins.cond != 14:
                    dout = din | ins.wregs
            else:
                dout = din | ins.wregs
            if din != dirty_in[a] or dout != dirty_out[a]:
                dirty_in[a], dirty_out[a] = din, dout
                changed = True
    return dirty_in, dirty_out


# --- Inlining ---------------------------------------------------------------------------------
#
# Half of the calls a race frame makes go to functions of 16 instructions or less, and a call costs
# about 60 MIPS instructions of register sync, prologue and epilogue. Small functions are copied
# into their callers: the copy works on the caller's register locals (exact ARM semantics, pushes
# and pops included), its returns continue after the call site, a return elsewhere dispatches as the
# called function would. Copies are keyed (site << 32) | address.

INLINE_MAX = int(os.environ.get("RECOMP_INLINE_MAX", "24"))  # instructions (0: no inlining)


def inline_candidate(g, hle):
    # (the string routines keep LDR rotation by function: copied elsewhere they would lose it)
    if g.addr in hle or (g.addr & ~1) in HLE_INLINE or g.addr in ROT_FUNCS or g.bad or g.tail or \
            len(g.insns) > INLINE_MAX:
        return False
    for a, ins in g.insns.items():
        if ins.kind in ("jt", "halt") or ins.sys:
            return False
        if ins.kind == "call" and (ins.target & ~1) == g.addr:
            return False
    return True


def inline_calls(f, funcs_main, funcs_own, hle):  # funcs_*: the inline candidates
    site = 0
    for a in sorted(k for k in f.insns if k < (1 << 32)):
        ins = f.insns[a]
        if ins.kind != "call":
            continue
        t = ins.target & ~1
        g = funcs_own.get(t) if f.space.owns(t) else None
        if g is None:
            g = funcs_main.get(t)
        if g is None or g.thumb != ins.tthumb or g is f or (a + ins.size) not in f.insns:
            continue  # (a call whose return falls into another function stays a call)
        site += 1
        kb = site << 32
        g2 = traverse_new(g.space, g.addr, g.thumb, {}, [])  # (a copy of its own: changed below)
        if g2.bad or g2.tail or len(g2.insns) > INLINE_MAX:
            continue
        ret = ins.end | (1 if ins.thumb else 0)
        cont = a + ins.size
        for ga, gi in g2.insns.items():
            gi.kbase = kb
            f.insns[kb | ga] = gi
            if gi.kind in ("jreg", "ldpc"):  # returns, conditional ones too
                gi.iret, gi.icont = ret, cont
                f.succ[kb | ga] = [cont] + [kb | x for x in g2.succ.get(ga, [])]
            else:
                f.succ[kb | ga] = [kb | x for x in g2.succ.get(ga, [])]
        ins.kind = "icall"
        ins.iret = ret
        ins.target = kb | g.addr
        f.succ[a] = [kb | g.addr] + ([cont] if ins.cond != 14 else [])


# --- Native calling convention: which functions qualify ----------------------------------------
#
# A function qualifies when it takes nothing but r0-r3 and sp (r4-r12 and the flags are not read
# before being written, except by the prologue's push of the callee-saved registers, whose values only
# go to the stack and come back in the epilogue) and no caller reads r2, r3 or r12 after calling it
# (a result in those would need the context). Register reads are taken from the C each instruction
# emits; anything unusual counts as reading every register.

REG_TOKEN = re.compile(r"\b(r1[0-2]|r[0-9]|sp|lr)\b(\s*=(?!=))?")
REG_NUM = {n: i for i, n in enumerate(cpu.REG)}
ALL_REGS = set(range(15))


def insn_reads(f, ins, live_flags, entries, args):
    """Registers ins reads (an over-approximation; a push of callee-saved registers reads none of r4-r11
    and lr, whose values only come back by the pop). args(target) is what a callee reads of r0-r3."""
    k = ins.kind
    if k == "jt" and not ins.sys:  # a jump table reads its index (or target) register, nothing else
        return {ins.jt_reg[1] if isinstance(ins.jt_reg, tuple) else ins.jt_reg}
    if ins.sys or k in ("swi", "halt"):
        return set(ALL_REGS)
    if k == "call":
        return args(ins.target & ~1) | {13}
    if k == "callr":
        return {0, 1, 2, 3, 13, ins.treg}
    if k == "b":
        if ins.addr in f.tail and not ins.kbase:
            return args(f.tail[ins.addr][0] & ~1, True) | {13}  # tail call: the arguments, and r4-r12 if it reads them
        return set()
    if k == "icall":
        return set()
    if ins.lit is not None and f.space.mem(ins.lit, 4) is not None:
        return set()
    if ins.gen is None:
        return set(ALL_REGS)
    try:
        text = " ".join(ins.gen(live_flags))
    except Exception:
        return set(ALL_REGS)
    reads = set()
    for m in REG_TOKEN.finditer(text):
        if not m.group(2):
            reads.add(REG_NUM[m.group(1)])
    if k == "jt" and isinstance(ins.jt_reg, int):
        reads.add(ins.jt_reg)
    if k in ("jreg", "ldpc") and ins.iret is None:
        reads |= {0, 1, 13}  # a return: the result and sp
    if ins.kind == "seq" and (ins.text.startswith("stmdb sp!") or ins.text.startswith("push")):
        reads -= set(range(4, 12)) | {14}  # (saved for the matching pop; a read of the slot is not seen)
    return reads


def live_static(f, flive):
    """What reg_liveness needs of f that does not depend on its callees: predecessors, the registers
    each instruction reads (calls and tail calls left out, listed apart) and writes."""
    preds = preds_of(f)
    reads, ask = {}, []
    for a, ins in f.insns.items():
        if ins.kind in ("call", "b") and not (ins.sys):
            ask.append(a)
        else:
            reads[a] = shared(insn_reads(f, ins, flive[a], None, None))
    defs = {}
    for a, ins in f.insns.items():
        d = set(ins.wregs)
        if ins.kind in ("call", "callr"):
            d |= {0, 1, 2, 3, 12, 14}
        defs[a] = shared(d) if ins.cond == 14 else NONE
    # a conditional write completed by the opposite condition shortly before it (movne r6 / moveq r6,
    # flags unchanged in between, straight-line code) writes the register either way
    for b, ins in f.insns.items():
        if ins.cond == 14 or ins.kind != "seq" or not ins.wregs:
            continue
        x = b
        for _ in range(4):
            p = preds.get(x, [])
            if len(p) != 1:
                break
            x = p[0]
            prv = f.insns[x]
            if prv.kind != "seq":
                break
            if prv.cond == (ins.cond ^ 1):
                defs[b] = shared(defs[b] | (prv.wregs & ins.wregs))
            if prv.fdef and prv.cond == 14:
                break
    return preds, reads, ask, defs


def reg_liveness(f, flive, args, st=None):
    """live_in, live_out per instruction key (registers), over the function with its inlined copies."""
    preds, reads0, ask, defs = st or live_static(f, flive)
    reads = dict(reads0)
    for a in ask:
        reads[a] = insn_reads(f, f.insns[a], flive[a], None, args)
    # an instruction that falls into another function's entry: that function's arguments (and the r4-r12
    # it reads on entry) are read after it
    fall = {k[1]: args(t & ~1, True) | {13} for k, (t, _) in f.tail.items() if isinstance(k, tuple) and k[0] == "fall"}
    live_in = {a: NONE for a in f.insns}
    live_out = {a: NONE for a in f.insns}
    work = list(f.insns)
    while work:
        a = work.pop()
        out = set(fall.get(a, ()))
        for s in f.succ.get(a, []):
            out |= live_in.get(s, set())
        new_in = reads[a] | (out - defs[a])
        live_out[a] = shared(out)
        if new_in != live_in[a]:
            live_in[a] = shared(new_in)
            work.extend(preds.get(a, []))
    return live_in, live_out


def native_analysis(result):
    """(functions, entry_bad, ret_bad, flag live-ins, arguments): who reads r4-r12 on entry, whose
    callers read r2/r3/r12 after the call, who reads the flags on entry, what each reads of r0-r3."""
    allf = {}
    for funcs in result.values():
        for f in funcs.values():
            if not f.bad:
                allf.setdefault(f.addr, f)
    arg_sets = {a: {0, 1, 2, 3} for a in allf}  # what each function reads of r0-r3 (narrowed below)
    # and of r4-r12 on entry: a tail call to it reads them too (the function that falls into it has to
    # hold the values, so it is not native either: F_01FFEEF8 fell into 01FFEF08, which reads r4-r11,
    # with its own registers zeroed). (Calls with BL are left as they were: a callee that reads r4-r12
    # is an over-approximation nearly always, a system instruction counted as reading everything.)
    ent_sets = {a: set() for a in allf}

    def args(t, tail=False):
        return arg_sets.get(t, {0, 1, 2, 3}) | (ent_sets.get(t, set()) if tail else set())

    flives = {a: flag_liveness(f) for a, f in allf.items()}
    lives = {}
    statics = {a: live_static(f, flives[a]) for a, f in allf.items()}

    def runner(args):
        """reg_liveness, run again only for a function whose callees' answers changed."""
        kept = {}

        def run(a, f):
            hit = kept.get(a)
            if hit is not None and all(args(t, tail) == v for (t, tail), v in hit[0].items()):
                return hit[1]
            seen = {}

            def ask(t, tail=False):
                v = args(t, tail)
                seen[(t, tail)] = v
                return v

            li, lo = reg_liveness(f, flives[a], ask, statics[a])
            # (only what is asked for below is kept: live-ins at the entry, live-outs of the calls)
            r = ({f.addr: li.get(f.addr, NONE)}, {k: lo[k] for k, ins in f.insns.items() if ins.kind == "call"})
            kept[a] = (seen, r)
            return r
        return run

    run = runner(args)
    for rnd in range(40):  # callers' liveness depends on their callees' arguments: to a fixpoint
        changed = 0
        for a, f in sorted(allf.items(), reverse=True):  # (a fall-through's target first)
            li, lo = run(a, f)
            lives[a] = (li, lo)
            na = li.get(f.addr, set()) & {0, 1, 2, 3}
            ne = (li.get(f.addr, set()) & set(range(4, 13))) | ent_sets[a]  # (only grows: converges)
            if na != arg_sets[a] or ne != ent_sets[a]:
                arg_sets[a], ent_sets[a] = na, ne
                changed += 1
        if not changed:
            break
    print(f"register liveness: {rnd + 1} rounds" + ("" if not changed else f", {changed} functions still changing"))
    entry_bad, ret_bad, flags_in = {}, defaultdict(set), set()
    for a, f in allf.items():
        li, lo = lives[a]
        ent = li.get(f.addr, set()) & set(range(4, 13))
        if ent:
            entry_bad[a] = ent
        e = f.insns.get(f.addr)
        if e is not None and (e.uses() or (flives[a].get(f.addr, set()) - (e.fdef if e.cond == 14 else set()))):
            flags_in.add(a)
        for k, ins in f.insns.items():
            if ins.kind == "call":
                after = lo[k] & {2, 3, 12}
                if after:
                    ret_bad[ins.target & ~1] |= after
    # What a function needs of r4-r12 from its caller, through every call it makes (BL too): a call to
    # it from generated code syncs those into the context, the other callee-saved registers stay in the
    # caller's variables (the callee saves and restores whatever the context holds). A system
    # instruction counts as reading everything, so functions near one keep the full sync.
    ent_full = {a: set(ent_sets[a]) for a in allf}

    def args_full(t, tail=False):
        return arg_sets.get(t, {0, 1, 2, 3}) | ent_full.get(t, set())

    run = runner(args_full)
    for rnd in range(40):
        changed = 0
        for a, f in sorted(allf.items(), reverse=True):
            li, _ = run(a, f)
            ne = (li.get(f.addr, set()) & set(range(4, 13))) | ent_full[a]
            if ne != ent_full[a]:
                ent_full[a] = ne
                changed += 1
        if not changed:
            break
    NEED.clear()
    NEED.update({a: {0, 1, 2, 3, 12, 13, 14} | ent_full[a] for a in allf})
    print(f"callee needs: {rnd + 1} rounds; {sum(1 for a in allf if not ent_full[a])} of {len(allf)} functions "
          f"need none of r4-r12")
    return allf, entry_bad, ret_bad, flags_in, arg_sets


def native_set(result, hle, out_dir):
    """The functions emitted with the native calling convention (RECOMP_NATIVE=1):
    u64 F(Cpu *c, u32 sp, u32 r0, u32 r1, u32 r2, u32 r3) returning r1:r0."""
    allf, entry_bad, ret_bad, flags_in, arg_sets = native_analysis(result)
    out = set()
    why = defaultdict(int)
    for a, f in allf.items():
        if a in hle:
            why["replaced or wrapped by the runtime"] += 1
        elif a in entry_bad:
            why["reads r4-r12 on entry"] += 1
        elif a in ret_bad:
            why["callers read r2/r3/r12 after it"] += 1
        elif a in flags_in:
            why["reads the flags on entry"] += 1
        elif a in NON_ABI:
            why["not ABI"] += 1
        elif any(ins.sys and ins.kind in ("jreg", "ldpc") for ins in f.insns.values()):
            why["exception return"] += 1
        else:
            out.add(a)
    with open(os.path.join(out_dir, "native_report.txt"), "w") as r:
        for a in sorted(entry_bad):
            r.write(f"entry {a:08X} reads {sorted(entry_bad[a])}\n")
        for a in sorted(ret_bad):
            r.write(f"result {a:08X} callers read {sorted(ret_bad[a])}\n")
        for a in sorted(arg_sets):  # (what a native rewrite must pass a callee: tools/recomp/hle.json "+")
            r.write(f"args {a:08X} {sorted(arg_sets[a])}\n")
    print(f"native calling convention: {len(out)} of {len(allf)} functions; legacy: " +
          ", ".join(f"{n} {w}" for w, n in sorted(why.items(), key=lambda x: -x[1])))
    return out


# --- Emission ---------------------------------------------------------------------------------

def sync_out(regs):
    return " ".join(f"c->r[{r}] = {REG[r]};" for r in sorted(regs) if r < 15)


RELOAD = " ".join(f"{REG[r]} = c->r[{r}];" for r in range(15)) + " STK_UPDATE;"
# Branch profile (tools/recomp/branches.sh -> extracted/branches.tsv: guest instruction, times its
# condition held, times it did not, over the menus and all 32 courses): conditions that went one way
# nearly always get LIKELY/UNLIKELY, so the compiler lays the hot path out straight and moves the
# rare blocks to the end of the function (the instruction cache only fetches the lines that run).
BRANCHES = {}


def load_branches(path):
    if os.path.exists(path):
        for line in open(path):
            a, t, nt = line.split()
            BRANCHES[int(a, 16)] = (int(t), int(nt))


def branch_cond(addr, cond):
    t, nt = BRANCHES.get(addr, (0, 0))
    n = t + nt
    if n >= 16 and nt * 50 <= n:
        return f"BRL({hexc(addr)}, {cond})"
    if n >= 16 and t * 50 <= n:
        return f"BRU({hexc(addr)}, {cond})"
    return f"BR({hexc(addr)}, {cond})"
# generic memory accessors (not the stack's SRD/SWR/SBLK) get the site of their guest instruction
SITE_RE = re.compile(r"\b(rd16|rd8|wr32|wr16|wr8|ldr_rot|blk)\(")
TRUST_HOT = os.environ.get("RECOMP_TRUST_HOT", "1") != "0"
TRUST_MAX_CALLERS = 3  # hot functions with at most this many direct call sites trust their census
CALLERS = {}
# functions the host smoke (tools/smoke.sh) saw reach other memory from a census-W site: always tested
UNTRUSTED = {0x0207D9F0}  # CPU pace: reads through a null pointer in time trials with the CPU player
# CHANGE DRIVER from the time trials' pause (any driver): a few frames into the driver screen the game's
# animation and resource helpers walk freed objects and read its code as pointers (E1A000xx); the checked
# path absorbs that, the trusted one ran off memory and killed PPSSPP. The census never took that exit:
# the animation / G3D resource helpers 0x02010000-0x02014000 (where all the reported sites are) and the
# getter 0208832C stay tested
UNTRUSTED_RANGES = [(0x02010000, 0x02014000), (0x0208832C, 0x02088338)]
# Only functions the race runs hot are trusted (tools/recomp/race_hot.ld: host instruction counts over
# GP, VS and battle race frames). Menus, the driver and kart screens, pause exits and loads keep their
# memory tests whatever the census saw: a stale pointer walked there reads garbage, as on the DS, instead
# of leaving the window.
RACE_HOT = set()
_rh = os.path.join(os.path.dirname(os.path.abspath(__file__)), "race_hot.ld")
if os.path.exists(_rh):
    RACE_HOT = {int(l.split("F_")[1].split(")")[0], 16) for l in open(_rh) if "F_" in l}
# Functions seen only in the race scene (tools/recomp/race_only.sh: the scene each function ran in over
# every host script, each mode's pause items, the Grand Prix and the 32 courses): never on the menus,
# the driver and kart screens, the pause exits or the loads, where stale pointers get walked. Their
# census sites are trusted whatever their callers, in the masked form (cpu.h M: the address kept in
# the window, so one the census never saw cannot leave the PSP's memory).
# RECOMP_HOT_MASKED=1: every census site of the race's hot functions in the masked form, menus or not
TRUST_HOT_MASKED = os.environ.get("RECOMP_HOT_MASKED", "0") != "0"
RACE_ONLY = set()
_ro = os.path.join(os.path.dirname(os.path.abspath(__file__)), "race_only.txt")
if os.path.exists(_ro) and os.environ.get("RECOMP_RACE_ONLY", "1") != "0":
    RACE_ONLY = {int(l[2:10], 16) for l in open(_ro) if l.startswith("F_")}
SITES = {}  # guest instruction -> what its generic accesses reached in the census (1 main RAM, 2 DTCM,
           # 4 system area, 8 other, 16 main RAM's last page directly, 32 ITCM, 64 an unaligned address)


def site_call(fn, kind, addr):
    if fn == "ldr_rot" or kind == "S":
        return f"{fn.upper()}S({hexc(addr)}, "
    return f"{fn.upper()}{kind}({hexc(addr)}, "


def load_sites(path):
    """extracted/sites.tsv (merged host census, make hostsites): address, region mask, count"""
    if os.path.exists(path):
        for line in open(path):
            a, m, _ = line.split()
            SITES[int(a, 16)] = int(m)
# after a call: the ARM ABI keeps r4-r11 and sp (checked in host builds by ABI_CHECK)
RELOAD_CALL = " ".join(f"{REG[r]} = c->r[{r}];" for r in (0, 1, 2, 3, 12, 14))
# Functions with LDRs that the host caught reading from an unaligned address (the ARM9 rotates the
# word; the SDK's string routines rely on it): their word loads keep the rotation, every other word
# load reads the aligned word (host builds check, LDRW). Menus, boot and all 32 courses.
ROT_FUNCS = {0x02134D30, 0x02134EB8, 0x02135078, 0x021352E0, 0x02137358, 0x0213770C, 0x02139FFC, 0x0213A228,
             0x0213A434}

# OS_DisableInterrupts / OS_RestoreInterrupts (MRS, set or restore the I bit, MSR): in place at every
# call site, flags untouched like the originals; enabling with an interrupt pending takes the full
# sync into irq_poll, as MSR does.
SYNC_ALL = " ".join(f"c->r[{r}] = {REG[r]};" for r in range(15))


def os_irq_inline(restore, ret):
    cp = "(fn << 31) | (fz << 30) | (fc << 29) | (fv << 28) | (c->cpsr & 0xFFu)"
    if not restore:
        return [f"lr = {hexc(ret)};", f"{{ u32 cp = {cp}; r1 = cp | 0x80u; c->cpsr |= 0x80u; r0 = cp & 0x80u; }}"]
    full = f"{SYNC_ALL} c->n = fn; c->z = fz; c->c = fc; c->v = fv;"
    if IRQ_CALL:
        return [f"lr = {hexc(ret)};",
                f"{{ u32 cp = {cp}, nv = (cp & ~0x80u) | r0, k_; r1 = cp; r2 = nv; k_ = os_irq_restore(c, nv);",
                f"  if (UNLIKELY(k_)) {{ {full} if (k_ == 1) irq_poll(c); else cpu_write_psr(c, 0, 1, nv); {RELOAD} {FLAGS_IN} }}",
                "  r0 = cp & 0x80u; }"]
    return [f"lr = {hexc(ret)};",
            f"{{ u32 cp = {cp}, nv = (cp & ~0x80u) | r0; r1 = cp; r2 = nv;",
            "  if (!((nv ^ c->cpsr) & 0x1Fu)) { u32 on = (c->cpsr & 0x80u) && !(nv & 0x80u);",
            "    c->cpsr = (c->cpsr & ~0xFFu) | (nv & 0xFFu);",
            f"    if (on && g_irq_pending) {{ {full} irq_poll(c); {RELOAD} {FLAGS_IN} }} }}",
            f"  else {{ {full} cpu_write_psr(c, 0, 1, nv); {RELOAD} {FLAGS_IN} }}",
            "  r0 = cp & 0x80u; }"]


OS_IRQ_INLINE = {0x0200FCA0: False, 0x0200FCB4: True}
IRQ_CALL = os.environ.get("RECOMP_IRQ_CALL", "0") != "0"  # the restore's mode check and update in a shared function

# Leaf routines replaced at their call sites by inline C on the registers (runtime/include/hle_fx.h)
HLE_INLINE = {0x021484D0: "VEC_Subtract", 0x02148504: "VEC_Add", 0x0214848C: "VEC_DotProduct",
              0x02147FD8: "VEC_MultAdd", 0x02147D88: "FX_DivAsync", 0x02147E28: "FX_GetDivResult",
              0x02133068: "DivS32", 0x0214D018: "CpuFill32", 0x0214D02C: "CpuCopy32", 0x0214D05C: "CpuFillFast",
              0x0214D0A8: "CpuCopyFast", 0x0200EE3C: "DcRange", 0x0200EE58: "DcRange", 0x0200EE74: "DcFlushRange",
              0x0200EEA4: "DcRange", 0x02147F34: "FX_Div", 0x02146D78: "MTX_MultVec33"}

# callees that the host's ABI_CHECK caught changing a callee-saved register: full reload after them
NON_ABI = {0x020009E0}  # crt0 init (boot)
NEED = {}  # function -> the registers a call to it syncs into the context (native_analysis)
FLAGS_OUT = "c->n = fn; c->z = fz; c->c = fc; c->v = fv;"
FLAGS_IN = "fn = c->n; fz = c->z; fc = c->c; fv = c->v;"


NRET_LOCAL = "((u64)r1 << 32 | r0)"           # a native function's result: r1:r0
NRET_CTX = "((u64)c->r[1] << 32 | c->r[0])"   # ... after legacy code left it in the context
# check builds (RT_NATIVE_CHECK): r4-r11 still go through the context at native calls, so the stack
# pushes store the same values as the legacy build and guest memory can be compared byte for byte
NATIVE_SYNC = "NATIVE_SYNC(" + ", ".join(REG[r] for r in range(4, 12)) + ");"


class Emitter:
    def __init__(self, funcs_by_space, hle, native=frozenset(), natrepl=None):
        self.fs = funcs_by_space
        self.hle = hle
        self.native = native
        self.natrepl = natrepl or {}

    def native_target(self, space, target, thumb):
        """The function a direct call reaches, if it has the native convention (else None)."""
        t = target & ~1
        if t in self.hle or t not in self.native:
            return None
        own = self.fs[space.name].get(t)
        if own is not None and (space.name == "main" or space.owns(t)) and own.thumb == thumb:
            return own
        mainf = self.fs["main"].get(t)
        if mainf is not None and own is None and mainf.thumb == thumb:
            return mainf
        return None

    def need(self, t):
        """the registers a call to t syncs: None (all) for the runtime's replacements and unknown code"""
        if t in self.hle or t in NON_ABI:
            return None
        return NEED.get(t)

    def ncall(self, g):
        name = f"NAT_{self.natrepl[g.addr]}" if g.space.name == "main" and g.addr in self.natrepl else g.name
        return f"{name}(c, sp, r0, r1, r2, r3)"

    def callee(self, space, target, thumb):
        """C expression calling the function at target from code in `space`."""
        t = target & ~1
        if t in self.hle:
            return f"HLE_{self.hle[t]}(c);"
        own = self.fs[space.name].get(t)
        if own is not None and (space.name == "main" or space.owns(t)):
            return f"{own.name}(c);"
        mainf = self.fs["main"].get(t)
        if mainf is not None:
            return f"{mainf.name}(c);"
        return f"call_indirect(c, {hexc(target | (1 if thumb else 0))});"

    def func(self, f):
        # calls to inline-replaced leaves become plain instructions (no sync point for the dataflow)
        for ins in f.insns.values():
            if ins.kind == "call" and (ins.target & ~1) in OS_IRQ_INLINE and not ins.tthumb:
                ret = ins.end | (1 if ins.thumb else 0)
                restore = OS_IRQ_INLINE[ins.target & ~1]
                ins.kind = "seq"
                ins.wregs = {0, 1, 2, 14} if restore else {0, 1, 14}  # (the irq path reloads what it synced)
                ins.gen = (lambda rs, r: lambda live: os_irq_inline(rs, r))(restore, ret)
                continue
            if ins.kind == "call" and (ins.target & ~1) in HLE_INLINE and not ins.tthumb:
                ret = ins.end | (1 if ins.thumb else 0)
                name = HLE_INLINE[ins.target & ~1]
                ins.kind = "seq"
                ins.wregs = {0, 1, 2, 3, 12, 14}
                ins.fdef = set(cpu.NZCV)
                ins.gen = (lambda r, n: lambda live: [f"lr = {hexc(r)}; HLEI_{n}(&r0, &r1, &r2, &r3, &r12);"])(ret, name)
        live = flag_liveness(f)
        native = f.addr in self.native
        self.cur_native = native
        din, dout = dirty_regs(f, native, lambda t: self.native_target(f.space, t, True) is not None or
                               self.native_target(f.space, t, False) is not None, self.need)
        labels = {f.addr}
        for a, ins in f.insns.items():
            if ins.kind == "b" and a not in f.tail:
                labels.add(ins.kbase | ins.target)
            if ins.kind == "icall":
                labels.add(ins.target)
            if ins.icont is not None:
                labels.add(ins.icont)
            for t in ins.jt_targets or []:
                labels.add(t)
        order = sorted(f.insns)
        idx = {a: i for i, a in enumerate(order)}
        # a function the branch profile never saw run (menus, all 32 courses) is compiled for size and
        # kept apart from the code that runs: the EBOOT is smaller, the hot code denser
        # (a function without conditional branches leaves no trace in the branch profile: not cold)
        has_cond = any(ins.cond != 14 for ins in f.insns.values() if ins.kind == "b")
        cold = "COLD_FN " if BRANCHES and has_cond and not any((k & 0xFFFFFFFF) in BRANCHES for k in f.insns) else ""
        if native:
            out = [f"{cold}u64 {f.name}(Cpu *c, u32 sp, u32 r0, u32 r1, u32 r2, u32 r3) {{",
                   "    u32 " + ", ".join(f"{REG[r]} = NATIVE_R({r})" for r in range(4, 13)) + ", lr;",
                   "    u32 fn = NATIVE_FLAG(n), fz = NATIVE_FLAG(z), fc = NATIVE_FLAG(c), fv = NATIVE_FLAG(v), t;",
                   "    const u32 entry_lr = c->ret;",
                   "    lr = entry_lr;",
                   f"    TRACE(0x{f.addr:08X}u); PROF_ENTER(0x{f.addr:08X}u);",
                   "    (void)t; (void)entry_lr;"]
        else:
            out = [f"{cold}void {f.name}(Cpu *c) {{",
                   "    u32 " + ", ".join(f"{REG[r]} = c->r[{r}]" for r in range(15)) + ";",
                   "    u32 fn = c->n, fz = c->z, fc = c->c, fv = c->v, t;",
                   "    const u32 entry_lr = c->ret;",
                   f"    TRACE(0x{f.addr:08X}u); PROF_ENTER(0x{f.addr:08X}u);",
                   "    (void)t; (void)entry_lr;"]
        if order[0] != f.addr:
            out.append(f"    goto L_{f.addr:08X};")
        for i, a in enumerate(order):
            ins = f.insns[a]
            if a in labels:
                out.append(f"L_{a:08X}:")
            body = self.insn(f, ins, live[a], din[a], dout[a])
            if f.addr not in ROT_FUNCS:
                body = [l.replace("ldr_rot(", f"LDRW({hexc(ins.addr)}, ") for l in body]
            # generic accesses carry their guest instruction (site); the ones the census saw only in
            # main RAM or only in DTCM get the one-test forms (cpu.h SITE_RD)
            m = SITES.get(ins.addr, 0)
            kind = "S" if not m or (m & ~(1 | 2 | 64)) else ("WA" if m & 64 else "W")
            # (not in the copies of small callees inlined here: those are often generic fills and copies)
            trustable = kind != "S" and not cold and TRUST_HOT and a < (1 << 32) and f.addr not in UNTRUSTED and not any(lo <= f.addr < hi for lo, hi in UNTRUSTED_RANGES)
            if trustable and CALLERS.get(f.addr, 0) <= TRUST_MAX_CALLERS and (not RACE_HOT or f.addr in RACE_HOT):
                kind += "U"  # hot function: the census covered it (cpu.h RT_TRUST_SITES)
            elif trustable and (f.addr in RACE_ONLY or (TRUST_HOT_MASKED and f.addr in RACE_HOT)):
                kind += "M"  # runs only in races (or hot in them): trusted, the address kept in the window
            body = [SITE_RE.sub(lambda m: site_call(m.group(1), kind, ins.addr), l) for l in body]
            if kind != "S":
                body = [l.replace(f"LDRW({hexc(ins.addr)}, ", f"LDRW{kind}({hexc(ins.addr)}, ") for l in body]
            if 13 in ins.wregs and not ins.sp_safe and ins.kind == "seq":
                body = body + ["STK_UPDATE;"]
            cond = COND[ins.cond]
            if cond:
                cond = branch_cond(ins.addr, cond)
            text = ins.text.replace("*/", "* /")
            out.append(f"    IC(0x{a & 0xFFFFFFFF:08X}u);")  # guest instruction count (host analysis build, make hosticount)
            if cond:
                out.append(f"    /* {a:08X} {text} */ if ({cond}) {{")
                out += ["        " + l for l in body]
                out.append("    }")
            else:
                out.append(f"    /* {a:08X} {text} */")
                out += ["    " + l for l in body]
            # fall-through to an instruction emitted elsewhere
            if not ins.terminal():
                fall = ("fall", a)
                if fall in f.tail:
                    tgt, th = f.tail[fall]
                    out.append("    " + self.tail_call(f, dout[a], tgt, th))
                else:
                    nxt = ins.kbase | ins.end
                    if i + 1 >= len(order) or order[i + 1] != nxt:
                        out.append(f"    goto L_{nxt:08X};")
                        labels.add(nxt)
        out.append("}")
        # labels used by fall-through gotos were added late: re-insert them
        text = re.sub(r" return\b", " PROF_LEAVE; return", "\n".join(out))
        # stack accesses through the stack base: set at entry and wherever sp may have moved region
        if "SRD" in text or "SWR" in text or "SBLK" in text:
            text = text.replace("    const u32 entry_lr = c->ret;\n",
                                "    const u32 entry_lr = c->ret;\n    u8 *stk = STK_ENTRY(c, sp);\n", 1)
            text = text.replace("STK_UPDATE;", "stk = stack_base(sp); c->stk = stk;")
        else:
            # no stack accesses here, but callees take the stack base from the context
            text = text.replace("STK_UPDATE;", "c->stk = stack_base(sp);")
        for a in labels:
            lab = f"L_{a:08X}:"
            if lab not in text:
                text = text.replace(f"    /* {a:08X} ", f"{lab}\n    /* {a:08X} ", 1)
        return text + "\n"

    def tail_call(self, f, dirty, tgt, th):
        """leaving f by a branch into another function: its result is f's"""
        g = self.native_target(f.space, tgt, th)
        if self.cur_native:
            if g is not None:
                return f"{NATIVE_SYNC} c->ret = entry_lr; return {self.ncall(g)};"
            return f"{sync_out(dirty)} c->ret = entry_lr; {self.callee(f.space, tgt, th)} return {NRET_CTX};"
        if g is not None:
            return (f"{NATIVE_SYNC} c->ret = entry_lr; {{ u64 rv_ = {self.ncall(g)}; c->r[0] = (u32)rv_; "
                    f"c->r[1] = (u32)(rv_ >> 32); }} return;")
        return f"{sync_out(dirty)} c->ret = entry_lr; {self.callee(f.space, tgt, th)} return;"

    def msr(self, ins, din):
        mask, val = ins.msr
        out = [f"u32 nv = {val};"]
        if mask & 8:
            out.append("fn = nv >> 31; fz = (nv >> 30) & 1; fc = (nv >> 29) & 1; fv = (nv >> 28) & 1;")
        if mask & 1:
            full = f"{sync_out(din)} {FLAGS_OUT}"
            out += ["if (!((nv ^ c->cpsr) & 0x1Fu)) {",
                    "    u32 on = (c->cpsr & 0x80u) && !(nv & 0x80u);",
                    "    c->cpsr = (c->cpsr & ~0xFFu) | (nv & 0xFFu);",
                    f"    if (on && g_irq_pending) {{ {full} irq_poll(c); {RELOAD} {FLAGS_IN} }}",
                    f"}} else {{ {full} cpu_write_psr(c, 0, 1, nv); {RELOAD} {FLAGS_IN} }}"]
        return ["{"] + ["    " + l for l in out] + ["}"]

    def insn(self, f, ins, live, din, dout):
        k = ins.kind
        if getattr(ins, "msr", None):
            return self.msr(ins, din)
        if ins.lit is not None and f.space.mem(ins.lit, 4) is not None:
            # literal pool word: the code's own bytes, constant (host builds compare with memory)
            (rd,) = ins.wregs
            return [f"{REG[rd]} = LIT({hexc(ins.lit)}, {hexc(f.space.mem(ins.lit, 4))});"]
        if k == "seq" or k == "halt":
            if ins.sys:
                return [f"{sync_out(din)} {FLAGS_OUT}", *ins.gen(live), f"{RELOAD} {FLAGS_IN}"]
            return ins.gen(live)
        if k == "b":
            if ins.addr in f.tail and not ins.kbase:
                tgt, th = f.tail[ins.addr]
                return [self.tail_call(f, din, tgt, th)]
            return [f"goto L_{ins.kbase | ins.target:08X};"]
        if k == "icall":
            return [f"lr = {hexc(ins.iret)}; goto L_{ins.target:08X};"]
        if k == "call":
            ret = ins.end | (1 if ins.thumb else 0)
            g = self.native_target(f.space, ins.target, ins.tthumb)
            if g is not None:
                return [f"lr = {hexc(ret)}; {NATIVE_SYNC} c->ret = lr; {{ u64 rv_ = {self.ncall(g)}; r0 = (u32)rv_; "
                        f"r1 = (u32)(rv_ >> 32); }}"]
            if (ins.target & ~1) in NON_ABI:
                return [f"lr = {hexc(ret)}; {sync_out(din | {14})} c->ret = lr; {self.callee(f.space, ins.target, ins.tthumb)} {RELOAD}"]
            nd = self.need(ins.target & ~1)
            synced = (din if nd is None else din & nd) | {14}
            kept = sum(1 << r for r in range(4, 12) if r not in din or r in synced)  # (in the context after it)
            return [f"lr = {hexc(ret)}; {sync_out(synced)} c->ret = lr; {self.callee(f.space, ins.target, ins.tthumb)} "
                    f"ABI_CHECKM({hexc(ins.target)}, {hexc(kept)}); {RELOAD_CALL}"]
        if k == "callr":
            ret = ins.end | (1 if ins.thumb else 0)
            return [f"t = {REG[ins.treg]}; lr = {hexc(ret)}; {sync_out(din | {14})} c->ret = lr; call_indirect(c, t); "
                    f"ABI_CHECK(t); {RELOAD_CALL}"]
        if k == "swi":
            return [f"{sync_out(din)} {FLAGS_OUT} bios_swi(c, {ins.swi}); {RELOAD} {FLAGS_IN}"]
        if k in ("jreg", "ldpc") and ins.iret is not None:
            # the end of an inlined copy: back after the call site, or where the copy jumped to
            regs = din | ins.wregs
            pre = ins.gen(live)
            return pre + [f"if (UNLIKELY(t != {hexc(ins.iret)})) {{ {sync_out(regs | {14})} {FLAGS_OUT} "
                          f"jump_indirect(c, t, {hexc(ins.iret)}); {RELOAD} {FLAGS_IN} }}",
                          f"goto L_{ins.icont:08X};"]
        if k in ("jreg", "ldpc"):
            # din before the instruction plus what the instruction itself loads (e.g. pop {r4-r7, pc})
            regs = din | ins.wregs
            pre = ins.gen(live)
            if ins.sys:
                return pre + [f"{sync_out(regs)} {FLAGS_OUT} return;"]
            if self.cur_native:
                return pre + [f"if (UNLIKELY(t != entry_lr)) {{ {sync_out(regs | {14})} jump_indirect(c, t, entry_lr); "
                              f"return {NRET_CTX}; }}", f"return {NRET_LOCAL};"]
            return pre + [f"{sync_out(regs | {14})} if (t != entry_lr) jump_indirect(c, t, entry_lr); return;"]
        if k == "jt":
            if isinstance(ins.jt_reg, tuple):
                cases = " ".join(f"case {hexc(t)}: goto L_{t:08X};" for t in sorted(set(ins.jt_targets)))
                return [f"switch ({REG[ins.jt_reg[1]]} & ~1u) {{ {cases} default: cpu_fault(c, {hexc(ins.addr)}, \"jt range\"); }}"]
            cases = " ".join(f"case {n}: goto L_{t:08X};" for n, t in enumerate(ins.jt_targets))
            return [f"switch ({REG[ins.jt_reg]}) {{ {cases} default: cpu_fault(c, {hexc(ins.addr)}, \"jt range\"); }}"]
        raise ValueError(k)


# --- Driver -----------------------------------------------------------------------------------

def load_spaces(code_dir):
    lay = json.load(open(os.path.join(code_dir, "layout.json")))
    segs = []
    own_main = []
    for s in lay["segments"]:
        data = open(os.path.join(code_dir, s["name"] + ".bin"), "rb").read()
        segs.append((s["addr"], data))
        own_main.append((s["addr"], s["addr"] + len(data)))
    spaces = {"main": Space("main", segs, own_main)}
    for ov in lay["overlays"]:
        if ov["id"] in OVERLAYS:
            data = open(os.path.join(code_dir, ov["name"] + ".bin"), "rb").read()
            nm = OVERLAYS[ov["id"]]
            spaces[nm] = Space(nm, segs + [(ov["addr"], data)], [(ov["addr"], ov["addr"] + len(data))])
            spaces[nm].ov = ov
    return lay, spaces


PLAUSIBLE = {}


def plausible(space, addr, thumb):
    """A data word that points at code: decodes without undefined instructions for a while."""
    k = (space.name, addr, thumb)
    if k not in PLAUSIBLE:
        PLAUSIBLE[k] = plausible_new(space, addr, thumb)
    return PLAUSIBLE[k]


def plausible_new(space, addr, thumb, limit=24):
    a = addr
    for _ in range(limit):
        ins = cpu.decode(space.mem, a, thumb)
        if ins is None or ins.kind == "halt":
            return False
        if ins.terminal():
            return True
        a = ins.end
    return True


def mode_score(space, ea, thumb):
    """Problems found decoding the function at ea in a mode (0 = looks like real code)."""
    f = traverse(space, ea, thumb, {})
    bad = len(f.bad)
    for t, th in f.calls + [v for v in f.tail.values() if v]:
        if not space.in_code(t & ~1) and not (OVL_LO <= t < OVL_HI):
            bad += 1
    first = f.insns.get(ea)
    if first is not None and not thumb and first.cond != 14:
        bad += 1
    return bad


def pick_mode(space, ea):
    """ARM or Thumb for an address known to start a function: the mode whose code decodes."""
    bad_arm = mode_score(space, ea, False)
    if bad_arm == 0:
        return False
    return mode_score(space, ea, True) < bad_arm


def pointer_seeds(space, lo, hi, data_segs):
    """Words in the space's data that look like code pointers into [lo, hi)."""
    out = set()
    for base, data in data_segs:
        for o in range(0, len(data) - 3, 4):
            v = struct.unpack_from("<I", data, o)[0]
            t = v & ~1
            if lo <= t < hi:
                th = bool(v & 1)
                if not th and v & 3:
                    continue
                out.add((t, th))
    return out


def discover(space, seeds, weak_seeds, max_rounds=8):
    """seeds: certain entries; weak_seeds: guesses from pointer-looking data words. A function
    reached only from guesses is dropped if any of its code does not decode."""
    # (sorted: an address guessed in both modes takes the same one on every machine)
    entries = {a: th for a, th in sorted(weak_seeds)}
    entries.update({a: th for a, th in sorted(seeds)})
    strong = {a for a, _ in seeds}
    funcs = {}
    for _ in range(max_rounds):
        new = {}
        for a, th in sorted(entries.items()):
            if not space.owns(a):
                continue
            new[a] = traverse(space, a, th, entries)
        added = False
        for f in new.values():
            for t, th in f.calls + [v for k, v in f.tail.items() if v]:
                if t is not None and space.owns(t) and t not in entries:
                    entries[t] = th
                    added = True
        # strength flows along calls and tail calls from strong functions
        work = [a for a in strong if a in new]
        while work:
            f = new[work.pop()]
            for t, th in f.calls + [v for k, v in f.tail.items() if v]:
                if t in new and t not in strong:
                    strong.add(t)
                    work.append(t)
        funcs = new
        if not added:
            break
    dropped = [a for a, f in funcs.items() if a not in strong and f.bad]
    for a in dropped:
        del funcs[a]
    discover.strong = strong
    return funcs, len(dropped)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("code")
    ap.add_argument("out")
    ap.add_argument("--seeds", help="CSV with an 'ea' column of known function addresses (optional)")
    ap.add_argument("--hle", default=os.path.join(os.path.dirname(__file__), "hle.json"))
    ap.add_argument("--hot", help="list of the functions to compile; the others are interpreted")
    ap.add_argument("--per-file", type=int, default=400)
    a = ap.parse_args()

    lay, spaces = load_spaces(a.code)
    load_sites(os.path.join(os.path.dirname(os.path.abspath(__file__)), "sites.tsv"))
    print(f"memory access census: {len(SITES)} sites")
    if not os.environ.get("RECOMP_NO_BRANCHES"):
        load_branches(os.path.join(os.path.dirname(os.path.abspath(__file__)), "branches.tsv"))
    print(f"branch profile: {len(BRANCHES)} conditional instructions")
    hle = {}
    keep = set()  # replaced functions whose game code is still emitted (the replacement can fall back to it)
    # "Name=": a native rewrite on the native calling convention (runtime/src/native.c NAT_Name): the
    # function stays an ordinary one for the analysis and is emitted as before; direct and indirect
    # calls reach NAT_Name with the same arguments and get r1:r0 back
    natrepl = {}
    if os.path.exists(a.hle):
        for k, v in json.load(open(a.hle)).items():
            if v.endswith("="):
                natrepl[int(k, 16)] = v[:-1]
                continue
            if v.endswith("+"):
                v = v[:-1]
                keep.add(int(k, 16))
            hle[int(k, 16)] = v

    csv_seeds = defaultdict(set)
    if a.seeds:
        for row in csv.DictReader(open(a.seeds)):
            seg = row["segment"]
            ea = int(row["ea"], 16)
            if seg.startswith("arm9_main") or seg.startswith("arm9_autoload"):
                csv_seeds["main"].add(ea)
            elif seg == "ov9_001":
                csv_seeds["ov1"].add(ea)

    result = {}
    # Code in one space reaches the other: overlay 1 calls the static module's functions directly
    # (BL), and its data holds pointers to them. A function reached only that way was never an entry
    # of the static module, and the call became an indirect one that found nothing (FATAL in the
    # records' time trials table: ov1 021976A0 -> 02116B8C). So the static module is discovered
    # again with the overlays' call targets as certain entries and their pointers as guesses, until
    # nothing new turns up.
    cross_strong = defaultdict(set)
    cross_weak = defaultdict(set)
    strong_of = {}
    for _ in range(4):
        for nm, space in spaces.items():
            seeds = set()
            if nm == "main":
                seeds.add((lay["arm9_entry"], False))
                lo, hi = 0x01FF8000, 0x02000000 + len(space.segs[0][1])
                dsegs = space.segs
            else:
                ov = space.ov
                lo, hi = ov["addr"], ov["addr"] + ov["size"]
                dsegs = space.segs
                # static initialisers of the overlay
                for p in range(ov["sinit_start"], ov["sinit_end"], 4):
                    v = space.mem(p, 4)
                    if v:
                        seeds.add((v & ~1, bool(v & 1)))
            weak = set()
            for t, th in pointer_seeds(space, lo, hi, dsegs):
                if space.owns(t) and plausible(space, t, th):
                    weak.add((t, th))
            seeds |= cross_strong[nm]
            weak |= {(t, th) for t, th in cross_weak[nm] if plausible(space, t, th)}
            # modes known from calls (BL vs BLX) win over guessing for the seed list
            known, _ = discover(space, seeds, weak)
            for ea in csv_seeds.get(nm, ()):
                if not space.owns(ea):
                    continue
                if ea in known and not known[ea].bad:
                    seeds.add((ea, known[ea].thumb))
                else:
                    seeds.add((ea, pick_mode(space, ea)))
            funcs, ndrop = discover(space, seeds, weak)
            strong_of[nm] = set(discover.strong)
            print(f"  dropped {ndrop} guessed entries that do not decode")
            result[nm] = funcs
            bad = [f for f in funcs.values() if f.bad]
            ninsn = sum(len(f.insns) for f in funcs.values())
            nthumb = sum(1 for f in funcs.values() if f.thumb)
            print(f"{nm}: {len(funcs)} functions ({nthumb} thumb), {ninsn} instructions, {len(bad)} with problems")
            if a.seeds:
                known = csv_seeds.get(nm, set())
                missing = [x for x in known if x not in funcs and space.owns(x)]
                print(f"  seeds list: {len(known)}; not found as entries: {len(missing)}")
        new = False
        main = spaces["main"]
        for nm, funcs in result.items():
            if nm == "main":
                continue
            for f in funcs.values():
                for t, th in f.calls + [v for v in f.tail.values() if v]:
                    if t is not None and main.owns(t) and t not in result["main"] and (t, th) not in cross_strong["main"]:
                        cross_strong["main"].add((t, th))
                        new = True
            ov = spaces[nm].ov
            ovdata = [(base, seg) for base, seg in spaces[nm].segs if base == ov["addr"]]
            for t, th in pointer_seeds(main, 0x01FF8000, 0x02000000 + len(main.segs[0][1]), ovdata):
                if main.owns(t) and t not in result["main"] and (t, th) not in cross_weak["main"]:
                    cross_weak["main"].add((t, th))
                    new = True
        if not new:
            break
        print(f"static module again: {len(cross_strong['main'])} entries called from overlays, "
              f"{len(cross_weak['main'])} pointers in overlay data")

    TRAVERSED.clear()  # (discovery is over; what it kept of earlier rounds would stay in memory)
    PLAUSIBLE.clear()

    # every direct call or tail branch of code reached from certain entries must land on a function
    # of the space that holds its target (a miss is a FATAL "no recompiled function" the first time
    # that path runs); functions that are only pointer guesses are left out (data that decodes)
    orphans = set()
    for nm, funcs in result.items():
        for f in funcs.values():
            if f.addr not in strong_of[nm]:
                continue
            for t, th in f.calls + [v for v in f.tail.values() if v]:
                if t is None:
                    continue
                owner = next((n for n, sp in spaces.items() if sp.owns(t) and (n == nm or n == "main")), None)
                if owner and t not in result[owner]:
                    orphans.add((nm, f.addr, t))
    print(f"direct calls to code that is no function: {len(orphans)}")
    for nm, at, t in sorted(orphans)[:20]:
        print(f"  {nm} {at:08X} -> {t:08X}")
    if orphans and not os.environ.get("RECOMP_ALLOW_ORPHANS"):
        sys.exit("recomp: direct calls into code that is no function (RECOMP_ALLOW_ORPHANS=1 to emit anyway)")

    # drop functions with undecodable code that were only pointer guesses? keep, they fault at runtime
    os.makedirs(a.out, exist_ok=True)
    for old in os.listdir(a.out):
        if old.endswith(".c"):
            os.remove(os.path.join(a.out, old))
    # small functions copied into their callers (candidates decided on the original code)
    cand = {nm: {a: g for a, g in funcs.items() if inline_candidate(g, {**hle, **natrepl})} for nm, funcs in result.items()}
    ninl = 0
    for nm, funcs in result.items():
        for f in funcs.values():
            before = sum(1 for k in f.insns if k >= (1 << 32))
            inline_calls(f, cand["main"], cand[nm], hle)
            ninl += sum(1 for ins in f.insns.values() if ins.kind == "icall")
    print(f"inlined {ninl} call sites ({sum(len(c) for c in cand.values())} candidate functions)")
    native = native_set(result, hle, a.out) if os.environ.get("RECOMP_NATIVE") else set()
    # direct call sites per function (original code): a routine called from many places (copies, fills,
    # generic helpers) can be handed any pointer, so its sites keep the window test even when hot
    for funcs in result.values():
        for f in funcs.values():
            for ins in f.insns.values():
                if ins.kind in ("call", "icall") and ins.target is not None:
                    CALLERS[ins.target & ~1] = CALLERS.get(ins.target & ~1, 0) + 1
    for t in sorted(natrepl):
        if t not in native:
            print(f"warning: {t:08X} ({natrepl[t]}=) is not on the native calling convention: the game's code is called")
    natrepl = {t: n for t, n in natrepl.items() if t in native}
    # functions left to the interpreter (runtime/src/interp.c): all but the listed ones
    cold = set()
    if a.hot:
        hot = {int(l.split()[0], 16) for l in open(a.hot) if l.strip() and l[0] != "#"}
        for funcs in result.values():
            cold |= {f for f in funcs.values() if f.addr not in hot and (f.addr not in hle or f.addr in keep)}
        print(f"{len(cold)} functions left to the interpreter")
    em = Emitter(result, hle, native, natrepl)
    report = open(os.path.join(a.out, "recomp_report.txt"), "w")
    decls = []
    tables = []
    for nm, funcs in result.items():
        fl = [funcs[k] for k in sorted(funcs)]
        for f in fl:
            if f in cold:
                th = int(f.thumb)
                if f.addr in native:
                    decls.append(f"static inline u64 {f.name}(Cpu *c, u32 sp, u32 r0, u32 r1, u32 r2, u32 r3) {{ return interp_native(c, sp, r0, r1, r2, r3, 0x{f.addr:08X}u, {th}); }}")
                else:
                    decls.append(f"static inline void {f.name}(Cpu *c) {{ interp_run(c, 0x{f.addr:08X}u, {th}); }}")
            elif f.addr in native:
                decls.append(f"u64 {f.name}(Cpu *c, u32 sp, u32 r0, u32 r1, u32 r2, u32 r3);")
            else:
                decls.append(f"void {f.name}(Cpu *c);")
            for addr, why in f.bad:
                report.write(f"{f.name} {addr:08X} {why}\n")
        emitted = [f for f in fl if f not in cold]
        for i in range(0, len(emitted), a.per_file):
            chunk = emitted[i : i + a.per_file]
            path = os.path.join(a.out, f"{nm}_{i // a.per_file:03d}.c")
            with open(path, "w") as out:
                out.write('#include "recomp.h"\n\n')
                for f in chunk:
                    if f.addr in hle and f.addr not in keep:
                        continue
                    out.write(em.func(f))
                    out.write("\n")
        tables.append((nm, fl))
    with open(os.path.join(a.out, "funcs.h"), "w") as h:
        h.write("#pragma once\n#include \"cpu.h\"\n")
        h.write("\n".join(decls) + "\n")
        for name in sorted(set(hle.values())):
            h.write(f"void HLE_{name}(Cpu *c);\n")
        for name in sorted(set(natrepl.values())):
            h.write(f"u64 NAT_{name}(Cpu *c, u32 sp, u32 r0, u32 r1, u32 r2, u32 r3);\n")
    with open(os.path.join(a.out, "functable.c"), "w") as t:
        t.write('#include "recomp.h"\n\n')
        for nm, fl in tables:
            t.write(f"const FuncEntry g_funcs_{nm}[] = {{\n")
            for f in fl:
                # (bit 0 of the address: a native function, called through dispatch.c call_native)
                if f in cold and f.addr not in hle and not (nm == "main" and f.addr in natrepl):
                    t.write(f"    {{0x{f.addr:08X}u, interp_{'thumb' if f.thumb else 'arm'}}},\n")
                elif f.addr in native and f.addr not in hle:
                    fn = f"NAT_{natrepl[f.addr]}" if nm == "main" and f.addr in natrepl else f.name
                    t.write(f"    {{0x{f.addr:08X}u | 1u, (GuestFn){fn}}},\n")
                else:
                    fn = f"HLE_{hle[f.addr]}" if f.addr in hle else f.name
                    t.write(f"    {{0x{f.addr:08X}u, {fn}}},\n")
            t.write("};\n")
            t.write(f"const int g_funcs_{nm}_count = {len(fl)};\n\n")
    report.close()


if __name__ == "__main__":
    main()
