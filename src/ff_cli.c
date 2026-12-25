#define _GNU_SOURCE
#include "cam_ring.h"
#include "doctor.h"
#include "face_pipe.h"
#include "liveness.h"
#include "proto.h"
#include "tpm_seal.h"
#include "v4l2_discover.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <termios.h>
#include <unistd.h>

static void print_usage(const char *prog) {
    fprintf(stderr,
            "Usage:\n"
            "  %s discover\n"
            "  %s doctor [--capture]    (--capture turns the infrared camera on for a moment)\n"
            "  %s status [--socket PATH] [--user USER]\n"
            "  %s enroll [--store FILE] [--rec-model PATH] [--det-model PATH] [--threads N] [--dark-thresh V]\n"
            "  %s verify [--dry-run] [--store FILE] [--cal-file PATH] [--rec-model PATH] [--det-model PATH] [--threads N] [--timeout MS] [--sim-thresh V] [--dark-thresh V]\n"
            "  %s calibrate [--save-video] [--cal-file PATH] [--seconds N] [--out-dir DIR] [--det-model PATH]\n"
            "  %s setup [--seconds N] [--store FILE] [--cal-file PATH] [--save-video] [--out-dir DIR] [--det-model PATH] [--rec-model PATH]\n"
            "  %s record <label> <seconds> [--note DESC] [--out-dir DIR] [--det-model PATH]\n"
            "  %s seal-templates [--in FILE] [--out FILE]\n"
            "  %s seal-wallet [--out FILE]\n",
            prog, prog, prog, prog, prog, prog, prog, prog, prog, prog);
}

static const char *default_store_path(char *buf, size_t sz) {
    const char *home = getenv("HOME");
    if (home && home[0]) {
        snprintf(buf, sz, "%s/.local/share/fastface/user.fftpl", home);
    } else {
        snprintf(buf, sz, "./user.fftpl");
    }
    return buf;
}

static const char *default_det_model(void) {
    if (access(FF_DEFAULT_DET_MODEL, R_OK) == 0) {
        return FF_DEFAULT_DET_MODEL;
    }
    if (access("models/face_detection_yunet_2023mar.onnx", R_OK) == 0) {
        return "models/face_detection_yunet_2023mar.onnx";
    }
    return "/usr/share/irlume/models/face_detection_yunet_2023mar.onnx";
}

static const char *default_rec_model(void) {
    if (access(FF_DEFAULT_REC_MODEL, R_OK) == 0) {
        return FF_DEFAULT_REC_MODEL;
    }
    if (access("models/w600k_mbf.onnx", R_OK) == 0) {
        return "models/w600k_mbf.onnx";
    }
    return "/usr/share/irlume/models/glintr100.onnx";
}

static void ensure_parent_dir(const char *path) {
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            (void)mkdir(tmp, 0700);
            *p = '/';
        }
    }
}

static int cmd_discover(void) {
    char rgb[FF_PATH_MAX] = {0};
    char ir[FF_PATH_MAX] = {0};
    if (ff_v4l2_discover(rgb, sizeof(rgb), ir, sizeof(ir)) != 0) {
        fprintf(stderr, "No IR camera found.\n");
        return 1;
    }
    printf("IR : %s\n", ir);
    printf("RGB: %s\n", rgb[0] ? rgb : "(none)");
    return 0;
}

static int cmd_status(const char *sock_path, const char *user) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("socket");
        return 1;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        fprintf(stderr, "Cannot connect to fastfaced at %s: %s\n", sock_path, strerror(errno));
        close(fd);
        return 1;
    }

    struct ff_request req;
    memset(&req, 0, sizeof(req));
    req.magic = FF_PROTO_MAGIC;
    req.version = FF_PROTO_VERSION;
    req.type = FF_REQ_STATUS;
    snprintf(req.user, sizeof(req.user), "%s", user);

    if (write(fd, &req, sizeof(req)) != (ssize_t)sizeof(req)) {
        perror("write");
        close(fd);
        return 1;
    }

    struct ff_response resp;
    memset(&resp, 0, sizeof(resp));
    ssize_t n = read(fd, &resp, sizeof(resp));
    close(fd);
    if (n != (ssize_t)sizeof(resp) || resp.magic != FF_PROTO_MAGIC) {
        fprintf(stderr, "Invalid response from fastfaced (got %zd bytes)\n", n);
        return 1;
    }

    printf("status      : %u (%s)\n", resp.status, resp.message);
    printf("model       : %s\n", resp.model_name);
    printf("ir_path     : %s\n", resp.ir_path);
    printf("rgb_path    : %s\n", resp.rgb_path);
    printf("enrolled    : ir=%u rgb=%u (user=%s)\n", resp.enrolled_ir, resp.enrolled_rgb, user);
    printf("flags       : dark_ir=%d race_fprintd=%d ssh_bypass=%d\n",
           !!(resp.flags & FF_FLAG_ALLOW_DARK_IR),
           !!(resp.flags & FF_FLAG_RACE_FPRINTD),
           !!(resp.flags & FF_FLAG_SSH_BYPASS));
    return resp.status == FF_RESP_OK ? 0 : 1;
}

static int cmd_enroll(const char *store_path, const char *det_model, const char *rec_model,
                      int threads, double dark_thresh) {
    char rgb[FF_PATH_MAX] = {0}, ir[FF_PATH_MAX] = {0};
    if (ff_v4l2_discover(rgb, sizeof(rgb), ir, sizeof(ir)) != 0) {
        fprintf(stderr, "No IR camera found.\n");
        return 1;
    }
    struct ff_face_pipe *pipe = ff_face_pipe_open(det_model, rec_model, threads, 0);
    if (!pipe) {
        fprintf(stderr, "Failed to open face pipeline.\n");
        return 1;
    }
    printf("Enrolling using %s | IR=%s RGB=%s\n", ff_face_pipe_rec_name(pipe), ir,
           rgb[0] ? rgb : "(none)");
    printf("Look at the camera and slightly turn your head for ~2-5 seconds...\n");

    struct ff_cam_ring *ring = calloc(1, sizeof(*ring));
    struct ff_frame_pair *pair = calloc(1, sizeof(*pair));
    if (!ring || !pair) {
        free(ring);
        free(pair);
        ff_face_pipe_close(pipe);
        return 1;
    }
    if (ff_cam_ring_start(ring, rgb[0] ? rgb : NULL, ir, dark_thresh) != 0) {
        free(ring);
        free(pair);
        ff_face_pipe_close(pipe);
        return 1;
    }

    struct ff_template_store st;
    memset(&st, 0, sizeof(st));
    double t0 = ff_now_ms();
    double deadline = t0 + 5000.0;
    double last_cap = 0.0;
    uint8_t crop[112 * 112 * 3];
    float emb[FF_EMB_DIM];
    struct ff_face_det dets[4];
    int dim = ff_face_pipe_emb_dim(pipe);
    int seen_ir_frames = 0;

    while (ff_now_ms() < deadline && st.n_ir < 6) {
        int rc = ff_cam_ring_pop(ring, pair, 250);
        if (rc <= 0) continue;
        seen_ir_frames++;
        /* Skip unsettled initial auto-exposure frames during enrollment. */
        if (seen_ir_frames <= 2 && pair->ir_luma < 35.0) continue;
        double now = ff_now_ms();
        if (now - last_cap < 250.0) continue;

        int n = ff_detect_grey(pipe, pair->ir, pair->ir_w, pair->ir_h, pair->ir_bytesperline,
                               0.75f, dets, 4);
        if (n <= 0) continue;

        ff_align_grey_112(pair->ir, pair->ir_w, pair->ir_h, pair->ir_bytesperline, dets[0].kps, crop);
        int edim = ff_rec_embed_112(pipe, crop, emb);
        if (edim <= 0) continue;

        if (ff_templates_add(&st, 1, emb, edim) == 0) {
            printf("  [+] IR sample %u (score=%.3f, ir_luma=%.1f)\n", st.n_ir, dets[0].score, pair->ir_luma);
        }
        if (pair->has_rgb && pair->rgb_luma >= dark_thresh && st.n_rgb < 6) {
            int nr = ff_detect_yuyv(pipe, pair->rgb, pair->rgb_w, pair->rgb_h, pair->rgb_bytesperline,
                                    0.75f, dets, 4);
            if (nr > 0) {
                ff_align_yuyv_112(pair->rgb, pair->rgb_w, pair->rgb_h, pair->rgb_bytesperline, dets[0].kps, crop);
                if (ff_rec_embed_112(pipe, crop, emb) == edim && ff_templates_add(&st, 0, emb, edim) == 0) {
                    printf("  [+] RGB sample %u (score=%.3f, rgb_luma=%.1f)\n", st.n_rgb, dets[0].score, pair->rgb_luma);
                }
            }
        }
        last_cap = now;
    }

    ff_cam_ring_stop(ring);
    free(ring);
    free(pair);
    ff_face_pipe_close(pipe);

    if (st.n_ir < 2) {
        fprintf(stderr, "Enrollment failed: only %u IR face samples captured (dim=%d).\n", st.n_ir, dim);
        return 1;
    }
    ensure_parent_dir(store_path);
    if (ff_templates_save(store_path, &st) != 0) {
        fprintf(stderr, "Failed to save templates to %s\n", store_path);
        return 1;
    }
    printf("Saved %u IR + %u RGB templates to %s (mode 0600)\n", st.n_ir, st.n_rgb, store_path);
    return 0;
}

