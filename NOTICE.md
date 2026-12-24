# Credits and licences

The port (runtime, recompiler, native UI, lobby server, builder page) is GPL-3.0, see `LICENSE`.

The builder page also serves these programs and libraries, unmodified:

| Part | Version | Licence |
| --- | --- | --- |
| GCC for PSP (`docs/tools/cc1`) | [pspdev/gcc](https://github.com/pspdev/gcc) `1a33997924916ff5a6f61b64179ff9c8921f46c6`, 15.2.0 | GPL-3.0, runtime parts with the GCC Runtime Library Exception |
| GNU Binutils for PSP (`as`, `ld`, `strip`) | [pspdev/binutils-gdb](https://github.com/pspdev/binutils-gdb) `a8b53fe2b5825fa86337623c743d21a19aeb0daf`, 2.44 | GPL-3.0 |
| GMP 6.3.0, MPFR 4.2.2, MPC 1.3.1 (inside `cc1`) | ftp.gnu.org | LGPL-3.0 |
| PSPSDK (`fixup`, libraries in the kit) | [pspdev/pspsdk](https://github.com/pspdev/pspsdk) `314b2083f2e1eaf145fc5de342736336fe1f0148` | BSD, `licenses/PSPSDK.txt` |
| newlib (libraries and headers in the kit) | [pspdev/newlib](https://github.com/pspdev/newlib) `9e0a073634ad73e8e088f2e071c55a9fe5d39709` | BSD-style, `licenses/newlib.txt` |
| pthread-embedded (library in the kit) | [pspdev/pthread-embedded](https://github.com/pspdev/pthread-embedded) `97fe4ce006b420894f2bcaeb530d1f1f53111fc2` | LGPL-2.1, `licenses/pthread-embedded.txt`. The kit has every object file, so you can link with your own version. |
| Pyodide 314.0.8 (`docs/pyodide`) | [pyodide](https://github.com/pyodide/pyodide) | MPL-2.0; CPython under the PSF licence |

The programs were compiled to WebAssembly with Emscripten 4.0.20 by `tools/web/toolchain.sh`. The complete source archives of GCC, Binutils, GMP, MPFR, MPC, PSPSDK and pthread-embedded are attached to the [toolchain-sources](https://github.com/Memetrix/portablekart/releases/tag/toolchain-sources) release.

The port's menus use the Nunito typeface (`licenses/Nunito-OFL.txt`), the builder page uses Barlow Condensed, Cutive and Kalam (`licenses/BarlowCondensed-OFL.txt`, `licenses/Cutive-OFL.txt`, `licenses/Kalam-OFL.txt`), all under the SIL Open Font License 1.1.

Hardware behaviour was checked against GBATEK and, for some sound and geometry details, against how melonDS behaves.

The page's pictures were modelled and rendered for this project; none come from the game. The Bureau of Unlicensed Fun is a parody and does not exist.
