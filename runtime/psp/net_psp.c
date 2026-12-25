/* PSP datagram transport for the network carrier (runtime/src/net.c). The PSP's network libraries
 * live in net.prx (runtime/psp/net), loaded only when the player opens multiplayer: the EBOOT itself
 * imports nothing from them (on MK64 an EBOOT linked with -lpspnet did not start on the Go), and if
 * the module is missing or fails, single player is untouched.
 *
 * pk_net.txt next to the EBOOT (optional; lines key=value):
 *   link=adhoc            PSPs in the same room, no internet (default)
 *   link=node             online through a lobby node over the console's first Wi-Fi connection
 *   node=host[:port]      a node (several lines: tried in order; default the known ones)
 *   room=quick|new|ABCD   quick match, a new private room, or a room key (letters A-P)
 * Spaces around keys and values, "#" comments, a UTF-8 BOM and Windows line ends are all fine.
 * pk_nodes.txt next to the EBOOT (optional): more nodes, one a line, tried after pk_net.txt's own
 * (the game ships one; the community can hand around its own).
 * pk_id.bin next to the EBOOT: the console's 16-byte identity, made at boot in memory and written the
 * first time the player opens a network game. */
#include <pspkernel.h>
#include <pspsdk.h>
#include <psprtc.h>
#include <psputility.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"
#include "net.h"

#define OFFICIAL_NODE "176.12.78.36" /* the official node (the user's VPS; its domain replaces the IP when there is one) */
/* the nodes tried last, when neither pk_net.txt nor pk_nodes.txt names one (docs/net/NODES.md) */
static const char *const known_nodes[] = {OFFICIAL_NODE};
#define NODE_PLACEHOLDER "portablekart.example.net"   /* while OFFICIAL_NODE is this, there is none */

extern int pknet_start(int mode, const char *host, int port);
extern int pknet_state(void);
extern int pknet_send(const void *p, int n);
extern int pknet_recv(void *p, int max);
extern void pknet_stop(void);
static int link_kind; /* the link net.prx runs: NET_NODE, NET_LOCAL, 0 none */
static void stop_wait(void);
extern int pknet_note(char *out, int max);

const char *plat_game_dir(void);
int plat_game_file(const char *name);

/* what the player is shown on the NO CONNECTION card when the setup, not the network, is the cause */
static char cfg_note[64], fail_note[64];

static char *trim(char *t) {
    while (*t == ' ' || *t == '\t') t++;
    char *e = t + strlen(t);
    while (e > t && (e[-1] == ' ' || e[-1] == '\t')) *--e = 0;
    return t;
}

static u8 ident[16];
static int ident_new;
static int loaded, mode, last_state = -2;

static void save_identity(void) {
    if (!ident_new) return;
    char path[300];
    snprintf(path, sizeof path, "%s/pk_id.bin", plat_game_dir());
    SceUID fd = sceIoOpen(path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
    if (fd >= 0) {
        sceIoWrite(fd, ident, 16);
        sceIoClose(fd);
        ident_new = 0;
    }
}

void plat_net_identity(u8 secret[16]) {
    char path[300];
    snprintf(path, sizeof path, "%s/pk_id.bin", plat_game_dir());
    if (plat_game_file("pk_id.bin")) {
        SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0);
        int n = fd >= 0 ? sceIoRead(fd, ident, 16) : -1;
        if (fd >= 0) sceIoClose(fd);
        if (n == 16) {
            memcpy(secret, ident, 16);
            return;
        }
    }
    /* made now, kept in memory: this runs at boot (the firmware's MAC address comes from it), and a
     * write to ef0 there can block for ~30 s. It is written when the player first opens a network
     * game (plat_net_open, behind the CONNECTING card), never at boot */
    u64 tick = 0;
    sceRtcGetCurrentTick(&tick);
    u32 x = (u32)tick ^ (u32)(tick >> 32) ^ sceKernelGetSystemTimeLow();
    for (int i = 0; i < 16; i++) {
        x ^= x << 13, x ^= x >> 17, x ^= x << 5;
        ident[i] = (u8)(x >> 7);
    }
    ident_new = 1;
    memcpy(secret, ident, 16);
}

