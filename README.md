# PortableKart

A native PSP port of a 2005 dual-screen kart racer, *Mario Kart DS*. It is not an emulator: the game's program is translated to C and compiled for the PSP, and the DS hardware is replaced by a layer written for the PSP.

**There is no game in this repository.** You bring a dump of your own cartridge, and your browser builds the port from it.

### [Build it in your browser](https://memetrix.github.io/portablekart/)

Choose your dump, wait a few minutes and save `PortableKart.zip`. The dump stays on your device.

## What you need

- An unmodified dump of the first USA release: game code `AMCE`, version 0, 32 MB, SHA-1 `691e00d9a5dd80b04f80cc7559503e8b06848785`. Other regions don't work.
- A computer with a recent Chrome, Edge or Safari. Firefox works too but can take 20 minutes.
- A PSP with custom firmware, or PPSSPP. The PSP-1000 is supported as an experiment, see below.

Unzip the file and copy its `PSP` folder to the root of the memory card.

## What works

- Grand Prix, VS, Time Trials, Battle and Missions
- 16:9 with the race HUD in the corners and a track map, menus on one screen
- Music and sound effects
- Saves
- Balloon Battle's microphone: blow into the PSP-3000's or the PSP Go's, or hold SELECT
- Multiplayer in PPSSPP, nearby (ad hoc) and online through a lobby server. On a real PSP it doesn't connect yet, see below. The [server](server/README.md) is here, so anyone can run one.

## Known issues

- Tested on a PSP Go and in PPSSPP.
- Online multiplayer doesn't connect on a real PSP yet: the game stays at CONNECTING TO THE SERVER. Press ○ to leave. Nearby multiplayer has not been tried on real consoles, and multiplayer has not been played in this version.
- The PSP-1000 has half the memory of the later models. The game fits into it, with plainer HUD lettering, but this has been tested only in PPSSPP set to PSP-1000.
- On a PSP Go without a memory card, the game can stop for about 30 seconds while it reads from the internal storage. With the game on a memory card this did not happen.

Report problems in [Issues](https://github.com/Memetrix/portablekart/issues) with your console or PPSSPP version and what happened. Please don't post, ask for or link to dumps or finished builds: a finished build contains the game.

## How the page builds it

1. It checks the dump's SHA-1.
2. The recompiler (`tools/recomp`, Python) reads the program from the dump and writes C.
3. GCC for the PSP, itself compiled to WebAssembly, compiles that C. Only the 1,800 functions that do nearly all the work are compiled. The other 8,200 stay in the dump and a small interpreter runs them.
4. The result is linked with the port's own code from this repository and packed.
5. The finished `EBOOT.PBP` must match the release's SHA-256, so every correct build is identical.

To build on your own computer instead, see [BUILDING.md](BUILDING.md).

## Licence

The port's code is under [GPL-3.0](LICENSE). What comes from where is in [NOTICE.md](NOTICE.md) and [PROVENANCE.md](PROVENANCE.md).

*An unofficial fan project, not affiliated with or endorsed by Nintendo or Sony. Mario Kart is a trademark of Nintendo.*
