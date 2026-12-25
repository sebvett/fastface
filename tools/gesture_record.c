/*
 * gesture_record: guided recording of raised-hand positives and near-miss negatives,
 * for measuring the gesture rule and building an IR training set.
 *
 *   ./build/gesture_record --condition lit|dark [--out data/gestures] [--secs 6]
 *
 * For each pose it prompts, waits for Enter, counts down, then records. Per frame it
 * saves the full IR image, a half-resolution RGB luma image (for review), and a JSON
 * line with face/palm detections on both cameras and what the gesture rule decided.
 * After each pose it reports whether the daemon's full rule (detector + 450 ms hold)
 * would have approved, on the source the daemon would use and on IR alone.
 *
 * Output (gitignored, stays local - these are images of you):
 *   <out>/<condition>_<epoch>/<pose>/ir.bin       uint8 frames, w*h each (see meta)
 *   <out>/<condition>_<epoch>/<pose>/rgb_y.bin    uint8 frames, (w/2)*(h/2) each
 *   <out>/<condition>_<epoch>/<pose>/meta.jsonl   one header line, then one per frame
 *   <out>/<condition>_<epoch>/summary.tsv
 */
#include "cam_ring.h"
#include "face_pipe.h"
#include "gesture.h"
#include "v4l2_discover.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

struct pose {
    const char *name;
    int positive;
    const char *instruction;
};

static const struct pose POSES[] = {
    { "raise_right",  1, "Raise your RIGHT hand beside your face, open palm to the camera, fingers up. Hold it." },
    { "raise_left",   1, "Raise your LEFT hand beside your face, open palm to the camera, fingers up. Hold it." },
    { "raise_far",    1, "Lean back in your chair, then raise a hand beside your face and hold it." },
    { "raise_close",  1, "Lean in towards the screen, then raise a hand beside your face and hold it." },
    { "raise_tilted", 1, "Raise a hand beside your face, tilted a little (about 30 degrees). Hold it." },
    { "raise_repeat", 1, "Raise and lower a hand beside your face a few times, holding each about a second." },
    { "hands_down",   0, "Look at the screen with your hands on the keyboard or desk." },
    { "head_scratch", 0, "Rest a hand on top of your head or scratch your head, as if puzzled." },
    { "chin_think",   0, "Thinking pose: hand on your chin or cheek." },
    { "face_rub",     0, "Rub your eyes or face with your hand." },
    { "ear_glasses",  0, "Touch your ear, push your hair back, or adjust your glasses." },
    { "drink",        0, "Lift a cup or bottle to your mouth and drink (mime it if needed)." },
    { "phone",        0, "Hold a phone up to your ear or in front of your face." },
    { "wave_past",    0, "Wave a hand across the camera's view without stopping." },
    { "stretch",      0, "Stretch with both arms up above your head." },
    { "point_screen", 0, "Point at something on the screen." },
};
#define N_POSES (sizeof(POSES) / sizeof(POSES[0]))

static int mkdir_p(const char *path) {
    char tmp[1024];
    size_t n = strlen(path);
    if (n == 0 || n >= sizeof(tmp)) return -1;
    memcpy(tmp, path, n + 1);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0700) != 0 && errno != EEXIST) return -1;
            *p = '/';
        }
    }
    return (mkdir(tmp, 0700) != 0 && errno != EEXIST) ? -1 : 0;
}

static void json_face(FILE *f, const char *key, const struct ff_face_det *d, int n) {
    if (n > 0) {
        fprintf(f, ",\"%s\":[%.1f,%.1f,%.1f,%.1f,%.3f]", key, d->x, d->y, d->w, d->h, d->score);
    } else {
        fprintf(f, ",\"%s\":null", key);
    }
}

static void json_palms(FILE *f, const char *key, const struct ff_palm_det *p, int n) {
    fprintf(f, ",\"%s\":[", key);
    for (int i = 0; i < n; i++) {
        fprintf(f, "%s[%.1f,%.1f,%.1f,%.1f,%.3f", i ? "," : "", p[i].x, p[i].y, p[i].w, p[i].h, p[i].score);
        for (int k = 0; k < 7; k++) fprintf(f, ",%.1f,%.1f", p[i].kps[k][0], p[i].kps[k][1]);
        fputc(']', f);
    }
    fputc(']', f);
}

static int any_raised(const struct ff_face_det *face, int nf, const struct ff_palm_det *p, int np) {
    if (nf <= 0) return 0;
    for (int i = 0; i < np; i++) {
        if (ff_hand_raised_beside_face(face, &p[i])) return 1;
    }
    return 0;
}

/* Returns 'r' to record, 's' to skip, 'q' to quit. */
static int wait_key(void) {
    char line[64];
    if (!fgets(line, sizeof(line), stdin)) return 'q';
    if (line[0] == 's' || line[0] == 'S') return 's';
    if (line[0] == 'q' || line[0] == 'Q') return 'q';
    return 'r';
}

