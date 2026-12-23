/*
 * verify_profile: time each stage of fastfaced's verify loop on the live cameras.
 *   ./build/verify_profile [seconds] [threads] [palm:0|1]
 * Env FF_ORT_SPIN=0|1 toggles ONNX Runtime thread spinning.
 */
#include "cam_ring.h"
#include "face_pipe.h"
#include "liveness.h"
#include "v4l2_discover.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { T_POP, T_IRDET, T_REC, T_RGBDET, T_LIVE, T_PALM, T_N };
static const char *TN[T_N] = { "wait for frame", "IR face detect", "align+recognise", "RGB face detect", "liveness", "palm detect" };

int main(int argc, char **argv) {
    double secs = argc > 1 ? atof(argv[1]) : 8.0;
    int threads = argc > 2 ? atoi(argv[2]) : 4;
    int palm = argc > 3 ? atoi(argv[3]) : 1;
    char rgb[256] = {0}, ir[256] = {0};
    if (ff_v4l2_discover(rgb, sizeof(rgb), ir, sizeof(ir)) != 0 || !ir[0]) return 1;
    struct ff_face_pipe *p = ff_face_pipe_open(NULL, NULL, threads, 0);
    if (!p) return 1;
    if (palm && ff_face_pipe_load_palm(p, NULL, threads) != 0 &&
        ff_face_pipe_load_palm(p, "models/palm_detection_mediapipe_2023feb.onnx", threads) != 0) return 1;
    struct ff_liveness_ctx live;
    ff_liveness_reset(&live);
    struct ff_parallax_cal cal;
    if (ff_parallax_load(FF_DEFAULT_CAL_PATH, &cal) == 0) ff_liveness_set_calibration(&live, &cal);

    struct ff_cam_ring *ring = calloc(1, sizeof(*ring));
    struct ff_frame_pair *fp = calloc(1, sizeof(*fp));
    uint8_t crop[112 * 112 * 3];
    float emb[FF_EMB_DIM];
    struct ff_face_det ird[FF_MAX_DETS], rgbd[FF_MAX_DETS];
    struct ff_palm_det pd[FF_MAX_PALMS];
    if (ff_cam_ring_start(ring, rgb[0] ? rgb : NULL, ir, 20.0) != 0) return 1;
    for (double t = ff_now_ms(); ff_now_ms() - t < 600.0;) (void)ff_cam_ring_pop(ring, fp, 50); /* warm up */

    double acc[T_N] = {0};
    int n = 0, faces = 0;
    double t0 = ff_now_ms();
    while (ff_now_ms() - t0 < secs * 1000.0) {
        double a = ff_now_ms();
        if (ff_cam_ring_pop(ring, fp, 100) <= 0 || !fp->has_ir) { acc[T_POP] += ff_now_ms() - a; continue; }
        double b = ff_now_ms(); acc[T_POP] += b - a;
        int nf = ff_detect_grey(p, fp->ir, fp->ir_w, fp->ir_h, fp->ir_bytesperline, 0.6f, ird, FF_MAX_DETS);
        double c = ff_now_ms(); acc[T_IRDET] += c - b;
        n++;
        if (nf <= 0) continue;
        faces++;
        ff_align_grey_112(fp->ir, fp->ir_w, fp->ir_h, fp->ir_bytesperline, ird[0].kps, crop);
        ff_rec_embed_112(p, crop, emb);
        double d = ff_now_ms(); acc[T_REC] += d - c;
        int use_rgb = fp->has_rgb && fp->rgb_luma >= 20.0, nr = 0;
        if (use_rgb) nr = ff_detect_yuyv(p, fp->rgb, fp->rgb_w, fp->rgb_h, fp->rgb_bytesperline, 0.6f, rgbd, FF_MAX_DETS);
        double e = ff_now_ms(); acc[T_RGBDET] += e - d;
        struct ff_liveness_result lr;
        ff_liveness_update(&live, fp->ir_ktime_ms, fp->ir, fp->ir_w, fp->ir_h, fp->ir_bytesperline, &ird[0],
                           use_rgb, use_rgb ? fp->rgb : NULL, fp->rgb_w, fp->rgb_h, fp->rgb_bytesperline,
                           (use_rgb && nr > 0) ? &rgbd[0] : NULL, &lr);
        double f = ff_now_ms(); acc[T_LIVE] += f - e;
        if (palm) {
            if (use_rgb && nr > 0) (void)ff_detect_palm_yuyv(p, fp->rgb, fp->rgb_w, fp->rgb_h, fp->rgb_bytesperline, 0.6f, pd, FF_MAX_PALMS);
            else (void)ff_detect_palm_grey(p, fp->ir, fp->ir_w, fp->ir_h, fp->ir_bytesperline, 0.6f, pd, FF_MAX_PALMS);
        }
        acc[T_PALM] += ff_now_ms() - f;
    }
    double el = ff_now_ms() - t0;
    ff_cam_ring_stop(ring);
    const char *spin = getenv("FF_ORT_SPIN");
    printf("threads=%d palm=%d spin=%s: %d frames in %.1fs = %.1f fps (face in %d)\n",
           threads, palm, spin ? spin : "default", n, el / 1000.0, n * 1000.0 / el, faces);
    for (int i = 0; i < T_N; i++) printf("  %-16s %6.1f ms/frame\n", TN[i], n ? acc[i] / n : 0);
    ff_face_pipe_close(p);
    return 0;
}
