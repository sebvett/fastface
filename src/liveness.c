#include "liveness.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static inline float clampf(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline int clampi(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline float smooth01(float v, float lo, float hi) {
    if (hi <= lo) return (v >= hi) ? 1.0f : 0.0f;
    float t = clampf((v - lo) / (hi - lo), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

static inline int abs_i(int v) {
    return (v < 0) ? -v : v;
}

const char *ff_spoof_reason_str(enum ff_spoof_reason r) {
    switch (r) {
        case FF_SPOOF_NONE:                return "none";
        case FF_SPOOF_INSUFFICIENT_DATA:   return "insufficient_data";
        case FF_SPOOF_LOW_IR_CONTRAST:     return "low_ir_contrast";
        case FF_SPOOF_SCREEN_ABSORB_IR:    return "screen_absorb_ir";
        case FF_SPOOF_FLAT_TEXTURE:        return "flat_texture";
        case FF_SPOOF_STATIC_FROZEN:       return "static_frozen";
        case FF_SPOOF_CROSS_SPEC_MISMATCH: return "cross_spec_mismatch";
        case FF_SPOOF_NO_RGB_FACE:         return "no_rgb_face";
        default:                           return "unknown";
    }
}

void ff_liveness_reset(struct ff_liveness_ctx *ctx) {
    if (!ctx) return;
    memset(ctx, 0, sizeof(*ctx));
}

void ff_liveness_set_calibration(struct ff_liveness_ctx *ctx, const struct ff_parallax_cal *cal) {
    if (!ctx) return;
    if (!ff_parallax_valid(cal)) {
        ctx->has_cal = 0;
        memset(&ctx->cal, 0, sizeof(ctx->cal));
        return;
    }
    ctx->has_cal = 1;
    ctx->cal = *cal;
}

int ff_parallax_load(const char *path, struct ff_parallax_cal *cal) {
    if (!path || !cal) return -1;
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    struct ff_parallax_cal tmp;
    size_t n = fread(&tmp, 1, sizeof(tmp), f);
    fclose(f);
    if (n != sizeof(tmp) || !ff_parallax_valid(&tmp)) {
        return -1;
    }
    *cal = tmp;
    return 0;
}

int ff_parallax_save(const char *path, const struct ff_parallax_cal *cal) {
    /* Never write something ff_parallax_load would then refuse. */
    if (!path || !ff_parallax_valid(cal)) return -1;
    char tmp_path[512];
    int pn = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.XXXXXX", path);
    if (pn < 0 || (size_t)pn >= sizeof(tmp_path)) return -1;

    char parent[512];
    snprintf(parent, sizeof(parent), "%s", path);
    char *slash = strrchr(parent, '/');
    if (slash && slash != parent) {
        *slash = '\0';
        (void)mkdir(parent, 0755);
    }

    int fd = mkstemp(tmp_path);
    if (fd < 0) return -1;
    (void)fchmod(fd, 0600);

    ssize_t w = write(fd, cal, sizeof(*cal));
    if (w != (ssize_t)sizeof(*cal) || fsync(fd) != 0) {
        close(fd);
        unlink(tmp_path);
        return -1;
    }
    if (close(fd) != 0 || rename(tmp_path, path) != 0) {
        unlink(tmp_path);
        return -1;
    }
    return 0;
}

/* Compute clamped integer box [x0, x1) x [y0, y1) inside (w, h). Returns 0 if empty. */
static int clamp_box(float bx, float by, float bw, float bh,
                     uint32_t w, uint32_t h,
                     int *ox0, int *oy0, int *ox1, int *oy1) {
    if (w == 0 || h == 0 || bw <= 0.0f || bh <= 0.0f) return 0;
    if (!isfinite(bx) || !isfinite(by) || !isfinite(bw) || !isfinite(bh)) return 0;

    int x0 = clampi((int)floorf(bx), 0, (int)w);
    int y0 = clampi((int)floorf(by), 0, (int)h);
    int x1 = clampi((int)ceilf(bx + bw), 0, (int)w);
    int y1 = clampi((int)ceilf(by + bh), 0, (int)h);

    if (x1 <= x0 || y1 <= y0) return 0;
    *ox0 = x0;
    *oy0 = y0;
    *ox1 = x1;
    *oy1 = y1;
    return 1;
}

/* Mean intensity of a small square IR patch centered at (cx, cy). */
static int sample_eye_patch_ir(const uint8_t *ir, uint32_t w, uint32_t h, uint32_t bpl,
                               float cx, float cy, int radius, float *out_mean) {
    if (!isfinite(cx) || !isfinite(cy) || w == 0 || h == 0) return 0;

    int ix = (int)lroundf(cx);
    int iy = (int)lroundf(cy);
    int x0 = clampi(ix - radius, 0, (int)w - 1);
    int x1 = clampi(ix + radius, 0, (int)w - 1);
    int y0 = clampi(iy - radius, 0, (int)h - 1);
    int y1 = clampi(iy + radius, 0, (int)h - 1);

    uint64_t sum = 0;
    uint32_t n = 0;
    for (int y = y0; y <= y1; y++) {
        const uint8_t *row = ir + (size_t)y * bpl;
        for (int x = x0; x <= x1; x++) {
            sum += row[x];
            n++;
        }
    }
    if (n == 0) return 0;
    *out_mean = (float)((double)sum / (double)n);
    return 1;
}

static float landmark_eye_dist(const struct ff_face_det *det) {
    float dx = det->kps[1][0] - det->kps[0][0];
    float dy = det->kps[1][1] - det->kps[0][1];
    float d = hypotf(dx, dy);
    return isfinite(d) ? d : 0.0f;
}

/* Extract IR face-crop mean, std dev, 4-neighbor Laplacian energy, glare fraction,
 * and localized polymer specular-peak fraction (p >= max(220, mean + 90)).
 * Subsampled by step=2 for sub-0.1 ms execution with zero heap allocation. */
static int compute_ir_stats(const uint8_t *ir, uint32_t w, uint32_t h, uint32_t bpl,
                            int x0, int y0, int x1, int y1,
                            float *out_mean, float *out_std,
                            float *out_lap, float *out_glare,
                            float *out_spec_peak, uint32_t *out_count) {
    uint64_t sum = 0;
    uint64_t sum2 = 0;
    uint32_t n = 0;
    uint32_t glare = 0;

    for (int y = y0; y < y1; y += 2) {
        const uint8_t *row = ir + (size_t)y * bpl;
        for (int x = x0; x < x1; x += 2) {
            uint32_t p = row[x];
            sum += p;
            sum2 += p * p;
            if (p >= 250u) glare++;
            n++;
        }
    }

    if (n < 16) {
        *out_count = n;
        return 0;
    }

    double dmean = (double)sum / (double)n;
    double dvar = (double)sum2 / (double)n - dmean * dmean;
    if (dvar < 0.0) dvar = 0.0;

    /* Localized specular highlight ratio: synthetic silicone/resin masks under
     * 850 nm IR LED show broader glossy peaks than skin subsurface scattering. */
    double spec_thresh_d = dmean + 90.0;
    if (spec_thresh_d < 220.0) spec_thresh_d = 220.0;
    uint32_t spec_thresh = (spec_thresh_d > 255.0) ? 255u : (uint32_t)spec_thresh_d;
    uint32_t spec_hits = 0;
    for (int y = y0; y < y1; y += 2) {
        const uint8_t *row = ir + (size_t)y * bpl;
        for (int x = x0; x < x1; x += 2) {
            if (row[x] >= spec_thresh) spec_hits++;
        }
    }

    /* 3x3 4-neighbor Laplacian absolute energy over interior pixels (step=2). */
    int lx0 = (x0 < 1) ? 1 : x0;
    int ly0 = (y0 < 1) ? 1 : y0;
    int lx1 = (x1 > (int)w - 1) ? ((int)w - 1) : x1;
    int ly1 = (y1 > (int)h - 1) ? ((int)h - 1) : y1;

    uint64_t lap_sum = 0;
    uint32_t lap_n = 0;
    for (int y = ly0; y < ly1; y += 2) {
        const uint8_t *row_u = ir + (size_t)(y - 1) * bpl;
        const uint8_t *row_c = ir + (size_t)y * bpl;
        const uint8_t *row_d = ir + (size_t)(y + 1) * bpl;
        for (int x = lx0; x < lx1; x += 2) {
            int lap = 4 * (int)row_c[x]
                    - (int)row_u[x] - (int)row_d[x]
                    - (int)row_c[x - 1] - (int)row_c[x + 1];
            lap_sum += (uint64_t)abs_i(lap);
            lap_n++;
        }
    }

    *out_mean = (float)dmean;
    *out_std = (float)sqrt(dvar);
    *out_lap = (lap_n > 0) ? (float)((double)lap_sum / (double)lap_n) : 0.0f;
    *out_glare = (float)((double)glare / (double)n);
    *out_spec_peak = (float)((double)spec_hits / (double)n);
    *out_count = n;
    return 1;
}

/* Extract RGB Y-plane mean and std dev from YUYV (Y bytes at even indices). */
static int compute_rgb_y_stats(const uint8_t *yuyv, uint32_t bpl,
                               int x0, int y0, int x1, int y1,
                               float *out_mean, float *out_std) {
    uint64_t sum = 0;
    uint64_t sum2 = 0;
    uint32_t n = 0;

    for (int y = y0; y < y1; y += 2) {
        const uint8_t *row = yuyv + (size_t)y * bpl;
        for (int x = x0; x < x1; x += 2) {
            uint32_t p = row[(size_t)x * 2u];
            sum += p;
            sum2 += p * p;
            n++;
        }
    }
    if (n < 16) return 0;

    double dmean = (double)sum / (double)n;
    double dvar = (double)sum2 / (double)n - dmean * dmean;
    if (dvar < 0.0) dvar = 0.0;
    *out_mean = (float)dmean;
    *out_std = (float)sqrt(dvar);
    return 1;
}

void ff_liveness_update(struct ff_liveness_ctx *ctx,
                        double ts_ms,
                        const uint8_t *ir, uint32_t ir_w, uint32_t ir_h, uint32_t ir_bpl,
                        const struct ff_face_det *ir_det,
                        int has_rgb,
                        const uint8_t *rgb_yuyv, uint32_t rgb_w, uint32_t rgb_h, uint32_t rgb_bpl,
                        const struct ff_face_det *rgb_det,
                        struct ff_liveness_result *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->reason = FF_SPOOF_INSUFFICIENT_DATA;

    if (!ctx) return;
    out->frames_seen = ctx->count;
    out->blink_seen = ctx->blink_seen;
    out->live_score = ctx->live_ema;

    if (!ir || !ir_det || ir_w == 0 || ir_h == 0 || ir_bpl < ir_w) {
        return;
    }

    int ix0, iy0, ix1, iy1;
    if (!clamp_box(ir_det->x, ir_det->y, ir_det->w, ir_det->h,
                   ir_w, ir_h, &ix0, &iy0, &ix1, &iy1)) {
        return;
    }

    float ir_mean = 0.0f, ir_std = 0.0f, ir_lap = 0.0f, ir_glare = 0.0f, ir_spec_peak = 0.0f;
    uint32_t ir_pix = 0;
    if (!compute_ir_stats(ir, ir_w, ir_h, ir_bpl, ix0, iy0, ix1, iy1,
                          &ir_mean, &ir_std, &ir_lap, &ir_glare, &ir_spec_peak, &ir_pix)) {
        return;
    }

    /* Landmark geometry (centroid normalized to [0..1] for resolution independence). */
    float ir_cx = (ir_det->x + 0.5f * ir_det->w) / (float)ir_w;
    float ir_cy = (ir_det->y + 0.5f * ir_det->h) / (float)ir_h;
    float eye_dist = landmark_eye_dist(ir_det);
    float eye_mid_x = 0.5f * (ir_det->kps[0][0] + ir_det->kps[1][0]);
    float nose_ratio = 0.0f;
    if (eye_dist >= 1.0f && isfinite(ir_det->kps[2][0]) && isfinite(eye_mid_x)) {
        nose_ratio = (ir_det->kps[2][0] - eye_mid_x) / eye_dist;
    }

    /* Eye-region IR intensity for blink fast-confirm (never blocks waiting for a blink). */
    int eye_r = clampi((int)lroundf(eye_dist * 0.12f), 2, 7);
    float re_mean = 0.0f, le_mean = 0.0f;
    int re_ok = sample_eye_patch_ir(ir, ir_w, ir_h, ir_bpl,
                                    ir_det->kps[0][0], ir_det->kps[0][1], eye_r, &re_mean);
    int le_ok = sample_eye_patch_ir(ir, ir_w, ir_h, ir_bpl,
                                    ir_det->kps[1][0], ir_det->kps[1][1], eye_r, &le_mean);
    float eye_mean = ir_mean;
    int eye_valid = 0;
    if (re_ok && le_ok) {
        eye_mean = 0.5f * (re_mean + le_mean);
        eye_valid = 1;
    } else if (re_ok) {
        eye_mean = re_mean;
        eye_valid = 1;
    } else if (le_ok) {
        eye_mean = le_mean;
        eye_valid = 1;
    }

    /* Normalize IR contrast & Laplacian energy when bright ambient light compresses
     * IR auto-exposure (ir_mean in 22..80), without loosening dark screen spoofs (< 22). */
    float ir_exp_scale = 1.0f;
    if (ir_mean >= 22.0f && ir_mean < 80.0f) {
        ir_exp_scale = clampf(ir_mean / 80.0f, 0.40f, 1.0f);
    }
    float eff_ir_std = ir_std / ir_exp_scale;
    float eff_ir_lap = ir_lap / ir_exp_scale;

    /* Cross-spectral RGB Y-plane stats and dual-camera geometry check. */
    int rgb_valid = 0;
    float rgb_mean = 0.0f, rgb_std = 0.0f;
    float cross_spec = 0.0f;
    int screen_absorb = 0;
    int cross_mismatch = 0;

    if (has_rgb && rgb_yuyv && rgb_w > 0 && rgb_h > 0 && rgb_bpl >= rgb_w * 2u) {
        float rx, ry, rw, rh;
        if (rgb_det) {
            rx = rgb_det->x;
            ry = rgb_det->y;
            rw = rgb_det->w;
            rh = rgb_det->h;
        } else {
            float sx = (float)rgb_w / (float)ir_w;
            float sy = (float)rgb_h / (float)ir_h;
            rx = ir_det->x * sx;
            ry = ir_det->y * sy;
            rw = ir_det->w * sx;
            rh = ir_det->h * sy;
        }

        int rx0, ry0, rx1, ry1;
        if (clamp_box(rx, ry, rw, rh, rgb_w, rgb_h, &rx0, &ry0, &rx1, &ry1) &&
            compute_rgb_y_stats(rgb_yuyv, rgb_bpl, rx0, ry0, rx1, ry1, &rgb_mean, &rgb_std)) {
            rgb_valid = 1;

            /* Emissive LCD/OLED screen detection: bright RGB face but dark/flat 850 nm IR. */
            if (rgb_mean > 45.0f && (ir_mean < 18.0f || eff_ir_std < 8.0f)) {
                screen_absorb = 1;
            }

            /* Reflectance & contrast consistency score [0..1]. */
            float ir_presence = smooth01(ir_mean, 12.0f, 45.0f);
            float ir_rgb_contrast = smooth01(eff_ir_std / (rgb_std + 4.0f), 0.15f, 0.55f);
            float rgb_health = smooth01(rgb_std, 6.0f, 24.0f);
            cross_spec = 0.45f * ir_presence + 0.35f * ir_rgb_contrast + 0.20f * rgb_health;

            /* Check dual-camera centroid and eye-distance consistency when rgb_det is supplied. */
            if (rgb_det) {
                float rgb_cx = (rgb_det->x + 0.5f * rgb_det->w) / (float)rgb_w;
                float rgb_cy = (rgb_det->y + 0.5f * rgb_det->h) / (float)rgb_h;
                float dx = rgb_cx - ir_cx;
                float dy = rgb_cy - ir_cy;

                float ir_diag = hypotf((float)ir_w, (float)ir_h);
                float rgb_diag = hypotf((float)rgb_w, (float)rgb_h);
                float rgb_eye_dist = landmark_eye_dist(rgb_det);

                float geom_s = 1.0f;
                if (ctx->has_cal) {
                    float d_norm = (ir_w > 0) ? (eye_dist / (float)ir_w) : 0.0f;
                    float exp_dx = ctx->cal.ax + ctx->cal.bx * d_norm;
                    float exp_dy = ctx->cal.ay + ctx->cal.by * d_norm;
                    float rx = fabsf(dx - exp_dx);
                    float ry = fabsf(dy - exp_dy);
                    float tx = (ctx->cal.tol_x > 0.03f) ? ctx->cal.tol_x : 0.06f;
                    float ty = (ctx->cal.tol_y > 0.03f) ? ctx->cal.tol_y : 0.06f;

                    float sx_s = 1.0f - smooth01(rx, tx * 0.7f, tx * 1.4f);
                    float sy_s = 1.0f - smooth01(ry, ty * 0.7f, ty * 1.4f);
                    geom_s = (sx_s < sy_s) ? sx_s : sy_s;
                    if (rx > tx || ry > ty) {
                        cross_mismatch = 1;
                    }

                    if (eye_dist >= 1.0f && rgb_eye_dist >= 1.0f &&
                        ir_diag > 0.0f && rgb_diag > 0.0f && ctx->cal.scale_ratio > 0.1f) {
                        float sr = (rgb_eye_dist / rgb_diag) / (eye_dist / ir_diag);
                        float rel = fabsf(sr - ctx->cal.scale_ratio) / ctx->cal.scale_ratio;
                        float ts = (ctx->cal.tol_scale > 0.12f) ? ctx->cal.tol_scale : 0.25f;
                        float sc_s = 1.0f - smooth01(rel, ts * 0.7f, ts * 1.4f);
                        geom_s = (sc_s < geom_s) ? sc_s : geom_s;
                        if (rel > ts) {
                            cross_mismatch = 1;
                        }
                    }
                } else {
                    /* Uncalibrated fallback: generous bounds for 16:9 IR vs 4:3 RGB bezel parallax. */
                    float ax_d = fabsf(dx);
                    float ay_d = fabsf(dy);
                    float sx_s = 1.0f - smooth01(ax_d, 0.14f, 0.26f);
                    float sy_s = 1.0f - smooth01(ay_d, 0.14f, 0.26f);
                    geom_s = (sx_s < sy_s) ? sx_s : sy_s;
                    if (ax_d > 0.22f || ay_d > 0.22f) {
                        cross_mismatch = 1;
                    }

                    if (eye_dist >= 1.0f && rgb_eye_dist >= 1.0f &&
                        ir_diag > 0.0f && rgb_diag > 0.0f) {
                        float sr = (rgb_eye_dist / rgb_diag) / (eye_dist / ir_diag);
                        float scale_s = 1.0f;
                        if (sr < 0.55f || sr > 1.85f) {
                            cross_mismatch = 1;
                            scale_s = 0.0f;
                        } else if (sr < 0.65f) {
                            scale_s = smooth01(sr, 0.55f, 0.65f);
                        } else if (sr > 1.65f) {
                            scale_s = 1.0f - smooth01(sr, 1.65f, 1.85f);
                        }
                        geom_s = (scale_s < geom_s) ? scale_s : geom_s;
                    }
                }

                cross_spec *= geom_s;
            }

            if (screen_absorb) {
                cross_spec *= 0.10f;
            }
            cross_spec = clampf(cross_spec, 0.0f, 1.0f);
        }
    }

    /* The colour camera has a usable image but no face in it. Its pixels say nothing about
     * a face the cameras do not agree on, so leave the evidence so far untouched. */
    if (has_rgb && !rgb_det && !screen_absorb) {
        out->ir_mean = ir_mean;
        out->ir_contrast = ir_std;
        out->ir_texture = ir_lap;
        out->ir_glare = ir_glare;
        out->ir_spec_peak = ir_spec_peak;
        out->reason = FF_SPOOF_NO_RGB_FACE;
        return;
    }

    /* Push new sample into the circular rolling window. */
    struct ff_live_sample s;
    s.ts_ms = ts_ms;
    s.ir_mean = ir_mean;
    s.ir_std = ir_std;
    s.ir_lap = ir_lap;
    s.rgb_mean = rgb_mean;
    s.rgb_std = rgb_std;
    s.eye_mean = eye_mean;
    s.centroid_x = ir_cx;
    s.centroid_y = ir_cy;
    s.eye_dist = eye_dist;
    s.nose_ratio = nose_ratio;
    s.has_rgb = rgb_valid;

    ctx->win[ctx->head] = s;
    ctx->head = (ctx->head + 1) % FF_LIVE_WINDOW;
    if (ctx->count < FF_LIVE_WINDOW) ctx->count++;

    /* Update slow upward/steady eye baseline for blink cue detection. */
    if (eye_valid) {
        if (ctx->eye_baseline <= 0.0f) {
            ctx->eye_baseline = eye_mean;
        } else if (eye_mean >= ctx->eye_baseline) {
            ctx->eye_baseline = 0.85f * ctx->eye_baseline + 0.15f * eye_mean;
        } else {
            ctx->eye_baseline = 0.98f * ctx->eye_baseline + 0.02f * eye_mean;
        }
    }

    /* Temporal analysis across rolling window. */
    float cx_min = ir_cx, cx_max = ir_cx;
    float cy_min = ir_cy, cy_max = ir_cy;
    float ed_min = eye_dist, ed_max = eye_dist, ed_sum = 0.0f;
    float nr_min = nose_ratio, nr_max = nose_ratio;
    float ir_m_min = ir_mean, ir_m_max = ir_mean, ir_m_sum = 0.0f;
    float ts_min = (float)ts_ms, ts_max = (float)ts_ms;
    float eye_max_dip = 0.0f;
    int dip_seen = 0;
    int dip_recovered = 0;
    int ed_n = 0;

    /* Walk oldest -> newest so dip-then-recovery order is preserved. */
    int start = (ctx->count == FF_LIVE_WINDOW) ? ctx->head : 0;
    for (int i = 0; i < ctx->count; i++) {
        const struct ff_live_sample *ws = &ctx->win[(start + i) % FF_LIVE_WINDOW];
        if (ws->centroid_x < cx_min) cx_min = ws->centroid_x;
        if (ws->centroid_x > cx_max) cx_max = ws->centroid_x;
        if (ws->centroid_y < cy_min) cy_min = ws->centroid_y;
        if (ws->centroid_y > cy_max) cy_max = ws->centroid_y;

        if (ws->eye_dist >= 1.0f) {
            if (ed_n == 0) {
                ed_min = ed_max = ws->eye_dist;
            } else {
                if (ws->eye_dist < ed_min) ed_min = ws->eye_dist;
                if (ws->eye_dist > ed_max) ed_max = ws->eye_dist;
            }
            ed_sum += ws->eye_dist;
            ed_n++;
        }

        if (ws->nose_ratio < nr_min) nr_min = ws->nose_ratio;
        if (ws->nose_ratio > nr_max) nr_max = ws->nose_ratio;
        if (ws->ir_mean < ir_m_min) ir_m_min = ws->ir_mean;
        if (ws->ir_mean > ir_m_max) ir_m_max = ws->ir_mean;
        ir_m_sum += ws->ir_mean;

        if ((float)ws->ts_ms < ts_min) ts_min = (float)ws->ts_ms;
        if ((float)ws->ts_ms > ts_max) ts_max = (float)ws->ts_ms;

        if (ctx->eye_baseline > 10.0f) {
            float dip = (ctx->eye_baseline - ws->eye_mean) / ctx->eye_baseline;
            if (dip > eye_max_dip) eye_max_dip = dip;
            if (dip > 0.12f) {
                dip_seen = 1;
            } else if (dip_seen && dip < 0.06f) {
                dip_recovered = 1;
            }
        }
    }

    float win_ir_mean = ir_m_sum / (float)ctx->count;
    float mean_tol = 6.0f;
    if (0.08f * win_ir_mean > mean_tol) mean_tol = 0.08f * win_ir_mean;
    int face_stable = fabsf(ir_mean - win_ir_mean) <= mean_tol;

    if (eye_valid && ctx->count >= 2 && ctx->eye_baseline > 10.0f && face_stable) {
        float cur_dip = (ctx->eye_baseline - eye_mean) / ctx->eye_baseline;
        if (cur_dip > 0.14f || (dip_seen && dip_recovered)) {
            ctx->blink_seen = 1;
        }
    }

    float centroid_span = hypotf(cx_max - cx_min, cy_max - cy_min);
    float eye_rel_span = (ed_n > 1 && ed_sum > 0.0f)
                       ? (ed_max - ed_min) / (ed_sum / (float)ed_n)
                       : 0.0f;
    float nose_span = nr_max - nr_min;
    float ir_mean_span = ir_m_max - ir_m_min;
    float dt_span = ts_max - ts_min;

    int frozen_detected = 0;
    float motion_score = 0.55f;
    if (ctx->count >= 2) {
        float c_s = clampf(centroid_span / 0.004f, 0.0f, 1.0f);
        float e_s = clampf(eye_rel_span / 0.015f, 0.0f, 1.0f);
        float n_s = clampf(nose_span / 0.015f, 0.0f, 1.0f);
        float noise_s = clampf(ir_mean_span / 1.2f, 0.0f, 1.0f);

        motion_score = 0.40f * c_s + 0.25f * e_s + 0.20f * n_s + 0.15f * noise_s;
        if (ctx->count >= 6 || (ctx->count >= 5 && dt_span >= 150.0f)) {
            if (centroid_span < 0.0005f &&
                eye_rel_span < 0.002f &&
                nose_span < 0.002f &&
                ir_mean_span < 0.15f) {
                frozen_detected = 1;
                motion_score = 0.0f;
            }
        }
    }

    /* IR contrast & 3D texture scores (exposure-normalized for bright-room AE compression). */
    float contrast_s = smooth01(eff_ir_std, 6.0f, 26.0f);
    float texture_s = smooth01(eff_ir_lap, 2.5f, 8.5f);
    int low_contrast = (eff_ir_std < 9.0f);
    /* When calibrated stereo parallax confirms 3D geometry, allow moderate window/LED IR
     * glare to be overcome by parallax + texture instead of hard-failing flat_texture. */
    int cal_stereo_ok = (rgb_valid && rgb_det != NULL && ctx->has_cal &&
                         !cross_mismatch && cross_spec >= 0.65f);
    float glare_hard_thresh = cal_stereo_ok ? 0.50f : 0.25f;
    float spec_hard_thresh  = cal_stereo_ok ? 0.45f : 0.20f;
    int flat_texture = (eff_ir_lap < 3.5f || ir_glare > glare_hard_thresh ||
                        ir_spec_peak > spec_hard_thresh);

    if (ir_glare > 0.18f) {
        float glare_pen = 1.0f - smooth01(ir_glare, 0.18f, 0.45f) * (cal_stereo_ok ? 0.35f : 0.65f);
        texture_s *= glare_pen;
    }
    if (ir_spec_peak > 0.06f) {
        /* Gentle progressive penalty for broad glossy IR highlights typical of
         * silicone/resin masks without penalizing small eyeglass glints (<4%). */
        float spec_pen = 1.0f - smooth01(ir_spec_peak, 0.06f, 0.25f) * (cal_stereo_ok ? 0.25f : 0.45f);
        texture_s *= spec_pen;
    }

    /* Combine cues into [0..1] live score and smooth with EMA. */
    float raw_score;
    if (rgb_valid) {
        raw_score = 0.28f * contrast_s
                  + 0.24f * texture_s
                  + 0.33f * cross_spec
                  + 0.15f * motion_score;
        if (screen_absorb) raw_score *= 0.20f;
        if (cross_mismatch) raw_score *= 0.35f;
    } else {
        raw_score = 0.42f * contrast_s
                  + 0.38f * texture_s
                  + 0.20f * motion_score;
    }

    if (ctx->blink_seen) raw_score += 0.08f;
    if (frozen_detected) raw_score *= 0.35f;
    if (ir_glare > glare_hard_thresh) {
        raw_score *= 0.55f;
    } else if (ir_glare > 0.25f) {
        raw_score *= 0.85f;
    }
    raw_score = clampf(raw_score, 0.0f, 1.0f);

    if (ctx->count == 1) {
        ctx->live_ema = raw_score;
    } else {
        ctx->live_ema = 0.55f * ctx->live_ema + 0.45f * raw_score;
        /* Prevent hard spoof frames from passing on stale EMA history. */
        if (screen_absorb && ctx->live_ema > 0.25f) {
            ctx->live_ema = 0.25f;
        } else if (cross_mismatch && ctx->live_ema > 0.35f) {
            ctx->live_ema = 0.35f;
        }
    }
    ctx->live_ema = clampf(ctx->live_ema, 0.0f, 1.0f);

    int hard_fail = screen_absorb || cross_mismatch || low_contrast ||
                    flat_texture || frozen_detected;

    int ready = 0;
    if (!hard_fail) {
        if (rgb_valid) {
            if ((ctx->count >= 3 && ctx->live_ema >= FF_LIVE_PASS) ||
                (ctx->blink_seen && ctx->count >= 2 && ctx->live_ema >= 0.60f)) {
                ready = 1;
            }
        } else {
            if ((ctx->count >= 5 && ctx->live_ema >= 0.68f) ||
                (ctx->blink_seen && ctx->count >= 3 && ctx->live_ema >= 0.58f)) {
                ready = 1;
            }
        }
    }

    enum ff_spoof_reason reason = FF_SPOOF_NONE;
    if (screen_absorb) {
        reason = FF_SPOOF_SCREEN_ABSORB_IR;
    } else if (cross_mismatch) {
        reason = FF_SPOOF_CROSS_SPEC_MISMATCH;
    } else if (low_contrast) {
        reason = FF_SPOOF_LOW_IR_CONTRAST;
    } else if (flat_texture) {
        reason = FF_SPOOF_FLAT_TEXTURE;
    } else if (frozen_detected) {
        reason = FF_SPOOF_STATIC_FROZEN;
    } else if (!ready) {
        int min_frames = rgb_valid ? (ctx->blink_seen ? 2 : 3)
                                   : (ctx->blink_seen ? 3 : 5);
        if (ctx->count < min_frames) {
            reason = FF_SPOOF_INSUFFICIENT_DATA;
        }
    }

    out->live_score = ctx->live_ema;
    out->ir_mean = ir_mean;
    out->ir_contrast = ir_std;
    out->ir_texture = ir_lap;
    out->ir_glare = ir_glare;
    out->ir_spec_peak = ir_spec_peak;
    out->cross_spec = rgb_valid ? cross_spec : 0.0f;
    out->contrast_score = contrast_s;
    out->texture_score = texture_s;
    out->motion_score = motion_score;
    out->eye_delta = clampf(eye_max_dip, 0.0f, 1.0f);
    out->blink_seen = ctx->blink_seen;
    out->ready_early_exit = ready;
    out->frames_seen = ctx->count;
    out->reason = reason;
}