static const char *default_cal_path(char *buf, size_t sz) {
    const char *home = getenv("HOME");
    if (home && home[0]) {
        snprintf(buf, sz, "%s/.local/share/fastface/calibration.bin", home);
    } else {
        snprintf(buf, sz, "./calibration.bin");
    }
    return buf;
}

static int cmd_verify(int dry_run, const char *store_path, const char *cal_path,
                      const char *det_model, const char *rec_model,
                      int threads, int timeout_ms, float sim_thresh, double dark_thresh) {
    struct ff_template_store st;
    if (!dry_run) {
        if (ff_templates_load(store_path, &st) != 0 || st.n_ir == 0) {
            fprintf(stderr, "No templates found at %s (run 'fastface enroll' first, or use --dry-run).\n",
                    store_path);
            return 1;
        }
    }

    char rgb[FF_PATH_MAX] = {0}, ir[FF_PATH_MAX] = {0};
    if (ff_v4l2_discover(rgb, sizeof(rgb), ir, sizeof(ir)) != 0) {
        fprintf(stderr, "No IR camera found.\n");
        return 1;
    }

    double t_load0 = ff_now_ms();
    struct ff_face_pipe *pipe = ff_face_pipe_open(det_model, rec_model, threads, 0);
    double load_ms = ff_now_ms() - t_load0;
    if (!pipe) {
        fprintf(stderr, "Failed to open face pipeline.\n");
        return 1;
    }
    printf("Warm pipeline ready in %.1f ms | model=%s | threads=%d\n",
           load_ms, ff_face_pipe_rec_name(pipe), threads);
    printf("Cameras: IR=%s | RGB=%s\n", ir, rgb[0] ? rgb : "(none)");

    struct ff_cam_ring *ring = calloc(1, sizeof(*ring));
    struct ff_frame_pair *pair = calloc(1, sizeof(*pair));
    if (!ring || !pair) {
        free(ring);
        free(pair);
        ff_face_pipe_close(pipe);
        return 1;
    }

    if (ff_cam_ring_start(ring, rgb[0] ? rgb : NULL, ir, dark_thresh) != 0) {
        free(ring);
        free(pair);
        ff_face_pipe_close(pipe);
        return 1;
    }

    double t0 = ring->t_open_start;
    double deadline = t0 + (double)timeout_ms;
    struct ff_liveness_ctx lctx;
    ff_liveness_reset(&lctx);
    struct ff_parallax_cal cal;
    char user_cal[512];
    if (cal_path && ff_parallax_load(cal_path, &cal) == 0) {
        ff_liveness_set_calibration(&lctx, &cal);
        printf("Calibration: %s (samples=%u)\n", cal_path, cal.samples);
    } else if (ff_parallax_load(FF_DEFAULT_CAL_PATH, &cal) == 0) {
        ff_liveness_set_calibration(&lctx, &cal);
        printf("Calibration: %s (samples=%u)\n", FF_DEFAULT_CAL_PATH, cal.samples);
    } else if (ff_parallax_load(default_cal_path(user_cal, sizeof(user_cal)), &cal) == 0) {
        ff_liveness_set_calibration(&lctx, &cal);
        printf("Calibration: %s (samples=%u)\n", user_cal, cal.samples);
    }
    struct ff_liveness_result lr;
    memset(&lr, 0, sizeof(lr));

    uint8_t crop[112 * 112 * 3];
    float emb[FF_EMB_DIM];
    struct ff_face_det ir_dets[4], rgb_dets[4];
    int frames = 0;
    int detected = 0;
    float best_sim = -1.0f;
    float ema_sim = -1.0f;
    double first_det_ms = 0.0;
    double first_emb_ms = 0.0;
    double det_ms_sum = 0.0, emb_ms_sum = 0.0, live_ms_sum = 0.0;
    int matched = 0;
    int used_ir_only = 0;

    while (ff_now_ms() < deadline) {
        int rc = ff_cam_ring_pop(ring, pair, 150);
        if (rc <= 0) continue;
        frames++;

        double td0 = ff_now_ms();
        int nd = ff_detect_grey(pipe, pair->ir, pair->ir_w, pair->ir_h, pair->ir_bytesperline,
                                0.50f, ir_dets, 4);
        double det_ms = ff_now_ms() - td0;
        det_ms_sum += det_ms;

        if (nd <= 0) {
            if (dry_run && frames <= 5) {
                printf("  f=%02d t=%6.1fms mode=%-7s ir_luma=%5.1f rgb_luma=%5.1f det=%4.2fms (no face)\n",
                       frames, ff_now_ms() - t0, pair->has_rgb ? "RGB+IR" : "IR-ONLY",
                       pair->ir_luma, pair->rgb_luma, det_ms);
            }
            continue;
        }
        detected++;
        if (first_det_ms == 0.0) first_det_ms = ff_now_ms() - t0;

        int has_rgb_det = 0;
        if (pair->has_rgb && pair->rgb_luma >= dark_thresh) {
            has_rgb_det = ff_detect_yuyv(pipe, pair->rgb, pair->rgb_w, pair->rgb_h,
                                         pair->rgb_bytesperline, 0.50f, rgb_dets, 4) > 0;
        }

        double te0 = ff_now_ms();
        ff_align_grey_112(pair->ir, pair->ir_w, pair->ir_h, pair->ir_bytesperline,
                          ir_dets[0].kps, crop);
        int edim = ff_rec_embed_112(pipe, crop, emb);
        double emb_ms = ff_now_ms() - te0;
        emb_ms_sum += emb_ms;
        if (first_emb_ms == 0.0 && edim > 0) first_emb_ms = ff_now_ms() - t0;

        double tl0 = ff_now_ms();
        ff_liveness_update(&lctx, pair->ir_ktime_ms,
                           pair->ir, pair->ir_w, pair->ir_h, pair->ir_bytesperline, &ir_dets[0],
                           pair->has_rgb,
                           pair->has_rgb ? pair->rgb : NULL, pair->rgb_w, pair->rgb_h, pair->rgb_bytesperline,
                           has_rgb_det ? &rgb_dets[0] : NULL,
                           &lr);
        double live_ms = ff_now_ms() - tl0;
        live_ms_sum += live_ms;

        float sim = -1.0f;
        if (!dry_run && edim > 0) {
            sim = ff_templates_best_sim(&st, 1, emb, edim);
            if (sim > best_sim) best_sim = sim;
            ema_sim = (ema_sim < 0.0f) ? sim : (0.5f * ema_sim + 0.5f * sim);
        }

        used_ir_only = !pair->has_rgb;
        printf("  f=%02d t=%6.1fms %-6s face=%.2f box=(%.0f,%.0f %.0fx%.0f) det=%4.2fms emb=%4.2fms live=%4.2fms score=%.3f blink=%d sim=%.3f reason=%s\n",
               frames, ff_now_ms() - t0, pair->has_rgb ? "RGB+IR" : "IR-ONLY",
               ir_dets[0].score, ir_dets[0].x, ir_dets[0].y, ir_dets[0].w, ir_dets[0].h,
               det_ms, emb_ms, live_ms, lr.live_score, lr.blink_seen, sim,
               ff_spoof_reason_str(lr.reason));

        if (dry_run && lr.ready_early_exit) {
            matched = 1;
            break;
        }
        if (!dry_run && lr.ready_early_exit && ema_sim >= sim_thresh) {
            matched = 1;
            break;
        }
    }

    double total_ms = ff_now_ms() - t0;
    printf("\n--- %s Summary ---\n", dry_run ? "Dry-Run Verify" : "Verify");
    printf("  result      : %s\n", matched ? "MATCH/READY" : "NO_MATCH/TIMEOUT");
    printf("  total_ms    : %.1f ms (parallel_open=%.1f ms, first_det=%.1f ms, first_emb=%.1f ms)\n",
           total_ms, ring->t_open_done - t0, first_det_ms, first_emb_ms);
    printf("  per-frame   : det=%.2f ms, emb=%.2f ms, live=%.2f ms\n",
           frames ? det_ms_sum / frames : 0.0,
           detected ? emb_ms_sum / detected : 0.0,
           detected ? live_ms_sum / detected : 0.0);
    printf("  frames      : total=%d detected=%d paired=%llu ir_only=%llu used_ir_only=%d\n",
           frames, detected,
           (unsigned long long)ring->paired_count,
           (unsigned long long)ring->ir_only_count,
           used_ir_only);
    if (!dry_run) {
        printf("  identity    : best=%.3f ema=%.3f thresh=%.3f\n", best_sim, ema_sim, sim_thresh);
    }
    printf("  liveness    : score=%.3f blink=%d reason=%s\n",
           lr.live_score, lr.blink_seen, ff_spoof_reason_str(lr.reason));

    ff_cam_ring_stop(ring);
    free(ring);
    free(pair);
    ff_face_pipe_close(pipe);
    return matched ? 0 : 1;
}

