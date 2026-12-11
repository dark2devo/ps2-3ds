# gs/ -- the GS model. `make` builds the library, the tests and the tools.
CC ?= gcc
CFLAGS ?= -std=c99 -O2 -Wall -Wextra -pedantic
BUILD ?= build
CORE = gs_mem.c gs_gif.c gs_draw.c gs_display.c gs_hw.c gs_hw_pica.c gs_texpack.c
OBJ = $(CORE:%.c=$(BUILD)/%.o)

all: $(BUILD)/libgs.a $(BUILD)/gs_tests $(BUILD)/gs_hw_tests $(BUILD)/gsdump_render $(BUILD)/gs_addr_dump $(BUILD)/gs_bench \
     $(BUILD)/gshw_replay

$(BUILD)/%.o: %.c gs.h gs_internal.h gs_hw.h gs_hw_pica.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/libgs.a: $(OBJ)
	ar rcs $@ $^

$(BUILD)/gs_tests: tests/gs_tests.c $(BUILD)/libgs.a
	$(CC) $(CFLAGS) $< $(BUILD)/libgs.a -lm -o $@

$(BUILD)/gs_hw_tests: tests/gs_hw_tests.c $(BUILD)/libgs.a
	$(CC) $(CFLAGS) $< $(BUILD)/libgs.a -lm -o $@

$(BUILD)/gs_addr_dump: tests/gs_addr_dump.c $(BUILD)/libgs.a
	$(CC) $(CFLAGS) $< $(BUILD)/libgs.a -lm -o $@

$(BUILD)/gs_bench: tests/gs_bench.c $(BUILD)/libgs.a
	$(CC) $(CFLAGS) $< $(BUILD)/libgs.a -lm -o $@

$(BUILD)/gsdump_render: tools/gsdump_render.c tools/png_write.h gs_dump.h $(BUILD)/libgs.a
	$(CC) $(CFLAGS) $< $(BUILD)/libgs.a -lm -o $@

$(BUILD)/gshw_replay: tools/gshw_replay.c tools/pica_sim.h tools/png_write.h gs_dump.h $(BUILD)/libgs.a
	$(CC) $(CFLAGS) $< $(BUILD)/libgs.a -lm -o $@

$(BUILD):
	mkdir -p $@

test: all
	$(BUILD)/gs_hw_tests
	$(BUILD)/gs_tests
	python3 -I tests/swizzle_ref.py $(BUILD)/gs_addr_dump

bench: all
	$(BUILD)/gs_bench

clean:
	rm -rf $(BUILD)

.PHONY: all test bench clean
