#!/usr/bin/env bash
# The PSP compiler, assembler, linker and strip as WebAssembly, for docs/tools/. Needs Emscripten (4.0.20 was used)
# on PATH, a native PSPDEV toolchain of the same version, and the sources unpacked in $W/src/{gcc,binutils,gmp,mpfr,mpc,pspsdk}
# (exact versions: NOTICE.md; archives: the release "toolchain-sources").
#   W=/path/to/work PSPDEV=~/pspdev tools/web/toolchain.sh
set -e
: "${W:?work folder}"; PSPDEV=${PSPDEV:-$HOME/pspdev}; HERE=$(cd "$(dirname "$0")/../.." && pwd); P=$W/prefix; OUT=$HERE/docs/tools
export ac_cv_func_psignal=yes ac_cv_have_decl_basename=yes
B=$(sh "$W/src/gcc/config.guess"); HOST=wasm32-unknown-emscripten; J=${J:-6}
BCC=${CC_FOR_BUILD:-/usr/bin/cc}; BCXX=${CXX_FOR_BUILD:-/usr/bin/c++}
mkdir -p "$W"/b/{gmp,mpfr,mpc,bu,gcc} "$OUT"
cd "$W/b/gmp";  emconfigure ../../src/gmp/configure  --build=$B --host=$HOST --disable-assembly --disable-shared --prefix=$P CC_FOR_BUILD=$BCC CFLAGS=-O2; emmake make -j$J install
cd "$W/b/mpfr"; emconfigure ../../src/mpfr/configure --build=$B --host=$HOST --disable-shared --with-gmp=$P --prefix=$P CFLAGS=-O2; emmake make -j$J install
cd "$W/b/mpc";  emconfigure ../../src/mpc/configure  --build=$B --host=$HOST --disable-shared --with-gmp=$P --with-mpfr=$P --prefix=$P CFLAGS=-O2; emmake make -j$J install
export PATH=$PSPDEV/bin:$PATH
cd "$W/b/bu"; emconfigure ../../src/binutils/configure --build=$B --host=$HOST --target=psp --disable-gdb --disable-sim --disable-gprofng --disable-nls --disable-werror --disable-plugins --without-zstd --with-system-zlib=no --disable-shared --enable-static CFLAGS="-O2" CC_FOR_BUILD=$BCC
emmake make -k -j$J all-gas all-ld all-binutils MAKEINFO=true || true   # (tools not used here may fail)
cd "$W/b/gcc"; emconfigure ../../src/gcc/configure --build=$B --host=$HOST --target=psp --prefix=/pspdev --enable-languages=c --with-float=hard --with-newlib --disable-libssp --disable-multilib --enable-threads=posix --disable-tls --disable-nls --disable-bootstrap --disable-plugin --disable-lto --disable-libcc1 --with-gmp=$P --with-mpfr=$P --with-mpc=$P CFLAGS=-O2 CXXFLAGS=-O2 CC_FOR_BUILD=$BCC CXX_FOR_BUILD=$BCXX
emmake make -k -j$J all-gcc MAKEINFO=true || true   # (gcov-tool does not link; cc1 does)
F="-O2 -sALLOW_MEMORY_GROWTH=1 -sMAXIMUM_MEMORY=4GB -sINITIAL_MEMORY=64MB -sSTACK_SIZE=32MB -sMODULARIZE=1 -sINVOKE_RUN=0 -sEXIT_RUNTIME=0 -sFORCE_FILESYSTEM=1 -sEXPORTED_RUNTIME_METHODS=FS,callMain -sENVIRONMENT=web,worker,node -sASSERTIONS=0 -g0 -sEXPORT_NAME=createTool"
relink() { cd "$1"; rm -f $2 $2.wasm; emmake make $2 LDFLAGS="$F" MAKEINFO=true; cp $2.wasm "$OUT/$3.wasm"; sed "s/$2\.wasm/$3.wasm/g" $2 > "$OUT/$3.js"; }
relink "$W/b/gcc/gcc" cc1 cc1; relink "$W/b/bu/gas" as-new as; relink "$W/b/bu/ld" ld-new ld; relink "$W/b/bu/binutils" strip-new strip
mkdir -p "$W/fx"; printf '#define HAVE_STDINT_H 1\n#define HAVE_INTTYPES_H 1\n#define HAVE_SYS_TYPES_H 1\n#define PACKAGE_VERSION "1"\n' > "$W/fx/config.h"
cd "$W/src/pspsdk/tools"; emcc -w $F -I"$W/fx" psp-fixup-imports.c getopt_long.c sha1.c -o "$OUT/fixup.js"
