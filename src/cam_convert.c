#define _GNU_SOURCE
#include "cam_convert.h"

#include <dlfcn.h>
#include <linux/videodev2.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * libturbojpeg is loaded when an MJPG camera is opened, like ONNX Runtime: computers with
 * other cameras neither need it nor pay for it. Unlike plain libjpeg it reports every error
 * as a return value and never ends the process. These functions exist in versions 2 and 3.
 */
#define TJ_LIB            "libturbojpeg.so.0"
#define TJSAMP_444        0
#define TJSAMP_422        1
#define TJSAMP_420        2
#define TJSAMP_GRAY       3
#define TJCS_YCbCr        1
#define TJCS_GRAY         2
#define TJFLAG_STOPONWARNING 8192
#define JPEG_MAX_BYTES    (4u << 20)

static struct {
    void *(*init)(void);
    int   (*header)(void *, const unsigned char *, unsigned long, int *, int *, int *, int *);
    int   (*planes)(void *, const unsigned char *, unsigned long, unsigned char **, int, int *, int, int);
    int   (*destroy)(void *);
    int   ok;
} g_tj;
static pthread_once_t g_tj_once = PTHREAD_ONCE_INIT;
static uint8_t g_luma[256], g_chroma[256];   /* JPEG uses 0..255, YUYV 16..235 and 16..240 */

static void tj_load(void) {
    for (int i = 0; i < 256; i++) {
        g_luma[i] = (uint8_t)(16 + (i * 219 + 127) / 255);
        g_chroma[i] = (uint8_t)(16 + (i * 224 + 127) / 255);
    }
    void *lib = dlopen(TJ_LIB, RTLD_NOW | RTLD_LOCAL);
    if (!lib) return;
    *(void **)&g_tj.init = dlsym(lib, "tjInitDecompress");
    *(void **)&g_tj.header = dlsym(lib, "tjDecompressHeader3");
    *(void **)&g_tj.planes = dlsym(lib, "tjDecompressToYUVPlanes");
    *(void **)&g_tj.destroy = dlsym(lib, "tjDestroy");
    g_tj.ok = g_tj.init && g_tj.header && g_tj.planes && g_tj.destroy;
}

int ff_conv_jpeg_available(void) {
    pthread_once(&g_tj_once, tj_load);
    return g_tj.ok;
}

int ff_conv_supported(uint32_t fourcc) {
    return fourcc == V4L2_PIX_FMT_Y16 || fourcc == V4L2_PIX_FMT_NV12 || fourcc == V4L2_PIX_FMT_MJPEG;
}

/* Room for one decoded plane: rows are written in whole blocks. */
static size_t plane_stride(uint32_t w) { return ((size_t)w + 31u) & ~(size_t)15u; }
static size_t plane_size(uint32_t w, uint32_t h) { return plane_stride(w) * ((size_t)h + 16u); }

int ff_conv_init(struct ff_conv *c, uint32_t fourcc, uint32_t w, uint32_t h, uint32_t bpl,
                 int bits, size_t cap) {
    memset(c, 0, sizeof(*c));
    if (!ff_conv_supported(fourcc) || w == 0 || h == 0 || w > 4096 || h > 4096) return -1;
    uint32_t bpp = fourcc == V4L2_PIX_FMT_MJPEG ? 2 : 1;
    size_t out_len = (size_t)w * h * bpp;
    if (out_len > cap) return -1;
    if (fourcc == V4L2_PIX_FMT_Y16) {
        if (bpl < w * 2 || bpl > w * 2 + 4096u) return -1;
        if (bits != 10 && bits != 12 && bits != 14 && bits != 16) return -1;
    } else if (fourcc == V4L2_PIX_FMT_NV12) {
        if ((w | h) & 1u || bpl < w || bpl > w + 4096u) return -1;
    } else {
        if (w & 1u) return -1;           /* YUYV holds pixels in pairs */
        if (!ff_conv_jpeg_available()) {
            fprintf(stderr, "MJPG camera: " TJ_LIB " is not installed\n");
            return -1;
        }
        c->jpeg = g_tj.init();
        c->planes = malloc(3 * plane_size(w, h));
        if (!c->jpeg || !c->planes) { ff_conv_free(c); return -1; }
    }
    c->out = malloc(out_len);
    if (!c->out) { ff_conv_free(c); return -1; }
    c->fourcc = fourcc;
    c->w = w;
    c->h = h;
    c->bpl = bpl;
    c->bits = bits;
    c->out_len = out_len;
    return 0;
}

void ff_conv_free(struct ff_conv *c) {
    if (c->jpeg) g_tj.destroy(c->jpeg);
    free(c->planes);
    free(c->out);
    memset(c, 0, sizeof(*c));
}

/* A value above the declared number of bits means the declaration is wrong and every picture
 * would come out too bright: refuse it. */
static int y16_to_grey(struct ff_conv *c, const uint8_t *data, size_t len) {
    if (len < (size_t)c->bpl * c->h) return -1;
    int shift = c->bits - 8;
    unsigned max = 0;
    for (uint32_t y = 0; y < c->h; y++) {
        const uint8_t *s = data + (size_t)y * c->bpl;
        uint8_t *d = c->out + (size_t)y * c->w;
        for (uint32_t x = 0; x < c->w; x++) {
            unsigned v = (unsigned)s[2 * x] | (unsigned)s[2 * x + 1] << 8;
            if (v > max) max = v;
            d[x] = (uint8_t)(v >> shift);
        }
    }
    if (max > c->raw_max) c->raw_max = max;
    return max >> c->bits ? -1 : 0;
}