static void downsample_64(const uint8_t *src_bgr, uint8_t dst_gray[64 * 64]) {
    for (int y = 0; y < 64; y++) {
        int sy = (y * 112) / 64;
        for (int x = 0; x < 64; x++) {
            int sx = (x * 112) / 64;
            const uint8_t *p = src_bgr + (sy * 112 + sx) * 3;
            dst_gray[y * 64 + x] = (uint8_t)((p[0] + p[1] + p[2]) / 3);
        }
    }
}

static void write_json_escaped(FILE *f, const char *s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p == '"' || *p == '\\') {
            fputc('\\', f);
            fputc((int)*p, f);
        } else if (*p == '\n') {
            fputs("\\n", f);
        } else if (*p == '\r') {
            fputs("\\r", f);
        } else if (*p == '\t') {
            fputs("\\t", f);
        } else if (*p >= 0x20) {
            fputc((int)*p, f);
        }
    }
}

static int cmd_record(const char *label, double seconds, const char *note, const char *out_dir,
                      const char *det_model) {
    char rgb[FF_PATH_MAX] = {0}, ir[FF_PATH_MAX] = {0};
    if (ff_v4l2_discover(rgb, sizeof(rgb), ir, sizeof(ir)) != 0) {
        fprintf(stderr, "No IR camera found.\n");
        return 1;
    }
    struct ff_face_pipe *pipe = ff_face_pipe_open(det_model, default_rec_model(), 4, 0);
    if (!pipe) return 1;

    char clip_dir[512];
    snprintf(clip_dir, sizeof(clip_dir), "%s/%s/clip_%ld", out_dir, label, (long)time(NULL));
    char meta_path[560];
    snprintf(meta_path, sizeof(meta_path), "%s/meta.json", clip_dir);
    ensure_parent_dir(meta_path);
    FILE *meta = fopen(meta_path, "w");
    if (!meta) {
        perror("fopen meta.json");
        ff_face_pipe_close(pipe);
        return 1;
    }

    struct ff_cam_ring *ring = calloc(1, sizeof(*ring));
    struct ff_frame_pair *pair = calloc(1, sizeof(*pair));
    if (!ring || !pair || ff_cam_ring_start(ring, rgb[0] ? rgb : NULL, ir, 20.0) != 0) {
        fclose(meta);
        free(ring);
        free(pair);
        ff_face_pipe_close(pipe);
        return 1;
    }

    printf("Recording '%s' for %.1f s into %s%s%s ...\n", label, seconds, clip_dir,
           note && note[0] ? " | note=" : "", note && note[0] ? note : "");
    fputs("{\"label\":\"", meta);
    write_json_escaped(meta, label);
    fputs("\",\"note\":\"", meta);
    write_json_escaped(meta, note ? note : "");
    fputs("\",\"frames\":[\n", meta);

    double t0 = ff_now_ms();
    double deadline = t0 + seconds * 1000.0;
    int idx = 0;
    int n_paired = 0, n_ir_only = 0;
    double ir_luma_sum = 0.0, rgb_luma_sum = 0.0;
    double live_sum = 0.0;
    int ready_frame = -1;
    double ready_ms = 0.0;
    int reason_counts[16] = {0};
    struct ff_liveness_ctx lctx;
    struct ff_liveness_result lr;
    ff_liveness_reset(&lctx);
    memset(&lr, 0, sizeof(lr));

    struct ff_face_det dets[4], rgb_dets[4];
    uint8_t crop[112 * 112 * 3], g64[64 * 64];

    while (ff_now_ms() < deadline) {
        if (ff_cam_ring_pop(ring, pair, 150) <= 0) continue;
        if (ff_detect_grey(pipe, pair->ir, pair->ir_w, pair->ir_h, pair->ir_bytesperline,
                           0.6f, dets, 4) <= 0) continue;

        int has_rgb_det = 0;
        if (pair->has_rgb && pair->rgb_luma >= 20.0) {
            has_rgb_det = ff_detect_yuyv(pipe, pair->rgb, pair->rgb_w, pair->rgb_h,
                                         pair->rgb_bytesperline, 0.5f, rgb_dets, 4) > 0;
        }

        ff_liveness_update(&lctx, pair->ir_ktime_ms,
                           pair->ir, pair->ir_w, pair->ir_h, pair->ir_bytesperline, &dets[0],
                           pair->has_rgb,
                           pair->has_rgb ? pair->rgb : NULL, pair->rgb_w, pair->rgb_h, pair->rgb_bytesperline,
                           has_rgb_det ? &rgb_dets[0] : NULL,
                           &lr);

        if (pair->has_rgb) {
            n_paired++;
            rgb_luma_sum += pair->rgb_luma;
        } else {
            n_ir_only++;
        }
        ir_luma_sum += pair->ir_luma;
        live_sum += (double)lr.live_score;
        if (lr.ready_early_exit && ready_frame < 0) {
            ready_frame = idx + 1;
            ready_ms = ff_now_ms() - t0;
        }
        if ((int)lr.reason >= 0 && (int)lr.reason < 16) {
            reason_counts[(int)lr.reason]++;
        }

        char ir_file[64], rgb_file[64] = "", full[600];
        snprintf(ir_file, sizeof(ir_file), "f_%04d_ir.raw", idx);
        ff_align_grey_112(pair->ir, pair->ir_w, pair->ir_h, pair->ir_bytesperline, dets[0].kps, crop);
        downsample_64(crop, g64);
        snprintf(full, sizeof(full), "%s/%s", clip_dir, ir_file);
        FILE *f = fopen(full, "wb");
        if (f) { fwrite(g64, 1, sizeof(g64), f); fclose(f); }

        if (pair->has_rgb) {
            snprintf(rgb_file, sizeof(rgb_file), "f_%04d_rgb.raw", idx);
            ff_align_yuyv_112(pair->rgb, pair->rgb_w, pair->rgb_h, pair->rgb_bytesperline, dets[0].kps, crop);
            downsample_64(crop, g64);
            snprintf(full, sizeof(full), "%s/%s", clip_dir, rgb_file);
            f = fopen(full, "wb");
            if (f) { fwrite(g64, 1, sizeof(g64), f); fclose(f); }
        }

        fprintf(meta,
                "%s{\"ts_ms\":%.2f,\"has_rgb\":%d,\"ir_file\":\"%s\",\"rgb_file\":\"%s\","
                "\"bbox\":[%.1f,%.1f,%.1f,%.1f],\"ir_luma\":%.1f,\"rgb_luma\":%.1f,"
                "\"live_score\":%.3f,\"blink\":%d,\"ready\":%d,\"reason\":\"%s\"}\n",
                idx ? "," : "", pair->ir_ktime_ms, pair->has_rgb, ir_file, rgb_file,
                dets[0].x, dets[0].y, dets[0].w, dets[0].h,
                pair->ir_luma, pair->rgb_luma, lr.live_score,
                lr.blink_seen, lr.ready_early_exit, ff_spoof_reason_str(lr.reason));
        idx++;
    }
    fprintf(meta, "]}\n");
    fclose(meta);

    ff_cam_ring_stop(ring);
    free(ring);
    free(pair);
    ff_face_pipe_close(pipe);

    int dom_reason = 0;
    for (int i = 1; i < 16; i++) {
        if (reason_counts[i] > reason_counts[dom_reason]) dom_reason = i;
    }

    printf("\n--- Record Summary ---\n");
    printf("  clip        : %s\n", clip_dir);
    printf("  frames      : %d (paired=%d ir_only=%d)\n", idx, n_paired, n_ir_only);
    if (idx > 0) {
        printf("  luma        : ir_mean=%.1f rgb_mean=%.1f\n",
               ir_luma_sum / idx, n_paired ? rgb_luma_sum / n_paired : 0.0);
        printf("  liveness    : final=%.3f mean=%.3f blink=%d dominant_reason=%s\n",
               lr.live_score, live_sum / idx, lr.blink_seen,
               ff_spoof_reason_str((enum ff_spoof_reason)dom_reason));
        if (ready_frame > 0) {
            printf("  early_exit  : YES at frame %d (%.1f ms)\n", ready_frame, ready_ms);
        } else {
            printf("  early_exit  : NO\n");
        }
    }
    return idx > 0 ? 0 : 1;
}

