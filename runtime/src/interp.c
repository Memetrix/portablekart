/* The game's rarely run functions, interpreted from the guest's own memory instead of compiled.
 *
 * The program has 10,000 functions; the ones the game was ever seen to spend time in are a quarter of
 * the compiled code. The rest (tools/recomp/hot.txt lists what stays compiled) run here: each is one
 * entry in the function table (interp_arm, interp_thumb) and an inline stub in funcs.h, so compiled code
 * calls them like any other function. That takes 6 MB off the program, which the PSP-1000 needs.
 *
 * It follows the compiled code's rules (tools/recomp/cpu.py, recomp.py): registers in the context, a
 * guest call is a host call, a jump to the address the function was called with is a return, a branch to
 * another function's entry is a tail call, interrupts are taken when an MSR enables them. */
#include "rt.h"

#define R(n) (r[n])
#define PCV(n) ((n) == 15 ? pc + 8 : r[n])

static u32 shifter(Cpu *c, u32 w, u32 pc, u32 *carry) { /* operand 2 of data processing, and its carry */
    u32 *r = c->r;
    if (w & (1u << 25)) {
        u32 rot = (w >> 8 & 15) * 2, v = ror32(w & 0xFF, rot);
        *carry = rot ? v >> 31 : c->c;
        return v;
    }
    u32 rm = w & 15, typ = w >> 5 & 3, v = r[rm];
    if (w & 0x10) {
        if (rm == 15) v = pc + 12;
        u32 s = r[w >> 8 & 15] & 0xFF;
        if (!s) {
            *carry = c->c;
            return v;
        }
        switch (typ) {
        case 0: *carry = s < 32 ? v >> (32 - s) & 1 : s == 32 ? v & 1 : 0; return s < 32 ? v << s : 0;
        case 1: *carry = s < 32 ? v >> (s - 1) & 1 : s == 32 ? v >> 31 : 0; return s < 32 ? v >> s : 0;
        case 2: *carry = s < 32 ? v >> (s - 1) & 1 : v >> 31; return (u32)((s32)v >> (s < 32 ? s : 31));
        default: v = ror32(v, s); *carry = v >> 31; return v;
        }
    }
    if (rm == 15) v = pc + 8;
    u32 s = w >> 7 & 31;
    switch (typ) {
    case 0:
        *carry = s ? v >> (32 - s) & 1 : c->c;
        return v << s;
    case 1:
        *carry = s ? v >> (s - 1) & 1 : v >> 31;
        return s ? v >> s : 0;
    case 2:
        *carry = s ? v >> (s - 1) & 1 : v >> 31;
        return (u32)((s32)v >> (s ? s : 31));
    default:
        *carry = s ? v >> (s - 1) & 1 : v & 1;
        return s ? ror32(v, s) : c->c << 31 | v >> 1;
    }
}

/* one of the 16 data processing operations; the result, flags set when s */
static u32 alu(Cpu *c, u32 op, u32 a, u32 b, u32 carry, int s) {
    u32 res, C = c->c, V = c->v;
    switch (op) {
    case 0: case 8: res = a & b, C = carry; break;
    case 1: case 9: res = a ^ b, C = carry; break;
    case 2: case 10: res = a - b, C = a >= b, V = ((a ^ b) & (a ^ res)) >> 31; break;
    case 3: res = b - a, C = b >= a, V = ((b ^ a) & (b ^ res)) >> 31; break;
    case 4: case 11: res = a + b, C = res < a, V = (~(a ^ b) & (a ^ res)) >> 31; break;
    case 5: { u64 t = (u64)a + b + c->c; res = (u32)t, C = (u32)(t >> 32), V = (~(a ^ b) & (a ^ res)) >> 31; break; }
    case 6: res = a - b - !c->c, C = (u64)a >= (u64)b + !c->c, V = ((a ^ b) & (a ^ res)) >> 31; break;
    case 7: res = b - a - !c->c, C = (u64)b >= (u64)a + !c->c, V = ((b ^ a) & (b ^ res)) >> 31; break;
    case 12: res = a | b, C = carry; break;
    case 13: res = b, C = carry; break;
    case 14: res = a & ~b, C = carry; break;
    default: res = ~b, C = carry; break;
    }
    if (s) c->n = res >> 31, c->z = res == 0, c->c = C, c->v = V;
    return res;
}