/* the nodes to try, in order: pk_net.txt's node= lines (several allowed), else known_nodes */
#define MAX_NODES 8
static char node_host[MAX_NODES][128];
static int node_port[MAX_NODES], n_nodes, node_at;
static void add_node(const char *v) {
    if (n_nodes == MAX_NODES) return;
    snprintf(node_host[n_nodes], sizeof node_host[0], "%s", v);
    node_port[n_nodes] = NET_PORT;
    char *c = strchr(node_host[n_nodes], ':');
    if (c) *c = 0, node_port[n_nodes] = atoi(c + 1);
    if (node_host[n_nodes][0]) n_nodes++;
}

/* pk_nodes.txt next to the EBOOT: the nodes the game ships with and anyone can replace, one
 * "host" or "host:port" a line ("#" comments, spaces, a BOM and Windows line ends are fine). A
 * community that keeps the game alive after the official node is gone hands this file around. */
static void read_node_list(void) {
    if (!plat_game_file("pk_nodes.txt")) return;
    char path[300], buf[2048];
    snprintf(path, sizeof path, "%s/pk_nodes.txt", plat_game_dir());
    SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0);
    if (fd < 0) return;
    int n = sceIoRead(fd, buf, sizeof buf - 1);
    sceIoClose(fd);
    if (n <= 0) return;
    buf[n] = 0;
    char *text = buf;
    if ((u8)text[0] == 0xEF && (u8)text[1] == 0xBB && (u8)text[2] == 0xBF) text += 3;
    for (char *line = strtok(text, "\r\n"); line; line = strtok(0, "\r\n")) {
        char *hash = strchr(line, '#');
        if (hash) *hash = 0;
        line = trim(line);
        if (!strncmp(line, "node=", 5)) line = trim(line + 5); /* (a pk_net.txt line pasted in works too) */
        if (*line) add_node(line);
    }
}

static void parse_config(char *buf, char *link, char *node, int *port, NetRoom *room);
static int read_config(char *link, char *node, int *port, NetRoom *room) {
    strcpy(link, "adhoc");
    n_nodes = node_at = 0;
    strcpy(node, OFFICIAL_NODE);
    *port = NET_PORT;
    room->want = NET_WANT_QUICK;
    if (!plat_game_file("pk_net.txt")) return 0;
    char path[300], buf[512];
    snprintf(path, sizeof path, "%s/pk_net.txt", plat_game_dir());
    SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0);
    if (fd < 0) return 0;
    int n = sceIoRead(fd, buf, sizeof buf - 1);
    sceIoClose(fd);
    if (n <= 0) return 0;
    buf[n] = 0;
    parse_config(buf, link, node, port, room);
    return 1;
}

/* pk_net.txt's text (changed in place) */
static void parse_config(char *buf, char *link, char *node, int *port, NetRoom *room) {
    char *text = buf;
    if ((u8)text[0] == 0xEF && (u8)text[1] == 0xBB && (u8)text[2] == 0xBF) text += 3; /* Notepad's BOM */
    for (char *line = strtok(text, "\r\n"); line; line = strtok(0, "\r\n")) {
        char *hash = strchr(line, '#');
        if (hash) *hash = 0;
        line = trim(line);
        if (!*line) continue;
        char *eq = strchr(line, '=');
        if (!eq) {
            if (!cfg_note[0]) snprintf(cfg_note, sizeof cfg_note, "PK_NET.TXT: UNKNOWN LINE %.20s", line);
            continue;
        }
        *eq = 0;
        const char *k = trim(line), *v = trim(eq + 1);
        if (strcmp(k, "link") && strcmp(k, "node") && strcmp(k, "room")) {
            if (!cfg_note[0]) snprintf(cfg_note, sizeof cfg_note, "PK_NET.TXT: UNKNOWN LINE %.20s", k);
            continue;
        }
        if (!strcmp(k, "link")) snprintf(link, 16, "%s", v);
        else if (!strcmp(k, "node")) add_node(v);
        else if (!strcmp(k, "room")) {
            if (!strcmp(v, "new")) room->want = NET_WANT_CREATE;
            else if (!strcmp(v, "quick")) room->want = NET_WANT_QUICK;
            else if (strlen(v) == 4) {
                int ok = 1;
                for (int i = 0; i < 4; i++) {
                    char ch = v[i];
                    if (ch >= 'a' && ch <= 'p') ch -= 32;
                    ok &= ch >= 'A' && ch <= 'P';
                    room->want_key[i] = (u8)(ch - 'A');
                }
                if (ok) room->want = NET_WANT_KEY;
                else if (!cfg_note[0]) snprintf(cfg_note, sizeof cfg_note, "PK_NET.TXT: ROOM %.4s IS NOT A KEY", v);
            } else if (!cfg_note[0]) snprintf(cfg_note, sizeof cfg_note, "PK_NET.TXT: ROOM %.12s IS NOT A KEY", v);
        }
    }
}

