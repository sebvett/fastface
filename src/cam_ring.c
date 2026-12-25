#define _GNU_SOURCE
#include "cam_ring.h"
#include "device_store.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/usb/video.h>
#include <linux/uvcvideo.h>
#include <linux/videodev2.h>
#include <math.h>
#include <poll.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

double ff_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static double tv_to_ms(struct timeval tv) {
    return (double)tv.tv_sec * 1000.0 + (double)tv.tv_usec / 1000.0;
}

static int xioctl(int fd, unsigned long req, void *arg) {
    int r;
    do {
        r = ioctl(fd, req, arg);
    } while (r == -1 && errno == EINTR);
    return r;
}

static double compute_luma(uint32_t pixfmt, const uint8_t *data, size_t len) {
    uint64_t sum = 0;
    uint64_t count = 0;
    if (pixfmt == V4L2_PIX_FMT_GREY) {
        for (size_t i = 0; i < len; i += 4) {
            sum += data[i];
            count++;
        }
    } else if (pixfmt == V4L2_PIX_FMT_YUYV) {
        for (size_t i = 0; i < len; i += 8) {
            sum += data[i];
            count++;
        }
    }
    return count ? (double)sum / (double)count : 0.0;
}

/*
 * Infrared flash: the "face authentication" control of Microsoft's extension to USB video.
 * Mode 1 is normal, mode 2 lights every other frame. The camera then says in each frame's
 * metadata whether its light was on.
 */
#define MSXU_FACE_AUTH      0x06
#define FACE_AUTH_NORMAL    0x01
#define FACE_AUTH_ALTERNATE 0x02
#define FACE_AUTH_MAX_LEN   64
#define META_FRAME_ILLUMINATION 6u
#ifndef V4L2_META_FMT_UVC_MSXU_1_5
#define V4L2_META_FMT_UVC_MSXU_1_5 v4l2_fourcc('U', 'V', 'C', 'M')
#endif

static const uint8_t MSXU_GUID[16] = { 0xdc, 0x95, 0x3f, 0x0f, 0x32, 0x26, 0x4e, 0x4c,
                                       0x92, 0xc9, 0xa0, 0x47, 0x82, 0xf4, 0x3b, 0xc8 };

/* The unit holding the face authentication control on USB interface `iface`, or -1. */
static int find_flash_unit(const uint8_t *d, size_t n, int iface) {
    int here = 0;
    for (size_t i = 0; i + 2 <= n && d[i] >= 2 && i + d[i] <= n; i += d[i]) {
        const uint8_t *x = d + i;
        if (x[1] == 0x04 && x[0] >= 9) here = x[2] == iface && x[5] == 0x0e && x[6] == 0x01;
        if (!here || x[1] != 0x24 || x[0] < 24 || x[2] != 0x06) continue;
        size_t ctl = 22u + x[21];               /* bControlSize, after the input pins */
        if (memcmp(x + 4, MSXU_GUID, 16) != 0 || ctl + 1 >= x[0] || x[ctl] < 1) continue;
        if (x[ctl + 1] & (1u << (MSXU_FACE_AUTH - 1))) return x[3];
    }
    return -1;
}

static int xu_query(int fd, int unit, uint8_t op, uint8_t *data, uint16_t len) {
    struct uvc_xu_control_query q = { .unit = (uint8_t)unit, .selector = MSXU_FACE_AUTH,
                                      .query = op, .size = len, .data = data };
    return xioctl(fd, UVCIOC_CTRL_QUERY, &q);
}

/* /sys directory of the USB interface behind an open video device. */
static int sysfs_iface(int fd, char *out, size_t sz) {
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISCHR(st.st_mode)) return -1;
    int n = snprintf(out, sz, "/sys/dev/char/%u:%u/device", major(st.st_rdev), minor(st.st_rdev));
    return n > 0 && (size_t)n < sz ? 0 : -1;
}

/* Put the camera in `mode`. Returns 1 if it is in that mode now, 0 if not or not supported.
 * Always called, also for normal mode: a program that was killed may have left the flash on. */
static int set_flash_mode(int fd, uint8_t mode) {
    char dir[96], path[128];
    if (sysfs_iface(fd, dir, sizeof(dir)) != 0) return 0;
    snprintf(path, sizeof(path), "%s/bInterfaceNumber", dir);
    FILE *f = fopen(path, "re");
    unsigned iface = 0;
    if (!f) return 0;
    int got = fscanf(f, "%2x", &iface);
    fclose(f);
    if (got != 1) return 0;

    uint8_t desc[4096];
    snprintf(path, sizeof(path), "%s/../descriptors", dir);
    f = fopen(path, "re");
    if (!f) return 0;
    size_t n = fread(desc, 1, sizeof(desc), f);
    fclose(f);
    int unit = find_flash_unit(desc, n, (int)iface);
    if (unit < 0) return 0;

    uint8_t lb[2] = {0}, max[FACE_AUTH_MAX_LEN] = {0}, now[FACE_AUTH_MAX_LEN] = {0};
    if (xu_query(fd, unit, UVC_GET_LEN, lb, 2) != 0) return 0;
    uint16_t len = (uint16_t)(lb[0] | lb[1] << 8);
    if (len < 9 || len > FACE_AUTH_MAX_LEN) return 0;
    if (xu_query(fd, unit, UVC_GET_MAX, max, len) != 0) return 0;
    /* One 8-byte entry per video stream: interface number, then the modes it can do. */
    const uint8_t *e = NULL;
    for (int i = 0; i < max[0] && 9 + 8 * i <= len; i++) {
        const uint8_t *x = max + 1 + 8 * i;
        if ((x[1] & FACE_AUTH_ALTERNATE) && (x[1] & mode)) { e = x; break; }
    }
    if (!e) return 0;
    uint8_t set[FACE_AUTH_MAX_LEN] = { 1, e[0], mode };
    if (xu_query(fd, unit, UVC_GET_CUR, now, len) == 0 && memcmp(now, set, len) == 0) return 1;
    if (xu_query(fd, unit, UVC_SET_CUR, set, len) != 0) return 0;
    return xu_query(fd, unit, UVC_GET_CUR, now, len) == 0 && memcmp(now, set, len) == 0;
}

