/* The DS radio (WM) answered natively. The game's WM library (NitroSDK, 0x021425CC-0x02145700)
 * sends a command block per call through PXI tag 10; the ARM7 firmware writes the result (a
 * WMCallback-style block) into the same block and sends it back. Events that come later (a child
 * joined, port data arrived) go in blocks of the ARM7's own work buffer, which the ARM9 marks done
 * (bit 15 of the first halfword) once its callback has run. Instead of a radio, frames go through
 * the air of net.c: a lobby node's room or the local link. Layouts: docs/net/WM.md. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"
#include "net.h"

void arm7_reply_tag(int tag, u32 data, int err);
enum { TAG_WM = 10 };

static int wm_log;
static void ds_frame(u32 src, const u8 *f, int n);
static void ds_tick(void);
/* quick race automation (bottom of the file) */
static struct {
    int done, step, cancel, count;
    u32 t, since, last_n, yield;
    char banner[32];
} qa;
/* The quick race's start (the player, 24.12.2026: "what if they want to wait longer?"): 30 s from the last one
 * in; × says ready, and once all are the race starts in 3 s; △ asks for 30 s more, twice a player at most. The
 * host keeps the time, each player's word goes to all twice a second as a frame older versions pass over (with an
 * older host its own 10 s hold: no votes there, WmLobby.votes). */
enum { AIR_LOBBY = 7, LOBBY_START = 1800, LOBBY_MORE = 1800, LOBBY_MOST = 5400, LOBBY_SOON = 180, LOBBY_WAITS = 2 };
static struct {
    int ready, waits;                                   /* this player's */
    u32 deadline, waits_seen;                           /* the host's */
    struct { u32 id, seen; int ready, waits; } who[8];  /* the others' last word */
} vote;
static u32 lobby_left(void) { return (s32)(vote.deadline - g_frame) > 0 ? vote.deadline - g_frame : 0; }
int wm_member_ready(u32 id) {
    if (id == net_console_id()) return vote.ready;
    for (int i = 0; i < 8; i++)
        if (vote.who[i].id == id && vote.who[i].seen && g_frame - vote.who[i].seen < 180) return vote.who[i].ready;
    return 0;
}
#define WLOG(...) do { if (wm_log) plat_log(__VA_ARGS__); } while (0)

static void lobby_vote_tick(void);
/* --- WM constants ------------------------------------------------------------------------------ */

enum { ST_READY = 0, ST_STOP, ST_IDLE, ST_CLASS1, ST_TESTMODE, ST_SCAN, ST_CONNECT, ST_PARENT, ST_CHILD,
       ST_MP_PARENT, ST_MP_CHILD };
enum { SC_PARENT_START = 0, SC_BEACON_SENT = 2, SC_SCAN_START = 3, SC_PARENT_NOT_FOUND = 4, SC_PARENT_FOUND = 5,
       SC_CONNECT_START = 6, SC_CONNECTED = 7, SC_BEACON_LOST = 8, SC_DISCONNECTED = 9, SC_MP_START = 10,
       SC_MPEND_IND = 11, SC_MP_IND = 12, SC_PORT_SEND = 20, SC_PORT_RECV = 21, SC_DISCONNECTED_FROM_MYSELF = 26 };
enum { E_SUCCESS = 0, E_FAILED = 1, E_OPERATING = 2, E_ILLEGAL_STATE = 3, E_NO_CHILD = 7, E_SEND_FAILED = 15 };
enum { API_PORT_SEND = 0x81, API_PORT_RECV = 0x82 };

/* WMStatus fields the ARM9 library reads (offsets found in its code) */
enum { S_STATE = 0x00, S_MP_FLAG = 0x0C, S_MP_RECVSIZE = 0x46, S_SENDBUF = 0x50, S_LINK = 0xB8, S_CHILD_OK = 0xC2,
       S_MAXENTRY = 0xF4, S_CHILD_BITMAP = 0x17E, S_MP_READY = 0x86, S_AID = 0x184, S_MP_SENDMAX = 0x18E, S_MP_RECVMAX = 0x190 };

/* --- air frames (also in docs/net/PROTOCOL.md) ----------------------------------------------- */

enum { AIR_BEACON = 1, AIR_JOIN, AIR_ACCEPT, AIR_LEAVE, AIR_MP };
enum { ATTR_ENTRY = 1, ATTR_MB = 2, ATTR_KS = 4, ATTR_CS = 8 };

/* --- state --------------------------------------------------------------------------------------- */

static u32 sys_a7buf, sys_status, sys_fifo, sys_param;
static u8 my_mac[6];

/* parent parameters (WMParentParam, set by SetParentParameter, game info by SetGameInfo) */
static struct {
    u32 ggid;
    u16 tgid, entry, max_entry, mb, ks, cs, beacon_period, channel, parent_max, child_max;
    u8 attr;
    u8 info[112];
    int info_len;
} pp;

/* an MP frame holds one frame's port packets (the game's are at most 444 bytes, usually far less) */
#define MP_FRAME_MAX 640
#define INWIN 16  /* frames kept that came before one still missing (each lost frame made the sender repeat all after it) */
#define OUTWIN 64 /* frames in flight per link: a round trip of ~1 s at one frame per frame */
#define NLINK 8   /* the game's groups hold eight */
typedef struct {
    u16 seq, len;
    u32 sent, first;
    int resent;
    u8 data[MP_FRAME_MAX];
} OutFrame;
typedef struct { u16 seq, len; u8 data[MP_FRAME_MAX]; } InFrame; /* seq 0: empty */

typedef struct {
    int used;
    u32 node;  /* carrier id */
    u8 mac[6];
    u8 ssid[24];
    u32 seen;  /* frame last heard */
    /* reliable ordered MP stream: our frames until acknowledged, theirs in order */
    u16 tx_seq, rx_seq;
    int ack_due;
    OutFrame *out; /* OUTWIN of them (41 KB), taken when the link comes up, kept */
    InFrame *in;   /* INWIN of them (10 KB), by seq % INWIN */
    int nout;
    int srtt, rto; /* round trip and resend timeout, in frames */
} Link;

/* parent: links[aid] for aid 1-7; child: links[0] is the parent */
static Link links[NLINK];
static int leaving_all; /* the parent itself is leaving: every link ends for real */
static int role; /* 0 none, 1 parent, 2 child */
static int my_aid;

/* beacons heard while scanning */
typedef struct {
    u32 node, seen;
    u8 mac[6];
    u8 frame[NET_AIR_MAX];
    int len;
} Heard;
static Heard heard[8];
static int scan_next;

/* port packets waiting for the next MP frame */
typedef struct {
    u32 blk;  /* the command block, answered with PORT_SEND once sent */
    u16 port, dest, len;
    u8 data[512];
} Pending;
static Pending pend[32];
static int npend;

/* deferred command answers (a scan takes time on a DS too) */
static u32 scan_blk, scan_due;
static u32 last_scan; /* the group list keeps scanning while it is on screen */
static u32 connect_blk, connect_due;
static u32 mp_recvbuf, mp_recvsize;
static int mp_on;
static u16 port_seq[16];
/* The game's player-profile exchange (port 14, 02059954): a child sends its profile until the parent
 * answers "got it" (byte 1 = FF), then the parent sends the wanted set (FE) and everyone's profiles.
 * Over a slow link the child sent several copies before the first answer came, the parent answers
 * each copy, and a late answer arriving after FE clears the profiles the child has received: it then
 * never reports a full set and the race never starts. On the DS all answers come long before FE. */
static int prof_want_seen;
/* The answer only sets a flag; the game clears its set of profiles when it next runs. To the last child it goes out
 * together with FE, the first profile a frame later: arriving in one lump, that profile was taken and then cleared,
 * nobody sent it again and the group ended a minute later (25.12.2026, four at 200 ms). So what follows the answer
 * waits a few frames, as it did on the DS's radio. */
enum { PROF_GAP = 4 };
static u32 prof_hold;
static int prof_test = -1; /* tests: 1 the lump is made, 2 made and the wait left out */
static u16 get16(const u8 *p);
static int prof_answer(const u8 *p, int n) { /* a frame with "got it" in it */
    while (n >= 3) {
        int len = get16(p + 1);
        if (len > n - 3) return 0;
        if (p[0] == 14 && len == 4 && p[4] == 0xFF) return 1;
        p += 3 + len, n -= 3 + len;
    }
    return 0;
}

/* events for the ARM9, in blocks of the ARM7 work buffer */
#define SLOT_SIZE 0x60
#define NSLOT (0x300 / SLOT_SIZE)
typedef struct {
    u8 b[SLOT_SIZE];
    u8 data[512];
    int dlen;
} Event;
static Event evq[64];
static int evq_head, evq_n;
static u32 rb_cursor;

/* the radio is in use: from WM_Initialize until WM_End (the game's group screens and its races) */
int wm_session_active(void) { return sys_status && rd16(sys_status) != ST_READY; }

static void set16(u32 off, u16 v) { if (sys_status) wr16(sys_status + off, v); }
static void set32(u32 off, u32 v) { if (sys_status) wr32(sys_status + off, v); }
static void set_state(u16 st) { set16(S_STATE, st); }

static void put16(u8 *p, u16 v) { p[0] = (u8)v, p[1] = (u8)(v >> 8); }
static void put32(u8 *p, u32 v) { put16(p, (u16)v), put16(p + 2, (u16)(v >> 16)); }
static u16 get16(const u8 *p) { return (u16)(p[0] | p[1] << 8); }
static u32 get32(const u8 *p) { return get16(p) | (u32)get16(p + 2) << 16; }

static void done(u32 blk, u16 api, u16 err) {
    wr16(blk + 0, api);
    wr16(blk + 2, err);
    arm7_reply_tag(TAG_WM, blk, 0);
}

static Event *event(void) {
    if (evq_n == 64) {
        WLOG("wm: event queue full\n");
        return 0;
    }
    Event *e = &evq[(evq_head + evq_n++) % 64];
    memset(e, 0, sizeof *e);
    return e;
}

static int slot_free(int i) { return (rd16(sys_a7buf + (u32)i * SLOT_SIZE) & 0x8000) != 0; }

/* hand queued events to the ARM9 while blocks are free; port data goes into the MP receive buffer */
static void pump(void) {
    if (!sys_a7buf) return;
    int all_free = 1;
    for (int i = 0; i < NSLOT; i++) all_free &= slot_free(i);
    if (all_free) rb_cursor = 0;
    for (int i = 0; i < NSLOT && evq_n; i++) {
        if (!slot_free(i)) continue;
        Event *e = &evq[evq_head];
        u32 a = sys_a7buf + (u32)i * SLOT_SIZE;
        if (e->dlen) {
            if (!mp_recvbuf || rb_cursor + (u32)e->dlen > mp_recvsize) {
                if (all_free) {
                    WLOG("wm: %d bytes do not fit the receive buffer\n", e->dlen);
                    evq_head = (evq_head + 1) % 64, evq_n--;
                    continue;
                }
                break; /* wait until the ARM9 has taken the earlier ones */
            }
            u32 d = mp_recvbuf + rb_cursor;
            for (int k = 0; k < e->dlen; k++) wr8(d + (u32)k, e->data[k]);
            rb_cursor += ((u32)e->dlen + 3) & ~3u;
            put32(e->b + 0x08, mp_recvbuf);
            put32(e->b + 0x0C, d);
        }
        for (int k = 0; k < SLOT_SIZE; k += 4) wr32(a + (u32)k, get32(e->b + k));
        evq_head = (evq_head + 1) % 64, evq_n--;
        arm7_reply_tag(TAG_WM, a, 0);
        all_free = 0;
    }
}