int plat_net_available(void) { return plat_game_file("net.prx"); }

/* the player's choice on the multiplayer panel (ui.c), over pk_net.txt */
static int chosen = -1, chosen_want;
static u8 chosen_key[4];
void plat_net_choose(int online, int want, const u8 key[4]) {
    chosen = online, chosen_want = want;
    memcpy(chosen_key, key, 4);
}

int plat_net_open(NetRoom *room) {
    if (!plat_net_available()) {
        plat_log("net: no net.prx, multiplayer stays off\n");
        return NET_OFF;
    }
    save_identity(); /* a new console's identity, kept from now on (once) */
    if (!loaded) {
        char path[300];
        snprintf(path, sizeof path, "%s/net.prx", plat_game_dir());
        SceUID m = pspSdkLoadStartModule(path, PSP_MEMORY_PARTITION_USER);
        if (m < 0) {
            plat_log("net: loading net.prx: %08X\n", (u32)m);
            return NET_OFF;
        }
        loaded = 1;
    }
    char link[16], node[128];
    int port;
    cfg_note[0] = fail_note[0] = 0;
    read_config(link, node, &port, room); /* reads only: pk_net.txt */
    read_node_list(); /* pk_nodes.txt: the community's list, after the player's own node= lines */
    if (!n_nodes)
        for (u32 i = 0; i < sizeof known_nodes / sizeof *known_nodes; i++) add_node(known_nodes[i]);
    snprintf(node, sizeof node, "%s", node_host[0]), port = node_port[0];
    if (chosen >= 0) {
        strcpy(link, chosen ? "node" : "adhoc");
        room->want = chosen_want;
        memcpy(room->want_key, chosen_key, 4);
    }
    mode = strcmp(link, "node") ? NET_LOCAL : NET_NODE;
    room->link = mode;
    if (mode == NET_NODE && !strcmp(node, NODE_PLACEHOLDER)) { /* no node named anywhere yet */
        snprintf(fail_note, sizeof fail_note, "ONLINE NEEDS A SERVER: SEE README");
        plat_log("net: no node set up (pk_net.txt node=...)\n");
        return NET_OFF;
    }
    /* online: the PSP's own network dialog picks and connects the access point (net_dialog_frame);
     * the switch file mkds_net_quiet: the first saved connection, without a dialog, as before */
    int ap = plat_game_file("mkds_net_quiet") ? 0 : 0x1000;
    stop_wait(); /* (the ad hoc link left a moment ago still ending) */
    if (link_kind && link_kind != mode) pknet_stop();
    link_kind = mode;
    int r = mode == NET_NODE ? pknet_start(1 | ap, node, port) : pknet_start(2, "MKDSPK00", 1);
    plat_log("net: %s%s%s: start %d\n", mode == NET_NODE ? "node " : "ad hoc", mode == NET_NODE ? node : "",
             mode == NET_NODE ? "" : "", r);
    if (r < 0 && !fail_note[0]) snprintf(fail_note, sizeof fail_note, "%s", mode == NET_LOCAL ? "NO WIRELESS" : "CHECK THE WI-FI SETTINGS");
    return r < 0 ? NET_OFF : mode;
}

static void note_state(void) {
    int st = pknet_state();
    if (st == last_state) return;
    last_state = st;
    char note[128];
    pknet_note(note, sizeof note);
    plat_log("net: %s (%d)\n", note, st);
}

static void note_state(void);
/* the PSP's network dialog (sceUtilityNetconf): opened when net.prx waits for the access point
 * (pknet_state 3), run each frame by main.c after the GE list, its answer given back to net.prx */
