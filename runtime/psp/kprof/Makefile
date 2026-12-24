# kprof.prx (kernel module for the profiler build) and MkdsKprof.S (the EBOOT's import stubs)
TARGET = kprof
OBJS = kprof.o exports.o
BUILD_PRX = 1
PRX_EXPORTS = exports.exp
USE_KERNEL_LIBC = 1
USE_KERNEL_LIBS = 1
NO_FIXUP_IMPORTS = 1
CFLAGS = -O2 -G0 -Wall
LDFLAGS = -nostartfiles
PSPSDK ?= $(HOME)/pspdev/psp/sdk
include $(PSPSDK)/lib/build_prx.mak

MkdsKprof.S: exports.exp
	psp-build-exports -s $<
