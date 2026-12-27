# Building on your computer

You need Python 3, make and [PSPDEV](https://github.com/pspdev/pspdev) with GCC 15.2.0. The release was built with these commits (they are listed in PSPDEV's `build.txt`): gcc `1a339979`, binutils `a8b53fe2`, newlib `9e0a0736`, pspsdk `314b2083`. With older PSPSDK versions `ui.c` does not compile.

```
mkdir -p rom && cp /path/to/your/dump.nds rom/mkds.nds
python3 tools/nds/rom.py rom/mkds.nds extracted --code
make gen
make -j8 psp
```

`build/psp` then holds `EBOOT.PBP`, `net.prx` and `pk_nodes.txt`. Put them in one folder under `PSP/GAME` with your dump as `mkds.nds`. With the versions above, `EBOOT.PBP` has the SHA-256 in [docs/config.js](docs/config.js).

Everything under `extracted/` and `build/` comes from the game. Don't publish it.

## PortableKart Nitro

The variant for the CTGP Nitro 1.1.0 mod is this tree with [nitro/port.patch](nitro/port.patch): the mod moves the program's data, so many addresses differ, and its menus have other classes. Put your own image with the mod in `rom/nitro.nds` and run `tools/web/nitro.sh`; the game is then in `build/nitro/build/psp`. After a change to the plain game check that the patch still applies.

## The browser builder

- `docs/` is the page. `tools/web/toolchain.sh` makes `docs/tools/`, `tools/web/kit.sh` makes `docs/kit/` and `docs/config.js` from both games (run `tools/web/nitro.sh` first).
- `node tools/web/test-page.cjs chrome rom/mkds.nds` runs the whole page in a browser (needs Playwright).
