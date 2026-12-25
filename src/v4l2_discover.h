#ifndef FASTFACE_V4L2_DISCOVER_H
#define FASTFACE_V4L2_DISCOVER_H

#include "device_store.h"

#include <stddef.h>
#include <sys/types.h>

#define FF_FMT_GREY  0x01u
#define FF_FMT_YUYV  0x02u
#define FF_FMT_Y16   0x04u
#define FF_FMT_NV12  0x08u
#define FF_FMT_MJPG  0x10u
#define FF_FMT_OTHER 0x20u

#define FF_V4L2_MAX_NODES 64

/* A video device that delivers images. */
struct ff_v4l2_node {
    char     path[512];
    char     prefix[256];   /* the part of the by-path name shared by one USB device */
    dev_t    rdev;
    int      index;         /* n in "-video-index<n>" */
    int      is_usbv2;      /* the second by-path name of the same device */
    int      is_external;   /* not known to be built in */
    int      named_ir;      /* its name says infrared; only looked up for formats other than GREY and YUYV */
    unsigned formats;       /* FF_FMT_* */
};

/* Find the infrared camera and the colour camera that goes with it, by stable name
 * (/dev/v4l/by-path), or /dev/video* where there are none.
 *
 * GREY infrared and YUYV colour on "-video-index0" come first: if they are there, nothing else
 * is considered. Otherwise also other indexes, Y16 or NV12 infrared and MJPG colour. Devices
 * that only deliver metadata are never cameras. Built-in cameras beat plugged-in ones.
 *
 * Obeys /etc/fastface/cameras.conf (device_store.h): a camera it names and that is not there
 * means failure, not another camera.
 *
 * Returns 0 if at least IR was found (rgb_out may be empty if absent),
 * or -1 if no IR camera was found. */
int ff_v4l2_discover(char *rgb_out, size_t rgb_sz, char *ir_out, size_t ir_sz);

/* The same with these limits, or none (NULL), instead of the file's. */
int ff_v4l2_discover_with(const struct ff_camhint *hint, char *rgb_out, size_t rgb_sz, char *ir_out, size_t ir_sz);

/* Is the device at `path` the one `id` describes? Always, if `id` is not set. */
int ff_camera_is(const char *path, const struct ff_camid *id);

/* Every camera, once each. *no_access: how many devices could not be opened for lack of permission. */
size_t ff_v4l2_list(struct ff_v4l2_node *out, size_t max, int *no_access);

#endif /* FASTFACE_V4L2_DISCOVER_H */
