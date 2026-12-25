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
- Nobody is recognised while the cameras warm up. Without the infrared flash, the first frame that counts is captured after the request. With it, a check may also use up to two pictures from the half second before the request, and the last picture is always taken after it: see [EARLY_COLLECTION_DESIGN.md](EARLY_COLLECTION_DESIGN.md).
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
- **Phone screen, infrared flash on:** a video of the owner on one phone, tilted to avoid glare, in one bright room: no face in any of `148` infrared images. The owner was let in `6/6` times on a recording and `8/8` live. Without the flash the phone's picture can show up in infrared.
- **Head turn step:** no simulated flat print passed, whether moved, tilted or shaken.
- **Not tested:** real printed photos and masks. See [SECURITY_AUDIT.md](SECURITY_AUDIT.md).

The first two were measured on 21 December 2026, before the face check became stricter.

## How it works

- **Continuous synchronized dual-camera streaming:** Parallel `pthread` V4L2 `MMAP` open (`134 ms` combined) on auto-discovered stable `/dev/v4l/by-path/*-video-index0` IR (`GREY`) + RGB (`YUYV`) pairs (`Δt ≈ 0.5 ms` @ `30 fps`).
- **Fast lightweight ONNX pipeline (CPU):** YuNet 5-point detector (`~5 ms`), Umeyama `112×112` alignment, and MobileFaceNet `w600k_mbf.onnx` (`~8 ms`, `13 MB`, `~0.45 GFLOPs`) — zero iGPU wake overhead.
- **Keeping the camera awake:** on mains power the daemon asks the camera driver a question every 1.5 s, so that Linux does not put the USB camera to sleep. Nothing is filmed. Three pictures were then ready 0.56 s after a cold start began, against 0.66 s (6 and 5 starts). It cost about 10 ms of processor time in 24 s; the camera's own power use was not measured. Off on battery.
- **Infrared flash:** where the camera supports it, its infrared light is on in every other image and the unlit image is subtracted from the lit one. What is left is only what the camera's own light adds: room light and pictures a screen makes itself cancel out. Used for every check that can let somebody in, not for "Lock when away". In a dim room it adds about `0.3 s` when the cameras start cold (`0.72 s` against `0.41-0.52 s`) and `0.37 s` when they are already running (`0.50 s` against `0.13 s`). Pictures from just before the request win back about `0.2 s` of the second figure, going by recordings played in real time. A printed photo reflects the light like a face, so this does not stop one.
- **Liveness check (`0.03 ms/frame`):** Hand-written rules with no trained model; compares infrared with colour, checks that the face sits at the expected place in both pictures, and inspects texture, glare and small movements, with a blink helping but never required. Where the camera supports it, an alternating infrared flash subtracts unlit frames to cancel room and screen light. Accepting takes 3 matching live pictures in a row with colour, or 5 in the dark; a missing or busy colour camera is refused rather than treated as dark.

## Other cameras

Everything above was measured with one camera, which delivers `GREY` infrared and `YUYV` colour. If a laptop has both of those on `-video-index0`, fastface looks no further. Otherwise it also considers the following. **These have been tested with synthetic frames only, never with a real camera.**

| Camera | Treatment |
|---|---|
| Any `-video-index<n>` | Used if it delivers images. Metadata devices are never cameras |
| `Y16` infrared | Fixed scale: 16 significant bits unless `ir-bits` says otherwise. A camera with fewer bits then looks too dark, not too bright. If a value does not fit in `ir-bits`, the image is dropped |
| `NV12` infrared | Only if the camera's name says infrared, because colour cameras use `NV12` too. An image with colour in it is dropped |
| `MJPG` colour | Decoded with `libturbojpeg`, if installed. Damaged, progressive and wrongly sized images are dropped |

- The infrared flash is only used with `GREY`. The other formats run without it.
- An infrared image can be at most 230,400 pixels (`640×360`). A camera that only does `640×480` is refused, in any format.
- With more than one other video device on the infrared camera's USB interface, the flash stays off: it is not certain which one says whether the light was on.

`fastface doctor` shows which cameras and formats were found and what is wrong. It changes nothing, and turns the camera on only with `--capture`.

To choose between several cameras, root can write `/etc/fastface/cameras.conf`:

```
# comments go on lines of their own
ir=5986:2145
rgb=5986:2145
ir-bits=10
```

`ir` and `rgb` are USB `vendor:product` or `vendor:product:serial`; `ir-bits` is for `Y16` (10, 12, 14 or 16). Every line is optional. The file limits which cameras a face can be set up with, and a face set up with others is refused until it is set up again. If a named camera is missing or the file has a mistake, no camera is used. These ids are what a device says about itself, so they choose between cameras but do not prove that one is genuine.

## Defaults

| Setting | Default | Notes |
|---|---|---|
| Recognition model | `w600k_mbf.onnx` | 13 MB MobileFaceNet, 512-D L2-normalized embedding |
| Detector model | `face_detection_yunet_2023mar.onnx` | 228 KB, fixed `640×640` input |
| ONNX CPU threads | `4` | `inter_op=1`, `ORT_ENABLE_ALL` |
| Lit / dark cosine threshold | `0.42` / `0.42` | Genuine: `0.69–0.77`, tested impostors: `0.02–0.23` |
| Head turn | Off | A step for `sudo` and admin prompts only: works lit or dark. Simulated flat prints, moved, tilted or shaken: none passed. Not tested on real prints or masks |
| Dark IR-only luma threshold | `20.0` | RGB Y-plane below `20` falls back to IR-only + temporal PAD (5 matching frames instead of 3); a missing or busy RGB camera is refused, not treated as dark |
| Camera sync tolerance | `5.0 ms` | Measured steady-state jitter is `0.4–0.6 ms` |
| Scan timeout (`sudo`/`polkit-1`) | `30 s` | `Esc` cancels immediately to password |
| Scan timeout (`kde-face`/`plasmalogin`) | `4 s` | Hands-free; Plasma 6.8+ `kde-face` (`no_hud`) unlocks straight to desktop while stock `kde` (password) and `kde-fingerprint` run in parallel |
| Lockout | `5` rejected faces | Per user. Cancelled attempts count at one per 2.5 s of looking at a rejected face; seeing nobody does not count. Cleared only when that user enters their password for sudo or at the login screen, or sets up their face again (the lock screen and admin prompts cannot end it; passwords always work). There is no pause between tries, because a miss takes the whole scan timeout and Plasma drops face unlock after a few instant failures. |
| SSH / remote bypass | **ON** | Returns `PAM_IGNORE` if `PAM_RHOST`/`SSH_*` is set |
| TPM 2.0 sealing | Optional (`--tpm-seal`) | Uses `systemd-creds` with `/dev/tpmrm0` |
