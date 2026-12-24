# me.prx (kernel module for the ME probe build) and MkdsMe.S (the EBOOT's weak import stub)
TARGET = me
OBJS = me.o me_stub.o exports.o
BUILD_PRX = 1
PRX_EXPORTS = exports.exp
USE_KERNEL_LIBC = 1
USE_KERNEL_LIBS = 1
NO_FIXUP_IMPORTS = 1
CFLAGS = -O2 -G0 -Wall
ASFLAGS = $(CFLAGS)
LDFLAGS = -nostartfiles
PSPSDK ?= $(HOME)/pspdev/psp/sdk
include $(PSPSDK)/lib/build_prx.mak

MkdsMe.S: exports.exp
	psp-build-exports -s $<