/* --- beacons and connections --------------------------------------------------------------- */

static int connected_count(void) {
    int n = 0;
    for (int i = 1; i < NLINK; i++) n += links[i].used;
    return n;
}

static u16 child_bitmap(void) {
    u16 m = 0;
    for (int i = 1; i < NLINK; i++)
        if (links[i].used) m |= (u16)(1 << i);
    return m;
}

/* the children (bit per aid) in both places the library reads: connected, and ready for MP data */
/* a racer who left a race of three or more stays in the game's eyes until the race is over, so the
 * others race on: their kart gets empty input from a step every console agrees on (ds below) */
static u16 ghosts;
static u32 ghost_at[NLINK];
static void set_children(void) {
    set16(S_CHILD_BITMAP, child_bitmap() | ghosts);
    set16(S_MP_READY, child_bitmap() | ghosts);
}
static int ds_racing(void);
/* The host left (or fell silent) in a race of three or more: the others race on without it. Its kart gets empty
 * input as any racer's who left, from the step the first of those who stay names (ds_tick); the game keeps its
 * link up in its own eyes until the race's screens are over: only a host leads the menus, so there the group ends */
static int orphan;
/* A racer who leaves can be stood in for in a race and on the host's screens around it (the rules, cups, courses).
 * On the screens where each picks for themselves (the game, 14, the drivers, 8 15 21, the karts, 9 22) the others
 * wait for a choice only their console sends, for good (four copies, 24.12.2026): the group ends there instead */
static int can_go_on(void) {
    int sc = (s16)rd16(0x021653BAu);
    u32 mm = rd32(0x0217B41Cu);
    int scr = (mm >> 22) == 8 ? (int)rd32(mm + 0xC) : -1;
    if (sc == 2) return 1;
    return sc == 1 && ((scr >= 10 && scr <= 13) || scr == 16 || scr == 17 || scr == 29);
}
static int orphan_begin(void);
static void orphan_left(u32 node);

static void send_beacon(void) {
    u8 f[25 + 112];
    f[0] = AIR_BEACON;
    f[1] = pp.attr;
    f[2] = (u8)(1 + connected_count());
    f[3] = (u8)pp.info_len;
    put32(f + 4, pp.ggid);
    put16(f + 8, pp.tgid);
    put16(f + 10, pp.parent_max);
    put16(f + 12, pp.child_max);
    put16(f + 14, pp.channel);
    put16(f + 16, pp.beacon_period);
    memcpy(f + 18, my_mac, 6);
    memcpy(f + 24, pp.info, (size_t)pp.info_len);
    f[24 + pp.info_len] = (u8)qa.count; /* a quick race's seconds to the start, for the players in the group */
    net_air_send(0, f, 25 + pp.info_len);
}

/* a heard beacon as the 192-byte WMBssDesc the game reads */
static void write_bssdesc(u32 a, const Heard *h) {
    for (int i = 0; i < 0xC0; i += 4) wr32(a + (u32)i, 0);
    const u8 *f = h->frame;
    int info_len = f[3];
    wr16(a + 0x00, (u16)((0x40 + 0x10 + info_len) / 2)); /* length in halfwords */
    wr16(a + 0x02, 40);                                   /* rssi */
    for (int i = 0; i < 6; i++) wr8(a + 0x04 + (u32)i, h->mac[i]);
    wr16(a + 0x0A, 32); /* ssid: ggid and tgid first, as a DS parent's */
    for (int i = 0; i < 4; i++) wr8(a + 0x0C + (u32)i, f[4 + i]);
    wr8(a + 0x10, f[8]), wr8(a + 0x11, f[9]);
    wr16(a + 0x2C, 0x0021);                         /* capability: ESS, short preamble */
    wr16(a + 0x2E, 0x0003), wr16(a + 0x30, 0x0003); /* rates 1 and 2 Mbps */
    wr16(a + 0x32, get16(f + 16));                  /* beacon period */
    wr16(a + 0x34, 1);                              /* dtim period */
    wr16(a + 0x36, get16(f + 14));                  /* channel */
    wr16(a + 0x3C, (u16)(0x10 + info_len));         /* game info length */
    wr16(a + 0x3E, 0);                              /* other elements */
    /* WMGameInfo */
    wr16(a + 0x40, 0x0001);        /* magic */
    wr8(a + 0x42, 1);              /* version */
    wr8(a + 0x43, 0);              /* platform: DS */
    wr32(a + 0x44, get32(f + 4));  /* ggid */
    wr16(a + 0x48, get16(f + 8));  /* tgid */
    wr8(a + 0x4A, (u8)info_len);
    wr8(a + 0x4B, f[1]);           /* attribute */
    wr16(a + 0x4C, get16(f + 10)); /* parent max size */
    wr16(a + 0x4E, get16(f + 12)); /* child max size */
    for (int i = 0; i < info_len && i < 112; i++) wr8(a + 0x50 + (u32)i, f[24 + i]);
}

static void parent_event(u16 state, const Link *l, int aid, u16 reason) {
    Event *e = event();
    if (!e) return;
    put16(e->b + 0, 8);
    put16(e->b + 2, E_SUCCESS);
    put16(e->b + 8, state);
    if (l) memcpy(e->b + 0x0A, l->mac, 6);
    put16(e->b + 0x10, (u16)aid);
    put16(e->b + 0x12, reason);
    if (l) memcpy(e->b + 0x14, l->ssid, 24);
    put16(e->b + 0x2C, pp.parent_max);
    put16(e->b + 0x2E, pp.child_max);
}

static void child_event(u16 state, u16 reason) {
    Event *e = event();
    if (!e) return;
    put16(e->b + 0, 12);
    put16(e->b + 2, E_SUCCESS);
    put16(e->b + 8, state);
    put16(e->b + 0x0A, (u16)my_aid); /* the game reads its aid here (0x02051B5C) */
    put16(e->b + 0x0C, reason);
    memcpy(e->b + 0x10, links[0].mac, 6);
}

static void link_clear(Link *l) {
    OutFrame *out = l->out;
    InFrame *in = l->in;
    memset(l, 0, sizeof *l);
    l->out = out;
    l->in = in;
}
static void links_clear(void) {
    for (int i = 0; i < NLINK; i++) link_clear(&links[i]);
}
static void link_reset(Link *l, u32 node, const u8 *mac) {
    link_clear(l);
    if (!l->out && !(l->out = malloc(sizeof(OutFrame) * OUTWIN))) plat_fatal("no memory for a network link");
    if (!l->in && !(l->in = malloc(sizeof(InFrame) * INWIN))) plat_fatal("no memory for a network link");
    for (int i = 0; i < INWIN; i++) l->in[i].seq = 0;
    l->used = 1;
    l->node = node;
    if (mac) memcpy(l->mac, mac, 6);
    l->seen = g_frame;
}

u32 air_in, air_bytes; /* (tests) */
static void send_leave(u32 node, u16 reason) {
    u8 f[9];
    f[0] = AIR_LEAVE;
    memcpy(f + 1, my_mac, 6);
    put16(f + 7, reason);
    net_air_send(node, f, 9);
}

static void drop_child(int aid, u16 reason, int tell) {
    Link *l = &links[aid];
    if (!l->used) return;
    if (tell) send_leave(l->node, reason);
    l->used = 0;
    if (ds_racing() && connected_count() >= 1 && !leaving_all && can_go_on()) { /* others still race: the kart drops out */
        ghosts |= (u16)(1 << aid);
        ghost_at[aid] = g_frame;
        set_children();
        WLOG("wm: child %d left the race (%u), the others race on\n", aid, reason);
        return;
    }
    parent_event(SC_DISCONNECTED, l, aid, reason);
    set_children();
    WLOG("wm: child %d left (%u)\n", aid, reason);
}

/* the race's end (or the session's): racers who left are told to the game now */
static void drop_ghosts(void) {
    if (!ghosts) return;
    for (int i = 1; i < NLINK; i++)
        if (ghosts & (1 << i)) parent_event(SC_DISCONNECTED, &links[i], i, 0);
    WLOG("wm: racers who left (%04X) end with the race\n", ghosts);
    ghosts = 0;
    set_children();
}

static void lose_parent(u16 reason) {
    if (role != 2) return;
    if (!leaving_all && orphan_begin()) return;
    orphan = 0, ghosts = 0;
    links[0].used = 0;
    role = 0;
    mp_on = 0;
    set32(S_MP_FLAG, 0);
    set16(S_CHILD_OK, 0);
    set_state(ST_IDLE);
    child_event(SC_DISCONNECTED, reason);
    WLOG("wm: parent lost (%u)\n", reason);
}

/* the player leaves the session (the online race's LEAVE, ui.c): the others are told and see us go,
 * and our own game sees its links end, as when a link falls silent, so both take the game's own way
 * back from a lost connection */
void wm_leave_session(void) {
    WLOG("wm: f%u leaving the session (role %d)\n", g_frame, role);
    if (role == 1) {
        leaving_all = 1;
        for (int i = 1; i < NLINK; i++) drop_child(i, 0, 1);
        drop_ghosts();
        leaving_all = 0;
    } else if (role == 2) {
        send_leave(orphan ? 0 : links[0].node, 0);
        leaving_all = 1;
        lose_parent(0);
        leaving_all = 0;
    }
}

/* --- MP: port packets in a reliable ordered stream per link ---------------------------------- */
/* frame: type, seq u16 (0: acknowledgement only), ack u16, pad, then entries (port u8, len u16, data) */

static void link_send(Link *l, const u8 *frame, int len) {
    if (l->nout == OUTWIN) return; /* (mp_frame waits for room first) */
    if (!++l->tx_seq) l->tx_seq = 1;
    OutFrame *o = &l->out[l->nout++];
    o->seq = l->tx_seq;
    o->len = (u16)len;
    o->sent = o->first = 0;
    o->resent = 0;
    memcpy(o->data, frame, (size_t)len);
    put16(o->data + 1, o->seq);
}

/* Every frame goes out twice, two frames apart (one lost packet then costs 33 ms, not a round trip: the game's
 * own setup exchange has timeouts made for the DS's radio); then the oldest four are repeated, each time after
 * twice as long, until acknowledged. (All of them used to be, every 6 frames until a round trip was known, and one
 * longer than that was never known: with eight at 200 ms the host got 14000 packets a second and then none.) */
static void link_flush(Link *l) {
    int sent = 0;
    for (int i = 0; i < l->nout; i++) {
        OutFrame *o = &l->out[i];
        u32 ago = g_frame - o->sent;
        if (o->sent && o->resent == 0) {
            if (ago < 2) continue;
        } else if (o->sent) {
            u32 wait = (u32)(l->rto ? l->rto : 20) << (o->resent < 4 ? o->resent - 1 : 3);
            if (i >= 4 || ago < (wait < 90 ? wait : 90)) continue;
        }
        put16(o->data + 3, l->rx_seq);                       /* the latest acknowledgement rides along */
        net_air_send(l->node, o->data, o->len);
        if (o->sent) o->resent++;
        o->sent = g_frame ? g_frame : 1;
        if (!o->first) o->first = o->sent;
        sent = 1;
    }
    if (!sent && l->ack_due) {
        u8 f[6] = {AIR_MP, 0, 0, 0, 0, 0};
        put16(f + 3, l->rx_seq);
        net_air_send(l->node, f, 6);
    }
    l->ack_due = 0;
}

