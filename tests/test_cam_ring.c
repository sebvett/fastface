/* Tests of how infrared and colour images are put together, without cameras. */
#define _GNU_SOURCE
#include <sys/ioctl.h>
static int fake_ioctl(int fd, unsigned long req, void *arg);
#define ioctl fake_ioctl
#include "../src/cam_ring.c"
#undef ioctl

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

/* --- infrared flash --- */
static struct flash_state *g_fs;

static void flash_fresh(void) {
    fresh(1);
    memset(g_fs, 0, sizeof(*g_fs));
}

/* An infrared image: background `bg`, and `face` in the middle. */
static void flash_image(uint32_t seq, double t, int bg, int face) {
    struct latest_ir *n = &g_fs->now;
    memset(n, 0, sizeof(*n));
    n->valid = 1;
    n->w = n->bpl = 64;
    n->h = 48;
    n->bytesused = 64 * 48;
    n->ktime_ms = t;
    memset(n->data, bg, n->bytesused);
    memset(n->data + 64 * 20, face, 64 * 8);
    g_fs->now_seq = seq;
    g_fs->waiting = 1;
    flash_step(g_r, g_fs, g_ir, g_rgb);
}

static void flash_said(uint32_t seq, int lit) { flash_label(g_r, g_fs, seq, lit, g_ir, g_rgb); }

static void flash_tests(void) {
    flash_fresh();
    flash_image(0, 100, 5, 10);
    flash_said(0, 0);
    check("flash_unlit_image_alone_gives_nothing", next() == 0);
    flash_image(1, 168, 30, 95);
    check("flash_waits_to_hear_whether_lit", next() == 0);
    flash_said(1, 1);
    int got = next();
    check("flash_lit_minus_unlit_handed_out", got == 1 && g_fp->ir_ktime_ms == 168 && g_fp->ir[0] == 0 &&
          g_fp->ir[64 * 22] > 60);
    rgb_at(168, 90);
    check("flash_colour_image_joins_lit_one", next() == 3);
    flash_image(2, 236, 5, 10);
    flash_said(2, 0);
    check("flash_lit_image_counts_once", next() == 0);

    /* A screen makes its own picture: as bright unlit as lit, plus the raised black level. */
    flash_fresh();
    flash_image(0, 100, 5, 60);
    flash_said(0, 0);
    flash_image(1, 168, 32, 87);
    flash_said(1, 1);
    check("flash_removes_what_a_screen_shows", next() == 1 && g_fp->ir[64 * 22] == 0);

    flash_fresh();
    flash_said(0, 1);
    flash_image(0, 100, 30, 95);
    flash_said(1, 0);
    flash_image(1, 168, 5, 10);
    check("flash_label_may_come_first_and_lit_too", next() == 1 && g_fp->ir_ktime_ms == 100);

    flash_fresh();
    flash_image(0, 100, 5, 10);
    flash_said(0, 0);
    flash_image(1, 168, 30, 95);
    flash_said(1, -1);
    check("flash_no_guessing_without_a_label", next() == 0);
    flash_image(3, 304, 30, 95);
    flash_said(3, 1);
    check("flash_images_too_far_apart_not_combined", next() == 0);

    flash_fresh();
    int ok = 1;
    for (uint32_t i = 0; i < 60; i++) {
        flash_image(i, 100 + 68.0 * i, i & 1 ? 30 : 5, i & 1 ? 95 : 10);
        flash_said(i, (int)(i & 1));
        ok = ok && next() == (int)(i & 1);
    }
    check("flash_keeps_going", ok);

    /* Real bytes from the camera (seq 24 lit, seq 23 not). */
    static const uint8_t lit[38] = { 0x4d,0xf9,0x82,0xea,0x91,0x41,0,0,0xe9,0x02,0x1c,0x8c, 0x7d,0x9f,0x66,0xac,
        0xee,0xba,0x7f,0xac,0xe8,0x02, 6,0,0,0, 0x10,0,0,0, 1,0,0,0, 0,0,0,0 };
    uint8_t m[76];
    memcpy(m, lit, 38);
    check("meta_lit", meta_lit(m, 38) == 1);
    m[30] = 0;
    check("meta_unlit", meta_lit(m, 38) == 0);
    memcpy(m, lit, 38);
    memcpy(m + 38, lit, 38);
    m[10] = 12;                       /* a first block without items, then a full one */
    memmove(m + 22, m + 38, 38);
    check("meta_in_a_later_block", meta_lit(m, 60) == 1);
    int safe = 1;
    for (size_t n = 0; n < 38; n++) safe = safe && meta_lit(lit, n) == -1;
    memcpy(m, lit, 38);
    m[26] = 0;                        /* item size 0 must not loop */
    safe = safe && meta_lit(m, 38) == -1;
    m[26] = 0xff;
    m[29] = 0xff;
    safe = safe && meta_lit(m, 38) == -1;
    m[10] = 0;
    safe = safe && meta_lit(m, 38) == -1;
    check("meta_damaged_says_nothing", safe);

    uint8_t d[96] = { 9,4,2,0,1,0x0e,1,0,0 };
    uint8_t *x = d + 9;
    x[0] = 27; x[1] = 0x24; x[2] = 6; x[3] = 7;
    memcpy(x + 4, MSXU_GUID, 16);
    x[20] = 6; x[21] = 1; x[22] = 4; x[23] = 2; x[24] = 0xe6; x[25] = 1;
    check("flash_unit_found", find_flash_unit(d, 36, 2) == 7);
    check("flash_unit_only_on_its_interface", find_flash_unit(d, 36, 0) == -1);
    x[24] = 0xc6;
    check("flash_unit_without_the_control", find_flash_unit(d, 36, 2) == -1);
    x[24] = 0xe6;
    x[21] = 0xff;
    int none = find_flash_unit(d, 36, 2) == -1;
    x[21] = 1;
    for (size_t n = 0; n < 36; n++) none = none && find_flash_unit(d, n, 2) == -1;
    d[0] = 0;
    check("flash_unit_damaged_descriptors", none && find_flash_unit(d, 36, 2) == -1);
}

