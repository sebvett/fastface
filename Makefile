CC      := gcc
CFLAGS  := -O2 -Wall -Wextra -Werror -std=gnu11 -D_POSIX_C_SOURCE=200809L -isystem third_party -pthread
LDFLAGS := -pthread
ORT_LD  := -ldl -lm -pthread
PAM_LIB ?= $(shell test -f /usr/include/security/pam_modules.h && echo -lpam || echo /usr/lib64/libpam.so.0)
BUILD   := build

CORE_SRC := src/cam_ring.c src/v4l2_discover.c src/face_pipe.c src/liveness.c src/tpm_seal.c src/gesture.c
CORE_HDR := src/cam_ring.h src/v4l2_discover.h src/face_pipe.h src/liveness.h src/proto.h src/tpm_seal.h src/gesture.h

.PHONY: all clean run bench test fuzz

all: $(BUILD)/cam_bench $(BUILD)/ort_bench $(BUILD)/fastface $(BUILD)/fastfaced $(BUILD)/pam_fastface.so $(BUILD)/fastface-enroll-helper

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/cam_bench: src/cam_bench.c | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

$(BUILD)/ort_bench: src/ort_bench.c src/cam_ring.c src/cam_ring.h | $(BUILD)
	$(CC) $(CFLAGS) -o $@ src/ort_bench.c src/cam_ring.c $(ORT_LD)

$(BUILD)/fastface: src/ff_cli.c $(CORE_SRC) $(CORE_HDR) | $(BUILD)
	$(CC) $(CFLAGS) -o $@ src/ff_cli.c $(CORE_SRC) $(ORT_LD)

$(BUILD)/fastfaced: src/fastfaced.c $(CORE_SRC) $(CORE_HDR) | $(BUILD)
	$(CC) $(CFLAGS) -o $@ src/fastfaced.c $(CORE_SRC) $(ORT_LD)

$(BUILD)/fastface-enroll-helper: src/ff_enroll_helper.c src/proto.h src/face_pipe.h src/liveness.h | $(BUILD)
	$(CC) $(CFLAGS) -o $@ src/ff_enroll_helper.c

$(BUILD)/pam_fastface.so: src/pam_fastface.c src/proto.h third_party/pam_abi.h | $(BUILD)
	$(CC) $(CFLAGS) -shared -fPIC -o $@ src/pam_fastface.c $(PAM_LIB) -pthread

run: $(BUILD)/cam_bench
	./$(BUILD)/cam_bench

bench: $(BUILD)/ort_bench
	./$(BUILD)/ort_bench

$(BUILD)/test_regression: tests/test_regression.c $(CORE_SRC) $(CORE_HDR) | $(BUILD)
	$(CC) $(CFLAGS) -o $@ tests/test_regression.c $(CORE_SRC) $(ORT_LD)

test: $(BUILD)/test_regression
	./$(BUILD)/test_regression

$(BUILD)/fuzz_parsers: tests/fuzz_parsers.c $(CORE_SRC) $(CORE_HDR) | $(BUILD)
	$(CC) $(CFLAGS) -fsanitize=address,undefined -fno-omit-frame-pointer -o $@ tests/fuzz_parsers.c $(CORE_SRC) $(ORT_LD)

fuzz: $(BUILD)/fuzz_parsers
	./$(BUILD)/fuzz_parsers

clean:
	rm -rf $(BUILD)

$(BUILD)/gesture_probe: tools/gesture_probe.c $(CORE_SRC) $(CORE_HDR) | $(BUILD)
	$(CC) $(CFLAGS) -Isrc -o $@ tools/gesture_probe.c $(CORE_SRC) $(ORT_LD)

$(BUILD)/gesture_record: tools/gesture_record.c $(CORE_SRC) $(CORE_HDR) | $(BUILD)
	$(CC) $(CFLAGS) -Isrc -o $@ tools/gesture_record.c $(CORE_SRC) $(ORT_LD)

$(BUILD)/gesture_replay: tools/gesture_replay.c $(CORE_SRC) $(CORE_HDR) | $(BUILD)
	$(CC) $(CFLAGS) -Isrc -o $@ tools/gesture_replay.c $(CORE_SRC) $(ORT_LD)

$(BUILD)/verify_profile: tools/verify_profile.c $(CORE_SRC) $(CORE_HDR) | $(BUILD)
	$(CC) $(CFLAGS) -Isrc -o $@ tools/verify_profile.c $(CORE_SRC) $(ORT_LD)
