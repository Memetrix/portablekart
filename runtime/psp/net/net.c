/* net.prx: datagrams for the multiplayer carrier (runtime/src/net.c), over the PSP's Wi-Fi to a lobby
 * node (UDP) or over ad hoc (PDP broadcast in an ad hoc group). Everything slow (loading the network
 * modules, joining the access point or the ad hoc group) runs in this module's own thread; the game
 * polls pknet_state and sends and receives without blocking. */
#include <pspkernel.h>
#include <pspnet.h>
#include <pspnet_adhoc.h>
#include <pspnet_adhocctl.h>
#include <pspnet_apctl.h>
#include <pspnet_inet.h>
#include <pspnet_resolver.h>
#include <psputility.h>
#include <psppower.h>
#include <netinet/in.h>
#include <arpa/inet.h>

PSP_MODULE_INFO("MkdsNet", 0, 1, 0);

enum { ST_IDLE = 0, ST_CONNECTING = 1, ST_READY = 2, ST_FAILED = -1, ST_NEED_AP = 3 };
/* pknet_start's mode bits for the access point (online): 0x1000 the game shows the PSP's own network
 * dialog (it connects; ST_NEED_AP until the game answers), then pknet_start(MODE_NODE | answer):
 * 0x200 connected by the dialog, 0x400 no dialog (connect quietly to the first connection), 0x800
 * cancelled by the player */
enum { AP_DIALOG = 0x1000, AP_DONE = 0x200, AP_QUIET = 0x400, AP_CANCEL = 0x800 };
static int ap_dialog;
static volatile int ap_answer;
enum { MODE_NODE = 1, MODE_ADHOC = 2 };

static volatile int state;
static volatile int stop_req; /* pknet_stop: the starting thread gives up at its next wait, so stop never waits out a 20 s loop */
static int mode;
static char host[128], group[9];
static int port;
static int sock = -1, pdp = -1;
static struct sockaddr_in peer;
static char note[200];
static SceUID thread = -1;
static int loaded_common, loaded_inet, loaded_adhoc, net_inited, inet_inited, apctl_inited, adhoc_inited, ctl_inited;

/* no libc in this module: a few helpers of its own */
static void zero(void *p, int n) { for (int i = 0; i < n; i++) ((char *)p)[i] = 0; }
static void copy(void *d, const void *s, int n) { for (int i = 0; i < n; i++) ((char *)d)[i] = ((const char *)s)[i]; }
static void scopy(char *d, const char *s, int max) {
    int i = 0;
    for (; i < max - 1 && s[i]; i++) d[i] = s[i];
    d[i] = 0;
}

/* the note for the log: fmt with one %08X or %d replaced by v */
static void say(const char *fmt, int v) {
    int o = 0;
    for (const char *f = fmt; *f && o < (int)sizeof note - 12; f++) {
        if (f[0] == '%' && (f[1] == '0' || f[1] == 'd')) {
            if (f[1] == 'd') {
                char t[12];
                int n = 0, neg = v < 0;
                unsigned u = neg ? (unsigned)-v : (unsigned)v;
                do t[n++] = (char)('0' + u % 10), u /= 10; while (u);
                if (neg) note[o++] = '-';
                while (n) note[o++] = t[--n];
                f += 1;
            } else {
                for (int k = 7; k >= 0; k--) note[o++] = "0123456789ABCDEF"[((unsigned)v >> (k * 4)) & 15];
                f += 3;
            }
        } else {
            note[o++] = *f;
        }
    }
    note[o] = 0;
}

