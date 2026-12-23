#ifndef FASTFACE_TESTS_SYNTH_FRAMES_H
#define FASTFACE_TESTS_SYNTH_FRAMES_H

/* Synthetic IR / RGB face frames shared by the tests. */

#include "../src/face_pipe.h"

#include <math.h>
#include <stdint.h>
#include <string.h>

#define IR_W 640u
#define IR_H 360u
#define RGB_W 640u
#define RGB_H 480u

static inline uint8_t clamp_u8_f(float v) {
    if (v < 0.0f) return 0;
    if (v > 255.0f) return 255;
    return (uint8_t)lrintf(v);
}

static inline struct ff_face_det make_ir_det(float dx, float dy, float eye_delta_px, float nose_dx) {
    struct ff_face_det d;
    memset(&d, 0, sizeof(d));
    d.x = 220.0f + dx;
    d.y = 80.0f + dy;
    d.w = 200.0f;
    d.h = 200.0f;
    d.score = 0.96f;
    d.kps[0][0] = d.x + 60.0f - eye_delta_px * 0.5f;
    d.kps[0][1] = d.y + 68.0f;
    d.kps[1][0] = d.x + 140.0f + eye_delta_px * 0.5f;
    d.kps[1][1] = d.y + 68.0f;
    d.kps[2][0] = d.x + 100.0f + nose_dx;
    d.kps[2][1] = d.y + 108.0f;
    d.kps[3][0] = d.x + 70.0f;
    d.kps[3][1] = d.y + 148.0f;
    d.kps[4][0] = d.x + 130.0f;
    d.kps[4][1] = d.y + 148.0f;
    return d;
}

static inline struct ff_face_det make_rgb_det_for_offset(const struct ff_face_det *ir_det,
                                                  float norm_dx, float norm_dy,
                                                  float eye_scale_factor) {
    float ir_cx = (ir_det->x + 0.5f * ir_det->w) / (float)IR_W;
    float ir_cy = (ir_det->y + 0.5f * ir_det->h) / (float)IR_H;
    float ir_ed = hypotf(ir_det->kps[1][0] - ir_det->kps[0][0],
                         ir_det->kps[1][1] - ir_det->kps[0][1]);
    float ir_diag = hypotf((float)IR_W, (float)IR_H);
    float rgb_diag = hypotf((float)RGB_W, (float)RGB_H);

    float rgb_cx = (ir_cx + norm_dx) * (float)RGB_W;
    float rgb_cy = (ir_cy + norm_dy) * (float)RGB_H;
    float rgb_w = ir_det->w;
    float rgb_h = ir_det->h * ((float)RGB_H / (float)IR_H);
    float rgb_ed = ir_ed * (rgb_diag / ir_diag) * eye_scale_factor;

    struct ff_face_det d;
    memset(&d, 0, sizeof(d));
    d.x = rgb_cx - 0.5f * rgb_w;
    d.y = rgb_cy - 0.5f * rgb_h;
    d.w = rgb_w;
    d.h = rgb_h;
    d.score = 0.95f;
    d.kps[0][0] = rgb_cx - 0.5f * rgb_ed;
    d.kps[0][1] = d.y + 0.34f * d.h;
    d.kps[1][0] = rgb_cx + 0.5f * rgb_ed;
    d.kps[1][1] = d.y + 0.34f * d.h;
    d.kps[2][0] = rgb_cx;
    d.kps[2][1] = d.y + 0.54f * d.h;
    d.kps[3][0] = rgb_cx - 0.35f * rgb_ed;
    d.kps[3][1] = d.y + 0.74f * d.h;
    d.kps[4][0] = rgb_cx + 0.35f * rgb_ed;
    d.kps[4][1] = d.y + 0.74f * d.h;
    return d;
}