static pspUtilityNetconfData nc_data;
static int nc_state; /* 0 closed, 1 visible, 2 closing */
int plat_net_dialog_up(void) { return nc_state != 0; }
void net_dialog_frame(void) {
    if (!loaded) return;
    if (nc_state == 0) {
        static int answered; /* (until net.prx has taken the answer: no second dialog) */
        if (pknet_state() != 3) { answered = 0; return; }
        if (answered) return;
        answered = 1;
        memset(&nc_data, 0, sizeof nc_data);
        nc_data.base.size = sizeof nc_data;
        sceUtilityGetSystemParamInt(PSP_SYSTEMPARAM_ID_INT_LANGUAGE, &nc_data.base.language);
        sceUtilityGetSystemParamInt(PSP_SYSTEMPARAM_ID_INT_BUTTON_SWAP, &nc_data.base.buttonSwap);
        nc_data.base.graphicsThread = 17, nc_data.base.accessThread = 19;
        nc_data.base.fontThread = 18, nc_data.base.soundThread = 16;
        nc_data.action = PSP_NETCONF_ACTION_CONNECTAP;
        int r = sceUtilityNetconfInitStart(&nc_data);
        plat_log("net: network dialog: %08X\n", (u32)r);
        if (r >= 0) nc_state = 1;
        else pknet_start(1 | 0x400, node_host[node_at], node_port[node_at]); /* no dialog: quietly, as before */
        return;
    }
    switch (sceUtilityNetconfGetStatus()) {
    case PSP_UTILITY_DIALOG_VISIBLE: sceUtilityNetconfUpdate(1); break;
    case PSP_UTILITY_DIALOG_QUIT: sceUtilityNetconfShutdownStart(); nc_state = 2; break;
    case PSP_UTILITY_DIALOG_NONE:
        if (nc_state == 2) {
            nc_state = 0;
            plat_log("net: network dialog result %d\n", nc_data.base.result);
            pknet_start(1 | (nc_data.base.result == 0 ? 0x200 : 0x800), node_host[node_at], node_port[node_at]);
        }
        break;
    default: break;
    }
}

int plat_net_status(char *note, int max) {
    if (fail_note[0]) {
        snprintf(note, (size_t)max, "%s", fail_note);
        return -2;
    }
    if (!loaded) {
        snprintf(note, (size_t)max, "NO NETWORK MODULE");
        return -1;
    }
    note_state();
    int st = pknet_note(note, max);
    if (st < 0 && cfg_note[0]) { /* a failure, and the file had a line we did not take: say so */
        snprintf(note, (size_t)max, "%s", cfg_note);
        return -2;
    }
    return st == 2 ? 1 : st < 0 ? -1 : 0;
}

int plat_net_send(const u8 *p, int n) {
    if (!loaded) return -1;
    note_state();
    return pknet_send(p, n);
}

int plat_net_recv(u8 *p, int max) {
    if (!loaded) return -1;
    int n = pknet_recv(p, max);
    static char said[200];
    char note[200];
    pknet_note(note, sizeof note);
    if (!strncmp(note, "way: ", 5) && strcmp(note, said)) /* (net.c tell) */
        strcpy(said, note), plat_log("net: %s\n", note);
    return n;
}

/* leaving a room keeps the PSP's online connection up (no second network dialog when the player goes
 * online again); plat_net_open restarts it only for the other kind of link (link_kind). The ad hoc link
 * is stopped as the player leaves, off the game's thread: stopped from plat_net_open, the next QUICK
 * RACE froze the game while it ended (PPSSPP: ~15 s on a group still forming, ~1.6 s on one formed; the
 * ○ pressed then was lost, audit t21) */
static SceUID stop_thread = -1;
static int stop_run(SceSize args, void *argp) {
    pknet_stop();
    return 0;
}
static void stop_wait(void) {
    if (stop_thread < 0) return;
    sceKernelWaitThreadEnd(stop_thread, 0);
    sceKernelDeleteThread(stop_thread);
    stop_thread = -1;
}
void plat_net_close(void) {
    if (!loaded || link_kind != NET_LOCAL) return;
    stop_wait();
    link_kind = 0;
    stop_thread = sceKernelCreateThread("pknet_stop", stop_run, 0x30, 0x4000, PSP_THREAD_ATTR_USER, 0);
    if (stop_thread >= 0 && sceKernelStartThread(stop_thread, 0, 0) >= 0) return;
    if (stop_thread >= 0) sceKernelDeleteThread(stop_thread);
    stop_thread = -1;
    pknet_stop();
}

/* the node did not answer (net.c, no WELCOME for a while): the next one in the list; 0 when none */
int plat_net_next_node(void) {
    if (!loaded || n_nodes < 2) return 0;
    if (pknet_state() != 2) pknet_stop(); /* the link itself did not come up: start it again; else only the address */
    node_at = (node_at + 1) % n_nodes;
    int r = pknet_start(1, node_host[node_at], node_port[node_at]);
    plat_log("net: no answer, trying node %s:%d (%d of %d): start %d\n", node_host[node_at], node_port[node_at], node_at + 1, n_nodes, r);
    return r >= 0;
}
