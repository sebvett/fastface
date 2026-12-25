/* Y16, NV12 and MJPG images turned into GREY and YUYV. Synthetic images only; every input is
 * an exact allocation, so that a sanitizer build sees any byte read outside it. */
#define _GNU_SOURCE
#include "../src/cam_convert.h"

#include <dlfcn.h>
#include <linux/videodev2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass, g_fail, g_skip;
static void check(const char *name, int ok) {
    printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (ok) g_pass++; else g_fail++;
}

/* Convert a copy that is exactly `len` bytes long. */
static const uint8_t *conv(struct ff_conv *c, const uint8_t *data, size_t len) {
    uint8_t *exact = malloc(len ? len : 1);
    if (!exact) abort();
    memcpy(exact, data, len);
    const uint8_t *out = ff_conv_frame(c, exact, len);
    free(exact);
    return out;
}

static void put16(uint8_t *p, unsigned v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }

static void test_y16(void) {
    enum { W = 7, H = 5, BPL = 20 };   /* odd size, padded rows */
    uint8_t in[BPL * H];
    struct ff_conv c;
    memset(in, 0xee, sizeof(in));      /* padding must not show, nor count as too large */
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) put16(in + y * BPL + 2 * x, (unsigned)(y * 100 + x * 4));
    check("y16_init", ff_conv_init(&c, V4L2_PIX_FMT_Y16, W, H, BPL, 10, 1000) == 0 && c.out_len == W * H);
    const uint8_t *o = conv(&c, in, sizeof(in));
    int ok = o != NULL;
    for (int y = 0; ok && y < H; y++) for (int x = 0; x < W; x++) ok = ok && o[y * W + x] == (y * 100 + x * 4) / 4;
    check("y16_10_bits_with_padding", ok && c.raw_max == 424);

    /* The scale must not follow the picture: the same value gives the same brightness. */
    memset(in, 0, sizeof(in));
    put16(in, 400);
    o = conv(&c, in, sizeof(in));
    int dark = o ? o[0] : -1;
    for (int i = 0; i < H; i++) for (int x = 0; x < W; x++) put16(in + i * BPL + 2 * x, 1023);
    put16(in, 400);
    o = conv(&c, in, sizeof(in));
    check("y16_scale_is_fixed", dark == 100 && o && o[0] == 100 && o[1] == 255);
    put16(in + 2, 1024);
    check("y16_more_bits_than_declared_refused", !conv(&c, in, sizeof(in)));
    check("y16_short_refused", !conv(&c, in, sizeof(in) - 1) && !conv(&c, in, 0));
    ff_conv_free(&c);

    check("y16_init_16", ff_conv_init(&c, V4L2_PIX_FMT_Y16, W, H, BPL, 16, 1000) == 0);
    put16(in, 1023);
    o = conv(&c, in, sizeof(in));
    check("y16_unknown_depth_is_dark_not_bright", o && o[0] == 3);
    put16(in, 0xffff);
    o = conv(&c, in, sizeof(in));
    check("y16_16_bits", o && o[0] == 255);
    ff_conv_free(&c);

    check("y16_bad_shapes_refused",
          ff_conv_init(&c, V4L2_PIX_FMT_Y16, W, H, W * 2 - 1, 10, 1000) != 0 &&
          ff_conv_init(&c, V4L2_PIX_FMT_Y16, W, H, 1u << 31, 10, 1000) != 0 &&
          ff_conv_init(&c, V4L2_PIX_FMT_Y16, W, H, BPL, 8, 1000) != 0 &&
          ff_conv_init(&c, V4L2_PIX_FMT_Y16, W, H, BPL, 10, W * H - 1) != 0 &&
          ff_conv_init(&c, V4L2_PIX_FMT_Y16, 0, H, BPL, 10, 1000) != 0 &&
          ff_conv_init(&c, V4L2_PIX_FMT_Y16, 0xffffffffu, 0xffffffffu, BPL, 10, 1000) != 0);
}

