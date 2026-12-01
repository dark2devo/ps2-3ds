# ygo_pc -- the headless PC runner (host gcc).
#
#   make -C platform/pc-ygo -j16          # regenerate the C if needed, build
#   make -C platform/pc-ygo recomp        # force the ps2recomp run
#
# The generated C goes to build-ygo/recomp (derived from the game: never
# commit it); objects and the binary to build-ygo/pc.

ROOT    := $(abspath ../..)
GEN     := $(ROOT)/build-ygo/recomp
OUT     := $(ROOT)/build-ygo/pc
CC      ?= gcc
OPT     ?= -O1
CFLAGS  := $(OPT) -g -std=gnu99 -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation \
           -I$(ROOT)/ps2recomp/include -I$(ROOT)/ps2rt
GENFLAGS := $(OPT) -std=gnu99 -w -fno-strict-aliasing \
           -I$(ROOT)/ps2recomp/include -I$(GEN) -include $(ROOT)/ps2rt/rt_hook.h
HLE     := $(ROOT)/ps2rt/hle_funcs.txt
ENTRIES := $(ROOT)/ps2rt/entries.txt
ARGS    := $(ROOT)/ps2rt/recomp.args

RT_SRC  := $(wildcard $(ROOT)/ps2rt/*.c)
PF_SRC  := $(wildcard $(ROOT)/platform/pc-ygo/*.c)
RT_OBJ  := $(patsubst $(ROOT)/%.c,$(OUT)/%.o,$(RT_SRC) $(PF_SRC))

GEN_STAMP := $(GEN)/sources.txt
GEN_SRC  = $(addprefix $(GEN)/,$(shell cat $(GEN_STAMP) 2>/dev/null))
GEN_OBJ  = $(patsubst $(GEN)/%.c,$(OUT)/gen/%.o,$(GEN_SRC))

all: $(OUT)/ygo_pc

$(GEN_STAMP): $(HLE) $(ENTRIES) $(ARGS) $(wildcard $(ROOT)/ps2recomp/*.py)
	python3 -I $(ROOT)/ps2recomp/ps2recomp.py --hle $(HLE) \
	    --entries $(ENTRIES) $(shell grep -v '^#' $(ARGS)) -o $(GEN)

recomp:
	rm -f $(GEN_STAMP)
	$(MAKE) $(GEN_STAMP)

# the generated sources are known only after the generator ran
$(OUT)/ygo_pc: $(GEN_STAMP) $(RT_OBJ)
	$(MAKE) gen-objs
	$(CC) -o $@ $(RT_OBJ) $(GEN_OBJ) -lm

gen-objs: $(GEN_OBJ)

$(OUT)/gen/%.o: $(GEN)/%.c $(ROOT)/ps2recomp/include/ee_ops.h \
                $(ROOT)/ps2recomp/include/ee_ctx.h $(ROOT)/ps2rt/rt_hook.h
	@mkdir -p $(dir $@)
	$(CC) $(GENFLAGS) -c $< -o $@

$(OUT)/%.o: $(ROOT)/%.c $(wildcard $(ROOT)/ps2rt/*.h)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -rf $(OUT)

.PHONY: all recomp gen-objs clean