static void link_acked(Link *l, u16 ack) {
    int k = 0;
    for (int i = 0; i < l->nout; i++) {
        OutFrame *o = &l->out[i];
        if ((s16)(o->seq - ack) > 0) {
            if (k != i) l->out[k] = *o;
            k++;
        } else if (o->seq == ack && o->first) { /* a sample of the round trip, from the first send: too long rather than too short */
            int rtt = (int)(g_frame - o->first);
            l->srtt = l->srtt ? (7 * l->srtt + rtt) / 8 : rtt;
            l->rto = l->srtt + l->srtt / 2 + 3;
            if (l->rto < 6) l->rto = 6;
            if (l->rto > 60) l->rto = 60;
        }
    }
    l->nout = k;
}

static void deliver(int src_aid, const Link *l, const u8 *p, int n) {
    while (n >= 3) {
        int port = p[0], len = get16(p + 1);
        if (len > n - 3 || len > 512) break;
        if (wm_log > 2) {
            WLOG("wm: f%u deliver port %d len %d from aid %d (callback %08X):", g_frame, port, len, src_aid,
                 rd32(rd32(0x0217EEB4) + 0xC4 + 4 * (port & 15)));
            for (int k = 0; k < len && k < 24; k++) WLOG(" %02X", p[3 + k]);
            WLOG("\n");
        }
        if (port == 14 && role == 2 && len == 4) {
            if (p[4] == 0xFE) prof_want_seen = 1;
            else if (p[4] == 0xFF && prof_want_seen) { /* a stale "got it" (see prof_want_seen) */
                WLOG("wm: f%u stale profile answer left out\n", g_frame);
                p += 3 + len, n -= 3 + len;
                continue;
            }
        }
        Event *e = event();
        if (!e) return;
        put16(e->b + 0x00, API_PORT_RECV);
        put16(e->b + 0x02, E_SUCCESS);
        put16(e->b + 0x04, SC_PORT_RECV);
        put16(e->b + 0x06, (u16)port);
        put16(e->b + 0x10, (u16)len);
        put16(e->b + 0x12, (u16)src_aid);
        memcpy(e->b + 0x14, l->mac, 6);
        put16(e->b + 0x1A, port_seq[port & 15]++);
        put16(e->b + 0x20, (u16)my_aid);
        put16(e->b + 0x22, role == 1 ? child_bitmap() : 1);
        memcpy(e->data, p + 3, (size_t)len);
        e->dlen = len;
        p += 3 + len, n -= 3 + len;
    }
}

/* the port packets in an MP frame's payload (each takes one event when delivered) */
static int mp_packets(const u8 *p, int n) {
    int k = 0;
    while (n >= 3) {
        int len = get16(p + 1);
        if (len > n - 3 || len > 512) break;
        k++, p += 3 + len, n -= 3 + len;
    }
    return k;
}

/* taken only when every packet in it has room in the event queue: a frame acknowledged and then cut short at a full
 * queue lost the rest of its packets for good (an item thrown, a hit). It waits here until the game has read its events */
static void take_in_order(Link *l, int src_aid) {
    for (;;) {
        u16 next = (u16)(l->rx_seq + 1) ? (u16)(l->rx_seq + 1) : 1;
        InFrame *k = &l->in[next % INWIN];
        if (k->seq != next) return;
        if (role == 2 && prof_hold && (s32)(prof_hold - g_frame) > 0) return;
        prof_hold = 0;
        int answer = role == 2 && mp_on && prof_answer(k->data + 6, k->len - 6);
        if (prof_test < 0) prof_test = getenv("MKDS_PROF_LUMP") ? atoi(getenv("MKDS_PROF_LUMP")) : 0;
        if (answer && prof_test && g_frame - l->seen < 60) { /* (tests) */
            static u32 since;
            static u16 which;
            if (which != next) which = next, since = g_frame;
            u16 last = (u16)(next + 3);
            if (l->in[last % INWIN].seq != last && g_frame - since < 45) return;
            WLOG("wm: f%u the answer with %s after it\n", g_frame, l->in[last % INWIN].seq == last ? "three frames" : "nothing");
        }
        if (answer && prof_test != 2) prof_hold = g_frame + PROF_GAP;
        if (mp_on && 64 - evq_n < mp_packets(k->data + 6, k->len - 6)) return;
        k->seq = 0;
        l->rx_seq = next;
        l->ack_due = 1;
        if (mp_on) deliver(src_aid, l, k->data + 6, k->len - 6);
        if (!l->used) return;
    }
}

static void on_mp(Link *l, int src_aid, const u8 *f, int n) {
    if (n < 6) return;
    u16 seq = get16(f + 1), ack = get16(f + 3);
    if (wm_log > 2) WLOG("wm: f%u mp in from aid %d: seq %u ack %u len %d (rx %u, out %d)\n", g_frame, src_aid, seq, ack, n, l->rx_seq, l->nout);
    link_acked(l, ack);
    l->seen = g_frame;
    if (!seq) return;
    l->ack_due = 1;
    u16 next = (u16)(l->rx_seq + 1) ? (u16)(l->rx_seq + 1) : 1;
    u16 ahead = (u16)(seq - next);
    if (ahead >= INWIN || n > MP_FRAME_MAX) return; /* already had, or too far on: the sender repeats it */
    InFrame *k = &l->in[seq % INWIN];
    k->seq = seq, k->len = (u16)n;
    memcpy(k->data, f, (size_t)n);
    take_in_order(l, src_aid);
}

/* SetMPData: queued port packets go out with this frame's MP frame; their blocks answer PORT_SEND */
static void mp_frame(void) {
    if (!npend) return;
    for (int t = 0; t < NLINK; t++) /* a link with no room: the packets wait (as a DS's MP queue does) */
        if (mp_on && links[t].used && links[t].nout == OUTWIN) return;
    if (mp_on)
        for (int t = 0; t < NLINK; t++) {
            Link *l = &links[t];
            if (!l->used) continue;
            int aid = role == 1 ? t : 0;
            u8 f[MP_FRAME_MAX];
            int n = 6;
            memset(f, 0, 6);
            f[0] = AIR_MP;
            for (int i = 0; i < npend; i++) {
                Pending *q = &pend[i];
                if (role == 1 && !(q->dest & (1 << aid))) continue;
                if (n + 3 + q->len > MP_FRAME_MAX) break;
                f[n] = (u8)q->port;
                put16(f + n + 1, q->len);
                memcpy(f + n + 3, q->data, q->len);
                n += 3 + q->len;
            }
            if (n > 6) link_send(l, f, n);
        }
    for (int i = 0; i < npend; i++) {
        Pending *q = &pend[i];
        u32 b = q->blk;
        wr16(b + 0x08, SC_PORT_SEND);
        wr16(b + 0x0A, q->port);
        wr16(b + 0x0C, q->dest);
        wr16(b + 0x0E, 0);
        wr16(b + 0x10, q->dest);
        done(b, API_PORT_SEND, mp_on ? E_SUCCESS : E_SEND_FAILED);
    }
    npend = 0;
}

/* --- air frames in ------------------------------------------------------------------------------ */

static Link *link_of(u32 node, int *aid) {
    for (int i = 0; i < NLINK; i++)
        if (links[i].used && links[i].node == node) {
            if (aid) *aid = i;
            return &links[i];
        }
    return 0;
}

void wm_air_frame(u32 src, const u8 *f, int n) {
    if (n < 1 || !sys_status) return;
    air_in++, air_bytes += (u32)n;
    if (wm_log > 3) WLOG("wm: f%u air %d from %06X (%d bytes)\n", g_frame, f[0], src & 0xFFFFFF, n);
    int aid = 0;
    Link *l;
    switch (f[0]) {
    case AIR_BEACON: {
        if (n < 24) break;
        int k = -1;
        for (int i = 0; i < 8; i++)
            if (heard[i].node == src && heard[i].seen) k = i;
        if (k < 0)
            for (int i = 0; i < 8; i++)
                if (k < 0 || heard[i].seen < heard[k].seen) k = i;
        heard[k].node = src;
        heard[k].seen = g_frame ? g_frame : 1;
        memcpy(heard[k].mac, f + 18, 6);
        heard[k].len = n;
        memcpy(heard[k].frame, f, (size_t)n);
        break;
    }
    case 9: { /* wfc.c AIR_KNOWS */
        void wfc_heard(u32 src, const u8 *p, int n);
        wfc_heard(src, f, n);
        break;
    }
    case 8: { /* wfc.c */
        void wfc_rx(u32 src, const u8 *p, int n);
        wfc_rx(src, f, n);
        break;
    }
    case AIR_LOBBY: { /* version, ready, waits asked for */
        if (n < 4) break;
        int k = 0;
        for (int i = 0; i < 8; i++) {
            if (vote.who[i].id == src) { k = i; break; }
            if (vote.who[i].seen < vote.who[k].seen) k = i;
        }
        vote.who[k].id = src, vote.who[k].seen = g_frame ? g_frame : 1;
        vote.who[k].ready = f[2] & 1, vote.who[k].waits = f[3] < LOBBY_WAITS ? f[3] : LOBBY_WAITS;
        break;
    }
    case AIR_JOIN: { /* mac[6], ssid[24] */
        if (role != 1 || n < 31) break;
        if (!(l = link_of(src, &aid))) {
            int ok = pp.entry && connected_count() < pp.max_entry;
            for (aid = 1; ok && aid < NLINK && links[aid].used; aid++) {}
            if (!ok || aid == NLINK) {
                u8 r[12] = {AIR_ACCEPT, 1};
                net_air_send(src, r, 12);
                break;
            }
            l = &links[aid];
            link_reset(l, src, f + 1);
            memcpy(l->ssid, f + 7, 24);
            set_children();
            parent_event(SC_CONNECTED, l, aid, 0);
            WLOG("wm: child %d joined (%06X)\n", aid, src & 0xFFFFFF);
        }
        u8 r[12] = {AIR_ACCEPT, 0, (u8)aid};
        memcpy(r + 3, my_mac, 6);
        net_air_send(src, r, 12); /* again if the child asks again: the first was lost */
        break;
    }
    case AIR_ACCEPT: /* result, aid, parent mac */
        if (!connect_blk || n < 9 || src != links[0].node) break;
        if (f[1]) { /* refused: the group is full or closed */
            done(connect_blk, 12, E_FAILED);
            connect_blk = 0;
            links[0].used = 0;
            set_state(ST_IDLE);
            break;
        }
        my_aid = f[2];
        role = 2;
        links[0].seen = g_frame;
        set16(S_AID, (u16)my_aid);
        set16(S_CHILD_OK, 1);
        set16(S_MP_SENDMAX, pp.child_max);
        set16(S_MP_RECVMAX, pp.parent_max);
        set_state(ST_CHILD);
        /* the command block answers CONNECT_START; CONNECTED follows as an event */
        wr16(connect_blk + 8, SC_CONNECT_START);
        done(connect_blk, 12, E_SUCCESS);
        connect_blk = 0;
        child_event(SC_CONNECTED, 0);
        WLOG("wm: joined as child %d\n", my_aid);
        break;
    case AIR_LEAVE:
        if (role == 1 && link_of(src, &aid) && aid) drop_child(aid, n >= 9 ? get16(f + 7) : 0, 0);
        else if (role == 2 && orphan) orphan_left(src);
        else if (role == 2 && src == links[0].node) lose_parent(n >= 9 ? get16(f + 7) : 0);
        break;
    case AIR_MP:
        if ((l = link_of(src, &aid))) on_mp(l, role == 1 ? aid : 0, f, n);
        break;
    case 6: /* AIR_DS */
        ds_frame(src, f, n);
        if ((l = link_of(src, &aid))) l->seen = g_frame;
        break;
    }
}

