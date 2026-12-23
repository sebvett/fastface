#ifndef FASTFACE_DEVICE_STORE_H
#define FASTFACE_DEVICE_STORE_H

#include <stddef.h>
#include <sys/types.h>

/*
 * Per-user record of the cameras a face was set up with, and their calibration:
 *   <dir>/<user>.cam   "ir=<path>\nrgb=<path>\n"
 *   <dir>/<user>.cal   struct ff_parallax_cal
 * Written by root (fastface-enroll-helper, after polkit re-authenticates the user), only
 * read by the daemon. Per user, so one account cannot change another's.
 *
 * The paths name physical ports. That stops a plugged-in device from standing in for the
 * built-in cameras; it does not stop someone who opens the laptop.
 */
#define FF_DEFAULT_DEVICES_DIR "/var/lib/fastface/devices"

enum ff_campin {
    FF_CAMPIN_BAD  = -1, /* present but unusable: refuse, do not go looking for cameras */
    FF_CAMPIN_NONE = 0,
    FF_CAMPIN_OK   = 1,
};

/* <dir>/<user><ext>. Returns -1 for names that could leave the directory. */
int ff_device_file(const char *dir, const char *user, const char *ext, char *out, size_t out_sz);

/* A stable /dev/v4l/by-path name (the only kind worth remembering). */
int ff_camera_path_stable(const char *path);

/* The file must be a regular file owned by `owner` and writable by nobody else. */
enum ff_campin ff_campin_load(const char *file, uid_t owner, char *rgb, size_t rgb_sz,
                              char *ir, size_t ir_sz);

/* Atomically write `len` bytes to `file`, mode 0644. */
int ff_write_public_file(const char *file, const void *data, size_t len);

int ff_campin_save(const char *file, const char *rgb, const char *ir);

#endif /* FASTFACE_DEVICE_STORE_H */