/* A stored frame: the camera's number, when taken, with or without colour. */
static void store(uint32_t frame, double t, int colour) {
    g_ir->valid = 1;
    g_ir->emitted = g_ir->paired = 0;
    g_ir->frame = frame;
    g_ir->ktime_ms = t;
    g_ir->since_ms = t - 68.0;
    g_rgb->valid = 1;
    g_rgb->ktime_ms = t;
    g_rgb->luma = colour ? 90 : 5;
    emit_slot(g_r, g_ir, g_rgb, colour);
}

/* The numbers of the frames handed over for a request at `before`, as one number. */
static int recent(struct ff_frame_pair *o, int n, double before) {
    int k = ff_cam_ring_recent(g_r, o, n, before - 500.0, before, FF_FLASH_STEP), v = 0;
    for (int i = 0; i < k; i++) v = 100 * v + (int)o[i].ir_frame;
    return v;
}

static void recent_tests(void) {
    struct ff_frame_pair *o = calloc(4, sizeof(*o));
    if (!o) abort();
    fresh(1);
    check("recent_nothing_stored", recent(o, 2, 1000) == 0);
    for (uint32_t i = 0; i < 40; i++) store(11 + 2 * i, 100 + 136.0 * i, 1);
    double t = 100 + 136.0 * 39;
    check("recent_newest_two_oldest_first", recent(o, 2, t + 10) == 8789);
    check("recent_only_once", recent(o, 2, t + 10) == 8385 && recent(o, 2, t + 600) == 0);
    check("recent_not_read_again", next() == 0);

    fresh(1);
    for (uint32_t i = 0; i < 5; i++) store(11 + 2 * i, 100 + 136.0 * i, 1);
    check("recent_later_ones_stay", recent(o, 2, 100 + 136.0 * 3 + 50) == 1517 && next() == 2 && g_fp->ir_frame == 19);
    fresh(1);
    for (uint32_t i = 0; i < 5; i++) store(11 + 2 * i, 100 + 136.0 * i, 1);
    check("recent_after_reading_them", next() == 2 && recent(o, 2, 700) == 1719);

    fresh(1);
    store(11, 100, 1); store(13, 236, 1); store(17, 508, 1);
    check("recent_stops_at_a_missing_one", recent(o, 3, 520) == 17);
    fresh(1);
    store(11, 100, 1); store(13, 236, 0); store(15, 372, 1);
    check("recent_one_without_colour_is_missing", recent(o, 3, 380) == 15);
    fresh(1);
    store(11, 100, 1); store(13, 236, 1); store(15, 372, 1); store(17, 508, 1); store(19, 644, 1);
    /* 19, 17 and 15; the unlit half of 13 is 168 ms, too old at 700. */
    check("recent_older_half_counts_for_age", recent(o, 4, 700) == 151719);
    free(o);

    flash_fresh();
    flash_image(6, 100, 5, 10);
    flash_said(6, 0);
    flash_image(7, 168, 30, 95);
    flash_said(7, 1);
    int a = next() == 1 && g_fp->ir_frame == 7 && g_fp->ir_since_ms == 100;
    flash_said(8, 1);
    flash_image(8, 236, 30, 95);
    check("flash_number_and_older_half", a && next() == 0);
    flash_fresh();
    flash_image(7, 168, 30, 95);
    flash_said(7, 1);
    flash_image(8, 236, 5, 10);
    flash_said(8, 0);
    check("flash_older_half_may_be_the_lit_one", next() == 1 && g_fp->ir_frame == 7 && g_fp->ir_since_ms == 168);
}

