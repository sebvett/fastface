/* Exposure bracketing demo. With both cameras running, the infrared image follows the colour
 * camera's exposure, so this moves the colour camera's exposure compensation (EV) and times
 *   1. how fast the picture follows, and how fast levels can be alternated;
 *   2. time to a live result: automatic only, bracket at once, or find a dim face first.
 * "live [dir]" shows both cameras (infrared left, colour right) and scores each level until
 * every one has had 8 tries with a face in the colour image. With a dir, the frame of each
 * accepted try is saved there, to see afterwards what was accepted.
 * "leak [dir]" shows the same window, switching between both cameras and infrared alone, to see
 * whether a screen's picture reaches infrared while the colour camera is off. Also prints how
 * far the two cameras disagree about the face's position, against the calibration's limits.
 * Otherwise saves no images. Does not check whose face it is. Puts the camera's EV back at the end.
 *   make build/bracket_demo && ./build/bracket_demo [levels]
 * "levels" instead compares settled 0, +3 and +5, for trying a pose that unlocks slowly. */
#include "cam_ring.h"
#include "face_pipe.h"
#include "liveness.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/usb/video.h>
#include <linux/uvcvideo.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <unistd.h>

#define XU_UNIT 5       /* Microsoft camera extension on this laptop's colour camera */
#define XU_EVCOMP 3
#define EV_LEN 11
#define DIM_FACE 60.0f  /* infrared face brightness below which a bracket is wanted */
#define TRY_MS 1500.0
#define DARK 20.0

static volatile sig_atomic_t g_stop;
static void on_signal(int s) { (void)s; g_stop = 1; }

static int ev_query(int fd, uint8_t op, uint8_t data[EV_LEN]) {
    struct uvc_xu_control_query q = { .unit = XU_UNIT, .selector = XU_EVCOMP, .query = op,
                                      .size = EV_LEN, .data = data };
    return ioctl(fd, UVCIOC_CTRL_QUERY, &q);
}

static int ev_set(int fd, int ev) {
    uint8_t d[EV_LEN] = { 0x10 }; /* whole steps */
    int32_t v = ev;
    memcpy(d + 7, &v, 4);
    return ev_query(fd, UVC_SET_CUR, d);
}

/* Live view: grey frames piped to ffplay. */
#define VIEW_W 1280
#define VIEW_H 480
#define PLAYER "ffplay -loglevel error -autoexit -fflags nobuffer -flags low_delay -f rawvideo " \
               "-pixel_format gray -video_size 1280x480 -framerate 60 " \
               "-window_title 'fastface test: infrared | colour' -"
static FILE *g_view;
static struct ff_face_det g_box[2][FF_MAX_DETS]; /* infrared, colour */
static int g_nbox[2], g_accepted;
static uint8_t g_img[VIEW_W * VIEW_H];

static void draw_box(int x0, const struct ff_face_det *f, int thick) {
    int l = (int)f->x, t = (int)f->y, rr = l + (int)f->w, b = t + (int)f->h;
    for (int y = t; y <= b; y++) {
        for (int x = l; x <= rr; x++) {
            if (x < 0 || x >= 640 || y < 0 || y >= VIEW_H) continue;
            if (x - l < thick || rr - x < thick || y - t < thick || b - y < thick)
                g_img[y * VIEW_W + x0 + x] = 255;
        }
    }
}

static void render(const struct ff_frame_pair *fp) {
    memset(g_img, 0, sizeof(g_img));
    for (uint32_t y = 0; y < fp->ir_h && y < VIEW_H; y++)
        for (uint32_t x = 0; x < fp->ir_w && x < 640; x++) {
            /* Brightened for the viewer only. */
            int v = ((int)fp->ir[y * fp->ir_bytesperline + x] - 20) * 4;
            g_img[y * VIEW_W + x] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
        }
    if (fp->has_rgb)
        for (uint32_t y = 0; y < fp->rgb_h && y < VIEW_H; y++)
            for (uint32_t x = 0; x < fp->rgb_w && x < 640; x++)
                g_img[y * VIEW_W + 640 + x] = fp->rgb[y * fp->rgb_bytesperline + 2 * x];
    for (int s = 0; s < 2; s++)
        for (int i = 0; i < g_nbox[s]; i++) draw_box(s * 640, &g_box[s][i], i == 0 ? 3 : 1);
    /* A bar under the infrared picture: the last try was accepted. */
    for (int y = 390; g_accepted && y < 430; y++) memset(g_img + y * VIEW_W, 255, 640);
}

