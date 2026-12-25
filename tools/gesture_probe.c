/*
 * gesture_probe: live check of the raised-hand detector on both cameras.
 * Runs face + palm detection on every IR frame (and the paired RGB frame when lit)
 * and prints what ff_hand_raised_beside_face() decides for each.
 *
 *   make build/gesture_probe && ./build/gesture_probe [seconds]
 */
#include "cam_ring.h"
#include "face_pipe.h"
#include "gesture.h"
#include "v4l2_discover.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int best_raised(const struct ff_face_det *face, const struct ff_palm_det *palms, int n,
                       float *best_score) {
    int raised = 0;
    *best_score = 0.0f;
    for (int i = 0; i < n; i++) {
        if (palms[i].score > *best_score) *best_score = palms[i].score;
        if (face && ff_hand_raised_beside_face(face, &palms[i])) raised = 1;
    }
    return raised;
}

int main(int argc, char **argv) {
    double secs = argc > 1 ? atof(argv[1]) : 12.0;
    char rgb[256] = {0}, ir[256] = {0};
    if (ff_v4l2_discover(rgb, sizeof(rgb), ir, sizeof(ir)) != 0 || !ir[0]) {
        fprintf(stderr, "no IR camera found\n");
        return 1;
    }
    struct ff_face_pipe *p = ff_face_pipe_open(NULL, NULL, 4, 0);
    if (!p) return 1;
    const char *palm = getenv("PALM_MODEL");
    if (ff_face_pipe_load_palm(p, palm ? palm : "models/palm_detection_mediapipe_2023feb.onnx", 4) != 0) {
        fprintf(stderr, "palm model failed to load\n");
        return 1;
    }
    struct ff_cam_ring *ring = calloc(1, sizeof(*ring));
    struct ff_frame_pair *fp = calloc(1, sizeof(*fp));
    if (!ring || !fp || ff_cam_ring_start(ring, rgb[0] ? rgb : NULL, ir, 20.0) != 0) {
        fprintf(stderr, "camera start failed\n");
        return 1;
    }
    printf("ir=%s rgb=%s\n", ir, rgb[0] ? rgb : "-");
    printf("   t(s)  face | IR palms best raised | RGB palms best raised | hold\n");

    struct ff_face_det ir_d[FF_MAX_DETS], rgb_d[FF_MAX_DETS];
    struct ff_palm_det ip[FF_MAX_PALMS], rp[FF_MAX_PALMS];
    struct ff_gesture_hold hold = {0};
    ff_gesture_hold_reset(&hold);
    double t0 = ff_now_ms();
    int frames = 0, ir_raised = 0, rgb_raised = 0, rgb_frames = 0, confirmed_at = -1;
    while (ff_now_ms() - t0 < secs * 1000.0) {
        if (ff_cam_ring_pop(ring, fp, 100) <= 0 || !fp->has_ir) continue;
        double now = ff_now_ms();
        int nf = ff_detect_grey(p, fp->ir, fp->ir_w, fp->ir_h, fp->ir_bytesperline, 0.6f, ir_d, FF_MAX_DETS);
        int nip = ff_detect_palm_grey(p, fp->ir, fp->ir_w, fp->ir_h, fp->ir_bytesperline,
                                      0.3f, ip, FF_MAX_PALMS);
        float ibest = 0.0f;
        int ir_ok = best_raised(nf > 0 ? &ir_d[0] : NULL, ip, nip > 0 ? nip : 0, &ibest);

        int lit = fp->has_rgb && fp->rgb_luma >= 20.0;
        int nrf = 0, nrp = 0, rgb_ok = 0;
        float rbest = 0.0f;
        if (lit) {
            nrf = ff_detect_yuyv(p, fp->rgb, fp->rgb_w, fp->rgb_h, fp->rgb_bytesperline, 0.6f, rgb_d, FF_MAX_DETS);
            nrp = ff_detect_palm_yuyv(p, fp->rgb, fp->rgb_w, fp->rgb_h, fp->rgb_bytesperline,
                                      0.3f, rp, FF_MAX_PALMS);
            rgb_ok = best_raised(nrf > 0 ? &rgb_d[0] : NULL, rp, nrp > 0 ? nrp : 0, &rbest);
            rgb_frames++;
        }
        /* Same source choice as the daemon: RGB when lit and a face is found there, else IR. */
        int used = (lit && nrf > 0) ? rgb_ok : ir_ok;
        int done = ff_gesture_hold_update(&hold, now, used);
        frames++;
        const char *dump = getenv("PROBE_DUMP");
        if (dump && frames == 40) {
            char path[512];
            snprintf(path, sizeof(path), "%s/ir.pgm", dump);
            FILE *f = fopen(path, "wb");
            if (f) {
                fprintf(f, "P5 %u %u 255\n", fp->ir_w, fp->ir_h);
                for (uint32_t y = 0; y < fp->ir_h; y++)
                    fwrite(fp->ir + (size_t)y * fp->ir_bytesperline, 1, fp->ir_w, f);
                fclose(f);
            }
            if (fp->has_rgb) {
                snprintf(path, sizeof(path), "%s/rgb.pgm", dump);
                f = fopen(path, "wb");
                if (f) {
                    fprintf(f, "P5 %u %u 255\n", fp->rgb_w, fp->rgb_h);
                    for (uint32_t y = 0; y < fp->rgb_h; y++) {
                        const uint8_t *row = fp->rgb + (size_t)y * fp->rgb_bytesperline;
                        for (uint32_t x = 0; x < fp->rgb_w; x++) fputc(row[2 * x], f);
                    }
                    fclose(f);
                }
            }
            printf("dumped frames (ir mean luma %.1f, rgb luma %.1f)\n", fp->ir_luma, fp->rgb_luma);
        }
        ir_raised += ir_ok;
        rgb_raised += rgb_ok;
        if (done && confirmed_at < 0) confirmed_at = frames;
        printf("%7.2f  %4d | %8d %4.2f %6d | %9d %4.2f %6d | %d%s\n",
               (now - t0) / 1000.0, nf, nip, ibest, ir_ok, nrp, rbest, rgb_ok, hold.frames,
               done ? "  CONFIRMED" : "");
        fflush(stdout);
    }
    ff_cam_ring_stop(ring);
    printf("\nframes=%d  IR raised=%d  RGB raised=%d/%d lit  confirmed_at_frame=%d\n",
           frames, ir_raised, rgb_raised, rgb_frames, confirmed_at);
    ff_face_pipe_close(p);
    return 0;
}