struct cal_sample {
    double d_norm;
    double dx;
    double dy;
    double scale_ratio;
};

static float eye_dist_f(const struct ff_face_det *d) {
    return hypotf(d->kps[1][0] - d->kps[0][0], d->kps[1][1] - d->kps[0][1]);
}

static void fit_ols(const struct cal_sample *s, int n, int is_y,
                    float *out_a, float *out_b, float *out_tol) {
    double sum_x = 0.0, sum_y = 0.0, sum_xx = 0.0, sum_xy = 0.0;
    for (int i = 0; i < n; i++) {
        double x = s[i].d_norm;
        double y = is_y ? s[i].dy : s[i].dx;
        sum_x += x;
        sum_y += y;
        sum_xx += x * x;
        sum_xy += x * y;
    }
    double denom = (double)n * sum_xx - sum_x * sum_x;
    double a = 0.0, b = 0.0;
    if (fabs(denom) > 1e-8) {
        b = ((double)n * sum_xy - sum_x * sum_y) / denom;
        a = (sum_y - b * sum_x) / (double)n;
    } else {
        a = sum_y / (double)n;
        b = 0.0;
    }
    double rss = 0.0;
    for (int i = 0; i < n; i++) {
        double y = is_y ? s[i].dy : s[i].dx;
        double r = y - (a + b * s[i].d_norm);
        rss += r * r;
    }
    double sigma = sqrt(rss / (double)n);
    double tol = 3.5 * sigma;
    if (tol < 0.06) tol = 0.06;
    if (tol > 0.20) tol = 0.20;
    *out_a = (float)a;
    *out_b = (float)b;
    *out_tol = (float)tol;
}

static int cmd_calibrate(const char *cal_path, double seconds, int save_video,
                         const char *out_dir, const char *det_model) {
    static const char *const PHASE_NAMES[6] = {
        "center", "look_up", "look_right", "look_down", "look_left", "far_to_near"
    };
    static const char *const PHASE_PROMPTS[6] = {
        "Look straight at the camera",
        "Tilt / look UP slowly",
        "Turn / look RIGHT slowly",
        "Tilt / look DOWN slowly",
        "Turn / look LEFT slowly",
        "Move FAR back, then move NEAR the camera"
    };

    char rgb[FF_PATH_MAX] = {0}, ir[FF_PATH_MAX] = {0};
    if (ff_v4l2_discover(rgb, sizeof(rgb), ir, sizeof(ir)) != 0 || !rgb[0]) {
        fprintf(stderr, "Calibration requires both IR and RGB cameras.\n");
        return 1;
    }
    struct ff_face_pipe *pipe = ff_face_pipe_open(det_model, default_rec_model(), 4, 0);
    if (!pipe) return 1;

    FILE *meta = NULL;
    char clip_dir[512] = "";
    if (save_video) {
        snprintf(clip_dir, sizeof(clip_dir), "%s/calibration/clip_%ld", out_dir, (long)time(NULL));
        char meta_path[560];
        snprintf(meta_path, sizeof(meta_path), "%s/meta.json", clip_dir);
        ensure_parent_dir(meta_path);
        meta = fopen(meta_path, "w");
        if (meta) {
            fputs("{\"label\":\"calibration\",\"note\":\"guided 360 + far_to_near\",\"frames\":[\n", meta);
        }
    }

    struct ff_cam_ring *ring = calloc(1, sizeof(*ring));
    struct ff_frame_pair *pair = calloc(1, sizeof(*pair));
    struct cal_sample *samples = calloc(512, sizeof(*samples));
    if (!ring || !pair || !samples || ff_cam_ring_start(ring, rgb, ir, 20.0) != 0) {
        if (meta) fclose(meta);
        free(samples);
        free(ring);
        free(pair);
        ff_face_pipe_close(pipe);
        return 1;
    }

    printf("Starting guided stereo parallax calibration (%.0f s)%s...\n",
           seconds, save_video ? " [recording dev video]" : "");
    fflush(stdout);

    double t0 = ff_now_ms();
    double deadline = t0 + seconds * 1000.0;
    int last_phase = -1;
    int n_samples = 0;
    int vid_idx = 0;
    struct ff_face_det ir_dets[4], rgb_dets[4];
    uint8_t crop[112 * 112 * 3], g64[64 * 64];

    while (ff_now_ms() < deadline && n_samples < 512) {
        double elapsed_s = (ff_now_ms() - t0) / 1000.0;
        double frac = elapsed_s / seconds;
        if (frac < 0.0) frac = 0.0;
        if (frac > 0.999) frac = 0.999;
        int phase = (int)(frac * 6.0);
        if (phase != last_phase) {
            last_phase = phase;
            printf("PHASE %d %s %d%% — %s\n", phase, PHASE_NAMES[phase],
                   (int)(frac * 100.0), PHASE_PROMPTS[phase]);
            fflush(stdout);
        }

        if (ff_cam_ring_pop(ring, pair, 150) <= 0) continue;
        if (!pair->has_rgb || pair->rgb_luma < 20.0) continue;

        int ni = ff_detect_grey(pipe, pair->ir, pair->ir_w, pair->ir_h, pair->ir_bytesperline,
                                0.6f, ir_dets, 4);
        int nr = ff_detect_yuyv(pipe, pair->rgb, pair->rgb_w, pair->rgb_h, pair->rgb_bytesperline,
                                0.6f, rgb_dets, 4);
        if (ni <= 0 || nr <= 0) continue;

        float ir_ed = eye_dist_f(&ir_dets[0]);
        float rgb_ed = eye_dist_f(&rgb_dets[0]);
        if (ir_ed < 8.0f || rgb_ed < 8.0f) continue;

        float ir_cx = (ir_dets[0].x + 0.5f * ir_dets[0].w) / (float)pair->ir_w;
        float ir_cy = (ir_dets[0].y + 0.5f * ir_dets[0].h) / (float)pair->ir_h;
        float rgb_cx = (rgb_dets[0].x + 0.5f * rgb_dets[0].w) / (float)pair->rgb_w;
        float rgb_cy = (rgb_dets[0].y + 0.5f * rgb_dets[0].h) / (float)pair->rgb_h;
        float ir_diag = hypotf((float)pair->ir_w, (float)pair->ir_h);
        float rgb_diag = hypotf((float)pair->rgb_w, (float)pair->rgb_h);

        struct cal_sample *cs = &samples[n_samples++];
        cs->d_norm = (double)(ir_ed / (float)pair->ir_w);
        cs->dx = (double)(rgb_cx - ir_cx);
        cs->dy = (double)(rgb_cy - ir_cy);
        cs->scale_ratio = (double)((rgb_ed / rgb_diag) / (ir_ed / ir_diag));

        if (meta) {
            char ir_file[64], rgb_file[64], full[600];
            snprintf(ir_file, sizeof(ir_file), "f_%04d_ir.raw", vid_idx);
            snprintf(rgb_file, sizeof(rgb_file), "f_%04d_rgb.raw", vid_idx);
            ff_align_grey_112(pair->ir, pair->ir_w, pair->ir_h, pair->ir_bytesperline, ir_dets[0].kps, crop);
            downsample_64(crop, g64);
            snprintf(full, sizeof(full), "%s/%s", clip_dir, ir_file);
            FILE *f = fopen(full, "wb");
            if (f) { fwrite(g64, 1, sizeof(g64), f); fclose(f); }

            ff_align_yuyv_112(pair->rgb, pair->rgb_w, pair->rgb_h, pair->rgb_bytesperline, rgb_dets[0].kps, crop);
            downsample_64(crop, g64);
            snprintf(full, sizeof(full), "%s/%s", clip_dir, rgb_file);
            f = fopen(full, "wb");
            if (f) { fwrite(g64, 1, sizeof(g64), f); fclose(f); }

            fprintf(meta,
                    "%s{\"ts_ms\":%.2f,\"phase\":\"%s\",\"has_rgb\":1,\"ir_file\":\"%s\",\"rgb_file\":\"%s\","
                    "\"d_norm\":%.4f,\"dx\":%.4f,\"dy\":%.4f,\"scale_ratio\":%.4f}\n",
                    vid_idx ? "," : "", pair->ir_ktime_ms, PHASE_NAMES[phase], ir_file, rgb_file,
                    cs->d_norm, cs->dx, cs->dy, cs->scale_ratio);
            vid_idx++;
        }
    }

    if (meta) {
        fprintf(meta, "]}\n");
        fclose(meta);
    }

    ff_cam_ring_stop(ring);
    free(ring);
    free(pair);
    ff_face_pipe_close(pipe);

    if (n_samples < 10) {
        fprintf(stderr, "Calibration failed: only %d paired RGB+IR samples collected.\n", n_samples);
        free(samples);
        return 1;
    }

    struct ff_parallax_cal cal;
    memset(&cal, 0, sizeof(cal));
    cal.magic = FF_CAL_MAGIC;
    cal.version = FF_CAL_VERSION;
    cal.samples = (uint32_t)n_samples;
    fit_ols(samples, n_samples, 0, &cal.ax, &cal.bx, &cal.tol_x);
    fit_ols(samples, n_samples, 1, &cal.ay, &cal.by, &cal.tol_y);

    double sr_sum = 0.0, sr_sum2 = 0.0;
    for (int i = 0; i < n_samples; i++) {
        sr_sum += samples[i].scale_ratio;
        sr_sum2 += samples[i].scale_ratio * samples[i].scale_ratio;
    }
    double sr_mean = sr_sum / (double)n_samples;
    double sr_var = sr_sum2 / (double)n_samples - sr_mean * sr_mean;
    if (sr_var < 0.0) sr_var = 0.0;
    double sr_rel = (sr_mean > 1e-6) ? (3.5 * sqrt(sr_var) / sr_mean) : 0.25;
    if (sr_rel < 0.18) sr_rel = 0.18;
    if (sr_rel > 0.45) sr_rel = 0.45;
    cal.scale_ratio = (float)sr_mean;
    cal.tol_scale = (float)sr_rel;
    free(samples);

    ensure_parent_dir(cal_path);
    if (ff_parallax_save(cal_path, &cal) != 0) {
        fprintf(stderr, "Failed to save calibration to %s\n", cal_path);
        return 1;
    }

    printf("PHASE 6 done 100%%\n");
    printf("\n--- Calibration Summary ---\n");
    printf("  file        : %s (mode 0600)\n", cal_path);
    printf("  samples     : %d paired RGB+IR frames\n", n_samples);
    printf("  dx model    : %.4f + %.4f * d (tol=%.4f)\n", cal.ax, cal.bx, cal.tol_x);
    printf("  dy model    : %.4f + %.4f * d (tol=%.4f)\n", cal.ay, cal.by, cal.tol_y);
    printf("  scale_ratio : %.4f (rel_tol=%.1f%%)\n", cal.scale_ratio, cal.tol_scale * 100.0f);
    if (save_video && vid_idx > 0) {
        printf("  dev_video   : %d aligned pairs saved to %s\n", vid_idx, clip_dir);
    }
    return 0;
}

