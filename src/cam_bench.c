#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define NUM_BUFFERS 4

struct cam_buf {
    void *start;
    size_t length;
};

struct cam {
    const char *name;
    const char *path;
    int fd;
    uint32_t width;
    uint32_t height;
    uint32_t pixfmt;
    uint32_t bytesperline;
    struct cam_buf bufs[NUM_BUFFERS];
    int nbufs;
    int frames;
    double t_open_start;
    double t_opened;
    double t_streamon;
    double t_first_frame;
    double t_last_frame;
    double last_ktime_ms;
};

static double now_ms(void) {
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

static double mean_luma(const struct cam *c, const uint8_t *data, size_t len) {
    uint64_t sum = 0;
    uint64_t count = 0;
    if (c->pixfmt == V4L2_PIX_FMT_GREY) {
        size_t step = 4;
        for (size_t i = 0; i < len; i += step) {
            sum += data[i];
            count++;
        }
    } else if (c->pixfmt == V4L2_PIX_FMT_YUYV) {
        /* Y bytes are at even indices */
        size_t step = 8;
        for (size_t i = 0; i < len; i += step) {
            sum += data[i];
            count++;
        }
    }
    return count ? (double)sum / (double)count : 0.0;
}

static int cam_open_and_start(struct cam *c) {
    c->fd = -1;
    c->t_open_start = now_ms();

    c->fd = open(c->path, O_RDWR | O_NONBLOCK);
    if (c->fd < 0) {
        fprintf(stderr, "[%s] open(%s) failed: %s\n", c->name, c->path, strerror(errno));
        return -1;
    }
    c->t_opened = now_ms();

    struct v4l2_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = c->width;
    fmt.fmt.pix.height = c->height;
    fmt.fmt.pix.pixelformat = c->pixfmt;
    fmt.fmt.pix.field = V4L2_FIELD_NONE;
    if (xioctl(c->fd, VIDIOC_S_FMT, &fmt) < 0) {
        fprintf(stderr, "[%s] VIDIOC_S_FMT failed: %s\n", c->name, strerror(errno));
        return -1;
    }
    c->width = fmt.fmt.pix.width;
    c->height = fmt.fmt.pix.height;
    c->pixfmt = fmt.fmt.pix.pixelformat;
    c->bytesperline = fmt.fmt.pix.bytesperline;

    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count = NUM_BUFFERS;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;
    if (xioctl(c->fd, VIDIOC_REQBUFS, &req) < 0) {
        fprintf(stderr, "[%s] VIDIOC_REQBUFS failed: %s\n", c->name, strerror(errno));
        return -1;
    }
    c->nbufs = (int)req.count;

    for (int i = 0; i < c->nbufs; i++) {
        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = (uint32_t)i;
        if (xioctl(c->fd, VIDIOC_QUERYBUF, &buf) < 0) {
            fprintf(stderr, "[%s] VIDIOC_QUERYBUF(%d) failed: %s\n", c->name, i, strerror(errno));
            return -1;
        }
        c->bufs[i].length = buf.length;
        c->bufs[i].start = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED,
                                c->fd, buf.m.offset);
        if (c->bufs[i].start == MAP_FAILED) {
            fprintf(stderr, "[%s] mmap(%d) failed: %s\n", c->name, i, strerror(errno));
            return -1;
        }
        if (xioctl(c->fd, VIDIOC_QBUF, &buf) < 0) {
            fprintf(stderr, "[%s] VIDIOC_QBUF(%d) failed: %s\n", c->name, i, strerror(errno));
            return -1;
        }
    }

    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (xioctl(c->fd, VIDIOC_STREAMON, &type) < 0) {
        fprintf(stderr, "[%s] VIDIOC_STREAMON failed: %s\n", c->name, strerror(errno));
        return -1;
    }
    c->t_streamon = now_ms();

    printf("[%s] opened=%s %ux%u fourcc=%.4s | open=%.1fms setup+streamon=%.1fms\n",
           c->name, c->path, c->width, c->height, (const char *)&c->pixfmt,
           c->t_opened - c->t_open_start, c->t_streamon - c->t_opened);
    return 0;
}

