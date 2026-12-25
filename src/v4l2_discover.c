#include "v4l2_discover.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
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
    int   extra;        /* 0: what fastface always used; higher: a later choice */
};

/* Replaced by the tests. */
static const char *g_by_path_dir = V4L2_BY_PATH_DIR;
static const char *g_sys_char = "/sys/dev/char";
static int probe_node(const char *path, struct ff_v4l2_node *n);
static int (*g_probe)(const char *path, struct ff_v4l2_node *n) = probe_node;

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

/* The number in "...-video-index<n>", or -1. */
static int video_index(const char *name) {
    const char *at = strstr(name, "-video-index");
    if (!at) return -1;
    at += strlen("-video-index");
    size_t digits = strspn(at, "0123456789");
    return digits >= 1 && digits <= 2 && !at[digits] ? atoi(at) : -1;
}

static void extract_parent_prefix(const char *name, char *out, size_t out_sz) {
    const char *cut = strstr(name, ":1.");
    if (!cut) {
        cut = strstr(name, "-video-index");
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

/* One line from the USB interface directory of a video device, "" if there is none. */
static void read_attr(dev_t rdev, const char *name, char *out, size_t sz) {
    char path[256];
    out[0] = '\0';
    int n = snprintf(path, sizeof(path), "%s/%u:%u/device/%s", g_sys_char, major(rdev), minor(rdev), name);
    int fd = n > 0 && (size_t)n < sizeof(path) ? open(path, O_RDONLY | O_CLOEXEC) : -1;
    if (fd < 0) return;
    ssize_t r = read(fd, out, sz - 1);
    close(fd);
    out[r > 0 ? r : 0] = '\0';
    out[strcspn(out, "\n")] = '\0';
}

/* The kernel marks a USB device "fixed" from what the firmware says about the port, not
 * from anything the device claims, so a plugged-in camera cannot pretend to be built in. */
static int is_external_camera(dev_t rdev) {
    char val[16];
    read_attr(rdev, "../removable", val, sizeof(val));
    return strncmp(val, "fixed", 5) != 0;
}

/* Does a camera's name say it is the infrared one? "IR" must be a word of its own. */
static int names_infrared(const char *s) {
    int ir = 0;
    while (*s) {
        size_t n = strcspn(s, " \t:;,.-_+/()[]&");
        if ((n == 2 && !strncasecmp(s, "IR", 2)) || (n == 8 && !strncasecmp(s, "infrared", 8))) ir = 1;
        if ((n == 3 && !strncasecmp(s, "RGB", 3)) || (n == 5 && !strncasecmp(s, "color", 5)) ||
            (n == 6 && !strncasecmp(s, "colour", 6))) return 0;
        s += n;
        if (*s) s++;
    }
    return ir;
}

/* Ask a video device what it is. It is never started. Fills in everything but the path and
 * what follows from it. -1: not a camera (metadata devices end here), or no access (errno). */
static int probe_node(const char *path, struct ff_v4l2_node *node) {
    int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }

    struct stat st;
    struct v4l2_capability cap;
    memset(&cap, 0, sizeof(cap));
    if (fstat(fd, &st) != 0 || xioctl(fd, VIDIOC_QUERYCAP, &cap) != 0) {
        close(fd);
        errno = ENODEV;
        return -1;
    }
    node->rdev = st.st_rdev;

    uint32_t caps = (cap.capabilities & V4L2_CAP_DEVICE_CAPS)
                        ? cap.device_caps
                        : cap.capabilities;
    if (!(caps & V4L2_CAP_VIDEO_CAPTURE)) {
        close(fd);
        errno = ENODEV;
        return -1;
    }

    struct v4l2_fmtdesc fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    for (fmt.index = 0; fmt.index < 64 && xioctl(fd, VIDIOC_ENUM_FMT, &fmt) == 0; fmt.index++) {
        switch (fmt.pixelformat) {
            case V4L2_PIX_FMT_GREY:  node->formats |= FF_FMT_GREY; break;
            case V4L2_PIX_FMT_YUYV:  node->formats |= FF_FMT_YUYV; break;
            case V4L2_PIX_FMT_Y16:   node->formats |= FF_FMT_Y16; break;
            case V4L2_PIX_FMT_NV12:  node->formats |= FF_FMT_NV12; break;
            case V4L2_PIX_FMT_MJPEG: node->formats |= FF_FMT_MJPG; break;
            default:                 node->formats |= FF_FMT_OTHER; break;
        }
    }
    close(fd);

    node->is_external = is_external_camera(node->rdev);
    if (node->formats & ~(unsigned)(FF_FMT_GREY | FF_FMT_YUYV)) {
        /* The interface has the full name; the driver's own is cut off after 31 letters. */
        char name[128];
        read_attr(node->rdev, "interface", name, sizeof(name));
        node->named_ir = names_infrared(name[0] ? name : (const char *)cap.card);
    }
    return 0;
}

/* How good a source of infrared images is this? -1 none, 0 what fastface always used (GREY),
 * more: later choices. Y16 and NV12 do not say "infrared" by themselves: Y16 must be all the
 * device has, and NV12, which colour cameras use too, needs a name that says infrared. */
static int ir_rank(const struct ff_v4l2_node *n, int all) {
    const unsigned colour = FF_FMT_YUYV | FF_FMT_MJPG;
    if (n->formats & FF_FMT_GREY) return 0;
    if (!all || (n->formats & colour)) return -1;
    if (n->formats & FF_FMT_Y16) return (n->formats & FF_FMT_NV12) && !n->named_ir ? -1 : 1;
    return (n->formats & FF_FMT_NV12) && n->named_ir ? 2 : -1;
}

static int rgb_rank(const struct ff_v4l2_node *n, int all) {
    if (n->formats & FF_FMT_YUYV) return 0;
    if (!all || n->named_ir || (n->formats & (FF_FMT_GREY | FF_FMT_Y16))) return -1;
    return (n->formats & FF_FMT_MJPG) ? 1 : -1;
}

static int rdev_is(dev_t rdev, const struct ff_camid *id) {
    char vid[8], pid[8], serial[sizeof(id->serial)];
    if (!id->set) return 1;
    read_attr(rdev, "../idVendor", vid, sizeof(vid));
    read_attr(rdev, "../idProduct", pid, sizeof(pid));
    if (!vid[0] || !pid[0] || strtoul(vid, NULL, 16) != id->vid || strtoul(pid, NULL, 16) != id->pid) return 0;
    if (!id->serial[0]) return 1;
    read_attr(rdev, "../serial", serial, sizeof(serial));
    return strcmp(serial, id->serial) == 0;
}

int ff_camera_is(const char *path, const struct ff_camid *id) {
    struct stat st;
    if (!id->set) return 1;
    return path && stat(path, &st) == 0 && S_ISCHR(st.st_mode) && rdev_is(st.st_rdev, id);
}

static int cand_better(const struct v4l2_cand *a, const struct v4l2_cand *b) {
    if (a->is_external != b->is_external) {
        return a->is_external < b->is_external;
    }
    if (a->extra != b->extra) {
        return a->extra < b->extra;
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
    int pair_score = 999;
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
            /* Built-in first, then what fastface always used, then the usual (non-usbv2) alias. */
            int score = 64 * (ir_cands[i].is_external + rgb_cands[j].is_external) +
                        4 * (ir_cands[i].extra + rgb_cands[j].extra) +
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

/* Add the cameras named in by-path: the index0 ones, or (`rest`) all others. */
static size_t collect_by_path(struct ff_v4l2_node *out, size_t n, size_t max, int rest, int *no_access) {
    DIR *dir = opendir(g_by_path_dir);
    if (!dir) return n;
    struct dirent *de;
    while (n < max && (de = readdir(dir)) != NULL) {
        int index = video_index(de->d_name);
        if (de->d_name[0] == '.' || index < 0 || (index != 0) != rest) continue;

        struct ff_v4l2_node *node = &out[n];
        memset(node, 0, sizeof(*node));
        int len = snprintf(node->path, sizeof(node->path), "%s/%s", g_by_path_dir, de->d_name);
        if (len < 0 || (size_t)len >= sizeof(node->path)) continue;
        if (g_probe(node->path, node) != 0) {
            if (no_access && (errno == EACCES || errno == EPERM)) (*no_access)++;
            continue;
        }
        extract_parent_prefix(de->d_name, node->prefix, sizeof(node->prefix));
        node->is_usbv2 = strstr(de->d_name, "usbv2-") != NULL;
        node->index = index;
        n++;
    }
    closedir(dir);
    return n;
}

static size_t collect_dev_video(struct ff_v4l2_node *out, size_t max, int *no_access) {
    size_t n = 0;
    for (int i = 0; i < 16 && n < max; i++) {
        memset(&out[n], 0, sizeof(out[n]));
        snprintf(out[n].path, sizeof(out[n].path), "/dev/video%d", i);
        if (g_probe(out[n].path, &out[n]) == 0) n++;
        else if (no_access && (errno == EACCES || errno == EPERM)) (*no_access)++;
    }
    return n;
}

static void to_cand(const struct ff_v4l2_node *n, int rank, struct v4l2_cand *c) {
    memset(c, 0, sizeof(*c));
    copy_str(c->path, sizeof(c->path), n->path);
    copy_str(c->prefix, sizeof(c->prefix), n->prefix);
    c->rdev = n->rdev;
    c->is_usbv2 = n->is_usbv2;
    c->is_external = n->is_external;
    c->extra = rank + (n->index != 0);
}

/* Choose among by-path names. With `all` unset only what fastface always looked at counts.
 * `only_ir`, if not 0, is the infrared camera that has to be used. */
static void choose(const struct ff_v4l2_node *nodes, size_t n, const struct ff_camhint *hint, int all,
                   dev_t only_ir, struct v4l2_cand *ir, struct v4l2_cand *rgb) {
    static const struct ff_camhint any;
    struct v4l2_cand *irs = calloc(2 * MAX_V4L2_CANDS, sizeof(*irs)), *rgbs = irs ? irs + MAX_V4L2_CANDS : NULL;
    size_t n_ir = 0, n_rgb = 0;
    ir->path[0] = rgb->path[0] = '\0';
    if (!irs) return;
    if (!hint) hint = &any;
    for (size_t i = 0; i < n; i++) {
        if (!all && nodes[i].index != 0) continue;
        int r = ir_rank(&nodes[i], all);
        if (r >= 0 && n_ir < MAX_V4L2_CANDS && (!only_ir || nodes[i].rdev == only_ir) &&
            rdev_is(nodes[i].rdev, &hint->ir)) to_cand(&nodes[i], r, &irs[n_ir++]);
        r = rgb_rank(&nodes[i], all);
        if (r >= 0 && n_rgb < MAX_V4L2_CANDS && rdev_is(nodes[i].rdev, &hint->rgb)) to_cand(&nodes[i], r, &rgbs[n_rgb++]);
    }
    const struct v4l2_cand *best_ir = NULL, *best_rgb = NULL;
    pick_best(irs, n_ir, rgbs, n_rgb, &best_ir, &best_rgb);
    if (best_ir) *ir = *best_ir;
    if (best_ir && best_rgb) *rgb = *best_rgb;
    free(irs);
}

/* Without by-path names: the first of each kind. */
static void choose_first(const struct ff_v4l2_node *nodes, size_t n, const struct ff_camhint *hint, int all,
                         struct v4l2_cand *ir, struct v4l2_cand *rgb) {
    static const struct ff_camhint any;
    ir->path[0] = rgb->path[0] = '\0';
    ir->rdev = 0;
    if (!hint) hint = &any;
    for (size_t i = 0; i < n; i++) {
        if (!ir->path[0] && ir_rank(&nodes[i], all) >= 0 && rdev_is(nodes[i].rdev, &hint->ir)) to_cand(&nodes[i], 0, ir);
        if (!rgb->path[0] && rgb_rank(&nodes[i], all) >= 0 && rdev_is(nodes[i].rdev, &hint->rgb) &&
            (ir->rdev == 0 || nodes[i].rdev != ir->rdev)) to_cand(&nodes[i], 0, rgb);
    }
}

static int by_path_order(const void *a, const void *b) {
    return strcmp(((const struct ff_v4l2_node *)a)->path, ((const struct ff_v4l2_node *)b)->path);
}

int ff_v4l2_discover_with(const struct ff_camhint *hint, char *rgb_out, size_t rgb_sz, char *ir_out, size_t ir_sz) {
    copy_str(rgb_out, rgb_sz, "");
    copy_str(ir_out, ir_sz, "");
    struct ff_v4l2_node *nodes = calloc(FF_V4L2_MAX_NODES, sizeof(*nodes));
    if (!nodes) return -1;
    struct v4l2_cand ir, rgb;

    /* What fastface always looked at comes first, alone. If that has both cameras, it is the
     * answer, whatever else there is, and the other devices are not even opened. */
    size_t n = collect_by_path(nodes, 0, FF_V4L2_MAX_NODES, 0, NULL);
    choose(nodes, n, hint, 0, 0, &ir, &rgb);
    if (!ir.path[0] || !rgb.path[0]) {
        n = collect_by_path(nodes, n, FF_V4L2_MAX_NODES, 1, NULL);
        qsort(nodes, n, sizeof(*nodes), by_path_order);
        choose(nodes, n, hint, 1, ir.path[0] ? ir.rdev : 0, &ir, &rgb);
    }
    if (!ir.path[0]) {
        n = collect_dev_video(nodes, FF_V4L2_MAX_NODES, NULL);
        choose_first(nodes, n, hint, 0, &ir, &rgb);
        if (!ir.path[0]) choose_first(nodes, n, hint, 1, &ir, &rgb);
    }
    free(nodes);
    if (!ir.path[0] || (hint && hint->rgb.set && !rgb.path[0])) return -1;
    copy_str(ir_out, ir_sz, ir.path);
    copy_str(rgb_out, rgb_sz, rgb.path);
    return 0;
}

int ff_v4l2_discover(char *rgb_out, size_t rgb_sz, char *ir_out, size_t ir_sz) {
    struct ff_camhint hint;
    if (ff_camhint_load(FF_CAMERAS_CONF, 0, &hint) == FF_CAMPIN_BAD) {
        copy_str(rgb_out, rgb_sz, "");
        copy_str(ir_out, ir_sz, "");
        fprintf(stderr, "%s is not usable: no cameras\n", FF_CAMERAS_CONF);
        return -1;
    }
    return ff_v4l2_discover_with(&hint, rgb_out, rgb_sz, ir_out, ir_sz);
}

size_t ff_v4l2_list(struct ff_v4l2_node *out, size_t max, int *no_access) {
    int denied = 0;
    size_t n = collect_by_path(out, 0, max, 0, &denied);
    n = collect_by_path(out, n, max, 1, &denied);
    if (n == 0) n = collect_dev_video(out, max, &denied);
    qsort(out, n, sizeof(*out), by_path_order);
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {           /* each device once, under its first name */
        size_t j = 0;
        while (j < k && out[j].rdev != out[i].rdev) j++;
        if (j == k) out[k++] = out[i];
    }
    if (no_access) *no_access = denied;
    return k;
}
