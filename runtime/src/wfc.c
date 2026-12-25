/* The game's own internet race (race setup +8 = 5, made for Nintendo's service) over our
 * groups, in place of the wireless one's lockstep (3): every console drives its own kart at once and shows the
 * others where they say they are. The karts' part (36-byte snapshots carried on by their speed), the items' and the
 * results' are the game's code as it is; its session module (0x0205A2AC..0x0205D0BC) is for four racers, and what of
 * it counts to four is here for eight. What the others read of the session stays where it was: per racer 0x88 bytes
 * from +0x104 (eight fit once the event queues live here), +0x724, +0x728, +0x749, +0x754, +0x758, +0x75C. */
#include <stdlib.h>
#include <string.h>
#include "rt.h"
#include "net.h"

enum { NS = 8, NEV = 16, EVLEN = 20, ROOM = 0x30, SES = 0x0217A9F4, MAP = 0x0217A9F8, SETUP = 0x021759A0, RESULTS = 0x021755FC };
enum { T_PING, T_HERE, T_COUNT, T_STATE, T_ALIVE = 5 };
int wfc_on = -1, wfc_race;
static Cpu *cpu; /* the game's thread, while one of the functions here runs */
static int n_racers, my_racer, me; /* me: our slot */
static u32 node_of[NS];
static u8 name_of[NS][20]; /* by slot, from their first packets (the game asks Nintendo's service: it had none) */
static u32 S; /* the session, 0 none */

/* racer -> slot (table +0), slot -> racer (+6): with more than four the two overlap at 6 and 7, and this numbering
 * says the same in both */
static const u8 slot8[NS] = {7, 0, 2, 3, 4, 5, 1, 6};
static int slot_of(int racer) { return n_racers > 4 ? slot8[racer] : racer; }
static int racer_of(int slot) {
    for (int r = 0; r < n_racers; r++)
        if (slot_of(r) == slot) return r;
    return -1;
}
static u32 all_slots(void) {
    u32 m = 0;
    for (int r = 0; r < n_racers; r++) m |= 1u << slot_of(r);
    return m;
}
static void write_map(void) {
    u32 a = rd32(MAP);
    if ((a >> 22) != 8) return;
    u8 t[14];
    memset(t, 0xFF, sizeof t);
    for (int r = 0; r < n_racers; r++) t[r] = (u8)slot_of(r);
    if (n_racers <= 4) t[4] = (u8)all_slots();
    for (int r = 0; r < n_racers; r++) t[6 + slot_of(r)] = (u8)r;
    for (u32 i = 0; i < sizeof t; i++) wr8(a + i, t[i]);
}

/* --- the session --------------------------------------------------------------------------------- */
typedef struct { u32 t; u8 state, type, sub, len, data[EVLEN]; } Ev;
static struct {
    Ev out[NEV];                    /* ours: said for 40 frames each (state 1), then kept 30 more so its place is not reused at once (2) */
    struct { u8 type, sub, len, done, data[EVLEN]; } in[NEV][NS];
    struct { u32 rtt; int n, pending; u32 ask; int alive; } peer[NS];
    u16 silent[NS];
    u8 lost, their_lost[NS], phase[NS]; /* who we (they) no longer hear */
    u8 here, had, fin;              /* who has said it is here; the racers there were; who has finished, as we know */
    s16 count, late[NS];
    s32 drift;
    int turn, sends;
    u32 first_in, alone_at, ends;   /* the race's count when the first came in, when one was left racing, and when it ends */
    s32 ahead[NS];                  /* how far a racer's count is before ours, 1/256 frames, smoothed */
    u32 nudged;
} w;
static u32 f_active(void) { return rd8(S + 0x749); }
static u32 rec(int s) { return S + 0x104 + (u32)s * 0x88; }
static u32 g(u32 fn, u32 a, u32 b, u32 d, u32 e) { /* a function of the game */
    Cpu keep = *cpu;
    cpu->r[0] = a, cpu->r[1] = b, cpu->r[2] = d, cpu->r[3] = e;
    call_guest(cpu, fn);
    u32 r = cpu->r[0];
    *cpu = keep;
    return r;
}
static int grid_of(int racer) { return (int)g(0x0205D27C, (u32)racer, 0, 0, 0); }
static int finished(int racer) { return (int)g(0x0203C880, (u32)racer, 0, 0, 0); }
static void go(int state) { wr16(S + 0x10, (u16)state), wr16(S + 0x12, 1); }
static void flags(u32 on, u32 off) { wr16(S + 0x75C, (u16)((rd16(S + 0x75C) | on) & ~off)); }
static void put_place(int s, int v) { wr8(rec(s) + 0x86, (u8)((rd8(rec(s) + 0x86) & 1) | (v & 0x7F) << 1)); }
static int place(int s) { return rd8(rec(s) + 0x86) >> 1; }

/* a packet: 8, type, slot, phase, whom we no longer hear, then the type's own; to a slot, -1 all */
static void put(int to, int type, const u8 *d, int n) {
    u8 f[256] = {8, (u8)type, (u8)me, (u8)rd32(S + 0x758), w.lost};
    if (n) memcpy(f + 5, d, (size_t)n);
    net_air_send(to < 0 ? 0 : node_of[to], f, 5 + n);
}

