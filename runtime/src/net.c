/* The "air" the native WM service (wm.c) transmits in: frames between this console and the others
 * in its group. Two carriers: a lobby node (UDP, docs/net/PROTOCOL.md), where the node relays
 * frames inside a room, and a local link (PSP ad hoc), where frames go out as they are. The
 * platform supplies the datagram transport (plat_net_*); everything above it is shared. */
#include <string.h>
#include "rt.h"
#include "net.h"

enum { C_HELLO = 1, C_AIR, C_PING, C_LEAVE, C_RESULT };
enum { N_WELCOME = 0x81, N_AIR, N_PONG, N_ROSTER, N_ERROR };

static int mode;           /* NET_OFF, NET_NODE, NET_LOCAL */
static int failed;         /* the link asked for did not start */
static int joined;         /* node: WELCOME received */
static u32 my_id;          /* our id on the carrier (node: as the node confirmed) */
static u8 secret[16];
static u32 last_ping, last_hello;
NetRoom g_net_room;

static u32 fnv(const u8 *p, int n) {
    u32 h = 2166136261u;
    for (int i = 0; i < n; i++) h = (h ^ p[i]) * 16777619u;
    return h;
}

static void put32(u8 *p, u32 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24); }
static u32 get32(const u8 *p) { return p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24; }

static void hdr(u8 *p, int type) { p[0] = 'P'; p[1] = 'K'; p[2] = NET_VERSION; p[3] = (u8)type; }

/* the console's id: 24 bits from its secret, also the low half of its wireless MAC address */
u32 net_console_id(void) {
    static int have;
    if (!have) {
        plat_net_identity(secret);
        my_id = (fnv(secret, 16) & 0xFFFFFF) | 0x01000000;
        have = 1;
    }
    return my_id;
}

void net_mac(u8 mac[6]) {
    u32 id = net_console_id();
    mac[0] = 0x00, mac[1] = 0x09, mac[2] = 0xBF; /* Nintendo's prefix: the game may check it */
    mac[3] = (u8)(id >> 16), mac[4] = (u8)(id >> 8), mac[5] = (u8)id;
}

/* the player's name, UTF-16: the one in the game's save (NAME & EMBLEM changes it; the races show it), the
 * console's nickname while there is none (the lobby kept the old name: the player, 24.12.2026) */
void net_own_name(u8 out[20]) {
    extern const u8 *arm7_user_settings(void);
    memcpy(out, arm7_user_settings() + 6, 20);
    u32 sv = rd32(0x0217A9E8u), sb = (sv >> 22) == 8 ? rd32(sv) : 0;
    if ((sb >> 22) != 8 || !rd16(sb + 0x0C)) return;
    int end = 0;
    for (u32 i = 0; i < 10; i++) {
        u32 c = end ? 0 : rd16(sb + 0x0C + 2 * i);
        if (!c) end = 1;
        out[2 * i] = (u8)c, out[2 * i + 1] = (u8)(c >> 8);
    }
}

static void hello(void) {
    u8 p[4 + 45];
    hdr(p, C_HELLO);
    put32(p + 4, net_console_id());
    memcpy(p + 8, secret, 16);
    memset(p + 24, 0, 20);
    net_own_name(p + 24);
    p[44] = (u8)g_net_room.want;
    memcpy(p + 45, g_net_room.want_key, 4);
    p[45] = (u8)((p[45] & 15) | NET_GAME << 4); /* (a node that does not know of it takes the low half only) */
    plat_net_send(p, sizeof p);
    last_hello = g_frame;
}

int net_start(void) {
    if (mode) return mode;
    net_console_id();
    mode = plat_net_open(&g_net_room);
    failed = !mode && g_net_room.link;
    if (mode == NET_NODE) hello();
    if (mode == NET_LOCAL) joined = 0; /* once the link is up (net_poll) */
    if (mode) plat_log("net: %s, console %06X\n", mode == NET_NODE ? "lobby node" : "local link", my_id & 0xFFFFFF);
    return mode;
}

int net_ready(void) { return mode && joined; }
int net_mode(void) { return mode; }
int net_failed(void) { return !mode && failed; }

void net_air_send(u32 dst, const u8 *frame, int n) {
    if (!net_ready() || n > NET_AIR_MAX) return;
    u8 p[8 + NET_AIR_MAX + 4];
    if (mode == NET_NODE) {
        hdr(p, C_AIR);
        put32(p + 4, dst);
        memcpy(p + 8, frame, (size_t)n);
        plat_net_send(p, 8 + n);
    } else { /* local link: src and dst ids before the frame */
        hdr(p, N_AIR);
        put32(p + 4, my_id);
        put32(p + 8, dst);
        memcpy(p + 12, frame, (size_t)n);
        plat_net_send(p, 12 + n);
    }
}

