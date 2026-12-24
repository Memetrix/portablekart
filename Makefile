# PortableKart
#   make psp       the PSP build in build/psp (needs PSPDEV; run make gen first)
#   make gen       recompile the game code (needs extracted/: python3 tools/nds/rom.py rom/mkds.nds extracted --code)
#   make host      headless host build for differential tests: build/host/mkds

PY      ?= python3
SEEDS   ?= tools/recomp/seeds.csv
GEN     := build/gen
GEN_C    = $(wildcard $(GEN)/*.c)

RT_C    := $(wildcard runtime/src/*.c)
HOST_C  := runtime/host/main.c runtime/host/net_host.c

HOST_CC     ?= clang
# macOS: the optional plat_user_profile hook (rt.h) stays undefined on the host
HOST_LDFLAGS ?= $(if $(filter Darwin,$(shell uname)),-Wl$(comma)-U$(comma)_plat_user_profile -Wl$(comma)-U$(comma)_gecheck_frame)
comma := ,
HOST_CFLAGS ?= -O1 -g -DRT_TRACE -fno-strict-aliasing -fwrapv -Iruntime/include -I$(GEN) -w


.PHONY: psp-crash
.PHONY: gen host hostprof hostcount hostmemsim hostsites hosticount hostbranch hostubsan clean

# the game's code with the native calling convention, callees up to 6 instructions copied into their
# callers (RECOMP_NATIVE=0 / RECOMP_INLINE_MAX=24 give the earlier legacy form)
RECOMP_NATIVE ?= 1
RECOMP_INLINE_MAX ?= 6
# the functions to compile; the others are interpreted (runtime/src/interp.c). HOT= compiles all of them:
# 9 MB of code instead of 3 (needs a PSP-2000), or a host build to count instructions (make hosticount)
HOT ?= tools/recomp/hot.txt
gen:
	RECOMP_NATIVE=$(filter-out 0,$(RECOMP_NATIVE)) RECOMP_INLINE_MAX=$(RECOMP_INLINE_MAX) \
	    $(PY) tools/recomp/recomp.py extracted/code $(GEN) $(if $(wildcard $(SEEDS)),--seeds $(SEEDS)) $(if $(HOT),--hot $(HOT))

HOST_DIR ?= build/host
HOST_OBJ = $(patsubst %.c,$(HOST_DIR)/%.o,$(GEN_C) $(RT_C) $(HOST_C))

# HOST_INSTR: flags for the runtime's own objects only (runtime/src: the instruction-count build hooks every
# runtime function entry into the guest instruction trace, host/main.c __cyg_profile_func_enter)
$(HOST_DIR)/%.o: %.c runtime/include/cpu.h runtime/include/recomp.h runtime/include/rt.h runtime/include/gx.h runtime/include/hle_fx.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_CFLAGS) $(if $(filter runtime/src/%,$<),$(HOST_INSTR)) -c $< -o $@

$(HOST_DIR)/mkds: $(HOST_OBJ)
	$(HOST_CC) -o $@ $^ -lz $(HOST_LDFLAGS)

host: $(HOST_DIR)/mkds

# optimised, no tracing: for profiling the generated code with the system profiler
hostprof:
	$(MAKE) host HOST_DIR=build/hostprof HOST_CFLAGS="-O2 -g -fno-strict-aliasing -fwrapv -Iruntime/include -I$(GEN) -w"

# calls per guest function (MKDS_COUNT=from:to prints the top callees per frame over that range)
hostcount:
	$(MAKE) host HOST_DIR=build/hostcount HOST_CFLAGS="-O1 -g -DRT_COUNT -fno-strict-aliasing -fwrapv -Iruntime/include -I$(GEN) -w"

# guest instructions per function (MKDS_ICOUNT=from:to prints the top 80 per frame)
hosticount:
	$(MAKE) host HOST_DIR=build/hosticount HOST_CFLAGS="-O1 -g -DRT_PROFILE -DRT_ICOUNT -fno-strict-aliasing -fwrapv -Iruntime/include -I$(GEN) -w" \
	    HOST_INSTR="-finstrument-functions-after-inlining"

# branch profile: how often each conditional guest instruction's condition held (outdir/branches.tsv)
hostbranch:
	$(MAKE) host HOST_DIR=build/hostbranch HOST_CFLAGS="-O1 -g -DRT_TRACE -DRT_BRANCH -fno-strict-aliasing -fwrapv -Iruntime/include -I$(GEN) -w"

# census of generic memory access sites: which memory each guest instruction reaches (outdir/sites.tsv)
hostsites:
	$(MAKE) host HOST_DIR=build/hostsites HOST_CFLAGS="-O1 -g -DRT_TRACE -DRT_SITES -fno-strict-aliasing -fwrapv -Iruntime/include -I$(GEN) -w"

# guest data accesses through a model of the PSP's data cache (MKDS_MEMSIM=from:to prints misses per frame)
hostmemsim:
	$(MAKE) host HOST_DIR=build/hostmemsim HOST_CFLAGS="-O1 -g -DRT_MEMSIM -fno-strict-aliasing -fwrapv -Iruntime/include -I$(GEN) -w"

# alignment check: the PSP faults on unaligned word/halfword accesses that x86/ARM hosts allow
hostubsan:
	$(MAKE) host HOST_DIR=build/hostubsan HOST_CC="clang -fsanitize=alignment" HOST_CFLAGS="-O1 -g -fno-strict-aliasing -fwrapv -Iruntime/include -I$(GEN) -w"

clean:
	rm -rf build/host

# --- PSP -------------------------------------------------------------------------------------
#   make psp      $(PSP_DIR)/EBOOT.PBP  (needs build/gen from `make gen`)

PSPDEV ?= $(HOME)/pspdev
PSPSDK := $(PSPDEV)/psp/sdk
PSPBIN := $(PSPDEV)/bin
PSP_CC := $(PSPBIN)/psp-gcc

PSP_EXTRA ?= -DRT_TRUST_SITES
PSP_CFLAGS := $(PSP_EXTRA) -O2 -G0 -march=allegrex -ffixed-23 -fno-strict-aliasing -fwrapv -ffp-contract=off -Iruntime/include -I$(GEN) \
              -I$(PSPSDK)/include -D_PSP_FW_VERSION=600 -w
PSP_RT_C := $(filter-out runtime/src/render3d_soft.c,$(RT_C)) runtime/psp/main.c runtime/psp/render3d_ge.c runtime/psp/obj_ge.c \
            runtime/psp/bg_ge.c runtime/psp/radar.c runtime/psp/ui.c runtime/psp/net_psp.c runtime/psp/audio.c runtime/psp/hud_up.c runtime/psp/mic.c
PSP_RT_S := runtime/psp/memstub.S runtime/psp/crash/MkdsCrash.S runtime/psp/net/MkdsNet.S $(if $(PSP_KPROF),runtime/psp/kprof/MkdsKprof.S) $(if $(PSP_ME),runtime/psp/me/MkdsMe.S)
PSP_OBJ = $(patsubst %.c,$(PSP_DIR)/%.o,$(GEN_C) $(PSP_RT_C)) $(patsubst %.S,$(PSP_DIR)/%.o,$(PSP_RT_S))
PSP_DIR ?= build/psp
PSP_LIBS := -lpspgum -lpspgu -lpspaudio -lpspctrl -lpsputility -lpsppower -lpsprtc -lpspdisplay -lpspge -lpspdebug -lm -lpspsdk -lc \
            -lpspuser -lpspkernel

# every system function the program imports, asked for up front: the linker then takes each library's stubs
# in one piece. Taken in two passes they end up in two places, and the import table can only describe the
# first (psp-fixup-imports' "stubs out of order"): calls through the others reach the wrong function.
PSP_IMPORTS = $(addprefix -Wl$(comma)-u$(comma),$(shell cat runtime/psp/imports.txt))

# GEN_OPT: optimisation of the generated game code (the instruction cache is 16 KB: -Os is smaller)
GEN_OPT ?= -O2
$(PSP_DIR)/$(GEN)/%.o: $(GEN)/%.c runtime/include/cpu.h runtime/include/recomp.h runtime/include/rt.h runtime/include/hle_fx.h
	@mkdir -p $(dir $@)
	$(PSP_CC) $(PSP_CFLAGS) $(GEN_OPT) -c $< -o $@

$(PSP_DIR)/%.o: %.c runtime/include/cpu.h runtime/include/recomp.h runtime/include/rt.h runtime/include/gx.h \
                runtime/include/gpu2d.h runtime/psp/bg_ge.h runtime/psp/obj_ge.h
	@mkdir -p $(dir $@)
	$(PSP_CC) $(PSP_CFLAGS) -c $< -o $@

# ui.c #includes its drawing (ui_look.c), skin (ui_skin.c) and font files: a change to one alone rebuilds
# it (wildcard: a file that has not landed yet is no prerequisite)
# ui.c without -w (it has no warnings) and with an overwritten designated initializer as an error: two piece
# indices on one slot silently dropped the RECORDS arrow (-w hid it)
$(PSP_DIR)/runtime/psp/ui.o: PSP_CFLAGS := $(filter-out -w,$(PSP_CFLAGS)) -Werror=override-init
$(PSP_DIR)/runtime/psp/ui.o: $(wildcard runtime/psp/ui_look.c runtime/psp/ui_skin.c runtime/psp/ui.h runtime/psp/ui_font.h \
                             runtime/psp/ui_soft_font.h)

$(PSP_DIR)/%.o: %.S
	@mkdir -p $(dir $@)
	$(PSP_CC) -march=allegrex -I$(PSPSDK)/include -c $< -o $@

$(PSP_DIR)/mkds.elf: $(PSP_OBJ) runtime/psp/imports.txt
	$(PSP_CC) -G0 -fno-lto $(PSP_IMPORTS) -L$(PSPSDK)/lib -Wl,-zmax-page-size=128 -Wl,-Map,$(PSP_DIR)/mkds.map $(PSP_OBJ) $(PSP_LIBS) -o $@
	@$(PSPBIN)/psp-fixup-imports $@ > $@.fix 2>&1; cat $@.fix; if [ -s $@.fix ]; then echo "imports out of order: add the missing ones to runtime/psp/imports.txt"; rm -f $@; exit 1; fi

PSP_TITLE ?= PortableKart
$(PSP_DIR)/PARAM.SFO:
	@mkdir -p $(PSP_DIR)
	$(PSPBIN)/mksfoex -d MEMSIZE=1 '$(PSP_TITLE)' $@

$(PSP_DIR)/EBOOT.PBP: $(PSP_DIR)/mkds.elf $(PSP_DIR)/PARAM.SFO assets/xmb/ICON0.PNG assets/xmb/PIC1.PNG
	$(PSPBIN)/psp-strip $(PSP_DIR)/mkds.elf -o $(PSP_DIR)/mkds.strip.elf
	$(PSPBIN)/pack-pbp $@ $(PSP_DIR)/PARAM.SFO assets/xmb/ICON0.PNG NULL NULL assets/xmb/PIC1.PNG NULL $(PSP_DIR)/mkds.strip.elf NULL

.PHONY: psp pspprof
# crash.prx (runtime/psp/crash) is opt-in, for hardware debugging only: PPSSPP, a target platform,
# crashes when it registers its exception handler, so releases never carry it (make psp-crash adds it)
psp: $(PSP_DIR)/EBOOT.PBP $(PSP_DIR)/net.prx $(PSP_DIR)/pk_nodes.txt
	@rm -f $(PSP_DIR)/crash.prx
psp-crash: psp $(PSP_DIR)/crash.prx

# crash.prx next to every EBOOT: CPU faults on the console reach mkds.log (runtime/psp/crash)
runtime/psp/crash/crash.prx: runtime/psp/crash/crash.c runtime/psp/crash/crash_exc.S runtime/psp/crash/exports.exp
	env PATH="$(PSPBIN):$$PATH" $(MAKE) -C runtime/psp/crash crash.prx
# net.prx next to the EBOOT: multiplayer's network, loaded only when the player opens multiplayer
runtime/psp/net/net.prx: runtime/psp/net/net.c runtime/psp/net/exports.exp
	env PATH="$(PSPBIN):$$PATH" $(MAKE) -C runtime/psp/net net.prx
$(PSP_DIR)/net.prx: runtime/psp/net/net.prx
	@mkdir -p $(PSP_DIR)
	cp $< $@

$(PSP_DIR)/crash.prx: runtime/psp/crash/crash.prx
	@mkdir -p $(PSP_DIR)
	cp $< $@

# sampling-profiler build in its own directory: build/pspprof/EBOOT.PBP, with kprof.prx (the CPU's
# hardware event counters; used when the switch file mkds_kprof is next to the EBOOT)
PSPPROF_DIR ?= build/pspprof
pspprof:
	env PATH="$(PSPBIN):$$PATH" $(MAKE) -C runtime/psp/kprof
	$(MAKE) psp PSP_EXTRA=-DRT_PROFILE PSP_KPROF=1 PSP_DIR=$(PSPPROF_DIR) PSP_TITLE='PortableKart profile'
	cp runtime/psp/kprof/kprof.prx $(PSPPROF_DIR)/kprof.prx

# the sound test: the same program under its own name, for a game folder named ...SND (MKDSSND), where
# native sound is on (runtime/psp/audio.c)
.PHONY: pspsnd
pspsnd: psp
	@mkdir -p build/pspsnd
	$(PSPBIN)/mksfoex -d MEMSIZE=1 'PortableKart sound test' build/pspsnd/PARAM.SFO
	$(PSPBIN)/pack-pbp build/pspsnd/EBOOT.PBP build/pspsnd/PARAM.SFO assets/xmb/ICON0.PNG NULL NULL assets/xmb/PIC1.PNG NULL $(PSP_DIR)/mkds.strip.elf NULL
	cp $(PSP_DIR)/crash.prx build/pspsnd/

# the ME probe (docs/design/NATIVE_AUDIO.md): the sound test plus me.prx, which starts a counting loop on
# the Media Engine when the switch file mkds_me is next to the EBOOT; the result goes to mkds.log
PSPME_DIR ?= build/pspme
.PHONY: pspme
pspme:
	env PATH="$(PSPBIN):$$PATH" $(MAKE) -C runtime/psp/me
	$(MAKE) psp PSP_EXTRA=-DMKDS_ME PSP_ME=1 PSP_DIR=$(PSPME_DIR) PSP_TITLE='PortableKart ME probe'
	cp runtime/psp/me/me.prx $(PSPME_DIR)/me.prx

# the node list shipped next to the EBOOT (runtime/psp/net_psp.c; the community can replace the file)
$(PSP_DIR)/pk_nodes.txt: assets/net/pk_nodes.txt
	@mkdir -p $(PSP_DIR)
	cp $< $@
