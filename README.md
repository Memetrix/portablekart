# PortableKart

A native PSP port of a 2005 dual-screen kart racer, *Mario Kart DS*. It is not an emulator: the game's program is translated to C and compiled for the PSP, and the DS hardware is replaced by a layer written for the PSP.

**There is no game in this repository.** You bring a dump of your own cartridge, and your browser builds the port from it.

### [Build it in your browser](https://memetrix.github.io/portablekart/)

Choose your dump, wait a few minutes and write the game straight to your PSP, or save it as a ZIP. The dump stays on your device.

## What you need

- An unmodified dump of the first USA release: game code `AMCE`, version 0, 32 MB, SHA-1 `691e00d9a5dd80b04f80cc7559503e8b06848785`. Other regions don't work.
- Or that game with [CTGP Nitro](https://dshack.org) 1.1.0 already in it, SHA-1 `7d8f153791fb55acc766907cf5a911090a1c0e7a`: the page then builds PortableKart Nitro, a separate game with the mod's tracks. The mod itself is not here.
- A computer with a recent Chrome, Edge or Safari. Firefox works too, more slowly.
- A PSP with custom firmware, or PPSSPP. The PSP-1000 is supported as an experiment, see below.

Chrome and Edge on a computer write the game straight to a PSP connected by USB: press **Write to the PSP** and choose the memory card, or the PSP Go's own storage. In other browsers save the ZIP, unzip it and copy its `PSP` folder there. Your saves and settings stay.

## What works

- Grand Prix, VS, Time Trials, Battle and Missions
- 16:9 with the race HUD in the corners and a track map, menus on one screen
- Music and sound effects
- Saves
- CTGP Nitro 1.1.0, as a game of its own: all 26 cups on one screen in Grand Prix, Time Trials and VS, twelve battle arenas, the mod's drivers' second looks
- Balloon Battle's microphone: blow into the PSP-3000's or the PSP Go's, or hold SELECT
- Multiplayer for up to eight, online through a lobby server or nearby (ad hoc). Your own kart answers at once however far away the others are. The [server](server/README.md) is here, so anyone can run one.

## Known issues

- Tested on a PSP Go and in PPSSPP. PSP-2000 and PSP-3000 have not been tried yet.
- Online races have been played on a real PSP Go, by up to three at once (the others: PPSSPP on a Nintendo Switch and a copy of the game on a computer). Races of eight have been tested only in PPSSPP and with copies on a computer.
- Online battles still wait for every console, so the steering gets slower the further away the others are. They and nearby multiplayer have not been tried on real consoles.
- The PSP-1000 has half the memory of the later models. The game fits into it, with plainer HUD lettering, but this has been tested only in PPSSPP set to PSP-1000.

Report problems in [Issues](https://github.com/Memetrix/portablekart/issues) with your console or PPSSPP version and what happened. Please don't post, ask for or link to dumps or finished builds: a finished build contains the game.

- PortableKart Nitro is new. On a real PSP Go only some of its Grand Prix and VS races have been played. Its online races have been tested with two copies on a computer. It never shares a group with the plain game.

## How the page builds it

1. It checks the dump's SHA-1, which also tells the plain game from the one with CTGP Nitro.
2. The recompiler (`tools/recomp`, Python) reads the program from the dump and writes C.
3. GCC for the PSP, itself compiled to WebAssembly, compiles that C. Only the 1,800 functions that do nearly all the work are compiled. The other 8,200 stay in the dump and a small interpreter runs them.
4. The result is linked with the port's own code from this repository and packed.
5. The finished `EBOOT.PBP` must match the release's SHA-256, so every correct build is identical.

To build on your own computer instead, see [BUILDING.md](BUILDING.md).

## Licence

The port's code is under [GPL-3.0](LICENSE). What comes from where is in [NOTICE.md](NOTICE.md) and [PROVENANCE.md](PROVENANCE.md).

*An unofficial fan project, not affiliated with or endorsed by Nintendo or Sony. Mario Kart is a trademark of Nintendo.*
