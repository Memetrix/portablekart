# PortableKart network protocol, version 1

This document is enough to write a compatible lobby node (or a client) from scratch. The reference
node is `server/pknode.py` (Python 3, standard library only). Everything is UDP, little-endian.
Default port: **31415**.

## Layers

1. **Air frames** are what a console's wireless service sends to the other consoles of its group:
   beacons, joins, DS MP traffic, the race's input exchange. Their format is in "Air frames" below.
2. **Carriers** move air frames:
   - *Lobby node* (online): the console sends each air frame to the node inside an `AIR` packet; the
     node relays it to the other members of the same room (or to one of them). A room is one
     "airspace": its members see each other's groups exactly as DS consoles in radio range would.
   - *Local link* (PSP ad hoc, or LAN broadcast on UDP 31416 for host builds): the same air frames,
     broadcast, with a 12-byte header (see "Local link").

The node never needs to understand the game. It only peeks at beacons (entry flag, player count)
to decide which public rooms take quick-match players, and it keeps ratings.

## Packets between a console and a node

Every packet starts with a 4-byte header:

| Offset | Size | Field |
|---|---|---|
| 0 | 2 | magic `PK` (0x50 0x4B) |
| 2 | 1 | protocol version, 1 |
| 3 | 1 | type |

A node answers packets of another version with `ERROR 1` and ignores them otherwise. Packets are at
most 1400 bytes.

### Console to node

| Type | Name | Body |
|---|---|---|
| 0x01 | HELLO | console id u32, secret[16], nickname UTF-16LE[20 bytes], mode u8, key[4] |
| 0x02 | AIR | destination console id u32 (0 = every other member of the room), air frame |
| 0x03 | PING | client time u32 (ms), echoed back |
| 0x04 | LEAVE | (none) |
| 0x05 | RESULT | n u8, then n console ids u32, winner first |

- HELLO `mode`: 0 join or create the room `key`, 1 quick match, 2 create a new private room.
- `key`: four symbols 0-15 (the game shows them as item icons; in text they are the letters A-P).
  The high half of the first key byte is the game's network version (0 up to 0.2, 1 from 0.3): quick
  match puts only equal versions together. A node that does not know this ignores the high halves.
- The `secret` is 16 random bytes the console made once and keeps (`pk_id.bin`). The node derives
  the public player id as the first 8 bytes of SHA-256(secret) and stores SHA-256("pk-secret" +
  secret) to recognise the player again. A HELLO with a known public id and a different secret is
  refused (`ERROR 4`).
- Consoles repeat HELLO every second until WELCOME arrives, then PING every second. A node forgets a
  console after 10 s of silence.
- RESULT: every member reports the finishing order after a race; the node counts the race when more
  than half of the racers sent the same order.

### Node to console

| Type | Name | Body |
|---|---|---|
| 0x81 | WELCOME | console id u32, key[4], host u8, public u8, rating u16, public player id[8] |
| 0x82 | AIR | source console id u32, air frame |
| 0x83 | PONG | the PING body |
| 0x84 | ROSTER | n u8, then n × (console id u32, rating u16, nickname UTF-16LE[20 bytes]) |
| 0x85 | ERROR | code u8: 1 version, 2 room full, 3 no such room, 4 wrong secret, 5 busy |

ERROR 5 (busy) answers a HELLO when the node is at its limits: too many consoles in all, too many
rooms (for a quick match or a new room), or too many consoles from one IP address. A console may try
again later.

- The console id in WELCOME is the one to use from then on (a node changes it only if another
  console in the node already has it).
- `host` is 1 for the first member of the room: the console that should create the group in the
  game (the others join it).
- ROSTER is sent to every member whenever the room changes and after a counted race.

### Rooms and quick match

A room holds up to 8 consoles. Private rooms are made by key (mode 0 with a new key, or mode 2).
Quick match puts a console into an open public room whose average rating is within ±150 of its
own, the window growing by 100 every 5 s of the room's age; after 30 s any open room will do;
with none, the console gets a new public room and becomes its host. A room is open while its
host's latest beacon has the entry flag set and fewer than 8 players.

### Ratings

Elo, start 1500. A race of n players counts as every pair once, with K = 32 / (n - 1). Ratings
belong to the node; nodes do not share them.

## Local link

Without a node, consoles broadcast air frames on their local network (PSP ad hoc: PDP port 1 in
the ad hoc group `MKDSPK00`; host builds: UDP broadcast to port 31416) with this header:

| Offset | Size | Field |
|---|---|---|
| 0 | 4 | `PK`, version 1, type 0x82 |
| 4 | 4 | source console id |
| 8 | 4 | destination console id (0 = everyone) |
| 12 | | air frame |

A console ignores frames from itself and frames addressed to another console.

## Air frames

The first byte is the frame type. These are the DS wireless functions the game uses (its own
multiplayer code is unchanged), carried natively:

| Type | Name | Body |
|---|---|---|
| 1 | BEACON | attribute u8, players u8, game info length u8, ggid u32, tgid u16, parent max size u16, child max size u16, channel u16, beacon period u16, MAC[6], game info |
| 2 | JOIN | MAC[6], the child's 24 bytes of user data (the game's "ssid") |
| 3 | ACCEPT | result u8 (0 accepted, 1 refused), aid u8, parent MAC[6], padding to 12 |
| 4 | LEAVE | MAC[6], reason u16 |
| 5 | MP | seq u16, ack u16, pad u8, then entries (port u8, length u16, data) |
| 6 | DS | group u32, aid u8, input delay u8, record length u8, members u16, first step u32, count u8, records, acks n u8, then n × (aid u8, steps held u32), check step u32, check u32 |

- BEACON goes to everyone every 100 ms from a group's host (the DS "parent"). Attribute bit 0: the
  group takes new players. Game info is the game's own beacon data, at most 112 bytes. A node reads
  only attribute bit 0 and the player count, and must pass the rest on unchanged: it is opaque.
- MP is a reliable ordered stream per link (parent to each child, child to parent): seq counts
  frames (0 means an acknowledgement only), ack is the last seq received in order. Unacknowledged
  frames are sent again after 100 ms. Entries are the game's port packets.
- DS is the race's input exchange (the DS's "DataSharing"), sent by every member to everyone in its
  group every frame. A console's record given at step k is the record of step k + D, where D is the
  input delay it declares (steps below D are all-zero records); it repeats its records from the
  oldest step any member has not acknowledged, so a lost frame is repaired by the next one. Every
  console builds the same record set for each step, which keeps the game's lockstep race identical
  everywhere. Every 120 steps a console also sends a check of the racers' positions at that step;
  a console whose own check for the same step differs logs DESYNC. The check: h = 2166136261, then
  for each racer k = 0 .. n - 1 (n = the number of members, in the game's kart order, which is aid
  order) and for its x, y, z in that order (each the game's 32-bit fixed-point position, taken as a
  u32), h = (h XOR value) * 16777619 mod 2^32. This is FNV-1a over 32-bit words, not bytes. A
  check step of 0 means no check yet.

## Changing the protocol

Bump the version for any incompatible change. A node may serve several versions side by side by
dispatching on byte 2.
