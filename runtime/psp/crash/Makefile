# crash.prx (kernel module, every build: CPU exceptions to the game's crash log) and MkdsCrash.S
# (the EBOOT's import stub)
TARGET = crash
OBJS = crash.o crash_exc.o exports.o
BUILD_PRX = 1
PRX_EXPORTS = exports.exp
USE_KERNEL_LIBC = 1
USE_KERNEL_LIBS = 1
NO_FIXUP_IMPORTS = 1
CFLAGS = -O2 -G0 -Wall
LDFLAGS = -nostartfiles
PSPSDK ?= $(HOME)/pspdev/psp/sdk
include $(PSPSDK)/lib/build_prx.mak

MkdsCrash.S: exports.exp
	psp-build-exports -s $<