/* Infrared has no colour. A colour camera taken for an infrared one would make every liveness
 * check on infrared worthless, so an image with colour in it is refused.
 * Black is 16 by convention, but not every camera keeps to it. Taking 16 off and not
 * stretching the rest is never too bright either way. */
static int nv12_to_grey(struct ff_conv *c, const uint8_t *data, size_t len) {
    size_t luma = (size_t)c->bpl * c->h;
    if (len < luma + (size_t)c->bpl * (c->h / 2)) return -1;
    unsigned coloured = 0, n = 0;
    for (uint32_t y = 0; y < c->h / 2; y += 2) {
        const uint8_t *s = data + luma + (size_t)y * c->bpl;
        for (uint32_t x = 0; x < c->w; x += 2, n++) {
            coloured += abs((int)s[x] - 128) > 4 || abs((int)s[x + 1] - 128) > 4;
        }
    }
    if (coloured * 100u > n) return -1;
    for (uint32_t y = 0; y < c->h; y++) {
        const uint8_t *s = data + (size_t)y * c->bpl;
        uint8_t *d = c->out + (size_t)y * c->w;
        for (uint32_t x = 0; x < c->w; x++) d[x] = s[x] > 16 ? (uint8_t)(s[x] - 16) : 0;
    }
    return 0;
}

/* Is this a plain (not progressive) JPEG of the right size? Progressive ones can be made to
 * take very long to decode, and no camera sends them. */
static int jpeg_plain(const uint8_t *p, size_t len, uint32_t w, uint32_t h) {
    if (len < 4 || p[0] != 0xff || p[1] != 0xd8) return 0;
    for (size_t i = 2; i + 4 <= len;) {
        if (p[i] != 0xff) return 0;
        uint8_t m = p[i + 1];
        if (m == 0xff) { i++; continue; }                         /* fill byte */
        if (m == 0x00 || m == 0x01 || (m >= 0xd0 && m <= 0xda)) return 0; /* no size before the image */
        size_t seg = (size_t)p[i + 2] << 8 | p[i + 3];
        if (seg < 2 || seg > len - i - 2) return 0;
        if (m >= 0xc0 && m <= 0xcf && m != 0xc4 && m != 0xc8 && m != 0xcc) {
            return m <= 0xc1 && seg >= 8 && p[i + 4] == 8 &&
                   ((uint32_t)p[i + 5] << 8 | p[i + 6]) == h && ((uint32_t)p[i + 7] << 8 | p[i + 8]) == w;
        }
        i += 2 + seg;
    }
    return 0;
}

static int mjpg_decode(struct ff_conv *c, const uint8_t *data, size_t len) {
    int w = 0, h = 0, samp = -1, cs = -1;
    if (g_tj.header(c->jpeg, data, (unsigned long)len, &w, &h, &samp, &cs) != 0 ||
        w != (int)c->w || h != (int)c->h) return -1;
    int grey = samp == TJSAMP_GRAY && cs == TJCS_GRAY;
    if (!grey && (cs != TJCS_YCbCr || (samp != TJSAMP_444 && samp != TJSAMP_422 && samp != TJSAMP_420))) return -1;

    size_t size = plane_size(c->w, c->h);
    int stride = (int)plane_stride(c->w);
    unsigned char *pl[3] = { c->planes, c->planes + size, c->planes + 2 * size };
    int strides[3] = { stride, stride, stride };
    /* A warning means part of the image was made up: do not use it. */
    if (g_tj.planes(c->jpeg, data, (unsigned long)len, pl, w, strides, h, TJFLAG_STOPONWARNING) != 0) return -1;

    for (uint32_t y = 0; y < c->h; y++) {
        const uint8_t *ys = pl[0] + (size_t)y * (size_t)stride;
        size_t cy = (size_t)(samp == TJSAMP_420 ? y / 2 : y) * (size_t)stride;
        const uint8_t *us = pl[1] + cy, *vs = pl[2] + cy;
        uint8_t *d = c->out + (size_t)y * c->w * 2;
        for (uint32_t x = 0; x < c->w; x += 2) {
            uint32_t cx = samp == TJSAMP_444 ? x : x / 2;
            d[2 * x] = g_luma[ys[x]];
            d[2 * x + 1] = grey ? 128 : g_chroma[us[cx]];
            d[2 * x + 2] = g_luma[ys[x + 1]];
            d[2 * x + 3] = grey ? 128 : g_chroma[vs[cx]];
        }
    }
    return 0;
}

static int mjpg_to_yuyv(struct ff_conv *c, const uint8_t *data, size_t len) {
    if (len > JPEG_MAX_BYTES || !jpeg_plain(data, len, c->w, c->h)) return -1;
    if (!c->jpeg) c->jpeg = g_tj.init();
    if (!c->jpeg) return -1;
    if (mjpg_decode(c, data, len) == 0) return 0;
    /* After an error the decoder can be left half way through an image, and then refuses every
     * later one. Take a new one next time. */
    g_tj.destroy(c->jpeg);
    c->jpeg = NULL;
    return -1;
}

const uint8_t *ff_conv_frame(struct ff_conv *c, const uint8_t *data, size_t len) {
    int rc = -1;
    if (!c->out || !data) return NULL;
    if (c->fourcc == V4L2_PIX_FMT_Y16) rc = y16_to_grey(c, data, len);
    else if (c->fourcc == V4L2_PIX_FMT_NV12) rc = nv12_to_grey(c, data, len);
    else if (c->fourcc == V4L2_PIX_FMT_MJPEG) rc = mjpg_to_yuyv(c, data, len);
    return rc == 0 ? c->out : NULL;
}