/* An infrared image and what the camera said about it, with the time it arrived. */
static void flash_arrives(uint32_t seq, double taken, double arrives, int lit) {
    flash_image(seq, taken, lit ? 30 : 5, lit ? 95 : 10);
    g_fs->now.arrive_ms = arrives;
    flash_said(seq, lit);
}

static int colour(double taken, double arrives, int first) {
    g_rgb->first = first;
    g_rgb->arrive_ms = arrives;
    rgb_at(taken, 90);
    if (ff_cam_ring_pop(g_r, g_fp, 0) != 1) return 0;
    return g_fp->has_rgb ? 2 : 1;
}

/* Times as measured on a real start. */
static void start_tests(void) {
    flash_fresh();
    g_r->flash_on = 1;
    flash_arrives(0, 150, 326, 1);
    check("start_one_image_gives_nothing", next() == 0);
    flash_arrives(1, 326, 394, 0);
    check("start_first_two_images_combined", next() == 1 && g_fp->ir_frame == 0 && fabs(g_fp->ir_ktime_ms - 258) < 0.1);
    check("start_oldest_possible_time_is_kept", g_fp->ir_since_ms == 150);
    check("start_first_colour_image_joins", colour(205, 394, 1) == 2 && g_fp->ir_repeat && g_fp->rgb_ktime_ms == 205);
    flash_arrives(2, 394, 462, 1);
    check("start_colour_image_not_used_again", next() == 0);
    check("start_second_pair", colour(393, 530, 0) == 2 && g_fp->ir_frame == 2 && !g_fp->ir_repeat);

    flash_fresh();
    g_r->flash_on = 1;
    flash_arrives(1, 326, 394, 0);     /* the first image was damaged */
    flash_arrives(2, 394, 462, 1);
    check("start_without_the_first_image", next() == 1 && g_fp->ir_frame == 2 && g_fp->ir_since_ms == 326);
    check("start_first_colour_image_only_with_the_first", colour(205, 394, 1) == 0);

    flash_fresh();
    g_r->flash_on = 1;
    flash_arrives(0, 150, 600, 1);     /* stopped for a while: no telling when it was taken */
    flash_arrives(1, 526, 600, 0);
    check("start_first_image_too_far_off", next() == 1 ? g_fp->ir_ktime_ms <= 600 : 1);

    struct v4l2_buffer b = { .sequence = 0, .bytesused = 230400, .flags = V4L2_BUF_FLAG_ERROR };
    int whole = complete_anyway(g_r, &g_r->ir, &b, 230400), other = complete_anyway(g_r, &g_r->rgb, &b, 230400);
    b.bytesused--;
    int cut = complete_anyway(g_r, &g_r->ir, &b, 230400);
    b.bytesused++;
    b.sequence = 1;
    check("start_marked_image_used_if_first_and_complete", whole && !other && !cut &&
          !complete_anyway(g_r, &g_r->ir, &b, 230400));

    static const double off[] = { -12, -5.5, 4, 5.5, 12 };
    int ok = 1;
    for (int i = 0; i < 5; i++) {
        flash_fresh();
        g_r->flash_on = 1;
        flash_arrives(9, 932, 1000, 0);
        flash_arrives(10, 1000, 1068, 1);
        (void)next();
        ok = ok && colour(1000 + off[i], 1136, 0) == 2;
    }
    check("flash_cameras_a_little_apart", ok);
    flash_arrives(11, 1068, 1136, 0);
    flash_arrives(12, 1136, 1204, 1);
    int none = next() == 0 && colour(1170, 1300, 0) == 0;
    check("flash_colour_image_between_two_is_left_out", none);
}