/* --- commands from the ARM9 ------------------------------------------------------------------- */

static void finish_scan(void) {
    u32 blk = scan_blk;
    scan_blk = 0;
    /* the parameters sit in the ARM9 parameter block: channel +2, buffer +4, time +8, bssid +A */
    u32 buf = rd32(sys_param + 4);
    u16 ch = rd16(sys_param + 2);
    /* one parent per call, in turn, as a DS reports the first one it hears on a channel */
    Heard *h = 0;
    for (int i = 0; i < 8 && !h; i++) {
        Heard *c = &heard[(scan_next + i) % 8];
        if (c->seen && g_frame - c->seen < 90) {
            h = c;
            scan_next = (scan_next + i + 1) % 8;
        }
    }
    for (int i = 4; i < 0x40; i += 4) wr32(blk + (u32)i, 0);
    if (h) {
        write_bssdesc(buf, h);
        wr16(blk + 8, SC_PARENT_FOUND);
        for (int i = 0; i < 6; i++) wr8(blk + 0x0A + (u32)i, h->mac[i]);
        wr16(blk + 0x10, ch);
        wr16(blk + 0x12, 3); /* link level */
    } else {
        wr16(blk + 8, SC_PARENT_NOT_FOUND);
        wr16(blk + 0x10, ch);
    }
    done(blk, 10, E_SUCCESS);
}

static void cmd_start_connect(u32 blk) {
    u32 bss = rd32(sys_param + 4);
    u8 mac[6];
    for (int i = 0; i < 6; i++) mac[i] = rd8(bss + 4 + (u32)i);
    Heard *h = 0;
    for (int i = 0; i < 8; i++)
        if (heard[i].seen && !memcmp(heard[i].mac, mac, 6)) h = &heard[i];
    if (!h) {
        done(blk, 12, E_FAILED);
        return;
    }
    link_reset(&links[0], h->node, mac);
    for (int i = 0; i < 24; i++) links[0].ssid[i] = rd8(sys_param + 8 + (u32)i);
    pp.parent_max = get16(h->frame + 10);
    pp.child_max = get16(h->frame + 12);
    connect_blk = blk;
    connect_due = g_frame;
    set_state(ST_CONNECT);
}

static void send_join(void) {
    u8 f[31];
    f[0] = AIR_JOIN;
    memcpy(f + 1, my_mac, 6);
    memcpy(f + 7, links[0].ssid, 24);
    net_air_send(links[0].node, f, 31);
}

void wm_command(u32 blk) {
    u16 api = rd16(blk) & 0x7FFF;
    if (wm_log > 1) {
        WLOG("wm: f%u api %u:", g_frame, api);
        for (int i = 1; i < 8; i++) WLOG(" %08X", rd32(blk + 4 * i));
        WLOG("\n");
    }
    if (sys_status) net_poll();
    switch (api) {
    case 0: /* Initialize (ARM7 buffer, status, FIFO block): READY -> IDLE */
        sys_a7buf = rd32(blk + 4);
        sys_status = rd32(blk + 8);
        sys_fifo = rd32(blk + 12);
        sys_param = sys_status + 0x800;
        { /* the lobby starts over, except a console that gave way nearby keeps giving way and a
           * player who chose to leave keeps leaving (the game restarts the radio on the way out) */
            u32 y = qa.yield, c = qa.cancel;
            memset(&qa, 0, sizeof qa);
            memset(&vote, 0, sizeof vote);
            qa.yield = y;
            qa.cancel = c;
            last_scan = g_frame; /* the list comes up next */
        }
        for (int i = 0; i < NSLOT; i++) wr16(sys_a7buf + (u32)i * SLOT_SIZE, 0x8000);
        MAIN16(0x027FFCFA) = 0x1041; /* channels it may use (bit 0 = channel 1): 1, 7 and 13 */
        net_mac(my_mac);
        net_start();
        set_state(ST_IDLE);
        done(blk, api, E_SUCCESS);
        break;
    case 1: /* Reset */
        leaving_all = 1;
        for (int i = 1; i < NLINK; i++) drop_child(i, 0, 1);
        leaving_all = 0, ghosts = 0;
        if (role == 2 && links[0].used) send_leave(links[0].node, 0);
        links_clear();
        role = 0, mp_on = 0, npend = 0, prof_want_seen = 0, orphan = 0;
        set32(S_MP_FLAG, 0);
        set_state(ST_IDLE);
        done(blk, api, E_SUCCESS);
        break;
    case 2: set_state(ST_READY); done(blk, api, E_SUCCESS); break; /* End */
    case 3: set_state(ST_STOP); done(blk, api, E_SUCCESS); break;  /* Enable */
    case 4: set_state(ST_READY); done(blk, api, E_SUCCESS); break; /* Disable */
    case 5: set_state(ST_IDLE); done(blk, api, E_SUCCESS); break;  /* PowerOn */
    case 6: set_state(ST_STOP); done(blk, api, E_SUCCESS); break;  /* PowerOff */
    case 7: { /* SetParentParameter (WMParentParam *) */
        u32 p = rd32(blk + 4);
        pp.info_len = rd16(p + 4) > 112 ? 112 : rd16(p + 4);
        u32 info = rd32(p);
        for (int i = 0; i < pp.info_len; i++) pp.info[i] = rd8(info + (u32)i);
        pp.ggid = rd32(p + 8);
        pp.tgid = rd16(p + 0x0C);
        pp.entry = rd16(p + 0x0E);
        pp.max_entry = rd16(p + 0x10);
        pp.mb = rd16(p + 0x12);
        pp.ks = rd16(p + 0x14);
        pp.cs = rd16(p + 0x16);
        pp.beacon_period = rd16(p + 0x18);
        pp.channel = rd16(p + 0x32);
        pp.parent_max = rd16(p + 0x34);
        pp.child_max = rd16(p + 0x36);
        pp.attr = (u8)((pp.entry ? ATTR_ENTRY : 0) | (pp.mb ? ATTR_MB : 0) | (pp.ks ? ATTR_KS : 0) | (pp.cs ? ATTR_CS : 0));
        WLOG("wm: parent ggid %08X tgid %04X entry %u max %u sizes %u/%u info %d\n", pp.ggid, pp.tgid, pp.entry,
             pp.max_entry, pp.parent_max, pp.child_max, pp.info_len);
        done(blk, api, E_SUCCESS);
        break;
    }
    case 8: /* StartParent */
        role = 1;
        my_aid = 0;
        set16(S_AID, 0);
        set_children();
        set16(S_MAXENTRY, pp.max_entry);
        set16(S_MP_SENDMAX, pp.parent_max);
        set16(S_MP_RECVMAX, pp.child_max);
        set_state(ST_PARENT);
        wr16(blk + 8, SC_PARENT_START);
        done(blk, api, E_SUCCESS);
        send_beacon();
        break;
    case 9: /* EndParent */
        leaving_all = 1;
        for (int i = 1; i < NLINK; i++) drop_child(i, 0, 1);
        leaving_all = 0, ghosts = 0;
        role = 0;
        set_state(ST_IDLE);
        done(blk, api, E_SUCCESS);
        break;
    case 10: /* StartScan: answered after a couple of frames */
        last_scan = g_frame;
        scan_blk = blk;
        scan_due = g_frame + 2;
        set_state(ST_SCAN);
        break;
    case 11: /* EndScan */
        if (scan_blk) finish_scan();
        set_state(ST_IDLE);
        done(blk, api, E_SUCCESS);
        break;
    case 12: cmd_start_connect(blk); break;
    case 13: /* Disconnect (aid bitmap) */
        if (role == 1) {
            u16 m = (u16)rd32(blk + 4);
            for (int i = 1; i < NLINK; i++)
                if (m & (1 << i)) leaving_all = 1, drop_child(i, 0, 1), leaving_all = 0; /* the game's own word */
        } else if (role == 2) {
            send_leave(links[0].node, 0);
            links[0].used = 0;
            role = 0, mp_on = 0, orphan = 0;
            set32(S_MP_FLAG, 0);
            set_state(ST_IDLE);
        }
        done(blk, api, E_SUCCESS);
        break;
    case 14: /* StartMP (recv buffer, its size in halfwords, send buffer, its size, ...) */
        mp_recvbuf = rd32(blk + 4);
        mp_recvsize = rd32(blk + 8) * 2;
        set16(S_MP_RECVSIZE, (u16)mp_recvsize);
        set32(S_SENDBUF, rd32(blk + 12));
        set32(S_MP_FLAG, 1);
        mp_on = 1;
        set_state(role == 1 ? ST_MP_PARENT : ST_MP_CHILD);
        wr16(blk + 4, SC_MP_START);
        done(blk, api, E_SUCCESS);
        break;
    case 15: { /* SetMPData (data, size, dest bitmap, port, prio, callback, arg) */
        if (npend == 32) {
            done(blk, API_PORT_SEND, E_SEND_FAILED);
            break;
        }
        Pending *q = &pend[npend++];
        u32 d = rd32(blk + 4);
        q->len = (u16)rd32(blk + 8);
        if (q->len > sizeof q->data) q->len = sizeof q->data;
        q->dest = (u16)rd32(blk + 12);
        q->port = (u16)rd32(blk + 16);
        for (int i = 0; i < q->len; i++) q->data[i] = rd8(d + (u32)i);
        if (q->port == 14 && role == 2 && q->len > 4 && q->data[1] == 0) prof_want_seen = 0; /* a new exchange */
        /* the block keeps callback (+0x1C) and arg (+0x20) for the PORT_SEND answer */
        u32 cb = rd32(blk + 24), arg = rd32(blk + 28);
        wr32(blk + 0x14, d);
        wr16(blk + 0x18, q->len);
        wr32(blk + 0x1C, cb);
        wr32(blk + 0x20, arg);
        q->blk = blk;
        mp_frame(); /* at once: a DS sends it in the MP cycle under way, not a frame later */
        for (int i = 0; i < NLINK; i++)
            if (links[i].used) link_flush(&links[i]);
        break;
    }
    case 16: /* EndMP */
        mp_on = 0;
        set32(S_MP_FLAG, 0);
        set_state(role == 1 ? ST_PARENT : role == 2 ? ST_CHILD : ST_IDLE);
        done(blk, api, E_SUCCESS);
        break;
    case 24: { /* SetGameInfo (copy, length, ggid, tgid, attribute) */
        u32 p = rd32(blk + 4);
        pp.info_len = rd32(blk + 8) > 112 ? 112 : (int)rd32(blk + 8);
        for (int i = 0; i < pp.info_len; i++) pp.info[i] = rd8(p + (u32)i);
        pp.ggid = rd32(blk + 12);
        pp.tgid = (u16)rd32(blk + 16);
        pp.attr = (u8)rd32(blk + 20);
        pp.entry = pp.attr & ATTR_ENTRY;
        done(blk, api, E_SUCCESS);
        if (role == 1) send_beacon();
        break;
    }
    case 30: /* MeasureChannel: every channel is quiet */
        wr16(blk + 8, rd16(sys_param + 6));
        wr16(blk + 10, 0);
        done(blk, api, E_SUCCESS);
        break;
    case 33: /* SetEntry */
        pp.entry = (u16)rd32(blk + 4);
        pp.attr = (u8)((pp.attr & ~ATTR_ENTRY) | (pp.entry ? ATTR_ENTRY : 0));
        done(blk, api, E_SUCCESS);
        if (role == 1) send_beacon();
        break;
    default: /* settings without an effect here (lifetimes, beacon indication, WEP keys, ...) */
        WLOG("wm: api %u answered without effect\n", api);
        done(blk, api, E_SUCCESS);
        break;
    }
    pump();
}

