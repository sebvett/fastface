#include "../src/face_pipe.h"
#include "../src/gesture.h"
#include "../src/liveness.h"
#include "../src/tpm_seal.h"
#include "synth_frames.h"

#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define TEST_CAL_PATH "/tmp/ff_test_cal.bin"
#define TEST_TPL_PATH "/tmp/ff_test_tpl.fftpl"

#define IMPOSTOR_THRESHOLD 0.42f
#define IMPOSTOR_MAX_SAMPLES 15u
#define IMPOSTOR_RAW_W 64u
#define IMPOSTOR_RAW_H 64u
#define IMPOSTOR_RAW_BYTES (IMPOSTOR_RAW_W * IMPOSTOR_RAW_H)

static int g_pass = 0;
static int g_fail = 0;
static int g_skip = 0;

static void record_result(const char *status, const char *name, const char *detail) {
    if (strcmp(status, "PASS") == 0) {
        g_pass++;
    } else if (strcmp(status, "FAIL") == 0) {
        g_fail++;
    } else {
        g_skip++;
    }
    if (detail && detail[0]) {
        printf("[%s] %-42s %s\n", status, name, detail);
    } else {
        printf("[%s] %s\n", status, name);
    }
}

static void test_liveness_and_calibration(uint8_t *ir_buf, uint8_t *rgb_buf) {
    printf("\n=== Group 1: Synthetic Liveness & Calibration Regression ===\n");
    char detail[160];

    /* 1. NULL input handling */
    {
        struct ff_liveness_result r1, r2;
        struct ff_liveness_ctx ctx;
        ff_liveness_reset(&ctx);
        ff_liveness_update(NULL, 0.0, NULL, 0, 0, 0, NULL, 0, NULL, 0, 0, 0, NULL, &r1);
        ff_liveness_update(&ctx, 0.0, NULL, 0, 0, 0, NULL, 0, NULL, 0, 0, 0, NULL, &r2);
        int ok = (r1.reason == FF_SPOOF_INSUFFICIENT_DATA && r1.ready_early_exit == 0 &&
                  r2.reason == FF_SPOOF_INSUFFICIENT_DATA && r2.ready_early_exit == 0);
        snprintf(detail, sizeof(detail), "r1=%s r2=%s",
                 ff_spoof_reason_str(r1.reason), ff_spoof_reason_str(r2.reason));
        record_result(ok ? "PASS" : "FAIL", "liveness_null_inputs", detail);
    }

    /* 2. Lit genuine early-exit (paired RGB+IR, ready within 3-4 frames) */
    {
        struct ff_liveness_ctx ctx;
        struct ff_liveness_result res;
        memset(&res, 0, sizeof(res));
        ff_liveness_reset(&ctx);
        int ready_at = -1;
        for (int i = 0; i < 4; i++) {
            struct ff_face_det ir_det = make_ir_det((float)i * 2.5f, (float)i * 1.0f,
                                                    (float)i * 1.2f, (float)i * 1.0f);
            struct ff_face_det rgb_det = make_rgb_det_for_offset(&ir_det, 0.0f, 0.0f, 1.0f);
            fill_realistic_ir(ir_buf, &ir_det, (float)i * 0.8f, (float)i * 0.4f, 0);
            fill_realistic_yuyv(rgb_buf, &rgb_det, (float)i * 0.4f);
            ff_liveness_update(&ctx, (double)i * 33.3, ir_buf, IR_W, IR_H, IR_W, &ir_det,
                               1, rgb_buf, RGB_W, RGB_H, RGB_W * 2u, &rgb_det, &res);
            if (res.ready_early_exit && ready_at < 0) {
                ready_at = i + 1;
            }
        }
        int ok = (ready_at >= 1 && ready_at <= 4 && res.reason == FF_SPOOF_NONE);
        snprintf(detail, sizeof(detail), "ready_frame=%d score=%.3f reason=%s",
                 ready_at, res.live_score, ff_spoof_reason_str(res.reason));
        record_result(ok ? "PASS" : "FAIL", "liveness_lit_genuine_early_exit", detail);
    }

    /* 3. Dark IR-only genuine early-exit (has_rgb == 0, ready within 5 frames) */
    {
        struct ff_liveness_ctx ctx;
        struct ff_liveness_result res;
        memset(&res, 0, sizeof(res));
        ff_liveness_reset(&ctx);
        int ready_at = -1;
        for (int i = 0; i < 5; i++) {
            struct ff_face_det ir_det = make_ir_det((float)i * 2.0f, (float)i * 0.8f,
                                                    (float)i * 1.0f, (float)i * 0.8f);
            fill_realistic_ir(ir_buf, &ir_det, (float)i * 0.6f, (float)i * 0.35f, 0);
            ff_liveness_update(&ctx, (double)i * 33.3, ir_buf, IR_W, IR_H, IR_W, &ir_det,
                               0, NULL, 0, 0, 0, NULL, &res);
            if (res.ready_early_exit && ready_at < 0) {
                ready_at = i + 1;
            }
        }
        int ok = (ready_at >= 1 && ready_at <= 5 && res.reason == FF_SPOOF_NONE);
        snprintf(detail, sizeof(detail), "ready_frame=%d score=%.3f reason=%s",
                 ready_at, res.live_score, ff_spoof_reason_str(res.reason));
        record_result(ok ? "PASS" : "FAIL", "liveness_dark_ir_genuine_early_exit", detail);
    }

    /* 4. Blink fast-confirm bonus (eye patch dip + recovery without blocking) */
    {
        struct ff_liveness_ctx ctx;
        struct ff_liveness_result res;
        memset(&res, 0, sizeof(res));
        ff_liveness_reset(&ctx);
        int ready_at = -1;
        for (int i = 0; i < 4; i++) {
            struct ff_face_det ir_det = make_ir_det((float)i * 2.0f, (float)i * 0.5f,
                                                    (float)i * 0.9f, (float)i * 0.7f);
            int eyes_closed = (i == 2);
            fill_realistic_ir(ir_buf, &ir_det, (float)i * 0.5f, (float)i * 0.3f, eyes_closed);
            ff_liveness_update(&ctx, (double)i * 33.3, ir_buf, IR_W, IR_H, IR_W, &ir_det,
                               0, NULL, 0, 0, 0, NULL, &res);
            if (res.ready_early_exit && ready_at < 0) {
                ready_at = i + 1;
            }
        }
        int ok = (res.blink_seen == 1 && res.ready_early_exit == 1 &&
                  ready_at >= 1 && ready_at <= 4);
        snprintf(detail, sizeof(detail), "blink=%d eye_delta=%.3f ready_frame=%d score=%.3f",
                 res.blink_seen, res.eye_delta, ready_at, res.live_score);
        record_result(ok ? "PASS" : "FAIL", "liveness_blink_fast_confirm", detail);
    }

    /* 5. Backlit OLED/LCD screen spoof */
    {
        struct ff_liveness_ctx ctx;
        struct ff_liveness_result res;
        memset(&res, 0, sizeof(res));
        ff_liveness_reset(&ctx);
        for (int i = 0; i < 4; i++) {
            struct ff_face_det ir_det = make_ir_det((float)i * 2.0f, (float)i * 0.8f,
                                                    (float)i * 0.8f, (float)i * 0.5f);
            struct ff_face_det rgb_det = make_rgb_det_for_offset(&ir_det, 0.0f, 0.0f, 1.0f);
            fill_screen_dark_ir(ir_buf, &ir_det, (float)i * 0.5f);
            fill_realistic_yuyv(rgb_buf, &rgb_det, (float)i * 0.5f);
            ff_liveness_update(&ctx, (double)i * 33.3, ir_buf, IR_W, IR_H, IR_W, &ir_det,
                               1, rgb_buf, RGB_W, RGB_H, RGB_W * 2u, &rgb_det, &res);
        }
        int ok = (res.reason == FF_SPOOF_SCREEN_ABSORB_IR && res.ready_early_exit == 0);
        snprintf(detail, sizeof(detail), "ready=%d score=%.3f reason=%s",
                 res.ready_early_exit, res.live_score, ff_spoof_reason_str(res.reason));
        record_result(ok ? "PASS" : "FAIL", "liveness_screen_absorb_spoof", detail);
    }

    /* 6. Flat texture / glossy glare spoof */
    {
        struct ff_liveness_ctx ctx;
        struct ff_liveness_result res;
        memset(&res, 0, sizeof(res));
        ff_liveness_reset(&ctx);
        for (int i = 0; i < 5; i++) {
            struct ff_face_det ir_det = make_ir_det((float)i * 2.0f, (float)i * 0.8f,
                                                    (float)i * 1.0f, (float)i * 0.8f);
            fill_flat_gradient_ir(ir_buf, &ir_det, (float)i * 0.8f);
            ff_liveness_update(&ctx, (double)i * 33.3, ir_buf, IR_W, IR_H, IR_W, &ir_det,
                               0, NULL, 0, 0, 0, NULL, &res);
        }
        int ok = (res.reason == FF_SPOOF_FLAT_TEXTURE && res.ready_early_exit == 0);
        snprintf(detail, sizeof(detail), "ir_std=%.2f ir_lap=%.2f ready=%d reason=%s",
                 res.ir_contrast, res.ir_texture, res.ready_early_exit,
                 ff_spoof_reason_str(res.reason));
        record_result(ok ? "PASS" : "FAIL", "liveness_flat_texture_spoof", detail);
    }

    /* 7. Frozen static replay spoof (identical frames >= 6) */
    {
        struct ff_liveness_ctx ctx;
        struct ff_liveness_result res;
        memset(&res, 0, sizeof(res));
        ff_liveness_reset(&ctx);
        struct ff_face_det ir_det = make_ir_det(0.0f, 0.0f, 0.0f, 0.0f);
        fill_realistic_ir(ir_buf, &ir_det, 0.0f, 0.0f, 0);
        for (int i = 0; i < 6; i++) {
            ff_liveness_update(&ctx, (double)i * 40.0, ir_buf, IR_W, IR_H, IR_W, &ir_det,
                               0, NULL, 0, 0, 0, NULL, &res);
        }
        int ok = (res.reason == FF_SPOOF_STATIC_FROZEN && res.ready_early_exit == 0);
        snprintf(detail, sizeof(detail), "frames=%d motion=%.3f ready=%d reason=%s",
                 res.frames_seen, res.motion_score, res.ready_early_exit,
                 ff_spoof_reason_str(res.reason));
        record_result(ok ? "PASS" : "FAIL", "liveness_static_frozen_spoof", detail);
    }

    /* 8. Calibrated stereo parallax roundtrip */
    {
        (void)unlink(TEST_CAL_PATH);
        struct ff_parallax_cal cal;
        memset(&cal, 0, sizeof(cal));
        cal.magic = FF_CAL_MAGIC;
        cal.version = FF_CAL_VERSION;
        cal.ax = 0.04f;
        cal.bx = 0.24f;
        cal.ay = -0.02f;
        cal.by = 0.05f;
        cal.scale_ratio = 1.0f;
        cal.tol_x = 0.05f;
        cal.tol_y = 0.05f;
        cal.tol_scale = 0.20f;
        cal.samples = 20u;

        int save_rc = ff_parallax_save(TEST_CAL_PATH, &cal);
        struct stat sb;
        int stat_ok = (save_rc == 0 && stat(TEST_CAL_PATH, &sb) == 0);
        unsigned mode = stat_ok ? (unsigned)(sb.st_mode & 0777u) : 0u;

        struct ff_parallax_cal loaded;
        memset(&loaded, 0, sizeof(loaded));
        int load_rc = ff_parallax_load(TEST_CAL_PATH, &loaded);
        int fields_ok = (load_rc == 0 &&
                         loaded.magic == cal.magic &&
                         loaded.version == cal.version &&
                         loaded.samples == cal.samples &&
                         fabsf(loaded.ax - cal.ax) < 1e-6f &&
                         fabsf(loaded.bx - cal.bx) < 1e-6f &&
                         fabsf(loaded.ay - cal.ay) < 1e-6f &&
                         fabsf(loaded.by - cal.by) < 1e-6f &&
                         fabsf(loaded.scale_ratio - cal.scale_ratio) < 1e-6f);

        struct ff_liveness_ctx ctx;
        struct ff_liveness_result mis_res, match_res;
        memset(&mis_res, 0, sizeof(mis_res));
        memset(&match_res, 0, sizeof(match_res));
        ff_liveness_reset(&ctx);
        ff_liveness_set_calibration(&ctx, &loaded);

        /* Mismatching RGB centroid triggers FF_SPOOF_CROSS_SPEC_MISMATCH. */
        for (int i = 0; i < 4; i++) {
            struct ff_face_det ir_det = make_ir_det((float)i * 2.0f, (float)i * 0.5f,
                                                    (float)i * 1.0f, (float)i * 0.8f);
            float ed = hypotf(ir_det.kps[1][0] - ir_det.kps[0][0],
                              ir_det.kps[1][1] - ir_det.kps[0][1]);
            float d_norm = ed / (float)IR_W;
            float exp_dx = loaded.ax + loaded.bx * d_norm;
            float exp_dy = loaded.ay + loaded.by * d_norm;
            struct ff_face_det rgb_det = make_rgb_det_for_offset(&ir_det,
                                                                 exp_dx + 0.14f,
                                                                 exp_dy, 1.0f);
            fill_realistic_ir(ir_buf, &ir_det, (float)i * 0.6f, (float)i * 0.35f, 0);
            fill_realistic_yuyv(rgb_buf, &rgb_det, (float)i * 0.35f);
            ff_liveness_update(&ctx, (double)i * 33.3, ir_buf, IR_W, IR_H, IR_W, &ir_det,
                               1, rgb_buf, RGB_W, RGB_H, RGB_W * 2u, &rgb_det, &mis_res);
        }

        /* Matching calibrated centroid passes cleanly (reset preserves calibration). */
        ff_liveness_reset(&ctx);
        for (int i = 0; i < 4; i++) {
            struct ff_face_det ir_det = make_ir_det((float)i * 2.0f, (float)i * 0.5f,
                                                    (float)i * 1.0f, (float)i * 0.8f);
            float ed = hypotf(ir_det.kps[1][0] - ir_det.kps[0][0],
                              ir_det.kps[1][1] - ir_det.kps[0][1]);
            float d_norm = ed / (float)IR_W;
            float exp_dx = loaded.ax + loaded.bx * d_norm;
            float exp_dy = loaded.ay + loaded.by * d_norm;
            struct ff_face_det rgb_det = make_rgb_det_for_offset(&ir_det, exp_dx, exp_dy, 1.0f);
            fill_realistic_ir(ir_buf, &ir_det, (float)i * 0.6f, (float)i * 0.35f, 0);
            fill_realistic_yuyv(rgb_buf, &rgb_det, (float)i * 0.35f);
            ff_liveness_update(&ctx, (double)i * 33.3, ir_buf, IR_W, IR_H, IR_W, &ir_det,
                               1, rgb_buf, RGB_W, RGB_H, RGB_W * 2u, &rgb_det, &match_res);
        }

        (void)unlink(TEST_CAL_PATH);

        int ok = (stat_ok && mode == 0600u && fields_ok &&
                  mis_res.reason == FF_SPOOF_CROSS_SPEC_MISMATCH &&
                  mis_res.ready_early_exit == 0 &&
                  match_res.reason == FF_SPOOF_NONE &&
                  match_res.ready_early_exit == 1);
        snprintf(detail, sizeof(detail), "mode=%04o mis=%s match=%s(ready=%d)",
                 mode, ff_spoof_reason_str(mis_res.reason),
                 ff_spoof_reason_str(match_res.reason), match_res.ready_early_exit);
        record_result(ok ? "PASS" : "FAIL", "parallax_cal_roundtrip_and_check", detail);
    }

    /* 9. Bright-room compressed IR genuine face (AE compresses ir_mean ~40, ir_lap ~3.0) */
    {
        struct ff_liveness_ctx ctx;
        struct ff_liveness_result res;
        memset(&ctx, 0, sizeof(ctx));
        memset(&res, 0, sizeof(res));
        ff_liveness_reset(&ctx);
        int ready_at = -1;
        for (int i = 0; i < 6; i++) {
            struct ff_face_det ir_det = make_ir_det((float)i * 2.5f, (float)i * 1.0f,
                                                    (float)i * 1.2f, (float)i * 1.0f);
            struct ff_face_det rgb_det = make_rgb_det_for_offset(&ir_det, 0.0f, 0.0f, 1.0f);
            /* Synthesize bright-room AE-compressed IR face matching real telemetry
             * (ir_mean ~42, ir_std ~9.8, ir_lap ~2.95). */
            memset(ir_buf, 12, (size_t)IR_W * IR_H);
            int bx0 = (int)floorf(ir_det.x), by0 = (int)floorf(ir_det.y);
            int bx1 = (int)ceilf(ir_det.x + ir_det.w), by1 = (int)ceilf(ir_det.y + ir_det.h);
            for (int y = by0; y < by1 && y < (int)IR_H; y++) {
                float v = ((float)y - ir_det.y) / ir_det.h;
                for (int x = bx0; x < bx1 && x < (int)IR_W; x++) {
                    float u = ((float)x - ir_det.x) / ir_det.w;
                    float r = hypotf(u - 0.5f, v - 0.48f);
                    float val = 38.0f + 34.0f * (1.0f - 2.2f * r) + (float)i * 0.4f
                              + 1.9f * sinf((float)x * 1.35f + (float)i * 0.4f) * cosf((float)y * 1.25f);
                    if (val < 12.0f) val = 12.0f;
                    if (val > 80.0f) val = 80.0f;
                    if (x >= 0 && y >= 0) ir_buf[(size_t)y * IR_W + (size_t)x] = clamp_u8_f(val);
                }
            }
            fill_realistic_yuyv(rgb_buf, &rgb_det, (float)i * 0.4f);
            ff_liveness_update(&ctx, (double)i * 33.3, ir_buf, IR_W, IR_H, IR_W, &ir_det,
                               1, rgb_buf, RGB_W, RGB_H, RGB_W * 2u, &rgb_det, &res);
            if (res.ready_early_exit && ready_at < 0) {
                ready_at = i + 1;
            }
        }
        int ok = (ready_at >= 1 && ready_at <= 6 && res.reason == FF_SPOOF_NONE);
        snprintf(detail, sizeof(detail), "ir_mean=%.1f ir_std=%.1f ir_lap=%.2f ready_frame=%d score=%.3f reason=%s",
                 res.ir_mean, res.ir_contrast, res.ir_texture, ready_at, res.live_score,
                 ff_spoof_reason_str(res.reason));
        record_result(ok ? "PASS" : "FAIL", "liveness_bright_room_compressed_ir", detail);
    }

    /* 10. Window IR glare overcome by calibrated stereo parallax (vs rejected without calibration) */
    {
        struct ff_parallax_cal cal;
        memset(&cal, 0, sizeof(cal));
        cal.magic = FF_CAL_MAGIC;
        cal.version = FF_CAL_VERSION;
        cal.ax = 0.0f;
        cal.bx = 0.0f;
        cal.ay = 0.0f;
        cal.by = 0.0f;
        cal.scale_ratio = 1.0f;
        cal.tol_x = 0.05f;
        cal.tol_y = 0.05f;
        cal.tol_scale = 0.20f;
        cal.samples = 20u;

        struct ff_liveness_ctx cal_ctx, dark_ctx;
        struct ff_liveness_result cal_res, dark_res;
        memset(&cal_ctx, 0, sizeof(cal_ctx));
        memset(&dark_ctx, 0, sizeof(dark_ctx));
        memset(&cal_res, 0, sizeof(cal_res));
        memset(&dark_res, 0, sizeof(dark_res));
        ff_liveness_reset(&cal_ctx);
        ff_liveness_set_calibration(&cal_ctx, &cal);
        ff_liveness_reset(&dark_ctx);

        int cal_ready = -1;
        for (int i = 0; i < 6; i++) {
            struct ff_face_det ir_det = make_ir_det((float)i * 2.5f, (float)i * 1.0f,
                                                    (float)i * 1.2f, (float)i * 1.0f);
            struct ff_face_det rgb_det = make_rgb_det_for_offset(&ir_det, 0.0f, 0.0f, 1.0f);
            fill_realistic_ir(ir_buf, &ir_det, (float)i * 0.8f, (float)i * 0.4f, 0);
            /* Blow out ~32% of one cheek (window sunlight IR glare). */
            int gx0 = (int)ir_det.x;
            int gx1 = (int)(ir_det.x + ir_det.w * 0.34f);
            int gy0 = (int)ir_det.y;
            int gy1 = (int)(ir_det.y + ir_det.h);
            for (int y = gy0; y < gy1 && y < (int)IR_H; y++) {
                for (int x = gx0; x < gx1 && x < (int)IR_W; x++) {
                    if (x >= 0 && y >= 0) ir_buf[(size_t)y * IR_W + (size_t)x] = 255u;
                }
            }
            fill_realistic_yuyv(rgb_buf, &rgb_det, (float)i * 0.4f);
            ff_liveness_update(&cal_ctx, (double)i * 33.3, ir_buf, IR_W, IR_H, IR_W, &ir_det,
                               1, rgb_buf, RGB_W, RGB_H, RGB_W * 2u, &rgb_det, &cal_res);
            if (cal_res.ready_early_exit && cal_ready < 0) cal_ready = i + 1;
            ff_liveness_update(&dark_ctx, (double)i * 33.3, ir_buf, IR_W, IR_H, IR_W, &ir_det,
                               0, NULL, 0, 0, 0, NULL, &dark_res);
        }
        int ok = (cal_ready >= 1 && cal_ready <= 6 && cal_res.reason == FF_SPOOF_NONE &&
                  dark_res.ready_early_exit == 0 && dark_res.reason == FF_SPOOF_FLAT_TEXTURE);
        snprintf(detail, sizeof(detail), "glare=%.2f cal_ready=%d(%.3f) dark=%s(ready=%d)",
                 cal_res.ir_glare, cal_ready, cal_res.live_score,
                 ff_spoof_reason_str(dark_res.reason), dark_res.ready_early_exit);
        record_result(ok ? "PASS" : "FAIL", "liveness_window_glare_cal_vs_dark", detail);
    }
}