/* what there is to say of the race: our events' types (16 bytes), then what they carry */
static int pack_events(u8 *t) {
    int used = 0;
    for (int i = 0; i < NEV; i++) {
        Ev *e = &w.out[i];
        t[i] = 15;
        if (e->state != 1 || e->type == 15 || used + e->len > ROOM) continue;
        t[i] = (u8)((e->type & 31) | e->sub << 5);
        memcpy(t + NEV + used, e->data, e->len), used += e->len;
    }
    wr16(S + 0x724, (u16)(ROOM - used));
    return used;
}
static void events(void) { /* 0x0205A908 */
    u32 now = rd32(S + 0x728);
    for (int i = 0; i < NEV; i++) {
        Ev *e = &w.out[i];
        if (e->type == 15) continue;
        if (e->state == 1 && e->t < now) e->state = 2;
        else if (e->state == 2 && e->t + 30 < now) memset(e, 0, sizeof *e), e->type = 15;
    }
    for (int s = 0; s < NS; s++) {
        if (s == me || !(f_active() & (1u << s)) || !(rd8(rec(s) + 0x86) & 1)) continue;
        int racer = racer_of(s);
        for (int i = 0; i < NEV; i++) {
            if (w.in[i][s].type == 15) w.in[i][s].done = 0;
            else if (!w.in[i][s].done) {
                u32 d = S + 0x544 + (u32)i * EVLEN;
                for (int k = 0; k < EVLEN; k++) wr8(d + (u32)k, w.in[i][s].data[k]);
                if (w.in[i][s].sub <= 1) g(0x0205A630, (u32)s, 0, 0, 0);
                g(0x020FE5B8, w.in[i][s].type, w.in[i][s].sub, w.in[i][s].len ? d : 0, (u32)racer);
                w.in[i][s].done = 1;
            }
        }
    }
}
/* each racer's item being chosen, told ahead (0x0205A350): per racer +0x68 what, +0x70 until when, +0x74 step, +0x76 times said */
static void choices(void) {
    u32 msg = rd32(S + 0x754) + 4;
    for (int s = 0; s < NS; s++) {
        if (!(f_active() & (1u << s))) continue;
        u32 c = rec(s) + 0x68, theirs = rec(s) + 0x20 + 2 * (u32)s, ours = msg + 0x20 + 2 * (u32)s;
        int step = rd16(c + 0xC), left = (int)(rd32(c + 8) - rd32(S + 0x728));
        if (step == 0) {
            if ((rd16(theirs) >> 12 & 3) != 2) continue;
            g(0x0205A71C, (u32)s, 0, 0, 0);
            g(0x0205A4B0, c, rd16(theirs) >> 7 & 31, 0, 0);
        } else if (step == 2) {
            if (rd16(c + 0xE) < 0x64 || left > 0x14) {
                wr16(ours, (u16)((left & 0x7F) | (rd32(c) & 31) << 7 | 2 << 12));
                if (rd16(c + 0xE) < 0x64) wr16(c + 0xE, (u16)(rd16(c + 0xE) + 1));
            } else {
                wr16(ours, 0);
                if (left <= 0) wr16(c + 0xC, 3);
            }
        } else if (step == 3) wr32(c + 4, rd32(c)), wr16(c + 0xC, 4);
        else if (step == 4 && (rd16(theirs) >> 12 & 3) != 2) wr16(c + 0xC, 0);
    }
}
/* our own word on our race (0x0205AFA8): 19 bits of how far (or the finishing time), the laps to go, bit 22 still racing */
static u32 own_status(void) {
    int r = my_racer, over = finished(r);
    u32 res = rd32(RESULTS) + (u32)r * 0x8C, how = g(0x0203C240, (u32)r, 0, 0, 0) & 0x7FFFF, laps = 0;
    int closed = rd32(S + 0x72C) != 0;
    if (over && rd32(res + 0x14) != 1 && !closed) how = 0x7FFFF;
    if (!how) how = (u32)grid_of(r) - 1;
    if (rd32(res + 0x14) != 1) laps = (6 - g(0x0203C8C0, (u32)r, 0, 0, 0)) << 19 & 0x380000;
    return how | laps | (u32)(!over && !closed) << 22;
}
static void say_state(void) {
    u32 msg = rd32(S + 0x754) + 4, now = rd32(S + 0x728);
    u8 d[4 + 4 + 24 + 2 + NEV + ROOM];
    wr32(msg, now & 0xFFFFFF);
    wr32(msg + 4, own_status() | (u32)w.fin << 23);
    int used = pack_events(d + 34);
    if (++w.sends & 1) return; /* 30 a second, one for everybody (the original spoke to one racer at a time) */
    for (u32 i = 0; i < 32; i++) d[i] = rd8(msg + i);
    d[32] = rd8(msg + 0x20 + 2 * (u32)me), d[33] = rd8(msg + 0x21 + 2 * (u32)me);
    put(-1, T_STATE, d, 34 + NEV + used);
}
static void places(void) { /* 0x0205BE0C */
    u32 key[NS], act = f_active(), res = rd32(RESULTS);
    int order[NS];
    u32 fin = 0xFF;
    for (int s = 0; s < NS; s++) {
        key[s] = ~0u, order[s] = s;
        if (!(act & (1u << s))) continue;
        int racer = racer_of(s);
        u32 v = s == me ? own_status() : rd32(rec(s) + 4);
        fin &= s == me ? w.fin : v >> 23 & 0xFF;
        if (!v && !g(0x02061FEC, 0, 0, 0, 0) && racer >= 0) v = ((u32)grid_of(racer) - 1) | 0x700000;
        if (!v) continue;
        if (!(v & 0x400000)) w.fin |= (u8)(1u << s);
        wr32(rec(s) + 0x80, v), key[s] = v & 0x3FFFFF;
    }
    for (int s = 0; s < NS; s++) /* everyone knows that this one is in: its result is final */
        if (act & fin & (1u << s) && racer_of(s) >= 0 && !finished(racer_of(s)))
            g(0x0203E4C4, (u32)racer_of(s), (rd32(rec(s) + 0x80) & 0x7FFFF) != 0x7FFFF, 0, 0);
    for (int i = 1; i < NS; i++) {
        int s = order[i], k = i;
        for (; k && key[order[k - 1]] > key[s]; k--) order[k] = order[k - 1];
        order[k] = s;
    }
    for (int i = 0; i < NS; i++) {
        int s = order[i], p = 0;
        if (!(w.had & (1u << s))) continue;
        if (!(rd32(rec(s) + 0x80) & 0x400000)) { /* in: by time, before whoever still races */
            p = i + 1;
            for (int k = i; k >= 0; k--) p -= (rd32(rec(order[k]) + 0x80) & 0x400000) != 0;
        } else { /* racing: the place on the road here, after those who are in and were behind */
            int own = rd16(res + 0x50 + (u32)racer_of(s) * 0x8C) & 15;
            p = own;
            for (int o = 0; o < NS; o++)
                if (w.had & (1u << o) && !(rd32(rec(o) + 0x80) & 0x400000)) {
                    u32 e = res + (u32)racer_of(o) * 0x8C;
                    if (rd32(e + 0x14) != 4 && (rd16(e + 0x50) & 15) > own) p++;
                }
        }
        put_place(s, p);
    }
}
/* When the race ends: all are in; or 60 s after the first came in; or 15 s after only one is left on the road, if
 * that is sooner (the player's rule, 25.12.2026). The original closed the last one the moment the one before was in,
 * and waited for two or more until the race was 5 minutes old (0x0203FF28, still there behind this). Each console
 * closes its own racer the way the original did at 5 minutes: the place is by the road. */
