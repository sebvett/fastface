/*
 * gesture_replay: re-run IR palm detection over a recorded session (gesture_record),
 * comparing raw frames with contrast-stretched ones.
 *
 *   ./build/gesture_replay data/gestures/<session>
 */
#include "face_pipe.h"
#include "gesture.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 640u
#define H 360u

/* Stretch [p2, p98] to [0, 255], then gamma 0.7 to lift dim skin. */
static void stretch(const uint8_t *in, uint8_t *out) {
    uint32_t hist[256] = {0};
    for (size_t i = 0; i < (size_t)W * H; i++) hist[in[i]]++;
    size_t n = (size_t)W * H, acc = 0;
    int lo = 0, hi = 255;
    for (int v = 0; v < 256; v++) { acc += hist[v]; if (acc >= n * 2 / 100) { lo = v; break; } }
    acc = 0;
    for (int v = 255; v >= 0; v--) { acc += hist[v]; if (acc >= n * 2 / 100) { hi = v; break; } }
    if (hi <= lo + 8) hi = lo + 8;
    uint8_t lut[256];
    for (int v = 0; v < 256; v++) {
        float t = (float)(v - lo) / (float)(hi - lo);
        if (t < 0.0f) t = 0.0f;
        if (t > 1.0f) t = 1.0f;
        lut[v] = (uint8_t)lrintf(255.0f * powf(t, 0.7f));
    }
    for (size_t i = 0; i < n; i++) out[i] = lut[in[i]];
}

/* Local mean/std normalisation over a (2r+1)^2 window via integral images. */
static void local_norm(const uint8_t *in, uint8_t *out, int r) {
    static double ii[(W + 1) * (H + 1)], ii2[(W + 1) * (H + 1)];
    for (uint32_t y = 0; y <= H; y++) for (uint32_t x = 0; x <= W; x++) {
        size_t k = (size_t)y * (W + 1) + x;
        if (!x || !y) { ii[k] = ii2[k] = 0; continue; }
        double v = in[(size_t)(y - 1) * W + (x - 1)];
        ii[k] = v + ii[k - 1] + ii[k - (W + 1)] - ii[k - (W + 1) - 1];
        ii2[k] = v * v + ii2[k - 1] + ii2[k - (W + 1)] - ii2[k - (W + 1) - 1];
    }
    for (uint32_t y = 0; y < H; y++) for (uint32_t x = 0; x < W; x++) {
        int x0 = (int)x - r < 0 ? 0 : (int)x - r, x1 = (int)x + r + 1 > (int)W ? (int)W : (int)x + r + 1;
        int y0 = (int)y - r < 0 ? 0 : (int)y - r, y1 = (int)y + r + 1 > (int)H ? (int)H : (int)y + r + 1;
        double n = (double)(x1 - x0) * (y1 - y0);
        #define S(a, X, Y) a[(size_t)(Y) * (W + 1) + (X)]
        double s1 = S(ii, x1, y1) - S(ii, x0, y1) - S(ii, x1, y0) + S(ii, x0, y0);
        double s2 = S(ii2, x1, y1) - S(ii2, x0, y1) - S(ii2, x1, y0) + S(ii2, x0, y0);
        double m = s1 / n, sd = sqrt(fmax(s2 / n - m * m, 16.0));
        double v = 128.0 + 48.0 * ((double)in[(size_t)y * W + x] - m) / sd;
        out[(size_t)y * W + x] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
    }
}

