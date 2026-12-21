#ifndef FASTFACE_V4L2_DISCOVER_H
#define FASTFACE_V4L2_DISCOVER_H

#include <stddef.h>

/* Discover stable V4L2 paths (preferring /dev/v4l/by-path/ *-video-index0)
 * matching an IR capture node (V4L2_PIX_FMT_GREY) and a companion RGB node
 * (V4L2_PIX_FMT_YUYV) sharing the same USB parent device. Falls back to
 * /dev/video* if by-path symlinks are unavailable.
 *
 * Returns 0 if at least IR was found (rgb_out may be empty if absent),
 * or -1 if no IR camera was found. */
int ff_v4l2_discover(char *rgb_out, size_t rgb_sz, char *ir_out, size_t ir_sz);

#endif /* FASTFACE_V4L2_DISCOVER_H */