enum { END_FIRST = 3600, END_LAST = 900 };
static void end_of_race(void) {
    u32 now = rd32(S + 0x728), act = f_active();
    int racing = 0, in = 0, mine = !finished(my_racer) && !rd32(S + 0x72C);
    for (int s = 0; s < NS; s++) {
        if (!(w.had & (1u << s))) continue;
        u32 v = rd32(rec(s) + 0x80);
        int out = s == me ? !mine : v && !(v & 0x400000);
        in += out, racing += !out && act & (1u << s) ? 1 : 0;
    }
    if (in && !w.first_in) w.first_in = now;
    if (!in || !racing) { w.ends = 0; return; }
    if (racing > 1) w.alone_at = 0;
    else if (!w.alone_at) w.alone_at = now;
    w.ends = w.first_in + END_FIRST;
    if (w.alone_at && w.alone_at + END_LAST < w.ends) w.ends = w.alone_at + END_LAST;
    if (now < w.ends || !mine) return;
    plat_log("wfc: time is up at %u (the first in at %u, alone from %u)\n", now, w.first_in, w.alone_at);
    g(0x0203E9A0, rd32(RESULTS) + 0x14 + (u32)my_racer * 0x8C, 0, 0, 0);
    if (g(0x0203EF58, 0, 0, 0, 0)) g(0x0203ECF0, 0, 0, 0, 0);
    wr32(S + 0x72C, 1);
}
int wfc_ends_in(void) { /* seconds to the end of the race, -1 when it is not counted */
    if (!wfc_race || !S || !w.ends || rd16(S + 0x0E) < 4) return -1;
    s32 left = (s32)(w.ends - rd32(S + 0x728));
    return left > 0 ? (int)(left + 59) / 60 : 0;
}
/* the racer's place as all consoles have it (what the points go by), 1..; 0: not such a race. The results' own
 * record of it (+0x50) is only this console's view */