/* Grey -> YUYV with a constant skin-like chroma, so the RGB-trained model sees skin tone. */
static void tint_yuyv(const uint8_t *g, uint8_t *yuyv) {
    for (size_t i = 0; i < (size_t)W * H; i += 2) {
        yuyv[2 * i] = g[i];
        yuyv[2 * i + 1] = 112;      /* U: slightly less blue */
        yuyv[2 * i + 2] = g[i + 1];
        yuyv[2 * i + 3] = 150;      /* V: warmer / redder */
    }
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s SESSION_DIR\n", argv[0]); return 2; }
    struct ff_face_pipe *p = ff_face_pipe_open(NULL, NULL, 4, 0);
    if (!p || ff_face_pipe_load_palm(p, "models/palm_detection_mediapipe_2023feb.onnx", 4) != 0) return 1;
    static const char *poses[] = { "raise_right", "raise_left", "raise_far", "raise_close", "raise_tilted",
                                   "raise_repeat", "hands_down", "head_scratch", "chin_think", "face_rub",
                                   "ear_glasses", "drink", "phone", "wave_past", "stretch", "point_screen" };
    uint8_t *raw = malloc((size_t)W * H), *st = malloc((size_t)W * H);
    struct ff_face_det fd[FF_MAX_DETS];
    struct ff_palm_det pd[FF_MAX_PALMS];
    static const double holds[3] = { 450.0, 600.0, 750.0 };
    printf("IR only (skin tint built in): frames passing rule, and approval time at each hold (gap 150 ms)\n");
    printf("%-13s %6s %6s | %-9s %-9s %-9s\n", "pose", "frames", "rule", "450ms", "600ms", "750ms");
    for (size_t k = 0; k < sizeof(poses) / sizeof(poses[0]); k++) {
        char path[1024], mpath[1024];
        snprintf(path, sizeof(path), "%s/%s/ir.bin", argv[1], poses[k]);
        snprintf(mpath, sizeof(mpath), "%s/%s/meta.jsonl", argv[1], poses[k]);
        FILE *f = fopen(path, "rb"), *m = fopen(mpath, "r");
        if (!f || !m) { if (f) fclose(f); if (m) fclose(m); continue; }
        char line[65536];
        if (!fgets(line, sizeof(line), m)) { fclose(f); fclose(m); continue; } /* header */
        int n = 0, nr = 0;
        double conf[3] = { -1, -1, -1 };
        struct ff_gesture_hold hs[3] = {0};
        for (int h = 0; h < 3; h++) ff_gesture_hold_reset(&hs[h]);
        while (fread(raw, 1, (size_t)W * H, f) == (size_t)W * H && fgets(line, sizeof(line), m)) {
            const char *tp = strstr(line, "\"t\":");
            double t = tp ? strtod(tp + 4, NULL) * 1000.0 : n * 60.0;
            n++;
            int nf = ff_detect_grey(p, raw, W, H, W, 0.6f, fd, FF_MAX_DETS);
            int np = ff_detect_palm_grey(p, raw, W, H, W, 0.6f, pd, FF_MAX_PALMS);
            int ok = 0;
            for (int i = 0; i < np && nf > 0; i++) ok |= ff_hand_raised_beside_face(&fd[0], &pd[i]);
            nr += ok;
            if (getenv("REPLAY_DUMP")) printf("FRAME %s %d %.1f %d\n", poses[k], n - 1, t, ok);
            for (int h = 0; h < 3; h++) {
                /* Mirror gesture.c timing with a per-run hold length. */
                struct ff_gesture_hold *g = &hs[h];
                if (!ok) { if (g->frames > 0 && t - g->last_ms > FF_GESTURE_GAP_MS) ff_gesture_hold_reset(g); continue; }
                if (g->frames == 0 || t - g->last_ms > FF_GESTURE_GAP_MS) { g->start_ms = t; g->frames = 0; }
                g->frames++;
                g->last_ms = t;
                if (conf[h] < 0 && g->frames >= FF_GESTURE_MIN_FRAMES && g->last_ms - g->start_ms >= holds[h]) conf[h] = t / 1000.0;
            }
        }
        fclose(f);
        fclose(m);
        printf("%-13s %6d %6d |", poses[k], n, nr);
        for (int h = 0; h < 3; h++) { if (conf[h] < 0) printf(" %-9s", "-"); else printf(" %-9.2f", conf[h]); }
        printf("\n");
    }
    (void)stretch;
    (void)local_norm;
    (void)tint_yuyv;
    free(raw);
    free(st);
    ff_face_pipe_close(p);
    return 0;
}