static void fill_synth_emb(float out[FF_EMB_DIM], int seed) {
    double sum_sq = 0.0;
    for (int i = 0; i < FF_EMB_DIM; i++) {
        float v = sinf((float)(i + 1) * (0.07f + 0.03f * (float)seed))
                + 0.5f * cosf((float)(i + 3) * (0.11f + 0.02f * (float)seed));
        out[i] = v;
        sum_sq += (double)v * (double)v;
    }
    float inv = (float)(1.0 / sqrt(sum_sq));
    for (int i = 0; i < FF_EMB_DIM; i++) {
        out[i] *= inv;
    }
}

static void test_template_store_roundtrip(void) {
    printf("\n=== Group 2: Template Store Roundtrip & Permissions ===\n");
    (void)unlink(TEST_TPL_PATH);

    struct ff_template_store src, dst;
    memset(&src, 0, sizeof(src));
    memset(&dst, 0, sizeof(dst));

    int add_ok = 1;
    for (int i = 0; i < 4; i++) {
        float emb_ir[FF_EMB_DIM];
        float emb_rgb[FF_EMB_DIM];
        fill_synth_emb(emb_ir, 10 + i);
        fill_synth_emb(emb_rgb, 40 + i);
        if (ff_templates_add(&src, 1, emb_ir, FF_EMB_DIM) != 0 ||
            ff_templates_add(&src, 0, emb_rgb, FF_EMB_DIM) != 0) {
            add_ok = 0;
        }
    }

    int save_rc = ff_templates_save(TEST_TPL_PATH, &src);
    struct stat sb;
    int stat_ok = (save_rc == 0 && stat(TEST_TPL_PATH, &sb) == 0);
    unsigned mode = stat_ok ? (unsigned)(sb.st_mode & 0777u) : 0u;

    int load_rc = ff_templates_load(TEST_TPL_PATH, &dst);
    float min_sim = 1.0f;
    int meta_ok = (load_rc == 0 && dst.emb_dim == FF_EMB_DIM &&
                   dst.n_ir == 4u && dst.n_rgb == 4u);
    if (meta_ok) {
        for (int i = 0; i < 4; i++) {
            float sir = ff_cosine_sim(src.ir[i], dst.ir[i], FF_EMB_DIM);
            float srgb = ff_cosine_sim(src.rgb[i], dst.rgb[i], FF_EMB_DIM);
            if (sir < min_sim) min_sim = sir;
            if (srgb < min_sim) min_sim = srgb;
        }
    } else {
        min_sim = -1.0f;
    }

    (void)unlink(TEST_TPL_PATH);

    char detail[160];
    int ok = (add_ok && stat_ok && mode == 0600u && meta_ok && min_sim >= 0.9999f);
    snprintf(detail, sizeof(detail), "mode=%04o n_ir=%u n_rgb=%u min_cos=%.6f",
             mode, dst.n_ir, dst.n_rgb, min_sim);
    record_result(ok ? "PASS" : "FAIL", "template_store_roundtrip_0600", detail);
}