int wfc_place(int racer) {
    if (!wfc_race || !S || rd32(SES) != S || rd16(S + 0x0E) < 4 || racer < 0 || racer >= n_racers) return 0;
    int s = slot_of(racer), at = 1, key = place(s) * 2 + !(f_active() >> s & 1);
    for (int r = 0; r < n_racers; r++) {
        int o = slot_of(r), k = place(o) * 2 + !(f_active() >> o & 1);
        at += k < key || (k == key && r < racer);
    }
    return at;
}
static void lost_ones(void) { /* 0x0205B0F4: 5 s without a word (10 before the clocks are compared), once all agree */
    u32 act = f_active(), gone;
    for (int s = 0; s < NS; s++)
        if (act & (1u << s) && s != me && !(w.lost & (1u << s)) && ++w.silent[s] > (w.peer[s].n ? 300 : 600)) w.lost |= (u8)(1u << s);
    gone = w.lost;
    for (int s = 0; s < NS; s++)
        if (act & (1u << s) && s != me && !(w.lost & (1u << s))) gone &= w.their_lost[s] | 1u << s;
    for (int s = 0; s < NS; s++)
        if (gone & act & (1u << s) && racer_of(s) >= 0) {
            g(0x0203C2E4, (u32)racer_of(s), 0, 0, 0);
            wr8(S + 0x749, (u8)(f_active() & ~(1u << s)));
            plat_log("wfc: racer %d is gone, %d still race\n", racer_of(s), __builtin_popcount(f_active()));
        }
}
static int next_slot(void) {
    for (int k = 0; k < NS; k++) {
        w.turn = (w.turn + 1) % NS;
        if (w.turn != me && f_active() & (1u << w.turn)) return w.turn;
    }
    return -1;
}
static void answer_pings(void) {
    for (int s = 0; s < NS; s++)
        if (w.peer[s].pending) {
            u8 d[5] = {1, (u8)w.peer[s].ask, (u8)(w.peer[s].ask >> 8), (u8)(w.peer[s].ask >> 16), (u8)(w.peer[s].ask >> 24)};
            w.peer[s].pending = 0, put(s, T_PING, d, 5);
        }
}
/* the race of it: states 0 wait, 1 the clocks compared (12 answers from each), 2 everybody has, 3 counting down (each
 * told what it should read by now, corrected by halves), 4 the race until we are in, 5 until all are */
