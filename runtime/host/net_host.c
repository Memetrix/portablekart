/* Host datagram transport for the network carrier (runtime/src/net.c).
 *   MKDS_NET=host[:port]  a lobby node (server/pknode.py), MKDS_ROOM=ABCD | quick | new
 *   MKDS_NET=local        LAN broadcast on UDP 31416, like PSP ad hoc (several copies on one Mac work)
 *   MKDS_ID=file          the console's identity (default pk_id.bin; give each copy its own) */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include "rt.h"
#include "net.h"

static int sock = -1;
static struct sockaddr_in peer;

void plat_net_identity(u8 secret[16]) {
    const char *path = getenv("MKDS_ID") ? getenv("MKDS_ID") : "pk_id.bin";
    FILE *f = fopen(path, "rb");
    if (f && fread(secret, 1, 16, f) == 16) {
        fclose(f);
        return;
    }
    if (f) fclose(f);
    FILE *r = fopen("/dev/urandom", "rb");
    if (!r || fread(secret, 1, 16, r) != 16) plat_fatal("no /dev/urandom");
    fclose(r);
    f = fopen(path, "wb");
    if (f) {
        fwrite(secret, 1, 16, f);
        fclose(f);
    }
}

static int letter_key(const char *s, u8 key[4]) {
    for (int i = 0; i < 4; i++) {
        char ch = s[i];
        if (ch >= 'a' && ch <= 'p') ch -= 32;
        if (ch < 'A' || ch > 'P') return 0;
        key[i] = (u8)(ch - 'A');
    }
    return s[4] == 0;
}

int plat_net_open(NetRoom *room) {
    const char *net = getenv("MKDS_NET");
    if (!net || !*net) return NET_OFF;
    sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) return NET_OFF;
    fcntl(sock, F_SETFL, O_NONBLOCK);
    memset(&peer, 0, sizeof peer);
    peer.sin_family = AF_INET;
    if (!strcmp(net, "local")) {
        int one = 1;
        setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        setsockopt(sock, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
        setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &one, sizeof one);
        struct sockaddr_in me = {0};
        me.sin_family = AF_INET;
        me.sin_port = htons(NET_PORT + 1);
        me.sin_addr.s_addr = htonl(INADDR_ANY);
        if (bind(sock, (struct sockaddr *)&me, sizeof me) < 0) {
            perror("net: bind");
            return NET_OFF;
        }
        peer.sin_port = htons(NET_PORT + 1);
        peer.sin_addr.s_addr = htonl(INADDR_BROADCAST);
        return NET_LOCAL;
    }
    char host[256];
    int port = NET_PORT;
    snprintf(host, sizeof host, "%s", net);
    char *c = strrchr(host, ':');
    if (c) *c = 0, port = atoi(c + 1);
    struct addrinfo hints = {0}, *ai = 0;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    if (getaddrinfo(host, 0, &hints, &ai) || !ai) {
        plat_log("net: cannot resolve %s\n", host);
        return NET_OFF;
    }
    peer = *(struct sockaddr_in *)ai->ai_addr;
    peer.sin_port = htons((u16)port);
    freeaddrinfo(ai);
    const char *r = getenv("MKDS_ROOM");
    room->want = NET_WANT_QUICK;
    if (r && !strcmp(r, "new")) room->want = NET_WANT_CREATE;
    else if (r && letter_key(r, room->want_key)) room->want = NET_WANT_KEY;
    return NET_NODE;
}

int plat_net_send(const u8 *p, int n) {
    if (sock < 0) return -1;
    return (int)sendto(sock, p, (size_t)n, 0, (struct sockaddr *)&peer, sizeof peer);
}

int plat_net_recv(u8 *p, int max) {
    if (sock < 0) return -1;
    ssize_t n = recv(sock, p, (size_t)max, 0);
    return n < 0 ? -1 : (int)n;
}

int plat_net_status(char *note, int max) {
    if (max > 0) note[0] = 0;
    return sock >= 0 ? 1 : -1;
}

void plat_net_close(void) {
    if (sock >= 0) close(sock);
    sock = -1;
}

/* A networked host copy takes its own nickname (MKDS_NAME, else the Mac's user name) instead of the
 * reference emulator's profile, which other players would see; runs without MKDS_NET keep that
 * profile for comparisons with the reference. */
void plat_user_profile(u8 *u) {
    if (!getenv("MKDS_NET")) return;
    const char *name = getenv("MKDS_NAME");
    if (!name || !*name) name = getenv("USER");
    if (!name || !*name) name = "PLAYER";
    int n = 0;
    for (; name[n] && n < 10; n++) {
        char c = name[n];
        u[0x06 + n * 2] = (u8)(c >= 32 && c < 127 ? c : '?'), u[0x07 + n * 2] = 0;
    }
    for (int k = n; k < 10; k++) u[0x06 + k * 2] = u[0x07 + k * 2] = 0;
    u[0x1A] = (u8)n, u[0x1B] = 0;
}

int plat_net_next_node(void) { return 0; } /* the host copy talks to the one node MKDS_NET names */
int plat_net_dialog_up(void) { return 0; }
