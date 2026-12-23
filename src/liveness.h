#ifndef FASTFACE_LIVENESS_H
#define FASTFACE_LIVENESS_H

#include "face_pipe.h"
#include <stdint.h>

#define FF_LIVE_WINDOW 16
#define FF_CAL_MAGIC   0x4643414Cu /* "FCAL" */
#define FF_CAL_VERSION 1u
#define FF_DEFAULT_CAL_PATH "/var/lib/fastface/calibration.bin"

struct ff_parallax_cal {
    uint32_t magic;
    uint32_t version;
    float    ax;        /* dx = (rgb_cx - ir_cx) ~= ax + bx * d, d = ir_eye_dist / ir_w */
    float    bx;
    float    ay;        /* dy = (rgb_cy - ir_cy) ~= ay + by * d */
    float    by;
    float    scale_ratio; /* (rgb_eye_dist / rgb_diag) / (ir_eye_dist / ir_diag) */
    float    tol_x;     /* residual tolerance for dx */
    float    tol_y;     /* residual tolerance for dy */
    float    tol_scale; /* relative tolerance for scale ratio */
    uint32_t samples;
};

enum ff_spoof_reason {
    FF_SPOOF_NONE              = 0,
    FF_SPOOF_INSUFFICIENT_DATA = 1,
    FF_SPOOF_LOW_IR_CONTRAST   = 2,
    FF_SPOOF_SCREEN_ABSORB_IR  = 3,
    FF_SPOOF_FLAT_TEXTURE      = 4,
    FF_SPOOF_STATIC_FROZEN     = 5,
    FF_SPOOF_CROSS_SPEC_MISMATCH = 6,
};

struct ff_liveness_result {
    float    live_score;      /* rolling [0..1] */
    float    ir_mean;         /* IR face-region mean intensity */
    float    ir_contrast;     /* IR face-region std dev */
    float    ir_texture;      /* IR Laplacian energy */
    float    ir_glare;        /* fraction of saturated IR pixels (>=250) */
    float    ir_spec_peak;    /* fraction of localized IR specular peaks */
    float    cross_spec;      /* RGB vs IR reflectance consistency [0..1] */
    float    motion_score;    /* temporal micro-motion / parallax [0..1] */
    float    eye_delta;       /* max eye-region intensity dip (blink cue) */
    int      blink_seen;      /* 1 if natural blink fast-confirm observed */
    int      ready_early_exit;/* 1 if enough evidence collected to accept */
    int      frames_seen;
    enum ff_spoof_reason reason;
};

struct ff_live_sample {
    double ts_ms;
    float  ir_mean;
    float  ir_std;
    float  ir_lap;
    float  rgb_mean;
    float  rgb_std;
    float  eye_mean;
    float  centroid_x;
    float  centroid_y;
    float  eye_dist;
    float  nose_ratio; /* (nose_x - eye_mid_x) / eye_dist for 3D yaw parallax */
    int    has_rgb;
};

struct ff_liveness_ctx {
    struct ff_live_sample win[FF_LIVE_WINDOW];
    int head;
    int count;
    int blink_seen;
    float eye_baseline;
    float live_ema;
    int has_cal;
    struct ff_parallax_cal cal;
};

void ff_liveness_reset(struct ff_liveness_ctx *ctx);
void ff_liveness_set_calibration(struct ff_liveness_ctx *ctx, const struct ff_parallax_cal *cal);

int ff_parallax_load(const char *path, struct ff_parallax_cal *cal);
int ff_parallax_save(const char *path, const struct ff_parallax_cal *cal);

/* Update rolling liveness state with a new IR frame (and optional paired RGB frame).
 * rgb_det may be NULL when has_rgb==0 or RGB detection wasn't run. */
void ff_liveness_update(struct ff_liveness_ctx *ctx,
                        double ts_ms,
                        const uint8_t *ir, uint32_t ir_w, uint32_t ir_h, uint32_t ir_bpl,
                        const struct ff_face_det *ir_det,
                        int has_rgb,
                        const uint8_t *rgb_yuyv, uint32_t rgb_w, uint32_t rgb_h, uint32_t rgb_bpl,
                        const struct ff_face_det *rgb_det,
                        struct ff_liveness_result *out);

const char *ff_spoof_reason_str(enum ff_spoof_reason r);

#endif /* FASTFACE_LIVENESS_H */
