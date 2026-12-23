# fastface

Sub-500 ms, continuous-video, dual-camera (850 nm IR + RGB) face authentication for Linux — written from scratch in C11 with a native Qt6/`LayerShellQt` HUD and KDE Plasma 6 System Settings module.

> **Benchmark highlight (Intel i7-1370P, same laptop & camera, 3 warm daemon runs):**  
> **`412 ms` mean cold-open unlock** (`390 ms` best, right above the `360 ms` camera hardware floor) — **9.2× faster**, **10.9× less RAM**, and **46× smaller models** than `irlume 0.16.0`.

## Head-to-Head Results

| Metric | `fastface` | `irlume 0.16.0` | Difference |
|---|---:|---:|---|
| Cold-open mean latency | **`411.9 ms`** (`390.2 ms` best) | `3,772.2 ms` (`3,358.6 ms` best) | **`9.2× faster`** |
| Daemon peak RSS | **`107.0 MiB`** | `1,171.4 MiB` | **`10.9× less RAM`** |
| Total model disk size | **`13.2 MB`** | `604.1 MB` | **`46× smaller`** |
| Reliability (3-run bench) | **`3/3` (100%)** | `2/3` (`run 1` exited `rc=1`) | `0` failures |
| Human impostor rejection | **`177/177` frames rejected** | — | `max 0.231` vs `0.690–0.770` genuine |
| Phone screen spoof | **`0` IR face detections** | ViT PAD | Blocked natively at Stage 1 |

## Key Features
- **Continuous synchronized dual-camera streaming:** Parallel `pthread` V4L2 `MMAP` open (`134 ms` combined) on auto-discovered stable `/dev/v4l/by-path/*-video-index0` IR (`GREY`) + RGB (`YUYV`) pairs (`Δt ≈ 0.5 ms` @ `30 fps`). Cameras stay **OFF at 0 W** when idle.
- **Fast lightweight ONNX pipeline (CPU):** YuNet 5-point detector (`~5 ms`), Umeyama `112×112` alignment, and MobileFaceNet `w600k_mbf.onnx` (`~8 ms`, `13 MB`, `~0.45 GFLOPs`) — zero iGPU wake overhead.
- **Calibrated cross-spectral + temporal liveness (`0.03 ms/frame`):** Checks exposure-normalized 850 nm IR reflectance vs RGB Y-plane (blocks emissive screens), Laplacian texture and calibrated stereo-parallax glare handling (resilient to bright-room/window glare while preserving strict spoof rejection), OLS-calibrated 3D stereo parallax (`dx`, `dy` vs inverse depth `d_norm`), micro-motion/yaw parallax, and blink fast-confirm bonus (never a mandatory wait). Seamless dark IR-only fallback when RGB luminance `< 20`.
- **Native KDE Plasma 6 integration:**
  - **Plasma 6.8+ lockscreen (`kde-face`):** Uses `/etc/pam.d/kde-face` (`no_hud timeout=4000`, no `race_fprintd`) and `/etc/xdg/kscreenlockerrc` (`[Authenticators] Face=true`), leaving `/etc/pam.d/kde` (password) and `/etc/pam.d/kde-fingerprint` (`fprintd`) stock so face unlock goes straight to the desktop without `NoPasswordUnlock.qml` and fingerprint runs cleanly in parallel.
  - `fastface-hud`: Qt6/QML + `LayerShellQt` top-center pill pinned to the built-in laptop display (`eDP-*`) right below the camera bezel, with top-edge light-bar animation, face + fingerprint icons, caller/command display (`/proc/<ppid>/comm` + `/proc/self/cmdline`), and **order-independent Enter confirmation** on `sudo` & `pkexec` (guards against accidental/rogue background prompts).
  - `kcm_fastface`: Native Plasma 6 System Settings module (`KQuickConfigModule` + Kirigami `FormCard`) under **Security & Privacy → Face Authentication**.
- **Linux auth & security:** `SO_PEERCRED`-authenticated Unix socket daemon (`fastfaced`), hardened systemd unit, automatic SSH/remote bypass (`PAM_IGNORE`), parallel `fprintd-verify` racing on `sudo`/`polkit-1`, TPM 2.0 sealing (`systemd-creds`) for templates and optional KWallet `PAM_AUTHTOK` unsealing.

## Default Settings

| Setting | Default | Notes |
|---|---|---|
| Recognition model | `w600k_mbf.onnx` | 13 MB MobileFaceNet, 512-D L2-normalized embedding |
| Detector model | `face_detection_yunet_2023mar.onnx` | 228 KB, fixed `640×640` input |
| ONNX CPU threads | `4` | `inter_op=1`, `ORT_ENABLE_ALL` |
| Lit / dark cosine threshold | `0.42` / `0.42` | Genuine: `0.69–0.77`, tested impostors: `0.02–0.23` |
| Require head turn | Off | A step for `sudo` and admin prompts only: `fastface-pam-ctl factors face,turn`; works lit or dark. Simulated flat prints, moved, tilted or shaken: none passed. Not tested on real prints or masks |
| Dark IR-only luma threshold | `20.0` | RGB Y-plane below `20` falls back to IR-only + temporal PAD (5 matching frames instead of 3); a missing or busy RGB camera is refused, not treated as dark |
| Stereo sync tolerance | `5.0 ms` | Measured steady-state jitter is `0.4–0.6 ms` |
| Scan timeout (`sudo`/`polkit-1`) | `30 s` | `Esc` cancels immediately to password; Enter wait is indefinite |
| Scan timeout (`kde-face`/`plasmalogin`) | `4 s` | Hands-free; Plasma 6.8+ `kde-face` (`no_hud`) unlocks straight to desktop while stock `kde` (password) and `kde-fingerprint` run in parallel |
| Cooldown | `1 s` after `3` consecutive fails | Per-user rate limiting |
| SSH / remote bypass | **ON** | Returns `PAM_IGNORE` if `PAM_RHOST`/`SSH_*` is set |
| TPM 2.0 sealing | Optional (`--tpm-seal`) | Uses `systemd-creds` with `/dev/tpmrm0` |

