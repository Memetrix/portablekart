# Known PortableKart nodes

The game ships a file **`pk_nodes.txt`** next to its `EBOOT.PBP`: the nodes it tries for QUICK RACE and
FRIENDS' ROOM, one `host` or `host:port` a line, in order (a node that does not answer for 6 s: the next
one). **To move the game to other nodes, replace that file** and hand it around; nothing else changes.
Order the game uses: the player's own `node=` lines in `pk_net.txt`, then `pk_nodes.txt`, and only when
neither exists the list built into the game (`known_nodes` in `runtime/psp/net_psp.c`, official node
only). The shipped file is `assets/net/pk_nodes.txt` in the source. Running a node: `server/AGENTS.md` or
`server/README.md`.

| Address | Run by | Since |
|---|---|---|
| 176.12.78.36:31415 | the project (official node) | 2026-10-12 |

Add a line for yours here, and to `pk_nodes.txt` for the players who should use it.
