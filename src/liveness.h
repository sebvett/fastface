#ifndef FASTFACE_LIVENESS_H
#define FASTFACE_LIVENESS_H

#include "face_pipe.h"
#include <math.h>
#include <stdint.h>

#define FF_LIVE_WINDOW 16
#define FF_LIVE_PASS   0.72f       /* score needed when both cameras see the face */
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

/* Largest values a genuine calibration can hold. `fastface setup` / `calibrate` clamp
 * their fitted tolerances just below these (fit_ols), so anything bigger was not
 * produced by them and would weaken or switch off the camera-agreement check. */
#define FF_CAL_MAX_TOL        0.21f /* fraction of image width / height */
#define FF_CAL_MAX_TOL_SCALE  0.46f
#define FF_CAL_MAX_OFFSET     0.30f /* expected RGB-IR face offset at usable distances */

/* 1 if the calibration is well-formed and within the limits above. Inline so that
 * fastface-enroll-helper applies the same rule without linking the liveness code. */
static inline int ff_parallax_valid(const struct ff_parallax_cal *c) {
    if (!c || c->magic != FF_CAL_MAGIC || c->version != FF_CAL_VERSION || c->samples == 0) return 0;
    if (!isfinite(c->ax) || !isfinite(c->bx) || !isfinite(c->ay) || !isfinite(c->by)) return 0;
    /* Written so that NaN fails too. */
    if (!(c->tol_x >= 0.0f && c->tol_x <= FF_CAL_MAX_TOL)) return 0;
    if (!(c->tol_y >= 0.0f && c->tol_y <= FF_CAL_MAX_TOL)) return 0;
    if (!(c->tol_scale >= 0.0f && c->tol_scale <= FF_CAL_MAX_TOL_SCALE)) return 0;
    if (!(c->scale_ratio >= 0.55f && c->scale_ratio <= 1.85f)) return 0;
    /* Eye distance / image width at the far and near ends of normal use. */
    const float d[2] = { 0.05f, 0.25f };
    for (int i = 0; i < 2; i++) {
        if (!(fabsf(c->ax + c->bx * d[i]) <= FF_CAL_MAX_OFFSET)) return 0;
        if (!(fabsf(c->ay + c->by * d[i]) <= FF_CAL_MAX_OFFSET)) return 0;
    }
    return 1;
}

enum ff_spoof_reason {
    FF_SPOOF_NONE              = 0,
    FF_SPOOF_INSUFFICIENT_DATA = 1,
    FF_SPOOF_LOW_IR_CONTRAST   = 2,
    FF_SPOOF_SCREEN_ABSORB_IR  = 3,
    FF_SPOOF_FLAT_TEXTURE      = 4,
    FF_SPOOF_STATIC_FROZEN     = 5,
    FF_SPOOF_CROSS_SPEC_MISMATCH = 6,
    FF_SPOOF_NO_RGB_FACE       = 7, /* lit, but the colour camera sees no face: proves nothing */
};

struct ff_liveness_result {
    float    live_score;      /* rolling [0..1] */
    float    ir_mean;         /* IR face-region mean intensity */
    float    ir_contrast;     /* IR face-region std dev */
    float    ir_texture;      /* IR Laplacian energy */
    float    ir_glare;        /* fraction of saturated IR pixels (>=250) */
    float    ir_spec_peak;    /* fraction of localized IR specular peaks */
    float    cross_spec;      /* RGB vs IR reflectance consistency [0..1] */
    float    contrast_score;  /* parts of the score, for the log: contrast and texture [0..1] */
    float    texture_score;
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

/* Clears everything, including any calibration: call ff_liveness_set_calibration after. */
void ff_liveness_reset(struct ff_liveness_ctx *ctx);
void ff_liveness_set_calibration(struct ff_liveness_ctx *ctx, const struct ff_parallax_cal *cal);

int ff_parallax_load(const char *path, struct ff_parallax_cal *cal);
int ff_parallax_save(const char *path, const struct ff_parallax_cal *cal);

/* Update rolling liveness state with a new IR frame (and optional paired RGB frame).
 * With has_rgb set and rgb_det NULL (no face in the colour image) the frame adds no
 * evidence and is never ready; the reason is FF_SPOOF_NO_RGB_FACE. */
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
