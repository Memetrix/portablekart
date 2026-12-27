#!/usr/bin/env bash
# The CTGP Nitro variant: this tree with nitro/port.patch in build/nitro, built from the player's own Nitro image
# (rom/nitro.nds, SHA-1 in tools/nds/rom.py). Then kit.sh packs both games for the page.
set -e
cd "$(dirname "$0")/../.."; T=$PWD/build/nitro
rm -rf "$T"; mkdir -p "$T"
git ls-files Makefile runtime tools assets | tar cf - -T - | tar xf - -C "$T"
patch -s -p1 -d "$T" < nitro/port.patch
python3 tools/nds/rom.py rom/nitro.nds "$T/extracted" --code
make -C "$T" gen
make -C "$T" -j"${JOBS:-8}" psp PSP_TITLE='PortableKart Nitro'