## Install (Fedora / Aurora / Bazzite RPM Repo)

```sh
sudo curl -fsSL https://sebvett.github.io/fastface/fastface.repo -o /etc/yum.repos.d/fastface.repo
sudo dnf install fastface fastface-hud fastface-kcm
# (or on rpm-ostree / Aurora: sudo rpm-ostree install fastface fastface-hud fastface-kcm)

sudo fastface-fetch-models
sudo systemctl enable --now fastfaced.service
systemctl --user enable --now fastface-hud.service
```

Then open **System Settings → Security & Privacy → Face Authentication** and click **Set Up Face Authentication** (runs enrollment + 360°/far-to-near stereo parallax calibration in a single 10-second sweep), then flip **Enable for Login, Lock Screen & sudo**!

*(On GNOME/XFCE/Sway/Hyprland or from CLI, run `fastface setup --seconds 10`.)*

## Build from Source

Requires `gcc`, `make`, `libonnxruntime.so.1` (system or bundled), and `libpam.so.0`. For the Qt6 HUD and Plasma 6 KCM, build inside a container/toolbox with `cmake`, `extra-cmake-modules`, `qt6-qtbase-devel`, `qt6-qtdeclarative-devel`, `layer-shell-qt-devel`, `kf6-kcmutils-devel`, `kf6-ki18n-devel`, `kf6-kcoreaddons-devel`, and `kf6-kirigami-addons-devel` (see [kcm/README.md](kcm/README.md)).

```sh
# Core C binaries + PAM module (zero warnings, -Wall -Wextra -Werror)
make

# Offline liveness + real-clip impostor regression suite
make test

# Qt6/LayerShellQt HUD
cmake -S hud -B build/hud -DCMAKE_BUILD_TYPE=Release
cmake --build build/hud -j$(nproc)
cp build/hud/fastface-hud build/fastface-hud

# Place ONNX models in models/
# - face_detection_yunet_2023mar.onnx
# - w600k_mbf.onnx (InsightFace buffalo_sc)
```

## Onboarding (First-Time Setup)

1. **Verify camera discovery:** `./build/fastface discover` (resolves stable `/dev/v4l/by-path/*-video-index0` IR + RGB pair).
2. **One-shot setup (enroll + parallax calibration):** `./build/fastface setup --seconds 10` (look Center → Up → Right → Down → Left → Far → Near; captures 6 settled IR + up to 6 RGB templates and fits `calibration.bin`, both mode `0600`). *(Or run `enroll` and `calibrate` separately.)*
3. **Verify standalone:** `./build/fastface verify` (confirm sub-500 ms match in lit and dark rooms).
4. **Install daemon, HUD, and PAM configs:** `sudo ./deploy/install.sh` (automatically backs up `/etc/pam.d/{sudo,polkit-1,kde,kde-face,plasmalogin}` and `/etc/xdg/kscreenlockerrc` once under `/var/lib/fastface/pam-backup-*`, configures `/etc/pam.d/kde-face` + `[Authenticators] Face=true` while keeping `/etc/pam.d/kde` stock, and relabels SELinux contexts), then enable the user HUD:
   ```sh
   systemctl --user daemon-reload
   systemctl --user enable --now fastface-hud.service
   ```
5. **Optional TPM 2.0 sealing:** `sudo fastface seal-templates` / `sudo fastface seal-wallet`.
6. **Rollback anytime:** `sudo ./deploy/uninstall.sh`.

## Documentation & Tooling
- [SPEC.md](SPEC.md) — Architecture, hardware measurements, GPU/power/FLOPs analysis, and phased plan.
- [docs/SECURITY_AUDIT.md](docs/SECURITY_AUDIT.md) — Candid comparison vs `irlume` and `howdy`, threat model, and residual risks.
- [deploy/pam-snippets.md](deploy/pam-snippets.md) — Safe PAM cutover guide.
- [kcm/README.md](kcm/README.md) — KDE Plasma 6 System Settings module build/install guide.
- [tools/train_liveness.py](tools/train_liveness.py) — Compact (`< 500 KB` ONNX) PyTorch temporal + cross-spectral PAD trainer.
- [tools/make_parallax_demo.py](tools/make_parallax_demo.py) & [tools/make_comparison_video.py](tools/make_comparison_video.py) — Demo/benchmark video generators.

## License
[MIT](LICENSE)
