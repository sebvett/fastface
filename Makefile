CC      := gcc
CFLAGS  := -O2 -Wall -Wextra -Werror -std=gnu11 -D_POSIX_C_SOURCE=200809L
LDFLAGS :=
BUILD   := build

.PHONY: all clean run

all: $(BUILD)/cam_bench

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/cam_bench: src/cam_bench.c | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

run: $(BUILD)/cam_bench
	./$(BUILD)/cam_bench

clean:
	rm -rf $(BUILD)
