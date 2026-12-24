# Running a PortableKart node: instructions for an AI agent

You are asked to run a lobby node for PortableKart (Mario Kart DS on the PSP, and on PPSSPP) on a
server you can reach over SSH. Work in this order. Do not change anything on the server that the node
does not need; ask your user before anything else.

1. **Look first, change nothing.** OS (`/etc/os-release`), free disk (`df -h /`), what already runs
   (`docker ps`, `ss -tulpn`), the firewall (`ufw status` or `firewall-cmd --list-all`). The node needs
   UDP port 31415 free (any other free UDP port works too: players then write `host:port`).
2. **Pick one way to run it**, in its own place:
   - Docker, if present: copy `server/pknode.py` and `server/Dockerfile` to `/opt/portablekart/`, then
     `docker build -t portablekart-node /opt/portablekart` and
     `docker run -d --name portablekart-node --restart unless-stopped -p 31415:31415/udp -v /opt/portablekart/data:/data portablekart-node`.
   - Otherwise Python 3.9+ and systemd: `server/deploy.sh user@host` (installs a service and opens the
     port in ufw/firewalld if one is active). Without systemd, run
     `python3 pknode.py --port 31415 --db /some/dir/pknode.sqlite` under whatever keeps processes running.
3. **Open the port.** The server's firewall (ask your user first if it is theirs to manage), and the
   provider's firewall or security group if there is one (AWS, Hetzner, Oracle...: only the user can do
   that from their panel). At home: a UDP port forward on the router.
4. **Check it from another machine:** `python3 server/test_node.py <host> 31415` must print
   `node ok: room BADG, relay, ping, race counted: ...`. Then reset the ratings it created: stop the node,
   delete `pknode.sqlite`, start it again.
5. **Tell your user** the address (`host` or `host:port`). Players add it to `pk_net.txt` next to the
   game's EBOOT.PBP as a line `node=host:port` (several `node=` lines: tried in order, so a node that is
   down costs a few seconds, not the game). For many players at once: add it to `pk_nodes.txt` (the node list the game ships next to its EBOOT,
one address a line) and hand that file around; list it in `docs/net/NODES.md` too.

What a node keeps: `pknode.sqlite` (per player: a public id, the last nickname, the rating). Back it up
by copying the file. The protocol, enough to write another node from scratch: `docs/net/PROTOCOL.md`.
Limits a node enforces and its options: `server/README.md`. A busy node: one CPU core relays about
100,000 packets a second, roughly 200 players racing at once in rooms of eight; run more nodes (other
ports, other machines) beyond that.
