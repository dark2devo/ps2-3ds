# ygo_pc -- the headless PC runner (host gcc).
#
#   make -C platform/pc-ygo -j16          # regenerate the C if needed, build
#   make -C platform/pc-ygo recomp        # force the ps2recomp run
#   make -C platform/pc-ygo -j16 VU_EXACT=1   # -> ygo_pc_exact, exact VU floats
#
# Generated C (derived from the game: never commit it): the EE code in
# build-ygo/recomp, the VU microcode in build-ygo/vu-fast (vu with
# VU_EXACT=1). Objects and the binary
# go to build-ygo/pc.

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
OUT     := $(ROOT)/build-ygo/pc
CC      ?= gcc
OPT     ?= -O1
INC     := -I$(ROOT)/ps2recomp/include -I$(ROOT)/ps2rt -I$(ROOT)/ps2recomp/vu \
           -I$(ROOT)/gs
CFLAGS  := $(OPT) -g -std=gnu99 -Wall -Wextra -Wno-unused-parameter -DVU_PROFILE \
           -Wno-format-truncation $(INC)
GENFLAGS := $(OPT) -std=gnu99 -w -fno-strict-aliasing \
           -I$(ROOT)/ps2recomp/include -I$(GEN) -include $(ROOT)/ps2rt/rt_hook.h
VUFLAGS := $(OPT) -std=gnu99 -w -fno-math-errno -ffp-contract=off \
           -I$(ROOT)/ps2recomp/vu -I$(VUGEN)
HLE     := $(ROOT)/ps2rt/hle_funcs.txt
ENTRIES := $(ROOT)/ps2rt/entries.txt
ARGS    := $(ROOT)/ps2rt/recomp.args

RT_SRC  := $(wildcard $(ROOT)/ps2rt/*.c) $(wildcard $(ROOT)/platform/pc-ygo/*.c) \
           $(ROOT)/ps2recomp/vu/vu_runtime.c $(ROOT)/ps2recomp/vu/vu_native.c $(ROOT)/ps2recomp/vu/vu_hle.c \
           $(addprefix $(ROOT)/gs/,gs_mem.c gs_gif.c gs_draw.c gs_display.c gs_hw.c gs_texpack.c)
RT_OBJ  := $(patsubst $(ROOT)/%.c,$(OUT)/%.o,$(RT_SRC))
RT_HDR  := $(wildcard $(ROOT)/ps2rt/*.h $(ROOT)/gs/*.h $(ROOT)/ps2recomp/vu/*.h \
           $(ROOT)/ps2recomp/include/*.h)

GEN_STAMP := $(GEN)/sources.txt
GEN_SRC  = $(addprefix $(GEN)/,$(shell cat $(GEN_STAMP) 2>/dev/null))
GEN_OBJ  = $(patsubst $(GEN)/%.c,$(OUT)/gen/%.o,$(GEN_SRC))
VU_STAMP := $(VUGEN)/vu_modules.c
VU_SRC   = $(wildcard $(VUGEN)/vu_blk_*.c) $(VU_STAMP)
VU_OBJ   = $(patsubst $(VUGEN)/%.c,$(OUT)/$(VUDIR)/%.o,$(VU_SRC))

BIN     := $(OUT)/ygo_pc$(if $(filter 1,$(VU_EXACT)),_exact)

all: $(BIN)

$(GEN_STAMP): $(HLE) $(ENTRIES) $(ARGS) $(wildcard $(ROOT)/ps2recomp/*.py)
	python3 -I $(ROOT)/ps2recomp/ps2recomp.py --hle $(HLE) \
	    --entries $(ENTRIES) $(shell grep -v '^#' $(ARGS)) -o $(GEN)

$(VU_STAMP): $(ROOT)/ps2recomp/vu/vurecomp.py
	python3 -I $(ROOT)/ps2recomp/vu/vurecomp.py $(VUARGS) -o $(VUGEN)

recomp:
	rm -f $(GEN_STAMP)
	$(MAKE) $(GEN_STAMP)

# the generated sources are known only after the generators ran
$(BIN): $(GEN_STAMP) $(VU_STAMP) $(RT_OBJ)
	$(MAKE) gen-objs
	$(CC) -o $@ $(RT_OBJ) $(GEN_OBJ) $(VU_OBJ) -lm -lpthread

gen-objs: $(GEN_OBJ) $(VU_OBJ)

$(OUT)/gen/%.o: $(GEN)/%.c $(ROOT)/ps2recomp/include/ee_ops.h \
                $(ROOT)/ps2recomp/include/ee_ctx.h $(ROOT)/ps2rt/rt_hook.h
	@mkdir -p $(dir $@)
	$(CC) $(GENFLAGS) -c $< -o $@

$(OUT)/$(VUDIR)/%.o: $(VUGEN)/%.c $(ROOT)/ps2recomp/vu/vu_state.h \
               $(ROOT)/ps2recomp/vu/vu_float.h
	@mkdir -p $(dir $@)
	$(CC) $(VUFLAGS) -c $< -o $@

# the native VU modules: float ops exactly as written (no contraction)
$(OUT)/ps2recomp/vu/vu_native.o $(OUT)/ps2recomp/vu/vu_hle.o: CFLAGS += -ffp-contract=off -fno-math-errno

$(OUT)/%.o: $(ROOT)/%.c $(RT_HDR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -rf $(OUT)

.PHONY: all recomp gen-objs clean
