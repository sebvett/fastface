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
- IR: `/dev/video3` (`640x360 @ 30fps`, `GREY`)
- Previous `irlume 0.16.0` baseline: `3.365 s` (successful match), `~35 s` (`deadline-expired` on first attempt)

## Build
```sh
make
```

## Benchmarks
```sh
# Phase 1: V4L2 dual-camera streaming & sync benchmark
./build/cam_bench 1500

# Phase 2: ONNX Runtime model latency sweep (1/2/4/6 threads)
./build/ort_bench

# Phase 2: Parallel camera open + paired ring buffer + live ORT pipeline
./build/ort_bench --live
```