/* ---- guided setup: live preview + moving gaze target + self-paced distance ---- */

#define SETUP_PREVIEW_W 200
#define SETUP_PREVIEW_H 240

/* Write a mirrored, face-centred crop as binary PPM (tmp + rename, so readers never see
 * a partial frame). cx/cy/cw are in the source image's pixels. */
static void setup_write_preview(const char *path, const struct ff_frame_pair *fp, int from_rgb,
                                float cx, float cy, float cw) {
    static uint8_t px[SETUP_PREVIEW_W * SETUP_PREVIEW_H * 3];
    uint32_t sw = from_rgb ? fp->rgb_w : fp->ir_w;
    uint32_t sh = from_rgb ? fp->rgb_h : fp->ir_h;
    float ch = cw * ((float)SETUP_PREVIEW_H / (float)SETUP_PREVIEW_W);
    for (int y = 0; y < SETUP_PREVIEW_H; y++) {
        float fy = cy - ch * 0.5f + ch * ((float)y + 0.5f) / (float)SETUP_PREVIEW_H;
        int sy = (int)fy;
        for (int x = 0; x < SETUP_PREVIEW_W; x++) {
            /* Mirror horizontally, like a selfie camera. */
            float fx = cx + cw * 0.5f - cw * ((float)x + 0.5f) / (float)SETUP_PREVIEW_W;
            int sx = (int)fx;
            uint8_t *o = &px[((size_t)y * SETUP_PREVIEW_W + (size_t)x) * 3];
            if (sx < 0 || sy < 0 || (uint32_t)sx >= sw || (uint32_t)sy >= sh) {
                o[0] = o[1] = o[2] = 0;
                continue;
            }
            if (from_rgb) {
                const uint8_t *row = fp->rgb + (size_t)sy * fp->rgb_bytesperline;
                size_t pair = ((size_t)sx & ~(size_t)1) * 2u;
                float Y = row[pair + ((sx & 1) ? 2u : 0u)];
                float U = (float)row[pair + 1] - 128.0f, V = (float)row[pair + 3] - 128.0f;
                float r = Y + 1.402f * V, g = Y - 0.344136f * U - 0.714136f * V, b = Y + 1.772f * U;
                o[0] = (uint8_t)(r < 0 ? 0 : r > 255 ? 255 : r);
                o[1] = (uint8_t)(g < 0 ? 0 : g > 255 ? 255 : g);
                o[2] = (uint8_t)(b < 0 ? 0 : b > 255 ? 255 : b);
            } else {
                uint8_t v = fp->ir[(size_t)sy * fp->ir_bytesperline + (size_t)sx];
                o[0] = o[1] = o[2] = v;
            }
        }
    }
    char tmp[1100];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", SETUP_PREVIEW_W, SETUP_PREVIEW_H);
    size_t ok = fwrite(px, 1, sizeof(px), f);
    if (fclose(f) == 0 && ok == sizeof(px)) (void)rename(tmp, path);
}

