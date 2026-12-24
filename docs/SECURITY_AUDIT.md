# fastface Security Audit

**Date:** 2026-12-21  
**Scope:** Threat model, spoof resistance, privilege separation, secret storage, and honest residual risks for `fastface` compared against `irlume` (`0.16.0`) and `howdy`.  
**Status:** Internal engineering audit (not an external third-party audit).

---

## Executive Summary

`fastface` achieves strong single-owner laptop authentication security with a dramatically smaller attack surface and latency footprint than both `howdy` and `irlume`:

- **Measured identity separation:** `177/177` live impostor frames rejected (`0.231` max impostor peak cosine vs. `0.690–0.770` genuine user range — a `>0.46` gap from genuine mean).
- **Stage-1 replay/screen resistance:** Phone screen spoof produced **`0` IR face detections**, failing natively before embedding or liveness scoring runs.
- **Unique UX/security win over `irlume` and `howdy`:** A raised hand, checked by the daemon from the camera and required by default since 0.2.0, plus caller command-line display in `fastface-hud` mitigates accidental or unattended rogue-app `sudo`/`pkexec` prompts.
- **Key remaining gap:** `fastface` uses physics-based cross-spectral + temporal liveness heuristics rather than a large learned ViT PAD (`irlume`'s `liveness_vit.onnx`, 343 MB), and high-resolution matte printed photos and 3D silicone masks have **not** yet been live-tested.

---

## 1. Attack Surface & Spoof Resistance

### Implementation Footprints

| Component | `fastface` | `irlume` (`0.16.0`) | `howdy` |
|---|---|---|---|
| **Language & toolchain** | Native C11 (`-O2 -Wall -Wextra -Werror -std=gnu11`) | Rust | Python |
| **Detector** | YuNet 5-pt (`face_detection_yunet_2023mar.onnx`, ~233 KB) | YuNet / BlazeFace / landmark stack | dlib HOG/CNN |
| **Recognizer** | `w600k_mbf.onnx` (MobileFaceNet, **13 MB**, ~0.45 GFLOPs) | `glintr100.onnx` (ResNet-100, **260 MB**, ~24.2 GFLOPs) | dlib ResNet-29 (~22 MB) |
| **Liveness / PAD** | Cross-spectral RGB + 850 nm IR, OLS-calibrated stereo parallax, temporal micro-motion + blink fast-confirm bonus (`0.03 ms/frame`) | `liveness_vit.onnx` (**343 MB**) + `flir.onnx`, 5-sample voting | Minimal / disabled on default configs (IR-only or RGB-only) |
| **Typical cold unlock** | **406–1352 ms**, median 474 ms, 17 of 19 under 500 ms (normal light); 117–144 ms with the camera already running | **3.365 s** (1st smoke run hit ~35 s `deadline-expired`) | ~1–3 s (camera-dependent) |
| **On-disk model footprint** | **~17.8 MB** total | **>600 MB** total | ~100+ MB (+ Python stack) |
| **Idle camera power** | 0 W (closed between uses; on ahead of an unlock for up to 60 s while a face is in view) | Closed between requests | Closed between requests |

### Measured `fastface` Live Verification & Spoof Results

| Scenario | Peak Cosine | EMA Cosine | Result |
|---|---|---|---|
| **Genuine user** | `0.690 – 0.770` | `0.687 – 0.743` | Accepted (early exit) |
| **Impostor #1 (live)** | `0.120` | `0.052` | **61/61 frames rejected** |
| **Impostor #2 (glasses ON)** | `0.215` | `0.126` | **56/56 frames rejected** |
| **Impostor #2 (glasses OFF)** | `0.231` | `0.191` | **60/60 frames rejected** |
| **Phone screen spoof** | N/A | N/A | **`0` IR face detections** (blocked at Stage 1) |
| **Aggregate impostor frames** | max `0.231` | max `0.191` | **`177/177` rejected** (`>0.46` margin vs. genuine mean) |

### Comparative Analysis

- **`howdy`:** Relies on a large Python runtime and typically single-spectrum IR (or RGB) matching with minimal or no presentation attack detection. Default deployments are vulnerable to printed photographs and screen replay attacks, and the privileged Python surface is significantly larger than a small C daemon.
- **`irlume`:** Memory-safe Rust codebase with stronger heavyweights — `glintr100.onnx` (ResNet-100) has higher theoretical identity discrimination on huge populations and twins, and `liveness_vit.onnx` (343 MB) provides stronger learned PAD against flat photos and replays. The trade-off is higher cold-open latency (`3.365 s`; not re-compared since `fastface`'s face check became stricter), higher memory/disk footprint, and observed timeout risk (`deadline-expired` in smoke testing).
- **`fastface`:** Eliminates the Python interpreter and runs minimal C11 compiled with `-Wall -Wextra -Werror`. Paired hardware-synced (`0.0–0.1 ms` skew) RGB + 850 nm IR frames natively kill emissive screen attacks at Stage 1 because standard LCD/OLED screens emit negligible structured 850 nm facial reflection. OLS-calibrated stereo parallax and temporal micro-motion further penalize rigid planar targets, and blinks act purely as a fast-confirm bonus (never a mandatory blocking wait).

---

## 2. Privilege Separation & OS Integration

### Daemon Architecture (`fastfaced`)
- **Unix socket authentication:** `/run/fastface/fastfaced.sock` enforces peer identity strictly via kernel `SO_PEERCRED` (`getsockopt(..., SO_PEERCRED, ...)`).
  - `FF_REQ_CONFIG`: restricted to `uid == 0` or daemon `euid`.
  - `FF_REQ_STATUS`: root/daemon, or same UID as requested user.
  - `FF_REQ_VERIFY`: root or the matching target UID only.
  - `FF_REQ_INSTALL` / `FF_REQ_DELETE` / `FF_REQ_RESET`: root only; users go through `fastface-enroll-helper` under `pkexec`.
  - Usernames are validated to block path traversal (`/`, `\`, `..`, control characters).
- **systemd sandboxing (`deploy/fastfaced.service`):**
  - `PrivateTmp=yes`
  - `NoNewPrivileges=yes`
  - `ProtectSystem=strict`
  - `ProtectHome=yes`
  - `ProtectKernelTunables=yes`, `ProtectKernelModules=yes`, `ProtectControlGroups=yes`
  - `RestrictAddressFamilies=AF_UNIX AF_NETLINK`
  - `RestrictNamespaces=yes`, `LockPersonality=yes`, `RestrictRealtime=yes`
  - `ReadWritePaths=/var/lib/fastface /run/fastface`
  - `SupplementaryGroups=video`
- **SELinux:** `deploy/install.sh` runs `restorecon -Rv` across binaries, `pam_fastface.so`, `/var/lib/fastface`, `/etc/pam.d/*`, and systemd unit files so enforcing mode policies stay intact.

### PAM Safety & Remote Bypass (`pam_fastface.so`)
- **Fail-closed fallback:** Any daemon error, timeout, missing enrollment, spoof detection, or denied request returns `PAM_IGNORE` (never blocks password or fingerprint fallback).
- **SSH / remote bypass:** Enabled by default (`FF_FLAG_SSH_BYPASS`); remote sessions never trigger local camera capture.
- **No `system()` / shell execution:** External credential sealing executes `/usr/bin/systemd-creds` directly via `pipe2(..., O_CLOEXEC)` + `fork()` + `execve()` with a minimal `{"PATH=/usr/bin:/bin", NULL}` environment.

### Rogue-App `sudo` / `pkexec` Defense (`fastface-hud`)
A classic weakness of silent background face authentication (present in both **`howdy`** and **`irlume`**) is **unintended authorization**: a rogue or unexpected background process triggers `sudo` or `pkexec` while the owner is passively looking at their laptop, silently granting root.

`fastface` mitigates this directly:
1. `pam_fastface.c` captures the caller command line from `/proc/self/cmdline` and displays it in `fastface-hud`.
2. By default approval needs a **raised hand** beside the matched face, checked by `fastfaced` from the camera. `Enter` in the HUD (`CONFIRMED` over `$XDG_RUNTIME_DIR/fastface-hud.sock`, mode `0600`) is an optional step that same-user programs can fake. Both come with `Esc`/`Ctrl+C` cancellation.
3. Even after a genuine face match completes, privileged elevation waits for explicit user confirmation instead of silently granting access to an unexpected prompt.

---

## 3. Storage & Secret Protection

- **Embeddings only:** Raw face photographs are never persisted to disk — only L2-normalized 512-D float vectors (`struct ff_template_store`, magic `0x4654504Cu`, version `1`).
- **Filesystem permissions:** Store directory created with mode `0700`; template files written atomically via `mkstemp` + `fchmod(fd, 0600)` + `rename`.
- **TPM 2.0 sealing (Phase 5, `src/tpm_seal.c`):**
  - When `/dev/tpmrm0` and `/usr/bin/systemd-creds` are available, `ff_templates_save_sealed()` seals templates via `systemd-creds encrypt --with-key=tpm2 --name=fastface-tpl` atomically to `<store_dir>/<user>.fftpl.cred` (mode `0600`) and unlinks any stale plaintext `<user>.fftpl` on success.
  - `ff_templates_load_any()` prefers `.fftpl.cred` and **fails closed** if the sealed file exists but cannot be unsealed or fails header validation (`magic`, `version`, `emb_dim`, `n_ir`, `n_rgb`).
  - Buffers are bounded (`out_cap` overflow check prevents truncation/overread) and wiped with `explicit_bzero()` on error paths and immediately after use.
- **Optional KWallet token unsealing:**
  - `auth_token` in `struct ff_response` is populated **only** when `FF_FLAG_REQUEST_TOKEN` is set and the caller is `cred.uid == 0`.
  - `fastfaced.c` immediately calls `explicit_bzero(resp.auth_token, sizeof(resp.auth_token))` after writing the Unix socket response.

---

## 4. Side-by-Side Security Comparison Matrix

| Security Dimension | `fastface` | `irlume` (`0.16.0`) | `howdy` |
|---|---|---|---|
| **Memory-safety / language risk** | Manual C11 (strict warnings, small LOC) + C++ ORT | Rust (safe core) + C++ ORT | Python + C/C++ dlib |
| **Attack surface size** | Smallest (`~17.8 MB` models, zero interpreter) | Large (`>600 MB` models, full Rust runtime) | Large (Python + OpenCV + dlib) |
| **Phone screen / replay resistance** | Strong (0 IR detections in test; Stage-1 native reject) | Strong (`liveness_vit` + FLIR) | Weak (often bypassable) |
| **Printed photo / 3D mask PAD** | Moderate / **untested live** (physics heuristics) | Stronger (`liveness_vit` learned ViT) | Weak |
| **Twin / huge-population FAR** | Moderate (`w600k_mbf` MobileFaceNet) | Stronger (`glintr100` ResNet-100) | Moderate–Weak (dlib) |
| **Single-owner live impostor rejection** | Verified `177/177` rejected (`0.231` max vs `0.69+`) | Good (not measured with same test set) | Lower / variable |
| **Rogue-app `sudo`/`pkexec` defense** | **Yes** (raised hand by default + caller cmdline HUD) | No | No |
| **Remote / SSH bypass** | Yes (`PAM_IGNORE` by default) | Depends on PAM config | Depends on PAM config |
| **Daemon privilege isolation** | `SO_PEERCRED` + systemd hardening + SELinux | Daemon + systemd | Often runs directly inside PAM / root |
| **Template encryption at rest** | Mode `0600` + TPM 2.0 `systemd-creds` | Check host store config | Typically plaintext `.dat` |
| **External security audit** | No | No | No |

---

## 5. Honest Residual Risks & Gaps

1. **Matte printed photo and 3D silicone mask attacks are NOT yet live-tested.**  
   Stage-1 IR rejection stopped phone screens cleanly, and OLS stereo parallax targets flat planes, but high-resolution matte inkjet prints under bright IR illumination and sculpted silicone masks can behave differently from emissive displays. Live red-team testing against both is required before claiming full spoof resistance.

2. **Lower theoretical discriminative capacity of `w600k_mbf.onnx` vs. `glintr100.onnx`.**  
   MobileFaceNet (`13 MB`) is well-suited for single-owner laptop authentication (confirmed by `0.231` max impostor vs. `0.690–0.770` genuine), but has lower theoretical separation margin than ResNet-100 (`260 MB`) across identical twins, close relatives, or large multi-user populations.

3. **Same-UID local malware can forge `fastface-hud` confirmation.**  
   `$XDG_RUNTIME_DIR/fastface-hud.sock` is protected at mode `0600`, which blocks other users but **not** malicious processes executing as the same UID. Such malware could send `CONFIRMED` directly to bypass the `Enter` prompt, which is why `Enter` is no longer the default step. It still cannot forge a biometric match in `fastfaced`, so the confirmation layer defends against accidental/unattended rogue prompts rather than full user-account compromise.

4. **`auth_token` traverses a Unix domain socket in plaintext memory.**  
   When `kwallet_hook` is enabled, the unsealed wallet secret crosses `/run/fastface/fastfaced.sock` (restricted to `cred.uid == 0`). `fastfaced` wipes its copy with `explicit_bzero()` immediately after `write_full()`, but the secret still exists transiently in root process memory, kernel socket buffers, and PAM item storage (`pam_set_item(PAM_AUTHTOK)`).

5. **Heuristic PAD is weaker than a large learned ViT PAD.**  
   `src/liveness.c` relies on deterministic physics cues (cross-spectral IR/RGB consistency, OLS stereo parallax, micro-motion, optional blink bonus). That is fast (`0.03 ms/frame`) and transparent, but less adaptable to sophisticated spoofs than `irlume`'s `liveness_vit.onnx` (343 MB). Collecting real print/replay/mask clips and training `tools/train_liveness.py` (`FastFacePAD`, target `<500 KB` ONNX) is the right path to close this gap without sacrificing latency.

6. **No external audit & third-party C++ inference dependency.**  
   `fastface` has not been reviewed by an independent security firm. It also `dlopen`s system `libonnxruntime.so`, whose large C++ parser and kernel execution surface handles model files and tensor buffers; a memory-safety vulnerability inside ONNX Runtime would execute inside `fastfaced`'s process context (contained primarily by systemd hardening and SELinux).

---

## 6. Prioritized Hardening Recommendations

| Priority | Action | Impact |
|---|---|---|
| **P1** | Live-test high-resolution matte printed photos (varied lighting/angles) and 3D/curved spoofs against `fastfaced`; record failures for regression tests. | Validates or exposes real-world PAD gaps before relying on face unlock for `sudo`. |
| **P1** | Collect labeled live vs. print/replay/dark clips and train `tools/train_liveness.py` (`FastFacePAD`, `<500 KB`) as a secondary Stage-2b verifier alongside physics checks. | Closes the PAD gap vs. `irlume`'s `liveness_vit.onnx` while preserving `<600 ms` unlock. |
| **P2** | Ensure `explicit_bzero()` is applied to `resp.auth_token` on the client side in `src/pam_fastface.c` as well as `src/fastfaced.c` after `pam_set_item(PAM_AUTHTOK)` completes, and verify `kwallet_hook` stays off unless explicitly needed. | Reduces secret dwell time in PAM stack memory. |
| **P2** | Add `DynamicUser`/capability bounding (`CapabilityBoundingSet=`, `SystemCallFilter=@system-service`) and verify `fastfaced` runs with minimal privileges needed for `/dev/video*`, `/dev/tpmrm0`, and `SO_PEERCRED`. | Contains blast radius of any future bug in `fastfaced` or `libonnxruntime.so`. |
| **P2** | Document optional `glintr100.onnx` opt-in for users who prioritize twin/high-population accuracy over latency, and warn against enabling `FF_FLAG_ALLOW_DARK_IR` on high-security `sudo`/`polkit` profiles where cross-spectral RGB checks are disabled. | Lets risk-averse deployments tune the accuracy/latency trade-off explicitly. |
| **P3** | Pin/verify SHA-256 hashes of ONNX model files in `/var/lib/fastface/models/` (root-owned `0644`, parent `0755`) and enforce `lstat` + regular-file checks on template files before invoking `systemd-creds`. | Prevents model tampering and symlink edge cases. |
| **P3** | Add CI/offline regression tests replaying recorded genuine, impostor, dark-IR, and spoof clips, plus fuzzing the `ff_request` socket framing and `ff_template_store` parser with ASan/UBSan. | Catches parser memory bugs and accuracy regressions automatically. |
