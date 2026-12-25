/* Plays a recording made in flash mode through the daemon's own face check, in real time and as
 * if the cameras had been running for a while when the request came.
 *   early_replay FILE IR RGB LIST [WARM_MS] [STEP_MS]
 * FILE is the remembered face from "flash_check ref"; LIST has a line per image: "ir|rgb <ms>".
 * The first request comes WARM_MS (default 800) into the recording, the next one STEP_MS
 * (default 170) later in it, and so on. EARLY_REPLAY_OFF=1 leaves out the earlier pictures.
 * Images arrive ARRIVE_MS after they were taken, about what the camera takes. */
#define _GNU_SOURCE
#define ff_cam_ring_start real_ring_start
#define ff_cam_ring_stop  real_ring_stop
#include "../src/cam_ring.c"
#undef ff_cam_ring_start
#undef ff_cam_ring_stop
int ff_cam_ring_start(struct ff_cam_ring *r, const char *rgb_path, const char *ir_path, double dark_luma_thresh);
void ff_cam_ring_stop(struct ff_cam_ring *r);
#define main fastfaced_main
#include "../src/fastfaced.c"
#undef main

#define ARRIVE_MS 45.0
#define MAX_IMAGES 1200

static struct image { int ir; long at; double ts; int lit; } g_im[MAX_IMAGES];
static int g_n, g_first_im;
static FILE *g_ir_f, *g_rgb_f;
static double g_zero;          /* the recording's time 0 on the clock */
static struct latest_ir *g_ir;
static struct latest_rgb *g_rgb;
static struct flash_state *g_fs;
static volatile int g_halt;

static void *play(void *arg) {
    struct ff_cam_ring *r = arg;
    uint32_t seq = 0;
    for (int i = 0; i < g_n && !g_halt; i++) {
        const struct image *m = &g_im[i];
        uint32_t frame = m->ir ? seq++ : 0;
        if (i < g_first_im) continue;
        double t = g_zero + m->ts, wait;
        if (m->ir) {
            struct latest_ir *n = &g_fs->now;
            if (fseek(g_ir_f, m->at, SEEK_SET) != 0 || fread(n->data, FF_IR_BYTES, 1, g_ir_f) != 1) break;
            n->valid = 1;
            n->emitted = n->paired = 0;
            n->w = n->bpl = 640; n->h = 360; n->bytesused = FF_IR_BYTES;
            n->luma = compute_luma(V4L2_PIX_FMT_GREY, n->data, FF_IR_BYTES);
        } else {
            if (fseek(g_rgb_f, m->at, SEEK_SET) != 0 || fread(g_rgb->data, FF_RGB_BYTES, 1, g_rgb_f) != 1) break;
            g_rgb->w = 640; g_rgb->h = 480; g_rgb->bpl = 1280; g_rgb->bytesused = FF_RGB_BYTES;
            g_rgb->luma = compute_luma(V4L2_PIX_FMT_YUYV, g_rgb->data, FF_RGB_BYTES);
        }
        while ((wait = t + ARRIVE_MS - ff_now_ms()) > 0.0 && !g_halt) (void)poll(NULL, 0, wait < 10.0 ? (int)wait + 1 : 10);
        if (m->ir) {
            g_fs->now.ktime_ms = g_fs->now.since_ms = t;
            g_fs->now.arrive_ms = ff_now_ms();
            g_fs->now_seq = frame;
            g_fs->waiting = 1;
            flash_label(r, g_fs, frame, m->lit, g_ir, g_rgb);
        } else {
            g_rgb->valid = 1;
            g_rgb->ktime_ms = t;
            g_rgb->arrive_ms = ff_now_ms();
            on_rgb_frame(r, g_ir, g_rgb);
        }
    }
    return NULL;
}

int ff_cam_ring_start(struct ff_cam_ring *r, const char *a, const char *b, double dark) {
    (void)a; (void)b;
    r->flash_on = r->flash;
    r->ir.fd = r->rgb.fd = 0;
    r->dark_luma_thresh = dark;
    pthread_mutex_init(&r->mu, NULL);
    pthread_cond_init(&r->cv, NULL);
    r->t_open_done = ff_now_ms();
    g_halt = 0;
    return pthread_create(&r->cap_thread, NULL, play, r);
}

void ff_cam_ring_stop(struct ff_cam_ring *r) {
    g_halt = 1;
    pthread_mutex_lock(&r->mu);
    r->stop_flag = 1;
    pthread_cond_broadcast(&r->cv);
    pthread_mutex_unlock(&r->mu);
    pthread_join(r->cap_thread, NULL);
}

