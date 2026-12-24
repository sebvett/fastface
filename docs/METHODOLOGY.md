# How fastface was measured

One laptop (ThinkPad X1 Carbon Gen 11, Intel i7-1370P, built-in 30 fps infrared and colour cameras), Fedora 45, KDE Plasma 6.8, December 2026. `irlume 0.16.0` ran on the same machine.

## Speed

Time from the request reaching `fastfaced` to its answer, for a face check without extra steps, in normal indoor light on 24 December 2026.

| Unlock | Median | Range | Checks |
|---|---:|---:|---:|
| Camera already running | `124 ms` | `117–144 ms` | 7: 3 from `tools/bench_unlock.py --warm`, 4 on the lock screen |
| Camera off | `474 ms` | `406–1352 ms`, 17 under `500 ms` | 19: 12 from `tools/bench_unlock.py`, 7 in use |

"Under 400ms" is the first row. The camera is already running when the display was off or the laptop asleep and KDE asks a moment after it comes on: `fastface-hud` has the cameras started as the display turns on, and they stay on while a face is in view. Waking the display with Enter does this: the first press only turns it on, and KDE asks at the next one. The second row applies when KDE asks at once: when the mouse moves on a lock screen that is already showing, and sometimes when moving the mouse wakes the display.

- KDE's own time before the request and after the answer is not included. On one unlock it took 140 ms from the answer to the screen being unlocked.
- The first frame that counts is captured after the request. Nothing seen while the cameras warm up is used to recognise anybody.
- Three frames in a row must match and look live, five in the dark. At 30 fps the last two take 67 ms.
- The two slowest cold checks were made while the user was still getting into view: `851 ms`, straight after a check that found nobody, and `1352 ms`, while sitting down.
- Dim rooms are slower. Three lock screen checks in steadily dimmer light took `917`, `876` and `871 ms`, the last with the camera started just ahead of it. All three were accepted. In a dark room with the keyboard backlight off, one check took `563 ms`. With the screen at its lowest brightness as well, another took `621 ms` on infrared alone, with five frames and the camera started just ahead of it.
- Earlier versions of the README said `412 ms` cold. Those runs followed each other so closely that the camera had not gone to sleep.

Run it yourself with `python3 tools/bench_unlock.py 12` and `python3 tools/bench_unlock.py --warm 12`.

## Memory and size

| | `fastface` | `irlume 0.16.0` |
|---|---:|---:|
| Daemon peak RSS | `114 MiB` | `1,171 MiB` |
| Models on disk | `17.8 MB` | `604 MB` |

## Telling people and pictures apart

- **Other people:** `177/177` live frames of two people rejected. Best match `0.231`; the owner scored `0.690–0.770`; the limit is `0.42`.
- **Phone screen:** no face found in infrared at all.
- **Head turn step:** no simulated flat print passed, whether moved, tilted or shaken.
- **Not tested:** real printed photos and masks. See [SECURITY_AUDIT.md](SECURITY_AUDIT.md).

The first two were measured on 21 December 2026, before the face check became stricter.

## How it works

- **Continuous synchronized dual-camera streaming:** Parallel `pthread` V4L2 `MMAP` open (`134 ms` combined) on auto-discovered stable `/dev/v4l/by-path/*-video-index0` IR (`GREY`) + RGB (`YUYV`) pairs (`Δt ≈ 0.5 ms` @ `30 fps`).
- **Fast lightweight ONNX pipeline (CPU):** YuNet 5-point detector (`~5 ms`), Umeyama `112×112` alignment, and MobileFaceNet `w600k_mbf.onnx` (`~8 ms`, `13 MB`, `~0.45 GFLOPs`) — zero iGPU wake overhead.
- **Calibrated cross-spectral + temporal liveness (`0.03 ms/frame`):** Checks exposure-normalized 850 nm IR reflectance vs RGB Y-plane (blocks emissive screens), Laplacian texture and calibrated stereo-parallax glare handling (resilient to bright-room/window glare while preserving strict spoof rejection), OLS-calibrated 3D stereo parallax (`dx`, `dy` vs inverse depth `d_norm`), micro-motion/yaw parallax, and blink fast-confirm bonus (never a mandatory wait). Seamless dark IR-only fallback when RGB luminance `< 20`.

## Defaults

| Setting | Default | Notes |
|---|---|---|
| Recognition model | `w600k_mbf.onnx` | 13 MB MobileFaceNet, 512-D L2-normalized embedding |
| Detector model | `face_detection_yunet_2023mar.onnx` | 228 KB, fixed `640×640` input |
| ONNX CPU threads | `4` | `inter_op=1`, `ORT_ENABLE_ALL` |
| Lit / dark cosine threshold | `0.42` / `0.42` | Genuine: `0.69–0.77`, tested impostors: `0.02–0.23` |
| Head turn | Off | A step for `sudo` and admin prompts only: works lit or dark. Simulated flat prints, moved, tilted or shaken: none passed. Not tested on real prints or masks |
| Dark IR-only luma threshold | `20.0` | RGB Y-plane below `20` falls back to IR-only + temporal PAD (5 matching frames instead of 3); a missing or busy RGB camera is refused, not treated as dark |
| Stereo sync tolerance | `5.0 ms` | Measured steady-state jitter is `0.4–0.6 ms` |
| Scan timeout (`sudo`/`polkit-1`) | `30 s` | `Esc` cancels immediately to password |
| Scan timeout (`kde-face`/`plasmalogin`) | `4 s` | Hands-free; Plasma 6.8+ `kde-face` (`no_hud`) unlocks straight to desktop while stock `kde` (password) and `kde-fingerprint` run in parallel |
| Cooldown | `1 s` after `3` consecutive fails | Per-user rate limiting |
| SSH / remote bypass | **ON** | Returns `PAM_IGNORE` if `PAM_RHOST`/`SSH_*` is set |
| TPM 2.0 sealing | Optional (`--tpm-seal`) | Uses `systemd-creds` with `/dev/tpmrm0` |
