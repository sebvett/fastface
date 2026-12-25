/* Face checks through the real flash pairing, liveness and acceptance rules, without the daemon.
 *   flash_check ref FILE            remember the face in front of the cameras (normal mode)
 *   flash_check live FILE [n] [off] n checks on the cameras; "off" = without the flash
 *   flash_check replay FILE IR RGB LIST [off]   the same on a recording made in flash mode, or
 *                                               with "off" on one made without the flash
 * FLASH_CHECK_WARM=ms lets the cameras run that long before a live check begins, as they do
 * when the screen wakes. FLASH_CHECK_EACH=1 prints every image.
 * FLASH_CHECK_GAP=ms waits between live checks; the camera goes to sleep after 2000.
 * LIST has a line per image: "ir|rgb <ms>". Which images were lit is worked out from their
 * brightness there, since recordings lack the camera's word for it. */
#include "../src/cam_ring.c"
#include "face_pipe.h"
#include "liveness.h"
#include "verify_policy.h"

#define TRY_MS 4000.0

static struct ff_face_pipe *g_p;
static float g_ref[FF_EMB_DIM];
static struct ff_parallax_cal g_cal;
static int g_has_cal;

struct attempt {
    struct ff_liveness_ctx live;
    struct ff_verify_policy vp;
    double t0;
    int images, faces, ready;
    float sim, score;
    enum ff_spoof_reason why;
};

static void begin(struct attempt *a, double t0) {
    memset(a, 0, sizeof(*a));
    ff_liveness_reset(&a->live);
    if (g_has_cal) ff_liveness_set_calibration(&a->live, &g_cal);
    ff_vp_init(&a->vp, 0.42f, 0.42f, 1);
    a->t0 = t0;
}

/* The daemon's loop for one image. Returns 1 when it would let the person in. */
static int look(struct attempt *a, const struct ff_frame_pair *fp) {
    static uint8_t crop[112 * 112 * 3];
    struct ff_face_det di[FF_MAX_DETS], dc[FF_MAX_DETS];
    float emb[FF_EMB_DIM];
    if (!fp->ir_repeat) a->images++;
    int n = ff_detect_grey(g_p, fp->ir, fp->ir_w, fp->ir_h, fp->ir_bytesperline, 0.6f, di, FF_MAX_DETS);
    if (n <= 0) return 0;
    if (!fp->ir_repeat) a->faces++;
    const struct ff_face_det *f = &di[ff_vp_pick_face(&a->vp, di, n, fp->ir_ktime_ms)];
    ff_align_grey_112(fp->ir, fp->ir_w, fp->ir_h, fp->ir_bytesperline, f->kps, crop);
    if (ff_rec_embed_112(g_p, crop, emb) <= 0) return 0;
    float sim = ff_cosine_sim(emb, g_ref, FF_EMB_DIM);
    int lit = fp->has_rgb && fp->rgb_luma >= 20.0, nc = 0;
    if (lit) nc = ff_detect_yuyv(g_p, fp->rgb, fp->rgb_w, fp->rgb_h, fp->rgb_bytesperline, 0.6f, dc, FF_MAX_DETS);
    const struct ff_face_det *c = nc > 0 ? &dc[ff_vp_pick_rgb(f, fp->ir_w, fp->ir_h, dc, nc, fp->rgb_w, fp->rgb_h,
                                                              g_has_cal ? &g_cal : NULL)] : NULL;
    a->vp.repeat = fp->ir_repeat;
    if (ff_vp_begin_frame(&a->vp, fp->ir_ktime_ms, f, sim,
                          lit ? (c ? FF_VP_LIT : FF_VP_LIT_NO_FACE)
                              : (fp->has_rgb || fp->rgb_dark) ? FF_VP_DARK : FF_VP_NO_COLOUR)) {
        ff_liveness_reset(&a->live);
        if (g_has_cal) ff_liveness_set_calibration(&a->live, &g_cal);
    }
    struct ff_liveness_result lr;
    memset(&lr, 0, sizeof(lr));
    ff_liveness_update(&a->live, fp->ir_ktime_ms, fp->ir, fp->ir_w, fp->ir_h, fp->ir_bytesperline, f, lit,
                       lit ? fp->rgb : NULL, fp->rgb_w, fp->rgb_h, fp->rgb_bytesperline, c, &lr);
    a->sim = sim;
    a->score = lr.live_score;
    a->why = lr.reason;
    int in = ff_vp_end_frame(&a->vp, &lr);
    if (getenv("FLASH_CHECK_EACH"))
        printf("    %5.0f ms%s same %.2f colour %s(%.0f) box %.0f,%.0f w%.0f live %.2f contr %.2f text %.2f cross %.2f move %.2f mean %.0f washed out %.0f%% spots %.0f%% %s%s\n",
               fp->ir_arrive_ms - a->t0, fp->ir_repeat ? " again" : "", (double)sim,
               !fp->has_rgb ? "none" : !lit ? "dark" : c ? "face" : "no face", fp->rgb_luma, (double)f->x, (double)f->y,
               (double)f->w, (double)lr.live_score, (double)lr.contrast_score, (double)lr.texture_score,
               (double)lr.cross_spec, (double)lr.motion_score, (double)lr.ir_mean,
               100.0 * (double)lr.ir_glare, 100.0 * (double)lr.ir_spec_peak, ff_spoof_reason_str(lr.reason), in ? " IN" : "");
    return in;
}

