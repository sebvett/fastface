CC      := gcc
CFLAGS  := -O2 -Wall -Wextra -Werror -std=gnu11 -D_POSIX_C_SOURCE=200809L -isystem third_party -pthread
# For distribution packages: hardening flags, library paths.
CFLAGS  += $(EXTRA_CFLAGS)
LDFLAGS := -pthread
ORT_LD  := -ldl -lm -pthread
PAM_LIB ?= $(shell test -f /usr/include/security/pam_modules.h && echo -lpam || echo /usr/lib64/libpam.so.0)
BUILD   := build

CORE_SRC := src/cam_ring.c src/cam_convert.c src/v4l2_discover.c src/face_pipe.c src/liveness.c src/tpm_seal.c src/gesture.c src/verify_policy.c src/device_store.c src/enhanced.c
CORE_HDR := src/cam_ring.h src/cam_convert.h src/v4l2_discover.h src/face_pipe.h src/liveness.h src/proto.h src/tpm_seal.h src/gesture.h src/verify_policy.h src/device_store.h src/enhanced.h src/presence.h

# What cam_ring.c needs, for programs that use it without the rest.
RING_DEP := src/cam_convert.c src/device_store.c

.PHONY: all clean run bench test fuzz

all: $(BUILD)/cam_bench $(BUILD)/ort_bench $(BUILD)/fastface $(BUILD)/fastfaced $(BUILD)/pam_fastface.so $(BUILD)/fastface-enroll-helper

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/cam_bench: src/cam_bench.c | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

$(BUILD)/ort_bench: src/ort_bench.c src/cam_ring.c $(RING_DEP) $(CORE_HDR) | $(BUILD)
	$(CC) $(CFLAGS) -o $@ src/ort_bench.c src/cam_ring.c $(RING_DEP) $(ORT_LD)

$(BUILD)/fastface: src/ff_cli.c src/doctor.c src/doctor.h $(CORE_SRC) $(CORE_HDR) | $(BUILD)
	$(CC) $(CFLAGS) -o $@ src/ff_cli.c src/doctor.c $(CORE_SRC) $(ORT_LD)

$(BUILD)/fastfaced: src/fastfaced.c $(CORE_SRC) $(CORE_HDR) | $(BUILD)
	$(CC) $(CFLAGS) -o $@ src/fastfaced.c $(CORE_SRC) $(ORT_LD)

HELPER_SRC := src/ff_enroll_helper.c src/device_store.c src/v4l2_discover.c src/liveness.c
$(BUILD)/fastface-enroll-helper: $(HELPER_SRC) $(CORE_HDR) | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $(HELPER_SRC) -lm

$(BUILD)/pam_fastface.so: src/pam_fastface.c src/proto.h src/enhanced.h src/face_pipe.h third_party/pam_abi.h | $(BUILD)
	$(CC) $(CFLAGS) -shared -fPIC -o $@ src/pam_fastface.c $(PAM_LIB) -pthread

