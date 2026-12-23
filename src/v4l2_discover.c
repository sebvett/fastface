#include "v4l2_discover.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#define V4L2_BY_PATH_DIR "/dev/v4l/by-path"
#define MAX_V4L2_CANDS   32
#define MAX_PATH_LEN     512
#define MAX_PREFIX_LEN   256

struct v4l2_cand {
    char  path[MAX_PATH_LEN];
    char  prefix[MAX_PREFIX_LEN];
    dev_t rdev;
    int   is_usbv2;
    int   is_external;  /* not known to be built in */
};

static int xioctl(int fd, unsigned long req, void *arg) {
    int r;
    do {
        r = ioctl(fd, req, arg);
    } while (r == -1 && errno == EINTR);
    return r;
}

static void copy_str(char *dst, size_t dst_sz, const char *src) {
    if (!dst || dst_sz == 0) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t len = strlen(src);
    if (len >= dst_sz) {
        len = dst_sz - 1;
    }
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static int ends_with(const char *s, const char *suffix) {
    size_t slen = strlen(s);
    size_t tlen = strlen(suffix);
    if (slen < tlen) {
        return 0;
    }
    return strcmp(s + slen - tlen, suffix) == 0;
}

static void extract_parent_prefix(const char *name, char *out, size_t out_sz) {
    const char *cut = strstr(name, ":1.");
    if (!cut) {
        cut = strstr(name, "-video-index0");
    }
    if (!cut) {
        out[0] = '\0';
        return;
    }
    size_t len = (size_t)(cut - name);
    if (cut[0] == ':') {
        /* Include trailing ':' (e.g., "pci-0000:00:14.0-usb-0:8:"). */
        len += 1;
    }
    if (len >= out_sz) {
        len = out_sz - 1;
    }
    memcpy(out, name, len);
    out[len] = '\0';
}

/* The kernel marks a USB device "fixed" from what the firmware says about the port, not
 * from anything the device claims, so a plugged-in camera cannot pretend to be built in. */
static int is_external_camera(dev_t rdev) {
    char path[128], val[16] = {0};
    snprintf(path, sizeof(path), "/sys/dev/char/%u:%u/device/../removable", major(rdev), minor(rdev));
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 1;
    ssize_t n = read(fd, val, sizeof(val) - 1);
    close(fd);
    return !(n >= 5 && strncmp(val, "fixed", 5) == 0);
}

/* Probe a V4L2 node. Sets *has_grey / *has_yuyv and *rdev_out on success.
 * Always closes the opened fd before returning. */
static int probe_node(const char *path, int *has_grey, int *has_yuyv, dev_t *rdev_out) {
    *has_grey = 0;
    *has_yuyv = 0;
    *rdev_out = 0;

    int fd = open(path, O_RDWR | O_NONBLOCK);
    if (fd < 0) {
        return -1;
    }

    struct stat st;
    if (fstat(fd, &st) == 0) {
        *rdev_out = st.st_rdev;
    }

    struct v4l2_capability cap;
    memset(&cap, 0, sizeof(cap));
    if (xioctl(fd, VIDIOC_QUERYCAP, &cap) != 0) {
        close(fd);
        return -1;
    }

    uint32_t caps = (cap.capabilities & V4L2_CAP_DEVICE_CAPS)
                        ? cap.device_caps
                        : cap.capabilities;
    if (!(caps & V4L2_CAP_VIDEO_CAPTURE)) {
        close(fd);
        return -1;
    }

    struct v4l2_fmtdesc fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    for (fmt.index = 0; xioctl(fd, VIDIOC_ENUM_FMT, &fmt) == 0; fmt.index++) {
        if (fmt.pixelformat == V4L2_PIX_FMT_GREY) {
            *has_grey = 1;
        } else if (fmt.pixelformat == V4L2_PIX_FMT_YUYV) {
            *has_yuyv = 1;
        }
    }

    close(fd);
    return 0;
}

static int cand_better(const struct v4l2_cand *a, const struct v4l2_cand *b) {
    if (a->is_external != b->is_external) {
        return a->is_external < b->is_external;
    }
    if (a->is_usbv2 != b->is_usbv2) {
        return a->is_usbv2 < b->is_usbv2;
    }
    return strcmp(a->path, b->path) < 0;
}

static void pick_best(const struct v4l2_cand *ir_cands, size_t n_ir,
                      const struct v4l2_cand *rgb_cands, size_t n_rgb,
                      const struct v4l2_cand **best_ir,
                      const struct v4l2_cand **best_rgb) {
    *best_ir = NULL;
    *best_rgb = NULL;

    /* Pass 1: prefer distinct IR + RGB sharing the same USB parent prefix. */
    int pair_score = 99;
    for (size_t i = 0; i < n_ir; i++) {
        if (ir_cands[i].prefix[0] == '\0') {
            continue;
        }
        for (size_t j = 0; j < n_rgb; j++) {
            if (rgb_cands[j].prefix[0] == '\0') {
                continue;
            }
            if (ir_cands[i].rdev != 0 && ir_cands[i].rdev == rgb_cands[j].rdev) {
                continue;
            }
            if (strcmp(ir_cands[i].prefix, rgb_cands[j].prefix) != 0) {
                continue;
            }
            /* Built-in first, then the usual (non-usbv2) alias. */
            int score = 4 * (ir_cands[i].is_external + rgb_cands[j].is_external) +
                        ir_cands[i].is_usbv2 + rgb_cands[j].is_usbv2;
            if (!*best_ir || score < pair_score ||
                (score == pair_score &&
                 strcmp(ir_cands[i].path, (*best_ir)->path) < 0)) {
                *best_ir = &ir_cands[i];
                *best_rgb = &rgb_cands[j];
                pair_score = score;
            }
        }
    }
    if (*best_ir) {
        return;
    }

    /* Pass 2: best standalone IR candidate (prefer non-usbv2). */
    for (size_t i = 0; i < n_ir; i++) {
        if (!*best_ir || cand_better(&ir_cands[i], *best_ir)) {
            *best_ir = &ir_cands[i];
        }
    }

    /* Best standalone RGB candidate (prefer distinct device from chosen IR). */
    for (size_t j = 0; j < n_rgb; j++) {
        if (*best_ir && (*best_ir)->rdev != 0 &&
            rgb_cands[j].rdev == (*best_ir)->rdev) {
            continue;
        }
        if (!*best_rgb || cand_better(&rgb_cands[j], *best_rgb)) {
            *best_rgb = &rgb_cands[j];
        }
    }
}

static int discover_by_path(char *rgb_out, size_t rgb_sz, char *ir_out, size_t ir_sz) {
    DIR *dir = opendir(V4L2_BY_PATH_DIR);
    if (!dir) {
        return -1;
    }

    struct v4l2_cand ir_cands[MAX_V4L2_CANDS];
    struct v4l2_cand rgb_cands[MAX_V4L2_CANDS];
    size_t n_ir = 0;
    size_t n_rgb = 0;

    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        if (de->d_name[0] == '.' || !ends_with(de->d_name, "-video-index0")) {
            continue;
        }

        char full[MAX_PATH_LEN];
        int n = snprintf(full, sizeof(full), "%s/%s", V4L2_BY_PATH_DIR, de->d_name);
        if (n < 0 || (size_t)n >= sizeof(full)) {
            continue;
        }

        int has_grey = 0;
        int has_yuyv = 0;
        dev_t rdev = 0;
        if (probe_node(full, &has_grey, &has_yuyv, &rdev) != 0) {
            continue;
        }

        char prefix[MAX_PREFIX_LEN];
        extract_parent_prefix(de->d_name, prefix, sizeof(prefix));
        int is_usbv2 = (strstr(de->d_name, "usbv2-") != NULL) ? 1 : 0;
        int is_external = is_external_camera(rdev);

        if (has_grey && n_ir < MAX_V4L2_CANDS) {
            copy_str(ir_cands[n_ir].path, sizeof(ir_cands[n_ir].path), full);
            copy_str(ir_cands[n_ir].prefix, sizeof(ir_cands[n_ir].prefix), prefix);
            ir_cands[n_ir].rdev = rdev;
            ir_cands[n_ir].is_usbv2 = is_usbv2;
            ir_cands[n_ir].is_external = is_external;
            n_ir++;
        }
        if (has_yuyv && n_rgb < MAX_V4L2_CANDS) {
            copy_str(rgb_cands[n_rgb].path, sizeof(rgb_cands[n_rgb].path), full);
            copy_str(rgb_cands[n_rgb].prefix, sizeof(rgb_cands[n_rgb].prefix), prefix);
            rgb_cands[n_rgb].rdev = rdev;
            rgb_cands[n_rgb].is_usbv2 = is_usbv2;
            rgb_cands[n_rgb].is_external = is_external;
            n_rgb++;
        }
    }
    closedir(dir);

    if (n_ir == 0) {
        return -1;
    }

    const struct v4l2_cand *best_ir = NULL;
    const struct v4l2_cand *best_rgb = NULL;
    pick_best(ir_cands, n_ir, rgb_cands, n_rgb, &best_ir, &best_rgb);
    if (!best_ir) {
        return -1;
    }

    copy_str(ir_out, ir_sz, best_ir->path);
    copy_str(rgb_out, rgb_sz, best_rgb ? best_rgb->path : "");
    return 0;
}

