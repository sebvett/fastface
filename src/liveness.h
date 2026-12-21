#ifndef FASTFACE_LIVENESS_H
#define FASTFACE_LIVENESS_H

#include "face_pipe.h"
#include <stdint.h>

#define FF_LIVE_WINDOW 16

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
    float    ir_contrast;     /* IR face-region std dev */
    float    ir_texture;      /* IR Laplacian energy */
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
};

void ff_liveness_reset(struct ff_liveness_ctx *ctx);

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