# The PAM module in Rust (pam-rs/), not part of `all` and not installed. Needs cargo and
# rustc 1.75 or later; no crates are downloaded.
CARGO   ?= cargo
CARGO_RS := CC="$(CC)" PAM_LIB="$(PAM_LIB)" CARGO_TARGET_DIR=$(CURDIR)/$(BUILD)/pam-rs-target $(CARGO)
PAM_RS_SRC := $(wildcard pam-rs/src/*.rs) pam-rs/build.rs pam-rs/abi_probe.c pam-rs/Cargo.toml pam-rs/Cargo.lock \
	src/proto.h src/enhanced.h src/face_pipe.h third_party/pam_abi.h

.PHONY: pam-rs test-pam-rs
pam-rs: $(BUILD)/pam_fastface_rs.so

$(BUILD)/pam_fastface_rs.so: $(PAM_RS_SRC) | $(BUILD)
	cd pam-rs && $(CARGO_RS) build --release --offline --locked
	cp $(BUILD)/pam-rs-target/release/libpam_fastface_rs.so $@

# One at a time: a child started by one test briefly holds the sockets of the others open.
test-pam-rs: | $(BUILD)
	cd pam-rs && $(CARGO_RS) test --offline --locked -- --test-threads=1

run: $(BUILD)/cam_bench
	./$(BUILD)/cam_bench

bench: $(BUILD)/ort_bench
	./$(BUILD)/ort_bench

$(BUILD)/test_regression: tests/test_regression.c tests/synth_frames.h $(CORE_SRC) $(CORE_HDR) | $(BUILD)
	$(CC) $(CFLAGS) -o $@ tests/test_regression.c $(CORE_SRC) $(ORT_LD)

# Drives the daemon's real verify code; cameras and models are replaced at link time.
VERIFY_WRAP := ff_cam_ring_start ff_cam_ring_stop ff_cam_ring_pop ff_cam_ring_recent ff_detect_grey ff_detect_yuyv \
	ff_rec_embed_112 ff_detect_palm_grey ff_detect_palm_yuyv ff_face_pipe_has_palm ff_face_pipe_emb_dim ff_face_pipe_rec_name ff_v4l2_discover

$(BUILD)/test_verify: tests/test_verify.c tests/synth_frames.h src/fastfaced.c $(CORE_SRC) $(CORE_HDR) | $(BUILD)
	$(CC) $(CFLAGS) -o $@ tests/test_verify.c $(CORE_SRC) $(VERIFY_WRAP:%=-Wl,--wrap=%) $(ORT_LD)

# Includes v4l2_discover.c itself to reach the camera choice.
DEV_TEST_SRC := $(filter-out src/v4l2_discover.c,$(CORE_SRC))
$(BUILD)/test_devices: tests/test_devices.c src/v4l2_discover.c $(DEV_TEST_SRC) $(CORE_HDR) | $(BUILD)
	$(CC) $(CFLAGS) -o $@ tests/test_devices.c $(DEV_TEST_SRC) $(ORT_LD)

$(BUILD)/test_pam_factors: tests/test_pam_factors.c src/pam_fastface.c src/proto.h src/enhanced.h src/face_pipe.h third_party/pam_abi.h | $(BUILD)
	$(CC) $(CFLAGS) -o $@ tests/test_pam_factors.c $(PAM_LIB) -pthread

# Includes cam_ring.c itself to reach the frame pairing.
$(BUILD)/test_cam_ring: tests/test_cam_ring.c src/cam_ring.c $(RING_DEP) $(CORE_HDR) | $(BUILD)
	$(CC) $(CFLAGS) -o $@ tests/test_cam_ring.c $(RING_DEP) -ldl -lm -pthread

$(BUILD)/test_convert: tests/test_convert.c src/cam_convert.c src/cam_convert.h | $(BUILD)
	$(CC) $(CFLAGS) -o $@ tests/test_convert.c src/cam_convert.c -ldl -pthread

# Includes doctor.c itself.
$(BUILD)/test_doctor: tests/test_doctor.c src/doctor.c src/doctor.h $(CORE_SRC) $(CORE_HDR) | $(BUILD)
	$(CC) $(CFLAGS) -o $@ tests/test_doctor.c $(CORE_SRC) $(ORT_LD)

test: $(BUILD)/test_regression $(BUILD)/test_verify $(BUILD)/test_devices $(BUILD)/test_cam_ring $(BUILD)/test_pam_factors $(BUILD)/test_convert $(BUILD)/test_doctor
	./$(BUILD)/test_regression
	./$(BUILD)/test_verify
	./$(BUILD)/test_devices
	./$(BUILD)/test_cam_ring
	./$(BUILD)/test_pam_factors
	./$(BUILD)/test_convert
	./$(BUILD)/test_doctor

# What handles images and names that come from devices, with AddressSanitizer and UBSan.
ASAN := -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -g
ASAN_TESTS := test_convert test_devices test_cam_ring test_doctor
.PHONY: test-asan
test-asan:
	$(MAKE) BUILD=$(BUILD)/asan CC="$(CC) $(ASAN)" $(ASAN_TESTS:%=$(BUILD)/asan/%)
	set -e; for t in $(ASAN_TESTS); do ./$(BUILD)/asan/$$t; done

$(BUILD)/fuzz_parsers: tests/fuzz_parsers.c $(CORE_SRC) $(CORE_HDR) | $(BUILD)
	$(CC) $(CFLAGS) -fsanitize=address,undefined -fno-omit-frame-pointer -o $@ tests/fuzz_parsers.c $(CORE_SRC) $(ORT_LD)

fuzz: $(BUILD)/fuzz_parsers
	./$(BUILD)/fuzz_parsers

clean:
	rm -rf $(BUILD)

# Staged installs for the Arch and Debian packages; the same files, modes and places as
# packaging/fastface.spec. /usr/libexec is fixed: the polkit policy and System Settings
# module name it.
DESTDIR ?=
PAMDIR  ?= /usr/lib64/security
MANDIR  := $(DESTDIR)/usr/share/man

.PHONY: install install-hud
install: all
	install -D -m 0755 -t $(DESTDIR)/usr/bin $(BUILD)/fastface $(BUILD)/fastfaced deploy/fastface-fetch-models
	install -D -m 0755 -t $(DESTDIR)/usr/libexec $(BUILD)/fastface-enroll-helper deploy/fastface-pam-ctl
	install -D -m 0755 -t $(DESTDIR)$(PAMDIR) $(BUILD)/pam_fastface.so
	install -D -m 0644 deploy/fastface.sysusers $(DESTDIR)/usr/lib/sysusers.d/fastface.conf
	install -D -m 0644 -t $(DESTDIR)/usr/share/polkit-1/actions deploy/uk.sebvett.fastface.policy
	install -D -m 0644 -t $(MANDIR)/man1 man/fastface.1
	install -D -m 0644 -t $(MANDIR)/man8 man/*.8
	install -d -m 0755 $(DESTDIR)/var/lib/fastface/models $(DESTDIR)/var/lib/fastface/devices
	install -d -m 0755 $(DESTDIR)/usr/lib/systemd/system
	sed 's|/usr/local/bin/|/usr/bin/|g' deploy/fastfaced.service > $(DESTDIR)/usr/lib/systemd/system/fastfaced.service
	chmod 0644 $(DESTDIR)/usr/lib/systemd/system/fastfaced.service

# After building hud/ into $(BUILD)/hud with cmake.
install-hud:
	install -D -m 0755 -t $(DESTDIR)/usr/bin $(BUILD)/hud/fastface-hud
	install -D -m 0644 -t $(MANDIR)/man1 man/fastface-hud.1
	install -d -m 0755 $(DESTDIR)/usr/lib/systemd/user
	sed 's|/usr/local/bin/|/usr/bin/|g' deploy/fastface-hud.service > $(DESTDIR)/usr/lib/systemd/user/fastface-hud.service
	chmod 0644 $(DESTDIR)/usr/lib/systemd/user/fastface-hud.service

$(BUILD)/gesture_probe: tools/gesture_probe.c $(CORE_SRC) $(CORE_HDR) | $(BUILD)
	$(CC) $(CFLAGS) -Isrc -o $@ tools/gesture_probe.c $(CORE_SRC) $(ORT_LD)

$(BUILD)/gesture_record: tools/gesture_record.c $(CORE_SRC) $(CORE_HDR) | $(BUILD)
	$(CC) $(CFLAGS) -Isrc -o $@ tools/gesture_record.c $(CORE_SRC) $(ORT_LD)

$(BUILD)/gesture_replay: tools/gesture_replay.c $(CORE_SRC) $(CORE_HDR) | $(BUILD)
	$(CC) $(CFLAGS) -Isrc -o $@ tools/gesture_replay.c $(CORE_SRC) $(ORT_LD)

$(BUILD)/verify_profile: tools/verify_profile.c $(CORE_SRC) $(CORE_HDR) | $(BUILD)
	$(CC) $(CFLAGS) -Isrc -o $@ tools/verify_profile.c $(CORE_SRC) $(ORT_LD)

$(BUILD)/cue_replay: tools/cue_replay.c src/face_pipe.c src/face_pipe.h | $(BUILD)
	$(CC) $(CFLAGS) -Isrc -o $@ tools/cue_replay.c src/face_pipe.c $(ORT_LD)

$(BUILD)/bracket_demo: tools/bracket_demo.c $(CORE_SRC) $(CORE_HDR) | $(BUILD)
	$(CC) $(CFLAGS) -Isrc -o $@ tools/bracket_demo.c $(CORE_SRC) $(ORT_LD)

$(BUILD)/flash_check: tools/flash_check.c $(CORE_SRC) $(CORE_HDR) | $(BUILD)
	$(CC) $(CFLAGS) -Isrc -o $@ tools/flash_check.c $(filter-out src/cam_ring.c,$(CORE_SRC)) $(ORT_LD)

$(BUILD)/early_replay: tools/early_replay.c src/fastfaced.c $(CORE_SRC) $(CORE_HDR) | $(BUILD)
	$(CC) $(CFLAGS) -Isrc -o $@ tools/early_replay.c $(filter-out src/cam_ring.c,$(CORE_SRC)) $(ORT_LD)

$(BUILD)/start_trace: tools/start_trace.c src/cam_ring.c $(RING_DEP) $(CORE_HDR) | $(BUILD)
	$(CC) $(CFLAGS) -Isrc -o $@ tools/start_trace.c src/cam_ring.c $(RING_DEP) -ldl -lm -pthread