int main(int argc, char **argv) {
    const char *condition = "lit";
    const char *out_root = "data/gestures";
    double secs = 6.0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--condition") == 0 && i + 1 < argc) condition = argv[++i];
        else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) out_root = argv[++i];
        else if (strcmp(argv[i], "--secs") == 0 && i + 1 < argc) secs = atof(argv[++i]);
        else {
            fprintf(stderr, "usage: %s --condition lit|dark [--out DIR] [--secs N]\n", argv[0]);
            return 2;
        }
    }
    if (secs < 2.0) secs = 2.0;

    char rgb[256] = {0}, ir[256] = {0};
    if (ff_v4l2_discover(rgb, sizeof(rgb), ir, sizeof(ir)) != 0 || !ir[0]) {
        fprintf(stderr, "no IR camera found\n");
        return 1;
    }
    struct ff_face_pipe *p = ff_face_pipe_open(NULL, NULL, 4, 0);
    if (!p) return 1;
    const char *palm = getenv("PALM_MODEL");
    if (!palm) palm = access(FF_DEFAULT_PALM_MODEL, R_OK) == 0
                          ? FF_DEFAULT_PALM_MODEL : "models/palm_detection_mediapipe_2023feb.onnx";
    if (ff_face_pipe_load_palm(p, palm, 4) != 0) {
        fprintf(stderr, "palm model failed to load (%s)\n", palm);
        return 1;
    }

    char session[512];
    snprintf(session, sizeof(session), "%s/%s_%ld", out_root, condition, (long)time(NULL));
    if (mkdir_p(session) != 0) {
        perror(session);
        return 1;
    }
    char sum_path[600];
    snprintf(sum_path, sizeof(sum_path), "%s/summary.tsv", session);
    FILE *sum = fopen(sum_path, "w");
    if (!sum) {
        perror(sum_path);
        return 1;
    }
    fprintf(sum, "pose\tpositive\tframes\tface_pct\trgb_lit_pct\trule_rgb\trule_ir\tconfirm_daemon\tconfirm_ir_only\tfirst_confirm_s\n");

    struct ff_cam_ring *ring = calloc(1, sizeof(*ring));
    struct ff_frame_pair *fp = calloc(1, sizeof(*fp));
    uint8_t *half = malloc((size_t)FF_RGB_WIDTH * FF_RGB_HEIGHT / 4);
    if (!ring || !fp || !half) return 1;

    printf("\nfastface gesture recorder - condition: %s\nsaving to %s\n", condition, session);
    printf("Each pose records %.0f s. Press Enter to start a pose, 's' + Enter to skip, 'q' + Enter to quit.\n", secs);
    printf("Keep your face in view for every pose.\n");

    struct ff_face_det ir_d[FF_MAX_DETS], rgb_d[FF_MAX_DETS];
    struct ff_palm_det ip[FF_MAX_PALMS], rp[FF_MAX_PALMS];

    for (size_t pi = 0; pi < N_POSES; pi++) {
        const struct pose *ps = &POSES[pi];
        printf("\n[%zu/%zu] %s  (%s)\n    %s\n    Ready? ", pi + 1, N_POSES, ps->name,
               ps->positive ? "SHOULD approve" : "should NOT approve", ps->instruction);
        fflush(stdout);
        int k = wait_key();
        if (k == 'q') break;
        if (k == 's') continue;

        char dir[700];
        snprintf(dir, sizeof(dir), "%s/%s", session, ps->name);
        if (mkdir_p(dir) != 0) { perror(dir); break; }
        char path[800];
        snprintf(path, sizeof(path), "%s/ir.bin", dir);
        FILE *fir = fopen(path, "wb");
        snprintf(path, sizeof(path), "%s/rgb_y.bin", dir);
        FILE *frgb = fopen(path, "wb");
        snprintf(path, sizeof(path), "%s/meta.jsonl", dir);
        FILE *fm = fopen(path, "w");
        if (!fir || !frgb || !fm) { perror("open outputs"); break; }

        if (ff_cam_ring_start(ring, rgb[0] ? rgb : NULL, ir, 20.0) != 0) {
            fprintf(stderr, "camera start failed\n");
            break;
        }
        for (int c = 3; c > 0; c--) {
            printf("%d... ", c);
            fflush(stdout);
            double t = ff_now_ms();
            while (ff_now_ms() - t < 700.0) (void)ff_cam_ring_pop(ring, fp, 50); /* drain, settle exposure */
        }
        printf("RECORDING\n");
        fflush(stdout);

        struct ff_gesture_hold hold_d = {0}, hold_i = {0};
        ff_gesture_hold_reset(&hold_d);
        ff_gesture_hold_reset(&hold_i);
        int frames = 0, faces = 0, lit_n = 0, r_rgb = 0, r_ir = 0, conf_d = 0, conf_i = 0;
        double first_conf = -1.0;
        int header = 0;
        double t0 = ff_now_ms();
        while (ff_now_ms() - t0 < secs * 1000.0) {
            if (ff_cam_ring_pop(ring, fp, 100) <= 0 || !fp->has_ir) continue;
            double now = ff_now_ms();
            int nf = ff_detect_grey(p, fp->ir, fp->ir_w, fp->ir_h, fp->ir_bytesperline, 0.6f, ir_d, FF_MAX_DETS);
            int nip = ff_detect_palm_grey(p, fp->ir, fp->ir_w, fp->ir_h, fp->ir_bytesperline, 0.3f, ip, FF_MAX_PALMS);
            if (nip < 0) nip = 0;
            int lit = fp->has_rgb && fp->rgb_luma >= 20.0;
            int nrf = 0, nrp = 0;
            if (lit) {
                nrf = ff_detect_yuyv(p, fp->rgb, fp->rgb_w, fp->rgb_h, fp->rgb_bytesperline, 0.6f, rgb_d, FF_MAX_DETS);
                nrp = ff_detect_palm_yuyv(p, fp->rgb, fp->rgb_w, fp->rgb_h, fp->rgb_bytesperline, 0.3f, rp, FF_MAX_PALMS);
                if (nrp < 0) nrp = 0;
            }
            int ir_ok = any_raised(&ir_d[0], nf, ip, nip);
            int rgb_ok = lit ? any_raised(&rgb_d[0], nrf, rp, nrp) : 0;
            int used = (lit && nrf > 0) ? rgb_ok : ir_ok; /* daemon's source choice */
            int cd = ff_gesture_hold_update(&hold_d, now, used);
            int ci = ff_gesture_hold_update(&hold_i, now, ir_ok);
            if (cd && !conf_d) first_conf = (now - t0) / 1000.0;
            conf_d |= cd;
            conf_i |= ci;
            frames++;
            faces += (nf > 0);
            lit_n += lit;
            r_rgb += rgb_ok;
            r_ir += ir_ok;

            if (!header) {
                fprintf(fm, "{\"header\":1,\"pose\":\"%s\",\"positive\":%d,\"condition\":\"%s\","
                            "\"ir_w\":%u,\"ir_h\":%u,\"rgb_half_w\":%u,\"rgb_half_h\":%u}\n",
                        ps->name, ps->positive, condition, fp->ir_w, fp->ir_h,
                        (unsigned)FF_RGB_WIDTH / 2, (unsigned)FF_RGB_HEIGHT / 2);
                header = 1;
            }
            for (uint32_t y = 0; y < fp->ir_h; y++) {
                fwrite(fp->ir + (size_t)y * fp->ir_bytesperline, 1, fp->ir_w, fir);
            }
            if (fp->has_rgb && fp->rgb_w == FF_RGB_WIDTH && fp->rgb_h == FF_RGB_HEIGHT) {
                for (uint32_t y = 0; y < FF_RGB_HEIGHT / 2; y++) {
                    const uint8_t *row = fp->rgb + (size_t)(2 * y) * fp->rgb_bytesperline;
                    for (uint32_t x = 0; x < FF_RGB_WIDTH / 2; x++) half[y * (FF_RGB_WIDTH / 2) + x] = row[4 * x];
                }
            } else {
                memset(half, 0, (size_t)FF_RGB_WIDTH * FF_RGB_HEIGHT / 4);
            }
            fwrite(half, 1, (size_t)FF_RGB_WIDTH * FF_RGB_HEIGHT / 4, frgb);

            fprintf(fm, "{\"i\":%d,\"t\":%.3f,\"ir_luma\":%.1f,\"rgb_luma\":%.1f,\"lit\":%d",
                    frames - 1, (now - t0) / 1000.0, fp->ir_luma, fp->rgb_luma, lit);
            json_face(fm, "ir_face", &ir_d[0], nf);
            json_face(fm, "rgb_face", &rgb_d[0], nrf);
            json_palms(fm, "ir_palms", ip, nip);
            json_palms(fm, "rgb_palms", rp, nrp);
            fprintf(fm, ",\"ir_rule\":%d,\"rgb_rule\":%d,\"confirm\":%d}\n", ir_ok, rgb_ok, cd);
        }
        ff_cam_ring_stop(ring);
        fclose(fir);
        fclose(frgb);
        fclose(fm);

        int ok = ps->positive ? conf_d : !conf_d;
        printf("    frames=%d face=%d%% | rule fired RGB %d, IR %d frames | approved: %s (IR alone: %s)  %s\n",
               frames, frames ? 100 * faces / frames : 0, r_rgb, r_ir,
               conf_d ? "YES" : "no", conf_i ? "yes" : "no",
               ok ? "OK" : (ps->positive ? "<- missed" : "<- FALSE APPROVAL"));
        fprintf(sum, "%s\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%.2f\n", ps->name, ps->positive, frames,
                frames ? 100 * faces / frames : 0, frames ? 100 * lit_n / frames : 0,
                r_rgb, r_ir, conf_d, conf_i, first_conf);
        fflush(sum);
    }

    fclose(sum);
    free(half);
    free(fp);
    free(ring);
    ff_face_pipe_close(p);
    printf("\nDone. Summary: %s\n", sum_path);
    return 0;
}
