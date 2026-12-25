#!/usr/bin/env python3
"""PortableKart lobby node: rooms, lobby keys, quick match by rating, relay.

One file, Python 3.8+ standard library only. Protocol: docs/net/PROTOCOL.md.

    python3 pknode.py [--port 31415] [--db pknode.sqlite] [--delay-ms 0] [--jitter-ms 0] [--loss 0]

A room is one "airspace": every air frame a member sends is relayed to the other members (or to
one of them). The game itself runs its DS wireless session inside it; the node never looks into
the game's data except the beacon's entry flag and player count, for quick match.
"""
import argparse
import asyncio
import hashlib
import logging
import os
import random
import sqlite3
import struct
import time

VERSION = 1
MAGIC = b"PK"
MAX_PACKET = 1400
ROOM_MAX = 8
TIMEOUT_S = 10.0
PER_IP = 16  # consoles behind one address (a household, a LAN party)
RATE = 1500.0  # packets per second a console may send (a group's host sends ~60 per player per second)
HELLO_RATE = 4.0  # HELLOs (and answers to strangers) per second per address, burst 8
MAX_CLIENTS = 4000
MAX_ROOMS = 2000
KEY_ALPHABET = "ABCDEFGHIJKLMNOP"  # 16 item icons in the game, one letter each

# client -> node
C_HELLO, C_AIR, C_PING, C_LEAVE, C_RESULT = 0x01, 0x02, 0x03, 0x04, 0x05
# node -> client
N_WELCOME, N_AIR, N_PONG, N_ROSTER, N_ERROR = 0x81, 0x82, 0x83, 0x84, 0x85
# HELLO modes
M_KEY, M_QUICK, M_CREATE = 0, 1, 2
# errors
E_VERSION, E_ROOM_FULL, E_NO_ROOM, E_BAD_SECRET, E_BUSY = 1, 2, 3, 4, 5
# air frame types the node peeks at
AIR_BEACON = 1
ATTR_ENTRY = 0x01

log = logging.getLogger("pknode")


def header(t):
    return MAGIC + bytes((VERSION, t))


class Client:
    def __init__(self, addr, node_id, pid, name):
        self.addr = addr
        self.node_id = node_id
        self.pid = pid  # 8-byte public player id
        self.name = name
        self.room = None
        self.seen = time.monotonic()
        self.rating = 1500.0
        self.joined = 0.0
        self.tokens = RATE  # packets per second budget
        self.secret_hash = b""
        self.game = 0  # the game's network version, 0 before 0.3
        self.quick_since = None


class Room:
    def __init__(self, key, public):
        self.key = key
        self.public = public
        self.game = 0  # its first member's: quick match keeps versions apart
        self.members = []  # join order; the first is the game's host (parent)
        self.entry_open = True
        self.game_players = 0
        self.reports = {}  # race key -> {pid: order}

    def avg_rating(self):
        return sum(m.rating for m in self.members) / len(self.members) if self.members else 1500.0


class Ratings:
    """Elo per public player id, pairwise for multi-player races."""

    def __init__(self, path):
        self.db = sqlite3.connect(path)
        self.db.execute("create table if not exists players (pid blob primary key, secret blob, name text,"
                        " rating real, games integer, last real)")
        self.db.commit()

    def login(self, pid, secret_hash, name):
        """a player's rating (1500 for a new one, None for a wrong secret); new players are written
        only once a race of theirs counts, so strangers' HELLOs cannot grow the file"""
        row = self.db.execute("select secret, rating from players where pid=?", (pid,)).fetchone()
        if row is None:
            return 1500.0
        if row[0] != secret_hash:
            return None
        self.db.execute("update players set name=?, last=? where pid=?", (name, time.time(), pid))
        self.db.commit()
        return row[1]

    def ensure(self, pid, secret_hash, name):
        self.db.execute("insert or ignore into players values (?,?,?,?,?,?)", (pid, secret_hash, name, 1500.0, 0, time.time()))

    def race(self, order, who):
        """order: public ids, winner first (who: pid -> (secret hash, name)). Each pair counts as one
        game, weighted 1/(n-1)."""
        n = len(order)
        if n < 2:
            return {}
        for p in order:
            self.ensure(p, *who[p])
        r = {p: self.db.execute("select rating from players where pid=?", (p,)).fetchone()[0] for p in order}
        k = 32.0 / (n - 1)
        new = dict(r)
        for i, a in enumerate(order):
            for b in order[i + 1:]:
                ea = 1.0 / (1.0 + 10 ** ((r[b] - r[a]) / 400.0))
                new[a] += k * (1.0 - ea)
                new[b] -= k * (1.0 - ea)
        for p, v in new.items():
            self.db.execute("update players set rating=?, games=games+1 where pid=?", (v, p))
        self.db.commit()
        return new