static int set_peer(void);
static int quiet, n_got, last_err;
static void open_socket(void);
static void find_self(void);
static int n_nudge;
enum { LOADED = (int)0x80110802 }; /* the module is in already (a try that failed leaves it: the next said NO CONNECTION at once, 24.12.2026) */
static int start_node(void) {
    int r;
    if ((r = sceUtilityLoadNetModule(PSP_NET_MODULE_COMMON)) < 0 && r != LOADED) return say("load net common: %08X", r), -1;
    loaded_common = 1;
    if ((r = sceUtilityLoadNetModule(PSP_NET_MODULE_INET)) < 0 && r != LOADED) return say("load inet: %08X", r), -1;
    loaded_inet = 1;
    if ((r = sceNetInit(128 * 1024, 42, 4 * 1024, 42, 4 * 1024)) < 0) return say("sceNetInit: %08X", r), -1;
    net_inited = 1;
    if ((r = sceNetInetInit()) < 0) return say("sceNetInetInit: %08X", r), -1;
    inet_inited = 1;
    if ((r = sceNetApctlInit(0x8000, 48)) < 0) return say("sceNetApctlInit: %08X", r), -1;
    apctl_inited = 1;
    int quietly = 1; /* (it was called quiet, over the count below: that was never cleared, so after one failure every try ended at once) */
    if (ap_dialog) { /* the game shows the network dialog, which connects (or the player cancels) */
        ap_answer = 0;
        say("choosing a connection", 0);
        state = ST_NEED_AP;
        while (!ap_answer && !stop_req) sceKernelDelayThread(20 * 1000);
        state = ST_CONNECTING;
        if (ap_answer & AP_CANCEL) return say("connection cancelled", 0), -1;
        quietly = (ap_answer & AP_QUIET) != 0;
    }
    if (quietly && (r = sceNetApctlConnect(1)) < 0) return say("no Wi-Fi connection set up (%08X)", r), -1;
    int st = 0, prev = -1;
    for (int t = 0; t < 600 && !stop_req; t++) { /* 30 s */
        if (sceNetApctlGetState(&st) < 0) break;
        if (st == 4) break; /* got an IP address */
        if (prev > 0 && st == 0) return say("the access point refused (state %d)", prev), -1;
        prev = st;
        sceKernelDelayThread(50 * 1000);
    }
    if (st != 4) return say("no access point in 30 s (state %d)", st), -1;
    if (set_peer() < 0) return -1;
    quiet = n_got = n_nudge = 0;
    find_self();
    open_socket();
    if (sock < 0) return say("socket: %08X", last_err), -1;
    return 0;
}

/* the node's address from host and port (a name is looked up) */
static int set_peer(void) {
    int r;
    zero(&peer, sizeof peer);
    peer.sin_len = sizeof peer;
    peer.sin_family = AF_INET;
    peer.sin_port = htons((unsigned short)port);
    if (sceNetInetInetAton(host, &peer.sin_addr) == 0) {
        char buf[1024];
        int rid;
        if (sceNetResolverInit() < 0 || sceNetResolverCreate(&rid, buf, sizeof buf) < 0) return say("resolver: %d", 0), -1;
        r = sceNetResolverStartNtoA(rid, host, &peer.sin_addr, 2, 3);
        sceNetResolverDelete(rid);
        if (r < 0) return say("cannot find the node's address (%08X)", r), -1;
    }
    return 0;
}

static int start_adhoc(void) {
    int r;
    if ((r = sceUtilityLoadNetModule(PSP_NET_MODULE_COMMON)) < 0 && r != LOADED) return say("load net common: %08X", r), -1;
    loaded_common = 1;
    if ((r = sceUtilityLoadNetModule(PSP_NET_MODULE_ADHOC)) < 0 && r != LOADED) return say("load ad hoc: %08X", r), -1;
    loaded_adhoc = 1;
    if ((r = sceNetInit(128 * 1024, 42, 4 * 1024, 42, 4 * 1024)) < 0) return say("sceNetInit: %08X", r), -1;
    net_inited = 1;
    if ((r = sceNetAdhocInit()) < 0) return say("sceNetAdhocInit: %08X", r), -1;
    adhoc_inited = 1;
    struct productStruct product;
    product.unknown = 0;
    copy(product.product, "MKDSPK001", 9);
    if ((r = sceNetAdhocctlInit(0x2000, 0x20, &product)) < 0) return say("sceNetAdhocctlInit: %08X", r), -1;
    ctl_inited = 1;
    /* busy (0x80410B10) while the control library is still starting: try again for 10 s */
    for (int t = 0; (r = sceNetAdhocctlConnect(group)) < 0 && t < 50 && !stop_req; t++) sceKernelDelayThread(200 * 1000);
    if (r < 0) return say("ad hoc group: %08X", r), -1;
    int ev = 0;
    for (int t = 0; t < 400 && !stop_req; t++) { /* 20 s */
        if (sceNetAdhocctlGetState(&ev) >= 0 && ev == 1) break;
        sceKernelDelayThread(50 * 1000);
    }
    if (ev != 1) return say("ad hoc group did not form (%d)", ev), -1;
    unsigned char mac[6];
    sceNetGetLocalEtherAddr(mac);
    pdp = sceNetAdhocPdpCreate(mac, (unsigned short)port, 0x4000, 0);
    if (pdp < 0) return say("ad hoc socket: %08X", pdp), -1;
    return 0;
}

static int run(SceSize args, void *argp) {
    int r = mode == MODE_NODE ? start_node() : start_adhoc();
    if (r == 0) say("ready", 0);
    state = r == 0 ? ST_READY : ST_FAILED;
    return 0;
}

