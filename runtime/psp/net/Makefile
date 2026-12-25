# net.prx: the PSP's network for multiplayer (Wi-Fi to a lobby node, ad hoc), a user module the
# EBOOT loads only when the player opens multiplayer, so the EBOOT itself imports nothing from the
# PSP's network libraries (docs/net/DESIGN.md). MkdsNet.S is the EBOOT's (weak) import stub.
TARGET = net
OBJS = net.o exports.o
BUILD_PRX = 1
PRX_EXPORTS = exports.exp
CFLAGS = -O2 -G0 -Wall
LIBS = -lpspnet_adhocctl -lpspnet_adhoc -lpspnet_resolver -lpspnet_apctl -lpspnet_inet -lpspnet -lpsputility -lpsppower
PSPSDK ?= $(HOME)/pspdev/psp/sdk
include $(PSPSDK)/lib/build_prx.mak

MkdsNet.S: exports.exp
	psp-build-exports -s $<