void net_report_result(const u32 *ids, int n) {
    if (mode != NET_NODE || !joined || n < 2 || n > 8) return;
    u8 p[5 + 32];
    hdr(p, C_RESULT);
    p[4] = (u8)n;
    for (int i = 0; i < n; i++) put32(p + 5 + 4 * i, ids[i]);
    plat_net_send(p, 5 + 4 * n);
}

/* receive everything pending; air frames go to wm.c */
void net_poll(void) {
    if (!mode) return;
    if (mode == NET_LOCAL && !joined) { /* the local link (PSP ad hoc) is ready once the platform says so */
        char note[64];
        joined = plat_net_status(note, sizeof note) > 0;
    }
    if (mode == NET_NODE) {
        static int was_up;
        char note[64];
        int up = plat_net_status(note, sizeof note) > 0;
        /* no WELCOME for 6 s from a node that is up: the next node the platform knows, if any */
        static u32 asking_since;
        if (joined || !up) asking_since = 0;
        else if (!asking_since) asking_since = g_frame ? g_frame : 1;
        else if (g_frame - asking_since > 360 && plat_net_next_node()) asking_since = 0, was_up = 0, up = 0;
        if (!joined && ((up && !was_up) || g_frame - last_hello > 30)) hello(); /* at once when the link comes up */
        was_up = up;
        if (joined && g_frame - last_ping >= 60) {
            u8 p[8];
            hdr(p, C_PING);
            put32(p + 4, (u32)(plat_time_us() / 1000));
            plat_net_send(p, 8);
            last_ping = g_frame;
        }
    }
    u8 p[1500];
    int n;
    while ((n = plat_net_recv(p, sizeof p)) >= 0) {
        if (n < 4 || p[0] != 'P' || p[1] != 'K' || p[2] != NET_VERSION) continue;
        switch (p[3]) {
        case N_WELCOME:
            if (n >= 4 + 18) {
                my_id = get32(p + 4);
                memcpy(g_net_room.key, p + 8, 4);
                g_net_room.host = p[12];
                g_net_room.public_room = p[13];
                g_net_room.rating = p[14] | p[15] << 8;
                memcpy(g_net_room.player, p + 16, 8);
                joined = 1;
                plat_log("net: in room %c%c%c%c%s, rating %u\n", 'A' + g_net_room.key[0], 'A' + g_net_room.key[1],
                         'A' + g_net_room.key[2], 'A' + g_net_room.key[3], g_net_room.host ? " (host)" : "",
                         g_net_room.rating);
            }
            break;
        case N_AIR:
            if (mode == NET_NODE && n >= 8) wm_air_frame(get32(p + 4), p + 8, n - 8);
            if (mode == NET_LOCAL && n >= 12 && get32(p + 4) != my_id && (get32(p + 8) == 0 || get32(p + 8) == my_id))
                wm_air_frame(get32(p + 4), p + 12, n - 12);
            break;
        case N_PONG:
            if (n >= 8) { /* the least of the last four: one slow answer is not the link */
                static u32 last[4], k;
                last[k++ & 3] = (u32)(plat_time_us() / 1000) - get32(p + 4);
                u32 m = last[0];
                for (u32 i = 1; i < 4 && i < k; i++)
                    if (last[i] < m) m = last[i];
                g_net_room.rtt_ms = m;
            }
            break;
        case N_ROSTER:
            if (n >= 5) {
                int k = p[4] > 8 ? 8 : p[4];
                g_net_room.members = k;
                for (int i = 0; i < k && 5 + 26 * (i + 1) <= n; i++) {
                    const u8 *m = p + 5 + 26 * i;
                    g_net_room.member_id[i] = get32(m);
                    g_net_room.member_rating[i] = m[4] | m[5] << 8;
                    memcpy(g_net_room.member_name[i], m + 6, 20);
                }
            }
            break;
        case N_ERROR:
            plat_log("net: node error %u\n", n > 4 ? p[4] : 0);
            break;
        }
    }
}

void net_stop(void) {
    if (mode == NET_NODE && joined) {
        u8 p[4];
        hdr(p, C_LEAVE);
        plat_net_send(p, 4);
    }
    if (mode) plat_net_close();
    mode = joined = failed = 0;
}
