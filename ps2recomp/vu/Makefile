# Host build of the recompiled VU modules and their test driver.
#
#   python3 -I ps2recomp/vu/vurecomp.py        # generate build-ygo/vu/*.c
#   make -C ps2recomp/vu -j16                  # -> build-ygo/vu/vu_check
#
# tools/ygo_vu_check.py does both. The generated sources are derived from
# the game and live in build-ygo/ (gitignored).

ROOT   := ../..
GEN    := $(ROOT)/build-ygo/vu
OBJ    := $(GEN)/obj
CC     ?= gcc
CFLAGS ?= -std=c99 -O1 -Wall -Wextra
CFLAGS += -I. -I$(GEN)

GENSRC := $(wildcard $(GEN)/vu_blk_*.c) $(GEN)/vu_modules.c
OBJS   := $(patsubst $(GEN)/%.c,$(OBJ)/%.o,$(GENSRC)) \
          $(OBJ)/vu_runtime.o $(OBJ)/vu_native.o $(OBJ)/vu_hle.o $(OBJ)/vu_check_main.o

$(GEN)/vu_check: $(OBJS)
	$(CC) -o $@ $^ -lm

$(OBJ)/%.o: $(GEN)/%.c vu_state.h vu_float.h | $(OBJ)
	$(CC) $(CFLAGS) -c -o $@ $<

$(OBJ)/vu_runtime.o: vu_runtime.c vu_hle.h vu_state.h vu_float.h | $(OBJ)
	$(CC) $(CFLAGS) -c -o $@ $<

$(OBJ)/vu_native.o: vu_native.c vu_state.h vu_float.h | $(OBJ)
	$(CC) $(CFLAGS) -ffp-contract=off -c -o $@ $<

$(OBJ)/vu_hle.o: vu_hle.c vu_hle.h vu_state.h vu_float.h | $(OBJ)
	$(CC) $(CFLAGS) -ffp-contract=off -c -o $@ $<

$(OBJ)/vu_check_main.o: test/vu_check_main.c vu_state.h vu_float.h | $(OBJ)
	$(CC) $(CFLAGS) -c -o $@ $<

$(OBJ):
	mkdir -p $@

clean:
	rm -rf $(OBJ) $(GEN)/vu_check

.PHONY: clean
