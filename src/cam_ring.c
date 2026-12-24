#include "cam_ring.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <math.h>
#include <poll.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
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

static void cam_dev_close(struct ff_cam_dev *c) {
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

static void *cam_open_thread(void *arg) {
    struct ff_cam_dev *c = (struct ff_cam_dev *)arg;
    c->open_rc = -1;
    c->fd = -1;
    c->nbufs = 0;
    c->t_open_start = ff_now_ms();

    c->fd = open(c->path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (c->fd < 0) {
        fprintf(stderr, "[%s] open(%s) failed: %s\n", c->name, c->path, strerror(errno));
        return NULL;
    }
    c->t_opened = ff_now_ms();

    struct v4l2_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = c->width;
    fmt.fmt.pix.height = c->height;
    fmt.fmt.pix.pixelformat = c->pixfmt;
    fmt.fmt.pix.field = V4L2_FIELD_NONE;
    if (xioctl(c->fd, VIDIOC_S_FMT, &fmt) < 0) {
        fprintf(stderr, "[%s] VIDIOC_S_FMT failed: %s\n", c->name, strerror(errno));
        cam_dev_close(c);
        return NULL;
    }
    /*
     * VIDIOC_S_FMT may legitimately adjust the format, and a hostile or unexpected
     * USB device can advertise anything. Downstream code indexes frames as
     * height * bytesperline inside fixed-size buffers, so reject any negotiated
     * format that would not fit rather than trusting it.
     */
    {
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
            return NULL;
        }
    }
    c->width = fmt.fmt.pix.width;
    c->height = fmt.fmt.pix.height;
    c->pixfmt = fmt.fmt.pix.pixelformat;
    c->bytesperline = fmt.fmt.pix.bytesperline;

    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count = FF_V4L2_BUFFERS;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;
    if (xioctl(c->fd, VIDIOC_REQBUFS, &req) < 0) {
        fprintf(stderr, "[%s] VIDIOC_REQBUFS failed: %s\n", c->name, strerror(errno));
        cam_dev_close(c);
        return NULL;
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
            return NULL;
        }
        c->bufs[i].length = buf.length;
        c->bufs[i].start = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED,
                                c->fd, buf.m.offset);
        if (c->bufs[i].start == MAP_FAILED) {
            fprintf(stderr, "[%s] mmap(%d) failed: %s\n", c->name, i, strerror(errno));
            cam_dev_close(c);
            return NULL;
        }
        if (xioctl(c->fd, VIDIOC_QBUF, &buf) < 0) {
            fprintf(stderr, "[%s] VIDIOC_QBUF(%d) failed: %s\n", c->name, i, strerror(errno));
            cam_dev_close(c);
            return NULL;
        }
    }

    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (xioctl(c->fd, VIDIOC_STREAMON, &type) < 0) {
        fprintf(stderr, "[%s] VIDIOC_STREAMON failed: %s\n", c->name, strerror(errno));
        cam_dev_close(c);
        return NULL;
    }
    c->t_streamon = ff_now_ms();
    c->open_rc = 0;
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
    double ktime_ms;
    double arrive_ms;
    double luma;
    uint8_t data[FF_IR_BYTES];
};

struct latest_rgb {
    int valid;
    uint32_t w;
    uint32_t h;
    uint32_t bpl;
    uint32_t bytesused;
    double ktime_ms;
    double arrive_ms;
    double luma;
    uint8_t data[FF_RGB_BYTES];
};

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
    slot->ir_ktime_ms = ir->ktime_ms;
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
}

