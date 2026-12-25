/* Network carrier for the native WM service: see runtime/src/net.c, docs/net/PROTOCOL.md */
#pragma once
#include "recomp.h"

#define NET_VERSION 1
#define NET_GAME 1 /* what consoles say to each other in a group: 0 to 0.2, 1 from 0.3 (quick match keeps them apart); 0-15 */
#define NET_AIR_MAX 1200
#define NET_PORT 31415

enum { NET_OFF = 0, NET_NODE = 1, NET_LOCAL = 2 };
enum { NET_WANT_KEY = 0, NET_WANT_QUICK = 1, NET_WANT_CREATE = 2 };

typedef struct {
    /* what the player asked for */
    int want;           /* NET_WANT_* */
    int link;           /* the link asked for (NET_NODE, NET_LOCAL), set even when it fails to start */
    u8 want_key[4];     /* item icon indexes 0-15 (letters A-P) */
    /* what the node said */
    u8 key[4];
    int host, public_room;
    u32 rating;
    u8 player[8];       /* public player id */
    u32 rtt_ms;
    int members;
    u32 member_id[8], member_rating[8];
    u8 member_name[8][20];
} NetRoom;
extern NetRoom g_net_room;

/* platform: datagram transport and the console's identity */
int plat_net_open(NetRoom *room);  /* NET_* mode, 0 when there is no network */
int plat_net_send(const u8 *p, int n);
int plat_net_recv(u8 *p, int max); /* -1 when nothing is pending */
void plat_net_close(void);
void plat_net_identity(u8 secret[16]); /* created once, kept next to the save */
/* the carrier's state for the player: 0 connecting, 1 up, -1 failed (note says why), -2 failed
 * because of the setup (no server named, a bad pk_net.txt line): note is shown to the player */
int plat_net_status(char *note, int max);
int plat_net_next_node(void);
int plat_net_dialog_up(void); /* the PSP's network dialog is open: the game gets no keys */ /* the node gave no answer: try the next one known (1), or none left (0) */

u32 net_console_id(void);
void net_mac(u8 mac[6]);
void net_own_name(u8 out[20]); /* as the others see it */
int wfc_place(int racer);   /* its place as all consoles have it, 0 when it is no internet race */
int wfc_ends_in(void);      /* seconds until the race is ended for those still out, -1 when not counted */
const char *wfc_name(int racer); /* wfc.c: a racer of the internet race by name, 0 when not known */
int net_start(void);
int net_ready(void);
int net_mode(void); /* NET_* as started, without starting anything */
int net_failed(void); /* a link was asked for and did not start (g_net_room.link says which) */
void net_poll(void);
void net_stop(void);
void net_air_send(u32 dst, const u8 *frame, int n); /* dst 0: everyone in the group's air */
void net_report_result(const u32 *ids, int n);

/* wm.c */
void wm_air_frame(u32 src, const u8 *p, int n);

/* the lobby as the player sees it (wm.c): the PSP's panel draws it over the game's group screens */
enum { LOBBY_NONE, LOBBY_CONNECTING, LOBBY_FAILED, LOBBY_FINDING, LOBBY_MAKING, LOBBY_JOINING, LOBBY_WAITING, LOBBY_READY,
       LOBBY_IN_GROUP, LOBBY_SETTING_UP, LOBBY_LEAVING };
typedef struct {
    int mode;      /* 0 off, 1 quick race, 2 friends' room, 3 nearby */
    int phase;     /* LOBBY_* */
    int host;      /* this console made the group */
    int players;   /* in the group, this console included */
    int countdown; /* quick race: seconds to the start */
    int votes;     /* quick race: × (ready) and △ (wait) count here (the host's version knows them) */
    int ready;     /* this player has said ready */
    int waits;     /* how many times more this player can ask for 30 seconds */
    int rating;    /* online: the player's level on the node */
    char note[64]; /* why the connection failed */
    int setup;     /* the cause is the setup, not the network: note is for the player */
} WmLobby;
void wm_lobby(WmLobby *l);
const char *wm_auto_banner(void);
u32 wm_auto_keys(u32 k);
int wm_member_ready(u32 id); /* quick race: that player has said ready */
int wm_racers(void);
int wm_leave_ends(void); /* what leaving now does to the others: 0 they go on, 1 the only other leaves too, 2 they finish the race, 3 the group ends */
void wm_leave_session(void); /* the player leaves: the others are told, our game sees its links end */