static int cond_ok(const Cpu *c, u32 cond) {
    switch (cond) {
    case 0: return c->z != 0;
    case 1: return !c->z;
    case 2: return c->c != 0;
    case 3: return !c->c;
    case 4: return c->n != 0;
    case 5: return !c->n;
    case 6: return c->v != 0;
    case 7: return !c->v;
    case 8: return c->c && !c->z;
    case 9: return !c->c || c->z;
    case 10: return !c->n == !c->v;
    case 11: return !c->n != !c->v;
    case 12: return !c->z && !c->n == !c->v;
    case 13: return c->z || !c->n != !c->v;
    default: return 1;
    }
}

static s32 sat(s64 v) { return v > 0x7FFFFFFF ? 0x7FFFFFFF : v < -0x7FFFFFFFLL - 1 ? (s32)0x80000000 : (s32)v; }

static void msr_cpsr(Cpu *c, u32 mask, u32 v) {
    cpu_set_stk(c); /* (an interrupt taken here runs on this stack) */
    cpu_write_psr(c, 0, mask, v);
}

static void run(Cpu *c, u32 pc, int thumb) {
    u32 *r = c->r;
    const u32 entry = pc, entry_lr = c->ret;
    u32 t; /* a jump's target */
    TRACE(pc);
    PROF_ENTER(pc);
    for (;;) {
        if (!thumb) {
            const u32 w = mem_rd32(pc), cond = w >> 28;
            u32 next = pc + 4;
            if (cond == 15) {
                if ((w >> 25 & 7) == 5) { /* BLX to Thumb */
                    r[14] = c->ret = next;
                    cpu_set_stk(c);
                    call_indirect(c, (pc + 8 + ((u32)((s32)(w << 8) >> 8) << 2) + (w >> 24 & 1) * 2) | 1);
                } else if ((w >> 26 & 3) != 1) goto undef; /* (PLD does nothing) */
                pc = next;
                continue;
            }
            if (cond != 14 && !cond_ok(c, cond)) {
                pc = next;
                continue;
            }
            const u32 rn = w >> 16 & 15, rd = w >> 12 & 15, rs = w >> 8 & 15, rm = w & 15;
            switch (w >> 25 & 7) {
            case 0:
                if ((w & 0x0FFFFFD0) == 0x012FFF10) { /* BX, BLX */
                    t = PCV(rm);
                    if (w & 0x20 || (r[14] == next && mem_rd32(pc - 4) == 0xE1A0E00F)) { /* (mov lr, pc; bx) */
                        r[14] = c->ret = next;
                        cpu_set_stk(c);
                        call_indirect(c, t);
                        break;
                    }
                    goto jump;
                }
                if ((w & 0x0FFF0FF0) == 0x016F0F10) { r[rd] = clz32(PCV(rm)); break; }
                if ((w & 0x0FB00FF0) == 0x01000090) { /* SWP, SWPB */
                    u32 a = r[rn], v = r[rm];
                    if (w & (1u << 22)) r[rd] = mem_rd8(a), mem_wr8(a, v);
                    else r[rd] = ror32(mem_rd32(a & ~3u), (a & 3) * 8), mem_wr32(a, v);
                    break;
                }
                if ((w & 0x0FBF0FFF) == 0x010F0000) { r[rd] = cpu_read_psr(c, w >> 22 & 1); break; }
                if ((w & 0x0FB0FFF0) == 0x0120F000) {
                    if (w & (1u << 22)) cpu_write_psr(c, 1, rn, PCV(rm));
                    else msr_cpsr(c, rn, PCV(rm));
                    break;
                }
                if ((w & 0x0F900FF0) == 0x01000050) { /* QADD, QSUB, QDADD, QDSUB */
                    s32 a = (s32)r[rm], b = (s32)r[rn];
                    if (w & (1u << 22)) b = sat((s64)b * 2);
                    r[rd] = (u32)sat(w & (1u << 21) ? (s64)a - b : (s64)a + b);
                    break;
                }
                if ((w & 0x0F900090) == 0x01000080) { /* the 16-bit multiplies (rd and rn swapped here) */
                    s32 hx = (s16)(w & 0x20 ? r[rm] >> 16 : r[rm]), hy = (s16)(w & 0x40 ? r[rs] >> 16 : r[rs]);
                    switch (w >> 21 & 3) {
                    case 0: r[rn] = (u32)(hx * hy) + r[rd]; break;
                    case 1: r[rn] = (u32)(((s64)(s32)r[rm] * hy) >> 16) + (w & 0x20 ? 0 : r[rd]); break;
                    case 2: {
                        s64 acc = (s64)((u64)r[rn] << 32 | r[rd]) + (s64)(hx * hy);
                        r[rd] = (u32)acc, r[rn] = (u32)((u64)acc >> 32);
                        break;
                    }
                    default: r[rn] = (u32)(hx * hy);
                    }
                    break;
                }
                if ((w & 0xF0) == 0x90) { /* multiplies (rd and rn swapped here) */
                    u32 op = w >> 21 & 7;
                    if (op < 2) {
                        u32 v = r[rm] * r[rs] + (op ? r[rd] : 0);
                        r[rn] = v;
                        if (w & (1u << 20)) c->n = v >> 31, c->z = v == 0;
                    } else if (op >= 4) {
                        u64 p = op & 2 ? (u64)((s64)(s32)r[rm] * (s32)r[rs]) : (u64)r[rm] * r[rs];
                        if (op & 1) p += (u64)r[rn] << 32 | r[rd];
                        r[rd] = (u32)p, r[rn] = (u32)(p >> 32);
                        if (w & (1u << 20)) c->n = (u32)(p >> 63), c->z = p == 0;
                    } else goto undef;
                    break;
                }
                if ((w & 0x90) == 0x90) { /* halfword, signed and doubleword transfers */
                    u32 off = w & (1u << 22) ? rs << 4 | rm : PCV(rm), base = PCV(rn);
                    u32 after = w & (1u << 23) ? base + off : base - off, ea = w & (1u << 24) ? after : base, v = 0, v2 = 0;
                    const u32 kind = (w >> 20 & 1) << 2 | (w >> 5 & 3);
                    switch (kind) {
                    case 1: mem_wr16(ea, PCV(rd) & 0xFFFF); break;
                    case 2: v = mem_rd32(ea), v2 = mem_rd32(ea + 4); break;
                    case 3: { u32 s0 = r[rd], s1 = r[rd + 1]; mem_wr32(ea, s0); mem_wr32(ea + 4, s1); break; }
                    case 5: v = mem_rd16(ea) & 0xFFFF; break;
                    case 6: v = (u32)(s32)(s8)mem_rd8(ea); break;
                    default: v = (u32)(s32)(s16)mem_rd16(ea);
                    }
                    if (!(w & (1u << 24)) || w & (1u << 21)) r[rn] = after;
                    if (kind == 2) r[rd] = v, r[rd + 1] = v2;
                    else if (kind > 3) r[rd] = v;
                    break;
                }
                /* fall through */
            case 1: {
                const u32 op = w >> 21 & 15, s = w >> 20 & 1;
                if (op >= 8 && op < 12 && !s) {
                    if ((w & 0x0FB0F000) != 0x0320F000) goto undef;
                    u32 v = ror32(w & 0xFF, rs * 2); /* MSR with an immediate */
                    if (w & (1u << 22)) cpu_write_psr(c, 1, rn, v);
                    else msr_cpsr(c, rn, v);
                    break;
                }
                u32 carry, b = shifter(c, w, pc, &carry);
                u32 a = rn == 15 ? pc + (!(w & (1u << 25)) && w & 0x10 ? 12 : 8) : r[rn];
                if (rd == 15 && (op < 8 || op > 11)) {
                    if (s) goto undef; /* (exception returns: only in handlers the runtime replaces) */
                    t = alu(c, op, a, b, carry, 0);
                    if (op == 4 && rn == 15) { /* a switch: into the branches after it */
                        pc = t & ~3u;
                        continue;
                    }
                    goto jump;
                }
                u32 res = alu(c, op, a, b, carry, (int)s);
                if (op < 8 || op > 11) r[rd] = res;
                break;
            }
            case 3:
                if (w & 0x10) goto undef;
                /* fall through */
            case 2: {
                u32 carry, off = w & (1u << 25) ? shifter(c, w & ~((1u << 25) | 0x10u), pc, &carry) : w & 0xFFF;
                u32 base = PCV(rn), after = w & (1u << 23) ? base + off : base - off, ea = w & (1u << 24) ? after : base;
                const int byte = w >> 22 & 1, wb = !(w & (1u << 24)) || w & (1u << 21);
                if (w & (1u << 20)) {
                    u32 v = byte ? mem_rd8(ea) & 0xFF : ror32(mem_rd32(ea & ~3u), (ea & 3) * 8);
                    if (wb) r[rn] = after;
                    if (rd == 15) {
                        t = v;
                        goto jump;
                    }
                    r[rd] = v;
                } else {
                    u32 v = rd == 15 ? pc + 12 : r[rd];
                    if (byte) mem_wr8(ea, v & 0xFF);
                    else mem_wr32(ea, v);
                    if (wb) r[rn] = after;
                }
                break;
            }
            case 4: {
                const u32 list = w & 0xFFFF, n = (u32)__builtin_popcount(list), base = r[rn];
                if (!n || rn == 15 || w & (1u << 22)) goto undef; /* (user-bank transfers: only in the runtime's own handlers) */
                const int p = w >> 24 & 1, u = w >> 23 & 1;
                u32 ea = u ? base + (p ? 4 : 0) : base - 4 * n + (p ? 0 : 4), after = u ? base + 4 * n : base - 4 * n;
                if (w & (1u << 20)) {
                    u32 v[16];
                    for (u32 k = 0; k < n; k++) v[k] = mem_rd32(ea + 4 * k);
                    if (w & (1u << 21) && !(list >> rn & 1)) r[rn] = after;
                    u32 k = 0;
                    for (u32 i = 0; i < 15; i++)
                        if (list >> i & 1) r[i] = v[k++];
                    if (list >> 15) {
                        t = v[k];
                        goto jump;
                    }
                } else {
                    for (u32 i = 0; i < 16; i++)
                        if (list >> i & 1) mem_wr32(ea, i == 15 ? pc + 12 : r[i]), ea += 4;
                    if (w & (1u << 21)) r[rn] = after;
                }
                break;
            }
            case 5:
                t = pc + 8 + ((u32)((s32)(w << 8) >> 8) << 2);
                if (w & (1u << 24)) {
                    r[14] = c->ret = next;
                    cpu_set_stk(c);
                    call_indirect(c, t);
                    break;
                }
                goto branch;
            case 7:
                if (w & (1u << 24)) {
                    cpu_set_stk(c);
                    bios_swi(c, w >> 16 & 0xFF);
                    break;
                }
                if (w & 0x10) {
                    const u32 key = (w >> 21 & 7) << 12 | rn << 8 | rm << 4 | (w >> 5 & 7);
                    cpu_set_stk(c);
                    if (w & (1u << 20)) {
                        u32 v = cp15_read(c, key);
                        if (rd == 15) c->n = v >> 31, c->z = v >> 30 & 1, c->c = v >> 29 & 1, c->v = v >> 28 & 1;
                        else r[rd] = v;
                    } else cp15_write(c, key, PCV(rd));
                    break;
                }
                /* fall through */
            default: goto undef;
            }
            pc = next;
            continue;
        }

        { /* Thumb */
            const u32 h = mem_rd16(pc) & 0xFFFF, d = h & 7, s = h >> 3 & 7;
            u32 next = pc + 2;
            switch (h >> 12) {
            case 0: case 1: {
                const u32 op = h >> 11 & 3;
                if (op == 3) {
                    const u32 k = h >> 6 & 7, b = h & 0x400 ? k : r[k];
                    r[d] = alu(c, h & 0x200 ? 2 : 4, r[s], b, 0, 1);
                } else { /* the ARM form of the same shift */
                    u32 carry, v = shifter(c, op << 5 | (h >> 6 & 31) << 7 | s, pc, &carry);
                    r[d] = alu(c, 13, 0, v, carry, 1);
                }
                break;
            }
            case 2: case 3: {
                static const u8 ops[4] = {13, 10, 4, 2};
                const u32 op = ops[h >> 11 & 3], x = h >> 8 & 7, v = alu(c, op, r[x], h & 0xFF, c->c, 1);
                if (op != 10) r[x] = v;
                break;
            }
            case 4:
                if (!(h & 0xC00)) {
                    const u32 op = h >> 6 & 15;
                    if (op == 2 || op == 3 || op == 4 || op == 7) { /* shifts by a register */
                        u32 carry, v = shifter(c, 0x10u | (op == 7 ? 3 : op - 2) << 5 | s << 8 | d, pc, &carry);
                        r[d] = alu(c, 13, 0, v, carry, 1);
                    } else if (op == 13) {
                        r[d] *= r[s];
                        c->n = r[d] >> 31, c->z = r[d] == 0;
                    } else if (op == 9) r[d] = alu(c, 3, r[s], 0, 0, 1);
                    else {
                        u32 v = alu(c, op, r[d], r[s], c->c, 1);
                        if (op != 8 && op != 10 && op != 11) r[d] = v;
                    }
                } else if ((h & 0xC00) == 0x400) {
                    const u32 hs = h >> 3 & 15, hd = d | (h >> 4 & 8), v = hs == 15 ? pc + 4 : r[hs];
                    switch (h >> 8 & 3) {
                    case 0:
                        if (hd == 15) {
                            t = (pc + 4 + v) | 1;
                            goto jump;
                        }
                        r[hd] += v;
                        break;
                    case 1: alu(c, 10, hd == 15 ? pc + 4 : r[hd], v, 0, 1); break;
                    case 2:
                        if (hd == 15) {
                            t = v | 1;
                            goto jump;
                        }
                        r[hd] = v;
                        break;
                    default:
                        if (h & 0x80) { /* BLX */
                            r[14] = c->ret = next | 1;
                            cpu_set_stk(c);
                            call_indirect(c, v);
                        } else if (hs == 15) { /* bx pc: on in ARM code */
                            pc = (pc + 4) & ~3u;
                            thumb = 0;
                            continue;
                        } else {
                            t = v;
                            goto jump;
                        }
                    }
                } else r[h >> 8 & 7] = mem_rd32(((pc + 4) & ~3u) + (h & 0xFF) * 4);
                break;
            case 5: {
                const u32 ea = r[s] + r[h >> 6 & 7];
                switch (h >> 9 & 7) {
                case 0: mem_wr32(ea, r[d]); break;
                case 1: mem_wr16(ea, r[d] & 0xFFFF); break;
                case 2: mem_wr8(ea, r[d] & 0xFF); break;
                case 3: r[d] = (u32)(s32)(s8)mem_rd8(ea); break;
                case 4: r[d] = ror32(mem_rd32(ea & ~3u), (ea & 3) * 8); break;
                case 5: r[d] = mem_rd16(ea) & 0xFFFF; break;
                case 6: r[d] = mem_rd8(ea) & 0xFF; break;
                default: r[d] = (u32)(s32)(s16)mem_rd16(ea);
                }
                break;
            }
            case 6: case 7: {
                const u32 o = h >> 6 & 31, ea = r[s] + (h & 0x1000 ? o : o * 4);
                switch (h >> 11 & 3) {
                case 0: mem_wr32(ea, r[d]); break;
                case 1: r[d] = ror32(mem_rd32(ea & ~3u), (ea & 3) * 8); break;
                case 2: mem_wr8(ea, r[d] & 0xFF); break;
                default: r[d] = mem_rd8(ea) & 0xFF;
                }
                break;
            }
            case 8: {
                const u32 ea = r[s] + (h >> 6 & 31) * 2;
                if (h & 0x800) r[d] = mem_rd16(ea) & 0xFFFF;
                else mem_wr16(ea, r[d] & 0xFFFF);
                break;
            }
            case 9: {
                const u32 ea = r[13] + (h & 0xFF) * 4;
                if (h & 0x800) r[h >> 8 & 7] = mem_rd32(ea);
                else mem_wr32(ea, r[h >> 8 & 7]);
                break;
            }
            case 10: r[h >> 8 & 7] = (h & 0x800 ? r[13] : (pc + 4) & ~3u) + (h & 0xFF) * 4; break;
            case 11:
                if ((h & 0xF00) == 0) r[13] += h & 0x80 ? 0u - (h & 0x7F) * 4 : (h & 0x7F) * 4;
                else if ((h & 0x600) == 0x400) {
                    const u32 n = (u32)__builtin_popcount(h & 0x1FF);
                    if (!n) goto undef;
                    u32 ea = h & 0x800 ? r[13] : r[13] - 4 * n;
                    if (h & 0x800) {
                        for (u32 i = 0; i < 8; i++)
                            if (h >> i & 1) r[i] = mem_rd32(ea), ea += 4;
                        r[13] += 4 * n;
                        if (h & 0x100) {
                            t = mem_rd32(ea);
                            goto jump;
                        }
                    } else {
                        r[13] = ea;
                        for (u32 i = 0; i < 8; i++)
                            if (h >> i & 1) mem_wr32(ea, r[i]), ea += 4;
                        if (h & 0x100) mem_wr32(ea, r[14]);
                    }
                } else goto undef;
                break;
            case 12: {
                const u32 x = h >> 8 & 7, list = h & 0xFF, base = r[x], n = (u32)__builtin_popcount(list);
                u32 v[8], k = 0;
                if (!list) goto undef;
                if (h & 0x800) {
                    for (; k < n; k++) v[k] = mem_rd32(base + 4 * k);
                    r[x] = base + 4 * n;
                    k = 0;
                    for (u32 i = 0; i < 8; i++)
                        if (list >> i & 1) r[i] = v[k++];
                } else {
                    for (u32 i = 0; i < 8; i++)
                        if (list >> i & 1) mem_wr32(base + 4 * k++, r[i]);
                    r[x] = base + 4 * n;
                }
                break;
            }
            case 13: {
                const u32 cond = h >> 8 & 15;
                if (cond == 15) {
                    cpu_set_stk(c);
                    bios_swi(c, h & 0xFF);
                    break;
                }
                if (cond == 14) goto undef;
                if (!cond_ok(c, cond)) break;
                t = pc + 4 + ((u32)((s32)(h << 24) >> 24) << 1);
                goto branch;
            }
            case 14:
                if (h & 0x800) goto undef;
                t = pc + 4 + ((u32)((s32)(h << 21) >> 21) << 1);
                goto branch;
            default: { /* BL, BLX: two halves */
                const u32 h2 = mem_rd16(pc + 2) & 0xFFFF;
                if (h & 0x800 || (h2 >> 11 != 31 && h2 >> 11 != 29)) goto undef;
                next = pc + 4;
                t = pc + 4 + ((u32)((s32)(h << 21) >> 21) << 12) + ((h2 & 0x7FF) << 1);
                r[14] = c->ret = next | 1;
                cpu_set_stk(c);
                call_indirect(c, h2 >> 11 == 31 ? t | 1 : t & ~3u);
            }
            }
            pc = next;
            continue;
        }

    branch: /* a direct branch: in this function, or into another one (then its return is ours) */
        if ((t < entry || t > pc) && t != entry && lookup_known(t)) {
            c->ret = entry_lr;
            cpu_set_stk(c);
            call_indirect(c, t | (u32)thumb);
            break;
        }
        pc = t;
        continue;

    jump: /* an indirect one: the return, a switch's case, or somewhere else */
        if (t == entry_lr) break;
        if ((t & ~1u) != entry && t - entry < 0x8000u && !lookup_known(t)) {
            pc = t & ~1u;
            thumb = (int)(t & 1);
            continue;
        }
        cpu_set_stk(c);
        jump_indirect(c, t, entry_lr);
        break;

    undef:
        plat_log("interpreter: %08X in the function at %08X, called from %08X\n", pc, entry, entry_lr);
        cpu_fault(c, pc, "interpreter: undefined instruction");
    }
    PROF_LEAVE;
}