static void step(void) {
    if (rd16(S + 0x75C) & 0x80) lost_ones();
    int enter = rd16(S + 0x12);
    if (enter) wr32(S + 4, 0), wr16(S + 0x12, 0), wr16(S + 0x0E, rd16(S + 0x10)), wr16(S + 0x10, 0);
    int st = rd16(S + 0x0E);
    u32 act = f_active();
    if (st == 1) {
        if (enter) memset(w.peer, 0, sizeof w.peer), w.drift = 0, w.count = 0x7F, wr32(S + 0x758, 1), flags(0x80, 0x12);
        u32 ok = 1u << me;
        for (int s = 0; s < NS; s++) ok |= (u32)(w.peer[s].n >= 12) << s;
        if ((act & ok) == act) go(2);
        answer_pings();
        int s = next_slot();
        if (s >= 0 && w.peer[s].n < 12) {
            u8 d[25] = {0, (u8)g_frame, (u8)(g_frame >> 8), (u8)(g_frame >> 16), (u8)(g_frame >> 24)};
            net_own_name(d + 5);
            put(s, T_PING, d, 25);
        } else if (s >= 0 && w.peer[s].alive++ % 5 == 0) put(s, T_ALIVE, 0, 0);
    } else if (st == 2) {
        if (enter) {
            w.here = (u8)(1u << me);
            for (int s = 0; s < NS; s++) w.late[s] = w.peer[s].n ? (s16)((w.peer[s].rtt + (u32)w.peer[s].n) / (2 * (u32)w.peer[s].n)) : 0;
        }
        answer_pings();
        if ((act & w.here) == act) go(3);
        else {
            int s = next_slot();
            if (s >= 0) put(s, T_HERE, 0, 0);
        }
    } else if (st == 3) {
        if (enter) w.count = 240;
        if (--w.count <= 0) w.count = -1, go(4);
        else {
            int s = next_slot(), v = s >= 0 ? w.count - w.late[s] : 0;
            u8 d[2] = {(u8)v, (u8)(v >> 8)};
            if (s >= 0) put(s, T_COUNT, d, 2);
        }
    } else if (st == 4 || st == 5) {
        if (enter && st == 4) {
            flags(2, 0x220);
            wr32(S + 0x728, 0), wr32(S + 0x72C, 0), wr32(S + 0x758, 2);
            w.fin = 0, w.sends = 0, w.first_in = w.alone_at = w.ends = 0;
            for (u32 i = 0; i < 0x6C; i++) wr8(rd32(S + 0x754) + i, 0);
            for (int s = 0; s < NS; s++)
                if (w.had & ~act & (1u << s) && racer_of(s) >= 0) wr32(rec(s) + 0x80, ((u32)grid_of(racer_of(s)) - 1) | 0x700000);
        }
        if (enter && st == 5) flags(0, 0x100);
        events(), choices(), say_state(), places(), end_of_race();
        u32 ph = rd32(S + 0x758);
        if (st == 4 && ph == 2) {
            u32 goal = g(0x020B2E35, 0, 0, 0, 0); /* the goal screen's own state */
            if (goal == 2 || goal == 7) wr32(S + 0x758, 4), go(5);
            else if (goal == 9) wr32(S + 0x758, 3), go(5);
        } else if (st == 5) {
            u32 racing = 0;
            for (int s = 0; s < NS; s++) racing |= (u32)(act >> s & 1 && s != me && w.phase[s] != 4 && w.phase[s] != 5) << s;
            if (ph == 5) flags(0x100, 0);
            else if (!racing) wr32(S + 0x758, 5);
        }
    }
    wr32(S + 4, rd32(S + 4) + 1);
}
static void take(u32 src, const u8 *f, int n) { /* 0x0205B504 */
    int s = f[2], type = f[1], st = rd16(S + 0x0E);
    const u8 *d = f + 5;
    n -= 5;
    if (n < 0 || s >= NS || s == me || node_of[s] != src || !(f_active() & (1u << s))) return;
    w.silent[s] = 0, w.phase[s] = f[3], w.their_lost[s] = f[4];
    if (type == T_PING && n >= 5) {
        if (n == 25) memcpy(name_of[s], d + 5, 20);
        u32 t = d[1] | (u32)d[2] << 8 | (u32)d[3] << 16 | (u32)d[4] << 24;
        if (!d[0]) w.peer[s].pending = 1, w.peer[s].ask = t;
        else if (w.peer[s].n < 12 && g_frame - t < 60) w.peer[s].rtt += g_frame - t, w.peer[s].n++;
    } else if (type == T_HERE || (type == T_COUNT && st == 2)) w.here |= (u8)(1u << s);
    else if (type == T_COUNT && n == 2 && w.count >= 0 && st == 3) {
        int by = (s16)(d[0] | d[1] << 8) - w.count;
        by = by > 0 ? (by + 1) >> 1 : by < 0 ? (by - 1) >> 1 : 0;
        w.drift = by * 2048 + (w.drift >> 1);
        w.count = (s16)(w.count + ((w.drift + 0x800) >> 12));
    } else if (type == T_STATE && n >= 34 + NEV && (st == 4 || st == 5)) {
        u32 r = rec(s), was = rd32(r) & 0xFFFFFF, now = d[0] | (u32)d[1] << 8 | (u32)d[2] << 16;
        if (was && was >= now) return;
        w.ahead[s] += (((s32)now + w.late[s] - (s32)rd32(S + 0x728)) * 256 - w.ahead[s]) / 8;
        for (u32 i = 0; i < 32; i++) wr8(r + i, d[i]);
        wr8(r + 0x20 + 2 * (u32)s, d[32]), wr8(r + 0x21 + 2 * (u32)s, d[33]);
        wr8(r + 0x86, rd8(r + 0x86) | 1);
        const u8 *p = d + 34 + NEV, *end = d + n;
        for (int i = 0; i < NEV; i++) {
            u8 t = d[34 + i];
            w.in[i][s].type = t & 31, w.in[i][s].sub = t >> 5, w.in[i][s].len = 0;
            if ((t & 31) == 15) continue;
            int len = (int)(g(0x020FA0E8, t & 31, t >> 5, 0, 0) & 0xFF);
            if (len > EVLEN || p + len > end) { w.in[i][s].type = 15; break; }
            memcpy(w.in[i][s].data, p, (size_t)len), p += len, w.in[i][s].len = (u8)len;
        }
    }
}

