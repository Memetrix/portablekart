#!/usr/bin/env bash
# What the page links with: the port's own objects, the PSP libraries and headers -> build/kit, then docs/kit.
# After "make gen" and "make psp" (tools/web/nitro.sh for the other game; from your dump: they give the EBOOT.PBP the page must reproduce byte for byte).
# Put Pyodide's pyodide.mjs, pyodide.asm.mjs, pyodide.asm.wasm, python_stdlib.zip and pyodide-lock.json in docs/pyodide.
set -e
cd "$(dirname "$0")/../.."; H=${PSPDEV:-$HOME/pspdev}; G=$H/lib/gcc/psp/15.2.0; ROOT=$PWD
for TREE in "$ROOT" "$ROOT/build/nitro"; do # (the second one: tools/web/nitro.sh)
cd "$TREE"; K=$PWD/build/kit; B=$PWD/build/psp
rm -rf "$K"; mkdir -p "$K"/{gi,si/machine,si/sys,lib,crt,rt,gen_h}
cp $G/include/stdint.h "$K/gi/"
for f in stdint.h machine/_default_types.h sys/features.h _newlib_version.h sys/_intsup.h sys/_stdint.h; do cp $H/psp/include/$f "$K/si/$f"; done
cp $H/psp/lib/crt0.o $G/crti.o $G/crtbegin.o $G/crtend.o $G/crtn.o "$K/crt/"
for l in pspgum pspgu pspaudio pspctrl psputility psppower psprtc pspdisplay pspge pspdebug m pspsdk c pspuser pspkernel gcc pthreadglue pthread cglue pspnet_inet pspnet_resolver pspmodinfo; do
  for d in $H/psp/sdk/lib $G $H/psp/lib; do [ -f $d/lib$l.a ] && { cp $d/lib$l.a "$K/lib/"; break; }; done
done
cp runtime/include/*.h "$K/gen_h/"
(cd "$B"; find runtime -name '*.o') | while read -r f; do mkdir -p "$K/rt/$(dirname "$f")"; cp "$B/$f" "$K/rt/$f"; done
find "$K/lib" "$K/crt" "$K/rt" -type f | while read -r f; do $H/bin/psp-strip -g "$f"; done
done
cd "$ROOT"; python3 tools/web/pack.py
