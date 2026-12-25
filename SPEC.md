# fastface — Technical Specification

Low-latency, continuous-video, dual-camera (IR + RGB) face authentication for Linux, written from scratch in C.

## 1. Goals & Requirements
- **Fast unlock:** Sub-second end-to-end verification on cold open (target `< 600–800 ms`, floor `~360 ms` camera-open); `< 150–300 ms` when stream is warm.
- **Continuous synchronized video (not multi-still batching):** Process paired ~30 fps IR + RGB frames from a V4L2 `MMAP` ring buffer with early-exit scoring.
- **Dual-camera liveness acceleration, graceful dark fallback:**
  - Built: when colour light is usable, combine infrared and colour pictures using hand-written rules that check face placement in both pictures, infrared-to-colour consistency, texture, glare, small movements and optional blinks, alongside an alternating infrared flash where supported to cancel room and screen light. Accepting requires 3 matching live pictures in a row in colour, or 5 in the dark, and refuses a missing or busy colour camera. Nothing in this passive check measures depth.
  - When dark (RGB luma below threshold), fall back seamlessly to IR-only recognition + temporal liveness.
- **Temporal video liveness (blink as accelerator, not hard gate):**
  - Planned: train a small liveness model to run alongside the hand-written rules for stronger defence against printed photos and masks.
  - Treat a blink as a fast-confirm bonus if observed, **never** a mandatory wait (waiting for a natural blink adds ~1–4 s average latency).
- **Clean Linux auth integration:**
  - Small unprivileged daemon (`fastfaced`) with `SO_PEERCRED`-authenticated Unix domain socket.
  - Minimal `pam_fastface.so` supporting:
    - `sudo` / `polkit-1` (`sufficient`, with additional required steps via `factors=`, defaulting to `face,hand`, and clean fallback to password).
    - KDE Plasma lock screen (`/etc/pam.d/kde-face`, non-interactive authenticator running in parallel with stock `kde` and `kde-fingerprint`) and login (`/etc/pam.d/plasmalogin`, `[success=1 default=ignore]` so keyring modules still run).
  - Optional TPM 2.0 sealing of embeddings and KWallet passphrase via `systemd-creds` (`src/tpm_seal.{h,c}`, `fastface seal-templates`, `fastface seal-wallet`, `fastfaced --tpm-seal`).

## 2. Measured Hardware & Baseline (Aurora / Fedora, 2026-12-21)
- **CPU / GPU:** 13th Gen Intel Core i7-1370P (14c/20t), Iris Xe (`/dev/dri/renderD128`).
- **Camera module:** Internal UVC `USB 5986:2145`
  - **RGB (`/dev/video1`):** `640x480`, `YUYV` (also `MJPG`), measured **`29.62 fps`**, `open=0.0ms`, `setup+streamon=116.0ms`, `first_frame=364.3ms` (from open), settled `luma ≈ 118` on frame #1.
  - **IR (`/dev/video3`):** `640x360`, `GREY`, measured **`29.68 fps`**, `open=0.0ms`, `setup+streamon=203.8ms`, `first_frame=284.2ms` (from open), settled `luma ≈ 59` on frame #1.
  - **Sync:** Hardware timestamps on paired RGB and IR frames align to **`0.0–0.1 ms`** (`rgb-ir_dt` measured across 35/34 frames in `build/cam_bench`).
  - *(Note: `irlume doctor` misreported IR as 15 fps; real V4L2 throughput is ~30 fps.)*
- **Fingerprint companion:** `Synaptics Sensors` (2 fingers enrolled via `fprintd`).
- **Prior `irlume 0.16.0` baseline (`irlume auth test --events=jsonl`):**
  - Attempt 1: `deadline-expired` after `~35 s` (while looking at camera).
  - Attempt 2: **`3.365 s`** (`granted: true, live: true`).
  - Roughly `~3.0 s` of that is software/5-sample-PAD-voting overhead on top of a `~0.36 s` hardware floor.
- **Pre-installed runtimes/models on host (usable for initial benchmarking only; verify licensing before bundling):**
  - `/usr/lib64/libonnxruntime.so.1.26.0` (system package `onnxruntime-1.26.0`)
  - `/usr/share/irlume/onnxruntime/lib/libonnxruntime.so.1.28.1`
  - `/usr/share/irlume/tflite/libtensorflowlite_c.so`
  - `/usr/share/irlume/models/face_detection_yunet_2023mar.onnx`
  - `/usr/share/irlume/models/blaze_face_short_range.onnx`
  - `/usr/share/irlume/models/flir.onnx`
  - `/usr/share/irlume/models/face_landmark.onnx`
  - `/usr/share/irlume/models/face_landmarks_detector.tflite`
  - `/usr/share/irlume/models/glintr100.onnx`
  - `/usr/share/irlume/models/liveness_vit.onnx`