static void meta_close(struct ff_cam_ring *r) {
    if (r->meta_fd < 0) return;
    enum v4l2_buf_type type = V4L2_BUF_TYPE_META_CAPTURE;
    xioctl(r->meta_fd, VIDIOC_STREAMOFF, &type);
    for (int i = 0; i < r->meta_nbufs; i++) {
        if (r->meta_bufs[i].start) munmap(r->meta_bufs[i].start, r->meta_bufs[i].length);
        r->meta_bufs[i].start = NULL;
    }
    close(r->meta_fd);
    r->meta_fd = -1;
    r->meta_nbufs = 0;
}

static int meta_start(struct ff_cam_ring *r, const char *path) {
    r->meta_fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (r->meta_fd < 0) return -1;
    struct v4l2_capability cap;
    memset(&cap, 0, sizeof(cap));
    struct v4l2_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_META_CAPTURE;
    fmt.fmt.meta.dataformat = V4L2_META_FMT_UVC_MSXU_1_5;
    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count = FF_V4L2_BUFFERS;
    req.type = V4L2_BUF_TYPE_META_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;
    if (xioctl(r->meta_fd, VIDIOC_QUERYCAP, &cap) != 0 ||
        !(cap.device_caps & V4L2_CAP_META_CAPTURE) ||
        xioctl(r->meta_fd, VIDIOC_S_FMT, &fmt) != 0 ||
        fmt.fmt.meta.dataformat != V4L2_META_FMT_UVC_MSXU_1_5 ||
        xioctl(r->meta_fd, VIDIOC_REQBUFS, &req) != 0) goto fail;
    for (uint32_t i = 0; i < req.count && i < FF_V4L2_BUFFERS; i++) {
        struct v4l2_buffer b;
        memset(&b, 0, sizeof(b));
        b.type = V4L2_BUF_TYPE_META_CAPTURE;
        b.memory = V4L2_MEMORY_MMAP;
        b.index = i;
        if (xioctl(r->meta_fd, VIDIOC_QUERYBUF, &b) != 0) goto fail;
        void *m = mmap(NULL, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, r->meta_fd, b.m.offset);
        if (m == MAP_FAILED) goto fail;
        r->meta_bufs[i].start = m;
        r->meta_bufs[i].length = b.length;
        r->meta_nbufs = (int)i + 1;
        if (xioctl(r->meta_fd, VIDIOC_QBUF, &b) != 0) goto fail;
    }
    enum v4l2_buf_type type = V4L2_BUF_TYPE_META_CAPTURE;
    if (r->meta_nbufs == 0 || xioctl(r->meta_fd, VIDIOC_STREAMON, &type) != 0) goto fail;
    return 0;
fail:
    meta_close(r);
    return -1;
}

/* The metadata device is the other video device on the same USB interface. With more than one
 * other, it is not certain which of them belongs to the infrared images: no flash then. */
static int meta_open(struct ff_cam_ring *r) {
    char dir[96], path[160];
    struct stat own;
    if (fstat(r->ir.fd, &own) != 0 || sysfs_iface(r->ir.fd, dir, sizeof(dir)) != 0) return -1;
    snprintf(path, sizeof(path), "%s/video4linux", dir);
    DIR *d = opendir(path);
    if (!d) return -1;
    int rc = -1, others = -1;
    unsigned num;
    struct dirent *e;
    while ((e = readdir(d))) others += sscanf(e->d_name, "video%u", &num) == 1;
    rewinddir(d);
    while (others == 1 && rc != 0 && (e = readdir(d))) {
        struct stat st;
        if (sscanf(e->d_name, "video%u", &num) != 1) continue;
        snprintf(path, sizeof(path), "/dev/video%u", num);
        if (stat(path, &st) == 0 && st.st_rdev != own.st_rdev) rc = meta_start(r, path);
    }
    closedir(d);
    return rc;
}

/* Was the light on? 1 yes, 0 no, -1 not said. Blocks: time (8 bytes), USB frame number (2),
 * then the USB video header, whose length includes the metadata items at its end. */
static int meta_lit(const uint8_t *p, size_t n) {
    for (size_t at = 0; at + 12 <= n;) {
        size_t len = p[at + 10], end = at + 10 + len;
        if (len < 2 || end > n) return -1;
        size_t i = at + 12 + ((p[at + 11] & 0x04) ? 4u : 0u) + ((p[at + 11] & 0x08) ? 6u : 0u);
        while (i + 8 <= end) {
            uint32_t id, size, flags;
            memcpy(&id, p + i, 4);
            memcpy(&size, p + i + 4, 4);
            if (size < 8 || size > end - i) break;
            if (id == META_FRAME_ILLUMINATION && size >= 12) {
                memcpy(&flags, p + i + 8, 4);
                return (int)(flags & 1u);
            }
            i += size;
        }
        at = end;
    }
    return -1;
}

static void cam_dev_close(struct ff_cam_dev *c) {
    c->raw_max = c->conv.raw_max;
    ff_conv_free(&c->conv);
    if (c->fd >= 0) {
        enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        xioctl(c->fd, VIDIOC_STREAMOFF, &type);
        for (int i = 0; i < c->nbufs; i++) {
            if (c->bufs[i].start && c->bufs[i].start != MAP_FAILED) {
                munmap(c->bufs[i].start, c->bufs[i].length);
                c->bufs[i].start = NULL;
            }
        }
        close(c->fd);
        c->fd = -1;
    }
}

