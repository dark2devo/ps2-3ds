# libygo.a -- the recompiled game for the New 3DS (devkitARM): the
# generated EE code (build-ygo/recomp) and VU microcode (build-ygo/vu), the
# HLE runtime (ps2rt/), the GS model (gs/), the VU runtime and this
# directory's platform layer. ygo3ds/Makefile links it into the app when it
# exists (tools/build_ygo_cia.sh builds both).
#
#   make -C platform/3ds-ygo -j16
#
# Generated C (derived from the game: never commit it) comes from the same
# generators as platform/pc-ygo; objects and the library go to build-ygo/3ds.
#
# Flags per group (docs/ygo/3ds.md, "Build"): -O2 everywhere. For the EE
# code -O2 is as small as -O1 (323 KB vs 320 KB of .text for recomp_010.c;
# -Os 283 KB) and is the hot path; the VU code is 3.9 MB at -O2 vs 1.5 MB
# at -Os, but it is per-vertex work and the 178 MB memory mode has room.

ifeq ($(strip $(DEVKITARM)),)
$(error "Please set DEVKITARM in your environment (source /etc/profile.d/devkit-env.sh)")
endif

ROOT    := $(abspath ../..)
GEN     := $(ROOT)/build-ygo/recomp
# VU microcode: the fast mode by default (host float32, MAC/status flags
# only where a read can see them; docs/ygo/vu-microcode.md); VU_EXACT=1
# for the exact PS2 float model, the reference
VU_EXACT ?= 0
ifeq ($(VU_EXACT),1)
VUDIR   := vu
VUARGS  :=
else
VUDIR   := vu-fast
VUARGS  := --fast
endif
VUGEN   := $(ROOT)/build-ygo/$(VUDIR)
# PROF=1: the EE profile (ee_prof.h, prof3ds.c), built apart in 3ds-prof
PROF    ?= 0
OUT     := $(ROOT)/build-ygo/3ds$(if $(filter 1,$(PROF)),-prof)
LIB     := $(OUT)/libygo.a

PREFIX  := $(DEVKITARM)/bin/arm-none-eabi-
CC      := $(PREFIX)gcc
AR      := $(PREFIX)gcc-ar
CTRULIB ?= $(DEVKITPRO)/libctru

ARCH    := -march=armv6k -mtune=mpcore -mfloat-abi=hard -mtp=soft
OPT     ?= -O2
GENOPT  ?= -O2
PROBE   ?= 0
VUOPT   ?= -O2
INC     := -I$(ROOT)/ps2recomp/include -I$(ROOT)/ps2rt -I$(ROOT)/ps2recomp/vu \
           -I$(ROOT)/gs -I$(CTRULIB)/include
CFLAGS  := $(ARCH) $(OPT) -g -std=gnu99 -Wall -Wno-unused-parameter \
           -Wno-format-truncation -ffunction-sections -D__3DS__ -DEE_PROF=$(PROF) $(INC)
# a section a function: the app is linked with the hot ones together
# (hot_funcs.txt, tools/ygo_hot_order.py; $(OUT)/order.ld)
GENFLAGS := $(ARCH) $(GENOPT) -ffunction-sections -std=gnu99 -w -fno-strict-aliasing -DEE_PROF=$(PROF) -DEE_PROBE=$(PROBE) \
           -I$(ROOT)/ps2recomp/include -I$(GEN) -include $(ROOT)/ps2rt/rt_hook.h
VUFLAGS := $(ARCH) $(VUOPT) -std=gnu99 -w -fno-math-errno -ffp-contract=off \
           -I$(ROOT)/ps2recomp/vu -I$(VUGEN)
HLE     := $(ROOT)/ps2rt/hle_funcs.txt
ENTRIES := $(ROOT)/ps2rt/entries.txt
ARGS    := $(ROOT)/ps2rt/recomp.args