## 3. Architecture
```
[V4L2 /dev/video1 RGB 640x480@30] ─┐
                                    ├─► paired ring buffer (sync by kernel ts, |dt| < 2ms)
[V4L2 /dev/video3 IR  640x360@30] ─┘
                                    │
                                    ▼
                        Stage 1: Face detector + 5pt landmarks
                                 (YuNet / SCRFD-500M, <15ms/frame CPU)
                                    │
                    ┌───────────────┴───────────────┐
                    ▼                               ▼
        Stage 2a: Identity              Stage 2b: Streaming Liveness
        Fast backbone (EdgeFace /       Short temporal clip (8-16 frames):
        MobileFaceNet / GhostFaceNet)   passive motion/texture + eye-state;
        rolling cosine similarity       cross-spectral RGB+IR consistency
                                        when RGB luma > dark_threshold
                    │                               │
                    └───────────────┬───────────────┘
                                    ▼
                       Early-exit decision gate
              (unlock immediately once rolling scores cross
               thresholds; fail closed to password/fingerprint)
```

### Key Design Decisions
- **Language:** C11 (`-O2 -Wall -Wextra -Werror`) with zero unnecessary dependencies.
- **Parallel camera open:** Open and `STREAMON` `/dev/video1` and `/dev/video3` on separate init threads so cold-open latency approaches `max(RGB, IR) ≈ 200–285 ms` instead of the sum. Because IR frame #1 arrives ~80 ms before RGB frame #1, emit IR-only immediately so Stage 1 detection starts without waiting for RGB.
- **Inference runtime:** ONNX Runtime C API loaded via `dlopen` (system `libonnxruntime.so.1.26.0` with fallback to `1.28.1`; optional OpenVINO/iGPU EP benchmark on `/dev/dri/renderD128` later).
- **Storage:** L2-normalized embeddings only (never raw images), `0600` file per user; optional TPM 2.0 sealing via `systemd-creds` (`src/tpm_seal.{h,c}`).
- **Coexistence with `irlume`:** `fastface-pam-ctl enable` and `deploy/install.sh` disable `irlume-reconcile.path` (and related `irlume` units) when switching PAM over so they do not overwrite `/etc/pam.d/*`.

## 4. Development Environment
- **Toolbox container:** `fedora-toolbox-44`
- **Build & test:**
  ```sh
  toolbox run -c fedora-toolbox-44 make
  toolbox run -c fedora-toolbox-44 ./build/cam_bench 1500
  ```
- **Repository layout:**
  - `src/cam_bench.c` — dual-camera V4L2 `MMAP` streaming & timestamp-sync benchmark.
  - `src/cam_ring.{h,c}`, `src/cam_convert.{h,c}` — parallel-open dual-camera paired ring buffer (`5 ms` sync tolerance, IR-only dark fallback, `GREY`/`Y16`/`NV12` IR and `YUYV`/`MJPG` RGB conversion, recent-frame retention for early collection).
  - `src/v4l2_discover.{h,c}`, `src/device_store.{h,c}` — stable `/dev/v4l/by-path/` RGB+IR discovery, `/etc/fastface/cameras.conf` constraints, and per-user camera pinning.
  - `src/face_pipe.{h,c}` — ORT C API loader, YuNet 3-stride bbox+5-pt decoder/NMS, Umeyama `112x112` aligner, pluggable recognizer, palm detector support, `0600` binary template store.
  - `src/liveness.{h,c}`, `src/gesture.{h,c}`, `src/enhanced.{h,c}`, `src/verify_policy.{h,c}` — cross-spectral RGB+IR + temporal micro-motion + blink-bonus liveness engine, raised-hand and head-turn verification, and verification policy.
  - `src/tpm_seal.{h,c}` — TPM 2.0 sealing via `systemd-creds`.
  - `src/ff_cli.c`, `src/doctor.{h,c}` — `fastface` CLI (`discover`, `status`, `setup`, `enroll`, `calibrate`, `verify`, `record`, `seal-templates`, `seal-wallet`, `doctor`).
  - `src/ff_enroll_helper.c` — `pkexec`/root helper (`install-setup`, `delete`, `pin-cameras`) for modifying enrolled templates and camera pins.
  - `src/proto.h`, `src/presence.h`, `src/presence_setting.h`, `src/fastfaced.c` — `SO_PEERCRED` Unix socket daemon (warm ORT sessions, 0 W idle cameras, optional IR flash, early collection, warm-up/keep-awake, presence monitoring, hotplug rediscovery, 5-strike lockout).
  - `src/pam_fastface.c`, `third_party/pam_abi.h` — `pam_fastface.so` with `factors=` multi-step auth, SSH/remote bypass, HUD integration, and `kwallet_hook` (`PAM_AUTHTOK`) support. `race_fprintd` is retired and ignored.
  - `pam-rs/` — optional Rust implementation of the PAM module (`make pam-rs`, not installed by default).
  - `src/ort_bench.c` — ONNX Runtime C API model latency sweep (`--model`, `--live`).
  - `hud/` — native Qt6/LayerShellQt Wayland overlay (`fastface-hud`), early camera wake triggers, and "Lock when away" presence monitoring.
  - `kcm/` — native KDE Plasma 6 System Settings KCM (`KQuickConfigModule` + Kirigami `FormCard`).
  - `man/` — man pages (`fastface.1`, `fastface-hud.1`, `fastfaced.8`, `pam_fastface.8`, `fastface-pam-ctl.8`, `fastface-enroll-helper.8`, `fastface-fetch-models.8`).
  - `deploy/` — `fastfaced.service`, `fastface-hud.service`, `fastface-pam-ctl`, `fastface-fetch-models`, `install.sh`, `uninstall.sh`, `uk.sebvett.fastface.policy`, `fastface.sysusers`, `pam-snippets.md`.
  - `packaging/` — RPM spec, Fedora repo file, Arch `PKGBUILD`, Debian packaging.
  - `tests/` — offline regression, daemon verify, device discovery, ring buffer, conversion, doctor, PAM factor, fuzz, and `pam_diff` tests.
  - `tools/` — benchmarking, replay, capture, and training utilities (including `bench_unlock.py`, `early_replay.c`, `cue_replay.c`, `train_liveness.py`).
  - `third_party/` — ORT v1.26.0 C API headers, `pam_abi.h`, Wayland protocol XMLs (`dpms.xml`, `ext-idle-notify-v1.xml`).