static int cmd_setup(const char *store_path, const char *cal_path, double seconds,
                     int save_video, const char *out_dir,
                     const char *det_model, const char *rec_model, const char *preview_path) {
    /* Phases: 0 look at the centre, 1 follow the dot round one slow circle,
     * 2 lean back until the face is small enough, 3 lean in until it is large enough.
     * Phases 2-3 wait for the user (up to 10 s each) instead of running on a timer. */
    static const char *const PHASE_NAMES[4] = { "center", "circle", "lean_back", "lean_in" };
    static const char *const PHASE_PROMPTS[4] = {
        "Look at the dot",
        "Follow the dot with your head",
        "Lean back slowly",
        "Lean in slowly",
    };
    const double CENTER_MS = 2000.0, CENTER_MAX_MS = 6000.0;
    const double CIRCLE_MS = (seconds >= 6.0 && seconds <= 20.0) ? seconds * 1000.0 : 8000.0;
    const double DEPTH_MAX_MS = 10000.0, DEPTH_HOLD_MS = 400.0;
    const float FAR_RATIO = 0.86f, NEAR_RATIO = 1.25f; /* lean back is modest: users are usually seated */

    char rgb[FF_PATH_MAX] = {0}, ir[FF_PATH_MAX] = {0};
    if (ff_v4l2_discover(rgb, sizeof(rgb), ir, sizeof(ir)) != 0) {
        fprintf(stderr, "No IR camera found.\n");
        return 1;
    }
    struct ff_face_pipe *pipe = ff_face_pipe_open(det_model, rec_model, 4, 0);
    if (!pipe) return 1;

    FILE *meta = NULL;
    char clip_dir[512] = "";
    if (save_video) {
        snprintf(clip_dir, sizeof(clip_dir), "%s/calibration/clip_%ld", out_dir, (long)time(NULL));
        char meta_path[560];
        snprintf(meta_path, sizeof(meta_path), "%s/meta.json", clip_dir);
        ensure_parent_dir(meta_path);
        meta = fopen(meta_path, "w");
        if (meta) {
            fputs("{\"label\":\"setup\",\"note\":\"unified enroll + 360 + far_to_near\",\"frames\":[\n", meta);
        }
    }

    struct ff_cam_ring *ring = calloc(1, sizeof(*ring));
    struct ff_frame_pair *pair = calloc(1, sizeof(*pair));
    struct cal_sample *samples = calloc(512, sizeof(*samples));
    if (!ring || !pair || !samples || ff_cam_ring_start(ring, rgb[0] ? rgb : NULL, ir, 20.0) != 0) {
        if (meta) fclose(meta);
        free(samples);
        free(ring);
        free(pair);
        ff_face_pipe_close(pipe);
        return 1;
    }

    struct ff_template_store st;
    memset(&st, 0, sizeof(st));
    printf("Starting guided face setup%s...\n", save_video ? " [recording dev video]" : "");
    fflush(stdout);

    double t0 = ff_now_ms();
    int phase = 0, last_phase = -1;
    double phase_t0 = t0, last_line_ms = 0.0, last_prev_ms = 0.0, reached_since = -1.0;
    double last_enroll_ms = 0.0;
    int prev_n = 0, n_samples = 0, vid_idx = 0, seen_ir_frames = 0, failed = 0;
    float base_ed = 0.0f, base_sum = 0.0f;
    int base_n = 0;
    float pcx = -1.0f, pcy = -1.0f, pcw = -1.0f; /* preview crop, smoothed (source px) */
    int prev_rgb = 0;
    struct ff_face_det ir_dets[4], rgb_dets[4];
    uint8_t crop[112 * 112 * 3], g64[64 * 64];
    float emb[FF_EMB_DIM];

    for (;;) {
        double now = ff_now_ms();
        double pt = now - phase_t0;
        float pct = 0.0f, tx = 0.0f, ty = 0.0f, depth_progress = 0.0f, ratio = 0.0f;

        if (ff_cam_ring_pop(ring, pair, 150) <= 0) {
            if (now - t0 > 60000.0) { failed = 1; break; }
            continue;
        }
        seen_ir_frames++;
        if (seen_ir_frames <= 2 && pair->ir_luma < 35.0) continue;

        int ni = ff_detect_grey(pipe, pair->ir, pair->ir_w, pair->ir_h, pair->ir_bytesperline,
                                0.65f, ir_dets, 4);
        int lit = pair->has_rgb && pair->rgb_luma >= 20.0;
        int nr = 0;
        if (lit) {
            nr = ff_detect_yuyv(pipe, pair->rgb, pair->rgb_w, pair->rgb_h, pair->rgb_bytesperline,
                                0.60f, rgb_dets, 4);
        }
        float ed = ni > 0 ? eye_dist_f(&ir_dets[0]) : 0.0f;
        if (base_ed > 0.0f && ed > 0.0f) ratio = ed / base_ed;

        /* ---- phase logic ---- */
        int capture_now = 0;
        if (phase == 0) {
            if (ed > 0.0f && pt > 600.0) { base_sum += ed; base_n++; }
            pct = (float)(0.10 * fmin(1.0, pt / CENTER_MS));
            if (pt >= CENTER_MS && base_n >= 5) {
                base_ed = base_sum / (float)base_n;
                capture_now = 1;
                phase = 1;
            } else if (pt >= CENTER_MAX_MS) {
                fprintf(stderr, "Setup failed: no face found. Look at the camera and try again.\n");
                failed = 1;
                break;
            }
        } else if (phase == 1) {
            double f = pt / CIRCLE_MS;
            if (f > 1.0) f = 1.0;
            double th = -M_PI / 2.0 + 2.0 * M_PI * f; /* start at the top, go clockwise */
            tx = (float)cos(th);
            ty = (float)sin(th);
            pct = (float)(0.10 + 0.50 * f);
            if (pt - (last_enroll_ms - phase_t0) >= 1900.0) capture_now = 1;
            if (f >= 1.0) { phase = 2; reached_since = -1.0; }
        } else {
            int back = (phase == 2);
            float target = back ? FAR_RATIO : NEAR_RATIO;
            if (ratio > 0.0f) {
                float from = back ? 1.0f : FAR_RATIO;
                depth_progress = (ratio - from) / (target - from);
                if (depth_progress < 0.0f) depth_progress = 0.0f;
                if (depth_progress > 1.0f) depth_progress = 1.0f;
            }
            int there = ratio > 0.0f && (back ? ratio <= target : ratio >= target);
            if (there) { if (reached_since < 0.0) reached_since = now; }
            else reached_since = -1.0;
            pct = (float)((back ? 0.60 : 0.80) + 0.20 * depth_progress);
            int done = (reached_since >= 0.0 && now - reached_since >= DEPTH_HOLD_MS) || pt >= DEPTH_MAX_MS;
            if (done) {
                if (reached_since >= 0.0) capture_now = 1;
                if (back) { phase = 3; reached_since = -1.0; }
                else phase = 4;
            }
        }
        if (phase != last_phase && phase < 4) {
            phase_t0 = (last_phase >= 0) ? now : t0;
            last_phase = phase;
            last_line_ms = 0.0;
        }

        /* ---- progress lines for the KCM ---- */
        if (now - last_line_ms >= 80.0 || phase == 4) {
            int shown = phase < 4 ? phase : 3;
            printf("PHASE %d %s %d%% — %s\n", shown, PHASE_NAMES[shown],
                   (int)(100.0f * (phase == 4 ? 1.0f : pct)), PHASE_PROMPTS[shown]);
            if (shown == 1) printf("TARGET %.3f %.3f\n", tx, ty);
            if (shown >= 2) printf("DEPTH %.3f %.3f %.3f\n", ratio, shown == 2 ? FAR_RATIO : NEAR_RATIO, depth_progress);
            fflush(stdout);
            last_line_ms = now;
        }

        /* ---- live preview: face-centred crop, size fixed once the baseline is known so
         * leaning back/in visibly shrinks/grows the face ---- */
        if (preview_path && now - last_prev_ms >= 66.0) {
            int use_rgb = lit;
            float fx = -1.0f, fy = -1.0f, fw = -1.0f;
            if (use_rgb && nr > 0) {
                fx = rgb_dets[0].x + rgb_dets[0].w * 0.5f; fy = rgb_dets[0].y + rgb_dets[0].h * 0.5f; fw = rgb_dets[0].w;
            } else if (ni > 0) {
                float sx = use_rgb ? (float)pair->rgb_w / (float)pair->ir_w : 1.0f;
                float sy = use_rgb ? (float)pair->rgb_h / (float)pair->ir_h : 1.0f;
                fx = (ir_dets[0].x + ir_dets[0].w * 0.5f) * sx; fy = (ir_dets[0].y + ir_dets[0].h * 0.5f) * sy; fw = ir_dets[0].w * sx;
            }
            if (use_rgb != prev_rgb) { pcx = -1.0f; prev_rgb = use_rgb; }
            uint32_t sw = use_rgb ? pair->rgb_w : pair->ir_w, sh = use_rgb ? pair->rgb_h : pair->ir_h;
            if (pcx < 0.0f) { pcx = (float)sw * 0.5f; pcy = (float)sh * 0.5f; pcw = (float)sw * 0.6f; }
            if (fx >= 0.0f) {
                pcx += 0.35f * (fx - pcx);
                pcy += 0.35f * (fy - pcy);
                if (phase == 0) pcw += 0.35f * (2.6f * fw - pcw); /* lock size after centre phase */
            }
            setup_write_preview(preview_path, pair, use_rgb, pcx, pcy, pcw);
            printf("PREVIEW %d\n", ++prev_n);
            fflush(stdout);
            last_prev_ms = now;
        }

        if (ni <= 0) {
            if (phase >= 4) break;
            continue;
        }

        /* ---- templates: one at the centre, every ~1.9 s round the circle, one at each
         * distance - diverse poses rather than a burst of near-identical frames ---- */
        if (capture_now && st.n_ir < FF_MAX_TEMPLATES) {
            ff_align_grey_112(pair->ir, pair->ir_w, pair->ir_h, pair->ir_bytesperline, ir_dets[0].kps, crop);
            int edim = ff_rec_embed_112(pipe, crop, emb);
            /* Skip a sample that is not the person seen so far, e.g. someone leaning in. */
            int same = edim > 0 && (st.n_ir == 0 ||
                                    ff_templates_best_sim(&st, 1, emb, edim) >= FF_SAME_PERSON_SIM);
            if (same && ff_templates_add(&st, 1, emb, edim) == 0) {
                last_enroll_ms = now;
                if (nr > 0 && st.n_rgb < FF_MAX_TEMPLATES) {
                    ff_align_yuyv_112(pair->rgb, pair->rgb_w, pair->rgb_h, pair->rgb_bytesperline, rgb_dets[0].kps, crop);
                    if (ff_rec_embed_112(pipe, crop, emb) == edim) {
                        (void)ff_templates_add(&st, 0, emb, edim);
                    }
                }
            }
        }

        /* Collect paired RGB+IR stereo parallax samples (all phases; array holds 512). */
        if (nr > 0 && n_samples < 512) {
            float ir_ed = eye_dist_f(&ir_dets[0]);
            float rgb_ed = eye_dist_f(&rgb_dets[0]);
            if (ir_ed >= 8.0f && rgb_ed >= 8.0f) {
                float ir_cx = (ir_dets[0].x + 0.5f * ir_dets[0].w) / (float)pair->ir_w;
                float ir_cy = (ir_dets[0].y + 0.5f * ir_dets[0].h) / (float)pair->ir_h;
                float rgb_cx = (rgb_dets[0].x + 0.5f * rgb_dets[0].w) / (float)pair->rgb_w;
                float rgb_cy = (rgb_dets[0].y + 0.5f * rgb_dets[0].h) / (float)pair->rgb_h;
                float ir_diag = hypotf((float)pair->ir_w, (float)pair->ir_h);
                float rgb_diag = hypotf((float)pair->rgb_w, (float)pair->rgb_h);

                struct cal_sample *cs = &samples[n_samples++];
                cs->d_norm = (double)(ir_ed / (float)pair->ir_w);
                cs->dx = (double)(rgb_cx - ir_cx);
                cs->dy = (double)(rgb_cy - ir_cy);
                cs->scale_ratio = (double)((rgb_ed / rgb_diag) / (ir_ed / ir_diag));

                if (meta) {
                    char ir_file[64], rgb_file[64], full[600];
                    snprintf(ir_file, sizeof(ir_file), "f_%04d_ir.raw", vid_idx);
                    snprintf(rgb_file, sizeof(rgb_file), "f_%04d_rgb.raw", vid_idx);
                    ff_align_grey_112(pair->ir, pair->ir_w, pair->ir_h, pair->ir_bytesperline, ir_dets[0].kps, crop);
                    downsample_64(crop, g64);
                    snprintf(full, sizeof(full), "%s/%s", clip_dir, ir_file);
                    FILE *f = fopen(full, "wb");
                    if (f) { fwrite(g64, 1, sizeof(g64), f); fclose(f); }
                    ff_align_yuyv_112(pair->rgb, pair->rgb_w, pair->rgb_h, pair->rgb_bytesperline, rgb_dets[0].kps, crop);
                    downsample_64(crop, g64);
                    snprintf(full, sizeof(full), "%s/%s", clip_dir, rgb_file);
                    f = fopen(full, "wb");
                    if (f) { fwrite(g64, 1, sizeof(g64), f); fclose(f); }
                    fprintf(meta,
                            "%s{\"ts_ms\":%.2f,\"phase\":\"%s\",\"has_rgb\":1,\"ir_file\":\"%s\",\"rgb_file\":\"%s\","
                            "\"d_norm\":%.4f,\"dx\":%.4f,\"dy\":%.4f,\"scale_ratio\":%.4f}\n",
                            vid_idx ? "," : "", pair->ir_ktime_ms, PHASE_NAMES[phase < 4 ? phase : 3], ir_file, rgb_file,
                            cs->d_norm, cs->dx, cs->dy, cs->scale_ratio);
                    vid_idx++;
                }
            }
        }
        if (phase >= 4) break;
    }
    if (preview_path) (void)unlink(preview_path);
    if (failed) st.n_ir = 0;

    if (meta) {
        fprintf(meta, "]}\n");
        fclose(meta);
    }
    ff_cam_ring_stop(ring);
    free(ring);
    free(pair);
    ff_face_pipe_close(pipe);

    if (st.n_ir < 2) {
        fprintf(stderr, "Setup failed: only %u IR templates captured.\n", st.n_ir);
        free(samples);
        return 1;
    }
    ensure_parent_dir(store_path);
    if (ff_templates_save(store_path, &st) != 0) {
        fprintf(stderr, "Setup failed: could not save templates to %s\n", store_path);
        free(samples);
        return 1;
    }

    if (n_samples >= 10) {
        struct ff_parallax_cal cal;
        memset(&cal, 0, sizeof(cal));
        cal.magic = FF_CAL_MAGIC;
        cal.version = FF_CAL_VERSION;
        cal.samples = (uint32_t)n_samples;
        fit_ols(samples, n_samples, 0, &cal.ax, &cal.bx, &cal.tol_x);
        fit_ols(samples, n_samples, 1, &cal.ay, &cal.by, &cal.tol_y);
        double sr_sum = 0.0, sr_sum2 = 0.0;
        for (int i = 0; i < n_samples; i++) {
            sr_sum += samples[i].scale_ratio;
            sr_sum2 += samples[i].scale_ratio * samples[i].scale_ratio;
        }
        double sr_mean = sr_sum / (double)n_samples;
        double sr_var = sr_sum2 / (double)n_samples - sr_mean * sr_mean;
        if (sr_var < 0.0) sr_var = 0.0;
        double sr_rel = (sr_mean > 1e-6) ? (3.5 * sqrt(sr_var) / sr_mean) : 0.25;
        if (sr_rel < 0.18) sr_rel = 0.18;
        if (sr_rel > 0.45) sr_rel = 0.45;
        cal.scale_ratio = (float)sr_mean;
        cal.tol_scale = (float)sr_rel;
        ensure_parent_dir(cal_path);
        if (ff_parallax_save(cal_path, &cal) != 0) {
            fprintf(stderr, "warning: camera calibration was not usable and was not saved\n");
        }
    }
    free(samples);

    printf("PHASE 6 done 100%%\n");
    printf("\n--- Unified Setup Summary ---\n");
    printf("  templates   : %u IR + %u RGB saved to %s (mode 0600)\n", st.n_ir, st.n_rgb, store_path);
    printf("  calibration : %d paired RGB+IR samples -> %s\n", n_samples, cal_path);
    if (save_video && vid_idx > 0) {
        printf("  dev_video   : %d aligned pairs saved to %s\n", vid_idx, clip_dir);
    }
    return 0;
}