static void set_boxes(int s, const struct ff_face_det *d, int n) {
    g_nbox[s] = n > 0 ? n : 0;
    if (n > 0) memcpy(g_box[s], d, (size_t)n * sizeof(*d));
}

static int next_frame(struct ff_cam_ring *r, struct ff_frame_pair *fp, int ms) {
    int rc = ff_cam_ring_pop(r, fp, ms);
    if (rc == 1 && g_view && (fp->has_rgb || r->rgb.fd < 0)) {
        render(fp);
        if (fwrite(g_img, sizeof(g_img), 1, g_view) != 1 || fflush(g_view) != 0) g_stop = 1; /* closed */
    }
    return rc;
}

static double cpu_ms(void) {
    struct rusage u;
    getrusage(RUSAGE_SELF, &u);
    return (double)(u.ru_utime.tv_sec + u.ru_stime.tv_sec) * 1e3 +
           (double)(u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e3;
}

static void drain(struct ff_cam_ring *r, struct ff_frame_pair *fp, double ms) {
    double end = ff_now_ms() + ms;
    while (!g_stop && ff_now_ms() < end) (void)next_frame(r, fp, 50);
}

/* One change, printed frame by frame. */
static void show_step(struct ff_cam_ring *r, struct ff_frame_pair *fp, int fd, int from, int to) {
    (void)ev_set(fd, from);
    drain(r, fp, 700);
    double t0 = ff_now_ms();
    int rc = ev_set(fd, to);
    printf("  %+d to %+d (%s, call %.1f ms)  ms:infrared/colour ", from, to, rc ? strerror(errno) : "ok",
           ff_now_ms() - t0);
    for (int n = 0; n < 9 && !g_stop;) {
        if (next_frame(r, fp, 100) != 1 || !fp->has_rgb) continue;
        printf(" %.0f:%.0f/%.0f", fp->ir_ktime_ms - t0, fp->ir_luma, fp->rgb_luma);
        n++;
    }
    printf("\n");
}

/* Alternate levels every `hold` frames without waiting for them to show. */
static void show_flick(struct ff_cam_ring *r, struct ff_frame_pair *fp, int fd, int hold) {
    static const int lv[3] = { 0, 3, 5 };
    (void)ev_set(fd, 0);
    drain(r, fp, 700);
    printf("  new level every %d frame%s: colour", hold, hold == 1 ? " " : "s");
    for (int n = 0; n < 24 && !g_stop;) {
        if (next_frame(r, fp, 100) != 1 || !fp->has_rgb) continue;
        if (n % hold == 0) (void)ev_set(fd, lv[(n / hold + 1) % 3]);
        printf(" %.0f", fp->rgb_luma);
        n++;
    }
    printf("\n");
}

struct result {
    double live_ms, asked_ms, shown_ms, detect_ms, cpu;
    int frames, faces, reason, most, rgb_most, rgb_only, rgb_seen;
    float x, y, w;
    float score, first_ir, ir, contrast, texture;
};

/* face_first: ask for the bracket only once a dim face is found. Otherwise ask at once. */
static struct result attempt(struct ff_cam_ring *r, struct ff_frame_pair *fp, struct ff_face_pipe *p,
                             const struct ff_parallax_cal *cal, int fd, int ev, int face_first) {
    struct result o = { .live_ms = -1, .asked_ms = -1, .shown_ms = -1, .first_ir = -1 };
    struct ff_liveness_ctx live;
    static uint8_t crop[112 * 112 * 3];
    static float emb[FF_EMB_DIM];
    ff_liveness_reset(&live);
    if (cal) ff_liveness_set_calibration(&live, cal);

    double cpu0 = cpu_ms(), t0 = ff_now_ms(), base = 0.0;
    int asked = 0, shown = 0;
    if (ev && !face_first) {
        base = fp->rgb_luma; /* settled picture from drain() */
        asked = ev_set(fd, ev) == 0;
        o.asked_ms = 0;
    }
    while (!g_stop && ff_now_ms() - t0 < TRY_MS) {
        if (next_frame(r, fp, 100) != 1 || !fp->has_rgb || fp->ir_ktime_ms < t0) continue;
        o.frames++;
        if (asked && !shown && fp->rgb_luma > base + 6.0) {
            /* Exposure changes must never count as signs of life: start the evidence again. */
            shown = 1;
            o.shown_ms = fp->ir_ktime_ms - t0;
            ff_liveness_reset(&live);
            if (cal) ff_liveness_set_calibration(&live, cal);
        }
        struct ff_face_det di[FF_MAX_DETS], dc[FF_MAX_DETS];
        double a = ff_now_ms();
        int ni = ff_detect_grey(p, fp->ir, fp->ir_w, fp->ir_h, fp->ir_bytesperline, 0.6f, di, FF_MAX_DETS);
        o.detect_ms += ff_now_ms() - a;
        if (ni <= 0) {
            /* Shows that a fake really was in view when infrared saw nothing. */
            int seen = ff_detect_yuyv(p, fp->rgb, fp->rgb_w, fp->rgb_h, fp->rgb_bytesperline, 0.6f, dc, FF_MAX_DETS);
            if (seen > o.rgb_most) o.rgb_most = seen;
            if (seen > 0) o.rgb_only++, o.rgb_seen++;
            set_boxes(0, NULL, 0);
            set_boxes(1, dc, seen);
            continue;
        }
        o.faces++;
        if (ni > o.most) o.most = ni;
        o.x = di[0].x + di[0].w / 2;
        o.y = di[0].y + di[0].h / 2;
        o.w = di[0].w;
        ff_align_grey_112(fp->ir, fp->ir_w, fp->ir_h, fp->ir_bytesperline, di[0].kps, crop);
        (void)ff_rec_embed_112(p, crop, emb); /* for realistic timing only */
        int nc = ff_detect_yuyv(p, fp->rgb, fp->rgb_w, fp->rgb_h, fp->rgb_bytesperline, 0.6f, dc, FF_MAX_DETS);
        if (nc > o.rgb_most) o.rgb_most = nc;
        if (nc > 0) o.rgb_seen++;
        set_boxes(0, di, ni);
        set_boxes(1, dc, nc);
        struct ff_liveness_result lr;
        memset(&lr, 0, sizeof(lr));
        ff_liveness_update(&live, fp->ir_ktime_ms, fp->ir, fp->ir_w, fp->ir_h, fp->ir_bytesperline, &di[0],
                           1, fp->rgb, fp->rgb_w, fp->rgb_h, fp->rgb_bytesperline, nc > 0 ? &dc[0] : NULL, &lr);
        if (o.first_ir < 0) o.first_ir = lr.ir_mean;
        o.ir = lr.ir_mean;
        o.contrast = lr.contrast_score;
        o.texture = lr.texture_score;
        o.score = lr.live_score;
        o.reason = (int)lr.reason;
        if (lr.ready_early_exit) {
            o.live_ms = ff_now_ms() - t0;
            break;
        }
        if (ev && face_first && !asked && lr.ir_mean > 0 && lr.ir_mean < DIM_FACE) {
            base = fp->rgb_luma;
            asked = ev_set(fd, ev) == 0;
            o.asked_ms = ff_now_ms() - t0;
        }
    }
    if (o.frames) o.detect_ms /= o.frames;
    o.cpu = cpu_ms() - cpu0;
    return o;
}

static void save_view(const struct ff_frame_pair *fp, const char *dir, const char *name, int n) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s_%02d.pgm", dir, name, n);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    render(fp);
    fprintf(f, "P5 %d %d 255\n", VIEW_W, VIEW_H);
    fwrite(g_img, sizeof(g_img), 1, f);
    fclose(f);
}

