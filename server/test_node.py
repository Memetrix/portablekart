#!/usr/bin/env python3
"""Protocol check for a node: two consoles join a room by key, relay air frames, report a race.
With --fuzz it first throws garbage at the node (random, truncated and malformed packets, floods
of HELLOs from many ports) and then checks that it still answers and that its memory stays put.

    python3 server/test_node.py [--fuzz] [host] [port]   (default: starts pknode.py on port 31499)
"""
import os, socket, struct, subprocess, sys, tempfile, time

def hdr(t): return b"PK" + bytes((1, t))

def hello(sock, addr, cid, secret, name, mode, key):
    sock.sendto(hdr(1) + struct.pack("<I", cid) + secret + name.encode("utf-16-le").ljust(20, b"\0") + bytes((mode,)) + bytes(key), addr)

def recv(sock, want, timeout=2.0):
    sock.settimeout(timeout)
    end = time.time() + timeout
    while time.time() < end:
        d, _ = sock.recvfrom(2000)
        if d[3] == want:
            return d[4:]
    raise TimeoutError(hex(want))

def rss_kb(pid):
    try:
        return int(subprocess.run(["ps", "-o", "rss=", "-p", str(pid)], capture_output=True, text=True).stdout.strip() or 0)
    except Exception:
        return 0


def fuzz(addr, rounds=20000, seed=1):
    import random
    rnd = random.Random(seed)
    socks = [socket.socket(socket.AF_INET, socket.SOCK_DGRAM) for _ in range(64)]
    for s in socks:
        s.setblocking(False)
    for i in range(rounds):
        s = rnd.choice(socks)
        k = rnd.random()
        if k < 0.2:
            pkt = bytes(rnd.getrandbits(8) for _ in range(rnd.randint(0, 64)))
        elif k < 0.5:  # a valid header, any type, any body
            pkt = hdr(rnd.choice([1, 2, 3, 4, 5, rnd.randint(0, 255)])) + bytes(rnd.getrandbits(8) for _ in range(rnd.randint(0, 80)))
        elif k < 0.8:  # HELLOs: random ids, secrets, modes and keys (new players and rooms every time)
            pkt = (hdr(1) + struct.pack("<I", rnd.getrandbits(32)) + os.urandom(16) + os.urandom(20) +
                   bytes((rnd.randint(0, 3),)) + bytes(rnd.getrandbits(8) for _ in range(4)))
            if rnd.random() < 0.3:
                pkt = pkt[:rnd.randint(4, len(pkt))]
        elif k < 0.9:  # big or oversized
            pkt = hdr(2) + os.urandom(rnd.randint(1, 1500))
        else:  # other versions
            pkt = b"PK" + bytes((rnd.randint(0, 255), rnd.randint(0, 255))) + os.urandom(rnd.randint(0, 20))
        try:
            s.sendto(pkt, addr)
        except OSError:
            pass
        if i % 500 == 0:
            time.sleep(0.01)
    time.sleep(0.5)
    for s in socks:
        s.close()


def main():
    args = [a for a in sys.argv[1:] if a != "--fuzz"]
    do_fuzz = "--fuzz" in sys.argv
    host = args[0] if args else "127.0.0.1"
    port = int(args[1]) if len(args) > 1 else 31499
    proc = None
    if not args:
        db = os.path.join(tempfile.mkdtemp(), "t.sqlite")
        proc = subprocess.Popen([sys.executable, os.path.join(os.path.dirname(__file__), "pknode.py"), "--port", str(port), "--db", db],
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        time.sleep(0.8)
    addr = (host, port)
    if do_fuzz:
        fuzz(addr, seed=1)
        before = rss_kb(proc.pid) if proc else 0
        fuzz(addr, seed=2)
        fuzz(addr, seed=3)
        after = rss_kb(proc.pid) if proc else 0
        if proc:
            assert proc.poll() is None, "the node died under fuzzing"
            print(f"fuzz: 60000 packets, node alive, memory {before} KB -> {after} KB")
            assert after < before * 1.5 + 4096, "memory keeps growing"
        time.sleep(11)  # consoles from the fuzzing time out
    try:
        a = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        b = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        key = [1, 0, 3, 6]  # BADG
        hello(a, addr, 0x01AAAAAA, os.urandom(16), "ALPHA", 0, key)
        wa = recv(a, 0x81)
        hello(b, addr, 0x01BBBBBB, os.urandom(16), "BRAVO", 0, key)
        wb = recv(b, 0x81)
        ida, idb = struct.unpack_from("<I", wa)[0], struct.unpack_from("<I", wb)[0]
        assert wa[4:8] == bytes(key) and wa[8] == 1 and wb[8] == 0, "room key and host flag"
        a.sendto(hdr(2) + struct.pack("<I", 0) + b"\x05hello", addr)  # air frame to everyone
        d = recv(b, 0x82)
        assert struct.unpack_from("<I", d)[0] == ida and d[4:] == b"\x05hello", "relay"
        b.sendto(hdr(3) + struct.pack("<I", 1234), addr)
        assert struct.unpack_from("<I", recv(b, 0x83))[0] == 1234, "ping"
        for s in (a, b):  # both report: BRAVO won
            s.sendto(hdr(5) + bytes((2,)) + struct.pack("<II", idb, ida), addr)
        r = None
        for _ in range(4):
            r = recv(a, 0x84)
            ratings = {struct.unpack_from("<I", r, 1 + 26 * i)[0]: struct.unpack_from("<H", r, 5 + 26 * i)[0] for i in range(r[0])}
            if ratings.get(idb, 1500) > 1500:
                break
        assert ratings[idb] > 1500 > ratings[ida], f"ratings {ratings}"
        print("node ok: room BADG, relay, ping, race counted:", ratings)
        # quick match keeps the game's versions (the first key byte's high half) apart
        rooms = []
        for game in (0, 1, 1, 0, 2):
            q = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            hello(q, addr, 0, os.urandom(16), "QUICK", 1, [game << 4, 0, 0, 0])
            rooms.append((game, bytes(recv(q, 0x81)[4:8]), q))
        assert rooms[0][1] == rooms[3][1] and rooms[1][1] == rooms[2][1], "equal versions meet"
        assert len({r[1] for r in rooms}) == 3, "different versions do not"
        print("versions ok: 0, 1 and 2 each in a room of their own")
    finally:
        if proc:
            proc.kill()

if __name__ == "__main__":
    main()