/* --- whole cameras: files stand in for devices, and this for the driver --- */
#define FAKE_BUF (1u << 20)
static struct { uint32_t can, got, w, h, bpl, used; int set, frames, dequeued; double last; } g_cam[1024];
static uint32_t g_can[2], g_used[2], g_ir_bpl;   /* infrared, colour: format, bytes per image */

static int fake_ioctl(int fd, unsigned long req, void *arg) {
    int is_rgb = fd >= 0 && fd < 1024 && lseek(fd, 0, SEEK_END) == 4 * FAKE_BUF + 1;
    struct v4l2_buffer *b = arg;
    if (fd < 0 || fd >= 1024) { errno = EBADF; return -1; }
    if (req == VIDIOC_S_FMT) {
        struct v4l2_pix_format *p = &((struct v4l2_format *)arg)->fmt.pix;
        g_cam[fd].set++;
        p->pixelformat = g_can[is_rgb];               /* drivers offer what they have instead */
        p->bytesperline = is_rgb ? (p->pixelformat == V4L2_PIX_FMT_YUYV ? p->width * 2 : 0) : g_ir_bpl;
        return 0;
    }
    if (req == VIDIOC_REQBUFS || req == VIDIOC_QBUF || req == VIDIOC_STREAMON || req == VIDIOC_STREAMOFF) return 0;
    if (req == VIDIOC_QUERYBUF) {
        b->length = FAKE_BUF;
        b->m.offset = b->index * FAKE_BUF;
        return 0;
    }
    if (req == VIDIOC_DQBUF) {
        if (ff_now_ms() - g_cam[fd].last < 10.0) { errno = EAGAIN; return -1; }
        double now = g_cam[fd].last = ff_now_ms();
        b->index = (uint32_t)(g_cam[fd].dequeued++ % 4);
        b->sequence = (uint32_t)g_cam[fd].dequeued;
        b->bytesused = g_used[is_rgb];
        b->timestamp.tv_sec = (time_t)(now / 1000.0);
        b->timestamp.tv_usec = (suseconds_t)((now - 1000.0 * (double)b->timestamp.tv_sec) * 1000.0);
        return 0;
    }
    errno = EINVAL;
    return -1;
}

/* Start on made-up cameras; `ir` and `rgb` are what they deliver. 1 if a frame came out (in g_fp). */
static int run_cameras(uint32_t ir_fmt, uint32_t ir_bpl, const uint8_t *ir, size_t ir_n,
                       uint32_t rgb_fmt, const uint8_t *rgb, size_t rgb_n, int want_rgb, int *tries) {
    char pi[] = "/tmp/fastface-ir-XXXXXX", pr[] = "/tmp/fastface-rgb-XXXXXX";
    int fi = mkstemp(pi), fr = mkstemp(pr), got = 0;
    if (fi < 0 || fr < 0 || ftruncate(fi, 4 * FAKE_BUF) != 0 || ftruncate(fr, 4 * FAKE_BUF + 1) != 0) return -1;
    for (int i = 0; i < 4; i++) {
        if (pwrite(fi, ir, ir_n, i * (off_t)FAKE_BUF) != (ssize_t)ir_n) return -1;
        if (pwrite(fr, rgb, rgb_n, i * (off_t)FAKE_BUF) != (ssize_t)rgb_n) return -1;
    }
    close(fi);
    close(fr);
    memset(g_cam, 0, sizeof(g_cam));
    g_can[0] = ir_fmt; g_can[1] = rgb_fmt;
    g_used[0] = (uint32_t)ir_n; g_used[1] = (uint32_t)rgb_n;
    g_ir_bpl = ir_bpl;
    memset(g_r, 0, sizeof(*g_r));
    g_r->flash = 1;
    if (ff_cam_ring_start(g_r, pr, pi, 20.0) != 0) got = -2;
    else {
        *tries = g_cam[g_r->ir.fd].set;
        double end = ff_now_ms() + 400.0;
        while (!got && ff_now_ms() < end) {
            got = ff_cam_ring_pop(g_r, g_fp, 50) == 1 && (g_fp->has_rgb || !want_rgb);
        }
        ff_cam_ring_stop(g_r);
    }
    (void)unlink(pi);
    (void)unlink(pr);
    return got;
}