static void cam_close(struct cam *c) {
    if (c->fd >= 0) {
        enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        xioctl(c->fd, VIDIOC_STREAMOFF, &type);
        for (int i = 0; i < c->nbufs; i++) {
            if (c->bufs[i].start && c->bufs[i].start != MAP_FAILED) {
                munmap(c->bufs[i].start, c->bufs[i].length);
            }
        }
        close(c->fd);
        c->fd = -1;
    }
}

int main(int argc, char **argv) {
    int duration_ms = 2000;
    const char *rgb_path = "/dev/video1";
    const char *ir_path = "/dev/video3";

    if (argc > 1) duration_ms = atoi(argv[1]);
    if (duration_ms < 200) duration_ms = 200;

    struct cam cams[2];
    memset(cams, 0, sizeof(cams));

    cams[0].name = "RGB";
    cams[0].path = rgb_path;
    cams[0].width = 640;
    cams[0].height = 480;
    cams[0].pixfmt = V4L2_PIX_FMT_YUYV;

    cams[1].name = "IR ";
    cams[1].path = ir_path;
    cams[1].width = 640;
    cams[1].height = 360;
    cams[1].pixfmt = V4L2_PIX_FMT_GREY;

    double t0 = now_ms();
    int active = 0;
    for (int i = 0; i < 2; i++) {
        if (cam_open_and_start(&cams[i]) == 0) {
            active++;
        } else {
            cam_close(&cams[i]);
        }
    }
    if (active == 0) {
        fprintf(stderr, "No cameras opened.\n");
        return 1;
    }

    printf("--- streaming for %d ms ---\n", duration_ms);
    double deadline = t0 + (double)duration_ms;

    while (now_ms() < deadline) {
        struct pollfd pfds[2];
        int map[2];
        nfds_t nfds = 0;
        for (int i = 0; i < 2; i++) {
            if (cams[i].fd >= 0) {
                pfds[nfds].fd = cams[i].fd;
                pfds[nfds].events = POLLIN;
                pfds[nfds].revents = 0;
                map[nfds] = i;
                nfds++;
            }
        }
        int r = poll(pfds, nfds, 100);
        if (r <= 0) continue;

        for (nfds_t p = 0; p < nfds; p++) {
            if (!(pfds[p].revents & POLLIN)) continue;
            struct cam *c = &cams[map[p]];
            struct v4l2_buffer buf;
            memset(&buf, 0, sizeof(buf));
            buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            buf.memory = V4L2_MEMORY_MMAP;
            if (xioctl(c->fd, VIDIOC_DQBUF, &buf) < 0) {
                if (errno == EAGAIN) continue;
                fprintf(stderr, "[%s] VIDIOC_DQBUF failed: %s\n", c->name, strerror(errno));
                continue;
            }
            double t = now_ms();
            double ktime = tv_to_ms(buf.timestamp);
            double luma = mean_luma(c, (const uint8_t *)c->bufs[buf.index].start, buf.bytesused);
            double dt = (c->frames == 0) ? (t - c->t_open_start) : (t - c->t_last_frame);
            if (c->frames == 0) c->t_first_frame = t;
            c->t_last_frame = t;
            c->last_ktime_ms = ktime;
            c->frames++;

            double pair_delta = (cams[0].frames > 0 && cams[1].frames > 0)
                                ? (cams[0].last_ktime_ms - cams[1].last_ktime_ms)
                                : 0.0;

            printf("[%s] #%02d  t=%.1fms  dt=%.1fms  luma=%.1f  bytes=%u  rgb-ir_dt=%+.1fms\n",
                   c->name, c->frames, t - t0, dt, luma, buf.bytesused, pair_delta);

            if (xioctl(c->fd, VIDIOC_QBUF, &buf) < 0) {
                fprintf(stderr, "[%s] VIDIOC_QBUF failed: %s\n", c->name, strerror(errno));
            }
        }
    }

    printf("--- summary ---\n");
    for (int i = 0; i < 2; i++) {
        struct cam *c = &cams[i];
        if (c->fd >= 0) {
            double span_s = (c->frames > 1) ? (c->t_last_frame - c->t_first_frame) / 1000.0 : 0.0;
            double fps = (span_s > 0.0) ? (double)(c->frames - 1) / span_s : 0.0;
            printf("[%s] frames=%d  first_frame=%.1fms (from open)  effective_fps=%.2f\n",
                   c->name, c->frames,
                   c->frames ? (c->t_first_frame - c->t_open_start) : -1.0,
                   fps);
        }
        cam_close(c);
    }
    return 0;
}
