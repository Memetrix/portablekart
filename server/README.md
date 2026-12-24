# PortableKart lobby node

The server for online multiplayer: rooms with lobby keys, quick match by rating, and the relay
that carries the game's traffic between consoles. One file, Python 3 with nothing to install, data
in one SQLite file (Python 3.9 or newer; tested on 3.9 and 3.14). The protocol is in [docs/net/PROTOCOL.md](../docs/net/PROTOCOL.md), so anyone
can run a node, or write another one, as long as the game exists.

An AI agent asked to run a node: see [AGENTS.md](AGENTS.md).

Run it anywhere:

    python3 server/pknode.py                 # UDP 31415, pknode.sqlite in the current folder

On a Linux server, one command (systemd service, firewall port, updates in place):

    server/deploy.sh root@your.server

`deploy.sh` assumes systemd, `apt` or `dnf` (to install Python if it is missing) and, if a firewall
is active, `ufw` or `firewalld`. On anything else, copy `pknode.py` over and run it with your own
service manager; it needs nothing else.

Or with Docker:

    docker build -t pknode server
    docker run -d --restart=always -p 31415:31415/udp -v pknode:/data pknode

## Point your PSP at your node

Make a text file `pk_net.txt` on a computer and copy it over USB into the game's folder, next to
`EBOOT.PBP`: `ms0:/PSP/GAME/<folder>/pk_net.txt` on a Memory Stick, `ef0:/PSP/GAME/<folder>/pk_net.txt`
in a PSP Go's internal memory. Three lines:

    link=node
    node=your.server:31415
    room=quick

`node` is a name or an IP address, with `:port` if it is not 31415. Several `node=` lines are tried in
order: when one does not answer for 6 s the game moves to the next. Without any, the game uses the
nodes it knows (`docs/net/NODES.md`). `room` is `quick`, `new`, or a
room key like `BADG` (four letters A-P, shown in the game as item icons). Spaces, `#` comments,
Windows line ends and the BOM some editors add are all fine. A line the game does not understand
is shown on the NO CONNECTION card.

What wins: the game's MULTIPLAYER panel. NEARBY, QUICK RACE and FRIENDS' ROOM decide the link
and the room, whatever `link` and `room` say in the file; the file's `node` is the server QUICK RACE
and FRIENDS' ROOM use. In this build every network session starts from the panel, so `link`
and `room` in the file are read but overridden. Without a `node=` line the game uses the nodes listed in `pk_nodes.txt`,
the file it ships next to `EBOOT.PBP` (official node first): to point many players at a new node,
replace that file and pass it around (`docs/net/NODES.md`).

Check a node from anywhere (it joins a test room, relays, pings and reports a race):

    python3 server/test_node.py your.server 31415

And the hardening check (garbage, truncated packets, HELLO floods; the node must stay up and its
memory flat): `python3 server/test_node.py --fuzz`. Limits a node enforces: 1500 packets/s per
console, 4 HELLOs/s per address, 16 consoles per address, 4000 consoles and 2000 rooms in all,
1400-byte packets; players get a database row only once a race of theirs counts.
Testing options: `--delay-ms 40` adds latency to every relayed packet, `--loss 0.02` drops 2%.

What a node keeps: `pknode.sqlite`, one row per player (a public id made from the console's own
secret, the last nickname, the rating). No accounts, no e-mail, nothing else. Back it up by copying
the file; delete it to reset every rating. The node needs only UDP 31415 open. On a VPS, open it
in the provider's firewall too (AWS security group, Hetzner or Oracle Cloud firewall rules):
`deploy.sh` opens it only in the server's own firewall. At home, forward UDP 31415 on the router to
the machine running the node.