struct open_job {
    struct ff_cam_ring *r;
    struct ff_cam_dev *c;
};

/* The camera does not do the format asked for first. Try the ones that can be converted to it.
 * Returns 0 with the camera set to one of them and *fmt saying what it agreed to. */
static int set_other_format(struct ff_cam_dev *c, struct v4l2_format *fmt) {
    static const uint32_t ir[] = { V4L2_PIX_FMT_Y16, V4L2_PIX_FMT_NV12, 0 };
    static const uint32_t rgb[] = { V4L2_PIX_FMT_MJPEG, 0 };
    int is_ir = c->pixfmt == V4L2_PIX_FMT_GREY;
    for (const uint32_t *f = is_ir ? ir : rgb; *f; f++) {
        memset(fmt, 0, sizeof(*fmt));
        fmt->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        fmt->fmt.pix.width = c->width;
        fmt->fmt.pix.height = c->height;
        fmt->fmt.pix.pixelformat = *f;
        fmt->fmt.pix.field = V4L2_FIELD_NONE;
        if (xioctl(c->fd, VIDIOC_S_FMT, fmt) != 0 || fmt->fmt.pix.pixelformat != *f) continue;
        int bits = 16;     /* right if the values fill 16 bits, and too dark, not too bright, if not */
        if (*f == V4L2_PIX_FMT_Y16) {
            struct ff_camhint hint;
            enum ff_campin have = ff_camhint_load(FF_CAMERAS_CONF, 0, &hint);
            if (have == FF_CAMPIN_BAD) return -1;
            if (have == FF_CAMPIN_OK && hint.ir_bits) bits = hint.ir_bits;
        }
        if (ff_conv_init(&c->conv, *f, fmt->fmt.pix.width, fmt->fmt.pix.height, fmt->fmt.pix.bytesperline,
                         bits, is_ir ? FF_IR_BYTES : FF_RGB_BYTES) == 0) return 0;
    }
    return -1;
}

static void open_camera(struct ff_cam_ring *r, struct ff_cam_dev *c) {
    c->open_rc = -1;
    c->fd = -1;
    c->nbufs = 0;
    c->t_open_start = ff_now_ms();

    c->fd = open(c->path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (c->fd < 0) {
        fprintf(stderr, "[%s] open(%s) failed: %s\n", c->name, c->path, strerror(errno));
        return;
    }
    c->t_opened = ff_now_ms();

    struct v4l2_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = c->width;
    fmt.fmt.pix.height = c->height;
    fmt.fmt.pix.pixelformat = c->pixfmt;
    fmt.fmt.pix.field = V4L2_FIELD_NONE;
    int set = xioctl(c->fd, VIDIOC_S_FMT, &fmt), set_errno = errno;
    if ((set < 0 && set_errno != EBUSY) || (set == 0 && fmt.fmt.pix.pixelformat != c->pixfmt)) {
        struct v4l2_format other;
        if (set_other_format(c, &other) == 0) {
            fmt = other;
            set = 0;
        }
    }
    if (set < 0) {
        fprintf(stderr, "[%s] VIDIOC_S_FMT failed: %s\n", c->name, strerror(set_errno));
        cam_dev_close(c);
        return;
    }
    /*
     * VIDIOC_S_FMT may legitimately adjust the format, and a hostile or unexpected
     * USB device can advertise anything. Downstream code indexes frames as
     * height * bytesperline inside fixed-size buffers, so reject any negotiated
     * format that would not fit rather than trusting it. ff_conv_init did the same for a
     * format that gets converted.
     */
    if (!c->conv.fourcc) {
        uint32_t req_fmt = c->pixfmt;
        uint32_t got_fmt = fmt.fmt.pix.pixelformat;
        uint32_t w = fmt.fmt.pix.width;
        uint32_t h = fmt.fmt.pix.height;
        uint32_t bpl = fmt.fmt.pix.bytesperline;
        uint32_t bpp = (got_fmt == V4L2_PIX_FMT_YUYV) ? 2u : 1u;
        size_t cap = (got_fmt == V4L2_PIX_FMT_YUYV) ? (size_t)FF_RGB_BYTES : (size_t)FF_IR_BYTES;
        if (got_fmt != req_fmt ||
            (got_fmt != V4L2_PIX_FMT_GREY && got_fmt != V4L2_PIX_FMT_YUYV) ||
            w == 0 || h == 0 || w > 4096 || h > 4096 ||
            bpl < w * bpp || bpl > w * bpp + 4096u ||
            (size_t)h * (size_t)bpl > cap) {
            fprintf(stderr, "[%s] rejecting negotiated format fourcc=0x%08x %ux%u bpl=%u\n",
                    c->name, got_fmt, w, h, bpl);
            cam_dev_close(c);
            return;
        }
    }
    c->width = fmt.fmt.pix.width;
    c->height = fmt.fmt.pix.height;
    if (c->conv.fourcc) {
        c->bytesperline = c->pixfmt == V4L2_PIX_FMT_YUYV ? c->width * 2 : c->width;
    } else {
        c->pixfmt = fmt.fmt.pix.pixelformat;
        c->bytesperline = fmt.fmt.pix.bytesperline;
    }

    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count = FF_V4L2_BUFFERS;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;
    if (xioctl(c->fd, VIDIOC_REQBUFS, &req) < 0) {
        fprintf(stderr, "[%s] VIDIOC_REQBUFS failed: %s\n", c->name, strerror(errno));
        cam_dev_close(c);
        return;
    }
    c->nbufs = (int)req.count;
    if (c->nbufs > FF_V4L2_BUFFERS) {
        c->nbufs = FF_V4L2_BUFFERS;
    }

    for (int i = 0; i < c->nbufs; i++) {
        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = (uint32_t)i;
        if (xioctl(c->fd, VIDIOC_QUERYBUF, &buf) < 0) {
            fprintf(stderr, "[%s] VIDIOC_QUERYBUF(%d) failed: %s\n", c->name, i, strerror(errno));
            cam_dev_close(c);
            return;
        }
        c->bufs[i].length = buf.length;
        c->bufs[i].start = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED,
                                c->fd, buf.m.offset);
        if (c->bufs[i].start == MAP_FAILED) {
            fprintf(stderr, "[%s] mmap(%d) failed: %s\n", c->name, i, strerror(errno));
            cam_dev_close(c);
            return;
        }
        if (xioctl(c->fd, VIDIOC_QBUF, &buf) < 0) {
            fprintf(stderr, "[%s] VIDIOC_QBUF(%d) failed: %s\n", c->name, i, strerror(errno));
            cam_dev_close(c);
            return;
        }
    }

    /* The camera ignores a change of flash mode once either stream runs. */
    if (c == &r->ir) {
        int on = r->flash && !c->conv.fourcc && meta_open(r) == 0;
        if (on && !set_flash_mode(c->fd, FACE_AUTH_ALTERNATE)) {
            meta_close(r);
            on = 0;
        }
        if (!on) (void)set_flash_mode(c->fd, FACE_AUTH_NORMAL);
        r->flash_on = on;
        /* With the flash the infrared stream must also start first: started second, it comes up
         * so sensitive in a dim room that its own light washes the face out for two lit images.
         * cam_open_thread lets the colour camera go once this one streams. */
        if (!on) sem_post(&r->flash_set);
    } else if (r->ir.path && r->ir.path[0]) {
        while (sem_wait(&r->flash_set) != 0 && errno == EINTR) {}
    }

    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (xioctl(c->fd, VIDIOC_STREAMON, &type) < 0) {
        fprintf(stderr, "[%s] VIDIOC_STREAMON failed: %s\n", c->name, strerror(errno));
        cam_dev_close(c);
        return;
    }
    c->t_streamon = ff_now_ms();
    c->open_rc = 0;
    return;
}