/* --- in the game's place (tools/recomp/hle.json) --------------------------------------------------- */
void HLE_WfcEvent(Cpu *c) { /* 0x0205A858 (type, sub, data, length): something to tell the others */
    for (int i = 0; i < NEV; i++) {
        Ev *e = &w.out[i];
        if (e->state) continue;
        memset(e, 0, sizeof *e);
        e->state = 1, e->type = (u8)c->r[0], e->sub = (u8)c->r[1], e->len = (u8)(c->r[3] > EVLEN ? EVLEN : c->r[3]);
        e->t = rd32(rd32(SES) + 0x728) + 40;
        for (u32 k = 0; k < e->len; k++) e->data[k] = rd8(c->r[2] + k);
        return;
    }
}
void HLE_WfcEventRoom(Cpu *c) { /* 0x0205AD44 */
    u32 r = 0;
    for (int i = 0; i < NEV; i++) r |= !w.out[i].state;
    c->r[0] = r;
}
void HLE_WfcPlaceAtEnd(Cpu *c) { /* 0x0205AE8C (racer): its place without those who left and were before it */
    S = rd32(SES);
    int racer = (int)(c->r[0] & 0xFF);
    if (!S || racer >= n_racers) return;
    int s = slot_of(racer), mine = place(s), p = mine;
    for (int r = 0; r < n_racers; r++) {
        int o = slot_of(r);
        if (r != racer && place(o) < p && w.had & ~f_active() & (1u << o)) p--;
    }
    put_place(s, p);
}
void HLE_WfcRacers(Cpu *c) { /* 0x02046968 (places to look at): how many race; an internet race looks at four */
    void F_02046968(Cpu *c);
    if (wfc_race && rd32(rd32(SETUP) + 8) == 5 && n_racers > 4) c->r[0] = NS;
    F_02046968(c);
}
void F_0203EF58(Cpu *c);
void HLE_WfcRaceOver(Cpu *c) { /* 0x0203EF58: is the race over; the original also ended it with one racer still out */
    u32 cfg = rd32(SETUP), res = rd32(RESULTS), n = rd8(cfg + 0x3D0), left = rd16(res + 0x10);
    u32 v = rd32(res + 0x14 + (u32)my_racer * 0x8C);
    if (wfc_race && rd32(cfg + 8) == 5 && !(v >= 1 && v <= 3)) c->r[0] = n > left + 1 && rd16(res + 0x0E) + left >= n;
    else F_0203EF58(c);
}
void HLE_WfcRating(Cpu *c) { (void)c; } /* 0x0205B32C: the service's points (the node keeps its own) */
void HLE_WfcStep(Cpu *c) { (void)c; }   /* 0x0205B0B4: called by the overlay; ours is wfc_frame */
void HLE_WfcMapAlloc(Cpu *c) {          /* 0x0205D0BC: 10 bytes for four */
    cpu = c;
    wr32(MAP, g(0x02036BEC, c->r[0], 16, 0, 0));
    c->r[0] = 10;
}
void HLE_WfcMapClear(Cpu *c) { /* 0x0205D07C */
    u32 a = rd32(MAP);
    for (u32 i = 0; i < 14; i++) wr8(a + i, i == 5 ? 0 : 0xFF);
    c->r[0] = a;
}
void HLE_WfcRaceLoad(Cpu *c) { /* 0x0205CD24 (heap) */
    u32 heap = c->r[0];
    if (rd32(rd32(SETUP) + 8) != 5) return;
    cpu = c;
    S = g(0x02036BEC, heap, 0x760, 0, 0);
    for (u32 i = 0; i < 0x760; i += 4) wr32(S + i, 0);
    wr32(SES, S);
    wr32(S + 0x754, g(0x02036B74, heap, 0x6C, 0x20, 0));
    for (u32 i = 0; i < 0x6C; i++) wr8(rd32(S + 0x754) + i, 0);
    memset(&w, 0, sizeof w);
    for (int i = 0; i < NEV; i++) {
        w.out[i].type = 15;
        for (int s = 0; s < NS; s++) w.in[i][s].type = 15;
    }
    write_map();
    w.had = (u8)all_slots();
    wr8(S + 0x749, w.had), wr8(S + 0xFC, w.had);
    wr16(S + 0x724, ROOM);
    for (int s = 0; s < NS; s++) {
        u32 q = rec(s) + 0x68;
        wr32(q, 19), wr32(q + 4, 19), wr32(q + 0x10, 19);
        if (racer_of(s) >= 0) put_place(s, grid_of(racer_of(s)));
    }
    flags(0x41, 0);
    go(0);
}

/* --- between the group's menus and the race ---------------------------------------------------------- */
int wfc_enabled(void) { /* on; MKDS_WFC=0: the lockstep race (tests) */
    if (wfc_on < 0) {
        const char *e = getenv("MKDS_WFC");
        wfc_on = !(e && *e == '0');
    }
    return wfc_on;
}
void wfc_members(int my, int n, const u32 *nodes) {
    if (wfc_race) return;
    my_racer = my, n_racers = n > NS ? NS : n;
    me = slot_of(my);
    for (int r = 0; r < n_racers; r++) node_of[slot_of(r)] = nodes[r];
}
const char *wfc_name(int racer) {
    if (!wfc_race || racer < 0 || racer >= n_racers || racer == my_racer) return 0;
    static char out[11];
    const u8 *u = name_of[slot_of(racer)]; /* UTF-16 */
    int k = 0;
    for (; k < 10 && (u[2 * k] | u[2 * k + 1]); k++) out[k] = !u[2 * k + 1] && u[2 * k] >= 32 && u[2 * k] < 127 ? (char)u[2 * k] : '?';
    out[k] = 0;
    return k ? out : 0;
}
static struct { u32 from; int n; u8 d[256]; } q[128];
static int qh, qt;
/* Who knows this scheme (versions to 0.2 do not): said twice a second in the menus. With anyone in the group who has
 * not said it the race is the lockstep one, for all. */