static int cmp_str_ptr(const void *a, const void *b) {
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

static void free_str_list(char **list, size_t n) {
    for (size_t i = 0; i < n; i++) {
        free(list[i]);
    }
    free(list);
}

static int ends_with(const char *s, const char *suffix) {
    size_t sl = strlen(s);
    size_t xl = strlen(suffix);
    if (sl < xl) return 0;
    return strcmp(s + sl - xl, suffix) == 0;
}

static int resolve_path_pair(const char *primary, const char *fallback,
                             char *out, size_t out_cap) {
    if (primary && access(primary, R_OK) == 0) {
        int n = snprintf(out, out_cap, "%s", primary);
        return (n > 0 && (size_t)n < out_cap) ? 0 : -1;
    }
    if (fallback && access(fallback, R_OK) == 0) {
        int n = snprintf(out, out_cap, "%s", fallback);
        return (n > 0 && (size_t)n < out_cap) ? 0 : -1;
    }
    return -1;
}

static void upscale_64_to_112_bgr(const uint8_t src[IMPOSTOR_RAW_BYTES],
                                  uint8_t dst[112 * 112 * 3]) {
    const float scale = (float)(IMPOSTOR_RAW_W - 1u) / 111.0f;
    for (int y = 0; y < 112; y++) {
        float sy = (float)y * scale;
        int y0 = (int)sy;
        int y1 = (y0 + 1 < (int)IMPOSTOR_RAW_H) ? (y0 + 1) : ((int)IMPOSTOR_RAW_H - 1);
        float fy = sy - (float)y0;
        const uint8_t *r0 = src + (size_t)y0 * IMPOSTOR_RAW_W;
        const uint8_t *r1 = src + (size_t)y1 * IMPOSTOR_RAW_W;
        uint8_t *out = dst + (size_t)y * 112 * 3;
        for (int x = 0; x < 112; x++) {
            float sx = (float)x * scale;
            int x0 = (int)sx;
            int x1 = (x0 + 1 < (int)IMPOSTOR_RAW_W) ? (x0 + 1) : ((int)IMPOSTOR_RAW_W - 1);
            float fx = sx - (float)x0;
            float top = (float)r0[x0] * (1.0f - fx) + (float)r0[x1] * fx;
            float bot = (float)r1[x0] * (1.0f - fx) + (float)r1[x1] * fx;
            uint8_t u = clamp_u8_f(top * (1.0f - fy) + bot * fy);
            out[3 * x + 0] = u;
            out[3 * x + 1] = u;
            out[3 * x + 2] = u;
        }
    }
}

static char **list_entries_matching(const char *dir_path,
                                    const char *prefix,
                                    const char *suffix,
                                    int want_dir,
                                    size_t *out_count) {
    *out_count = 0;
    DIR *dp = opendir(dir_path);
    if (!dp) return NULL;

    char **items = NULL;
    size_t n = 0;
    size_t cap = 0;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        const char *name = de->d_name;
        if (name[0] == '.') continue;
        if (prefix && strncmp(name, prefix, strlen(prefix)) != 0) continue;
        if (suffix && !ends_with(name, suffix)) continue;

        char full[512];
        int pn = snprintf(full, sizeof(full), "%s/%s", dir_path, name);
        if (pn < 0 || (size_t)pn >= sizeof(full)) continue;
        struct stat sb;
        if (stat(full, &sb) != 0) continue;
        if (want_dir && !S_ISDIR(sb.st_mode)) continue;
        if (!want_dir && (!S_ISREG(sb.st_mode) || sb.st_size != (off_t)IMPOSTOR_RAW_BYTES)) continue;

        if (n == cap) {
            size_t new_cap = (cap == 0) ? 16 : cap * 2;
            char **tmp = (char **)realloc(items, new_cap * sizeof(*items));
            if (!tmp) break;
            items = tmp;
            cap = new_cap;
        }
        items[n] = strdup(name);
        if (!items[n]) break;
        n++;
    }
    closedir(dp);

    if (n > 1) {
        qsort(items, n, sizeof(*items), cmp_str_ptr);
    }
    *out_count = n;
    return items;
}