static int same_instant(const struct ff_cam_ring *r, const struct latest_ir *ir,
                        const struct latest_rgb *rgb) {
    return ir->valid && rgb->valid && rgb->luma >= r->dark_luma_thresh &&
           fabs(rgb->ktime_ms - ir->ktime_ms) <= FF_SYNC_TOL_MS;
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

static void *capture_thread_fn(void *arg) {
    struct ff_cam_ring *r = (struct ff_cam_ring *)arg;
    struct latest_ir *ir = calloc(1, sizeof(*ir));
    struct latest_rgb *rgb = calloc(1, sizeof(*rgb));
    if (!ir || !rgb) {
        free(ir);
        free(rgb);
        return NULL;
    }

    for (;;) {
        pthread_mutex_lock(&r->mu);
        int stopping = r->stop_flag;
        pthread_mutex_unlock(&r->mu);
        if (stopping) break;

        struct pollfd pfds[2];
        int is_ir[2];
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

        int pr = poll(pfds, nfds, 50);
        if (pr <= 0) continue;

        for (nfds_t p = 0; p < nfds; p++) {
            if (!(pfds[p].revents & POLLIN)) {
                /* Unplugged: poll no longer waits, so do not spin until we are stopped. */
                if (pfds[p].revents) (void)poll(NULL, 0, 10);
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
            if (buf.bytesused > c->bufs[buf.index].length ||
                buf.bytesused < frame_bytes || frame_bytes > max_bytes ||
                (buf.flags & V4L2_BUF_FLAG_ERROR)) {
                /* Short, oversized or corrupt frame: drop it instead of reading past valid data. */
                (void)xioctl(c->fd, VIDIOC_QBUF, &buf);
                continue;
            }
            size_t copy_bytes = frame_bytes;
            double luma = compute_luma(c->pixfmt, src, copy_bytes);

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
                ir->valid = 1;
                ir->emitted = 0;
                ir->paired = 0;
                ir->w = c->width;
                ir->h = c->height;
                ir->bpl = c->bytesperline;
                ir->bytesused = (uint32_t)copy_bytes;
                ir->ktime_ms = ktime;
                ir->arrive_ms = arrive;
                ir->luma = luma;
                memcpy(ir->data, src, copy_bytes);
            } else {
                rgb->valid = 1;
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

            if (is_ir[p]) on_ir_frame(r, ir, rgb);
            else on_rgb_frame(r, ir, rgb);
        }
    }

    free(ir);
    free(rgb);
    return NULL;
}

int ff_cam_ring_start(struct ff_cam_ring *r, const char *rgb_path, const char *ir_path,
                      double dark_luma_thresh) {
    /* The slots are 13 MB: touching them all here would hold up opening the cameras.
     * emit_slot sets every field of a slot, and nothing reads one before that. */
    int late_pairs = r->late_pairs;
    memset(r, 0, offsetof(struct ff_cam_ring, slots));
    r->head = r->tail = r->seq = r->dropped = r->paired_count = r->ir_only_count = 0;
    r->late_pairs = late_pairs;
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

    if (pthread_mutex_init(&r->mu, NULL) != 0) return -1;
    if (pthread_cond_init(&r->cv, NULL) != 0) {
        pthread_mutex_destroy(&r->mu);
        return -1;
    }

    r->t_open_start = ff_now_ms();

    pthread_t t_rgb, t_ir;
    int rc_rgb = -1, rc_ir = -1;
    if (rgb_path && rgb_path[0]) {
        rc_rgb = pthread_create(&t_rgb, NULL, cam_open_thread, &r->rgb);
    }
    if (ir_path && ir_path[0]) {
        rc_ir = pthread_create(&t_ir, NULL, cam_open_thread, &r->ir);
    }
    if (rc_rgb == 0) pthread_join(t_rgb, NULL);
    if (rc_ir == 0) pthread_join(t_ir, NULL);

    r->t_open_done = ff_now_ms();

    if (r->ir.open_rc != 0) {
        fprintf(stderr, "ff_cam_ring_start: IR camera required but failed to open.\n");
        cam_dev_close(&r->rgb);
        cam_dev_close(&r->ir);
        pthread_cond_destroy(&r->cv);
        pthread_mutex_destroy(&r->mu);
        return -1;
    }

    if (pthread_create(&r->cap_thread, NULL, capture_thread_fn, r) != 0) {
        fprintf(stderr, "ff_cam_ring_start: failed to start capture thread.\n");
        cam_dev_close(&r->rgb);
        cam_dev_close(&r->ir);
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

void ff_cam_ring_stop(struct ff_cam_ring *r) {
    pthread_mutex_lock(&r->mu);
    r->stop_flag = 1;
    pthread_cond_broadcast(&r->cv);
    pthread_mutex_unlock(&r->mu);

    if (r->cap_started) {
        pthread_join(r->cap_thread, NULL);
        r->cap_started = 0;
    }
    cam_dev_close(&r->rgb);
    cam_dev_close(&r->ir);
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