static void test_nv12(void) {
    enum { W = 64, H = 48, BPL = 70, LEN = BPL * H * 3 / 2 };
    uint8_t *in = malloc(LEN);
    struct ff_conv c;
    if (!in) abort();
    memset(in, 128, LEN);
    for (int y = 0; y < H; y++) for (int x = 0; x < BPL; x++) in[y * BPL + x] = x < W ? (uint8_t)(y * 5) : 0xee;
    check("nv12_init", ff_conv_init(&c, V4L2_PIX_FMT_NV12, W, H, BPL, 0, 1u << 20) == 0 && c.out_len == W * H);
    const uint8_t *o = conv(&c, in, LEN);
    int ok = o != NULL;
    for (int y = 0; ok && y < H; y++) for (int x = 0; x < W; x++) ok = ok && o[y * W + x] == (y * 5 > 16 ? y * 5 - 16 : 0);
    check("nv12_brightness_with_padding", ok);
    check("nv12_without_all_colour_rows_refused", !conv(&c, in, LEN - 1) && !conv(&c, in, BPL * H));
    for (int y = 10; y < 14; y++) for (int x = 20; x < 40; x += 2) in[BPL * (H + y) + x + 1] = 150; /* skin */
    check("nv12_colour_camera_refused", !conv(&c, in, LEN));
    ff_conv_free(&c);
    check("nv12_bad_shapes_refused",
          ff_conv_init(&c, V4L2_PIX_FMT_NV12, 63, H, BPL, 0, 1u << 20) != 0 &&
          ff_conv_init(&c, V4L2_PIX_FMT_NV12, W, 47, BPL, 0, 1u << 20) != 0 &&
          ff_conv_init(&c, V4L2_PIX_FMT_NV12, W, H, W - 1, 0, 1u << 20) != 0 &&
          ff_conv_init(&c, V4L2_PIX_FMT_NV12, W, H, BPL, 0, W * H - 1) != 0);
    check("other_formats_refused", ff_conv_init(&c, V4L2_PIX_FMT_GREY, W, H, W, 0, 1u << 20) != 0 &&
          ff_conv_init(&c, V4L2_PIX_FMT_YUYV, W, H, W * 2, 0, 1u << 20) != 0);
    free(in);
}

/* The encoder, for making test images. */
static void *(*enc_new)(void);
static int (*enc_rgb)(void *, const unsigned char *, int, int, int, int, unsigned char **, unsigned long *, int, int, int);
static void (*enc_free)(unsigned char *);
static int (*enc_end)(void *);

static uint8_t *jpeg(int w, int h, const uint8_t rgb[3], int samp, int flags, size_t *len) {
    void *e = enc_new();
    uint8_t *px = malloc((size_t)w * (size_t)h * 3), *j = NULL;
    unsigned long n = 0;
    if (!e || !px) abort();
    for (int i = 0; i < w * h; i++) {
        int right = i % w >= w / 2;                  /* left half in the colour, right half grey */
        for (int k = 0; k < 3; k++) px[3 * i + k] = right ? (uint8_t)(i / w) : rgb[k];
    }
    if (enc_rgb(e, px, w, 0, h, 0, &j, &n, samp, 95, flags) != 0) abort();
    free(px);
    (void)enc_end(e);
    uint8_t *copy = malloc(n);
    if (!copy) abort();
    memcpy(copy, j, n);
    enc_free(j);
    *len = n;
    return copy;
}

static int near(int a, int b) { return abs(a - b) <= 3; }

/* Remove the Huffman tables, as many cameras do. */
static size_t strip_tables(uint8_t *j, size_t n) {
    for (size_t i = 2; i + 4 <= n && j[i] == 0xff && j[i + 1] != 0xda;) {
        size_t seg = 2 + ((size_t)j[i + 2] << 8 | j[i + 3]);
        if (j[i + 1] == 0xc4) { memmove(j + i, j + i + seg, n - i - seg); n -= seg; }
        else i += seg;
    }
    return n;
}

