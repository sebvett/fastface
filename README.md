# fastface

Low-latency, continuous-video dual-camera (IR + RGB) face authentication for Linux.

See [SPEC.md](SPEC.md) for the full design, measured hardware baseline, and phased plan.

Built from scratch in C for:
- **Continuous streaming:** V4L2 `MMAP` ring buffer on IR (always-on in the dark) and RGB (opportunistic when lit), no multi-still cold-open batching.
- **Fast early-exit verification:** Lightweight face detection/recognition + temporal liveness model over a short video window, unlocking as soon as confidence crosses threshold.
- **Small footprint:** Clean C daemon + `pam_fastface.so`; TPM 2.0 sealing can be layered in later via `systemd-creds` / `tpm2-tss`.

## Hardware baseline (measured)
- Host: 13th Gen Intel Core i7-1370P (14c/20t), Iris Xe (`/dev/dri/renderD128`)
- RGB: `/dev/video1` (`640x480 @ 30fps`, `YUYV`/`MJPG`)
- IR: `/dev/video3` (`640x360 @ 15fps`, `GREY`)
- Previous `irlume 0.16.0` baseline: `3.365 s` (successful match), `~35 s` (`deadline-expired` on first attempt)

## Build (inside `fedora-toolbox-44`)
```sh
toolbox run -c fedora-toolbox-44 make
```

## Run Phase 1 camera benchmark
```sh
toolbox run -c fedora-toolbox-44 ./build/cam_bench
```