static int by_ms(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

int main(int argc, char **argv) {
    static struct ff_daemon d;
    char *av[] = { (char *)"early_replay", NULL }, dir[] = "/tmp/fastface-early-XXXXXX", path[128];
    if (argc < 5) { fprintf(stderr, "usage: %s FILE IR RGB LIST [WARM_MS] [STEP_MS]\n", argv[0]); return 2; }
    double warm = argc > 5 ? atof(argv[5]) : 800.0, step = argc > 6 ? atof(argv[6]) : 170.0;
    int off = getenv("EARLY_REPLAY_OFF") != NULL;
    setvbuf(stdout, NULL, _IOLBF, 0);

    static struct ff_template_store t;
    float e[FF_EMB_DIM];
    FILE *f = fopen(argv[1], "rb"), *l = fopen(argv[4], "r");
    g_ir_f = fopen(argv[2], "rb");
    g_rgb_f = fopen(argv[3], "rb");
    g_ir = calloc(1, sizeof(*g_ir));
    g_rgb = calloc(1, sizeof(*g_rgb));
    g_fs = calloc(1, sizeof(*g_fs));
    if (!f || !l || !g_ir_f || !g_rgb_f || !g_ir || !g_rgb || !g_fs || fread(e, sizeof(e), 1, f) != 1) return 1;
    fclose(f);
    if (!mkdtemp(dir) || parse_args(1, av, &d.cfg) != 0) return 1;
    d.cfg.store_dir = d.cfg.devices_dir = dir;
    d.cfg.devices_owner = geteuid();
    d.cfg.flash = 1;
    d.config_flags = FF_FLAG_ALLOW_DARK_IR;
    d.listen_fd = -1;
    (void)ff_templates_add(&t, 1, e, FF_EMB_DIM);
    snprintf(path, sizeof(path), "%s/me.fftpl", dir);
    if (ff_templates_save(path, &t) != 0) return 1;
    d.has_cal = ff_parallax_load(FF_DEFAULT_CAL_PATH, &d.cal) == 0;
    d.pipe = ff_face_pipe_open(NULL, NULL, 4, 0);
    if (!d.pipe) return 1;

    /* Which images were lit is worked out from their brightness. */
    char kind[8];
    double ts, prev = -1.0;
    long nir = 0, nrgb = 0;
    static uint8_t im[FF_IR_BYTES];
    while (g_n < MAX_IMAGES && fscanf(l, "%7s %lf", kind, &ts) == 2) {
        struct image *m = &g_im[g_n++];
        m->ir = kind[0] == 'i';
        m->ts = ts;
        m->at = m->ir ? nir++ * FF_IR_BYTES : nrgb++ * FF_RGB_BYTES;
        if (!m->ir) continue;
        if (fseek(g_ir_f, m->at, SEEK_SET) != 0 || fread(im, sizeof(im), 1, g_ir_f) != 1) { g_n--; break; }
        double now = compute_luma(V4L2_PIX_FMT_GREY, im, sizeof(im));
        m->lit = prev < 0.0 ? -1 : now > prev;
        prev = now;
    }
    fclose(l);

    double ms[256], end = g_im[g_n - 1].ts;
    int in = 0, out = 0, early = 0;
    for (double from = g_im[0].ts; from + warm + 900.0 < end && in + out < 256; from += step) {
        struct ff_warm *w = &d.warm;
        g_first_im = 0;
        while (g_im[g_first_im].ts < from) g_first_im++;
        memset(g_ir, 0, sizeof(*g_ir));
        memset(g_rgb, 0, sizeof(*g_rgb));
        memset(g_fs, 0, sizeof(*g_fs));
        g_zero = ff_now_ms() - from;
        struct ff_cam_ring *r = calloc(1, sizeof(*r));
        if (!r) return 1;
        r->flash = r->late_pairs = 1;
        memset(w, 0, sizeof(*w));
        if (ff_cam_ring_start(r, "", "", d.cfg.dark_thresh) != 0) return 1;
        (void)poll(NULL, 0, (int)warm);

        /* handle_verify with these cameras already taken over */
        struct ff_user_devices dev;
        load_user_devices(&d, "me", &dev);
        struct ff_frame_pair *fp = calloc(1, sizeof(*fp));
        struct look *lk = calloc(1, sizeof(*lk));
        if (!fp || !lk) return 1;
        int sv[2], have = 0, ok = 0;
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return 1;
        struct early_check ec = { .result = "off" };
        double t0 = ff_now_ms(), limit = warm_first_limit(r);
        if (!off) ok = early_check(&d, r, &dev, &t, sv[0], t0, limit, fp, lk, &ec, &have);
        early += ok;
        if (!ok) {
            struct ff_verify_policy vp;
            struct ff_liveness_ctx live;
            ff_vp_init(&vp, d.cfg.sim_thresh, d.cfg.sim_thresh_ir, 1);
            live_reset(&live, &dev);
            if (!have) have = warm_first_frame(r, fp, t0, limit);
            uint64_t seq = 0;
            while (!ok && ff_now_ms() - t0 < 900.0) {
                if (!have && ff_cam_ring_pop(r, fp, 50) != 1) continue;
                have = 0;
                if (!frame_since(fp, t0)) continue;
                int again = fp->ir_repeat && seq != 0 && fp->seq == seq + 1;
                seq = fp->seq;
                if (!look_infrared(&d, fp, &vp, again, lk)) continue;
                look_judge(&d, &dev, &t, fp, again, &vp, &live, lk);
                ok = ff_vp_end_frame(&vp, &lk->lr);
            }
        }
        double took = ff_now_ms() - t0;
        printf("at %5.0f ms: %s after %3.0f ms, stored %d, looked at %d: %s\n", from + warm, ok ? "LET IN  " : "kept out",
               took, ec.stored, ec.looked, ec.result);
        if (ok) ms[in++] = took; else out++;
        ff_cam_ring_stop(r);
        free(r); free(fp); free(lk);
        close(sv[0]); close(sv[1]);
    }
    qsort(ms, (size_t)in, sizeof(*ms), by_ms);
    double sum = 0.0;
    for (int i = 0; i < in; i++) sum += ms[i];
    printf("TOTAL let in %d (%d with earlier pictures), kept out %d", in, early, out);
    if (in) printf("; mean %.0f ms, median %.0f, longest %.0f", sum / in, ms[in / 2], ms[in - 1]);
    printf("\n");
    (void)unlink(path);
    (void)rmdir(dir);
    return 0;
}