static float eye_dist(const struct ff_face_det *f) {
    return hypotf(f->kps[0][0] - f->kps[1][0], f->kps[0][1] - f->kps[1][1]);
}

/* One spell with or without the colour camera. Returns 1 if a colour face was there for most of it. */
static int leak_phase(struct ff_cam_ring *r, struct ff_frame_pair *fp, struct ff_face_pipe *p,
                      const struct ff_parallax_cal *cal, const char *rgb, const char *ir, int both,
                      const char *dir, int n) {
    r->late_pairs = 1;
    if (ff_cam_ring_start(r, both ? rgb : NULL, ir, DARK) != 0) {
        g_stop = 1;
        return 0;
    }
    struct ff_liveness_ctx live;
    ff_liveness_reset(&live);
    if (cal) ff_liveness_set_calibration(&live, cal);
    set_boxes(0, NULL, 0);
    set_boxes(1, NULL, 0);
    double t0 = ff_now_ms(), settle = both ? 1200.0 : 1800.0;
    int frames = 0, ir_f = 0, rgb_f = 0, pairs = 0, ready = 0;
    float mean = 0, con = 0, x = 0, w = 0, dx = 0, dy = 0, d = 0, resx = 0, resy = 0, scale = 0;
    while (!g_stop && ff_now_ms() - t0 < settle + 1700.0) {
        if (next_frame(r, fp, 100) != 1 || !fp->has_ir || (both && !fp->has_rgb)) continue;
        struct ff_face_det di[FF_MAX_DETS], dc[FF_MAX_DETS];
        int nc = 0, ni = ff_detect_grey(p, fp->ir, fp->ir_w, fp->ir_h, fp->ir_bytesperline, 0.6f, di, FF_MAX_DETS);
        if (both) nc = ff_detect_yuyv(p, fp->rgb, fp->rgb_w, fp->rgb_h, fp->rgb_bytesperline, 0.6f, dc, FF_MAX_DETS);
        set_boxes(0, di, ni);
        set_boxes(1, dc, nc);
        if (ff_now_ms() - t0 < settle) continue;
        frames++;
        rgb_f += nc > 0;
        if (ni <= 0) continue;
        ir_f++;
        struct ff_liveness_result lr;
        memset(&lr, 0, sizeof(lr));
        ff_liveness_update(&live, fp->ir_ktime_ms, fp->ir, fp->ir_w, fp->ir_h, fp->ir_bytesperline, &di[0], both,
                           both ? fp->rgb : NULL, fp->rgb_w, fp->rgb_h, fp->rgb_bytesperline,
                           nc > 0 ? &dc[0] : NULL, &lr);
        ready |= lr.ready_early_exit;
        mean += lr.ir_mean;
        con += lr.ir_contrast;
        x += di[0].x + di[0].w / 2;
        w += di[0].w;
        if (nc > 0 && cal) {
            float ed = eye_dist(&di[0]) / (float)fp->ir_w;
            float ex = (dc[0].x + dc[0].w / 2) / (float)fp->rgb_w - (di[0].x + di[0].w / 2) / (float)fp->ir_w;
            float ey = (dc[0].y + dc[0].h / 2) / (float)fp->rgb_h - (di[0].y + di[0].h / 2) / (float)fp->ir_h;
            float sr = (eye_dist(&dc[0]) / hypotf((float)fp->rgb_w, (float)fp->rgb_h)) /
                       (eye_dist(&di[0]) / hypotf((float)fp->ir_w, (float)fp->ir_h));
            pairs++;
            d += ed;
            dx += ex;
            dy += ey;
            resx += fabsf(ex - (cal->ax + cal->bx * ed));
            resy += fabsf(ey - (cal->ay + cal->by * ed));
            scale += fabsf(sr - cal->scale_ratio) / cal->scale_ratio;
        }
    }
    float k = ir_f ? (float)ir_f : 1.0f, q = pairs ? (float)pairs : 1.0f;
    printf("%-9s frames %2d, colour face %2d, infrared face %2d, live %s, room IR %.0f, face IR %.0f, spread %.1f, "
           "x %.0f, width %.0f",
           both ? "both" : "IR alone", frames, rgb_f, ir_f, ready ? "YES" : "no", fp->ir_luma, (double)(mean / k),
           (double)(con / k), (double)(x / k), (double)(w / k));
    if (pairs)
        printf(" | eyes %.3f dx %+.3f dy %+.3f, off by x %.3f (limit %.3f) y %.3f (limit %.3f) size %.0f%% (limit %.0f%%)",
               (double)(d / q), (double)(dx / q), (double)(dy / q), (double)(resx / q), (double)cal->tol_x,
               (double)(resy / q), (double)cal->tol_y, 100.0 * (double)(scale / q), 100.0 * (double)cal->tol_scale);
    printf("\n");
    if (dir && n < 8 && frames) save_view(fp, dir, both ? "both" : "ir_alone", n);
    ff_cam_ring_stop(r);
    return frames > 0 && rgb_f * 2 >= frames;
}