static void test_impostor_clip_replay(void) {
    printf("\n=== Group 3: Real-Data Impostor Clip Replay ===\n");

    const char *home = getenv("HOME");
    const char *user = getenv("USER");
    char tpl_primary[512];
    char tpl_fallback[512];
    tpl_primary[0] = '\0';
    tpl_fallback[0] = '\0';

    if (home && home[0]) {
        (void)snprintf(tpl_primary, sizeof(tpl_primary),
                       "%s/.local/share/fastface/user.fftpl", home);
    }
    if (user && user[0]) {
        (void)snprintf(tpl_fallback, sizeof(tpl_fallback),
                       "/var/lib/fastface/templates/%s.fftpl", user);
    }

    char tpl_path[512];
    if (resolve_path_pair(tpl_primary[0] ? tpl_primary : NULL,
                          tpl_fallback[0] ? tpl_fallback : NULL,
                          tpl_path, sizeof(tpl_path)) != 0) {
        record_result("SKIP", "impostor_clip_replay", "no enrolled template found");
        return;
    }

    struct ff_template_store st;
    memset(&st, 0, sizeof(st));
    if (ff_templates_load(tpl_path, &st) != 0 || st.n_ir == 0) {
        record_result("SKIP", "impostor_clip_replay", "template unreadable or has 0 IR slots");
        return;
    }

    size_t n_clips = 0;
    char **clips = list_entries_matching("data/impostor", "clip_", NULL, 1, &n_clips);
    if (!clips || n_clips == 0) {
        free_str_list(clips, n_clips);
        record_result("SKIP", "impostor_clip_replay", "no data/impostor/clip_* found");
        return;
    }

    char det_model[512];
    char rec_model[512];
    if (resolve_path_pair("models/face_detection_yunet_2023mar.onnx",
                          FF_DEFAULT_DET_MODEL, det_model, sizeof(det_model)) != 0 ||
        resolve_path_pair("models/w600k_mbf.onnx",
                          FF_DEFAULT_REC_MODEL, rec_model, sizeof(rec_model)) != 0) {
        free_str_list(clips, n_clips);
        record_result("SKIP", "impostor_clip_replay", "ONNX models not found");
        return;
    }

    struct ff_face_pipe *pipe = ff_face_pipe_open(det_model, rec_model, 4, 0);
    if (!pipe) {
        free_str_list(clips, n_clips);
        record_result("SKIP", "impostor_clip_replay", "ff_face_pipe_open unavailable");
        return;
    }

    int total_frames = 0;
    int total_fa = 0;
    float global_max = -1.0f;

    uint8_t raw[IMPOSTOR_RAW_BYTES];
    uint8_t crop_bgr[112 * 112 * 3];
    float emb[FF_EMB_DIM];

    for (size_t c = 0; c < n_clips; c++) {
        char clip_dir[512];
        int pn = snprintf(clip_dir, sizeof(clip_dir), "data/impostor/%s", clips[c]);
        if (pn < 0 || (size_t)pn >= sizeof(clip_dir)) continue;

        size_t n_files = 0;
        char **files = list_entries_matching(clip_dir, "f_", "_ir.raw", 0, &n_files);
        if (!files || n_files == 0) {
            free_str_list(files, n_files);
            record_result("SKIP", clips[c], "no 64x64 f_XXXX_ir.raw files");
            continue;
        }

        size_t n_sample = (n_files < IMPOSTOR_MAX_SAMPLES) ? n_files : IMPOSTOR_MAX_SAMPLES;
        int tested = 0;
        int clip_fa = 0;
        float max_sim = -1.0f;
        double sum_sim = 0.0;

        for (size_t i = 0; i < n_sample; i++) {
            size_t idx = (n_sample > 1) ? ((i * (n_files - 1)) / (n_sample - 1)) : 0;
            char fpath[768];
            pn = snprintf(fpath, sizeof(fpath), "%s/%s", clip_dir, files[idx]);
            if (pn < 0 || (size_t)pn >= sizeof(fpath)) continue;

            FILE *f = fopen(fpath, "rb");
            if (!f) continue;
            size_t got = fread(raw, 1, sizeof(raw), f);
            fclose(f);
            if (got != sizeof(raw)) continue;

            upscale_64_to_112_bgr(raw, crop_bgr);
            int dim = ff_rec_embed_112(pipe, crop_bgr, emb);
            if (dim <= 0) continue;

            float sim = ff_templates_best_sim(&st, 1, emb, dim);
            tested++;
            sum_sim += (double)sim;
            if (sim > max_sim) max_sim = sim;
            if (sim > global_max) global_max = sim;
            if (sim >= IMPOSTOR_THRESHOLD) {
                clip_fa++;
            }
        }

        free_str_list(files, n_files);

        total_frames += tested;
        total_fa += clip_fa;
        float mean_sim = (tested > 0) ? (float)(sum_sim / (double)tested) : 0.0f;
        float margin = IMPOSTOR_THRESHOLD - max_sim;
        int ok = (tested > 0 && clip_fa == 0 && max_sim < IMPOSTOR_THRESHOLD);

        char detail[160];
        snprintf(detail, sizeof(detail),
                 "frames=%d max_sim=%.3f mean_sim=%.3f margin=%.3f fa=%d",
                 tested, max_sim, mean_sim, margin, clip_fa);
        record_result(ok ? "PASS" : "FAIL", clips[c], detail);
    }

    ff_face_pipe_close(pipe);
    free_str_list(clips, n_clips);

    if (total_frames > 0) {
        char detail[160];
        snprintf(detail, sizeof(detail),
                 "total_frames=%d max_sim=%.3f margin=%.3f false_accepts=%d",
                 total_frames, global_max, IMPOSTOR_THRESHOLD - global_max, total_fa);
        record_result((total_fa == 0 && global_max < IMPOSTOR_THRESHOLD) ? "PASS" : "FAIL",
                      "impostor_zero_false_accepts", detail);
    }
}