static void *cam_open_thread(void *arg) {
    struct open_job *j = arg;
    open_camera(j->r, j->c);
    /* The infrared camera streams now, or failed: either way the colour camera may go. */
    if (j->c == &j->r->ir) sem_post(&j->r->flash_set);
    return NULL;
}

struct latest_ir {
    int valid;
    int emitted;
    int paired;    /* handed out together with a colour image */
    uint32_t w;
    uint32_t h;
    uint32_t bpl;
    uint32_t bytesused;
    uint32_t frame;
    double ktime_ms;
    double since_ms;
    double arrive_ms;
    double luma;
    uint8_t data[FF_IR_BYTES];
};

struct latest_rgb {
    int valid;
    int first;     /* the first since the camera was started */
    uint32_t w;
    uint32_t h;
    uint32_t bpl;
    uint32_t bytesused;
    double ktime_ms;
    double arrive_ms;
    double luma;
    uint8_t data[FF_RGB_BYTES];
};

static void trace(struct ff_cam_ring *r, char kind, uint32_t frame, double taken, double luma) {
    if (r->n_events >= FF_TRACE_EVENTS) return;   /* only the capture thread writes these */
    pthread_mutex_lock(&r->mu);
    r->events[r->n_events++] = (struct ff_cam_event){ kind, frame,
        taken > 0.0 ? (float)(taken - r->t_open_start) : 0.0f, (float)(ff_now_ms() - r->t_open_start), (float)luma };
    pthread_mutex_unlock(&r->mu);
}

void ff_cam_ring_trace(struct ff_cam_ring *r, char *out, size_t size) {
    size_t used = 0;
    if (size) out[0] = '\0';
    pthread_mutex_lock(&r->mu);
    for (int i = 0; i < r->n_events && used < size; i++) {
        const struct ff_cam_event *e = &r->events[i];
        int n = e->taken_ms > 0.0f
            ? snprintf(out + used, size - used, " %c%u@%.0f>%.0f/%.0f", e->kind, e->frame, e->taken_ms, e->at_ms, e->luma)
            : snprintf(out + used, size - used, " %c%u>%.0f", e->kind, e->frame, e->at_ms);
        if (n < 0) break;
        used += (size_t)n;
    }
    pthread_mutex_unlock(&r->mu);
}

static void emit_slot(struct ff_cam_ring *r, const struct latest_ir *ir,
                      const struct latest_rgb *rgb, int with_rgb) {
    pthread_mutex_lock(&r->mu);
    struct ff_frame_pair *slot = &r->slots[r->head % FF_RING_SLOTS];

    slot->seq = ++r->seq;
    slot->ir_repeat = ir->emitted;
    slot->has_ir = 1;
    slot->ir_w = ir->w;
    slot->ir_h = ir->h;
    slot->ir_bytesperline = ir->bpl;
    slot->ir_bytesused = ir->bytesused;
    slot->ir_frame = ir->frame;
    slot->ir_ktime_ms = ir->ktime_ms;
    slot->ir_since_ms = ir->since_ms;
    slot->ir_arrive_ms = ir->arrive_ms;
    slot->ir_luma = ir->luma;
    memcpy(slot->ir, ir->data, ir->bytesused);

    if (with_rgb && rgb && rgb->valid) {
        slot->has_rgb = 1;
        slot->rgb_w = rgb->w;
        slot->rgb_h = rgb->h;
        slot->rgb_bytesperline = rgb->bpl;
        slot->rgb_bytesused = rgb->bytesused;
        slot->rgb_ktime_ms = rgb->ktime_ms;
        slot->rgb_arrive_ms = rgb->arrive_ms;
        slot->rgb_luma = rgb->luma;
        slot->rgb_dark = 0;
        memcpy(slot->rgb, rgb->data, rgb->bytesused);
        slot->dt_ms = rgb->ktime_ms - ir->ktime_ms;
        r->paired_count++;
        if (r->first_pair_ms == 0.0) {
            r->first_pair_ms = ff_now_ms();
        }
    } else {
        slot->has_rgb = 0;
        slot->rgb_w = 0;
        slot->rgb_h = 0;
        slot->rgb_bytesperline = 0;
        slot->rgb_bytesused = 0;
        slot->rgb_ktime_ms = 0.0;
        slot->rgb_arrive_ms = 0.0;
        slot->rgb_luma = rgb && rgb->valid ? rgb->luma : 0.0;
        /* A camera that has not delivered yet, or has stalled, is not a dark room. */
        slot->rgb_dark = rgb && rgb->valid && rgb->luma < r->dark_luma_thresh &&
                         fabs(rgb->ktime_ms - ir->ktime_ms) <= FF_RGB_STALE_MS;
        if (slot->rgb_dark) slot->rgb_ktime_ms = rgb->ktime_ms;
        slot->dt_ms = 0.0;
        r->ir_only_count++;
    }

    r->head++;
    if (r->head - r->tail > FF_RING_SLOTS) {
        r->tail = r->head - FF_RING_SLOTS;
        r->dropped++;
    }
    pthread_cond_signal(&r->cv);
    pthread_mutex_unlock(&r->mu);
    trace(r, with_rgb ? 'P' : 'A', ir->frame, ir->ktime_ms, ir->luma);
}