/* mode 1: node at host:port; mode 2: ad hoc group name (8 characters), port */
/* another node on the link that is up (the game's fallback to the next node): only its address changes */
static int run_retarget(SceSize args, void *argp) {
    int r = set_peer();
    if (r == 0) say("ready", 0);
    state = r == 0 ? ST_READY : ST_FAILED;
    return 0;
}

void pknet_stop(void);
int pknet_start(int m, const char *h, int p) {
    if (state == ST_NEED_AP && (m & (AP_DONE | AP_QUIET | AP_CANCEL))) { /* the dialog's answer */
        ap_answer = m & (AP_DONE | AP_QUIET | AP_CANCEL);
        state = ST_CONNECTING; /* at once: the game must not see the dialog wanted again */
        return 0;
    }
    if (state == ST_READY && mode == MODE_NODE && (m & 0xFF) == MODE_NODE) {
        scopy(host, h, sizeof host);
        port = p;
        state = ST_CONNECTING;
        say("connecting", 0);
        SceUID t = sceKernelCreateThread("pknet_to", run_retarget, 0x30, 0x4000, PSP_THREAD_ATTR_USER, 0);
        if (t < 0 || sceKernelStartThread(t, 0, 0) < 0) return state = ST_FAILED, -1;
        return 0;
    }
    if (state == ST_CONNECTING || state == ST_READY || state == ST_NEED_AP) return 0;
    if (state == ST_FAILED) pknet_stop(); /* what the failed try left up would refuse the next one */
    ap_dialog = (m & AP_DIALOG) != 0;
    mode = m & 0xFF;
    port = p;
    if (mode == MODE_NODE) {
        scopy(host, h, sizeof host);
    } else {
        zero(group, sizeof group);
        scopy(group, h, 9);
    }
    state = ST_CONNECTING;
    say("connecting", 0);
    thread = sceKernelCreateThread("pknet", run, 0x30, 0x4000, PSP_THREAD_ATTR_USER, 0);
    if (thread < 0 || sceKernelStartThread(thread, 0, 0) < 0) {
        state = ST_FAILED;
        say("thread: %08X", thread);
        return -1;
    }
    return 0;
}

int pknet_state(void) { return state; }

int pknet_note(char *out, int max) {
    scopy(out, note, max);
    return state;
}

/* no word from the node for 25 s (the game asks once a frame): failed */
enum { GIVE_UP = 1500 };
static int quiet, n_sent, n_bad, n_got, last_err, send_err;

static void open_socket(void) {
    int on = 1;
    if (sock >= 0) sceNetInetClose(sock), sock = -1;
    n_sent = n_bad = last_err = send_err = 0;
    sock = sceNetInetSocket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) { last_err = sceNetInetGetErrno(); return; }
    sceNetInetSetsockopt(sock, SOL_SOCKET, SO_NONBLOCK, &on, sizeof on);
}
static int put_num(int o, const char *name, int v) {
    char d[12];
    int k = 0;
    while (*name && o < (int)sizeof note - 14) note[o++] = *name++;
    unsigned u = v < 0 ? (note[o++] = '-', (unsigned)-v) : (unsigned)v;
    do d[k++] = (char)('0' + u % 10); while (u /= 10);
    while (k) note[o++] = d[--k];
    return o;
}
static void tell(void) {
    int o = put_num(0, "way: sent ", n_sent);
    o = put_num(o, " bad ", n_bad), o = put_num(o, " err ", send_err);
    o = put_num(o, " got ", n_got), o = put_num(o, " err ", last_err), o = put_num(o, " nudged ", n_nudge);
    note[o] = 0;
}

/* Another device in the home can have the PSP's address (24.12.2026: a smart plug): the router then sends the answers
 * to whichever of the two it heard last, and the game hears nothing. A packet to an address of the home network that
 * the PSP does not know makes it ask for it aloud (ARP), its own address and hardware address with it, and the router
 * and everyone else correct their tables by that. So: after a second and a half of silence one a second, each to another. */