/* Face at (270,100) 100x120. Palm keypoints: wrist kp0 and middle-finger knuckle kp2. */
static struct ff_palm_det make_palm(float cx, float cy, float size, float dx_up, float dy_up,
                                    float score) {
    struct ff_palm_det p;
    memset(&p, 0, sizeof(p));
    p.x = cx - size * 0.5f;
    p.y = cy - size * 0.5f;
    p.w = size;
    p.h = size;
    p.score = score;
    p.kps[0][0] = cx - dx_up * 0.5f;
    p.kps[0][1] = cy - dy_up * 0.5f;
    p.kps[2][0] = cx + dx_up * 0.5f;
    p.kps[2][1] = cy + dy_up * 0.5f;
    return p;
}

static void test_gesture_rules(void) {
    printf("\n=== Group 4: Raised-Hand Gesture Rules ===\n");
    struct ff_face_det face;
    memset(&face, 0, sizeof(face));
    face.x = 270.0f; face.y = 100.0f; face.w = 100.0f; face.h = 120.0f; face.score = 0.9f;
    char detail[160];

    struct {
        const char *name;
        struct ff_palm_det palm;
        int expect;
    } cases[] = {
        { "raised_beside_right",   make_palm(480.0f, 140.0f,  60.0f,   0.0f, -45.0f, 0.9f), 1 },
        { "raised_beside_left",    make_palm(160.0f, 120.0f,  62.0f,   8.0f, -45.0f, 0.9f), 1 },
        { "tilted_30deg_ok",       make_palm(480.0f, 140.0f,  60.0f,  24.0f, -42.0f, 0.9f), 1 },
        { "covering_face",         make_palm(320.0f, 160.0f, 110.0f,   0.0f, -60.0f, 0.9f), 0 },
        { "fingers_down",          make_palm(480.0f, 140.0f, 110.0f,   0.0f,  60.0f, 0.9f), 0 },
        { "sideways_hand",         make_palm(480.0f, 140.0f, 110.0f,  60.0f,  -5.0f, 0.9f), 0 },
        { "low_at_chest",          make_palm(480.0f, 360.0f, 110.0f,   0.0f, -60.0f, 0.9f), 0 },
        { "tiny_far_background",   make_palm(480.0f, 140.0f,  30.0f,   0.0f, -15.0f, 0.9f), 0 },
        { "huge_at_lens",          make_palm(560.0f, 140.0f, 300.0f,   0.0f, -150.0f, 0.9f), 0 },
        { "far_side_of_frame",     make_palm(640.0f, 140.0f, 110.0f,   0.0f, -60.0f, 0.9f), 0 },
        { "low_confidence",        make_palm(480.0f, 140.0f, 110.0f,   0.0f, -60.0f, 0.4f), 0 },
        /* From recorded sessions (medians, in face units): */
        { "chin_level_raise",      make_palm(470.0f, 260.0f,  60.0f,   8.0f, -50.0f, 0.85f), 1 },
        { "head_scratch",          make_palm(244.0f, 158.0f,  48.0f,  -6.0f, -40.0f, 0.71f), 0 },
        { "ear_or_glasses",        make_palm(236.0f, 200.0f,  59.0f,   2.0f, -50.0f, 0.64f), 0 },
        { "phone_at_ear",          make_palm(233.0f, 257.0f,  62.0f,   5.0f, -55.0f, 0.81f), 0 },
        { "pushed_at_lens",        make_palm(480.0f, 140.0f, 110.0f,   0.0f, -80.0f, 0.9f), 0 },
        { "tilted_40deg",          make_palm(480.0f, 140.0f, 110.0f,  42.0f, -50.0f, 0.9f), 0 },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        int got = ff_hand_raised_beside_face(&face, &cases[i].palm);
        snprintf(detail, sizeof(detail), "expect=%d got=%d", cases[i].expect, got);
        char name[64];
        snprintf(name, sizeof(name), "gesture_%s", cases[i].name);
        record_result(got == cases[i].expect ? "PASS" : "FAIL", name, detail);
    }

    /* A hand that drifts a little: enough to go on with a hold, not to start one. */
    struct { const char *name; struct ff_palm_det palm; enum ff_hand_reason start, keep; } drift[] = {
        { "well_placed",  make_palm(480.0f, 140.0f, 60.0f, 0.0f, -45.0f, 0.90f), FF_HAND_RAISED, FF_HAND_RAISED },
        { "less_sure",    make_palm(480.0f, 140.0f, 60.0f, 0.0f, -45.0f, 0.55f), FF_HAND_UNSURE, FF_HAND_RAISED },
        { "nearer_face",  make_palm(430.0f, 140.0f, 60.0f, 0.0f, -45.0f, 0.90f), FF_HAND_SIDE,   FF_HAND_RAISED },
        { "tilted_48deg", make_palm(480.0f, 140.0f, 60.0f, 40.0f, -36.0f, 0.90f), FF_HAND_TILT,  FF_HAND_RAISED },
        { "at_the_ear",   make_palm(412.0f, 200.0f, 60.0f, 0.0f, -45.0f, 0.90f), FF_HAND_SIDE,   FF_HAND_SIDE },
        { "at_keyboard",  make_palm(480.0f, 340.0f, 60.0f, 0.0f, -45.0f, 0.90f), FF_HAND_HEIGHT, FF_HAND_HEIGHT },
        { "lying_flat",   make_palm(480.0f, 140.0f, 60.0f, 45.0f, -10.0f, 0.90f), FF_HAND_TILT,  FF_HAND_TILT },
    };
    for (size_t i = 0; i < sizeof(drift) / sizeof(drift[0]); i++) {
        enum ff_hand_reason a = ff_hand_check(&face, &drift[i].palm, 0, NULL), b = ff_hand_check(&face, &drift[i].palm, 1, NULL);
        snprintf(detail, sizeof(detail), "start=%d (want %d) keep=%d (want %d)", a, drift[i].start, b, drift[i].keep);
        char name[64];
        snprintf(name, sizeof(name), "hand_%s", drift[i].name);
        record_result(a == drift[i].start && b == drift[i].keep ? "PASS" : "FAIL", name, detail);
    }
    struct ff_palm_det broken = make_palm(480.0f, 140.0f, 60.0f, 0.0f, -45.0f, __builtin_nanf(""));
    record_result(ff_hand_check(&face, &broken, 1, NULL) != FF_HAND_RAISED ? "PASS" : "FAIL", "hand_nan_score", "");

    /* Hold timing: needs >= 3 frames spanning >= 600 ms; a > 150 ms gap restarts it. */
    struct ff_gesture_hold h = {0};
    ff_gesture_hold_reset(&h);
    int early = 0, fired = 0;
    for (int i = 0; i <= 30; i++) {
        int r = ff_gesture_hold_update(&h, 1000.0 + i * 40.0, 1);
        if (r && i * 40 < 600) early = 1;
        if (r) { fired = 1; break; }
    }
    snprintf(detail, sizeof(detail), "fired=%d early=%d", fired, early);
    record_result(fired && !early ? "PASS" : "FAIL", "gesture_hold_600ms", detail);

    ff_gesture_hold_reset(&h);
    (void)ff_gesture_hold_update(&h, 0.0, 1);
    (void)ff_gesture_hold_update(&h, 200.0, 1);
    (void)ff_gesture_hold_update(&h, 300.0, 0);
    int after_gap = ff_gesture_hold_update(&h, 600.0, 1); /* 400 ms since last raise -> restart */
    int after_gap2 = ff_gesture_hold_update(&h, 640.0, 1);
    snprintf(detail, sizeof(detail), "frames=%d fired=%d", h.frames, after_gap || after_gap2);
    record_result(!(after_gap || after_gap2) && h.frames == 2 ? "PASS" : "FAIL",
                  "gesture_gap_restarts_hold", detail);

    /* With the infrared flash, images are 136 ms apart and one may miss; not two. */
    struct ff_gesture_hold f = { .gap_ms = FF_GESTURE_GAP_FLASH_MS };
    int at = -1;
    for (int i = 0; i < 8 && at < 0; i++) {
        if (ff_gesture_hold_update(&f, 1000.0 + i * 136.0, i != 2)) at = i;
    }
    ff_gesture_hold_reset(&f);
    int gap2 = 0;
    for (int i = 0; i < 7; i++) gap2 |= ff_gesture_hold_update(&f, 5000.0 + i * 136.0, i != 2 && i != 3);
    snprintf(detail, sizeof(detail), "fired at image %d, after two misses %d", at, gap2);
    record_result(at == 5 && !gap2 ? "PASS" : "FAIL", "gesture_hold_with_flash", detail);
}