class Node(asyncio.DatagramProtocol):
    def __init__(self, args):
        self.args = args
        self.clients = {}  # addr -> Client
        self.by_id = {}  # node id -> Client
        self.rooms = {}  # key -> Room
        self.strangers = {}  # address -> (tokens, time): HELLO rate
        self.ratings = Ratings(args.db)
        self.transport = None

    # --- transport ---------------------------------------------------------------------------
    def connection_made(self, transport):
        self.transport = transport

    def send(self, c, data):
        if self.args.loss and random.random() < self.args.loss:
            return
        if self.args.delay_ms or self.args.jitter_ms:
            d = max(0.0, self.args.delay_ms + random.uniform(-self.args.jitter_ms, self.args.jitter_ms))
            asyncio.get_event_loop().call_later(d / 1000.0, self.transport.sendto, data, c.addr)
        else:
            self.transport.sendto(data, c.addr)

    def datagram_received(self, data, addr):
        try:
            self.packet(data, addr)
        except Exception:  # a node keeps running whatever arrives
            log.exception("packet from %s", addr)

    def stranger_ok(self, addr):
        """per address: HELLOs and answers to unknown senders, a few a second"""
        now = time.monotonic()
        tok, t0 = self.strangers.get(addr[0], (8.0, now))
        tok = min(8.0, tok + (now - t0) * HELLO_RATE)
        if tok < 1:
            self.strangers[addr[0]] = (tok, now)
            return False
        self.strangers[addr[0]] = (tok - 1, now)
        return True

    def packet(self, data, addr):
        if len(data) < 4 or data[:2] != MAGIC or len(data) > MAX_PACKET:
            return
        c = self.clients.get(addr)
        if data[2] != VERSION:
            if self.stranger_ok(addr):
                self.transport.sendto(header(N_ERROR) + bytes((E_VERSION,)), addr)
            return
        t = data[3]
        body = data[4:]
        if t == C_HELLO:
            if self.stranger_ok(addr):
                self.hello(addr, body)
            return
        if c is None:
            return
        now = time.monotonic()
        c.tokens = min(RATE, c.tokens + (now - c.seen) * RATE)
        c.seen = now
        if c.tokens < 1:
            return
        c.tokens -= 1
        if t == C_AIR and len(body) >= 4:
            self.air(c, body)
        elif t == C_PING:
            self.send(c, header(N_PONG) + body[:8])
        elif t == C_LEAVE:
            self.drop(c, "left")
        elif t == C_RESULT:
            self.result(c, body)

    # --- membership --------------------------------------------------------------------------
    def hello(self, addr, body):
        # node_id u32, secret[16], name utf-16le[20], mode u8, key[4]
        if len(body) != 45:
            return
        node_id, = struct.unpack_from("<I", body, 0)
        secret = body[4:20]
        name = "".join(ch if " " <= ch < "\x7f" else "?" for ch in body[20:40].decode("utf-16-le", "replace").split("\0")[0])[:10]
        mode = body[40]
        if mode not in (M_KEY, M_QUICK, M_CREATE):
            return
        if addr not in self.clients and (len(self.clients) >= MAX_CLIENTS or (mode != M_KEY and len(self.rooms) >= MAX_ROOMS)):
            self.transport.sendto(header(N_ERROR) + bytes((E_BUSY,)), addr)
            return
        key = "".join(KEY_ALPHABET[b & 15] for b in body[41:45])
        old = self.clients.get(addr)
        if old and old.secret_hash == hashlib.sha256(b"pk-secret" + secret).digest() and old.room is not None:
            self.welcome(old)  # its WELCOME was lost: the same answer again, nothing else changes
            return
        if old:
            self.drop(old, "hello again", notify=False)
        if sum(1 for a in self.clients if a[0] == addr[0]) >= PER_IP:
            self.transport.sendto(header(N_ERROR) + bytes((E_BUSY,)), addr)
            return
        pid = hashlib.sha256(secret).digest()[:8]
        rating = self.ratings.login(pid, hashlib.sha256(b"pk-secret" + secret).digest(), name)
        if rating is None:
            self.transport.sendto(header(N_ERROR) + bytes((E_BAD_SECRET,)), addr)
            return
        while node_id == 0 or node_id in self.by_id:  # node ids are the game's MAC addresses: unique
            node_id = random.getrandbits(24) | 0x01000000
        c = Client(addr, node_id, pid, name)
        c.rating = rating
        c.game = body[41] >> 4
        c.secret_hash = hashlib.sha256(b"pk-secret" + secret).digest()
        self.clients[addr] = c
        self.by_id[node_id] = c
        if mode == M_KEY:
            room = self.rooms.get(key)
            if room is None:
                if len(self.rooms) >= MAX_ROOMS:
                    self.transport.sendto(header(N_ERROR) + bytes((E_BUSY,)), addr)
                    self.drop(c, "no room for rooms", notify=False)
                    return
                room = self.new_room(key, public=False)
        elif mode == M_CREATE:
            room = self.new_room(None, public=False)
        else:
            room = self.match(c)
        if len(room.members) >= ROOM_MAX:
            self.transport.sendto(header(N_ERROR) + bytes((E_ROOM_FULL,)), addr)
            self.drop(c, "room full", notify=False)
            return
        self.join(c, room)

    def new_room(self, key, public):
        while key is None or key in self.rooms:
            key = "".join(random.choice(KEY_ALPHABET) for _ in range(4))
        r = Room(key, public)
        self.rooms[key] = r
        return r

    def match(self, c):
        """quick match: an open public room near the player's rating, else a new one."""
        best, best_d = None, None
        for r in self.rooms.values():
            if not r.public or not r.entry_open or len(r.members) >= min(ROOM_MAX, 8) or not r.members or r.game != c.game:
                continue
            d = abs(r.avg_rating() - c.rating)
            if best is None or d < best_d:
                best, best_d = r, d
        # the window widens with the room's age: +-150, +100 every 5 s, anything after 30 s
        if best is not None:
            age = time.monotonic() - best.members[0].joined
            window = 150 + 100 * int(age / 5)
            if best_d <= window or age > 30:
                return best
        return self.new_room(None, public=True)

    def join(self, c, room):
        if not room.members:
            room.game = c.game
        c.room = room
        c.joined = time.monotonic()
        room.members.append(c)
        log.info("%s (%06X, %.0f) joins room %s (%d)", c.name, c.node_id, c.rating, room.key, len(room.members))
        self.welcome(c)
        self.roster(room)

    def welcome(self, c):
        room = c.room
        idx = [KEY_ALPHABET.index(ch) for ch in room.key]
        host = 1 if room.members[0] is c else 0
        self.send(c, header(N_WELCOME) + struct.pack("<I4BBBH8s", c.node_id, *idx, host, 1 if room.public else 0,
                                                       int(round(c.rating)), c.pid))

    def roster(self, room):
        body = bytes((len(room.members),))
        for m in room.members:
            body += struct.pack("<IH20s", m.node_id, int(round(m.rating)), m.name.encode("utf-16-le")[:20].ljust(20, b"\0"))
        for m in room.members:
            self.send(m, header(N_ROSTER) + body)

    def drop(self, c, why, notify=True):
        log.info("%s (%06X) drops: %s", c.name, c.node_id, why)
        self.clients.pop(c.addr, None)
        self.by_id.pop(c.node_id, None)
        r = c.room
        if r and c in r.members:
            r.members.remove(c)
            if not r.members:
                self.rooms.pop(r.key, None)
            elif notify:
                self.roster(r)

    # --- relay ---------------------------------------------------------------------------------
    def air(self, c, body):
        dst, = struct.unpack_from("<I", body, 0)
        frame = body[4:]
        r = c.room
        if r is None:
            return
        if frame and frame[0] == AIR_BEACON and r.members and r.members[0] is c and len(frame) >= 8:
            r.entry_open = bool(frame[1] & ATTR_ENTRY)
            r.game_players = frame[2]
        out = header(N_AIR) + struct.pack("<I", c.node_id) + frame
        if dst == 0:
            for m in r.members:
                if m is not c:
                    self.send(m, out)
        else:
            m = self.by_id.get(dst)
            if m is not None and m.room is r:
                self.send(m, out)

    def result(self, c, body):
        # n u8, then n node ids (u32), winner first
        if not body or c.room is None:
            return
        n = body[0]
        if len(body) < 1 + 4 * n or n < 2 or n > ROOM_MAX:
            return
        ids = struct.unpack_from("<%dI" % n, body, 1)
        members = {m.node_id: m for m in c.room.members}
        if any(i not in members for i in ids):
            return
        order = tuple(members[i].pid for i in ids)
        rk = frozenset(order)
        rep = c.room.reports.setdefault(rk, {})
        rep[c.pid] = (order, time.monotonic())
        votes = sum(1 for o, _ in rep.values() if o == order)
        if votes * 2 > len(order):
            new = self.ratings.race(list(order), {m.pid: (m.secret_hash, m.name) for m in c.room.members})
            c.room.reports.pop(rk, None)
            for m in c.room.members:
                if m.pid in new:
                    m.rating = new[m.pid]
            log.info("room %s race counted: %s", c.room.key, ", ".join("%.0f" % new[p] for p in order))
            self.roster(c.room)

    # --- housekeeping --------------------------------------------------------------------------
    async def sweep(self):
        while True:
            await asyncio.sleep(1.0)
            now = time.monotonic()
            for c in list(self.clients.values()):
                if now - c.seen > TIMEOUT_S:
                    self.drop(c, "timeout")
            for r in list(self.rooms.values()):
                for k in [k for k, v in r.reports.items() if all(now - t > 120 for _, t in v.values())]:
                    del r.reports[k]
                if not r.members:  # (drop removes empty rooms; this catches any left over)
                    self.rooms.pop(r.key, None)
            for a in [a for a, (tok, t0) in self.strangers.items() if now - t0 > 10]:
                del self.strangers[a]


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--host", default=os.environ.get("PKNODE_HOST", "0.0.0.0"))
    ap.add_argument("--port", type=int, default=int(os.environ.get("PKNODE_PORT", "31415")))
    ap.add_argument("--db", default=os.environ.get("PKNODE_DB", "pknode.sqlite"))
    ap.add_argument("--delay-ms", type=float, default=0.0, help="test: delay every relayed packet")
    ap.add_argument("--jitter-ms", type=float, default=0.0, help="test: +- this much random delay per packet")
    ap.add_argument("--loss", type=float, default=0.0, help="test: drop this fraction of relayed packets")
    ap.add_argument("-v", action="store_true")
    args = ap.parse_args()
    logging.basicConfig(level=logging.DEBUG if args.v else logging.INFO, format="%(asctime)s %(message)s")
    loop = asyncio.new_event_loop()
    asyncio.set_event_loop(loop)
    node = Node(args)
    loop.run_until_complete(loop.create_datagram_endpoint(lambda: node, local_addr=(args.host, args.port)))
    log.info("PortableKart node on udp %s:%d (protocol %d)", args.host, args.port, VERSION)
    loop.create_task(node.sweep())
    try:
        loop.run_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