/* The first image of either stream is stamped when the stream began, up to 0.2 s before it was
 * taken. The infrared one gets its time from the next (first_image_time); the colour one then
 * belongs to it if it was taken while the colour camera was working on its own first image. */
static int same_instant(const struct ff_cam_ring *r, const struct latest_ir *ir,
                        const struct latest_rgb *rgb) {
    return ir->valid && rgb->valid && rgb->luma >= r->dark_luma_thresh &&
           (r->flash_on && rgb->first ? ir->frame == 0 && ir->ktime_ms >= rgb->ktime_ms && ir->ktime_ms <= rgb->arrive_ms
                                      : fabs(rgb->ktime_ms - ir->ktime_ms) <= (r->flash_on ? FF_FLASH_SYNC_MS : FF_SYNC_TOL_MS));
}

static void on_ir_frame(struct ff_cam_ring *r, struct latest_ir *ir, const struct latest_rgb *rgb) {
    if (r->rgb.fd >= 0 && same_instant(r, ir, rgb)) {
        emit_slot(r, ir, rgb, 1);
        ir->emitted = 1;
        ir->paired = 1;
    } else if (r->rgb.fd < 0 || !rgb->valid || rgb->luma < r->dark_luma_thresh) {
        emit_slot(r, ir, rgb, 0);
        ir->emitted = 1;
    }
}

static void on_rgb_frame(struct ff_cam_ring *r, struct latest_ir *ir, const struct latest_rgb *rgb) {
    /* Colour images take longer to arrive than infrared ones of the same instant, so the
     * first one often finds its partner already handed out alone. */
    if (ir->paired || (ir->emitted && !r->late_pairs) || !same_instant(r, ir, rgb)) return;
    emit_slot(r, ir, rgb, 1);
    ir->emitted = 1;
    ir->paired = 1;
}

/* Putting lit and unlit images together. */
struct flash_state {
    struct latest_ir now;              /* newest image, waiting to hear whether it was lit */
    uint32_t now_seq;
    int waiting;
    uint32_t seq[8];                   /* what the camera said about recent frames */
    int lit[8];
    unsigned n;
    struct latest_ir on, off;
};

#define FF_FLASH_GAP_MS 100.0          /* lit and unlit further apart than this do not match */

/* Black level: the camera raises it in lit frames. */
static int dark_level(const struct latest_ir *im) {
    unsigned h[256] = {0}, n = 0, sum = 0;
    for (size_t i = 0; i < im->bytesused; i += 5, n++) h[im->data[i]]++;
    for (int v = 0; v < 256; v++) {
        sum += h[v];
        if (sum * 100u >= n) return v;
    }
    return 0;
}

/* on = on - off. Brightened about twofold where dark, without clipping where bright. The
 * curve is fixed: one that followed the picture would look like movement. */
static void flash_subtract(struct latest_ir *on, const struct latest_ir *off) {
    static uint8_t curve[256];
    if (!curve[255]) {
        for (int i = 0; i < 256; i++) curve[i] = (uint8_t)lround(255.0 * (1.0 - exp(-2.0 * i / 255.0)));
    }
    int lift = dark_level(on) - dark_level(off);
    if (lift < 0) lift = 0;
    uint64_t sum = 0;
    for (size_t i = 0; i < on->bytesused; i++) {
        int raw = on->data[i], v = raw - off->data[i] - lift;
        on->data[i] = raw >= 250 && v > 0 ? 255 : curve[v < 0 ? 0 : v]; /* glare stays glare */
        sum += on->data[i];
    }
    on->luma = on->bytesused ? (double)sum / (double)on->bytesused : 0.0;
}

static void flash_try_emit(struct ff_cam_ring *r, struct flash_state *fs, struct latest_ir *ir,
                           const struct latest_rgb *rgb) {
    if (!fs->on.valid || !fs->off.valid || fs->on.bytesused != fs->off.bytesused) return;
    if (fabs(fs->on.ktime_ms - fs->off.ktime_ms) > FF_FLASH_GAP_MS) return;
    flash_subtract(&fs->on, &fs->off);
    *ir = fs->on;
    ir->since_ms = fmin(fs->on.since_ms, fs->off.since_ms);
    ir->emitted = ir->paired = 0;
    fs->on.valid = 0;                  /* each lit image counts once */
    on_ir_frame(r, ir, rgb);
}

