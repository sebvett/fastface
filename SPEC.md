# fastface — Technical Specification

Low-latency, continuous-video, dual-camera (IR + RGB) face authentication for Linux, written from scratch in C.

## 1. Goals & Requirements
- **Fast unlock:** Sub-second end-to-end verification on cold open (target `< 600–800 ms`, floor `~360 ms` camera-open); `< 150–300 ms` when stream is warm.
- **Continuous synchronized video (not multi-still batching):** Process paired ~30 fps IR + RGB frames from a V4L2 `MMAP` ring buffer with early-exit scoring.
- **Dual-camera liveness acceleration, graceful dark fallback:**
  - When RGB luminance is usable, fuse synchronized RGB + IR frames (cross-spectral reflectance/parallax consistency and coarse depth cues) to reject flat photos/screens and exit early.
  - When dark (RGB luma below threshold), fall back seamlessly to IR-only recognition + temporal liveness.
- **Temporal video liveness (blink as accelerator, not hard gate):**
  - Use a small temporal model (e.g., 3D-CNN / tiny temporal transformer / GRU over an 8–16 frame clip) over continuous ~30 fps video for passive micro-motion, pose parallax, and eye-state dynamics.
  - Treat a blink as a fast-confirm bonus if observed, **never** a mandatory wait (waiting for a natural blink adds ~1–4 s average latency).
- **Clean Linux auth integration:**
  - Small root-owned daemon (`fastfaced`) with `SO_PEERCRED`-authenticated Unix domain socket.
  - Minimal `pam_fastface.so` supporting:
    - `sudo` / `polkit` (immediate scan, `sufficient` with clean fallback to fingerprint/password).
    - KDE Plasma lock screen (`kscreenlocker` / `/etc/pam.d/kde`) and login (`plasmalogin`) with password always available.
  - Optional Phase 5: TPM 2.0 sealing of embeddings and keyring/wallet secret (e.g., via `systemd-creds` or `tpm2-tss`).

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
- **Storage (initial):** L2-normalized embeddings only (never raw images), `0600` file per user; migrate to TPM 2.0 sealing (`systemd-creds` / `tpm2-tss`) in Phase 5.
- **Coexistence with `irlume`:** Do **not** modify `/etc/pam.d/*` until `fastfaced` + `pam_fastface.so` passes standalone CLI verification. Note `irlume-reconcile.path` watches `/etc/pam.d/{kde,plasmalogin,sddm,polkit-1}` and must be disabled/removed when cutting over.

## 4. Development Environment
- **Toolbox container:** `fedora-toolbox-44`
- **Build & test:**
  ```sh
  toolbox run -c fedora-toolbox-44 make
  toolbox run -c fedora-toolbox-44 ./build/cam_bench 1500
  ```
- **Repo:** `/home/sebastian/dev/fastface` (branch `main`).
- **Existing files:**
  - `src/cam_bench.c` — working dual-camera V4L2 `MMAP` streaming & timestamp-sync benchmark (commit `344d0a9`).
  - `src/cam_ring.{h,c}` — parallel-open dual-camera paired ring buffer (`5 ms` sync tolerance, IR-only dark fallback).
  - `src/v4l2_discover.{h,c}` — automatic stable `/dev/v4l/by-path/` RGB+IR discovery (with USB parent matching).
  - `src/face_pipe.{h,c}` — ORT C API loader, YuNet 3-stride bbox+5-pt decoder/NMS, Umeyama `112x112` aligner, pluggable recognizer, `0600` binary template store.
  - `src/liveness.{h,c}` — `0.02–0.03 ms/frame` cross-spectral RGB+IR + temporal micro-motion + blink-bonus liveness engine.
  - `src/ff_cli.c` — `fastface` CLI (`discover`, `status`, `enroll`, `verify`, `record`).
  - `src/proto.h`, `src/fastfaced.c` — `SO_PEERCRED` Unix socket daemon (warm ORT sessions, 0 W idle cameras, hotplug rediscovery, cooldown).
  - `src/pam_fastface.c`, `third_party/pam_abi.h` — `pam_fastface.so` with automatic SSH/remote bypass, parallel `fprintd-verify` racing, and Phase 5 KWallet `PAM_AUTHTOK` hook.
  - `src/ort_bench.c` — ONNX Runtime C API model latency sweep (`--model`, `--live`).
  - `kcm/` — native KDE Plasma 6 System Settings KCM (`KQuickConfigModule` + Kirigami `FormCard`).
  - `tools/train_liveness.py` — PyTorch→ONNX (`<500 KB`) temporal + cross-spectral PAD trainer.
  - `deploy/fastfaced.service`, `deploy/pam-snippets.md` — systemd hardening unit & safe PAM cutover guide.
  - `third_party/onnxruntime_c_api.h`, `third_party/onnxruntime_ep_c_api.h` — MIT-licensed ORT v1.26.0 C API headers.
  - `Makefile`, `README.md`, `.gitignore`, `SPEC.md`.