static int discover_dev_video(char *rgb_out, size_t rgb_sz, char *ir_out, size_t ir_sz) {
    char best_ir[MAX_PATH_LEN] = {0};
    char best_rgb[MAX_PATH_LEN] = {0};
    dev_t ir_rdev = 0;

    for (int i = 0; i < 16; i++) {
        char path[64];
        snprintf(path, sizeof(path), "/dev/video%d", i);

        int has_grey = 0;
        int has_yuyv = 0;
        dev_t rdev = 0;
        if (probe_node(path, &has_grey, &has_yuyv, &rdev) != 0) {
            continue;
        }
        if (has_grey && best_ir[0] == '\0') {
            copy_str(best_ir, sizeof(best_ir), path);
            ir_rdev = rdev;
        }
        if (has_yuyv && best_rgb[0] == '\0' && (ir_rdev == 0 || rdev != ir_rdev)) {
            copy_str(best_rgb, sizeof(best_rgb), path);
        }
    }

    if (best_ir[0] == '\0') {
        return -1;
    }

    copy_str(ir_out, ir_sz, best_ir);
    copy_str(rgb_out, rgb_sz, best_rgb);
    return 0;
}

int ff_v4l2_discover(char *rgb_out, size_t rgb_sz, char *ir_out, size_t ir_sz) {
    if (rgb_out && rgb_sz > 0) {
        rgb_out[0] = '\0';
    }
    if (ir_out && ir_sz > 0) {
        ir_out[0] = '\0';
    }

    if (discover_by_path(rgb_out, rgb_sz, ir_out, ir_sz) == 0) {
        return 0;
    }
    return discover_dev_video(rgb_out, rgb_sz, ir_out, ir_sz);
}