static void keepalive(Link *l) {
    u8 f[6] = {AIR_MP, 0, 0, 0, 0, 0};
    put16(f + 3, l->rx_seq);
    net_air_send(l->node, f, 6);
}

/* once per frame from the ARM7's VBlank */
void wm_vblank(void) {
    static int init;
    static u32 leave_at;
    if (!init) {
        init = 1;
        const char *e = getenv("MKDS_WMLOG");
        wm_log = e ? atoi(e) : 0;
#ifdef __PSP__
        int plat_game_file(const char *name);
        if (plat_game_file("mkds_wmlog")) wm_log = 2; /* (tests: a switch) */
#endif
        e = getenv("MKDS_NET_LEAVE_AT"); /* tests: the player leaves the session at this frame */
        leave_at = e ? (u32)atoi(e) : 0;
    }
    if (leave_at && g_frame == leave_at) wm_leave_session();
    if (!sys_status) return;
    if (wm_log > 1) { /* the game's scene (debugging) */
        static int ps = -99;
        int sc = (s16)rd16(0x021653BAu);
        static int pm = -99;
        u32 mm = rd32(0x0217B41Cu); /* the menus manager (ui.c MENU_MGR): its screen id at +0xC */
        int msc = mm >> 24 == 2 ? (int)rd32(mm + 0xC) : -1;
        static u32 pbo;
        u32 bo = rd32(0x02174E3Cu);
        if (bo != pbo && bo >> 24 == 2) WLOG("wm: f%u battle object %08X cursor %u\n", g_frame, bo, rd16(bo + 0x44));
        pbo = bo;
        if (sc != ps || msc != pm) {
            WLOG("wm: f%u scene %d menu screen %d (cup object %08X, course object %08X, battle object %08X)\n", g_frame, sc, msc, rd32(0x0217D340u), rd32(0x0217D344u), rd32(0x02174E3Cu));
            ps = sc, pm = msc;
        }
    }
    if (wm_log > 1) { /* the game's link session object, for debugging: +4 state, +8 result, +C step, +10 busy */
        static u32 prev[5];
        u32 o = rd32(0x0217A9E0);
        if (o >= 0x02000000 && o < 0x02400000) {
            u32 v[5] = {rd32(o), rd32(o + 4), rd32(o + 8), rd32(o + 12), rd32(o + 16)};
            if (memcmp(v, prev, sizeof v)) {
                WLOG("wm: f%u session: %X %X %X step %u busy %X\n", g_frame, v[0], v[1], v[2], v[3], v[4]);
                memcpy(prev, v, sizeof v);
            }
        }
    }
    if (wm_log > 2) { /* the profile exchange (02059954): expected and complete player bitmaps, send-free flag, its step */
        static u32 pv;
        u32 o = rd32(0x0217A9E0);
        if (o >= 0x02000000 && o < 0x02400000) {
            u32 v = rd8(o + 0x43A) | rd8(o + 0x162A) << 8 | (rd8(o + 0x1622) & 1) << 16 | (rd16(o + 0x1618) & 0x7F) << 17 | (rd16(o + 0x161A) & 1) << 24;
            if (v != pv) WLOG("wm: f%u profiles: want %02X have %02X sendfree %u step %u flag %u\n", g_frame, v & 255, (v >> 8) & 255, (v >> 16) & 1, (v >> 17) & 0x7F, v >> 24);
            pv = v;
        }
    }
    if (wm_log > 2 && g_frame == 1450) {
        u32 sb = rd32(0x0217EEB4);
        WLOG("wm: callbacks:");
        for (int i = 0; i < 40; i++) WLOG(" %d:%08X", i, rd32(sb + 0x18 + 4 * i));
        WLOG("\n wm: ind %08X ports:", rd32(sb + 0xC0));
        for (int i = 0; i < 16; i++) WLOG(" %08X", rd32(sb + 0xC4 + 4 * i));
        WLOG("\n");
    }
    net_poll();
    if (scan_blk && (s32)(g_frame - scan_due) >= 0) finish_scan();
    if (connect_blk && (s32)(g_frame - connect_due) >= 0) {
        if (g_frame - links[0].seen > 180) { /* no answer in 3 s */
            done(connect_blk, 12, E_FAILED);
            connect_blk = 0;
            links[0].used = 0;
            set_state(ST_IDLE);
        } else {
            send_join();
            connect_due = g_frame + 15;
        }
    }
    /* The game gives the players' profile exchange after the cut-off 30 s (its counter at +0x1692 of
     * the session object, against 1800: sub_204DC8C), made for the DS's radio. Over a network the
     * exchange can take longer while every link is alive and retrying: the counter is held back
     * then. A link that falls silent still ends the session (5 s, below). */
    if (role && pp.entry == 0) {
        u32 o = rd32(0x0217A9E0u);
        int alive = 1;
        for (int i = 0; i < NLINK; i++)
            if (links[i].used && g_frame - links[i].seen > 120) alive = 0;
        if (o >> 24 == 2 && alive && rd16(o + 0x1692) > 600) wr16(o + 0x1692, 600);
    }
    lobby_vote_tick();
    if (role == 1 && g_frame % 6 == 0) {
        WmLobby l;
        wm_lobby(&l); /* keeps the countdown the beacon carries */
        send_beacon();
    }
    mp_frame();
    if (wm_log && role && g_frame % 60 == 0 && (s16)rd16(0x021653BAu) == 6) {
        extern u32 air_in, air_bytes;
        WLOG("wm: f%u links", g_frame);
        for (int i = 0; i < NLINK; i++)
            if (links[i].used) WLOG(" %d:%u/%d", i, g_frame - links[i].seen, links[i].nout);
        WLOG(" in %u frames %u bytes\n", air_in, air_bytes);
        air_in = air_bytes = 0;
    }
    for (int i = 0; i < NLINK; i++) { /* resend, acknowledge, notice 5 s of silence */
        Link *l = &links[i];
        if (!l->used || (role == 2 && i) || (role == 1 && !i)) continue;
        if (role == 2 && connect_blk) continue;
        if (g_frame - l->seen > 300) {
            if (role == 1) drop_child(i, 0, 1);
            else if (role == 2) lose_parent(0);
            continue;
        }
        take_in_order(l, role == 1 ? i : 0);
        if (!l->used) continue;
        link_flush(l);
        if (g_frame % 30 == (u32)i) keepalive(l);
    }
    ds_tick();
    pump();
}

/* --- DataSharing, natively: the race's lockstep input exchange ------------------------------
 * In a wireless race every console simulates every kart from everyone's input: each frame the
 * game hands WM_StepDataSharing its own 8-byte record (keys, touch, flags) and gets the record of
 * every player for the same step, or NO_DATASET and waits. The DS gets the set within its MP cycle;
 * over a network that wait would slow the race to the round trip. So the step is pipelined: a
 * record given at step k counts for step k + D (D frames of input delay, chosen from the link),
 * steps below a console's D hold zero records, and every console builds identical sets. Records
 * travel to every member of the group with their recent history (losses repaired by the next
 * frame) and acknowledgements. Replaces 021450EC (Start), 02144C6C (Step), 02145030 (End). */

enum { AIR_DS = 6 };
u32 wm_ds_step(void); /* (test runs) the data-sharing step the race is at, 0 outside one */
#define DS_RING 256
#define DS_WINDOW 48
#define DS_TUNE 30
static u32 wm_ping(void) { extern NetRoom g_net_room; return g_net_room.rtt_ms; }

static struct {
    int on;
    u32 group;      /* the parent's carrier id */
    u16 members;    /* aid bitmap of the set, as the parent announced */
    int len, delay;
    u32 step;       /* the next set to hand out */
    u32 sent_upto;  /* our records exist for steps < sent_upto */
    u8 mine[DS_RING][16];
    struct {
        int known, delay;
        u32 node;           /* their carrier id, for the node's race results */
        u32 rx_at;          /* the frame they were last heard */
        u32 have;           /* their records for steps < have */
        u32 acked;          /* what they have of ours */
        int slack_min;      /* how early their records came (steps before we needed them), this window */
        int our_slack;      /* how early ours reach them, as they last said */
        int delay_now;      /* the input delay they run with (0: a version that does not say) */

        u8 rec[DS_RING][16];
    } m[16];
    u32 last_tx;
    u32 check_step, check_hash;  /* our latest lockstep check (karts' places at a step) */
    int delay0;                  /* the input delay we declared at the start */
    u32 waits;                   /* calls answered NO_DATASET (the race waited a frame) */
    u32 hist_step[8], hist_hash[8];
    int desync;
    /* racers who left mid-race: their records end at a step the parent names (end - 1; 0 still in),
     * empty from there on; until then whoever has more of their records passes them on */
    u32 end[16];
    u32 peer_have[16][16]; /* [member][racer]: how far each member has each racer's records */
    /* tuning the delay: the least early ours came in this window and the one before, and the step the last
     * change shows from (until then the reports still speak of the old delay) */
    int low, lows[3];
    u32 settle;
    u32 delay_sum, delay_n; /* for the log */
    /* the clocks: no two consoles count frames equally fast, and the one ahead costs the other a delay that
     * grows all race (24.12.2026, a Go against a Mac: 8 to 20 frames). Each says its delay and how early the
     * other's records come; from both sides' words comes who is ahead, and that one holds a frame back */
    int hold;                    /* frames still to hold back */
    u32 held, held_at, holds;
    /* the record's +5 is said once (a driver or kart chosen; the game's 0x02053AB0 clears it when a step is given out):
     * what found no record of its own waits here for the next one */
    u8 once[8];
    int nonce, once_taken;
} ds;

static int ds_my_aid(void) { return role == 1 ? 0 : my_aid; }
static int ds_racing(void) { return ds.on; }
static int ds_gone(int a) { return ds.end[a] || ((role == 1 || orphan) && ((ghosts >> a) & 1)); }
static int ds_live(int a) { return a != ds_my_aid() && (ds.members & (1 << a)) && !ds_gone(a); }
/* who names the step a racer's records end at: the host; without it the first of those still in */
static int ds_leader(void) {
    if (role == 1 || !(orphan || ds.end[0])) return 0;
    for (int a = 1; a < 16; a++)
        if (a == ds_my_aid() || ds_live(a)) return a;
    return 0;
}
static int in_race(void) {
    u32 res = rd32(0x021755FCu);
    return ds.on && (s16)rd16(0x021653BAu) == 2 && !((res >> 22) == 8 && rd32(res + 0x4CC) == 1);
}
static int ds_others(void) {
    int n = 0;
    for (int a = 1; a < 16; a++) n += ds_live(a);
    return n;
}
static int orphan_begin(void) {
    if (orphan || !in_race() || !ds_others()) return 0;
    orphan = 1, ghosts = 1, ghost_at[0] = g_frame;
    links[0].used = 0;
    for (int a = 1; a < 16; a++) ds.m[a].rx_at = g_frame;
    WLOG("wm: the host left the race, the others race on\n");
    return 1;
}
static void orphan_gone(int a) {
    if (!ds_live(a)) return;
    ghosts |= (u16)(1 << a), ghost_at[a] = g_frame;
    WLOG("wm: racer %d left too\n", a);
}
static void orphan_left(u32 node) {
    for (int a = 1; a < 16; a++)
        if (ds.m[a].known && ds.m[a].node == node) orphan_gone(a);
}
/* what this player's leaving now does to the others (the LEAVE card says it): 0 they go on; 1 there is one other, who
 * goes back to the menu too; 2 the host in a race: they finish it, then the group ends; 3 the group ends for them */