RT_SRC  := $(wildcard $(ROOT)/ps2rt/*.c) $(wildcard $(ROOT)/platform/3ds-ygo/*.c) \
           $(ROOT)/ps2recomp/vu/vu_runtime.c $(ROOT)/ps2recomp/vu/vu_native.c $(ROOT)/ps2recomp/vu/vu_hle.c \
           $(addprefix $(ROOT)/gs/,gs_mem.c gs_gif.c gs_draw.c gs_display.c gs_hw.c gs_hw_pica.c gs_texpack.c)
RT_OBJ  := $(patsubst $(ROOT)/%.c,$(OUT)/%.o,$(RT_SRC)) \
           $(OUT)/platform/3ds-ygo/coro_arm.o $(OUT)/platform/3ds-ygo/gs_pica.shbin.o
RT_HDR  := $(wildcard $(ROOT)/ps2rt/*.h $(ROOT)/gs/*.h $(ROOT)/ps2recomp/vu/*.h \
           $(ROOT)/platform/3ds-ygo/*.h $(ROOT)/ps2recomp/include/*.h)

GEN_STAMP := $(GEN)/sources.txt
GEN_SRC  = $(addprefix $(GEN)/,$(shell cat $(GEN_STAMP) 2>/dev/null))
GEN_OBJ  = $(patsubst $(GEN)/%.c,$(OUT)/gen/%.o,$(GEN_SRC))
VU_STAMP := $(VUGEN)/vu_modules.c
VU_SRC   = $(wildcard $(VUGEN)/vu_blk_*.c) $(VU_STAMP)
VU_OBJ   = $(patsubst $(VUGEN)/%.c,$(OUT)/$(VUDIR)/%.o,$(VU_SRC))

ORDER := $(dir $(LIB))order.ld
all: $(LIB) $(ORDER)

# (the entry stays first)
$(ORDER): $(ROOT)/platform/3ds-ygo/hot_funcs.txt $(ROOT)/platform/3ds-ygo/Makefile
	@mkdir -p $(dir $@)
	awk 'BEGIN { print ".text : {\n*(.crt0)\n*(.init)" } /^[0-9a-f]/ { print "*(.text.f_" $$1 ")" } \
	     END { print "}" }' $< > $@

$(GEN_STAMP): $(HLE) $(ENTRIES) $(ARGS) $(wildcard $(ROOT)/ps2recomp/*.py)
	python3 -I $(ROOT)/ps2recomp/ps2recomp.py --hle $(HLE) \
	    --entries $(ENTRIES) $(shell grep -v '^#' $(ARGS)) -o $(GEN)

$(VU_STAMP): $(ROOT)/ps2recomp/vu/vurecomp.py
	python3 -I $(ROOT)/ps2recomp/vu/vurecomp.py $(VUARGS) -o $(VUGEN)

# the generated sources are known only after the generators ran
# a switch of VU mode relinks the library
VU_MODE := $(OUT)/$(VUDIR).mode
$(shell mkdir -p $(OUT); [ -f $(VU_MODE) ] || { rm -f $(OUT)/vu*.mode; touch $(VU_MODE); })

$(LIB): $(GEN_STAMP) $(VU_STAMP) $(RT_OBJ) $(VU_MODE)
	$(MAKE) gen-objs
	rm -f $@
	@$(AR) rcs $@ $(RT_OBJ) $(GEN_OBJ) $(VU_OBJ)
	@$(PREFIX)size -t $(RT_OBJ) $(GEN_OBJ) $(VU_OBJ) | tail -1 | \
	    awk '{ printf "libygo.a: text %.1f MB, data %.1f MB, bss %.1f MB\n", \
	           $$1 / 1048576, $$2 / 1048576, $$3 / 1048576 }'

gen-objs: $(GEN_OBJ) $(VU_OBJ)

# the GS stage (gs/ and its PICA back end) is the GS thread's work: -O3
# (ARM mode, -mtune=mpcore, VFPv2 hard float as everywhere: devkitARM's
# armv6k default FPU is vfp)
$(OUT)/gs/%.o: CFLAGS += $(GSOPT)
$(OUT)/platform/3ds-ygo/gs_pica.o: CFLAGS += $(GSOPT)
GSOPT ?= -O3

$(OUT)/gen/%.o: $(GEN)/%.c $(ROOT)/ps2recomp/include/ee_ops.h \
                $(ROOT)/ps2recomp/include/ee_ctx.h $(ROOT)/ps2rt/rt_hook.h
	@mkdir -p $(dir $@)
	@echo $(notdir $<)
	@$(CC) $(GENFLAGS) -c $< -o $@

$(OUT)/$(VUDIR)/%.o: $(VUGEN)/%.c $(ROOT)/ps2recomp/vu/vu_state.h \
               $(ROOT)/ps2recomp/vu/vu_float.h
	@mkdir -p $(dir $@)
	@echo $(notdir $<)
	@$(CC) $(VUFLAGS) -c $< -o $@

# the native VU modules: float ops exactly as written (no contraction);
# -O3 unrolls the loops over lanes: 17-28 % fewer instructions than -O2
$(OUT)/ps2recomp/vu/vu_native.o $(OUT)/ps2recomp/vu/vu_hle.o: CFLAGS += -O3 -ffp-contract=off -fno-math-errno

# the log's build time and commit: made afresh at every make, whatever
# else changed (run 26's log gave the time of an earlier build)
$(OUT)/platform/3ds-ygo/game3ds.o: FORCE
$(OUT)/platform/3ds-ygo/game3ds.o: CFLAGS += \
    -DYGO_REV='"$(shell git -C $(ROOT) describe --always --dirty --exclude=* 2>/dev/null)"'
FORCE:

$(OUT)/%.o: $(ROOT)/%.c $(RT_HDR)
	@mkdir -p $(dir $@)
	@echo $(notdir $<)
	@$(CC) $(CFLAGS) -c $< -o $@

$(OUT)/%.o: $(ROOT)/%.s
	@mkdir -p $(dir $@)
	@echo $(notdir $<)
	@$(CC) $(ARCH) -c $< -o $@

# the GS back end's vertex shaders, one DVLB (picasso, then bin2s:
# gs_pica_shbin[]): DVLE 0 for the CPU's vertices, DVLE 1 for the VU1
# chains taken over (gs_pica_hle.v.pica), DVLE 2 a hardware test of
# those (gs_pica_hlemin.v.pica, hletest=5)
$(OUT)/platform/3ds-ygo/gs_pica.shbin.o: $(ROOT)/platform/3ds-ygo/gs_pica.v.pica \
                                         $(ROOT)/platform/3ds-ygo/gs_pica_hle.v.pica \
                                         $(ROOT)/platform/3ds-ygo/gs_pica_hlemin.v.pica
	@mkdir -p $(dir $@)
	@echo $(notdir $<)
	@$(DEVKITPRO)/tools/bin/picasso -o $(OUT)/platform/3ds-ygo/gs_pica.shbin $^
	@cd $(OUT)/platform/3ds-ygo && $(DEVKITPRO)/tools/bin/bin2s gs_pica.shbin > gs_pica.shbin.s
	@$(CC) $(ARCH) -c $(OUT)/platform/3ds-ygo/gs_pica.shbin.s -o $@

# for tools/ygo_builder_pack.py: what the builder's package takes from here
rt: $(RT_OBJ) $(ORDER)

print-builder:
	@echo "gen_flags $(GENFLAGS)"
	@echo "vu_flags $(VUFLAGS)"
	@echo "rt_obj $(RT_OBJ)"
	@echo "recomp_args $(shell grep -v '^#' $(ARGS))"

clean:
	rm -rf $(OUT)

# (rt: our own objects, without the game's: no disc needed)
.PHONY: all rt gen-objs print-builder clean FORCE