### Power, FLOPs & GPU Analysis (Laptop Efficiency)
- **Why CPU beats iGPU (Iris Xe `/dev/dri/renderD128`) here:** OpenVINO is not pre-installed, and waking Iris Xe from RC6 + OpenCL/OpenVINO sync overhead costs more latency, RAM, and wake power for tiny batch=1 models than AVX2/VNNI CPU execution.
- **Model swap win (`w600k_mbf.onnx` vs `glintr100.onnx`):**
  - `glintr100.onnx`: 260 MB, ~24.2 GFLOPs, `424 ms` load, `173–222 ms` synthetic (`62.7 ms` live P-core).
  - `w600k_mbf.onnx`: **13 MB**, ~0.45 GFLOPs (**~50× fewer FLOPs**), **`15.6–17.8 ms` load**, **`5.24 ms` median (4t)** / **`14.11 ms` (1t)**.
- **Measured live end-to-end dry-run (`./build/fastface verify --dry-run`, `w600k_mbf.onnx`, 4t):**
  - Parallel open: **`134.5 ms`** | First YuNet det: **`388.9 ms`** | First align+embed: **`407.3 ms`** | Full early-exit (6 live RGB+IR frames, `live=0.722`): **`570.1 ms`** (`5.9×` faster than `irlume`'s `3.365 s`).
  - Per-frame CPU: YuNet `5.02 ms` + align/`w600k_mbf` `9.19 ms` + liveness `0.03 ms` = **`14.24 ms/frame`** (`< 0.2 J` total energy; cameras idle at **0 W**).

## 5. Implementation Status
1. **Phase 1 — Camera Floor (Done):** Verified 30 fps RGB + IR, `0.0–0.1 ms` sync, `~364 ms` sequential cold-open.
2. **Phase 2 — Paired Ring Buffer & Inference (Done):** Parallel camera open, timestamp-paired ring buffer (`5 ms` tolerance, IR-only dark fallback), ONNX Runtime C API integration (`YuNet` + `w600k_mbf.onnx`).
3. **Phase 3 — Liveness, Capture & CLI (Done):** Cross-spectral + temporal liveness scorer with blink fast-confirm bonus, early-exit scoring, capture/replay tools, and `fastface` CLI (`setup`, `enroll`, `calibrate`, `verify`, `record`, `doctor`).
4. **Phase 4 — Daemon, PAM, HUD & KCM (Done):** Unprivileged `fastfaced` daemon with `SO_PEERCRED` auth, 5-strike lockout, `pam_fastface.so` (`sudo`, `polkit-1`, `kde-face`, `plasmalogin`), `fastface-pam-ctl`, `fastface-hud`, and Plasma 6 KCM.
5. **Phase 5 — Hardening, TPM & Tests (Done):** TPM 2.0 sealing (`systemd-creds`), camera pinning and `/etc/fastface/cameras.conf`, IR flash, early collection, automated regression/verify/device/ring/conversion/doctor/PAM tests, ASan/UBSan and fuzz targets.

## 6. Acceptance Targets
| Metric | `irlume` Baseline | `fastface` Target |
|---|---|---|
| Cold-open → unlock (lit) | `3.365 s` (1st run timed out ~35 s) | **`< 800 ms`** |
| Cold-open → unlock (dark, IR-only) | unmeasured | **`< 1.0 s`** |
| Warm stream → unlock | N/A (re-opens each time) | **`< 250 ms`** |
| Timeout / hang rate | 1 / 2 in smoke test | `0` (strict bounded deadline → instant fallback) |
| Print / screen spoof rejection | ViT + FLIR PAD | Cross-spectral + temporal PAD (fail-closed) |
