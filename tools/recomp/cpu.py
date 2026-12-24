"""ARMv5TE (ARM946E-S) decoder and C emitter, ARM and Thumb.

Each decoded instruction is an `Insn` that knows its control flow (for function discovery), which
flags it reads and writes (for flag liveness) and which registers it writes (for register sync),
and emits C for its operation. Register values live in C locals (r0..r12, sp, lr) and flags in
fn/fz/fc/fv; `emit.py` turns a function's instructions into one C function.

Conventions of the emitted C (see runtime/include/cpu.h):
    rd8/rd16/rd32(a), wr8/wr16/wr32(a, v)   memory (32-bit loads align down; rotation handled in ldr_rot)
    c->r[16], c->n/z/c/v                    context, synced at calls, returns and system ops
"""

REG = ["r0", "r1", "r2", "r3", "r4", "r5", "r6", "r7", "r8", "r9", "r10", "r11", "r12", "sp", "lr", "pc"]

COND = ["fz", "!fz", "fc", "!fc", "fn", "!fn", "fv", "!fv",
        "(fc && !fz)", "(!fc || fz)", "(fn == fv)", "(fn != fv)", "(!fz && fn == fv)", "(fz || fn != fv)", None, None]
COND_NAME = ["eq", "ne", "cs", "cc", "mi", "pl", "vs", "vc", "hi", "ls", "ge", "lt", "gt", "le", "", "nv"]
COND_USE = [{"z"}, {"z"}, {"c"}, {"c"}, {"n"}, {"n"}, {"v"}, {"v"}, {"c", "z"}, {"c", "z"},
            {"n", "v"}, {"n", "v"}, {"z", "n", "v"}, {"z", "n", "v"}, set(), set()]
NZCV = {"n", "z", "c", "v"}

DP_NAMES = ["and", "eor", "sub", "rsb", "add", "adc", "sbc", "rsc", "tst", "teq", "cmp", "cmn", "orr", "mov", "bic", "mvn"]
LOGICAL = {0, 1, 8, 9, 12, 13, 14, 15}
SHIFT_NAMES = ["lsl", "lsr", "asr", "ror"]


def bits(v, hi, lo):
    return (v >> lo) & ((1 << (hi - lo + 1)) - 1)


def ror32(v, n):
    n &= 31
    return ((v >> n) | (v << (32 - n))) & 0xFFFFFFFF if n else v


def sx(v, nbits):
    m = 1 << (nbits - 1)
    return (v & (m - 1)) - (v & m)


def hexc(v):
    return f"0x{v & 0xFFFFFFFF:X}u"


class Insn:
    """One decoded instruction.

    kind:
        seq      falls through
        b        branch to `target` (conditional if cond != AL)
        call     BL/BLX imm to `target` (`tthumb` = target mode); returns to next
        callr    BLX register (target in `treg`)
        jreg     indirect jump through a computed value (`gen` sets t); may be a return
        ldpc     PC loaded from memory (POP/LDM/LDR pc): return or indirect jump (`gen` sets t)
        jt       jump table (`jt_reg`, `jt_targets`)
        swi      software interrupt `swi`
        halt     undefined or unsupported: emitted as a runtime fault
    """

    __slots__ = ("addr", "size", "thumb", "raw", "cond", "kind", "target", "tthumb", "treg", "fuse", "fdef",
                 "wregs", "gen", "text", "jt_reg", "jt_targets", "swi", "sys", "next_thumb", "msr", "lit", "sp_safe",
                 "kbase", "iret", "icont")

    def __init__(self, addr, size, thumb, raw):
        self.addr = addr
        self.size = size
        self.thumb = thumb
        self.raw = raw
        self.cond = 14
        self.kind = "seq"
        self.target = None
        self.tthumb = thumb
        self.treg = None
        self.fuse = set()
        self.fdef = set()
        self.wregs = set()
        self.gen = None
        self.text = ""
        self.jt_reg = None
        self.jt_targets = None
        self.swi = None
        self.sys = False  # needs full register sync around it (CP15, SWI, MSR of other fields)
        self.next_thumb = thumb
        self.msr = None  # (mask, value) of an MSR emitted in place (Emitter.msr)
        self.lit = None  # address of the literal a PC-relative word load reads (folded by the emitter)
        self.sp_safe = False  # writes sp only as sp +- constant (the stack base stays valid)
        self.kbase = 0  # copies inlined into a caller: key = kbase | addr (recomp.py inline_calls)
        self.iret = None  # inlined return / call: the caller's return address
        self.icont = None  # inlined return: the key the caller continues at

    @property
    def end(self):
        return self.addr + self.size

    def terminal(self):
        """True if execution never falls through to the next instruction."""
        if self.cond != 14:
            return False
        return self.kind in ("b", "jreg", "ldpc", "jt", "halt", "icall")

    def uses(self):
        u = set(COND_USE[self.cond]) | self.fuse
        return u


# --- Operand helpers ---------------------------------------------------------------------------

class Ctx:
    """What an emitter needs to know about the current instruction."""

    def __init__(self, insn):
        self.i = insn

    def pc(self):
        return self.i.addr + (4 if self.i.thumb else 8)


def rget(ctx, r):
    if r == 15:
        return hexc(ctx.pc())
    return REG[r]


def shift_imm(ctx, rm, typ, amt):
    """Returns (value expr, carry expr or None for 'unchanged')."""
    v = rget(ctx, rm)
    if typ == 0:
        if amt == 0:
            return v, None
        return f"({v} << {amt})", f"(({v} >> {32 - amt}) & 1)"
    if typ == 1:
        if amt == 0:
            return "0u", f"({v} >> 31)"
        return f"({v} >> {amt})", f"(({v} >> {amt - 1}) & 1)"
    if typ == 2:
        if amt == 0:
            return f"(u32)((s32){v} >> 31)", f"({v} >> 31)"
        return f"(u32)((s32){v} >> {amt})", f"(({v} >> {amt - 1}) & 1)"
    if amt == 0:  # RRX
        return f"((fc << 31) | ({v} >> 1))", f"({v} & 1)"
    return f"ror32({v}, {amt})", f"(({v} >> {amt - 1}) & 1)"


def shift_reg(ctx, rm, typ, rs):
    v = rget(ctx, rm)
    if rm == 15:
        v = hexc(ctx.pc() + 4)
    s = f"({rget(ctx, rs)} & 0xFF)"
    name = SHIFT_NAMES[typ]
    return f"sh_{name}({v}, {s})", f"shc_{name}({v}, {s}, fc)"