void interp_run(Cpu *c, u32 addr, int thumb) {
    run(c, addr & ~1u, thumb);
    cpu_set_stk(c);
}

/* the same for a function whose compiled callers use the native convention: r0-r3 and sp in, r1:r0 out,
 * the context's callee-saved registers as they were (dispatch.c call_native, the other way round) */
u64 interp_native(Cpu *c, u32 sp, u32 r0, u32 r1, u32 r2, u32 r3, u32 addr, int thumb) {
    u32 keep[10];
    for (int i = 0; i < 10; i++) keep[i] = c->r[4 + i];
    u8 *const stk = c->stk;
    c->r[0] = r0, c->r[1] = r1, c->r[2] = r2, c->r[3] = r3, c->r[13] = sp, c->r[14] = c->ret;
    cpu_set_stk(c);
    run(c, addr & ~1u, thumb);
    const u64 rv = (u64)c->r[1] << 32 | c->r[0];
    for (int i = 0; i < 10; i++) c->r[4 + i] = keep[i];
    c->stk = stk;
    return rv;
}

/* what the function table holds for them (dispatch.c knows both by address) */
void interp_arm(Cpu *c) { cpu_fault(c, 0, "interpreter entry called directly"); }
void interp_thumb(Cpu *c) { cpu_fault(c, 1, "interpreter entry called directly"); }