static unsigned self_ip; /* as it is in memory: the last byte on top */
static unsigned heard_at, nudged_at;
static int nudge_sock = -1;
static void find_self(void) {
    union SceNetApctlInfo i;
    struct in_addr a;
    self_ip = 0, heard_at = nudged_at = sceKernelGetSystemTimeLow();
    if (sceNetApctlGetInfo(PSP_NET_APCTL_INFO_IP, &i) >= 0 && sceNetInetInetAton(i.ip, &a)) self_ip = a.s_addr;
}
static void nudge(void) {
    unsigned now = sceKernelGetSystemTimeLow();
    if (!self_ip || now - heard_at < 1500 * 1000 || now - nudged_at < 1000 * 1000) return;
    nudged_at = now;
    if (nudge_sock < 0) {
        int on = 1;
        nudge_sock = sceNetInetSocket(AF_INET, SOCK_DGRAM, 0);
        if (nudge_sock < 0) return;
        sceNetInetSetsockopt(nudge_sock, SOL_SOCKET, SO_NONBLOCK, &on, sizeof on);
    }
    unsigned last = 200 + n_nudge % 54;
    if (last == self_ip >> 24) last = 254;
    struct sockaddr_in to;
    zero(&to, sizeof to);
    to.sin_len = sizeof to, to.sin_family = AF_INET, to.sin_port = htons(9);
    to.sin_addr.s_addr = (self_ip & 0xFFFFFF) | last << 24;
    sceNetInetSendto(nudge_sock, "", 1, 0, (struct sockaddr *)&to, sizeof to);
    n_nudge++;
}

int pknet_send(const void *p, int n) {
    if (state != ST_READY) return -1;
    if (mode == MODE_NODE) {
        int r = (int)sceNetInetSendto(sock, p, (size_t)n, 0, (struct sockaddr *)&peer, sizeof peer);
        if (r == n) n_sent++;
        else n_bad++, send_err = sceNetInetGetErrno();
        return r;
    }
    static unsigned char bcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    return sceNetAdhocPdpSend(pdp, bcast, (unsigned short)port, (void *)p, (unsigned int)n, 0, 1);
}

/* called until it has nothing more, so at least once a frame */
int pknet_recv(void *p, int max) {
    if (state != ST_READY) return -1;
    if (mode == MODE_NODE) {
        struct sockaddr_in from;
        socklen_t fl = sizeof from;
        int n = (int)sceNetInetRecvfrom(sock, p, (size_t)max, 0, (struct sockaddr *)&from, &fl);
        if (n > 0) {
            unsigned now = sceKernelGetSystemTimeLow();
            int back = now - heard_at > 2500 * 1000;
            heard_at = now;
            if (!n_got++ || back) tell();
            return n;
        }
        last_err = sceNetInetGetErrno();
        nudge();
        if (n_got) return -1;
        if (++quiet >= GIVE_UP) return say("THE SERVER DOES NOT ANSWER", 0), state = ST_FAILED, -1;
        if (quiet % 300 == 0) tell();
        return -1;
    }
    unsigned char mac[6];
    unsigned short sport;
    int len = max;
    int r = sceNetAdhocPdpRecv(pdp, mac, &sport, p, &len, 0, 1);
    return r >= 0 && len > 0 ? len : -1;
}

void pknet_stop(void) {
    if (state == ST_NEED_AP) ap_answer = AP_CANCEL; /* (the thread waits for the dialog's answer) */
    stop_req = 1;
    if ((state == ST_CONNECTING || state == ST_NEED_AP) && thread >= 0) sceKernelWaitThreadEnd(thread, 0);
    if (thread >= 0) sceKernelDeleteThread(thread), thread = -1;
    if (sock >= 0) sceNetInetClose(sock), sock = -1;
    if (nudge_sock >= 0) sceNetInetClose(nudge_sock), nudge_sock = -1;
    if (pdp >= 0) sceNetAdhocPdpDelete(pdp, 0), pdp = -1;
    if (ctl_inited) sceNetAdhocctlDisconnect(), sceNetAdhocctlTerm(), ctl_inited = 0;
    if (adhoc_inited) sceNetAdhocTerm(), adhoc_inited = 0;
    if (apctl_inited) sceNetApctlDisconnect(), sceNetApctlTerm(), apctl_inited = 0;
    if (inet_inited) sceNetInetTerm(), inet_inited = 0;
    if (net_inited) sceNetTerm(), net_inited = 0;
    if (loaded_adhoc) sceUtilityUnloadNetModule(PSP_NET_MODULE_ADHOC), loaded_adhoc = 0;
    if (loaded_inet) sceUtilityUnloadNetModule(PSP_NET_MODULE_INET), loaded_inet = 0;
    if (loaded_common) sceUtilityUnloadNetModule(PSP_NET_MODULE_COMMON), loaded_common = 0;
    state = ST_IDLE;
    stop_req = 0;
}

int module_start(SceSize args, void *argp) { return 0; }
int module_stop(SceSize args, void *argp) {
    pknet_stop();
    return 0;
}