def dp_operand2(ctx, w):
    """ARM data-processing operand 2 -> (expr, carry expr or None, text)."""
    if w & (1 << 25):
        rot = bits(w, 11, 8) * 2
        imm = ror32(bits(w, 7, 0), rot)
        carry = str(imm >> 31) if rot else None
        return hexc(imm), carry, f"#{imm:#x}"
    rm = bits(w, 3, 0)
    typ = bits(w, 6, 5)
    if w & 0x10:
        rs = bits(w, 11, 8)
        e, c = shift_reg(ctx, rm, typ, rs)
        return e, c, f"{REG[rm]}, {SHIFT_NAMES[typ]} {REG[rs]}"
    amt = bits(w, 11, 7)
    e, c = shift_imm(ctx, rm, typ, amt)
    t = REG[rm]
    if amt or typ:
        t += f", {SHIFT_NAMES[typ] if (amt or typ != 3) else 'rrx'} #{amt}"
    return e, c, t


def emit_dp(ins, op, s, rd, a, b, carry, live, set_flags=True):
    """Lines for a data-processing op; a = Rn expr (None for MOV/MVN), b = operand 2 expr."""
    L = []
    need = (live & ins.fdef) if (s and set_flags) else set()
    logical = op in LOGICAL
    if logical:
        expr = {0: f"{a} & {b}", 1: f"{a} ^ {b}", 8: f"{a} & {b}", 9: f"{a} ^ {b}", 12: f"{a} | {b}",
                13: f"{b}", 14: f"{a} & ~({b})", 15: f"~({b})"}[op]
        L.append(f"u32 res = {expr};")
        if "c" in need and carry is not None:
            L.append(f"fc = {carry};")
    else:
        L.append(f"u32 a = {a}, b = {b};")
        if op == 2:
            L.append("u32 res = a - b;")
            if "c" in need:
                L.append("fc = a >= b;")
            if "v" in need:
                L.append("fv = ((a ^ b) & (a ^ res)) >> 31;")
        elif op == 3:
            L.append("u32 res = b - a;")
            if "c" in need:
                L.append("fc = b >= a;")
            if "v" in need:
                L.append("fv = ((b ^ a) & (b ^ res)) >> 31;")
        elif op in (4, 11):
            L.append("u32 res = a + b;")
            if "c" in need:
                L.append("fc = res < a;")
            if "v" in need:
                L.append("fv = (~(a ^ b) & (a ^ res)) >> 31;")
        elif op == 5:
            L.append("u64 t64 = (u64)a + b + fc; u32 res = (u32)t64;")
            if "v" in need:
                L.append("fv = (~(a ^ b) & (a ^ res)) >> 31;")
            if "c" in need:
                L.append("fc = (u32)(t64 >> 32);")
        elif op == 6:
            L.append("u32 res = a - b - !fc;")
            if "v" in need:
                L.append("fv = ((a ^ b) & (a ^ res)) >> 31;")
            if "c" in need:
                L.append("fc = (u64)a >= (u64)b + !fc;")
        elif op == 7:
            L.append("u32 res = b - a - !fc;")
            if "v" in need:
                L.append("fv = ((b ^ a) & (b ^ res)) >> 31;")
            if "c" in need:
                L.append("fc = (u64)b >= (u64)a + !fc;")
        elif op == 10:
            L.append("u32 res = a - b;")
            if "c" in need:
                L.append("fc = a >= b;")
            if "v" in need:
                L.append("fv = ((a ^ b) & (a ^ res)) >> 31;")
    if "n" in need:
        L.append("fn = res >> 31;")
    if "z" in need:
        L.append("fz = res == 0;")
    if op not in (8, 9, 10, 11):
        if rd == 15:
            L.append("t = res;")
        else:
            L.append(f"{REG[rd]} = res;")
    return ["{ " + " ".join(L) + " }"]


def dp_flags(op, s, has_carry):
    if not s:
        return set()
    if op in LOGICAL:
        return {"n", "z", "c"} if has_carry else {"n", "z"}
    return set(NZCV)


# --- Memory -----------------------------------------------------------------------------------

def ld_expr(size, signed, addr):
    if size == 4:
        return f"ldr_rot({addr})"
    if size == 2:
        return f"(u32)(s32)(s16)rd16({addr})" if signed else f"(u32)rd16({addr})"
    return f"(u32)(s32)(s8)rd8({addr})" if signed else f"(u32)rd8({addr})"


def st_line(size, addr, val):
    return f"wr{size * 8}({addr}, {val});"


# --- ARM ----------------------------------------------------------------------------------------

def blk_load(ea, n, dests, stack=False):
    """Lines loading n words from ea (word address, ARM block transfer) into the C lvalues `dests`:
    one page lookup when the block lies in one mapped page, rd32 per word otherwise; on the stack
    straight from the stack base (stk, see cpu.h)."""
    if stack:
        L = [f"const u32 *bp_ = SBLK({ea});"]
    else:
        L = [f"const u32 *bp_ = blk({ea}, {4 * n});", f"if (UNLIKELY(!bp_)) bp_ = BLK_LOAD_SLOW({ea}, {n});"]
    L += [f"{d} = bp_[{k}];" for k, d in enumerate(dests)]
    return L


def blk_store(ea, vals, stack=False):
    """Lines storing the C values `vals` as consecutive words from ea, the same way."""
    n = len(vals)
    if stack:
        return [f"u32 *bp_ = SBLK({ea});"] + [f"bp_[{k}] = {v};" for k, v in enumerate(vals)]
    L = [f"u32 *bp_ = blk({ea}, {4 * n}), slow_ = !bp_;", "if (UNLIKELY(slow_)) bp_ = g_blk_scratch;"]
    L += [f"bp_[{k}] = {v};" for k, v in enumerate(vals)]
    L.append(f"if (UNLIKELY(slow_)) BLK_STORE_SLOW({ea}, {n});")
    return L