int main(int argc, char **argv) {
    const char *rgb = "/dev/video1", *ir = "/dev/video3";
    int live_view = argc >= 2 && strcmp(argv[1], "live") == 0;
    int levels = argc == 2 && strcmp(argv[1], "levels") == 0;
    struct sigaction sa = { .sa_handler = on_signal };
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    struct ff_parallax_cal cal;
    int has_cal = ff_parallax_load(FF_DEFAULT_CAL_PATH, &cal) == 0;
    struct ff_face_pipe *p = ff_face_pipe_open(NULL, NULL, 4, 0);
    struct ff_cam_ring *r = calloc(1, sizeof(*r));
    struct ff_frame_pair *fp = calloc(1, sizeof(*fp));
    int fd = open(rgb, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    uint8_t saved[EV_LEN];
    if (!p || !r || !fp || fd < 0 || ev_query(fd, UVC_GET_CUR, saved) != 0) {
        fprintf(stderr, "Cannot load the models or read the camera's exposure compensation.\n");
        return 1;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc >= 2 && strcmp(argv[1], "leak") == 0) {
        double end = ff_now_ms() + 150000.0;
        int good = 0;
        signal(SIGPIPE, SIG_IGN);
        g_view = popen(PLAYER, "w");
        if (!g_view) return 1;
        while (!g_stop && good < 6 && ff_now_ms() < end) {
            const char *dir = argc == 3 ? argv[2] : NULL;
            if (!leak_phase(r, fp, p, has_cal ? &cal : NULL, rgb, ir, 1, dir, good)) continue;
            if (g_stop) break;
            (void)leak_phase(r, fp, p, has_cal ? &cal : NULL, rgb, ir, 0, dir, good);
            good++;
        }
        pclose(g_view);
        ff_face_pipe_close(p);
        close(fd);
        free(fp);
        free(r);
        return 0;
    }
    r->late_pairs = 1;
    if (ff_cam_ring_start(r, rgb, ir, DARK) != 0) return 1;
    printf("Calibration: %s. Letting automatic exposure settle...\n", has_cal ? "loaded" : "none");
    drain(r, fp, 2500);

    if (live_view) {
        static const int lv[3] = { 0, 3, 5 };
        int tries[3] = { 0 }, took[3] = { 0 }, ir_saw[3] = { 0 }, saved_n = 0;
        double end = ff_now_ms() + 170000.0;
        signal(SIGPIPE, SIG_IGN);
        g_view = popen(PLAYER, "w");
        if (!g_view) g_stop = 1;
        for (int i = 0; !g_stop && ff_now_ms() < end; i = (i + 1) % 3) {
            if (tries[0] >= 8 && tries[1] >= 8 && tries[2] >= 8) break;
            (void)ev_set(fd, lv[i]);
            drain(r, fp, 600);
            struct result o = attempt(r, fp, p, has_cal ? &cal : NULL, fd, 0, 0);
            g_accepted = o.live_ms >= 0;
            if (o.frames == 0 || o.rgb_seen * 2 < o.frames) continue; /* no face to judge */
            tries[i]++;
            took[i] += g_accepted;
            ir_saw[i] += o.faces > 0;
            printf("%+d %s after %.0f ms, frames %d, infrared face in %d, colour face in %d, at %.0f,%.0f w%.0f, "
                   "face IR %.0f, contrast %.2f, texture %.2f, score %.3f, %s\n",
                   lv[i], g_accepted ? "ACCEPTED" : "rejected", g_accepted ? o.live_ms : TRY_MS, o.frames, o.faces,
                   o.rgb_seen, (double)o.x, (double)o.y, (double)o.w, (double)o.ir, (double)o.contrast,
                   (double)o.texture, (double)o.score, ff_spoof_reason_str((enum ff_spoof_reason)o.reason));
            if (g_accepted && argc == 3 && saved_n < 12) {
                char path[512];
                snprintf(path, sizeof(path), "%s/accepted_%02d_ev%d.pgm", argv[2], saved_n++, lv[i]);
                FILE *f = fopen(path, "wb");
                if (f) {
                    render(fp);
                    fprintf(f, "P5 %d %d 255\n", VIEW_W, VIEW_H);
                    fwrite(g_img, sizeof(g_img), 1, f);
                    fclose(f);
                }
            }
        }
        for (int i = 0; i < 3; i++)
            printf("level %+d: %d tries with a visible face, infrared saw one in %d, accepted %d\n", lv[i], tries[i],
                   ir_saw[i], took[i]);
        goto done;
    }
    if (levels) {
        static const int lv[3] = { 0, 3, 5 };
        printf("\n%-6s %8s %7s %8s %6s %6s %6s  %s\n", "level", "live ms", "frames", "face IR", "contr", "text", "score",
               "infrared/colour faces, position and width of the one scored, frames with a colour face only");
        for (int rep = 0; rep < 8 && !g_stop; rep++) {
            for (int i = 0; i < 3 && !g_stop; i++) {
                (void)ev_set(fd, lv[i]);
                drain(r, fp, 600);
                struct result o = attempt(r, fp, p, has_cal ? &cal : NULL, fd, 0, 0);
                printf("%+-6d %8.0f %7d %8.0f %6.2f %6.2f %6.3f  %d/%d at %.0f,%.0f w%.0f, %d %s\n", lv[i], o.live_ms, o.frames,
                       (double)o.ir, (double)o.contrast, (double)o.texture, (double)o.score,
                       o.most, o.rgb_most, (double)o.x, (double)o.y, (double)o.w, o.rgb_only,
                       ff_spoof_reason_str((enum ff_spoof_reason)o.reason));
            }
        }
        goto done;
    }

    printf("\nHow fast does one change show?\n");
    show_step(r, fp, fd, 0, 3);
    show_step(r, fp, fd, 0, 5);
    show_step(r, fp, fd, 5, 0);
    printf("\nHow fast can 0, +3 and +5 be alternated?\n");
    for (int h = 1; h <= 4; h++) show_flick(r, fp, fd, h);

    static const struct { const char *name; int ev, face_first; } plan[] = {
        { "automatic only", 0, 0 },
        { "+3 at once", 3, 0 },
        { "+3 face first", 3, 1 },
        { "+5 at once", 5, 0 },
        { "+5 face first", 5, 1 },
    };
    printf("\nTime to a live result (limit %.0f ms), starting from settled automatic exposure\n", TRY_MS);
    printf("%-15s %8s %8s %8s %7s %6s %11s %6s %6s %6s %8s %7s\n", "", "live ms", "asked", "shown",
           "frames", "faces", "face IR", "contr", "text", "score", "find ms", "CPU ms");
    for (int rep = 0; rep < 3 && !g_stop; rep++) {
        for (size_t i = 0; i < sizeof(plan) / sizeof(plan[0]) && !g_stop; i++) {
            (void)ev_set(fd, 0);
            drain(r, fp, 600);
            struct result o = attempt(r, fp, p, has_cal ? &cal : NULL, fd, plan[i].ev, plan[i].face_first);
            printf("%-15s %8.0f %8.0f %8.0f %7d %6d %5.0f>%-5.0f %6.2f %6.2f %6.3f %8.1f %7.0f  %s\n",
                   plan[i].name, o.live_ms, o.asked_ms, o.shown_ms, o.frames, o.faces, (double)o.first_ir,
                   (double)o.ir, (double)o.contrast, (double)o.texture, (double)o.score, o.detect_ms, o.cpu,
                   ff_spoof_reason_str((enum ff_spoof_reason)o.reason));
        }
    }
done:;
    int restored = ev_query(fd, UVC_SET_CUR, saved) == 0;
    printf("\nExposure compensation %s.\n", restored ? "restored" : "NOT restored");
    ff_cam_ring_stop(r);
    if (g_view) pclose(g_view);
    ff_face_pipe_close(p);
    close(fd);
    free(fp);
    free(r);
    return restored ? 0 : 1;
}
