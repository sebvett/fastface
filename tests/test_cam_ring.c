/* Tests of how infrared and colour images are put together, without cameras. */
#include "../src/cam_ring.c"

static int g_pass, g_fail;
static struct ff_cam_ring *g_r;
static struct latest_ir *g_ir;
static struct latest_rgb *g_rgb;
static struct ff_frame_pair *g_fp;

static void check(const char *name, int ok) {
    printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (ok) g_pass++; else g_fail++;
}

static void fresh(int late_pairs) {
    memset(g_r, 0, sizeof(*g_r));
    memset(g_ir, 0, sizeof(*g_ir));
    memset(g_rgb, 0, sizeof(*g_rgb));
    g_r->late_pairs = late_pairs;
    g_r->ir.fd = g_r->rgb.fd = 5;
    g_r->dark_luma_thresh = 20.0;
    pthread_mutex_init(&g_r->mu, NULL);
    pthread_cond_init(&g_r->cv, NULL);
}

static void ir_at(double t) {
    g_ir->valid = 1;
    g_ir->emitted = g_ir->paired = 0;
    g_ir->ktime_ms = t;
    on_ir_frame(g_r, g_ir, g_rgb);
}

static void rgb_at(double t, double luma) {
    g_rgb->valid = 1;
    g_rgb->ktime_ms = t;
    g_rgb->luma = luma;
    on_rgb_frame(g_r, g_ir, g_rgb);
}

/* What comes out next: 0 nothing, 1 infrared only, 2 pair, 3 late pair. */
static int next(void) {
    if (ff_cam_ring_pop(g_r, g_fp, 0) != 1) return 0;
    if (g_fp->has_rgb && fabs(g_fp->rgb_ktime_ms - g_fp->ir_ktime_ms) > FF_SYNC_TOL_MS) return -1;
    return !g_fp->has_rgb ? 1 : g_fp->ir_repeat ? 3 : 2;
}

int main(void) {
    g_r = calloc(1, sizeof(*g_r));
    g_ir = calloc(1, sizeof(*g_ir));
    g_rgb = calloc(1, sizeof(*g_rgb));
    g_fp = calloc(1, sizeof(*g_fp));
    if (!g_r || !g_ir || !g_rgb || !g_fp) return 1;

    fresh(1);
    ir_at(100);
    check("first_infrared_image_at_once", next() == 1);
    uint64_t seq = g_fp->seq;
    rgb_at(100, 90);
    check("its_colour_image_follows", next() == 3 && g_fp->seq == seq + 1);
    rgb_at(100, 90);
    check("only_once", next() == 0);
    ir_at(133);
    check("later_ones_wait_for_colour", next() == 0);
    rgb_at(133, 90);
    check("then_come_as_a_pair", next() == 2);

    fresh(1);
    ir_at(100);
    (void)next();
    rgb_at(133, 90);
    check("other_instant_is_not_paired", next() == 0);

    fresh(1);
    ir_at(100);
    (void)next();
    rgb_at(100, 5);
    check("dark_colour_image_is_not_paired", next() == 0);

    fresh(0);
    ir_at(100);
    (void)next();
    rgb_at(100, 90);
    check("off_unless_asked_for", next() == 0);

    fresh(1);
    g_r->rgb.fd = -1;
    ir_at(100);
    int a = next();
    ir_at(133);
    check("infrared_camera_alone", a == 1 && next() == 1 && !g_fp->ir_repeat);

    printf("\nSummary: %d passed, %d failed\n", g_pass, g_fail);
    free(g_r); free(g_ir); free(g_rgb); free(g_fp);
    return g_fail == 0 ? 0 : 1;
}