/* The camera's first image arrives a normal time before the second but is stamped too early. */
static void first_image_time(struct latest_ir *first, const struct latest_ir *second) {
    if (!first->valid || first->frame != 0 || second->frame != 1) return;
    double t = second->ktime_ms - (second->arrive_ms - first->arrive_ms);
    if (t > first->ktime_ms && t <= first->arrive_ms) first->ktime_ms = t;
}

static void flash_step(struct ff_cam_ring *r, struct flash_state *fs, struct latest_ir *ir,
                       const struct latest_rgb *rgb) {
    if (!fs->waiting) return;
    for (unsigned i = 0; i < 8 && i < fs->n; i++) {
        if (fs->seq[i] != fs->now_seq) continue;
        fs->waiting = 0;
        if (fs->lit[i] < 0) return;    /* not said: do not guess */
        fs->now.frame = fs->now_seq;
        fs->now.since_ms = fs->now.ktime_ms;
        first_image_time(fs->lit[i] ? &fs->off : &fs->on, &fs->now);
        *(fs->lit[i] ? &fs->on : &fs->off) = fs->now;
        flash_try_emit(r, fs, ir, rgb);
        return;
    }
}

static void flash_label(struct ff_cam_ring *r, struct flash_state *fs, uint32_t seq, int lit,
                        struct latest_ir *ir, const struct latest_rgb *rgb) {
    fs->seq[fs->n % 8] = seq;
    fs->lit[fs->n % 8] = lit;
    fs->n++;
    if (fs->n >= 16) fs->n -= 8;       /* stays "full" */
    flash_step(r, fs, ir, rgb);
}

static void read_meta(struct ff_cam_ring *r, struct flash_state *fs, struct latest_ir *ir,
                      const struct latest_rgb *rgb) {
    struct v4l2_buffer b;
    memset(&b, 0, sizeof(b));
    b.type = V4L2_BUF_TYPE_META_CAPTURE;
    b.memory = V4L2_MEMORY_MMAP;
    if (xioctl(r->meta_fd, VIDIOC_DQBUF, &b) != 0 || b.index >= (uint32_t)r->meta_nbufs) return;
    size_t n = b.bytesused <= r->meta_bufs[b.index].length ? b.bytesused : 0;
    int lit = meta_lit(r->meta_bufs[b.index].start, n);
    uint32_t seq = b.sequence;
    (void)xioctl(r->meta_fd, VIDIOC_QBUF, &b);
    trace(r, lit < 0 ? '?' : lit ? 'L' : 'U', seq, 0.0, 0.0);
    flash_label(r, fs, seq, lit, ir, rgb);
}

/* The driver often marks the first infrared image after a start as faulty although nothing is
 * missing from it: compared with the next lit one, its rows are all in place. */
static int complete_anyway(const struct ff_cam_ring *r, const struct ff_cam_dev *c,
                           const struct v4l2_buffer *buf, size_t frame_bytes) {
    return r->flash_on && c == &r->ir && buf->sequence == 0 && buf->bytesused == frame_bytes;
}