static void camera_tests(void) {
    enum { P = FF_IR_WIDTH * FF_IR_HEIGHT };
    uint8_t *ir = calloc(1, 2 * P), *rgb = malloc(FF_RGB_BYTES);
    int tries = 0;
    if (!ir || !rgb) exit(1);
    memset(rgb, 100, FF_RGB_BYTES);
    memset(ir, 77, P);
    check("grey_and_yuyv_as_before", run_cameras(V4L2_PIX_FMT_GREY, FF_IR_WIDTH, ir, P, V4L2_PIX_FMT_YUYV, rgb, FF_RGB_BYTES, 1, &tries) == 1 &&
          tries == 1 && g_fp->ir[5] == 77 && g_fp->ir_bytesperline == FF_IR_WIDTH && g_fp->rgb[5] == 100 && !g_r->flash_on);
    check("grey_short_images_dropped", run_cameras(V4L2_PIX_FMT_GREY, FF_IR_WIDTH, ir, P - 1, V4L2_PIX_FMT_YUYV, rgb, FF_RGB_BYTES, 0, &tries) == 0);

    memset(ir, 0x50, 2 * P);                       /* 0x5050 in 16 bits */
    int y16 = run_cameras(V4L2_PIX_FMT_Y16, FF_IR_WIDTH * 2, ir, 2 * P, V4L2_PIX_FMT_YUYV, rgb, FF_RGB_BYTES, 1, &tries);
    check("y16_camera", y16 == 1 && tries == 2 && g_fp->ir[P - 1] == 0x50 && g_fp->ir_bytesperline == FF_IR_WIDTH &&
          g_fp->ir_bytesused == P && fabs(g_fp->ir_luma - 0x50) < 0.01 && !g_r->flash_on && g_r->ir.raw_max == 0x5050);
    check("y16_short_images_dropped", run_cameras(V4L2_PIX_FMT_Y16, FF_IR_WIDTH * 2, ir, 2 * P - 1, V4L2_PIX_FMT_YUYV, rgb, FF_RGB_BYTES, 0, &tries) == 0);

    memset(ir, 90, P);
    memset(ir + P, 128, P / 2);
    int nv12 = run_cameras(V4L2_PIX_FMT_NV12, FF_IR_WIDTH, ir, P * 3 / 2, V4L2_PIX_FMT_YUYV, rgb, FF_RGB_BYTES, 1, &tries);
    check("nv12_camera", nv12 == 1 && g_fp->ir[P - 1] == 74 && !g_r->flash_on);
    memset(ir + P, 150, P / 2);
    check("nv12_colour_images_dropped", run_cameras(V4L2_PIX_FMT_NV12, FF_IR_WIDTH, ir, P * 3 / 2, V4L2_PIX_FMT_YUYV, rgb, FF_RGB_BYTES, 0, &tries) == 0);
    check("other_infrared_format_does_not_start",
          run_cameras(V4L2_PIX_FMT_UYVY, FF_IR_WIDTH * 2, ir, 2 * P, V4L2_PIX_FMT_YUYV, rgb, FF_RGB_BYTES, 0, &tries) == -2);
    memset(ir, 77, P);
    check("mjpg_garbage_gives_no_colour", run_cameras(V4L2_PIX_FMT_GREY, FF_IR_WIDTH, ir, P, V4L2_PIX_FMT_MJPEG, rgb, 5000, 1, &tries) == 0);
    free(ir);
    free(rgb);
}

int main(void) {
    g_r = calloc(1, sizeof(*g_r));
    g_ir = calloc(1, sizeof(*g_ir));
    g_rgb = calloc(1, sizeof(*g_rgb));
    g_fp = calloc(1, sizeof(*g_fp));
    g_fs = calloc(1, sizeof(*g_fs));
    if (!g_r || !g_ir || !g_rgb || !g_fp || !g_fs) return 1;
    flash_tests();
    recent_tests();
    start_tests();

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

    camera_tests();

    printf("\nSummary: %d passed, %d failed\n", g_pass, g_fail);
    free(g_r); free(g_ir); free(g_rgb); free(g_fp); free(g_fs);
    return g_fail == 0 ? 0 : 1;
}