/* Calibration files must not be able to switch off the camera-agreement check. */
static void test_calibration_limits(void) {
    printf("\n=== Group 5: Calibration Limits ===\n");
    /* Values from a real laptop calibration, which must keep loading. */
    const struct ff_parallax_cal good = {
        .magic = FF_CAL_MAGIC, .version = FF_CAL_VERSION,
        .ax = -0.0521f, .bx = 0.9811f, .ay = -0.0041f, .by = 0.0053f,
        .scale_ratio = 1.2021f, .tol_x = 0.0933f, .tol_y = 0.06f, .tol_scale = 0.4447f,
        .samples = 512u,
    };
    struct { const char *name; struct ff_parallax_cal cal; int expect; } cases[] = {
        { "real_calibration", good, 1 }, { "widest_the_tool_writes", good, 1 },
        { "huge_tol_x", good, 0 },       { "huge_tol_y", good, 0 },
        { "huge_tol_scale", good, 0 },   { "nan_tol", good, 0 },
        { "face_in_far_corner", good, 0 }, { "absurd_scale", good, 0 },
    };
    cases[1].cal.tol_x = 0.20f; cases[1].cal.tol_y = 0.20f; cases[1].cal.tol_scale = 0.45f;
    cases[2].cal.tol_x = 1e9f;
    cases[3].cal.tol_y = 1e9f;
    cases[4].cal.tol_scale = 1e9f;
    cases[5].cal.tol_x = NAN;
    cases[6].cal.ax = 0.9f;
    cases[7].cal.scale_ratio = 50.0f;

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        /* Written directly: ff_parallax_save refuses invalid data itself. */
        FILE *f = fopen(TEST_CAL_PATH, "wb");
        int wrote = f && fwrite(&cases[i].cal, sizeof(cases[i].cal), 1, f) == 1;
        if (f) fclose(f);
        struct ff_parallax_cal out;
        int loaded = wrote && ff_parallax_load(TEST_CAL_PATH, &out) == 0;
        int saved = ff_parallax_save(TEST_CAL_PATH, &cases[i].cal) == 0;
        char name[64], detail[96];
        snprintf(name, sizeof(name), "cal_%s", cases[i].name);
        snprintf(detail, sizeof(detail), "expect=%d loaded=%d saved=%d", cases[i].expect, loaded, saved);
        record_result(wrote && loaded == cases[i].expect && saved == cases[i].expect ? "PASS" : "FAIL",
                      name, detail);
    }
    (void)unlink(TEST_CAL_PATH);
}

int main(void) {
    uint8_t *ir_buf = (uint8_t *)calloc((size_t)IR_W * IR_H, 1);
    uint8_t *rgb_buf = (uint8_t *)calloc((size_t)RGB_W * RGB_H * 2u, 1);
    if (!ir_buf || !rgb_buf) {
        fprintf(stderr, "OOM allocating synthetic frame buffers\n");
        free(ir_buf);
        free(rgb_buf);
        return 1;
    }

    test_liveness_and_calibration(ir_buf, rgb_buf);
    test_template_store_roundtrip();
    test_impostor_clip_replay();
    test_gesture_rules();
    test_calibration_limits();

    free(ir_buf);
    free(rgb_buf);

    printf("\nSummary: %d passed, %d failed, %d skipped\n", g_pass, g_fail, g_skip);
    return (g_fail == 0) ? 0 : 1;
}