int wm_leave_ends(void) {
    int n = 0;
    for (int a = 0; a < 16; a++) n += ds.on && ds_live(a);
    if (n < 2) return 1;
    if (!can_go_on() || (role == 1 && !in_race())) return 3;
    return role == 1 ? 2 : 0;
}

static void ds_send(void) {
    u8 f[NET_AIR_MAX];
    int me = ds_my_aid();
    u32 from = ds.sent_upto;
    for (int a = 0; a < 16; a++)
        if (ds_live(a) && ds.m[a].acked < from) from = ds.m[a].acked;
    if (from + DS_WINDOW < ds.sent_upto) from = ds.sent_upto - DS_WINDOW;
    int n = (int)(ds.sent_upto - from);
    f[0] = AIR_DS;
    put32(f + 1, ds.group);
    f[5] = (u8)me, f[6] = (u8)ds.delay0, f[7] = (u8)ds.len;
    put16(f + 8, ds.members);
    put32(f + 10, from);
    f[14] = (u8)n;
    int p = 15;
    for (int i = 0; i < n; i++, p += ds.len) memcpy(f + p, ds.mine[(from + (u32)i) % DS_RING], (size_t)ds.len);
    int na = 0, pa = p++;
    for (int a = 0; a < 16; a++)
        if (a != me && ds.m[a].known) {
            f[p] = (u8)a;
            put32(f + p + 1, ds.m[a].have);
            p += 5, na++;
        }
    f[pa] = (u8)na;
    put32(f + p, ds.check_step), put32(f + p + 4, ds.check_hash), p += 8;
    /* how early each member's records reach us: they tune their input delay by it */
    int ns = 0, ps = p++;
    for (int a = 0; a < 16; a++)
        if (a != me && ds.m[a].known) {
            int sl = ds.m[a].slack_min > 100 ? 100 : ds.m[a].slack_min < -100 ? -100 : ds.m[a].slack_min;
            f[p] = (u8)a, f[p + 1] = (u8)(s8)sl, p += 2, ns++;
        }
    f[ps] = (u8)ns;
    /* racers who left: the parent's word on where their records end, then the records of theirs we
     * have that someone still lacks */
    int ne = 0, pe = p++;
    for (int a = 0; a < 16; a++)
        if (ds.end[a]) f[p] = (u8)a, put32(f + p + 1, ds.end[a] - 1), p += 5, ne++;
    f[pe] = (u8)ne;
    int nr = 0, pr = p++;
    for (int a = 0; a < 16; a++) {
        if (!ds_gone(a) || !ds.m[a].known) continue;
        u32 lo = ds.m[a].have;
        for (int x = 0; x < 16; x++)
            if (ds_live(x) && ds.peer_have[x][a] < lo) lo = ds.peer_have[x][a];
        if (lo + 24 < ds.m[a].have) lo = ds.m[a].have - 24;
        int cnt = (int)(ds.m[a].have - lo);
        if (cnt <= 0 || p + 7 + cnt * ds.len > NET_AIR_MAX) continue;
        f[p] = (u8)a, f[p + 1] = (u8)ds.m[a].delay, put32(f + p + 2, lo), f[p + 6] = (u8)cnt, p += 7;
        for (int i = 0; i < cnt; i++, p += ds.len) memcpy(f + p, ds.m[a].rec[(lo + (u32)i) % DS_RING], (size_t)ds.len);
        nr++;
    }
    f[pr] = (u8)nr;
    if (p < NET_AIR_MAX) f[p++] = (u8)ds.delay; /* (earlier versions stop reading before it) */
    net_air_send(0, f, p);
    ds.last_tx = g_frame;
}

static void ds_frame(u32 src, const u8 *f, int n) {
    if (!ds.on || n < 16 || get32(f + 1) != ds.group) return;
    int a = f[5], d = f[6], len = f[7];
    if (a > 15 || len != ds.len || a == ds_my_aid()) return;
    ds.m[a].node = src, ds.m[a].rx_at = g_frame;
    if (a == 0 && role == 2) ds.members = get16(f + 8); /* the parent's word on who is in the set */
    u32 from = get32(f + 10);
    int cnt = f[14];
    if (15 + cnt * len + 1 > n) return;
    if (!ds.m[a].known) {
        ds.m[a].known = 1;
        ds.m[a].delay = d;
        ds.m[a].have = (u32)d;
        for (int i = 0; i < d; i++) memset(ds.m[a].rec[i % DS_RING], 0, 16);
    }
    for (int i = 0; i < cnt; i++) {
        u32 s = from + (u32)i;
        if (s == ds.m[a].have && s < ds.step + DS_RING && (!ds.end[a] || s < ds.end[a] - 1)) {
            memcpy(ds.m[a].rec[s % DS_RING], f + 15 + i * len, (size_t)len);
            ds.m[a].have++;
            int sl = (int)(s - ds.step);
            if (sl < ds.m[a].slack_min) ds.m[a].slack_min = sl;
        }
    }
    int p = 15 + cnt * len, na = f[p++];
    for (int i = 0; i < na && p + 5 <= n; i++, p += 5) {
        if (f[p] < 16) ds.peer_have[a][f[p]] = get32(f + p + 1);
        if (f[p] == ds_my_aid() && get32(f + p + 1) > ds.m[a].acked) ds.m[a].acked = get32(f + p + 1);
    }
    if (p + 8 <= n && get32(f + p)) { /* their lockstep check against ours for the same step */
        u32 cs = get32(f + p), ch = get32(f + p + 4);
        for (int i = 0; i < 8; i++)
            if (ds.hist_step[i] == cs && ds.hist_hash[i] != ch && !ds.desync) {
                ds.desync = 1;
                plat_log("wm: DESYNC with aid %d at step %u (%08X here, %08X there)\n", a, cs, ds.hist_hash[i], ch);
            }
        p += 8;
        if (p < n) {
            int ns = f[p++];
            for (int i = 0; i < ns && p + 2 <= n; i++, p += 2)
                if (f[p] == ds_my_aid()) ds.m[a].our_slack = (s8)f[p + 1];
        }
        if (p < n) { /* where the records of racers who left end: the parent's word */
            int ne = f[p++];
            for (int i = 0; i < ne && p + 5 <= n; i++, p += 5) {
                int g = f[p];
                int first = 1; /* without a host: the first of those still in */
                while (first < 15 && first != ds_my_aid() && !ds_live(first)) first++;
                if ((a == 0 || (role == 2 && a == first && (g == 0 || ds.end[0]))) && g < 16 && g != ds_my_aid() && !ds.end[g]) {
                    if (g == 0 && !orphan) orphan_begin();
                    ds.end[g] = get32(f + p + 1) + 1;
                    WLOG("wm: racer %d left the race, empty input from step %u (we have %u)\n", g, ds.end[g] - 1,
                         ds.m[g].have);
                }
            }
        }
        if (p < n) { /* their records passed on */
            int nr = f[p++];
            for (int i = 0; i < nr && p + 7 <= n; i++) {
                int g = f[p], gd = f[p + 1], cnt = f[p + 6];
                u32 lo = get32(f + p + 2);
                p += 7;
                if (p + cnt * len > n) break;
                if (g < 16 && g != ds_my_aid()) {
                    if (!ds.m[g].known) {
                        ds.m[g].known = 1, ds.m[g].delay = gd, ds.m[g].have = (u32)gd;
                        for (int k = 0; k < gd; k++) memset(ds.m[g].rec[k % DS_RING], 0, 16);
                    }
                    for (int k = 0; k < cnt; k++) {
                        u32 st = lo + (u32)k;
                        if (st == ds.m[g].have && st < ds.step + DS_RING && (!ds.end[g] || st < ds.end[g] - 1)) {
                            memcpy(ds.m[g].rec[st % DS_RING], f + p + k * len, (size_t)len);
                            ds.m[g].have++;
                        }
                    }
                }
                p += cnt * len;
            }
            if (p < n) ds.m[a].delay_now = f[p];
        }
    }
}

static void ds_tick(void) {
    {   /* wfc.c */
        void wfc_tick(int in_group);
        void wfc_members(int my, int n, const u32 *nodes);
        u32 nodes[8] = {0};
        int n = __builtin_popcount(ds.members), my = ds_my_aid();
        for (int a = 0; a < 8 && a < n; a++) nodes[a] = a == my ? net_console_id() : ds.m[a].node;
        if (ds.on) wfc_members(my, n, nodes);
        wfc_tick(ds.on);
    }
    if (orphan) {
        for (int a = 1; a < 16; a++)
            if (ds_live(a) && g_frame - ds.m[a].rx_at > 300) orphan_gone(a);
        if (!ds.on || (s16)rd16(0x021653BAu) != 2 || !ds_others()) {
            leaving_all = 1, lose_parent(0), leaving_all = 0; /* the race's screens are over, or nobody else is left */
            return;
        }
    }
    if (ds.on && ds_leader() == ds_my_aid()) /* a racer left: after half a second (stragglers in), the furthest anyone has their records */
        for (int a = 0; a < 16; a++)
            if ((ghosts & (1 << a)) && !ds.end[a] && g_frame - ghost_at[a] >= 30) {
                u32 e = ds.m[a].known ? ds.m[a].have : ds.step;
                for (int x = 0; x < 16; x++)
                    if (ds_live(x) && ds.peer_have[x][a] > e) e = ds.peer_have[x][a];
                if (e < ds.step) e = ds.step;
                ds.end[a] = e + 1;
                WLOG("wm: racer %d left the race, empty input from step %u (we have %u)\n", a, e, ds.m[a].have);
            }
    if (ds.on && g_frame - ds.last_tx >= 2) ds_send(); /* waiting: keep the others hearing us */
    /* a race over: the finishing order to the node, for ratings (racer i is the player with aid i) */
    static int was_over;
    u32 res = rd32(0x021755FCu);
    int over = ds.on && (res >> 22) == 8 && rd32(res + 0x4CC) == 1;
    if (over && !was_over) {
        u32 ids[8];
        int n = 0;
        for (int pl = 1; pl <= 8; pl++)
            for (int i = 0; i < 8; i++)
                if ((wfc_place(i) ? wfc_place(i) : rd16(res + 0x50 + (u32)i * 0x8C) & 15) == pl && (ds.members & (1 << i)))
                    ids[n++] = i == ds_my_aid() ? 0 : ds.m[i].node;
        for (int i = 0; i < n; i++) /* ourselves: the id the node knows us by */
            if (!ids[i]) ids[i] = net_console_id();
        WLOG("wm: race over, %d players reported\n", n);
        net_report_result(ids, n);
    }
    was_over = over;
}