def decode_arm(addr, w):
    ins = Insn(addr, 4, False, w)
    ctx = Ctx(ins)
    cond = w >> 28
    ins.cond = cond if cond != 15 else 14
    c = COND_NAME[cond] if cond != 15 else ""

    def halt(why):
        ins.kind = "halt"
        ins.text = f"undefined {w:08X} ({why})"
        ins.gen = lambda live: [f"cpu_fault(c, {hexc(addr)}, \"{why}\");"]
        return ins

    if cond == 15:
        # Unconditional space: BLX imm, PLD.
        if bits(w, 27, 25) == 0b101:
            off = sx(bits(w, 23, 0), 24) << 2
            ins.kind = "call"
            ins.target = addr + 8 + off + (bits(w, 24, 24) << 1)
            ins.tthumb = True
            ins.wregs = {14}
            ins.text = f"blx {ins.target:#x}"
            return ins
        if bits(w, 27, 26) == 0b01 and bits(w, 22, 20) == 0b101:
            ins.text = "pld"
            ins.gen = lambda live: []
            return ins
        return halt("cond 15")

    op3 = bits(w, 27, 25)

    # --- Branch and exchange / misc ---
    if (w & 0x0FFFFFF0) == 0x012FFF10:  # BX
        rm = bits(w, 3, 0)
        ins.text = f"bx{c} {REG[rm]}"
        ins.kind = "jreg"
        ins.treg = rm
        ins.gen = lambda live: [f"t = {rget(ctx, rm)};"]
        return ins
    if (w & 0x0FFFFFF0) == 0x012FFF30:  # BLX reg
        rm = bits(w, 3, 0)
        ins.text = f"blx{c} {REG[rm]}"
        ins.kind = "callr"
        ins.treg = rm
        ins.wregs = {14}
        return ins
    if (w & 0x0FFF0FF0) == 0x016F0F10:  # CLZ
        rd, rm = bits(w, 15, 12), bits(w, 3, 0)
        ins.text = f"clz{c} {REG[rd]}, {REG[rm]}"
        ins.wregs = {rd}
        ins.gen = lambda live: [f"{REG[rd]} = clz32({rget(ctx, rm)});"]
        return ins
    if (w & 0x0FB00FF0) == 0x01000090:  # SWP / SWPB
        b = bits(w, 22, 22)
        rn, rd, rm = bits(w, 19, 16), bits(w, 15, 12), bits(w, 3, 0)
        ins.text = f"swp{'b' if b else ''}{c} {REG[rd]}, {REG[rm]}, [{REG[rn]}]"
        ins.wregs = {rd}
        if b:
            ins.gen = lambda live: [f"{{ u32 a = {REG[rn]}, v = {REG[rm]}; {REG[rd]} = rd8(a); wr8(a, v); }}"]
        else:
            ins.gen = lambda live: [f"{{ u32 a = {REG[rn]}, v = {REG[rm]}; {REG[rd]} = ldr_rot(a); wr32(a, v); }}"]
        return ins
    if (w & 0x0FBF0FFF) == 0x010F0000:  # MRS
        rd = bits(w, 15, 12)
        spsr = bits(w, 22, 22)
        ins.text = f"mrs{c} {REG[rd]}, {'spsr' if spsr else 'cpsr'}"
        ins.wregs = {rd}
        ins.fuse = set(NZCV)
        # a plain read: the flags are in locals, the rest of the CPSR in the context
        if spsr:
            ins.gen = lambda live: [f"{REG[rd]} = c->spsr;"]
        else:
            ins.gen = lambda live: [f"{REG[rd]} = (fn << 31) | (fz << 30) | (fc << 29) | (fv << 28) | (c->cpsr & 0xFFu);"]
        return ins
    if (w & 0x0DB0F000) == 0x0120F000:  # MSR
        spsr = bits(w, 22, 22)
        mask = bits(w, 19, 16)
        if w & (1 << 25):
            val = hexc(ror32(bits(w, 7, 0), bits(w, 11, 8) * 2))
        else:
            val = rget(ctx, bits(w, 3, 0))
        ins.text = f"msr{c} {'spsr' if spsr else 'cpsr'}_{mask:x}, {val}"
        if mask & 8 and not spsr:
            ins.fdef = set(NZCV)
        if spsr:
            m = (0xFF if mask & 1 else 0) | (0xFF00 if mask & 2 else 0) | (0xFF0000 if mask & 4 else 0) | (0xFF000000 if mask & 8 else 0)
            ins.gen = lambda live: [f"c->spsr = (c->spsr & ~{hexc(m)}) | (({val}) & {hexc(m)});"]
        elif mask & ~9:
            ins.sys = True
            ins.wregs = {13, 14}
            ins.gen = lambda live: [f"cpu_write_psr(c, {spsr}, {mask}, {val});"]
        else:
            # flags and/or the control byte: in place while the mode stays; a mode switch (banked
            # sp/lr) or interrupts enabled with one pending take the full path (see Emitter.msr)
            ins.wregs = {13, 14} if mask & 1 else set()
            ins.msr = (mask, val)
        return ins
    if (w & 0x0F900FF0) == 0x01000050:  # QADD/QSUB/QDADD/QDSUB
        opq = bits(w, 22, 21)
        rn, rd, rm = bits(w, 19, 16), bits(w, 15, 12), bits(w, 3, 0)
        fnm = ["qadd", "qsub", "qdadd", "qdsub"][opq]
        ins.text = f"{fnm}{c} {REG[rd]}, {REG[rm]}, {REG[rn]}"
        ins.wregs = {rd}
        ins.gen = lambda live: [f"{REG[rd]} = {fnm}({rget(ctx, rm)}, {rget(ctx, rn)});"]
        return ins
    if (w & 0x0F900090) == 0x01000080:  # SMLAxy / SMLAWy / SMULWy / SMLALxy / SMULxy
        opm = bits(w, 22, 21)
        rd, rn, rs, rm = bits(w, 19, 16), bits(w, 15, 12), bits(w, 11, 8), bits(w, 3, 0)
        x, y = bits(w, 5, 5), bits(w, 6, 6)
        hx = f"(s32)(s16)({REG[rm]} >> 16)" if x else f"(s32)(s16){REG[rm]}"
        hy = f"(s32)(s16)({REG[rs]} >> 16)" if y else f"(s32)(s16){REG[rs]}"
        if opm == 0:
            ins.text = f"smla{c}"
            ins.wregs = {rd}
            ins.gen = lambda live: [f"{REG[rd]} = (u32)({hx} * {hy}) + {REG[rn]};"]
        elif opm == 1:
            hw = f"(s64)(s16)({REG[rs]} >> 16)" if y else f"(s64)(s16){REG[rs]}"
            ins.wregs = {rd}
            if x:  # SMULWy
                ins.text = f"smulw{c}"
                ins.gen = lambda live: [f"{REG[rd]} = (u32)(((s64)(s32){REG[rm]} * {hw}) >> 16);"]
            else:
                ins.text = f"smlaw{c}"
                ins.gen = lambda live: [f"{REG[rd]} = (u32)(((s64)(s32){REG[rm]} * {hw}) >> 16) + {REG[rn]};"]
        elif opm == 2:
            ins.text = f"smlal{c}"
            ins.wregs = {rd, rn}
            ins.gen = lambda live: [f"{{ s64 acc = (s64)(((u64){REG[rd]} << 32) | {REG[rn]}) + (s64)({hx} * {hy}); "
                                    f"{REG[rn]} = (u32)acc; {REG[rd]} = (u32)((u64)acc >> 32); }}"]
        else:
            ins.text = f"smul{c}"
            ins.wregs = {rd}
            ins.gen = lambda live: [f"{REG[rd]} = (u32)({hx} * {hy});"]
        return ins

    # --- Multiply ---
    if (w & 0x0F0000F0) == 0x00000090:
        opm = bits(w, 23, 21)
        s = bits(w, 20, 20)
        rd, rn, rs, rm = bits(w, 19, 16), bits(w, 15, 12), bits(w, 11, 8), bits(w, 3, 0)
        ins.fdef = {"n", "z"} if s else set()
        if 15 in (rd, rn, rs, rm):
            return halt("mul with pc")
        if opm in (0, 1):
            ins.text = f"{'mla' if opm else 'mul'}{'s' if s else ''}{c} {REG[rd]}, {REG[rm]}, {REG[rs]}"
            ins.wregs = {rd}
            acc = f" + {REG[rn]}" if opm else ""

            def g(live, rd=rd, rm=rm, rs=rs, acc=acc, s=s):
                L = [f"{REG[rd]} = {REG[rm]} * {REG[rs]}{acc};"]
                if s and "n" in live:
                    L.append(f"fn = {REG[rd]} >> 31;")
                if s and "z" in live:
                    L.append(f"fz = {REG[rd]} == 0;")
                return L
            ins.gen = g
            return ins
        if opm >= 4:
            signed = opm & 2
            accum = opm & 1
            lo, hi = rn, rd
            ins.text = f"{'s' if signed else 'u'}{'mlal' if accum else 'mull'}{'s' if s else ''}{c} {REG[lo]}, {REG[hi]}, {REG[rm]}, {REG[rs]}"
            ins.wregs = {lo, hi}
            if signed:
                prod = f"(u64)((s64)(s32){REG[rm]} * (s64)(s32){REG[rs]})"
            else:
                prod = f"((u64){REG[rm]} * (u64){REG[rs]})"
            accx = f" + (((u64){REG[hi]} << 32) | {REG[lo]})" if accum else ""

            def g(live, lo=lo, hi=hi, prod=prod, accx=accx, s=s):
                L = [f"{{ u64 p = {prod}{accx}; {REG[lo]} = (u32)p; {REG[hi]} = (u32)(p >> 32);"]
                if s and "n" in live:
                    L.append("fn = (u32)(p >> 63);")
                if s and "z" in live:
                    L.append("fz = p == 0;")
                L.append("}")
                return [" ".join(L)]
            ins.gen = g
            return ins
        return halt("mul op")

    # --- Halfword / signed / doubleword transfers ---
    if op3 == 0 and (w & 0x90) == 0x90 and bits(w, 6, 5) != 0:
        p, u, i, wb, l = bits(w, 24, 24), bits(w, 23, 23), bits(w, 22, 22), bits(w, 21, 21), bits(w, 20, 20)
        rn, rd = bits(w, 19, 16), bits(w, 15, 12)
        sh = bits(w, 6, 5)
        off = hexc((bits(w, 11, 8) << 4) | bits(w, 3, 0)) if i else rget(ctx, bits(w, 3, 0))
        sign = "+" if u else "-"
        base = rget(ctx, rn)
        ea = f"{base} {sign} {off}" if p else base
        kind = {(1, 1): "ldrh", (1, 2): "ldrsb", (1, 3): "ldrsh", (0, 1): "strh", (0, 2): "ldrd", (0, 3): "strd"}[(l, sh)]
        if kind in ("ldrd", "strd") and (rd & 1 or rd == 14):
            return halt("ldrd/strd odd register")
        if rn == 15 and (wb or not p):
            return halt("pc writeback")
        ins.text = f"{kind}{c} {REG[rd]}, [{REG[rn]}{'' if p else ']'}, {sign}{off}{']' if p else ''}{'!' if wb and p else ''}"
        L = [f"u32 ea = {ea};"]
        wr = set()
        if kind == "ldrh":
            L.append(f"u32 v = {ld_expr(2, False, 'ea')};")
        elif kind == "ldrsb":
            L.append(f"u32 v = {ld_expr(1, True, 'ea')};")
        elif kind == "ldrsh":
            L.append(f"u32 v = {ld_expr(2, True, 'ea')};")
        elif kind == "strh":
            L.append(f"wr16(ea, (u16){rget(ctx, rd)});")
        elif kind == "ldrd":
            L.append("u32 v = rd32(ea), v2 = rd32(ea + 4);")
        elif kind == "strd":
            L.append(f"wr32(ea, {rget(ctx, rd)}); wr32(ea + 4, {rget(ctx, rd + 1)});")
        if not p:
            L.append(f"{REG[rn]} = {base} {sign} {off};")
            wr.add(rn)
        elif wb:
            L.append(f"{REG[rn]} = ea;")
            wr.add(rn)
        if kind in ("ldrh", "ldrsb", "ldrsh"):
            if rd == 15:
                return halt("ldrh pc")
            L.append(f"{REG[rd]} = v;")
            wr.add(rd)
        elif kind == "ldrd":
            L.append(f"{REG[rd]} = v; {REG[rd + 1]} = v2;")
            wr |= {rd, rd + 1}
        ins.wregs = wr
        ins.gen = lambda live: ["{ " + " ".join(L) + " }"]
        return ins

    # --- Data processing ---
    if op3 in (0, 1):
        op = bits(w, 24, 21)
        s = bits(w, 20, 20)
        rn, rd = bits(w, 19, 16), bits(w, 15, 12)
        if op in (8, 9, 10, 11) and not s:
            return halt("misc dp")
        b, carry, t2 = dp_operand2(ctx, w)
        a = rget(ctx, rn) if op not in (13, 15) else None
        if rn == 15 and not (w & (1 << 25)) and (w & 0x10):
            a = hexc(ctx.pc() + 4)
        name = DP_NAMES[op]
        if op in (13, 15):
            ins.text = f"{name}{c}{'s' if s else ''} {REG[rd]}, {t2}"
        elif op in (8, 9, 10, 11):
            ins.text = f"{name}{c} {REG[rn]}, {t2}"
        else:
            ins.text = f"{name}{c}{'s' if s else ''} {REG[rd]}, {REG[rn]}, {t2}"
        ins.fdef = dp_flags(op, s, carry is not None) if rd != 15 or op in (8, 9, 10, 11) else set()
        if rd == 13 and rn == 13 and op in (2, 4) and (w & (1 << 25)):
            ins.sp_safe = True  # add/sub sp, sp, #imm
        uses = set()
        if op in (5, 6, 7):
            uses.add("c")
        if "fc" in b or (carry and "fc" in carry):
            uses.add("c")
        ins.fuse = uses
        if rd == 15 and op not in (8, 9, 10, 11):
            if s:
                # movs pc, lr / subs pc, lr, #4: exception return; only in handlers we replace.
                ins.kind = "jreg"
                ins.sys = True
                ins.gen = lambda live: emit_dp(ins, op, 0, 15, a, b, carry, live) + ["cpu_exception_return(c);"]
                return ins
            # add pc, pc, rX, lsl #2: jump table of branches follows (CodeWarrior switch)
            if op == 4 and rn == 15 and not (w & (1 << 25)) and bits(w, 6, 4) == 0 and bits(w, 11, 7) == 2:
                ins.kind = "jt"
                ins.jt_reg = bits(w, 3, 0)
                return ins
            ins.kind = "jreg"
            ins.gen = lambda live: emit_dp(ins, op, 0, 15, a, b, carry, live)
            return ins
        if op not in (8, 9, 10, 11):
            ins.wregs = {rd}
        ins.gen = lambda live: emit_dp(ins, op, s, rd, a, b, carry, live)
        return ins

    # --- Single data transfer ---
    if op3 in (2, 3):
        if op3 == 3 and (w & 0x10):
            return halt("media")
        i, p, u, bb, wb, l = (bits(w, 25, 25), bits(w, 24, 24), bits(w, 23, 23), bits(w, 22, 22),
                              bits(w, 21, 21), bits(w, 20, 20))
        rn, rd = bits(w, 19, 16), bits(w, 15, 12)
        if i:
            off, _ = shift_imm(ctx, bits(w, 3, 0), bits(w, 6, 5), bits(w, 11, 7))
            offt = REG[bits(w, 3, 0)]
        else:
            off = hexc(bits(w, 11, 0))
            offt = f"#{bits(w, 11, 0):#x}"
        sign = "+" if u else "-"
        base = rget(ctx, rn)
        size = 1 if bb else 4
        if rn == 15 and (wb or not p):
            return halt("pc writeback")
        ins.text = (f"{'ldr' if l else 'str'}{c}{'b' if bb else ''} {REG[rd]}, [{REG[rn]}{'' if p else ']'}, "
                    f"{sign}{offt}{']' if p else ''}{'!' if wb and p else ''}")
        # PC-relative literal load: constant address (value still read at runtime: overlays may patch)
        if rn == 15 and p and not i:
            ea = hexc(ctx.pc() + (bits(w, 11, 0) if u else -bits(w, 11, 0)))
            L = [f"u32 ea = {ea};"]
            if l and not bb and rd != 15 and (ctx.pc() + (bits(w, 11, 0) if u else -bits(w, 11, 0))) % 4 == 0:
                ins.lit = ctx.pc() + (bits(w, 11, 0) if u else -bits(w, 11, 0))
        else:
            L = [f"u32 ea = {base} {sign} {off};" if p else f"u32 ea = {base};"]
        wr = set()
        aligned = (rn == 15 and p and not i and (ctx.pc() + bits(w, 11, 0)) % 4 == 0) or \
                  (rn == 13 and not i and bits(w, 11, 0) % 4 == 0)
        on_stack = rn == 13 and not i and (bb or aligned)
        if l:
            if on_stack:
                L.append(f"u32 v = {'SRD8(ea)' if bb else 'SRD32(ea)'};")
            else:
                L.append(f"u32 v = {'rd32(ea)' if aligned and size == 4 else ld_expr(size, False, 'ea')};")
        else:
            val = rget(ctx, rd) if rd != 15 else hexc(ctx.pc() + 4)
            if on_stack:
                L.append(f"{'SWR8' if bb else 'SWR32'}(ea, ({'u8' if bb else 'u32'}){val});")
            else:
                L.append(st_line(size, "ea", f"({'u8' if bb else 'u32'}){val}"))
        if rn == 13 and not i:
            ins.sp_safe = True  # sp +- immediate on writeback
        if not p:
            L.append(f"{REG[rn]} = {base} {sign} {off};")
            wr.add(rn)
        elif wb:
            L.append(f"{REG[rn]} = ea;")
            wr.add(rn)
        if l:
            if rd == 15:
                L.append("t = v;")
                ins.kind = "ldpc"
            else:
                L.append(f"{REG[rd]} = v;")
                wr.add(rd)
        ins.wregs = wr
        ins.gen = lambda live: ["{ " + " ".join(L) + " }"]
        return ins

    # --- Block transfer ---
    if op3 == 4:
        p, u, sbit, wb, l = bits(w, 24, 24), bits(w, 23, 23), bits(w, 22, 22), bits(w, 21, 21), bits(w, 20, 20)
        rn = bits(w, 19, 16)
        rlist = [r for r in range(16) if w & (1 << r)]
        n = len(rlist)
        mode = ("i" if u else "d") + ("b" if p else "a")
        ins.text = f"{'ldm' if l else 'stm'}{c}{mode} {REG[rn]}{'!' if wb else ''}, {{{', '.join(REG[r] for r in rlist)}}}{'^' if sbit else ''}"
        if n == 0 or rn == 15:
            return halt("bad ldm/stm")
        if sbit and not (l and 15 in rlist):
            # user-bank transfer: only in OS context switch code, which is replaced
            ins.sys = True
        if u:
            start = f"{REG[rn]} + {4 if p else 0}"
            final = f"{REG[rn]} + {4 * n}"
        else:
            start = f"{REG[rn]} - {4 * n - (0 if p else 4)}"
            final = f"{REG[rn]} - {4 * n}"
        L = [f"u32 ea = {start};"]
        wr = set()
        stk = rn == 13
        ins.sp_safe = stk
        rd_ = "SRD32" if stk else "rd32"
        if l:
            if n >= 2:
                L.append(" ".join(f"u32 v{k};" for k, r in enumerate(rlist) if r != 15))
                L += blk_load("ea", n, ["t" if r == 15 else f"v{k}" for k, r in enumerate(rlist)], stk)
            else:
                for k, r in enumerate(rlist):
                    if r == 15:
                        L.append(f"t = {rd_}(ea + {4 * k});")
                    else:
                        L.append(f"u32 v{k} = {rd_}(ea + {4 * k});")
            if wb and rn not in rlist:
                L.append(f"{REG[rn]} = {final};")
                wr.add(rn)
            for k, r in enumerate(rlist):
                if r != 15:
                    L.append(f"{REG[r]} = v{k};")
                    wr.add(r)
            if 15 in rlist:
                ins.kind = "ldpc"
                if sbit:
                    L.append("cpu_exception_return(c);")
                    ins.sys = True
        else:
            vals = [REG[r] if r != 15 else hexc(ctx.pc() + 4) for r in rlist]
            if n >= 2:
                L += blk_store("ea", vals, stk)
            else:
                for k, val in enumerate(vals):
                    L.append(f"{'SWR32' if stk else 'wr32'}(ea + {4 * k}, {val});")
            if wb:
                L.append(f"{REG[rn]} = {final};")
                wr.add(rn)
        ins.wregs = wr
        ins.gen = lambda live: ["{ " + " ".join(L) + " }"]
        return ins

    # --- Branch ---
    if op3 == 5:
        off = sx(bits(w, 23, 0), 24) << 2
        target = (addr + 8 + off) & 0xFFFFFFFF
        if w & (1 << 24):
            ins.kind = "call"
            ins.wregs = {14}
            ins.text = f"bl{c} {target:#x}"
        else:
            ins.kind = "b"
            ins.text = f"b{c} {target:#x}"
        ins.target = target
        ins.tthumb = False
        return ins

    # --- Coprocessor / SWI ---
    if op3 == 7:
        if w & (1 << 24):
            ins.kind = "swi"
            ins.swi = bits(w, 23, 16)  # ARM-state SWI number lives in the top byte of the comment
            ins.text = f"swi{c} {bits(w, 23, 0):#x}"
            ins.sys = True
            ins.wregs = {0, 1, 2, 3}
            return ins
        if w & 0x10:
            l = bits(w, 20, 20)
            crn, rd, cpn, op2, crm = bits(w, 19, 16), bits(w, 15, 12), bits(w, 11, 8), bits(w, 7, 5), bits(w, 3, 0)
            op1 = bits(w, 23, 21)
            key = f"0x{(op1 << 12) | (crn << 8) | (crm << 4) | op2:04X}"
            if l:
                ins.text = f"mrc{c} p{cpn}, {op1}, {REG[rd]}, c{crn}, c{crm}, {op2}"
                if rd == 15:
                    ins.fdef = set(NZCV)
                    ins.gen = lambda live: ["{ u32 v = cp15_read(c, %s); c->n = v >> 31; c->z = (v >> 30) & 1; c->c = (v >> 29) & 1; c->v = (v >> 28) & 1; }" % key]
                else:
                    ins.wregs = {rd}
                    ins.gen = lambda live: [f"c->r[{rd}] = cp15_read(c, {key});"]
            else:
                ins.text = f"mcr{c} p{cpn}, {op1}, {REG[rd]}, c{crn}, c{crm}, {op2}"
                ins.gen = lambda live: [f"cp15_write(c, {key}, {rget(ctx, rd)});"]
            ins.sys = True
            return ins
        return halt("cdp")
    if op3 == 6:
        return halt("ldc/stc")
    return halt("unknown")