static void report(const struct attempt *a, int in, double ms, const char *extra) {
    printf("%s after %4.0f ms, images %2d, with a face %2d, same person %.2f, liveness %.2f (%s)%s\n",
           in ? "LET IN  " : "kept out", ms, a->images, a->faces, (double)a->sim, (double)a->score,
           ff_spoof_reason_str(a->why), extra);
}

static int replay(const char *irp, const char *rgbp, const char *listp, int flash) {
    FILE *fi = fopen(irp, "rb"), *fc = fopen(rgbp, "rb"), *fl = fopen(listp, "r");
    struct ff_cam_ring *r = calloc(1, sizeof(*r));
    struct flash_state *fs = calloc(1, sizeof(*fs));
    struct latest_ir *ir = calloc(1, sizeof(*ir));
    struct latest_rgb *rgb = calloc(1, sizeof(*rgb));
    struct ff_frame_pair *fp = calloc(1, sizeof(*fp));
    if (!fi || !fc || !fl || !r || !fs || !ir || !rgb || !fp) return 1;
    r->late_pairs = 1;
    r->ir.fd = r->rgb.fd = 0;
    r->dark_luma_thresh = 20.0;
    pthread_mutex_init(&r->mu, NULL);
    pthread_cond_init(&r->cv, NULL);
    char kind[8];
    double ts, prev = -1.0, t_in = 0.0;
    uint32_t seq = 0;
    int in = 0, out = 0, total = 0, faces = 0;
    struct attempt a;
    begin(&a, -1.0);
    while (fscanf(fl, "%7s %lf", kind, &ts) == 2) {
        if (kind[0] == 'r') {
            if (fread(rgb->data, FF_RGB_BYTES, 1, fc) != 1) break;
            rgb->valid = 1;
            rgb->w = 640; rgb->h = 480; rgb->bpl = 1280; rgb->bytesused = FF_RGB_BYTES;
            rgb->ktime_ms = rgb->arrive_ms = ts;
            rgb->luma = compute_luma(V4L2_PIX_FMT_YUYV, rgb->data, FF_RGB_BYTES);
            on_rgb_frame(r, ir, rgb);
        } else if (kind[0] == 'i') {
            struct latest_ir *n = flash ? &fs->now : ir;
            if (fread(n->data, FF_IR_BYTES, 1, fi) != 1) break;
            n->valid = 1;
            n->emitted = n->paired = 0;
            n->w = n->bpl = 640; n->h = 360; n->bytesused = FF_IR_BYTES;
            n->ktime_ms = n->arrive_ms = ts;
            n->luma = compute_luma(V4L2_PIX_FMT_GREY, n->data, FF_IR_BYTES);
            if (flash) {
                fs->now_seq = seq;
                fs->waiting = 1;
                double now = n->luma;
                flash_label(r, fs, seq++, prev < 0.0 ? -1 : now > prev, ir, rgb);
                prev = now;
            } else {
                on_ir_frame(r, ir, rgb);
            }
        } else continue;
        while (ff_cam_ring_pop(r, fp, 0) == 1) {
            if (a.t0 < 0.0) begin(&a, fp->ir_ktime_ms);
            int before = a.images, bf = a.faces, ok = look(&a, fp);
            total += a.images - before;
            faces += a.faces - bf;
            if (ok || fp->ir_ktime_ms - a.t0 >= TRY_MS) {
                report(&a, ok, fp->ir_ktime_ms - a.t0, "");
                if (ok) { in++; t_in += fp->ir_ktime_ms - a.t0; } else out++;
                begin(&a, -1.0);
            }
        }
    }
    printf("TOTAL let in %d, kept out %d; infrared images %d, with a face %d; mean time from first image %.0f ms\n",
           in, out, total, faces, in ? t_in / in : 0.0);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s ref|live|replay FILE ...\n", argv[0]);
        return 2;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    g_p = ff_face_pipe_open(NULL, NULL, 4, 0);
    g_has_cal = ff_parallax_load(FF_DEFAULT_CAL_PATH, &g_cal) == 0;
    if (!g_p) return 1;
    int making = strcmp(argv[1], "ref") == 0;
    FILE *f = making ? NULL : fopen(argv[2], "rb");
    if (!making && (!f || fread(g_ref, sizeof(g_ref), 1, f) != 1)) {
        fprintf(stderr, "cannot read the remembered face in %s\n", argv[2]);
        return 1;
    }
    if (f) fclose(f);
    if (strcmp(argv[1], "replay") == 0) return argc >= 6 ? replay(argv[3], argv[4], argv[5], argc == 6) : 2;

    struct ff_cam_ring *r = calloc(1, sizeof(*r));
    struct ff_frame_pair *fp = calloc(1, sizeof(*fp));
    if (!r || !fp) return 1;
    int flash = !making && !(argc > 4 && strcmp(argv[4], "off") == 0), n = argc > 3 ? atoi(argv[3]) : 5;
    if (making) n = 1;
    for (int i = 0; i < n; i++) {
        double t0 = ff_now_ms();
        r->flash = flash;
        r->late_pairs = 1;
        if (ff_cam_ring_start(r, "/dev/video1", "/dev/video3", 20.0) != 0) return 1;
        int on = r->flash_on, in = 0;
        double open_ms = ff_now_ms() - t0, first = -1.0;
        if (getenv("FLASH_CHECK_WARM") && !making) {
            double until = t0 + atof(getenv("FLASH_CHECK_WARM"));
            while (ff_now_ms() < until) (void)ff_cam_ring_pop(r, fp, 20);
            t0 = ff_now_ms();
        }
        struct attempt a;
        begin(&a, t0);
        while (!in && ff_now_ms() - t0 < TRY_MS) {
            if (ff_cam_ring_pop(r, fp, 100) != 1) continue;
            if (!making && fp->ir_ktime_ms < t0) continue; /* only what is seen from now on */
            if (first < 0.0) first = ff_now_ms() - t0;
            if (making) {
                struct ff_face_det d[FF_MAX_DETS];
                static uint8_t crop[112 * 112 * 3];
                if (ff_now_ms() - t0 < 1200.0 ||
                    ff_detect_grey(g_p, fp->ir, 640, 360, fp->ir_bytesperline, 0.8f, d, FF_MAX_DETS) != 1) continue;
                ff_align_grey_112(fp->ir, 640, 360, fp->ir_bytesperline, d[0].kps, crop);
                if (ff_rec_embed_112(g_p, crop, g_ref) <= 0) continue;
                f = fopen(argv[2], "wb");
                in = f && fwrite(g_ref, sizeof(g_ref), 1, f) == 1;
                if (f) fclose(f);
                break;
            }
            in = look(&a, fp);
        }
        double ms = ff_now_ms() - t0;
        char extra[96];
        snprintf(extra, sizeof(extra), ", flash %s, cameras %.0f ms, first image %.0f ms", on ? "on" : "off", open_ms, first);
        if (making) printf("%s\n", in ? "remembered" : "no face seen");
        else report(&a, in, ms, extra);
        ff_cam_ring_stop(r);
        if (getenv("FLASH_CHECK_GAP")) (void)poll(NULL, 0, atoi(getenv("FLASH_CHECK_GAP")));
    }
    return 0;
}