static void *capture_thread_fn(void *arg) {
    struct ff_cam_ring *r = (struct ff_cam_ring *)arg;
    struct latest_ir *ir = calloc(1, sizeof(*ir));
    struct latest_rgb *rgb = calloc(1, sizeof(*rgb));
    struct flash_state *fs = r->flash_on ? calloc(1, sizeof(*fs)) : NULL;
    if (!ir || !rgb || (r->flash_on && !fs)) {
        free(ir);
        free(rgb);
        free(fs);
        return NULL;
    }

    for (;;) {
        pthread_mutex_lock(&r->mu);
        int stopping = r->stop_flag;
        pthread_mutex_unlock(&r->mu);
        if (stopping) break;

        struct pollfd pfds[3];
        int is_ir[3];
        nfds_t nfds = 0;

        if (r->ir.fd >= 0) {
            pfds[nfds].fd = r->ir.fd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            is_ir[nfds] = 1;
            nfds++;
        }
        if (r->rgb.fd >= 0) {
            pfds[nfds].fd = r->rgb.fd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            is_ir[nfds] = 0;
            nfds++;
        }
        if (nfds == 0) break;
        if (fs) {
            pfds[nfds].fd = r->meta_fd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            is_ir[nfds] = -1;
            nfds++;
        }

        int pr = poll(pfds, nfds, 50);
        if (pr <= 0) continue;

        for (nfds_t p = 0; p < nfds; p++) {
            if (!(pfds[p].revents & POLLIN)) {
                /* Unplugged: poll no longer waits, so do not spin until we are stopped. */
                if (pfds[p].revents) (void)poll(NULL, 0, 10);
                continue;
            }
            if (is_ir[p] < 0) {
                read_meta(r, fs, ir, rgb);
                continue;
            }
            struct ff_cam_dev *c = is_ir[p] ? &r->ir : &r->rgb;

            struct v4l2_buffer buf;
            memset(&buf, 0, sizeof(buf));
            buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            buf.memory = V4L2_MEMORY_MMAP;
            if (xioctl(c->fd, VIDIOC_DQBUF, &buf) < 0) {
                if (errno == EAGAIN) continue;
                fprintf(stderr, "[%s] VIDIOC_DQBUF failed: %s\n", c->name, strerror(errno));
                continue;
            }

            double arrive = ff_now_ms();
            double ktime = tv_to_ms(buf.timestamp);
            if (buf.index >= (uint32_t)c->nbufs) {
                continue;
            }
            const uint8_t *src = (const uint8_t *)c->bufs[buf.index].start;
            size_t max_bytes = is_ir[p] ? FF_IR_BYTES : FF_RGB_BYTES;
            size_t frame_bytes = (size_t)c->height * (size_t)c->bytesperline;
            size_t have_bytes = buf.bytesused;
            if (c->conv.fourcc && buf.bytesused <= c->bufs[buf.index].length &&
                !(buf.flags & V4L2_BUF_FLAG_ERROR)) {
                src = ff_conv_frame(&c->conv, src, buf.bytesused);
                have_bytes = src ? frame_bytes : 0;
            }
            if (buf.bytesused > c->bufs[buf.index].length ||
                have_bytes < frame_bytes || frame_bytes > max_bytes ||
                ((buf.flags & V4L2_BUF_FLAG_ERROR) && !complete_anyway(r, c, &buf, frame_bytes))) {
                trace(r, is_ir[p] ? 'x' : 'y', buf.sequence, ktime, 0.0);
                /* Short, oversized or corrupt frame: drop it instead of reading past valid data. */
                (void)xioctl(c->fd, VIDIOC_QBUF, &buf);
                continue;
            }
            size_t copy_bytes = frame_bytes;
            double luma = compute_luma(c->pixfmt, src, copy_bytes);

            trace(r, !is_ir[p] ? 'c' : (buf.flags & V4L2_BUF_FLAG_ERROR) ? 'e' : 'i', buf.sequence, ktime, luma);
            if (c->frames == 0) {
                c->t_first_frame = arrive;
                if (is_ir[p] && r->ir_first_ms == 0.0) {
                    r->ir_first_ms = arrive;
                } else if (!is_ir[p] && r->rgb_first_ms == 0.0) {
                    r->rgb_first_ms = arrive;
                }
            }
            c->t_last_frame = arrive;
            c->frames++;

            if (is_ir[p]) {
                struct latest_ir *in = fs ? &fs->now : ir;
                in->valid = 1;
                in->emitted = 0;
                in->paired = 0;
                in->w = c->width;
                in->h = c->height;
                in->bpl = c->bytesperline;
                in->bytesused = (uint32_t)copy_bytes;
                in->frame = buf.sequence;
                in->ktime_ms = in->since_ms = ktime;
                in->arrive_ms = arrive;
                in->luma = luma;
                memcpy(in->data, src, copy_bytes);
                if (fs) {
                    fs->now_seq = buf.sequence;
                    fs->waiting = 1;
                }
            } else {
                rgb->valid = 1;
                rgb->first = c->frames == 1;
                rgb->w = c->width;
                rgb->h = c->height;
                rgb->bpl = c->bytesperline;
                rgb->bytesused = (uint32_t)copy_bytes;
                rgb->ktime_ms = ktime;
                rgb->arrive_ms = arrive;
                rgb->luma = luma;
                memcpy(rgb->data, src, copy_bytes);
            }

            /* Re-queue V4L2 buffer immediately before emitting/signaling. */
            if (xioctl(c->fd, VIDIOC_QBUF, &buf) < 0) {
                fprintf(stderr, "[%s] VIDIOC_QBUF failed: %s\n", c->name, strerror(errno));
            }

            if (is_ir[p] && fs) flash_step(r, fs, ir, rgb);
            else if (is_ir[p]) on_ir_frame(r, ir, rgb);
            else on_rgb_frame(r, ir, rgb);
        }
    }

    free(ir);
    free(rgb);
    free(fs);
    return NULL;
}

/* Everything the open threads left behind. The camera must not stay in flash mode. */
static void close_all(struct ff_cam_ring *r) {
    cam_dev_close(&r->rgb);
    meta_close(r);
    if (r->flash_on && r->ir.fd >= 0) {
        enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        xioctl(r->ir.fd, VIDIOC_STREAMOFF, &type);
        (void)set_flash_mode(r->ir.fd, FACE_AUTH_NORMAL);
    }
    cam_dev_close(&r->ir);
    sem_destroy(&r->flash_set);
}

int ff_cam_ring_start(struct ff_cam_ring *r, const char *rgb_path, const char *ir_path,
                      double dark_luma_thresh) {
    /* The slots are 13 MB: touching them all here would hold up opening the cameras.
     * emit_slot sets every field of a slot, and nothing reads one before that. */
    int late_pairs = r->late_pairs, flash = r->flash;
    memset(r, 0, offsetof(struct ff_cam_ring, slots));
    r->head = r->tail = r->seq = r->dropped = r->paired_count = r->ir_only_count = 0;
    r->late_pairs = late_pairs;
    r->flash = flash;
    r->meta_fd = -1;
    r->rgb.fd = -1;
    r->ir.fd = -1;
    r->dark_luma_thresh = dark_luma_thresh;

    r->rgb.name = "RGB";
    r->rgb.path = rgb_path;
    r->rgb.width = FF_RGB_WIDTH;
    r->rgb.height = FF_RGB_HEIGHT;
    r->rgb.pixfmt = V4L2_PIX_FMT_YUYV;

    r->ir.name = "IR ";
    r->ir.path = ir_path;
    r->ir.width = FF_IR_WIDTH;
    r->ir.height = FF_IR_HEIGHT;
    r->ir.pixfmt = V4L2_PIX_FMT_GREY;

    if (sem_init(&r->flash_set, 0, 0) != 0) return -1;
    if (pthread_mutex_init(&r->mu, NULL) != 0) return -1;
    if (pthread_cond_init(&r->cv, NULL) != 0) {
        pthread_mutex_destroy(&r->mu);
        return -1;
    }

    r->t_open_start = ff_now_ms();

    pthread_t t_rgb, t_ir;
    struct open_job j_rgb = { r, &r->rgb }, j_ir = { r, &r->ir };
    int rc_rgb = -1, rc_ir = -1;
    if (rgb_path && rgb_path[0]) {
        rc_rgb = pthread_create(&t_rgb, NULL, cam_open_thread, &j_rgb);
    }
    if (ir_path && ir_path[0]) {
        rc_ir = pthread_create(&t_ir, NULL, cam_open_thread, &j_ir);
    }
    if (rc_ir != 0) sem_post(&r->flash_set);
    if (rc_rgb == 0) pthread_join(t_rgb, NULL);
    if (rc_ir == 0) pthread_join(t_ir, NULL);

    r->t_open_done = ff_now_ms();

    if (r->ir.open_rc != 0) {
        fprintf(stderr, "ff_cam_ring_start: IR camera required but failed to open.\n");
        close_all(r);
        pthread_cond_destroy(&r->cv);
        pthread_mutex_destroy(&r->mu);
        return -1;
    }

    if (pthread_create(&r->cap_thread, NULL, capture_thread_fn, r) != 0) {
        fprintf(stderr, "ff_cam_ring_start: failed to start capture thread.\n");
        close_all(r);
        pthread_cond_destroy(&r->cv);
        pthread_mutex_destroy(&r->mu);
        return -1;
    }
    r->cap_started = 1;
    return 0;
}