### Power, FLOPs & GPU Analysis (Laptop Efficiency)
- **Why CPU beats iGPU (Iris Xe `/dev/dri/renderD128`) here:** OpenVINO is not pre-installed, and waking Iris Xe from RC6 + OpenCL/OpenVINO sync overhead costs more latency, RAM, and wake power for tiny batch=1 models than AVX2/VNNI CPU execution.
- **Model swap win (`w600k_mbf.onnx` vs `glintr100.onnx`):**
  - `glintr100.onnx`: 260 MB, ~24.2 GFLOPs, `424 ms` load, `173–222 ms` synthetic (`62.7 ms` live P-core).
  - `w600k_mbf.onnx`: **13 MB**, ~0.45 GFLOPs (**~50× fewer FLOPs**), **`15.6–17.8 ms` load**, **`5.24 ms` median (4t)** / **`14.11 ms` (1t)**.
- **Measured live end-to-end dry-run (`./build/fastface verify --dry-run`, `w600k_mbf.onnx`, 4t):**
  - Parallel open: **`134.5 ms`** | First YuNet det: **`388.9 ms`** | First align+embed: **`407.3 ms`** | Full early-exit (6 live RGB+IR frames, `live=0.722`): **`570.1 ms`** (`5.9×` faster than `irlume`'s `3.365 s`).
  - Per-frame CPU: YuNet `5.02 ms` + align/`w600k_mbf` `9.19 ms` + liveness `0.03 ms` = **`14.24 ms/frame`** (`< 0.2 J` total energy; cameras idle at **0 W**).

## 5. Phased Plan
1. **Phase 1 — Camera Floor (Done, `344d0a9`)**
   - Verified 30 fps RGB + IR, `0.0–0.1 ms` sync, `~364 ms` sequential cold-open.
2. **Phase 2 — Paired Ring Buffer & Inference Benchmark**
   - Parallelize camera open + add timestamp-paired ring buffer (`|rgb_ts - ir_ts| <= 5 ms`, IR-only fallback when RGB is dark or not yet arrived).
   - Integrate ONNX Runtime C API and benchmark per-stage latency (`YuNet` detection, `glintr100` vs. lighter `MobileFaceNet`/`EdgeFace`) on real paired frames.
3. **Phase 3 — Temporal Liveness + Dual-Camera Capture Tool**
   - Build a small capture utility to record consented RGB+IR clips (live vs. printed photo / phone screen replay, lit vs. dark) for offline evaluation and training.
   - Train/evaluate a compact temporal liveness + cross-spectral consistency model (export to ONNX, target `< 10 ms/step` on CPU).
   - Implement early-exit rolling scorer + CLI `enroll` / `verify` commands.
4. **Phase 4 — Daemon & PAM Integration**
   - `fastfaced` Unix socket daemon with `SO_PEERCRED` checks, cooldown/rate-limiting, debug timing logs.
   - `pam_fastface.so` for `sudo` first (lowest risk), then `polkit-1`, then KDE lock screen (`kde`) and `plasmalogin`.
5. **Phase 5 — Hardening & TPM**
   - Seal template encryption key and optional keyring secret with TPM 2.0 (`systemd-creds` / `tpm2-tss`).
   - Add automated tests (mock frame replay, dark-mode fallback, spoof-rejection regression suite).

## 6. Acceptance Targets
| Metric | `irlume` Baseline | `fastface` Target |
|---|---|---|
| Cold-open → unlock (lit) | `3.365 s` (1st run timed out ~35 s) | **`< 800 ms`** |
| Cold-open → unlock (dark, IR-only) | unmeasured | **`< 1.0 s`** |
| Warm stream → unlock | N/A (re-opens each time) | **`< 250 ms`** |
| Timeout / hang rate | 1 / 2 in smoke test | `0` (strict bounded deadline → instant fallback) |
| Print / screen spoof rejection | ViT + FLIR PAD | Cross-spectral + temporal PAD (fail-closed) |