enum { AIR_KNOWS = 9, KNOWS_VERSION = 1 };
static struct { u32 node, at; } knows[16];
void wfc_heard(u32 src, const u8 *p, int n) {
    int k = 0;
    if (n < 2 || p[1] != KNOWS_VERSION) return;
    for (int i = 0; i < 16; i++) {
        if (knows[i].node == src) { k = i; break; }
        if (knows[i].at < knows[k].at) k = i;
    }
    knows[k].node = src, knows[k].at = g_frame;
}
static int all_know(void) {
    for (int s = 0; s < NS; s++) {
        int k = s == me || racer_of(s) < 0;
        for (int i = 0; !k && i < 16; i++) k = knows[i].at && knows[i].node == node_of[s];
        if (!k) return 0;
    }
    return 1;
}
void wfc_rx(u32 src, const u8 *p, int n) { /* a frame from the air: 8, ... (net_poll may run anywhere: kept for wfc_frame) */
    if (!wfc_race || n < 5 || n > 256 || ((qh + 1) & 127) == qt) return;
    q[qh].from = src, q[qh].n = n, memcpy(q[qh].d, p, (size_t)n), qh = (qh + 1) & 127;
}
static u64 f_slot(Cpu *c, u32 sp, u32 a, u32 b, u32 d, u32 e) { return (u64)(u32)me; }
static void test_log(void);
/* once a frame in the game's own thread (its per-frame hook 0x0204A4D8) */
static u64 wfc_frame(Cpu *c, u32 sp, u32 a, u32 b, u32 d, u32 e) {
    S = rd32(SES);
    if ((S >> 22) != 8) return 0;
    cpu = c;
    net_poll();
    while (qt != qh) take(q[qt].from, q[qt].d, q[qt].n), qt = (qt + 1) & 127;
    if (rd16(S + 0x0E) == 0 && !rd16(S + 0x12)) go(1); /* (the service said when) */
    if (rd16(S + 0x0E) == 4 || rd16(S + 0x0E) == 5) {
        /* the counts drift apart: a PSP shows 59.94 frames a second, others a little less or more (a DS had one rate, so
         * the original never looked again after the start): 5 units off grew to 40 in a minute and a half. Each goes to
         * meet the others' mean, a frame at a time, the oftener the further off */
        s32 sum = 0, by = 1;
        int k = 0;
        for (int s = 0; s < NS; s++)
            if (s != me && f_active() & (1u << s)) sum += w.ahead[s], k++;
        s32 off = k ? sum / k : 0, far = (off < 0 ? -off : off) / 256;
        /* a slow console (a PSP with eight karts to draw) falls behind faster than one frame in 30; but all of them do
         * this on news a third of a second old: more than about two frames a second for each frame off, all taken
         * together, and they overshoot. In a pair each takes half of that, among eight nearly the whole */
        u32 wait = far ? 27u * (u32)(k + 1) / (u32)(k * far) : 30;
        wait = wait > 30 ? 30 : wait < 2 ? 2 : wait;
        if (far >= 1 && rd32(S + 0x728) >= w.nudged + wait) {
            by = off > 0 ? 2 : 0, w.nudged = rd32(S + 0x728) + (u32)by;
            for (int s = 0; s < NS; s++) w.ahead[s] += by ? -256 : 256;
        }
        wr32(S + 0x728, rd32(S + 0x728) + (u32)by);
    }
    step();
    test_log();
    return 0;
}
/* the rest of the online overlay the main program knows: the offline overlay's code is in memory at these addresses */
static const u32 gone[] = {0x0218A2F0, 0x0219BB34, 0x0219BBC8, 0x0219BC44, 0x0219BD5C, 0x0219BDB8, 0x0219BE74, 0x0219BEDC, 0x0219C0C0, 0x0219C1B0,
    0x0219C37C, 0x0219C398, 0x0219D900, 0x0219D97C, 0x0219DA74, 0x0219E098, 0x021A23A0, 0x021A23A8, 0x021A23D4, 0x021A291C, 0x021A2968, 0x021A2A54,
    0x021A2A9C, 0x021A2B68, 0x021A2C30, 0x021A2C78, 0x021A2C98, 0x021A3208, 0x021A321C, 0x021A3230, 0x021A326C, 0x021A3710, 0x021A3724, 0x021A3748,
    0x021A37A8, 0x021A37DC, 0x021A3850, 0x021A38A4, 0x021A38DC, 0x021A3948, 0x021A3990};
static u64 f_gone(Cpu *c, u32 sp, u32 a, u32 b, u32 d, u32 e) { return 0; }
uintptr_t wfc_override(u32 a) { /* dispatch.c asks here first */
    if (!wfc_race) return 0;
    if (a == 0x0219BB1Cu) return (uintptr_t)f_slot | 1;
    if (a == 0x0204A4D8u) return (uintptr_t)wfc_frame | 1;
    if (a >= 0x02180000u && a < 0x021E0000u)
        for (u32 i = 0; i < sizeof gone / sizeof gone[0]; i++)
            if (gone[i] == a) return (uintptr_t)f_gone | 1;
    return 0;
}
/* while its scene is up the group's lockstep stands still on every console, at the same step (the menus' scenes
 * change by it), and goes on from there after: the race waits for nobody */