static int ds_pick_delay(void) {
    extern NetRoom g_net_room;
    u32 rtt = g_net_room.rtt_ms;
    if (net_mode() == NET_LOCAL) return 2; /* local link: a frame or two, as the DS itself */
    if (!rtt) rtt = 100;                    /* no answer from the node yet: a guess, tuned below */
    /* another console's record takes about one round trip to the node to arrive (out and back) */
    int d = (int)((rtt + 20) * 60 / 1000) + 1;
    return d < 2 ? 2 : d > 20 ? 20 : d;
}

void HLE_WmStartDataSharing(Cpu *c) {
    /* (info, port, aid bitmap, data length, double mode) */
    u32 info = c->r[0];
    memset(&ds, 0, sizeof ds);
    ds.on = 1;
    ds.len = (int)c->r[3] > 16 ? 16 : (int)c->r[3];
    ds.group = role == 1 ? net_console_id() : links[0].node;
    ds.members = role == 1 ? (u16)(c->r[2] & (1 | child_bitmap())) : 0; /* a child learns it from the parent */
    ds.delay = ds.delay0 = ds_pick_delay();
    ds.sent_upto = (u32)ds.delay;
    ds.low = ds.lows[0] = ds.lows[1] = ds.lows[2] = 99;
    for (int a = 0; a < 16; a++) ds.m[a].slack_min = 999, ds.m[a].our_slack = 99;
    int me = ds_my_aid();
    ds.m[me].known = 1, ds.m[me].delay = ds.delay;
    wr16(info + 0x80E, (u16)c->r[2]);
    wr16(info + 0x810, (u16)ds.len);
    wr16(info + 0x81C, 1);
    plat_log("wm: data sharing: %d-byte records, input delay %d frames (ping %u ms), members %04X\n", ds.len, ds.delay, wm_ping(), ds.members);
    c->r[0] = E_SUCCESS;
}

void HLE_WmStepDataSharing(Cpu *c) {
    /* (info, send record, receive set) -> 0, or 5 when the set for this step is not complete */
    u32 send = c->r[1], out = c->r[2];
    if (!ds.on) {
        c->r[0] = E_ILLEGAL_STATE;
        return;
    }
    net_poll();
    int wfc_frozen(void);
    if (wfc_frozen()) { /* wfc.c: our own keys at once, nobody else's; everybody "here" */
        wr16(out + 0, ds.members), wr16(out + 2, ds.members);
        for (int a = 0, p = 4; a < 16; a++)
            if (ds.members & (1 << a))
                for (int i = 0; i < ds.len; i++, p++) wr8(out + (u32)p, i == 6 ? 3 : a == ds_my_aid() ? rd8(send + (u32)i) : 0);
        c->r[0] = E_SUCCESS;
        return;
    }
    /* our record for step + delay: when the delay grows the same input fills the new step too;
     * when it shrinks one input is left out (each is a record everyone gets, so all stay equal) */
    while (ds.sent_upto <= ds.step + (u32)ds.delay && ds.sent_upto < ds.step + DS_RING - DS_WINDOW) {
        u8 *r = ds.mine[ds.sent_upto % DS_RING];
        for (int i = 0; i < ds.len; i++) r[i] = rd8(send + (u32)i);
        if (ds.len == 8) { /* the word said once goes into one record, no more and no less */
            if (r[5] && !ds.once_taken && ds.nonce < 8) ds.once[ds.nonce++] = r[5], ds.once_taken = 1;
            r[5] = ds.nonce ? ds.once[0] : 0;
            if (ds.nonce) memmove(ds.once, ds.once + 1, (size_t)--ds.nonce);
        }
        ds.sent_upto++;
    }
    /* (a step asked for again after a wait, or one left out as the delay shrinks, makes no record: a choice made then
     * was cleared by the game and never sent, the others had no driver for that racer, and the race crashed as it
     * drew the kart: 3 of 12 races of three, 24.12.2026) */
    if (ds.len == 8 && rd8(send + 5) && !ds.once_taken && ds.nonce < 8) ds.once[ds.nonce++] = rd8(send + 5), ds.once_taken = 1;
    int me = ds_my_aid();
    memcpy(ds.m[me].rec[ds.step % DS_RING], ds.mine[ds.step % DS_RING], 16);
    ds_send();
    int ready = ds.members != 0;
    for (int a = 0; a < 16 && ready; a++)
        if (a != me && (ds.members & (1 << a)) && !(ds.m[a].known && ds.step < ds.m[a].have) &&
            !(ds.end[a] && ds.step >= ds.end[a] - 1))
            ready = 0;
    if (ready && ds.hold && ds.step % 8 == 0 && ds.held != ds.step) { /* a frame held back: spread out, not seen */
        ds.hold--, ds.held = ds.step, ds.holds++;
        c->r[0] = 5;
        return;
    }
    if (!ready) {
        if (ds.step) ds.waits++;
        c->r[0] = 5; /* NO_DATASET: the game tries again next frame */
        return;
    }
    u16 mem = ds.members;
    wr16(out + 0, mem);
    wr16(out + 2, mem);
    u32 p = out + 4;
    for (int a = 0; a < 16; a++) {
        if (!(mem & (1 << a))) continue;
        const u8 *r = a == me ? ds.m[me].rec[ds.step % DS_RING] : ds.m[a].rec[ds.step % DS_RING];
        /* no keys; +6 bits 0 and 1: "here" for either turn of the game's meeting at the start of each screen (its
         * 0x02054754: the host waits for every racer's; with 0 the others stood there for good, 24.12.2026) */
        static const u8 empty[16] = {0, 0, 0, 0, 0, 0, 3};
        if (a != me && ds.end[a] && ds.step >= ds.end[a] - 1) r = empty; /* left: no keys from here on */
        for (int i = 0; i < ds.len; i++) wr8(p + (u32)i, r[i]);
        p += (u32)ds.len;
    }
    if (wm_log > 4) { /* every set, for finding where two consoles part */
        u32 h = 2166136261u;
        for (u32 i = 0; i < p - out; i++) h = (h ^ rd8(out + i)) * 16777619u;
        WLOG("wm: ds set %u %08X\n", ds.step, h);
    }
    if (ds.step % 120 == 0 && ds.step) { /* lockstep check: the racers' places must agree everywhere */
        u32 karts = rd32(0x0217ACF8), h = 2166136261u;
        int racers = 0;
        for (int a = 0; a < 16; a++) racers += (mem >> a) & 1;
        if (karts >> 24 == 2) {
            for (u32 k = 0; k < (u32)racers; k++)
                for (u32 i = 0; i < 12; i += 4) h = (h ^ rd32(karts + k * 0x5A8 + 0x80 + i)) * 16777619u;
            if (ds.step % 600 == 0) { /* every kart, the CPU's too, for comparing two consoles' logs */
                char t[200];
                int o = 0;
                for (u32 k = 0; k < 8; k++)
                    o += snprintf(t + o, sizeof t - (size_t)o, " %d,%d,%d", (s32)rd32(karts + k * 0x5A8 + 0x80) >> 12,
                                  (s32)rd32(karts + k * 0x5A8 + 0x84) >> 12, (s32)rd32(karts + k * 0x5A8 + 0x88) >> 12);
                plat_log("wm: ds step %u at%s\n", ds.step, t);
            }
        }
        ds.check_step = ds.step, ds.check_hash = h;
        ds.hist_step[(ds.step / 120) % 8] = ds.step, ds.hist_hash[(ds.step / 120) % 8] = h;
        if (wm_log) WLOG("wm: ds step %u karts %08X\n", ds.step, h);
    }
    /* The input delay follows the link: as small as lets everyone's records come a step early. What the others
     * report (ds_send: the least early of a window of DS_TUNE steps) is gathered over four windows, 2 s: a late
     * record adds what it lacked at once; a margin beyond two steps on every record of the four goes at once
     * too, however large (the start's guess from the round trip can be far off). Two, not one: closer, a
     * network's jitter had the race waiting and the delay going up and down. */
    for (int a = 0; a < 16; a++)
        if (ds_live(a) && ds.m[a].our_slack < ds.low) ds.low = ds.m[a].our_slack;
    ds.delay_sum += (u32)ds.delay, ds.delay_n++;
    if (ds.step % DS_TUNE == DS_TUNE - 1) {
        int was = ds.delay;
        if (ds.step >= ds.settle) {
            int all = ds.low;
            for (int i = 0; i < 3; i++)
                if (ds.lows[i] < all) all = ds.lows[i];
            if (ds.low < 1 && ds.delay < 20) ds.delay += ds.low > -2 ? 1 - ds.low : 3;
            else if (all > 2 && all < 90 && ds.lows[2] < 90) ds.delay -= all - 2;
            if (ds.delay > 20) ds.delay = 20;
            if (ds.delay < 2) ds.delay = 2;
        }
        if (ds.delay != was) {
            ds.settle = ds.step + (u32)(was > ds.delay ? was : ds.delay) * 2 + DS_TUNE;
            plat_log("wm: ds step %u: input delay %d -> %d (ours arrive %d steps early at worst; waited %u frames)\n",
                     ds.step, was, ds.delay, ds.low, ds.waits);
        }
        for (int i = 2; i > 0; i--) ds.lows[i] = ds.delay != was ? 99 : ds.lows[i - 1];
        ds.lows[0] = ds.delay != was ? 99 : ds.low, ds.low = 99;
        /* ahead of the slowest by this many steps: ours reach them early by (lag of theirs behind us) + our
         * delay - the way, theirs reach us by - (that lag) + their delay - the way (the way the same) */
        int ahead = 0;
        for (int a = 0; a < 16; a++) {
            if (!ds_live(a) || !ds.m[a].delay_now || ds.m[a].our_slack > 90 || ds.m[a].slack_min > 90) continue;
            int x = ((ds.m[a].our_slack - ds.delay) - (ds.m[a].slack_min - ds.m[a].delay_now)) / 2;
            if (x > ahead) ahead = x;
        }
        if (ahead >= 2 && !ds.hold && ds.step >= ds.held_at) ds.hold = ahead > 4 ? 4 : ahead - 1, ds.held_at = ds.step + 3 * DS_TUNE;
        for (int a = 0; a < 16; a++) ds.m[a].slack_min = 999;
    }
    if (ds.step % 600 == 599) {
        plat_log("wm: ds step %u: input delay %.1f frames on average, now %d; waited %u frames, held back %u; ping %u ms\n", ds.step,
                 (float)ds.delay_sum / (float)ds.delay_n, ds.delay, ds.waits, ds.holds, wm_ping());
        ds.delay_sum = ds.delay_n = 0;
    }
    ds.step++;
    ds.once_taken = 0; /* the game clears its word now */
    c->r[0] = E_SUCCESS;
}

void HLE_WmEndDataSharing(Cpu *c) {
    u32 info = c->r[0];
    if (info) wr16(info + 0x80E, 0), wr16(info + 0x81C, 0);
    plat_log("wm: data sharing ends at step %u, waited %u frames\n", ds.step, ds.waits);
    ds.on = 0;
    if (role == 1) drop_ghosts();
    c->r[0] = E_SUCCESS;
}

/* --- the lobby: the DS's group ritual done for the player ------------------------------------
 * The game's group screens stay underneath (the PSP shows its own lobby panel, ui.c); the keys they
 * need come from here. A host makes the group (up wraps to CREATE GROUP, then NORMAL) and everyone
 * else joins the group it sees. Online the node names the host (the room's first player); nearby a
 * console listens a moment (its own length, from its id) and hosts if it hears no group. A quick
 * race starts by itself 10 s after the last player joined (at once with eight); in a friends' room
 * or nearby the host starts with A once a second player is in. B leaves (B until the game is back
 * at its main menu). From the game select on the players choose as on the DS. wm_auto_keys runs
 * once a frame on the keys the game will get; wm_lobby tells the panel where things are. */