# --- Thumb ---------------------------------------------------------------------------------------

def decode_thumb(addr, h, h2=None):
    ins = Insn(addr, 2, True, h)
    ctx = Ctx(ins)

    def halt(why):
        ins.kind = "halt"
        ins.text = f"undefined {h:04X} ({why})"
        ins.gen = lambda live: [f"cpu_fault(c, {hexc(addr)}, \"{why}\");"]
        return ins

    top = h >> 13
    if top == 0:
        op = bits(h, 12, 11)
        if op != 3:  # shift by immediate
            amt = bits(h, 10, 6)
            rs, rd = bits(h, 5, 3), bits(h, 2, 0)
            v, carry = shift_imm(ctx, rs, op, amt)
            ins.text = f"{SHIFT_NAMES[op]}s {REG[rd]}, {REG[rs]}, #{amt}"
            ins.wregs = {rd}
            ins.fdef = {"n", "z", "c"} if carry is not None else {"n", "z"}
            ins.fuse = {"c"} if "fc" in v else set()
            ins.gen = lambda live: emit_dp(ins, 13, 1, rd, None, v, carry, live)
            return ins
        i, sub = bits(h, 10, 10), bits(h, 9, 9)
        rn, rs, rd = bits(h, 8, 6), bits(h, 5, 3), bits(h, 2, 0)
        b = hexc(rn) if i else REG[rn]
        ins.text = f"{'subs' if sub else 'adds'} {REG[rd]}, {REG[rs]}, {('#' + str(rn)) if i else REG[rn]}"
        ins.wregs = {rd}
        ins.fdef = set(NZCV)
        ins.gen = lambda live: emit_dp(ins, 2 if sub else 4, 1, rd, REG[rs], b, None, live)
        return ins
    if top == 1:
        op = bits(h, 12, 11)
        rd = bits(h, 10, 8)
        imm = bits(h, 7, 0)
        dop = [13, 10, 4, 2][op]
        ins.text = f"{['movs', 'cmp', 'adds', 'subs'][op]} {REG[rd]}, #{imm}"
        ins.fdef = {"n", "z"} if op == 0 else set(NZCV)
        if op != 1:
            ins.wregs = {rd}
        ins.gen = lambda live: emit_dp(ins, dop, 1, rd, REG[rd], hexc(imm), None, live)
        return ins
    if (h >> 10) == 0b010000:  # ALU
        op = bits(h, 9, 6)
        rs, rd = bits(h, 5, 3), bits(h, 2, 0)
        name = ["ands", "eors", "lsls", "lsrs", "asrs", "adcs", "sbcs", "rors", "tst", "negs", "cmp", "cmn",
                "orrs", "muls", "bics", "mvns"][op]
        ins.text = f"{name} {REG[rd]}, {REG[rs]}"
        D, S = REG[rd], REG[rs]
        if op in (2, 3, 4, 7):
            typ = {2: 0, 3: 1, 4: 2, 7: 3}[op]
            v, carry = f"sh_{SHIFT_NAMES[typ]}({D}, {S} & 0xFF)", f"shc_{SHIFT_NAMES[typ]}({D}, {S} & 0xFF, fc)"
            ins.fdef = {"n", "z", "c"}
            ins.fuse = {"c"}
            ins.wregs = {rd}
            ins.gen = lambda live: emit_dp(ins, 13, 1, rd, None, v, carry, live)
            return ins
        if op == 13:
            ins.fdef = {"n", "z"}
            ins.wregs = {rd}
            ins.gen = lambda live: [f"{D} = {D} * {S};"] + (["fn = %s >> 31;" % D] if "n" in live else []) + (
                ["fz = %s == 0;" % D] if "z" in live else [])
            return ins
        if op == 9:  # NEG = RSB rd, rs, #0
            ins.fdef = set(NZCV)
            ins.wregs = {rd}
            ins.gen = lambda live: emit_dp(ins, 3, 1, rd, S, "0u", None, live)
            return ins
        dop = {0: 0, 1: 1, 5: 5, 6: 6, 8: 8, 10: 10, 11: 11, 12: 12, 14: 14, 15: 15}[op]
        ins.fdef = dp_flags(dop, 1, False)
        if dop in (5, 6):
            ins.fuse = {"c"}
        if dop not in (8, 10, 11):
            ins.wregs = {rd}
        ins.gen = lambda live: emit_dp(ins, dop, 1, rd, D, S, None, live)
        return ins
    if (h >> 10) == 0b010001:  # hi register ops / BX
        op = bits(h, 9, 8)
        h1, h2b = bits(h, 7, 7), bits(h, 6, 6)
        rs = bits(h, 5, 3) | (h2b << 3)
        rd = bits(h, 2, 0) | (h1 << 3)
        if op == 3:
            if h1:  # BLX reg
                ins.text = f"blx {REG[rs]}"
                ins.kind = "callr"
                ins.treg = rs
                ins.wregs = {14}
                return ins
            ins.text = f"bx {REG[rs]}"
            if rs == 15:  # bx pc: switch to ARM at the next word (interworking veneer)
                ins.kind = "b"
                ins.target = (addr + 4) & ~3
                ins.tthumb = False
                return ins
            ins.kind = "jreg"
            ins.treg = rs
            ins.gen = lambda live: [f"t = {rget(ctx, rs)};"]
            return ins
        S = rget(ctx, rs)
        if op == 1:
            ins.text = f"cmp {REG[rd]}, {REG[rs]}"
            ins.fdef = set(NZCV)
            ins.gen = lambda live: emit_dp(ins, 10, 1, rd, rget(ctx, rd), S, None, live)
            return ins
        if op == 0:
            ins.text = f"add {REG[rd]}, {REG[rs]}"
            if rd == 15:
                ins.kind = "jreg"
                ins.gen = lambda live: [f"t = {hexc(ctx.pc())} + {S};"]
                return ins
            ins.wregs = {rd}
            ins.gen = lambda live: [f"{REG[rd]} = {REG[rd]} + {S};"]
            return ins
        ins.text = f"mov {REG[rd]}, {REG[rs]}"
        if rd == 15:
            ins.kind = "jreg"
            ins.gen = lambda live: [f"t = {S};"]
            return ins
        ins.wregs = {rd}
        ins.gen = lambda live: [f"{REG[rd]} = {S};"]
        return ins
    if (h >> 11) == 0b01001:  # LDR pc-relative
        rd = bits(h, 10, 8)
        ea = ((addr + 4) & ~3) + (bits(h, 7, 0) << 2)
        ins.text = f"ldr {REG[rd]}, [pc, #{bits(h, 7, 0) << 2}] ; ={ea:#x}"
        ins.wregs = {rd}
        ins.lit = ea
        ins.gen = lambda live: [f"{REG[rd]} = rd32({hexc(ea)});"]
        return ins
    if (h >> 12) == 0b0101:  # load/store register offset
        op = bits(h, 11, 9)
        ro, rb, rd = bits(h, 8, 6), bits(h, 5, 3), bits(h, 2, 0)
        name = ["str", "strh", "strb", "ldrsb", "ldr", "ldrh", "ldrb", "ldrsh"][op]
        ins.text = f"{name} {REG[rd]}, [{REG[rb]}, {REG[ro]}]"
        ea = f"{REG[rb]} + {REG[ro]}"
        if op == 0:
            ins.gen = lambda live: [f"wr32({ea}, {REG[rd]});"]
        elif op == 1:
            ins.gen = lambda live: [f"wr16({ea}, (u16){REG[rd]});"]
        elif op == 2:
            ins.gen = lambda live: [f"wr8({ea}, (u8){REG[rd]});"]
        else:
            size, signed = {3: (1, True), 4: (4, False), 5: (2, False), 6: (1, False), 7: (2, True)}[op]
            ins.wregs = {rd}
            ins.gen = lambda live: [f"{REG[rd]} = {ld_expr(size, signed, '(' + ea + ')')};"]
        return ins
    if top == 3:  # load/store immediate offset
        bb, l = bits(h, 12, 12), bits(h, 11, 11)
        off = bits(h, 10, 6) << (0 if bb else 2)
        rb, rd = bits(h, 5, 3), bits(h, 2, 0)
        ins.text = f"{'ldr' if l else 'str'}{'b' if bb else ''} {REG[rd]}, [{REG[rb]}, #{off}]"
        ea = f"({REG[rb]} + {off})"
        if l:
            ins.wregs = {rd}
            ins.gen = lambda live: [f"{REG[rd]} = {ld_expr(1 if bb else 4, False, ea)};"]
        else:
            ins.gen = lambda live: [st_line(1 if bb else 4, ea, f"({'u8' if bb else 'u32'}){REG[rd]}")]
        return ins
    if (h >> 12) == 0b1000:  # halfword immediate
        l = bits(h, 11, 11)
        off = bits(h, 10, 6) << 1
        rb, rd = bits(h, 5, 3), bits(h, 2, 0)
        ins.text = f"{'ldrh' if l else 'strh'} {REG[rd]}, [{REG[rb]}, #{off}]"
        ea = f"({REG[rb]} + {off})"
        if l:
            ins.wregs = {rd}
            ins.gen = lambda live: [f"{REG[rd]} = {ld_expr(2, False, ea)};"]
        else:
            ins.gen = lambda live: [f"wr16({ea}, (u16){REG[rd]});"]
        return ins
    if (h >> 12) == 0b1001:  # SP-relative
        l = bits(h, 11, 11)
        rd = bits(h, 10, 8)
        off = bits(h, 7, 0) << 2
        ins.text = f"{'ldr' if l else 'str'} {REG[rd]}, [sp, #{off}]"
        if l:
            ins.wregs = {rd}
            ins.gen = lambda live: [f"{REG[rd]} = SRD32(sp + {off});"]
        else:
            ins.gen = lambda live: [f"SWR32(sp + {off}, {REG[rd]});"]
        return ins
    if (h >> 12) == 0b1010:  # ADD rd, pc/sp, #imm
        sp_ = bits(h, 11, 11)
        rd = bits(h, 10, 8)
        off = bits(h, 7, 0) << 2
        ins.wregs = {rd}
        if sp_:
            ins.text = f"add {REG[rd]}, sp, #{off}"
            ins.gen = lambda live: [f"{REG[rd]} = sp + {off};"]
        else:
            v = ((addr + 4) & ~3) + off
            ins.text = f"add {REG[rd]}, pc, #{off} ; ={v:#x}"
            ins.gen = lambda live: [f"{REG[rd]} = {hexc(v)};"]
        return ins
    if (h >> 8) == 0b10110000:  # ADD sp, #imm
        off = bits(h, 6, 0) << 2
        neg = bits(h, 7, 7)
        ins.text = f"add sp, #{'-' if neg else ''}{off}"
        ins.wregs = {13}
        ins.sp_safe = True
        ins.gen = lambda live: [f"sp = sp {'-' if neg else '+'} {off};"]
        return ins
    if (h >> 12) == 0b1011 and bits(h, 10, 9) == 0b10:  # PUSH/POP
        l = bits(h, 11, 11)
        extra = bits(h, 8, 8)
        rlist = [r for r in range(8) if h & (1 << r)]
        if l:
            if extra:
                rlist.append(15)
            ins.text = f"pop {{{', '.join(REG[r] for r in rlist)}}}"
            n = len(rlist)
            L = []
            if n >= 2:
                L += blk_load("sp", n, ["t" if r == 15 else REG[r] for r in rlist], True)
            else:
                for k, r in enumerate(rlist):
                    L.append(f"t = SRD32(sp + {4 * k});" if r == 15 else f"{REG[r]} = SRD32(sp + {4 * k});")
            L.append(f"sp = sp + {4 * n};")
            ins.sp_safe = True
            ins.wregs = {r for r in rlist if r != 15} | {13}
            if extra:
                ins.kind = "ldpc"
        else:
            if extra:
                rlist.append(14)
            ins.text = f"push {{{', '.join(REG[r] for r in rlist)}}}"
            n = len(rlist)
            if n >= 2:
                L = ["u32 ea = sp - %d;" % (4 * n)] + blk_store("ea", [REG[r] for r in rlist], True)
            else:
                L = [f"SWR32(sp - {4 * (n - k)}, {REG[r]});" for k, r in enumerate(rlist)]
            L.append(f"sp = sp - {4 * n};")
            ins.wregs = {13}
            ins.sp_safe = True
        if not rlist:
            return halt("empty push/pop")
        ins.gen = lambda live: ["{ " + " ".join(L) + " }"]
        return ins
    if (h >> 8) == 0b10111110:
        return halt("bkpt")
    if (h >> 12) == 0b1100:  # LDMIA/STMIA
        l = bits(h, 11, 11)
        rb = bits(h, 10, 8)
        rlist = [r for r in range(8) if h & (1 << r)]
        if not rlist:
            return halt("empty ldm")
        ins.text = f"{'ldmia' if l else 'stmia'} {REG[rb]}!, {{{', '.join(REG[r] for r in rlist)}}}"
        n = len(rlist)
        L = [f"u32 ea = {REG[rb]};"]
        if l:
            if n >= 2:
                L.append(" ".join(f"u32 v{k};" for k in range(n)))
                L += blk_load("ea", n, [f"v{k}" for k in range(n)])
            else:
                for k, r in enumerate(rlist):
                    L.append(f"u32 v{k} = rd32(ea + {4 * k});")
            if rb not in rlist:
                L.append(f"{REG[rb]} = ea + {4 * n};")
            for k, r in enumerate(rlist):
                L.append(f"{REG[r]} = v{k};")
            ins.wregs = set(rlist) | {rb}
        else:
            if n >= 2:
                L += blk_store("ea", [REG[r] for r in rlist])
            else:
                for k, r in enumerate(rlist):
                    L.append(f"wr32(ea + {4 * k}, {REG[r]});")
            L.append(f"{REG[rb]} = ea + {4 * n};")
            ins.wregs = {rb}
        ins.gen = lambda live: ["{ " + " ".join(L) + " }"]
        return ins
    if (h >> 12) == 0b1101:  # Bcond / SWI
        cond = bits(h, 11, 8)
        if cond == 15:
            ins.kind = "swi"
            ins.swi = bits(h, 7, 0)
            ins.text = f"swi {ins.swi:#x}"
            ins.sys = True
            ins.wregs = {0, 1, 2, 3}
            return ins
        if cond == 14:
            return halt("thumb cond 14")
        ins.cond = cond
        ins.kind = "b"
        ins.target = (addr + 4 + (sx(bits(h, 7, 0), 8) << 1)) & 0xFFFFFFFF
        ins.text = f"b{COND_NAME[cond]} {ins.target:#x}"
        return ins
    if (h >> 11) == 0b11100:  # B
        ins.kind = "b"
        ins.target = (addr + 4 + (sx(bits(h, 10, 0), 11) << 1)) & 0xFFFFFFFF
        ins.text = f"b {ins.target:#x}"
        return ins
    if (h >> 11) == 0b11110:  # BL/BLX prefix: combine with the suffix
        if h2 is None or (h2 >> 11) not in (0b11111, 0b11101):
            return halt("lone bl prefix")
        hi = sx(bits(h, 10, 0), 11) << 12
        lo = bits(h2, 10, 0) << 1
        ins.size = 4
        ins.raw = h | (h2 << 16)
        ins.kind = "call"
        ins.wregs = {14}
        if (h2 >> 11) == 0b11111:
            ins.target = (addr + 4 + hi + lo) & 0xFFFFFFFF
            ins.tthumb = True
            ins.text = f"bl {ins.target:#x}"
        else:
            ins.target = (addr + 4 + hi + lo) & 0xFFFFFFFC
            ins.tthumb = False
            ins.text = f"blx {ins.target:#x}"
        return ins
    return halt("unknown thumb")


def decode(mem, addr, thumb):
    """mem: callable(addr, size) -> int or None."""
    if thumb:
        h = mem(addr, 2)
        if h is None:
            return None
        h2 = mem(addr + 2, 2) if (h >> 11) == 0b11110 else None
        return decode_thumb(addr, h, h2)
    w = mem(addr, 4)
    if w is None:
        return None
    return decode_arm(addr, w)