int wfc_frozen(void) { return wfc_race && (s16)rd16(0x021653BAu) == 2; }
void wfc_tick(int in_group) { /* each VBlank */
    extern u32 g_ovl_gen;
    u32 cfg = rd32(SETUP), res = rd32(RESULTS);
    int now = (s16)rd16(0x021653BAu), next = (s16)rd16(0x021653BCu);
    if (!wfc_enabled() || (cfg >> 22) != 8) return;
    if (in_group && (now == 1 || now == 6) && g_frame % 30 == 0) {
        u8 f[2] = {AIR_KNOWS, KNOWS_VERSION};
        net_air_send(0, f, 2);
    }
    if (!wfc_race && in_group && next == 2 && now == 1 && rd32(cfg + 0x1F0) == 3 && n_racers >= 2 && !all_know()) {
        static u32 told;
        if (g_frame - told > 600) plat_log("wfc: f%u someone here has an older version: the lockstep race\n", g_frame);
        told = g_frame;
    } else if (!wfc_race && in_group && next == 2 && now == 1 && rd32(cfg + 0x1F0) == 3 && n_racers >= 2) {
        wr32(cfg + 0x1F0, 5); /* the race to come (0x02044940 takes +0x1E8.. over to +0) */
        for (u32 i = 0; i < (u32)n_racers; i++) /* who drives racer i: 3 comes over the network (0x020649EC picks its kart's code by it) */
            if ((int)i != my_racer) wr32(cfg + 0x258 + i * 0x30, 3);
        wfc_race = 1, g_ovl_gen++, qh = qt = 0;
        memset(name_of, 0, sizeof name_of);
        plat_log("wfc: f%u an internet race, racer %d of %d, slot %d of %d\n", g_frame, my_racer, n_racers, me, n_racers);
    } else if (wfc_race && now == 2) {
        if (rd32(cfg + 0x1F0) == 5) { /* taken over: the setup of the race after this one is the group's own again */
            wr32(cfg + 0x1F0, 3);
            for (u32 i = 0; i < (u32)n_racers; i++) wr32(cfg + 0x258 + i * 0x30, 0);
        }
        if ((res >> 22) == 8 && rd32(res + 0x4CC) == 1 && rd32(cfg + 8) == 5 && rd32(rd32(SES) + 0x758) == 5) {
            wr32(cfg + 8, 3); /* everyone is in: the results and the way out are the group's */
            plat_log("wfc: f%u the results\n", g_frame);
        }
        if (next == 12) wr16(0x021653BCu, 1); /* the service's own menus are in the online overlay: the group's */
    } else if (wfc_race && now != 2 && next != 2) {
        if (rd32(cfg + 8) == 5) wr32(cfg + 8, 3);
        wfc_race = 0, g_ovl_gen++;
        plat_log("wfc: f%u over\n", g_frame);
    }
}

/* --- for comparing the copies (tests) ------------------------------------------------------------------ */
static void test_log(void) {
    static u32 was[NS], race_n;
    static int spin = -1;
    u32 k = rd32(0x0217ACF8u), n = rd32(S + 0x728);
    if (spin < 0) spin = getenv("MKDS_WFC_LOG") != 0;
#ifdef __PSP__
    int plat_game_file(const char *name);
    static int asked;
    if (!asked) asked = 1, spin = plat_game_file("mkds_wmlog");
#endif
    if (!spin || rd16(S + 0x0E) < 4 || (k >> 22) != 8) return;
    static u32 last;
    if (n < last || !race_n) race_n++, memset(was, 0, sizeof was);
    int step20 = n / 20 != last / 20;
    last = n;
    static int shown = -2;
    static u32 over;
    int e = wfc_ends_in(), k5 = e < 0 ? -1 : e / 15;
    if (k5 != shown) plat_log("END %u %u: in %d\n", race_n, n, e), shown = k5;
    if (rd32(rd32(RESULTS) + 0x4CC) == 1 && over != race_n) {
        over = race_n;
        plat_log("END %u %u: race over; racer:place/state", race_n, n);
        for (int i = 0; i < n_racers; i++) plat_log(" %d:%d/%u", i, wfc_place(i), rd32(rd32(RESULTS) + 0x14 + (u32)i * 0x8C));
        plat_log("\n");
    }
    if (step20) {
        if (n % 1200 < 3) plat_log("wfc: racer %d of %d\n", my_racer, n_racers); /* (a console's log keeps only its end) */
        static u32 t0;
        u32 t = (u32)plat_time_us();
        plat_log("OFF %u %u:", race_n, n); /* how far each is ahead of us, in frames; how long the last 20 counts took */
        for (int i = 0; i < n_racers; i++) plat_log(" %d", i == my_racer ? 0 : w.ahead[slot_of(i)] / 256);
        plat_log(" ms %u\n", (t - t0) / 1000);
        t0 = t;
        plat_log("AT %u %u", race_n, n);
        for (int i = 0; i < n_racers; i++) plat_log(" %d %d", (s32)rd32(k + (u32)i * 0x5A8 + 0x80) >> 8, (s32)rd32(k + (u32)i * 0x5A8 + 0x88) >> 8);
        plat_log(" P");
        for (int i = 0; i < n_racers; i++) plat_log(" %d", place(slot_of(i)));
        plat_log("\n");
    }
    for (int i = 0; i < n_racers; i++) {
        u32 x = rd32(k + (u32)i * 0x5A8 + 0x44);
        if ((x ^ was[i]) & x & 0x4000) plat_log("SPIN %u %u %d\n", race_n, n, i);
        was[i] = x;
    }
}
