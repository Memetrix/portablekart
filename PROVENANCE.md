# Provenance

| Part | Where it comes from |
| --- | --- |
| `runtime/`, `server/`, `tools/`, the page in `docs/` | Written for this project |
| `runtime/src/native.c`, `g3d.c`, `snd.c`, parts of `runtime/include/hle_fx.h` | Written for this project after studying how the original program and the console's system library behave. They are new C code for general routines: vector maths, decompression, copying, file reading, the 3D model format and sound sequences. Three small tables in `snd.c` (68 bytes) hold the same values as the original sound driver. |
| `tools/recomp/seeds.csv`, `hle.json`, `race_hot.ld`, `race_only.txt`, `hot.txt` | Lists of addresses, no code. Part of the function addresses match the public [mkds-decomp-docs](https://github.com/CameronStorer/mkds-decomp-docs); its descriptions are not included. |
| `tools/recomp/sites.tsv`, `branches.tsv` | Addresses and counters measured while running the game, used to order the compiled code |
| `nitro/port.patch` | Changes to this project's own files for the CTGP Nitro variant: other addresses, menus for the mod's cups. No code or data of the mod |
| `assets/xmb`, the builder's logo | Made for this project |
| `docs/tools`, `docs/kit`, `docs/pyodide` | See `NOTICE.md` |

The game's kart physics and collision are not reimplemented here: they are translated from the player's dump, like the rest of the game.

Not in this repository: the game image, anything extracted from it, C or machine code translated from it, finished builds, screenshots.

Before publishing, every file here, including the unpacked kit and the WebAssembly programs, was compared with the game image and its unpacked program in 16-byte pieces (`tools/web/check-no-game.py`). The only matches are plain counting tables, such as an alphabet. Files compressed inside the image are compared as they are, not unpacked.