static int lobby_mode(void) { /* 0 off, 1 quick race, 2 friends' room (node), 3 nearby */
    extern NetRoom g_net_room;
    if (!sys_status) return 0;
    int m = net_mode() ? net_mode() : net_failed() ? g_net_room.link : 0; /* failed: the panel says why */
    if (!m) return 0;
    if (m == NET_LOCAL) return 3;
    return g_net_room.want == NET_WANT_QUICK ? 1 : 2;
}

static int lobby_host(int mode, u32 now) {
    extern NetRoom g_net_room;
    if (mode != 3) return g_net_room.host;
    if (!qa.since) qa.since = now ? now : 1; /* nearby: listen first */
    int heard_any = 0;
    for (int i = 0; i < 8; i++) heard_any |= heard[i].seen && now - heard[i].seen < 90;
    if (heard_any || qa.yield) return 0; /* a group around (or one we gave way to): join it */
    return now - qa.since > 60 + (net_console_id() % 120); /* 1-3 s of silence: be the host */
}

void wm_lobby(WmLobby *l) {
    extern NetRoom g_net_room;
    memset(l, 0, sizeof *l);
    l->mode = lobby_mode();
    if (!l->mode) return;
    l->host = role == 1;
    l->rating = l->mode == 3 ? 0 : (int)g_net_room.rating;
    if (!net_ready()) {
        int st = plat_net_status(l->note, sizeof l->note);
        l->phase = st < 0 ? LOBBY_FAILED : LOBBY_CONNECTING;
        l->setup = st == -2;
        return;
    }
    if (qa.cancel) l->phase = LOBBY_LEAVING;
    else if (role == 0) l->phase = connect_blk ? LOBBY_JOINING : lobby_host(l->mode, g_frame) ? LOBBY_MAKING : LOBBY_FINDING;
    else if (role == 2) {
        l->phase = LOBBY_IN_GROUP;
        int n = 0;
        for (int i = 0; i < 8; i++)
            if (heard[i].seen && heard[i].node == links[0].node) {
                n = heard[i].frame[2];
                if (!(heard[i].frame[1] & ATTR_ENTRY)) l->phase = LOBBY_SETTING_UP; /* the host has cut off */
                int il = heard[i].frame[3];
                if (heard[i].len > 24 + il) l->countdown = heard[i].frame[24 + il]; /* the host's countdown */
            }
        l->players = n;
    } else {
        l->players = 1 + connected_count();
        l->phase = !pp.entry ? LOBBY_SETTING_UP : l->players < 2 ? LOBBY_WAITING : LOBBY_READY;
        if (l->mode == 1 && l->phase == LOBBY_READY) {
            l->countdown = (int)((lobby_left() + 59) / 60);
        }
        qa.count = l->countdown;
    }
    if (l->mode == 1 && (l->phase == LOBBY_READY || l->phase == LOBBY_IN_GROUP)) {
        l->votes = role == 1;
        for (int i = 0; role == 2 && i < 8; i++)
            l->votes |= vote.who[i].id == links[0].node && vote.who[i].seen && g_frame - vote.who[i].seen < 180;
        l->ready = vote.ready, l->waits = LOBBY_WAITS - vote.waits;
    }
}
/* once a frame on the quick race's lobby: this player's word to the others, and the host's clock */
static void lobby_vote_tick(void) {
    if (!role || connect_blk || lobby_mode() != 1 || (s16)rd16(0x021653BAu) != 6 || qa.done) return;
    if (g_frame % 30 == 0) {
        u8 f[4] = {AIR_LOBBY, 1, (u8)vote.ready, (u8)vote.waits};
        net_air_send(0, f, 4);
    }
    if (role != 1 || !pp.entry) return;
    u32 n = (u32)connected_count(), waits = (u32)vote.waits;
    int all = vote.ready;
    for (int a = 1; a < NLINK; a++) {
        if (!links[a].used) continue;
        all &= wm_member_ready(links[a].node);
        for (int i = 0; i < 8; i++)
            if (vote.who[i].id == links[a].node && vote.who[i].seen) waits += (u32)vote.who[i].waits;
    }
    if (n > qa.last_n && lobby_left() < LOBBY_START) vote.deadline = g_frame + LOBBY_START; /* someone came in */
    qa.last_n = n;
    if (waits > vote.waits_seen) {
        u32 left = lobby_left() + (waits - vote.waits_seen) * LOBBY_MORE;
        vote.deadline = g_frame + (left < LOBBY_MOST ? left : LOBBY_MOST);
    }
    vote.waits_seen = waits;
    if (n && (all || n >= 7) && lobby_left() > LOBBY_SOON) vote.deadline = g_frame + LOBBY_SOON;
}
static void lobby_vote_key(u32 edge) {
    WmLobby l;
    if (!(edge & 0x401)) return;
    wm_lobby(&l);
    if (!l.votes) return;
    if (edge & 1) vote.ready = !vote.ready;
    else if (l.waits > 0) vote.waits++, vote.ready = 0;
}

const char *wm_auto_banner(void) {
    WmLobby l;
    wm_lobby(&l);
    static const char *const say[] = {"", "CONNECTING", "NO CONNECTION", "FINDING THE GROUP", "MAKING A GROUP", "JOINING",
                                      "WAITING FOR RACERS", "READY", "IN THE GROUP", "SETTING UP", "LEAVING"};
    if (!l.mode) return 0;
    if (l.mode == 1 && l.phase == LOBBY_READY) {
        snprintf(qa.banner, sizeof qa.banner, "%d RACERS, START IN %d", l.players, l.countdown);
        return qa.banner;
    }
    return say[l.phase];
}

u32 wm_auto_keys(u32 k) {
    static u32 prev;
    static int leave_after_dialog;
    u32 edge = k & ~prev;
    prev = k;
    if (plat_net_dialog_up()) { /* the PSP's network dialog takes the keys itself */
        /* ...but its first phase (PPSSPP: "Obtaining IP address") lets ○ (Cancel) go by: a ○ pressed
         * while it is up still means LEAVE, done once the dialog has closed (audit: QUICK RACE's
         * ○ LEAVE lost three times) */
        if (edge & 2) leave_after_dialog = 1;
        return 0;
    }
    int mode = lobby_mode();
    if (leave_after_dialog) {
        leave_after_dialog = 0;
        if (mode && (s16)rd16(0x021653BAu) == 6) qa.cancel = 1;
    }
    {   /* back on the main menu from the wireless screens or an online race: the room is over, so a
         * new choice (nearby, quick, a key) starts afresh and the node frees the seat */
        static int was;
        int sc = (s16)rd16(0x021653BAu);
        if (sc == 0 && was != 0 && (net_mode() || net_failed())) {
            WLOG("wm: f%u back on the main menu, closing the online room\n", g_frame);
            net_stop();
            qa.cancel = 0, qa.yield = 0;
            mode = 0;
        }
        was = sc;
    }
    /* Until the network is up (connecting, or the NO CONNECTION card) the game's own wireless screens sit
     * under our lobby panel: the player's keys are not for them (START, the d-pad and × walked them off
     * their first screen, and the one ○ given through then backed out a level or came while a screen
     * was busy: audit, ○ LEAVE lost on NEARBY and QUICK RACE, t19 to t20c). ○ leaves as it does once
     * the network is up: B now and then until the game is off its wireless screens. */
    if (mode && (net_failed() || !net_ready())) {
        int sc6 = (s16)rd16(0x021653BAu) == 6;
        if (sc6 && (edge & 2)) qa.cancel = 1;
        if (qa.cancel && !sc6) qa.cancel = 0;
        if (qa.cancel) return g_frame % 40 < 4 ? 2u : 0u;
        return sc6 ? 0u : k;
    }
    if (!mode) {
        qa.cancel = 0, qa.yield = 0;
        return k;
    }
    u32 now = g_frame;
    int scene = (s16)rd16(0x021653BAu);
    if (wm_log > 1 && now % 120 == 0) {
        WmLobby lb;
        wm_lobby(&lb);
        WLOG("wm: lobby f%u mode %d scene %d role %d host %d step %d cancel %d done %d phase %d players %d entry %d\n", now, mode,
             scene, role, lobby_host(mode, now), qa.step, qa.cancel, qa.done, lb.phase, lb.players, pp.entry);
    }
    if (qa.cancel) { /* B now and then until the game has left its wireless screens */
        if (scene != 6) {
            qa.cancel = 0;
            return k;
        }
        return now % 40 < 4 ? 2u : 0u;
    }
    if (scene != 6 || qa.done) return k; /* game select, races: the players' own keys */
    if (edge & 2) { /* ○: leave */
        qa.cancel = 1;
        return 0;
    }
    if (role == 0) { /* the game's group list */
        if (lobby_host(mode, now)) {
            /* on the list (it scans): up (wraps to CREATE GROUP) and A; on the next screen (no
             * scanning) A for NORMAL; each press 4 frames after a pause, so the screens settle */
            int on_list = now - last_scan < 8;
            if (on_list) {
                if (qa.step != 1) qa.step = 1, qa.t = now + 40;
                if (now >= qa.t && now < qa.t + 4) return 0x40;
                if (now >= qa.t + 24 && now < qa.t + 28) return 1;
                if (now >= qa.t + 90) qa.t = now + 10; /* missed: again */
                return 0;
            }
            if (qa.step == 1) qa.step = 2, qa.t = now + 40;
            if (qa.step == 2 && now >= qa.t && now < qa.t + 4) return 1;
            if (qa.step == 2 && now >= qa.t + 120) qa.t = now; /* again */
            return 0;
        }
        int seen = 0;
        for (int i = 0; i < 8; i++) seen |= heard[i].seen && now - heard[i].seen < 90;
        if (connect_blk) return 0; /* joining */
        if (now - last_scan >= 60) return now % 40 < 4 ? 2u : 0u; /* off the list (the NORMAL screen): B back to it */
        return seen && now % 40 < 4 ? 1u : 0u; /* A on the first group of the list */
    }
    if (mode == 1) lobby_vote_key(edge);
    if (role == 2) return 0; /* in the host's group: the host goes on */
    u32 n = (u32)connected_count();
    if (!pp.entry) { /* cut off: the race is being set up */
        qa.done = 1;
        return k;
    }
    if (n == 0 && mode == 3) { /* nearby, two hosts at once: the one with the higher id gives way */
        for (int i = 0; i < 8; i++)
            if (heard[i].seen && now - heard[i].seen < 30 && heard[i].node < net_console_id()) {
                qa.yield = now;
                break;
            }
        if (qa.yield && now - qa.yield < 120) return (now - qa.yield) % 40 < 4 ? 2u : 0u; /* B, B: back to the list */
    }
    if (n == 0) return 0;
    if (mode != 1) return edge & 1 ? 1u : 0u; /* the host's A: CUT OFF */
    return lobby_left() == 0 && qa.last_n && now % 30 < 4 ? 1u : 0u;
}

u32 wm_ds_step(void) { return ds.on ? ds.step : 0; }
/* the racers of a network race (all of them people: the DS puts no CPU karts in one), 0 outside one */
int wm_is_host(void) { return role == 1; }
int wm_racers(void) { return ds.on ? __builtin_popcount(ds.members) : 0; }