static int cmd_seal_templates(const char *in_path, const char *out_path) {
    if (!ff_tpm_available()) {
        fprintf(stderr, "TPM 2.0 (/dev/tpmrm0) or systemd-creds not available.\n");
        return 1;
    }
    struct ff_template_store *st = calloc(1, sizeof(*st));
    if (!st) return 1;
    if (ff_templates_load(in_path, st) != 0) {
        fprintf(stderr, "Failed to load templates from %s\n", in_path);
        free(st);
        return 1;
    }
    ensure_parent_dir(out_path);
    int rc = ff_tpm_seal_buf(st, sizeof(*st), "fastface-tpl", out_path);
    explicit_bzero(st, sizeof(*st));
    free(st);
    if (rc != 0) {
        fprintf(stderr, "TPM 2.0 sealing failed (check permissions on /dev/tpmrm0).\n");
        return 1;
    }
    printf("Sealed templates to %s (TPM 2.0, mode 0600)\n", out_path);
    return 0;
}

static int cmd_seal_wallet(const char *out_path) {
    if (!ff_tpm_available()) {
        fprintf(stderr, "TPM 2.0 (/dev/tpmrm0) or systemd-creds not available.\n");
        return 1;
    }
    char secret[FF_AUTHTOK_MAX];
    memset(secret, 0, sizeof(secret));

    struct termios oldt, newt;
    int tty = isatty(STDIN_FILENO);
    if (tty) {
        fprintf(stderr, "Enter KWallet passphrase to seal with TPM 2.0: ");
        fflush(stderr);
        if (tcgetattr(STDIN_FILENO, &oldt) == 0) {
            newt = oldt;
            newt.c_lflag &= (tcflag_t)~ECHO;
            (void)tcsetattr(STDIN_FILENO, TCSANOW, &newt);
        }
    }
    if (!fgets(secret, (int)sizeof(secret), stdin)) {
        if (tty) { (void)tcsetattr(STDIN_FILENO, TCSANOW, &oldt); fputc('\n', stderr); }
        fprintf(stderr, "No passphrase read.\n");
        return 1;
    }
    if (tty) {
        (void)tcsetattr(STDIN_FILENO, TCSANOW, &oldt);
        fputc('\n', stderr);
    }
    size_t len = strcspn(secret, "\r\n");
    secret[len] = '\0';
    if (len == 0) {
        fprintf(stderr, "Empty passphrase refused.\n");
        return 1;
    }

    ensure_parent_dir(out_path);
    int rc = ff_tpm_seal_buf(secret, len, "fastface-kwallet", out_path);
    explicit_bzero(secret, sizeof(secret));
    if (rc != 0) {
        fprintf(stderr, "TPM 2.0 sealing failed.\n");
        return 1;
    }
    printf("Sealed KWallet secret to %s (TPM 2.0, mode 0600)\n", out_path);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        print_usage(argv[0]);
        return 1;
    }
    const char *cmd = argv[1];
    if (strcmp(cmd, "discover") == 0) {
        return cmd_discover();
    }
    if (strcmp(cmd, "doctor") == 0) {
        int capture = 0;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--capture") == 0) capture = 1;
            else { print_usage(argv[0]); return 2; }
        }
        return ff_doctor(capture);
    }
    if (strcmp(cmd, "status") == 0) {
        const char *sock = FF_DEFAULT_SOCKET;
        const char *user = getenv("USER");
        if (!user) user = "root";
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) sock = argv[++i];
            else if (strcmp(argv[i], "--user") == 0 && i + 1 < argc) user = argv[++i];
        }
        return cmd_status(sock, user);
    }

    char store_buf[512];
    char cal_buf[512];
    const char *store = default_store_path(store_buf, sizeof(store_buf));
    const char *cal_path = NULL;
    const char *det_model = default_det_model();
    const char *rec_model = default_rec_model();
    int threads = 4;
    int timeout_ms = 2500;
    float sim_thresh = 0.42f;
    double dark_thresh = 20.0;
    int dry_run = 0;
    const char *out_dir = "data";

    if (strcmp(cmd, "enroll") == 0) {
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--store") == 0 && i + 1 < argc) store = argv[++i];
            else if (strcmp(argv[i], "--det-model") == 0 && i + 1 < argc) det_model = argv[++i];
            else if (strcmp(argv[i], "--rec-model") == 0 && i + 1 < argc) rec_model = argv[++i];
            else if (strcmp(argv[i], "--threads") == 0 && i + 1 < argc) threads = atoi(argv[++i]);
            else if (strcmp(argv[i], "--dark-thresh") == 0 && i + 1 < argc) dark_thresh = atof(argv[++i]);
        }
        return cmd_enroll(store, det_model, rec_model, threads, dark_thresh);
    }
    if (strcmp(cmd, "verify") == 0) {
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--dry-run") == 0) dry_run = 1;
            else if (strcmp(argv[i], "--store") == 0 && i + 1 < argc) store = argv[++i];
            else if (strcmp(argv[i], "--cal-file") == 0 && i + 1 < argc) cal_path = argv[++i];
            else if (strcmp(argv[i], "--det-model") == 0 && i + 1 < argc) det_model = argv[++i];
            else if (strcmp(argv[i], "--rec-model") == 0 && i + 1 < argc) rec_model = argv[++i];
            else if (strcmp(argv[i], "--threads") == 0 && i + 1 < argc) threads = atoi(argv[++i]);
            else if (strcmp(argv[i], "--timeout") == 0 && i + 1 < argc) timeout_ms = atoi(argv[++i]);
            else if (strcmp(argv[i], "--sim-thresh") == 0 && i + 1 < argc) sim_thresh = (float)atof(argv[++i]);
            else if (strcmp(argv[i], "--dark-thresh") == 0 && i + 1 < argc) dark_thresh = atof(argv[++i]);
        }
        return cmd_verify(dry_run, store, cal_path, det_model, rec_model, threads, timeout_ms, sim_thresh, dark_thresh);
    }
    if (strcmp(cmd, "setup") == 0) {
        int save_video = 0;
        double secs = 8.0;
        const char *preview = NULL;
        const char *cpath = default_cal_path(cal_buf, sizeof(cal_buf));
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--save-video") == 0) save_video = 1;
            else if (strcmp(argv[i], "--preview") == 0 && i + 1 < argc) preview = argv[++i];
            else if (strcmp(argv[i], "--store") == 0 && i + 1 < argc) store = argv[++i];
            else if (strcmp(argv[i], "--cal-file") == 0 && i + 1 < argc) cpath = argv[++i];
            else if (strcmp(argv[i], "--seconds") == 0 && i + 1 < argc) secs = atof(argv[++i]);
            else if (strcmp(argv[i], "--out-dir") == 0 && i + 1 < argc) out_dir = argv[++i];
            else if (strcmp(argv[i], "--det-model") == 0 && i + 1 < argc) det_model = argv[++i];
            else if (strcmp(argv[i], "--rec-model") == 0 && i + 1 < argc) rec_model = argv[++i];
        }
        return cmd_setup(store, cpath, secs, save_video, out_dir, det_model, rec_model, preview);
    }
    if (strcmp(cmd, "calibrate") == 0) {
        int save_video = 0;
        double secs = 10.0;
        const char *cpath = default_cal_path(cal_buf, sizeof(cal_buf));
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--save-video") == 0) save_video = 1;
            else if (strcmp(argv[i], "--cal-file") == 0 && i + 1 < argc) cpath = argv[++i];
            else if (strcmp(argv[i], "--seconds") == 0 && i + 1 < argc) secs = atof(argv[++i]);
            else if (strcmp(argv[i], "--out-dir") == 0 && i + 1 < argc) out_dir = argv[++i];
            else if (strcmp(argv[i], "--det-model") == 0 && i + 1 < argc) det_model = argv[++i];
        }
        return cmd_calibrate(cpath, secs >= 3.0 ? secs : 10.0, save_video, out_dir, det_model);
    }
    if (strcmp(cmd, "seal-templates") == 0) {
        const char *in_p = store;
        char out_buf[560];
        snprintf(out_buf, sizeof(out_buf), "%s.cred", store);
        const char *out_p = out_buf;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--in") == 0 && i + 1 < argc) in_p = argv[++i];
            else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) out_p = argv[++i];
        }
        return cmd_seal_templates(in_p, out_p);
    }
    if (strcmp(cmd, "seal-wallet") == 0) {
        const char *user = getenv("USER");
        if (!user) user = "root";
        char out_buf[512];
        snprintf(out_buf, sizeof(out_buf), "%s/%s.kwallet.cred", FF_DEFAULT_SECRETS_DIR, user);
        const char *out_p = out_buf;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) out_p = argv[++i];
        }
        return cmd_seal_wallet(out_p);
    }
    if (strcmp(cmd, "record") == 0 && argc >= 4) {
        const char *label = argv[2];
        double secs = atof(argv[3]);
        const char *note = "";
        for (int i = 4; i < argc; i++) {
            if (strcmp(argv[i], "--out-dir") == 0 && i + 1 < argc) out_dir = argv[++i];
            else if (strcmp(argv[i], "--det-model") == 0 && i + 1 < argc) det_model = argv[++i];
            else if (strcmp(argv[i], "--note") == 0 && i + 1 < argc) note = argv[++i];
        }
        return cmd_record(label, secs > 0.2 ? secs : 2.0, note, out_dir, det_model);
    }

    print_usage(argv[0]);
    return 1;
}