static inline void fill_realistic_ir(uint8_t *buf, const struct ff_face_det *det,
                              float frame_bias, float phase, int eye_closed) {
    memset(buf, 22, (size_t)IR_W * IR_H);
    int x0 = (int)floorf(det->x);
    int y0 = (int)floorf(det->y);
    int x1 = (int)ceilf(det->x + det->w);
    int y1 = (int)ceilf(det->y + det->h);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int)IR_W) x1 = (int)IR_W;
    if (y1 > (int)IR_H) y1 = (int)IR_H;

    for (int y = y0; y < y1; y++) {
        uint8_t *row = buf + (size_t)y * IR_W;
        float v = ((float)y - det->y) / det->h;
        for (int x = x0; x < x1; x++) {
            float u = ((float)x - det->x) / det->w;
            float r = hypotf(u - 0.5f, v - 0.48f);
            float base = 132.0f + 42.0f * (1.0f - 2.2f * r) + frame_bias;
            /* Organic high-frequency micro-texture yielding strong Laplacian energy. */
            float tex = 14.0f * sinf((float)x * 1.35f + phase) * cosf((float)y * 1.25f)
                      + 9.0f * sinf((float)(x + y) * 1.15f - phase * 0.5f);
            /* Strong nose ridge highlight and mouth recess for facial contrast. */
            float nose_d = hypotf((float)x - det->kps[2][0], (float)y - det->kps[2][1]);
            float nose_add = (nose_d < 18.0f) ? (38.0f * (1.0f - nose_d / 18.0f)) : 0.0f;
            float mouth_d = hypotf(((float)x - 0.5f * (det->kps[3][0] + det->kps[4][0])) * 0.6f,
                                   (float)y - det->kps[3][1]);
            float mouth_sub = (mouth_d < 16.0f) ? (45.0f * (1.0f - mouth_d / 16.0f)) : 0.0f;

            float val = base + tex + nose_add - mouth_sub;

            /* Eye patches: bright when open so baseline stays high, dimmed on blink. */
            for (int e = 0; e < 2; e++) {
                float ed = hypotf((float)x - det->kps[e][0], (float)y - det->kps[e][1]);
                if (ed < 13.0f) {
                    val = eye_closed ? (70.0f + 0.3f * tex) : (145.0f + 0.3f * tex);
                }
            }

            if (val < 20.0f) val = 20.0f;
            if (val > 225.0f) val = 225.0f;
            row[x] = clamp_u8_f(val);
        }
    }
}

static inline void fill_realistic_yuyv(uint8_t *buf, const struct ff_face_det *det, float phase) {
    for (uint32_t i = 0; i < RGB_W * RGB_H; i++) {
        buf[2u * i] = 32u;
        buf[2u * i + 1u] = 128u;
    }
    int x0 = (int)floorf(det->x);
    int y0 = (int)floorf(det->y);
    int x1 = (int)ceilf(det->x + det->w);
    int y1 = (int)ceilf(det->y + det->h);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int)RGB_W) x1 = (int)RGB_W;
    if (y1 > (int)RGB_H) y1 = (int)RGB_H;

    for (int y = y0; y < y1; y++) {
        uint8_t *row = buf + (size_t)y * (RGB_W * 2u);
        float v = ((float)y - det->y) / det->h;
        for (int x = x0; x < x1; x++) {
            float u = ((float)x - det->x) / det->w;
            float r = hypotf(u - 0.5f, v - 0.48f);
            float val = 135.0f + 45.0f * (1.0f - 2.0f * r)
                      + 18.0f * sinf((float)x * 0.25f + phase) * cosf((float)y * 0.20f);
            if (val < 20.0f) val = 20.0f;
            if (val > 235.0f) val = 235.0f;
            row[(size_t)x * 2u] = clamp_u8_f(val);
        }
    }
}

static inline void fill_screen_dark_ir(uint8_t *buf, const struct ff_face_det *det, float phase) {
    memset(buf, 8, (size_t)IR_W * IR_H);
    int x0 = (int)floorf(det->x);
    int y0 = (int)floorf(det->y);
    int x1 = (int)ceilf(det->x + det->w);
    int y1 = (int)ceilf(det->y + det->h);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int)IR_W) x1 = (int)IR_W;
    if (y1 > (int)IR_H) y1 = (int)IR_H;

    for (int y = y0; y < y1; y++) {
        uint8_t *row = buf + (size_t)y * IR_W;
        for (int x = x0; x < x1; x++) {
            float val = 10.0f + 3.0f * sinf((float)x * 0.1f + phase);
            row[x] = clamp_u8_f(val);
        }
    }
}

static inline void fill_flat_gradient_ir(uint8_t *buf, const struct ff_face_det *det, float bias) {
    memset(buf, 110, (size_t)IR_W * IR_H);
    int x0 = (int)floorf(det->x);
    int y0 = (int)floorf(det->y);
    int x1 = (int)ceilf(det->x + det->w);
    int y1 = (int)ceilf(det->y + det->h);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int)IR_W) x1 = (int)IR_W;
    if (y1 > (int)IR_H) y1 = (int)IR_H;

    /* Linear ramp: high std dev (>= 9) to avoid LOW_IR_CONTRAST, ~0 Laplacian energy. */
    for (int y = y0; y < y1; y++) {
        uint8_t *row = buf + (size_t)y * IR_W;
        for (int x = x0; x < x1; x++) {
            float t = ((float)x - det->x) / det->w;
            row[x] = clamp_u8_f(70.0f + 110.0f * t + bias);
        }
    }
}

#endif /* FASTFACE_TESTS_SYNTH_FRAMES_H */