int ff_cam_ring_pop(struct ff_cam_ring *r, struct ff_frame_pair *out, int timeout_ms) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += timeout_ms / 1000;
    ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }

    pthread_mutex_lock(&r->mu);
    while (r->head == r->tail && !r->stop_flag) {
        int rc = pthread_cond_timedwait(&r->cv, &r->mu, &ts);
        if (rc == ETIMEDOUT) {
            pthread_mutex_unlock(&r->mu);
            return 0;
        }
        if (rc != 0) {
            pthread_mutex_unlock(&r->mu);
            return -1;
        }
    }
    if (r->head == r->tail && r->stop_flag) {
        pthread_mutex_unlock(&r->mu);
        return -1;
    }

    /* Always jump to the newest unread pair so latency never accumulates. */
    uint64_t avail = r->head - r->tail;
    if (avail > 1) {
        r->dropped += (avail - 1);
        r->tail = r->head - 1;
    }
    *out = r->slots[r->tail % FF_RING_SLOTS];
    r->tail++;
    pthread_mutex_unlock(&r->mu);
    return 1;
}

int ff_cam_ring_recent(struct ff_cam_ring *r, struct ff_frame_pair *out, int n,
                       double since, double before, uint32_t step) {
    uint64_t at[FF_RING_SLOTS];
    int k = 0;
    if (n > FF_RING_SLOTS) n = FF_RING_SLOTS;
    pthread_mutex_lock(&r->mu);
    for (uint64_t i = r->head; i > 0 && r->head - i < FF_RING_SLOTS && k < n; i--) {
        const struct ff_frame_pair *s = &r->slots[(i - 1) % FF_RING_SLOTS];
        if (!s->has_ir || !s->has_rgb || s->ir_ktime_ms >= before) continue;
        if (!(s->ir_since_ms >= since && s->rgb_ktime_ms >= since)) break;
        if (k > 0 && r->slots[at[k - 1] % FF_RING_SLOTS].ir_frame - s->ir_frame != step) break;
        at[k++] = i - 1;
    }
    for (int j = 0; j < k; j++) {
        struct ff_frame_pair *s = &r->slots[at[k - 1 - j] % FF_RING_SLOTS];
        out[j] = *s;
        explicit_bzero(s, sizeof(*s));
    }
    if (k > 0 && r->tail <= at[0]) r->tail = at[0] + 1;
    pthread_mutex_unlock(&r->mu);
    return k;
}

void ff_cam_ring_stop(struct ff_cam_ring *r) {
    pthread_mutex_lock(&r->mu);
    r->stop_flag = 1;
    pthread_cond_broadcast(&r->cv);
    pthread_mutex_unlock(&r->mu);

    if (r->cap_started) {
        pthread_join(r->cap_thread, NULL);
        r->cap_started = 0;
    }
    close_all(r);
    pthread_cond_destroy(&r->cv);
    pthread_mutex_destroy(&r->mu);
}

static inline uint8_t clamp_u8(int v) {
    if (v < 0) return 0;
    if (v > 255) return 255;
    return (uint8_t)v;
}

void ff_yuyv_to_bgr(const uint8_t *yuyv, uint32_t w, uint32_t h, uint32_t bytesperline,
                    uint8_t *bgr) {
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *row = yuyv + (size_t)y * bytesperline;
        uint8_t *dst = bgr + (size_t)y * w * 3;
        for (uint32_t x = 0; x + 1 < w; x += 2) {
            int y0 = row[2 * x];
            int u  = row[2 * x + 1] - 128;
            int y1 = row[2 * x + 2];
            int v  = row[2 * x + 3] - 128;

            int c0 = y0 - 16;
            int c1 = y1 - 16;
            int r_add = 409 * v + 128;
            int g_sub = 100 * u + 208 * v - 128;
            int b_add = 516 * u + 128;

            dst[3 * x + 0] = clamp_u8((298 * c0 + b_add) >> 8);
            dst[3 * x + 1] = clamp_u8((298 * c0 - g_sub) >> 8);
            dst[3 * x + 2] = clamp_u8((298 * c0 + r_add) >> 8);

            dst[3 * x + 3] = clamp_u8((298 * c1 + b_add) >> 8);
            dst[3 * x + 4] = clamp_u8((298 * c1 - g_sub) >> 8);
            dst[3 * x + 5] = clamp_u8((298 * c1 + r_add) >> 8);
        }
    }
}

void ff_grey_to_bgr(const uint8_t *grey, uint32_t w, uint32_t h, uint32_t bytesperline,
                    uint8_t *bgr) {
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *row = grey + (size_t)y * bytesperline;
        uint8_t *dst = bgr + (size_t)y * w * 3;
        for (uint32_t x = 0; x < w; x++) {
            uint8_t g = row[x];
            dst[3 * x + 0] = g;
            dst[3 * x + 1] = g;
            dst[3 * x + 2] = g;
        }
    }
}