static void test_mjpg(void) {
    enum { W = 162, H = 101 };          /* not a multiple of the block size */
    struct ff_conv c;
    void *lib = ff_conv_jpeg_available() ? dlopen("libturbojpeg.so.0", RTLD_NOW) : NULL;
    if (!lib) {
        check("mjpg_without_library_refused", ff_conv_init(&c, V4L2_PIX_FMT_MJPEG, W, H, 0, 0, 1u << 20) != 0);
        printf("[SKIP] mjpg: libturbojpeg.so.0 is not installed\n");
        g_skip++;
        return;
    }
    *(void **)&enc_new = dlsym(lib, "tjInitCompress");
    *(void **)&enc_rgb = dlsym(lib, "tjCompress2");
    *(void **)&enc_free = dlsym(lib, "tjFree");
    *(void **)&enc_end = dlsym(lib, "tjDestroy");
    static const uint8_t red[3] = { 200, 60, 40 };
    /* BT.601, 16..235 / 16..240, as in YUYV */
    const int Y = 16 + (int)((0.299 * 200 + 0.587 * 60 + 0.114 * 40) * 219 / 255);
    const int U = (int)(128 + (40 - 99.58) * 0.564 * 224 / 255), V = (int)(128 + (200 - 99.58) * 0.713 * 224 / 255);
    static const char *const names[] = { "mjpg_444", "mjpg_422", "mjpg_420", "mjpg_grey" };
    check("mjpg_init", ff_conv_init(&c, V4L2_PIX_FMT_MJPEG, W, H, 0, 0, 1u << 20) == 0 && c.out_len == W * H * 2);
    size_t n;
    for (int s = 0; s < 4; s++) {
        uint8_t *j = jpeg(W, H, red, s, 0, &n);
        const uint8_t *o = conv(&c, j, n);
        int ok = o != NULL;
        for (int y = 0; ok && y < H; y++) {
            const uint8_t *p = o + (size_t)y * W * 2 + 40, *q = o + (size_t)y * W * 2 + 2 * 120;
            ok = near(p[0], Y) && near(p[2], Y) && near(p[1], s == 3 ? 128 : U) && near(p[3], s == 3 ? 128 : V) &&
                 near(q[0], 16 + y * 219 / 255) && near(q[1], 128) && near(q[3], 128);
        }
        check(names[s], ok);
        free(j);
    }

    uint8_t *j = jpeg(W, H, red, 1, 0, &n);
    uint8_t *bare = malloc(n);
    if (!bare) abort();
    memcpy(bare, j, n);
    size_t bn = strip_tables(bare, n);
    const uint8_t *o = conv(&c, bare, bn);
    check("mjpg_without_huffman_tables", bn < n && o && near(o[40], Y));
    free(bare);

    int none = 1;
    for (size_t k = 0; k < n - 2; k += k < 700 ? 1 : 37) none = none && !conv(&c, j, k);
    check("mjpg_cut_short_refused", none);
    o = conv(&c, j, n);
    check("mjpg_goes_on_after_a_bad_image", o && near(o[40], Y));

    /* Damage of all kinds: whatever comes out, nothing may crash or read out of bounds. */
    unsigned seed = 1;
    uint8_t *bad = malloc(n);
    if (!bad) abort();
    int decoded = 0;
    for (int i = 0; i < 4000; i++) {
        memcpy(bad, j, n);
        for (int k = 0; k < 1 + i % 5; k++) {
            seed = seed * 1103515245u + 12345u;
            size_t at = (seed >> 8) % (i & 1 ? n : (n < 640 ? n : 640));
            seed = seed * 1103515245u + 12345u;
            bad[at] = (uint8_t)(seed >> 16);
        }
        decoded += conv(&c, bad, n) != NULL;
    }
    printf("       %d of 4000 damaged images still decoded\n", decoded);
    o = conv(&c, j, n);
    check("mjpg_damaged_survived_and_still_works", o && near(o[40], Y));
    free(bad);
    free(j);

    j = jpeg(W + 16, H, red, 1, 0, &n);
    check("mjpg_other_size_refused", !conv(&c, j, n));
    free(j);
    j = jpeg(4000, 4000, red, 2, 0, &n);
    check("mjpg_huge_refused", !conv(&c, j, n));
    free(j);
    j = jpeg(W, H, red, 1, 16384 /* TJFLAG_PROGRESSIVE */, &n);
    check("mjpg_progressive_refused", !conv(&c, j, n));
    free(j);
    uint8_t junk[512];
    memset(junk, 0xff, sizeof(junk));
    check("mjpg_junk_refused", !conv(&c, junk, sizeof(junk)) && !conv(&c, junk, 0) && !conv(&c, (const uint8_t *)"\xff\xd8", 2));
    ff_conv_free(&c);
    check("mjpg_bad_shapes_refused", ff_conv_init(&c, V4L2_PIX_FMT_MJPEG, 161, H, 0, 0, 1u << 20) != 0 &&
          ff_conv_init(&c, V4L2_PIX_FMT_MJPEG, 1280, 720, 0, 0, 640 * 480 * 2) != 0);
    dlclose(lib);
}

int main(void) {
    test_y16();
    test_nv12();
    test_mjpg();
    printf("\nSummary: %d passed, %d failed, %d skipped\n", g_pass, g_fail, g_skip);
    return g_fail == 0 ? 0 : 1;
}
