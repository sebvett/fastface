#define _GNU_SOURCE

#include "cam_ring.h"
#include "device_store.h"
#include "enhanced.h"
#include "face_pipe.h"
#include "gesture.h"
#include "liveness.h"
#include "presence.h"
#include "proto.h"
#include "tpm_seal.h"
#include "v4l2_discover.h"
#include "verify_policy.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <linux/videodev2.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define FF_DEFAULT_THREADS      4
#define FF_DEFAULT_TIMEOUT_MS   2500u
#define FF_MAX_TIMEOUT_MS       60000u
#define FF_DET_SCORE_VERIFY     0.60f
#define FF_LOCKOUT_SLOTS       64
/* Consecutive failed matches (wrong face or spoof) before face auth is disabled for
 * that user until a password/fingerprint login succeeds (reported by pam_sm_setcred). */
#define FF_LOCKOUT_MATCH_FAILS  5u
/* Cancelling an attempt does not undo it: this much time looking at a face that was being
 * rejected, in one cancelled attempt or several, is one failed match. */
#define FF_LOCKOUT_CUT_SHORT_MS 2500.0
#define FF_CONFIG_FLAGS_MASK    (FF_FLAG_ALLOW_DARK_IR | FF_FLAG_RACE_FPRINTD | FF_FLAG_SSH_BYPASS | \
                                 FF_FLAG_LOCK_ON_SPOOF | FF_FLAG_LOCK_ON_IMPOSTOR | \
                                 FF_FLAG_FLASH | FF_FLAG_START_EARLY | FF_FLAG_KEEP_AWAKE)
#define FF_IMPOSTOR_LOCK_SIM    0.25f
#define FF_LOCK_WARMUP_MS       500.0
#define FF_LOCK_SPOOF_FRAMES    10u
#define FF_LOCK_IMPOSTOR_FRAMES 15u
#define FF_LOCK_IMPOSTOR_FAILS  2u
/* FF_REQ_WARM */
#define FF_WARM_NO_FACE_MS      4000    /* cameras go off after this long without any face in view */
#define FF_WARM_CAP_MS          60000   /* ... and after this long in any case */
#define FF_WARM_LOOK_MS         250     /* between looks for a face */
/* For all users together: a few starts in a row are fine, but over time the cameras may be
 * on for a quarter of the time at most. A start costs FF_WARM_EVERY_MS, or 4 times as long
 * as they were on if that is more. */
#define FF_WARM_EVERY_MS        30000
#define FF_WARM_BURST           3
#define FF_WARM_AFTER_VERIFY_MS 3000.0  /* a request this soon after a verify was meant for that one */
#define FF_WARM_FIRST_MS        400.0   /* no new picture by then: open the cameras afresh */
#define FF_WARM_STARTUP_MS      1000.0  /* ... or by this long after they were opened */
/* One raised hand approves one request. For FF_HAND_AGAIN_MS after an approval the hand has to
 * be seen lowered first: this long without a break, while the face is still recognised. Short,
 * since people raise it again before the face is recognised. No raised hand was missed by both
 * detectors at once in 577 recorded images; infrared alone misses it for up to 1.0 s at 4 images
 * a second, so without colour it takes longer. The colour camera starts after the infrared one,
 * so not every image needs colour. */
#define FF_HAND_AGAIN_MS        10000.0
#define FF_HAND_LOWERED_MS      250.0
#define FF_HAND_LOWERED_DARK_MS 1000.0
#define FF_HAND_LOWERED_FRAMES  3
#define FF_HAND_LOWERED_COLOUR  2       /* so many of them in colour */
#define FF_EARLY_PICTURES       2       /* pictures from before the request that a face check may use */
#define FF_EARLY_AGE_MS         500.0   /* ... none older than this when it came */
#define FF_WARM_SLEPT_MS        100.0   /* suspended this long: the stream cannot be trusted */

/* Shown to the user in System Settings. */
#define FF_MSG_NO_IR        "Could not access the infrared camera. Check that it is connected and not in use."
#define FF_MSG_NO_RGB       "The colour camera is unavailable. Close apps using it or check it is connected."
#define FF_MSG_NO_RGB_FACE  "Could not see your face clearly. Avoid bright light behind you and try again."
#define FF_MSG_TURN         "Face recognised, but no head turn detected. Try again."
#define FF_MSG_SETUP_AGAIN  "Saved camera settings are damaged. Select \"Set Up Face\" to set up face unlock again."

static volatile sig_atomic_t g_stop = 0;

struct ff_daemon_cfg {
    const char *socket_path;
    const char *store_dir;
    const char *secrets_dir;
    const char *det_model;
    const char *rec_model;
    const char *palm_model;
    const char *rgb_override;
    const char *ir_override;
    const char *cal_path;
    const char *devices_dir;
    const char *cameras_conf;  /* the administrator's limits on which cameras may be used */
    uid_t       devices_owner; /* of the files above and options_file: root, except in tests */
    int         threads;
    int         rec_swap_rb;
    int         tpm_seal;
    int         flash;         /* infrared flash for every check that can let somebody in */
    const char *options_file;  /* written by fastface-pam-ctl; may be missing */
    const char *power_dir;
    double      dark_thresh;
    float       sim_thresh;
    float       sim_thresh_ir;
    int         warm_no_face_ms;
    int         warm_cap_ms;
    int         warm_every_ms;
};

struct ff_lockout_entry {
    char     user[FF_USER_MAX];
    uint32_t consec_fails;
    uint32_t match_fails;
    int      locked_out;
    double   cut_short_ms;  /* rejected faces in attempts that were cancelled, not counted yet */
    double   last_touch_ms;
};

/* Cameras running ahead of an expected verify, while there is a face in view and for as long
 * as the client that asked stays connected. A thread of its own opens them, looks for a face
 * now and then, and switches them off, so nothing else the daemon does can prolong it. The
 * face only keeps them on: whose it is is not checked, and the verify never hears of it. */
struct ff_warm {
    pthread_t           thread;
    pthread_mutex_t     mu;
    int                 started;     /* main thread only: there is a thread to join */
    enum { FF_WARM_HOLD = 0, FF_WARM_TAKE, FF_WARM_STOP } want;
    int                 done;        /* cameras off, or kept for whoever asked to take them */
    int                 client_fd;
    int                 wake_fd;     /* `want` has changed */
    struct ff_face_pipe *pipe;       /* the main thread uses it only after joining this one */
    struct ff_cam_ring *ring;
    char                user[FF_USER_MAX];
    char                rgb[FF_PATH_MAX];
    char                ir[FF_PATH_MAX];
    double              dark_thresh;
    int                 no_face_ms;
    int                 cap_ms;
    double              start_ms;
    double              end_ms;
    double              slept_ms;
};

struct ff_daemon {
    struct ff_daemon_cfg     cfg;
    struct timespec          options_time;   /* of the options file last read */
    struct ff_face_pipe     *pipe;
    int                      listen_fd;
    uint32_t                 config_flags;
    char                     rgb_path[FF_PATH_MAX];
    char                     ir_path[FF_PATH_MAX];
    int                      has_cal;
    struct ff_parallax_cal   cal;
    struct ff_lockout_entry lockout[FF_LOCKOUT_SLOTS];
    pthread_t                cam_off_thread;
    struct ff_cam_ring      *cam_off_ring;   /* being switched off by that thread */
    struct ff_warm           warm;
    double                   warm_paid_ms;   /* starts so far are used up by then; counts time asleep */
    double                   verify_end_ms;  /* last verify; 0 = none yet */
    double                   hand_used_ms;   /* when a raised hand last approved something; 0 = never */
};

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static void log_msg(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "fastfaced: ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

static void copy_str(char *dst, size_t dst_sz, const char *src) {
    if (!dst || dst_sz == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t n = strlen(src);
    if (n >= dst_sz) n = dst_sz - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static int sanitize_user(const char *user) {
    if (!user || user[0] == '\0') return 0;
    if (user[0] == '.' || user[0] == '-') return 0;
    if (strstr(user, "..") != NULL) return 0;

    size_t len = 0;
    for (const char *p = user; *p != '\0'; p++, len++) {
        if (len >= FF_USER_MAX - 1) return 0;
        unsigned char c = (unsigned char)*p;
        if (!(isalnum(c) || c == '_' || c == '-' || c == '.' || c == '@')) {
            return 0;
        }
    }
    return len > 0;
}

static int build_tpl_path(const struct ff_daemon *d, const char *user,
                          char *out, size_t out_sz) {
    if (!sanitize_user(user)) return -1;
    int n = snprintf(out, out_sz, "%s/%s.fftpl", d->cfg.store_dir, user);
    if (n < 0 || (size_t)n >= out_sz) return -1;
    return 0;
}

static int mkdir_p(const char *path, mode_t mode) {
    char tmp[FF_PATH_MAX];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof(tmp)) return -1;
    memcpy(tmp, path, len + 1);
    while (len > 1 && tmp[len - 1] == '/') {
        tmp[--len] = '\0';
    }
    for (char *p = tmp + 1; *p != '\0'; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
                return -1;
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
        return -1;
    }
    return 0;
}

static int ensure_parent_dir(const char *file_path, mode_t mode) {
    char parent[FF_PATH_MAX];
    copy_str(parent, sizeof(parent), file_path);
    char *slash = strrchr(parent, '/');
    if (!slash || slash == parent) return 0;
    *slash = '\0';
    return mkdir_p(parent, mode);
}

static int read_full(int fd, void *buf, size_t n) {
    uint8_t *p = (uint8_t *)buf;
    size_t off = 0;
    while (off < n) {
        ssize_t r = read(fd, p + off, n - off);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return -1;
        off += (size_t)r;
    }
    return 0;
}

static int write_full(int fd, const void *buf, size_t n) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t off = 0;
    while (off < n) {
        ssize_t w = write(fd, p + off, n - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (w == 0) return -1;
        off += (size_t)w;
    }
    return 0;
}

static int client_cancelled(int client_fd) {
    struct pollfd pfd;
    pfd.fd = client_fd;
    pfd.events = POLLIN | POLLHUP | POLLERR | POLLRDHUP;
    pfd.revents = 0;
    int pr = poll(&pfd, 1, 0);
    if (pr <= 0) return 0;
    if (pfd.revents & (POLLHUP | POLLERR | POLLRDHUP)) return 1;
    if (pfd.revents & POLLIN) {
        uint8_t byte;
        ssize_t n = recv(client_fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
        if (n == 0) return 1;
        if (n > 0) {
            struct ff_request req;
            if (recv(client_fd, &req, sizeof(req), MSG_PEEK | MSG_DONTWAIT) == (ssize_t)sizeof(req)) {
                if (req.magic == FF_PROTO_MAGIC && req.type == FF_REQ_CANCEL) {
                    (void)read_full(client_fd, &req, sizeof(req));
                    return 1;
                }
            }
        }
    }
    return 0;
}

/* Does /etc/fastface/cameras.conf, if there is one, allow these cameras? The daemon's own
 * --ir and --rgb are not subject to it. */
static int cameras_allowed(const struct ff_daemon *d, const char *rgb, const char *ir) {
    struct ff_camhint hint;
    if (!d->cfg.cameras_conf) return 1;
    enum ff_campin have = ff_camhint_load(d->cfg.cameras_conf, d->cfg.devices_owner, &hint);
    if (have != FF_CAMPIN_OK) return have == FF_CAMPIN_NONE;
    return ((d->cfg.ir_override && d->cfg.ir_override[0]) || ff_camera_is(ir, &hint.ir)) &&
           ((d->cfg.rgb_override && d->cfg.rgb_override[0]) || ff_camera_is(rgb, &hint.rgb));
}

static void refresh_cameras(struct ff_daemon *d, int force_discover) {
    if (d->cfg.ir_override && d->cfg.ir_override[0]) {
        copy_str(d->ir_path, sizeof(d->ir_path), d->cfg.ir_override);
    }
    if (d->cfg.rgb_override && d->cfg.rgb_override[0]) {
        copy_str(d->rgb_path, sizeof(d->rgb_path), d->cfg.rgb_override);
    }

    int need_ir = !(d->cfg.ir_override && d->cfg.ir_override[0]);
    int need_rgb = !(d->cfg.rgb_override && d->cfg.rgb_override[0]);
    if (!force_discover && !cameras_allowed(d, d->rgb_path, d->ir_path)) force_discover = 1;
    if (!force_discover && (!need_ir || d->ir_path[0]) && (!need_rgb || d->rgb_path[0])) {
        return;
    }

    if (!need_ir && !need_rgb) return;

    char disc_rgb[FF_PATH_MAX] = {0};
    char disc_ir[FF_PATH_MAX] = {0};
    if (ff_v4l2_discover(disc_rgb, sizeof(disc_rgb), disc_ir, sizeof(disc_ir)) == 0) {
        if (need_ir) copy_str(d->ir_path, sizeof(d->ir_path), disc_ir);
        if (need_rgb) copy_str(d->rgb_path, sizeof(d->rgb_path), disc_rgb);
        log_msg("discovered cameras: ir=%s rgb=%s",
                d->ir_path[0] ? d->ir_path : "(none)",
                d->rgb_path[0] ? d->rgb_path : "(none)");
    } else {
        if (need_ir) d->ir_path[0] = '\0';
        if (need_rgb) d->rgb_path[0] = '\0';
        log_msg("camera discovery found no IR device");
    }
}

/* What a user's face was set up with. Read for each request: root may rewrite it. */
struct ff_user_devices {
    enum ff_campin pin;
    char rgb[FF_PATH_MAX];
    char ir[FF_PATH_MAX];
    int has_cal;
    struct ff_parallax_cal cal;
};

static void load_user_devices(const struct ff_daemon *d, const char *user, struct ff_user_devices *u) {
    memset(u, 0, sizeof(*u));
    char path[FF_PATH_MAX];
    if (sanitize_user(user) && ff_device_file(d->cfg.devices_dir, user, ".cam", path, sizeof(path)) == 0) {
        u->pin = ff_campin_load(path, d->cfg.devices_owner, u->rgb, sizeof(u->rgb), u->ir, sizeof(u->ir));
    }
    if (u->pin == FF_CAMPIN_NONE) {
        /* Set up before cameras were remembered: shared calibration, discovered cameras. */
        u->has_cal = d->has_cal;
        u->cal = d->cal;
    } else if (ff_device_file(d->cfg.devices_dir, user, ".cal", path, sizeof(path)) == 0 &&
               ff_parallax_load(path, &u->cal) == 0) {
        u->has_cal = 1;
    }
    /* Explicit --ir / --rgb on the daemon's command line win. */
    if (u->pin == FF_CAMPIN_OK) {
        if (d->cfg.ir_override && d->cfg.ir_override[0]) copy_str(u->ir, sizeof(u->ir), d->cfg.ir_override);
        if (d->cfg.rgb_override && d->cfg.rgb_override[0]) copy_str(u->rgb, sizeof(u->rgb), d->cfg.rgb_override);
        if (!cameras_allowed(d, u->rgb, u->ir)) {
            log_msg("user=%s: the cameras this face was set up with are not the ones in %s", user, d->cfg.cameras_conf);
            u->pin = FF_CAMPIN_BAD;
        }
    }
}

static int start_cameras_with_heal(struct ff_daemon *d, struct ff_cam_ring *ring) {
    if (!d->ir_path[0] || !cameras_allowed(d, d->rgb_path, d->ir_path)) {
        refresh_cameras(d, 1);
    }
    if (d->ir_path[0]) {
        const char *rgb = d->rgb_path[0] ? d->rgb_path : NULL;
        if (ff_cam_ring_start(ring, rgb, d->ir_path, d->cfg.dark_thresh) == 0) {
            if (ring->rgb.fd >= 0) return 0;
            ff_cam_ring_stop(ring); /* IR only: the colour camera may have moved */
        }
    }
    /* Re-discover once to self-heal hotplug / /dev/video* renumbering. */
    log_msg("camera open failed; attempting rediscovery");
    refresh_cameras(d, 1);
    if (!d->ir_path[0]) return -1;
    const char *rgb = d->rgb_path[0] ? d->rgb_path : NULL;
    return ff_cam_ring_start(ring, rgb, d->ir_path, d->cfg.dark_thresh);
}

static void *cam_off_main(void *arg) {
    ff_cam_ring_stop(arg);
    return NULL;
}

/* Wait until cameras switched off by cameras_off_async really are off. */
static void cameras_off_wait(struct ff_daemon *d) {
    if (!d->cam_off_ring) return;
    pthread_join(d->cam_off_thread, NULL);
    free(d->cam_off_ring);
    d->cam_off_ring = NULL;
}

/* Switch the cameras off now, without making the caller wait the 25-40 ms that takes.
 * Takes over `ring`. handle_client waits before serving anybody else. */
static void cameras_off_async(struct ff_daemon *d, struct ff_cam_ring *ring) {
    cameras_off_wait(d);
    if (pthread_create(&d->cam_off_thread, NULL, cam_off_main, ring) == 0) {
        d->cam_off_ring = ring;
        return;
    }
    ff_cam_ring_stop(ring);
    free(ring);
}

/* Averages over the frames of one verify, for the log: why was the liveness score what it was? */
struct live_log {
    unsigned n, lit;
    double px, side, ir, room_ir, room_rgb, contrast, texture, cross, motion;
};

/* How unevenly the face is lit: -1 (all light on the left of the image) to 1 (right). */
static float side_light(const struct ff_frame_pair *fp, const struct ff_face_det *f) {
    if (!isfinite(f->x) || !isfinite(f->y) || !isfinite(f->w) || !isfinite(f->h)) return 0.0f;
    int x0 = (int)fmaxf(f->x, 0.0f), x1 = (int)fminf(f->x + f->w, (float)fp->ir_w);
    int y0 = (int)fmaxf(f->y, 0.0f), y1 = (int)fminf(f->y + f->h, (float)fp->ir_h);
    int half = (x1 - x0) / 2;
    double left = 0.0, right = 0.0;
    for (int y = y0; y < y1; y += 2) {
        const uint8_t *row = fp->ir + (size_t)y * fp->ir_bytesperline;
        for (int i = 0; i < half; i += 2) {
            left += row[x0 + i];
            right += row[x1 - 1 - i];
        }
    }
    return left + right > 0.0 ? (float)((right - left) / (left + right)) : 0.0f;
}

static void live_log_add(struct live_log *g, const struct ff_frame_pair *fp, const struct ff_face_det *f,
                         const struct ff_liveness_result *lr, int lit) {
    g->n++;
    g->px += f->w;
    g->side += side_light(fp, f);
    g->ir += lr->ir_mean;
    g->room_ir += fp->ir_luma;
    g->contrast += lr->contrast_score;
    g->texture += lr->texture_score;
    g->motion += lr->motion_score;
    if (lit) {
        g->lit++;
        g->room_rgb += fp->rgb_luma;
        g->cross += lr->cross_spec;
    }
}

/* Time the computer has spent suspended since it was started. */
static double suspended_ms(void) {
    struct timespec up, awake;
    clock_gettime(CLOCK_BOOTTIME, &up);
    clock_gettime(CLOCK_MONOTONIC, &awake);
    return (double)(up.tv_sec - awake.tv_sec) * 1000.0 + (double)(up.tv_nsec - awake.tv_nsec) / 1e6;
}

/*
 * System-wide options, a "name=on" or "name=off" per line, saved by fastface-pam-ctl as root.
 * What the file does not mention keeps its default. Read again when it has changed.
 */
#define FF_DEFAULT_FLAGS (FF_FLAG_SSH_BYPASS | FF_FLAG_ALLOW_DARK_IR | FF_FLAG_FLASH | FF_FLAG_START_EARLY | FF_FLAG_KEEP_AWAKE)
static const struct { const char *name; uint32_t flag; } g_options[] = {
    { "dark-ir",          FF_FLAG_ALLOW_DARK_IR },
    { "lock-on-spoof",    FF_FLAG_LOCK_ON_SPOOF },
    { "lock-on-impostor", FF_FLAG_LOCK_ON_IMPOSTOR },
    { "flash",            FF_FLAG_FLASH },
    { "start-early",      FF_FLAG_START_EARLY },
    { "keep-awake",       FF_FLAG_KEEP_AWAKE },
};

static void load_options(struct ff_daemon *d) {
    if (!d->cfg.options_file) return;
    struct stat sb;
    int fd = open(d->cfg.options_file, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0 || fstat(fd, &sb) != 0 || !S_ISREG(sb.st_mode) || sb.st_uid != d->cfg.devices_owner ||
        (sb.st_mode & 022) != 0 || sb.st_size > 4096) {
        if (fd >= 0) close(fd);
        return;
    }
    FILE *f = NULL;
    if ((sb.st_mtim.tv_sec == d->options_time.tv_sec && sb.st_mtim.tv_nsec == d->options_time.tv_nsec) ||
        !(f = fdopen(fd, "r"))) {
        close(fd);
        return;
    }
    d->options_time = sb.st_mtim;
    uint32_t flags = FF_DEFAULT_FLAGS;
    char line[128];
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = '\0';
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        int on = strcmp(eq + 1, "on") == 0;
        if (!on && strcmp(eq + 1, "off") != 0) continue;
        for (size_t i = 0; i < sizeof(g_options) / sizeof(g_options[0]); i++) {
            if (strcmp(line, g_options[i].name) == 0) flags = on ? flags | g_options[i].flag : flags & ~g_options[i].flag;
        }
    }
    fclose(f);
    d->config_flags = flags;
    log_msg("options: flash=%d start_early=%d keep_awake=%d dark_ir=%d", !!(flags & FF_FLAG_FLASH),
            !!(flags & FF_FLAG_START_EARLY), !!(flags & FF_FLAG_KEEP_AWAKE), !!(flags & FF_FLAG_ALLOW_DARK_IR));
}

static int use_flash(const struct ff_daemon *d) {
    return d->cfg.flash && (d->config_flags & FF_FLAG_FLASH) != 0;
}

static int read_word(const char *dir, const char *name, const char *what, char *out, size_t size) {
    char path[FF_PATH_MAX];
    int n = snprintf(path, sizeof(path), "%s/%s/%s", dir, name, what);
    out[0] = '\0';
    if (n < 0 || (size_t)n >= sizeof(path)) return 0;
    FILE *f = fopen(path, "re");
    if (!f) return 0;
    int ok = fgets(out, (int)size, f) != NULL;
    fclose(f);
    out[strcspn(out, "\n")] = '\0';
    return ok;
}

/* Is the computer on mains power? One without a battery of its own always is. */
static int on_mains(const char *dir) {
    DIR *dp = opendir(dir);
    if (!dp) return 0;
    int battery = 0, mains = 0;
    struct dirent *e;
    while (!mains && (e = readdir(dp))) {
        char type[32], word[32];
        if (e->d_name[0] == '.' || !read_word(dir, e->d_name, "type", type, sizeof(type))) continue;
        if (read_word(dir, e->d_name, "scope", word, sizeof(word)) && strcmp(word, "Device") == 0) continue; /* a mouse */
        if (strcmp(type, "Battery") == 0) battery = 1;
        else mains = read_word(dir, e->d_name, "online", word, sizeof(word)) && atoi(word) > 0;
    }
    closedir(dp);
    return mains || !battery;
}

/*
 * A sleeping USB camera takes about 0.1 s longer to start. Linux puts one to sleep after two
 * seconds without a request, open or not; asking which input is selected counts as one. The
 * driver answers that itself, so it does not disturb another program using the camera.
 */
#define FF_AWAKE_EVERY_MS  1500
#define FF_AWAKE_LOOK_MS   20000   /* on battery: until the next look at the power supply */

static void touch_camera(const char *path) {
    int input = 0, fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return;
    (void)ioctl(fd, VIDIOC_G_INPUT, &input);
    close(fd);
}

/* Keep the cameras of everybody with a face set up awake, if wanted and on mains power.
 * Returns how long to wait before the next call, in ms; -1 = until something changes. */
static int keep_awake(struct ff_daemon *d) {
    if (!(d->config_flags & FF_FLAG_KEEP_AWAKE)) return -1;
    if (!on_mains(d->cfg.power_dir)) return FF_AWAKE_LOOK_MS;
    DIR *dp = opendir(d->cfg.devices_dir);
    if (!dp) return FF_AWAKE_LOOK_MS;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(dp))) {
        const char *dot = strrchr(e->d_name, '.');
        char user[FF_USER_MAX];
        if (!dot || strcmp(dot, ".cam") != 0 || (size_t)(dot - e->d_name) >= sizeof(user)) continue;
        memcpy(user, e->d_name, (size_t)(dot - e->d_name));
        user[dot - e->d_name] = '\0';
        struct ff_user_devices dev;
        load_user_devices(d, user, &dev);
        if (dev.pin != FF_CAMPIN_OK) continue;
        touch_camera(dev.ir);
        touch_camera(dev.rgb);
        n++;
    }
    closedir(dp);
    return n ? FF_AWAKE_EVERY_MS : FF_AWAKE_LOOK_MS;
}

/* Is anybody's face in the newest infrared image? */
static int warm_face_in_view(struct ff_warm *w, struct ff_frame_pair *fp) {
    struct ff_face_det dets[FF_MAX_DETS];
    return ff_cam_ring_pop(w->ring, fp, 0) > 0 && fp->has_ir &&
           ff_detect_grey(w->pipe, fp->ir, fp->ir_w, fp->ir_h, fp->ir_bytesperline,
                          FF_DET_SCORE_VERIFY, dets, FF_MAX_DETS) > 0;
}

static void *warm_main(void *arg) {
    struct ff_warm *w = arg;
    const char *why = "cameras unavailable";
    struct ff_frame_pair *fp = calloc(1, sizeof(*fp));
    int good = fp && ff_cam_ring_start(w->ring, w->rgb, w->ir, w->dark_thresh) == 0;
    if (good && w->ring->rgb.fd < 0) {
        ff_cam_ring_stop(w->ring);
        good = 0;
    }

    int keep = 0, seen = 0;
    double last_face = ff_now_ms(), next_look = last_face;
    while (good) {
        pthread_mutex_lock(&w->mu);
        int want = w->want;
        pthread_mutex_unlock(&w->mu);
        double now = ff_now_ms();
        if (suspended_ms() - w->slept_ms > FF_WARM_SLEPT_MS) { why = "suspended"; break; }
        if (want == FF_WARM_TAKE) { keep = 1; break; }
        if (want == FF_WARM_STOP) { why = "needed otherwise"; break; }
        if (now - w->start_ms >= w->cap_ms) { why = "time is up"; break; }
        if (now - last_face >= w->no_face_ms) { why = "no face in view"; break; }

        struct pollfd pfd[2] = { { .fd = w->wake_fd, .events = POLLIN },
                                 { .fd = w->client_fd, .events = POLLIN | POLLRDHUP } };
        int wait = next_look > now ? (int)(next_look - now) + 1 : 0;
        if (poll(pfd, 2, wait) > 0) {
            if (pfd[0].revents) continue;
            why = "no longer wanted"; /* the client has gone away */
            break;
        }
        if (ff_now_ms() < next_look) continue;
        if (warm_face_in_view(w, fp)) {
            last_face = ff_now_ms();
            seen = 1;
        }
        next_look = ff_now_ms() + FF_WARM_LOOK_MS;
    }
    explicit_bzero(fp, fp ? sizeof(*fp) : 0);
    free(fp);

    if (!keep) {
        if (good) ff_cam_ring_stop(w->ring);
        free(w->ring);
    }
    close(w->client_fd); /* tells the client that it is over */
    pthread_mutex_lock(&w->mu);
    if (!keep) w->ring = NULL;
    w->end_ms = ff_now_ms();
    w->done = 1;
    pthread_mutex_unlock(&w->mu);
    log_msg("warm user=%s %s after %.1f s, face in view: %s", w->user, keep ? "taken over" : why,
            (w->end_ms - w->start_ms) / 1000.0, seen ? "yes" : "no");
    return NULL;
}

/* End the warm period. Returns the running cameras if `take` and they are still good;
 * otherwise they are off on return. Waits for a look in progress, about 10-25 ms. */
static struct ff_cam_ring *warm_end(struct ff_daemon *d, int take) {
    struct ff_warm *w = &d->warm;
    if (!w->started) return NULL;
    pthread_mutex_lock(&w->mu);
    w->want = take ? FF_WARM_TAKE : FF_WARM_STOP;
    pthread_mutex_unlock(&w->mu);
    (void)eventfd_write(w->wake_fd, 1);
    pthread_join(w->thread, NULL);
    pthread_mutex_destroy(&w->mu);
    close(w->wake_fd);
    double cost = 4.0 * (w->end_ms - w->start_ms);
    if (cost > d->cfg.warm_every_ms) d->warm_paid_ms += cost - d->cfg.warm_every_ms;
    struct ff_cam_ring *ring = w->ring;
    memset(w, 0, sizeof(*w));
    return ring;
}

/* The user's own cameras, if they are running already. Switches off any others. */
static struct ff_cam_ring *warm_take(struct ff_daemon *d, const char *user, const struct ff_user_devices *dev) {
    const struct ff_warm *w = &d->warm;
    return warm_end(d, w->started && dev->pin == FF_CAMPIN_OK && strcmp(w->user, user) == 0 &&
                       strcmp(w->rgb, dev->rgb) == 0 && strcmp(w->ir, dev->ir) == 0);
}

/* 1 if everything this frame says was captured at or after `t`, going by the kernel's time
 * stamps (monotonic, like `t`). A stamp from another clock lies in the future and fails. */
static int frame_since(const struct ff_frame_pair *fp, double t) {
    if (!(fp->ir_ktime_ms >= t && fp->ir_ktime_ms <= fp->ir_arrive_ms + 5.0)) return 0;
    return !(fp->has_rgb || fp->rgb_dark) || fp->rgb_ktime_ms >= t;
}

/* Until when cameras that were already running may take to show something new. */
static double warm_first_limit(const struct ff_cam_ring *ring) {
    double limit = ff_now_ms() + FF_WARM_FIRST_MS;
    /* Taken over while still starting up: allow for that. */
    return fmax(limit, ring->t_open_done + FF_WARM_STARTUP_MS);
}

/* Wait for the first usable frame captured after `t` from cameras that were already running.
 * Returns 0 if it does not come by `limit`: stalled, unplugged or broken. */
static int warm_first_frame(struct ff_cam_ring *ring, struct ff_frame_pair *fp, double t, double limit) {
    double left;
    while (!g_stop && (left = limit - ff_now_ms()) > 0.0) {
        int pr = ff_cam_ring_pop(ring, fp, left < 50.0 ? (int)left + 1 : 50);
        if (pr < 0) return 0;
        if (pr > 0 && fp->has_ir && (fp->has_rgb || fp->rgb_dark) && frame_since(fp, t)) return 1;
    }
    return 0;
}

/* Looking roughly at the camera. Turned or bowed, the owner can score like a stranger. */
static int face_straight_on(const struct ff_face_det *f) {
    float ex = f->kps[1][0] - f->kps[0][0], ey = f->kps[1][1] - f->kps[0][1];
    float ed2 = ex * ex + ey * ey;
    if (!(ed2 >= 64.0f)) return 0;
    float nx = f->kps[2][0] - 0.5f * (f->kps[0][0] + f->kps[1][0]);
    float ny = f->kps[2][1] - 0.5f * (f->kps[0][1] + f->kps[1][1]);
    float mx = 0.5f * (f->kps[3][0] + f->kps[4][0] - f->kps[0][0] - f->kps[1][0]);
    float my = 0.5f * (f->kps[3][1] + f->kps[4][1] - f->kps[0][1] - f->kps[1][1]);
    float across = (nx * ex + ny * ey) / ed2;                  /* 0 = between the eyes */
    float nose_down = ny * ex - nx * ey, mouth_down = my * ex - mx * ey;
    if (!(mouth_down > 0.0f)) return 0;
    float down = nose_down / mouth_down;                       /* 0 = eyes, 1 = mouth */
    return fabsf(across) <= 0.20f && down >= 0.35f && down <= 0.75f;
}

/* What one picture shows: filled in by look_infrared, then look_judge. */
struct look {
    struct ff_face_det ir_dets[FF_MAX_DETS];
    struct ff_face_det rgb_dets[FF_MAX_DETS];
    int n_ir, dim;                       /* faces found, and size of the embedding */
    float emb[FF_EMB_DIM];
    float rgb_emb[FF_EMB_DIM];
    uint8_t crop_bgr[112 * 112 * 3];
    const struct ff_face_det *ir_face;   /* the face being followed */
    const struct ff_face_det *rgb_face;  /* the same in the colour image, or NULL */
    int use_rgb;                         /* the colour image is bright enough to use */
    float sim;
    int restarted;                       /* may be another face: earlier evidence was dropped */
    struct ff_liveness_result lr;
};

static void live_reset(struct ff_liveness_ctx *live, const struct ff_user_devices *dev) {
    ff_liveness_reset(live);
    if (dev->has_cal) ff_liveness_set_calibration(live, &dev->cal);
}

/* Find the face in the infrared image and take its embedding. With `repeat` the image is the
 * one looked at last time, so what was found in it is kept. Returns 1 if there is a face. */
static int look_infrared(struct ff_daemon *d, const struct ff_frame_pair *fp,
                         const struct ff_verify_policy *vp, int repeat, struct look *lk) {
    if (!repeat) {
        lk->dim = 0;
        lk->n_ir = ff_detect_grey(d->pipe, fp->ir, fp->ir_w, fp->ir_h, fp->ir_bytesperline,
                                  FF_DET_SCORE_VERIFY, lk->ir_dets, FF_MAX_DETS);
    }
    if (lk->n_ir <= 0) return 0;
    lk->ir_face = &lk->ir_dets[ff_vp_pick_face(vp, lk->ir_dets, lk->n_ir, fp->ir_ktime_ms)];
    if (!repeat) {
        ff_align_grey_112(fp->ir, fp->ir_w, fp->ir_h, fp->ir_bytesperline, lk->ir_face->kps, lk->crop_bgr);
        lk->dim = ff_rec_embed_112(d->pipe, lk->crop_bgr, lk->emb);
    }
    return lk->dim > 0;
}

static void look_live(const struct ff_frame_pair *fp, const struct look *lk, struct ff_liveness_ctx *live,
                      struct ff_liveness_result *lr) {
    memset(lr, 0, sizeof(*lr));
    ff_liveness_update(live, fp->ir_ktime_ms, fp->ir, fp->ir_w, fp->ir_h, fp->ir_bytesperline, lk->ir_face,
                       lk->use_rgb, lk->use_rgb ? fp->rgb : NULL, fp->rgb_w, fp->rgb_h, fp->rgb_bytesperline,
                       lk->rgb_face, lr);
}

/* Compare the face with the owner's and look for spoof signs. Call ff_vp_end_frame next. */
static void look_judge(struct ff_daemon *d, const struct ff_user_devices *dev, const struct ff_template_store *tpl,
                       const struct ff_frame_pair *fp, int repeat, struct ff_verify_policy *vp,
                       struct ff_liveness_ctx *live, struct look *lk) {
    lk->use_rgb = fp->has_rgb && fp->rgb_luma >= d->cfg.dark_thresh;
    int n_rgb = 0;
    if (lk->use_rgb) {
        n_rgb = ff_detect_yuyv(d->pipe, fp->rgb, fp->rgb_w, fp->rgb_h, fp->rgb_bytesperline,
                               FF_DET_SCORE_VERIFY, lk->rgb_dets, FF_MAX_DETS);
    }
    lk->rgb_face = NULL;
    if (n_rgb > 0) {
        lk->rgb_face = &lk->rgb_dets[ff_vp_pick_rgb(lk->ir_face, fp->ir_w, fp->ir_h, lk->rgb_dets, n_rgb,
                                                    fp->rgb_w, fp->rgb_h, dev->has_cal ? &dev->cal : NULL)];
    }
    enum ff_vp_colour colour = lk->use_rgb ? (lk->rgb_face ? FF_VP_LIT : FF_VP_LIT_NO_FACE)
                             : (fp->has_rgb || fp->rgb_dark) ? FF_VP_DARK : FF_VP_NO_COLOUR;

    lk->sim = -1.0f;
    if (tpl->n_ir > 0) {
        lk->sim = ff_templates_best_sim(tpl, 1, lk->emb, lk->dim);
    } else if (lk->rgb_face && tpl->n_rgb > 0) {
        ff_align_yuyv_112(fp->rgb, fp->rgb_w, fp->rgb_h, fp->rgb_bytesperline, lk->rgb_face->kps, lk->crop_bgr);
        int rdim = ff_rec_embed_112(d->pipe, lk->crop_bgr, lk->rgb_emb);
        if (rdim > 0) lk->sim = ff_templates_best_sim(tpl, 0, lk->rgb_emb, rdim);
    }

    vp->repeat = repeat;
    lk->restarted = ff_vp_begin_frame(vp, fp->ir_ktime_ms, lk->ir_face, lk->sim, colour);
    /* Possibly another face: nothing seen so far may vouch for this one. */
    if (lk->restarted) live_reset(live, dev);
    look_live(fp, lk, live, &lk->lr);
}

struct early_check {
    const char *result;    /* for the log */
    int stored;            /* pictures the cameras had taken before the request */
    int looked;            /* pictures looked at, with those that came since */
    float sim, best_live;
    double last_frame_ms;
    struct live_log live;
};

/*
 * A face check that starts with the pictures taken just before the request, for cameras that
 * were already running with the flash. It looks at them while the next one is on its way.
 * Returns 1 to accept: at least FF_VP_LIT_FRAMES pictures in a row, each of which passed the
 * same checks as in handle_verify, the last of them taken entirely after the request.
 *
 * It gives up at the first picture that does not fit, and handle_verify then starts from
 * nothing. If that picture was a new one it is left in `fp`, with *have_frame set, to be
 * looked at again there.
 */
static int early_check(struct ff_daemon *d, struct ff_cam_ring *ring, const struct ff_user_devices *dev,
                       const struct ff_template_store *tpl, int client_fd, double t_start, double limit,
                       struct ff_frame_pair *fp, struct look *lk, struct early_check *e, int *have_frame) {
    struct ff_frame_pair *old = calloc(FF_EARLY_PICTURES, sizeof(*old));
    if (!old) return 0;
    double slept = suspended_ms();
    e->stored = ff_cam_ring_recent(ring, old, FF_EARLY_PICTURES, t_start - FF_EARLY_AGE_MS, t_start, FF_FLASH_STEP);

    struct ff_verify_policy vp;
    struct ff_liveness_ctx live, alone;
    ff_vp_init(&vp, d->cfg.sim_thresh, d->cfg.sim_thresh_ir, 0);
    live_reset(&live, dev);

    int ok = 0, next = 0, fresh = 0;
    uint32_t last = 0;
    e->result = e->stored ? "stopped" : "none stored";
    while (!g_stop && e->stored > 0) {
        fresh = 0;
        double left = limit - ff_now_ms();
        if (left <= 0.0) { e->result = "no new picture"; break; }
        if (client_cancelled(client_fd)) { e->result = "cancelled"; break; }
        if (next < e->stored) {
            *fp = old[next++];
        } else {
            int pr = ff_cam_ring_pop(ring, fp, left < 50.0 ? (int)left + 1 : 50);
            if (pr < 0) { e->result = "cameras stopped"; break; }
            if (pr == 0 || !fp->has_ir) continue;
        }
        fresh = frame_since(fp, t_start);
        int whole = fresh && fp->ir_since_ms >= t_start;

        if (!fp->has_rgb || fp->rgb_luma < d->cfg.dark_thresh) { e->result = "no colour"; break; }
        if (!(fp->ir_since_ms >= t_start - FF_EARLY_AGE_MS && fp->rgb_ktime_ms >= t_start - FF_EARLY_AGE_MS &&
              fp->ir_ktime_ms <= fp->ir_arrive_ms + 5.0)) { e->result = "too old"; break; }
        if (e->looked > 0 && fp->ir_frame - last != FF_FLASH_STEP) { e->result = "picture missing"; break; }
        last = fp->ir_frame;
        if (!look_infrared(d, fp, &vp, 0, lk)) { e->result = "no face"; break; }
        look_judge(d, dev, tpl, fp, 0, &vp, &live, lk);
        if (e->looked > 0 && lk->restarted) { e->result = "another face"; break; }
        int accept = ff_vp_end_frame(&vp, &lk->lr);
        e->looked++;
        if (vp.streak != e->looked) { e->result = "not accepted"; break; }
        live_log_add(&e->live, fp, lk->ir_face, &lk->lr, 1);
        if (lk->lr.live_score > e->best_live) e->best_live = lk->lr.live_score;
        if (!whole || e->looked < FF_VP_LIT_FRAMES) continue;

        /* The last picture decides, and has to pass by itself too. */
        if (!accept) { e->result = "not accepted"; break; }
        struct ff_liveness_result lr;
        live_reset(&alone, dev);
        look_live(fp, lk, &alone, &lr);
        if (ff_vp_is_spoof(lr.reason) || !(lr.live_score >= FF_LIVE_PASS)) { e->result = "last not accepted alone"; break; }
        if (!face_straight_on(lk->ir_face)) { e->result = "not facing the screen"; break; }
        if (suspended_ms() - slept > FF_WARM_SLEPT_MS) { e->result = "suspended"; fresh = 0; break; }
        if (client_cancelled(client_fd)) { e->result = "cancelled"; break; }
        e->result = "accepted";
        e->sim = ff_vp_score(&vp);
        e->last_frame_ms = fmax(fp->ir_arrive_ms, fp->rgb_arrive_ms) - t_start;
        ok = 1;
        break;
    }
    if (!ok) *have_frame = fresh && (fp->has_rgb || fp->rgb_dark);
    explicit_bzero(old, FF_EARLY_PICTURES * sizeof(*old));
    free(old);
    return ok;
}

static int lookup_user_uid(const char *user, uid_t *uid_out) {
    struct passwd pwd;
    struct passwd *res = NULL;
    char buf[4096];
    int rc = getpwnam_r(user, &pwd, buf, sizeof(buf), &res);
    if (rc != 0 || !res) return -1;
    *uid_out = res->pw_uid;
    return 0;
}

static struct ff_lockout_entry *find_lockout_entry(struct ff_daemon *d, const char *user) {
    for (int i = 0; i < FF_LOCKOUT_SLOTS; i++) {
        if (d->lockout[i].user[0] != '\0' && strcmp(d->lockout[i].user, user) == 0) {
            return &d->lockout[i];
        }
    }
    return NULL;
}

/* Returns NULL only when every slot holds an active lockout (caller must fail closed). */
static struct ff_lockout_entry *get_lockout_entry(struct ff_daemon *d, const char *user,
                                                    double now_ms) {
    struct ff_lockout_entry *e = find_lockout_entry(d, user);
    if (e) {
        e->last_touch_ms = now_ms;
        return e;
    }
    int victim = -1;
    for (int i = 0; i < FF_LOCKOUT_SLOTS; i++) {
        if (d->lockout[i].user[0] == '\0') {
            victim = i;
            break;
        }
        /* Never evict a locked-out user: otherwise touching enough other accounts
         * (e.g. via su) would silently clear someone else's lockout. */
        if (d->lockout[i].locked_out) continue;
        if (victim < 0 || d->lockout[i].last_touch_ms < d->lockout[victim].last_touch_ms) {
            victim = i;
        }
    }
    if (victim < 0) return NULL;
    memset(&d->lockout[victim], 0, sizeof(d->lockout[victim]));
    copy_str(d->lockout[victim].user, sizeof(d->lockout[victim].user), user);
    d->lockout[victim].last_touch_ms = now_ms;
    return &d->lockout[victim];
}

static void clear_lockout(struct ff_daemon *d, const char *user) {
    struct ff_lockout_entry *e = find_lockout_entry(d, user);
    if (e) memset(e, 0, sizeof(*e));
}

static uint32_t record_verify_result(struct ff_daemon *d, const char *user,
                                     enum ff_resp_status status, double now_ms) {
    struct ff_lockout_entry *e = get_lockout_entry(d, user, now_ms);
    if (!e) return 0;
    if (status == FF_RESP_OK) {
        e->consec_fails = 0;
        e->match_fails = 0;
        e->cut_short_ms = 0.0;
    } else if (status == FF_RESP_NO_MATCH || status == FF_RESP_SPOOF ||
               status == FF_RESP_NO_FACE || status == FF_RESP_TIMEOUT) {
        e->consec_fails++;
        /* Only a face that was seen and rejected counts toward lockout; "nobody there"
         * must not let an unattended sudo prompt lock the owner out. */
        if (status == FF_RESP_NO_MATCH || status == FF_RESP_SPOOF) {
            e->match_fails++;
            if (e->match_fails >= FF_LOCKOUT_MATCH_FAILS && !e->locked_out) {
                e->locked_out = 1;
                log_msg("face auth locked out for user=%s after %u failed matches; "
                        "password login required to re-enable", user, e->match_fails);
            }
        }
    }
    return e->consec_fails;
}

static void record_cut_short(struct ff_daemon *d, const char *user, double ms, double now_ms) {
    struct ff_lockout_entry *e = get_lockout_entry(d, user, now_ms);
    if (!e) return;
    e->cut_short_ms += fmin(ms, FF_LOCKOUT_CUT_SHORT_MS);
    if (e->cut_short_ms < FF_LOCKOUT_CUT_SHORT_MS) return;
    e->cut_short_ms = 0.0;
    (void)record_verify_result(d, user, FF_RESP_NO_MATCH, now_ms);
}

static void init_response(const struct ff_daemon *d, struct ff_response *resp) {
    memset(resp, 0, sizeof(*resp));
    resp->magic = FF_PROTO_MAGIC;
    resp->version = FF_PROTO_VERSION;
    resp->status = FF_RESP_ERROR;
    resp->flags = d->config_flags;
    resp->identity_score = -1.0f;
    copy_str(resp->ir_path, sizeof(resp->ir_path), d->ir_path);
    copy_str(resp->rgb_path, sizeof(resp->rgb_path), d->rgb_path);
    copy_str(resp->model_name, sizeof(resp->model_name), ff_face_pipe_rec_name(d->pipe));
}

static void handle_status(const struct ff_daemon *d, const struct ff_request *req,
                          struct ff_response *resp) {
    resp->status = FF_RESP_OK;
    resp->flags = d->config_flags;
    if (req->user[0] != '\0' && sanitize_user(req->user)) {
        struct ff_user_devices dev;
        load_user_devices(d, req->user, &dev);
        if (dev.pin == FF_CAMPIN_OK) {
            copy_str(resp->ir_path, sizeof(resp->ir_path), dev.ir);
            copy_str(resp->rgb_path, sizeof(resp->rgb_path), dev.rgb);
        }
        struct ff_template_store *st = calloc(1, sizeof(*st));
        if (st) {
            if (ff_templates_load_any(d->cfg.store_dir, req->user, st) == 0) {
                resp->enrolled_ir = st->n_ir;
                resp->enrolled_rgb = st->n_rgb;
            }
            explicit_bzero(st, sizeof(*st));
            free(st);
        }
    }
    copy_str(resp->message, sizeof(resp->message), "ok");
    if (req->user[0] != '\0') {
        const struct ff_lockout_entry *e = find_lockout_entry((struct ff_daemon *)d, req->user);
        if (e && e->locked_out) {
            copy_str(resp->message, sizeof(resp->message),
                     "locked out: sign in with your password to re-enable face auth");
        }
    }
}

static void handle_config(struct ff_daemon *d, const struct ff_request *req,
                          struct ff_response *resp) {
    d->config_flags = req->flags & FF_CONFIG_FLAGS_MASK;
    resp->flags = d->config_flags;
    resp->status = FF_RESP_OK;
    copy_str(resp->message, sizeof(resp->message), "config updated");
}

static void handle_delete(const struct ff_daemon *d, const struct ff_request *req,
                          struct ff_response *resp) {
    char path[FF_PATH_MAX];
    if (build_tpl_path(d, req->user, path, sizeof(path)) != 0) {
        resp->status = FF_RESP_DENIED;
        copy_str(resp->message, sizeof(resp->message), "invalid username");
        return;
    }
    int unlinked = 0;
    if (unlink(path) == 0) unlinked = 1;
    char cred_path[FF_PATH_MAX];
    int cn = snprintf(cred_path, sizeof(cred_path), "%s/%s.fftpl.cred", d->cfg.store_dir, req->user);
    if (cn > 0 && (size_t)cn < sizeof(cred_path) && unlink(cred_path) == 0) unlinked = 1;
    if (unlinked) {
        resp->status = FF_RESP_OK;
        copy_str(resp->message, sizeof(resp->message), "deleted");
    } else if (errno == ENOENT) {
        resp->status = FF_RESP_OK;
        copy_str(resp->message, sizeof(resp->message), "not enrolled");
    } else {
        resp->status = FF_RESP_ERROR;
        copy_str(resp->message, sizeof(resp->message), strerror(errno));
    }
}

/* The palm that comes closest to a raised hand, and what is wrong with it. */
static enum ff_hand_reason best_hand(const struct ff_face_det *face, const struct ff_palm_det *palms, int n,
                                     int holding, struct ff_hand_place *at) {
    enum ff_hand_reason best = FF_HAND_NONE;
    for (int k = 0; k < n; k++) {
        struct ff_hand_place p;
        enum ff_hand_reason why = ff_hand_check(face, &palms[k], holding, &p);
        if (why == FF_HAND_RAISED) { *at = p; return why; }
        if (best == FF_HAND_NONE || p.score > at->score) { best = why; *at = p; }
    }
    return best;
}

/* Start the cameras this user's face was set up with, ahead of a verify. They run until the
 * client disconnects at the latest. */
static void handle_warm(struct ff_daemon *d, int client_fd, const struct ff_request *req, struct ff_response *resp) {
    if (!(d->config_flags & FF_FLAG_START_EARLY)) {
        resp->status = FF_RESP_BUSY;
        copy_str(resp->message, sizeof(resp->message), "switched off");
        return;
    }
    char tpl[FF_PATH_MAX], sealed[FF_PATH_MAX + 8];
    if (build_tpl_path(d, req->user, tpl, sizeof(tpl)) != 0) {
        resp->status = FF_RESP_DENIED;
        copy_str(resp->message, sizeof(resp->message), "invalid username");
        return;
    }
    (void)snprintf(sealed, sizeof(sealed), "%s.cred", tpl);
    struct stat sb;
    struct ff_user_devices dev;
    load_user_devices(d, req->user, &dev);
    if (dev.pin != FF_CAMPIN_OK || (lstat(tpl, &sb) != 0 && lstat(sealed, &sb) != 0)) {
        resp->status = FF_RESP_NOT_ENROLLED;
        copy_str(resp->message, sizeof(resp->message), "no enrolled face with its own cameras");
        return;
    }
    const struct ff_lockout_entry *cd = find_lockout_entry(d, req->user);
    if (cd && cd->locked_out) {
        resp->status = FF_RESP_LOCKED_OUT;
        copy_str(resp->message, sizeof(resp->message), "locked out: password required");
        return;
    }

    struct ff_warm *w = &d->warm;
    double slept = suspended_ms();
    if (w->started) {
        pthread_mutex_lock(&w->mu);
        int running = !w->done && slept - w->slept_ms <= FF_WARM_SLEPT_MS;
        pthread_mutex_unlock(&w->mu);
        if (running) {
            resp->status = FF_RESP_BUSY;
            copy_str(resp->message, sizeof(resp->message), "cameras already on");
            return;
        }
        (void)warm_end(d, 0);
    }
    double now = ff_now_ms();
    if (d->verify_end_ms > 0.0 && now - d->verify_end_ms < FF_WARM_AFTER_VERIFY_MS) {
        /* It waited in the queue behind the verify it was sent for. */
        resp->status = FF_RESP_BUSY;
        copy_str(resp->message, sizeof(resp->message), "face check just finished");
        return;
    }
    if (client_cancelled(client_fd)) {
        resp->status = FF_RESP_CANCELLED;
        return;
    }
    double paid = d->warm_paid_ms > now + slept ? d->warm_paid_ms : now + slept;
    if (paid - (now + slept) > (FF_WARM_BURST - 1) * (double)d->cfg.warm_every_ms) {
        resp->status = FF_RESP_BUSY;
        copy_str(resp->message, sizeof(resp->message), "too soon after the last time");
        return;
    }

    resp->status = FF_RESP_ERROR;
    copy_str(resp->message, sizeof(resp->message), "could not start the cameras");
    w->ring = calloc(1, sizeof(*w->ring));
    if (!w->ring) return;
    copy_str(w->user, sizeof(w->user), req->user);
    copy_str(w->rgb, sizeof(w->rgb), dev.rgb);
    copy_str(w->ir, sizeof(w->ir), dev.ir);
    w->ring->flash = use_flash(d);
    w->ring->late_pairs = 1; /* handle_verify leaves them out where they are not wanted */
    w->dark_thresh = d->cfg.dark_thresh;
    w->pipe = d->pipe;
    w->no_face_ms = d->cfg.warm_no_face_ms;
    w->cap_ms = d->cfg.warm_cap_ms;
    w->start_ms = now;
    w->slept_ms = slept;
    w->client_fd = fcntl(client_fd, F_DUPFD_CLOEXEC, 3);
    w->wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    pthread_mutex_init(&w->mu, NULL);
    if (w->client_fd < 0 || w->wake_fd < 0 || pthread_create(&w->thread, NULL, warm_main, w) != 0) {
        pthread_mutex_destroy(&w->mu);
        if (w->client_fd >= 0) close(w->client_fd);
        if (w->wake_fd >= 0) close(w->wake_fd);
        free(w->ring);
        memset(w, 0, sizeof(*w));
        return;
    }
    w->started = 1;
    d->warm_paid_ms = paid + d->cfg.warm_every_ms;
    log_msg("warm user=%s cameras on", req->user);
    resp->status = FF_RESP_OK;
    copy_str(resp->message, sizeof(resp->message), "cameras starting");
}

/* Tells the caller something about the raised hand, for display only. */
static void tell_hand(int client_fd, const struct ff_response *resp, uint32_t flag, const char *message) {
    struct ff_response prog = *resp;
    prog.status = FF_RESP_PROGRESS;
    prog.flags |= flag;
    explicit_bzero(prog.auth_token, sizeof(prog.auth_token));
    copy_str(prog.message, sizeof(prog.message), message);
    (void)write_full(client_fd, &prog, sizeof(prog));
}

/* May a hand still be up beside the head, in either image? */
static int hand_still_up(struct ff_face_pipe *pipe, const struct ff_frame_pair *fp,
                         const struct ff_face_det *rgb_face, const struct ff_face_det *ir_face) {
    struct ff_palm_det palms[FF_MAX_PALMS];
    int n = ff_detect_palm_grey(pipe, fp->ir, fp->ir_w, fp->ir_h, fp->ir_bytesperline,
                                FF_GESTURE_NEAR_SCORE, palms, FF_MAX_PALMS);
    if (n < 0) return 1;
    for (int k = 0; k < n; k++) if (ff_hand_near_head(ir_face, &palms[k])) return 1;
    if (!rgb_face) return 0;
    n = ff_detect_palm_yuyv(pipe, fp->rgb, fp->rgb_w, fp->rgb_h, fp->rgb_bytesperline,
                            FF_GESTURE_NEAR_SCORE, palms, FF_MAX_PALMS);
    if (n < 0) return 1;
    for (int k = 0; k < n; k++) if (ff_hand_near_head(rgb_face, &palms[k])) return 1;
    return 0;
}

static void handle_verify(struct ff_daemon *d, int client_fd,
                          const struct ff_request *req, struct ff_response *resp) {
    double t_start = ff_now_ms();
    int dry_run = (req->flags & FF_FLAG_DRY_RUN) != 0;
    /* Daemon setting only: a client must not be able to pick the easier mode. */
    int allow_dark_ir = (d->config_flags & FF_FLAG_ALLOW_DARK_IR) != 0;
    int want_gesture = !dry_run && (req->flags & FF_FLAG_GESTURE_CONFIRM) != 0;
    if (want_gesture && !ff_face_pipe_has_palm(d->pipe)) {
        /* Fail closed: the caller asked for a raised hand and we cannot check for one. */
        resp->status = FF_RESP_ERROR;
        copy_str(resp->message, sizeof(resp->message), "gesture model unavailable");
        return;
    }

    uint32_t timeout_ms = req->timeout_ms ? req->timeout_ms : FF_DEFAULT_TIMEOUT_MS;
    if (timeout_ms > FF_MAX_TIMEOUT_MS) timeout_ms = FF_MAX_TIMEOUT_MS;
    int enhanced = !dry_run && (req->flags & FF_FLAG_HEAD_TURN) != 0;
    if (enhanced && timeout_ms < FF_ENH_MIN_TIMEOUT_MS) timeout_ms = FF_ENH_MIN_TIMEOUT_MS;

    char tpl_path[FF_PATH_MAX];
    if (!dry_run && build_tpl_path(d, req->user, tpl_path, sizeof(tpl_path)) != 0) {
        resp->status = FF_RESP_DENIED;
        copy_str(resp->message, sizeof(resp->message), "invalid username");
        return;
    }

    struct ff_template_store *tpl = calloc(1, sizeof(*tpl));
    struct ff_cam_ring *ring = NULL;
    struct ff_frame_pair *fp = NULL;
    if (!tpl) {
        resp->status = FF_RESP_ERROR;
        copy_str(resp->message, sizeof(resp->message), "out of memory");
        return;
    }

    if (!dry_run) {
        if (ff_templates_load_any(d->cfg.store_dir, req->user, tpl) != 0 ||
            (tpl->n_ir == 0 && tpl->n_rgb == 0)) {
            resp->status = FF_RESP_NOT_ENROLLED;
            copy_str(resp->message, sizeof(resp->message), "no enrolled templates");
            explicit_bzero(tpl, sizeof(*tpl));
            free(tpl);
            return;
        }
        resp->enrolled_ir = tpl->n_ir;
        resp->enrolled_rgb = tpl->n_rgb;

        /* Lockout state is only tracked for enrolled users, so unknown names
         * cannot be used to churn the table. */
        struct ff_lockout_entry *cd = get_lockout_entry(d, req->user, t_start);
        /* No pause after a few misses: a miss takes the whole timeout as it is, and Plasma's
         * lock screen gives up on face unlock after a few answers in quick succession. */
        if (!cd || cd->locked_out) {
            resp->status = FF_RESP_LOCKED_OUT;
            copy_str(resp->message, sizeof(resp->message), "locked out: password required");
            explicit_bzero(tpl, sizeof(tpl[0]));
            free(tpl);
            return;
        }
    }

    fp = calloc(1, sizeof(*fp));
    struct ff_user_devices dev;
    load_user_devices(d, req->user, &dev);

    /* Only for a plain face check, where one frame more or less is noticeable. */
    int late_ok = !dry_run && !want_gesture && !enhanced;
    struct look *lk = calloc(1, sizeof(*lk));

    /* Cameras already running? Use them, but only what they see from now on, unless
     * early_check can accept with the help of the pictures from just before. */
    ring = fp && lk && !dry_run ? warm_take(d, req->user, &dev) : warm_end(d, 0);
    int warm = ring != NULL;
    int have_frame = 0;           /* there is a frame in fp to be looked at */
    int early_ok = 0;
    struct early_check early = {0};
    if (warm) {
        double limit = warm_first_limit(ring);
        if (late_ok && ring->flash_on && ring->rgb.fd >= 0) {
            early_ok = early_check(d, ring, &dev, tpl, client_fd, t_start, fmin(limit, t_start + timeout_ms),
                                   fp, lk, &early, &have_frame);
            log_msg("verify early user=%s stored=%d looked=%d: %s", req->user, early.stored, early.looked, early.result);
        }
        if (!early_ok && !have_frame) have_frame = warm_first_frame(ring, fp, t_start, limit);
    }
    if (warm && !early_ok && !have_frame) {
        log_msg("verify user=%s: no new picture from the running cameras; opening them again", req->user);
        ff_cam_ring_stop(ring);
        free(ring);
        ring = NULL;
        warm = 0;
    }
    if (!warm) ring = calloc(1, sizeof(*ring));
    if (!ring || !fp || !lk) {
        resp->status = FF_RESP_ERROR;
        copy_str(resp->message, sizeof(resp->message), "out of memory");
        free(fp);
        free(lk);
        free(ring);
        free(tpl);
        return;
    }

    int cam_rc = 0;
    if (!warm) {
        ring->late_pairs = late_ok;
        ring->flash = use_flash(d);
    }
    if (warm) {
        /* running, and the first frame is in fp */
    } else if (dev.pin == FF_CAMPIN_OK) {
        /* Only the cameras this face was set up with. No searching for others. */
        cam_rc = ff_cam_ring_start(ring, dev.rgb, dev.ir, d->cfg.dark_thresh);
    } else if (dev.pin == FF_CAMPIN_BAD) {
        log_msg("verify user=%s refused: camera record is damaged", req->user);
        cam_rc = -1;
    } else {
        cam_rc = start_cameras_with_heal(d, ring);
        copy_str(dev.ir, sizeof(dev.ir), d->ir_path);
        copy_str(dev.rgb, sizeof(dev.rgb), d->rgb_path);
    }
    double t_cams = ff_now_ms();
    if (cam_rc != 0) {
        resp->status = FF_RESP_ERROR;
        copy_str(resp->message, sizeof(resp->message),
                 dev.pin == FF_CAMPIN_BAD ? FF_MSG_SETUP_AGAIN : FF_MSG_NO_IR);
        free(fp);
        free(lk);
        free(ring);
        free(tpl);
        return;
    }
    copy_str(resp->ir_path, sizeof(resp->ir_path), dev.ir);
    copy_str(resp->rgb_path, sizeof(resp->rgb_path), dev.rgb);

    /* Missing, busy or broken is not the same as dark: never fall back to IR alone. */
    if (!dry_run && ring->rgb.fd < 0) {
        ff_cam_ring_stop(ring);
        log_msg("verify user=%s refused: colour camera unavailable", req->user);
        resp->status = FF_RESP_ERROR;
        copy_str(resp->message, sizeof(resp->message), FF_MSG_NO_RGB);
        free(fp);
        free(lk);
        free(ring);
        explicit_bzero(tpl, sizeof(*tpl));
        free(tpl);
        return;
    }

    struct ff_liveness_ctx live_ctx;
    live_reset(&live_ctx, &dev);

    double deadline = t_start + (double)timeout_ms;
    int saw_face = 0;
    double first_face_ms = 0.0;   /* time stamp of the first picture with a face */
    int matched = 0;
    int cancelled = 0;
    int basic_ok = 0;             /* passed everything except the enhanced check */
    struct ff_enhanced enh;
    memset(&enh, 0, sizeof(enh));
    struct ff_verify_policy vp;
    ff_vp_init(&vp, d->cfg.sim_thresh, d->cfg.sim_thresh_ir, allow_dark_ir);
    float best_live = 0.0f;
    int blink_seen = 0;
    uint32_t last_used_ir_only = 0;
    uint32_t consec_hi_spoof = 0;
    uint32_t consec_impostor = 0;
    enum ff_spoof_reason last_reason = FF_SPOOF_INSUFFICIENT_DATA;
    enum ff_spoof_reason last_spoof = FF_SPOOF_NONE;
    struct ff_liveness_result last_lr;
    memset(&last_lr, 0, sizeof(last_lr));
    struct live_log live = {0};
    uint32_t reason_counts[8] = {0};

    struct ff_palm_det palms[FF_MAX_PALMS];
    uint64_t ir_seq = 0;          /* number of the frame that *lk describes */
    double first_ir_ms = -1.0, first_pair_ms = -1.0, last_frame_ms = -1.0;
    unsigned late_pairs = 0;
    unsigned ir_seen = 0, rgb_seen = 0;             /* images looked at, with or without a face */
    double ir_light = 0.0, rgb_light = 0.0;
    int flash_on = ring->flash_on; /* the ring is gone by the time this is logged */
    int face_verified = 0;
    int hand_held = 0;            /* raise seen; kept so a slower head turn need not wait for it */
    struct ff_gesture_hold hold = {0};
    ff_gesture_hold_reset(&hold);
    if (ring->flash_on) hold.gap_ms = FF_GESTURE_GAP_FLASH_MS;
    /* Still up from the last approval? Then it must not approve a second request, which may
     * have been waiting behind the first. */
    int lower_first = want_gesture && d->hand_used_ms > 0.0 && t_start - d->hand_used_ms < FF_HAND_AGAIN_MS;
    int lowered = 0;              /* pictures in a row without a raised hand */
    double lowered_ms = 0.0;      /* time stamp of the first of them */
    int lowered_colour = 0;       /* how many of them had the face in colour */
    int told_lower = 0;           /* the caller shows "lower your hand" */
    int up_run = 0;               /* pictures in a row with a hand up */
    unsigned lower_pics = 0, lower_up = 0; /* pictures while waiting for it to go down, and with it up */
    double lower_done_ms = -1.0;
    if (lower_first) tell_hand(client_fd, resp, FF_RESP_FLAG_HAND_WAIT, "no raised hand yet");
    /* Per-verify gesture timing, logged once at the end: when the face was accepted,
     * when a raised hand was first counted, how often the hold restarted, and why
     * frames did not count. */
    struct {
        double face_ok_ms, first_raised_ms, last_hold_start_ms;
        unsigned frames, no_face, sim_low, src_rgb, src_ir, no_palm, rule_no, raised, restarts;
        unsigned ir_fallback, ir_fallback_hit;
        unsigned why[FF_HAND_REASONS]; /* images by what ff_hand_check() said */
        struct ff_hand_place off, on;  /* where the last rejected and the last accepted palm were */
    } gd = { .face_ok_ms = -1.0, .first_raised_ms = -1.0, .last_hold_start_ms = -1.0 };

    if (early_ok) {
        matched = saw_face = 1;
        best_live = early.best_live;
        blink_seen = lk->lr.blink_seen;
        last_reason = lk->lr.reason;
        last_lr = lk->lr;
        live = early.live;
        last_frame_ms = early.last_frame_ms;
        resp->status = FF_RESP_OK;
        copy_str(resp->message, sizeof(resp->message), "verified");
        resp->frames_used = (uint32_t)early.looked;
        resp->identity_score = early.sim;
    }

    while (!g_stop && !matched) {
        double now = ff_now_ms();
        if (now >= deadline) break;
        if (client_cancelled(client_fd)) {
            cancelled = 1;
            break;
        }

        int rem_ms = (int)(deadline - now);
        if (rem_ms > 100) rem_ms = 100;
        if (rem_ms < 1) rem_ms = 1;

        int pr = have_frame ? 1 : ff_cam_ring_pop(ring, fp, rem_ms);
        have_frame = 0;
        if (pr == 0) continue;
        if (pr < 0) break;
        if (!fp->has_ir) continue;
        if (warm && !frame_since(fp, t_start)) continue;

        if (first_ir_ms < 0.0) first_ir_ms = fp->ir_arrive_ms - t_start;
        if (first_pair_ms < 0.0 && fp->has_rgb) first_pair_ms = fp->rgb_arrive_ms - t_start;
        last_frame_ms = (fp->has_rgb && fp->rgb_arrive_ms > fp->ir_arrive_ms ? fp->rgb_arrive_ms
                                                                             : fp->ir_arrive_ms) - t_start;

        /* The colour image of an infrared image already looked at: keep what was found in it. */
        int repeat = fp->ir_repeat && ir_seq != 0 && fp->seq == ir_seq + 1;
        if (repeat && !late_ok) continue;
        if (repeat) late_pairs++;
        ir_seq = fp->seq;
        if (fp->has_rgb) {
            rgb_seen++;
            rgb_light += fp->rgb_luma;
        }
        if (!repeat) {
            ir_seen++;
            ir_light += fp->ir_luma;
        }
        int found = look_infrared(d, fp, &vp, repeat, lk);
        if (lk->n_ir <= 0 && want_gesture) {
            int prev = hold.frames;
            lowered = 0;
            (void)ff_gesture_hold_update(&hold, fp->ir_ktime_ms, 0);
            gd.frames++;
            gd.no_face++;
            if (prev > 0 && hold.frames == 0) gd.restarts++;
        }
        if (!found) continue;

        if (!saw_face) first_face_ms = fp->ir_ktime_ms;
        saw_face = 1;
        if (!repeat) resp->frames_used++;

        look_judge(d, &dev, tpl, fp, repeat, &vp, &live_ctx, lk);
        const struct ff_face_det *ir_face = lk->ir_face, *rgb_face = lk->rgb_face;
        const struct ff_liveness_result lr = lk->lr;
        const int use_rgb = lk->use_rgb;
        const float sim = lk->sim;
        int restarted = lk->restarted;
        if (restarted) face_verified = 0;
        if (enhanced) {
            if (vp.new_face) ff_enh_reset(&enh);
            if (vp.unmatched) ff_enh_break(&enh, fp->ir_ktime_ms, !(sim >= FF_VP_STRANGER_SIM));
            else ff_enh_update(&enh, fp->ir_ktime_ms, ir_face);
            /* The owner scores badly for a moment mid-turn. Forget the hand only when the
             * turn is forgotten too: another face, or a stranger for a while. */
            restarted = vp.new_face || (enh.stranger_since > 0.0 &&
                                        fp->ir_ktime_ms - enh.stranger_since >= FF_ENH_STRANGER_MS);
        }
        if (restarted) {
            /* The caller already shows it as done. */
            if (hand_held) tell_hand(client_fd, resp, FF_RESP_FLAG_HAND_RAISE, "raise the hand again");
            hand_held = 0;
            ff_gesture_hold_reset(&hold);
        }

        if (lr.live_score > best_live) best_live = lr.live_score;
        if (lr.blink_seen) blink_seen = 1;
        last_reason = lr.reason;
        if (ff_vp_is_spoof(lr.reason)) last_spoof = lr.reason;
        last_lr = lr;
        if (!repeat && lr.reason != FF_SPOOF_NO_RGB_FACE) live_log_add(&live, fp, ir_face, &lr, use_rgb);
        if ((unsigned)lr.reason < 8u) reason_counts[(unsigned)lr.reason]++;
        last_used_ir_only = use_rgb ? 0u : 1u;

        /* Track sustained high-confidence spoof signals after warm-up (alpha). */
        if ((now - t_start) >= FF_LOCK_WARMUP_MS &&
            (lr.reason == FF_SPOOF_SCREEN_ABSORB_IR ||
             lr.reason == FF_SPOOF_CROSS_SPEC_MISMATCH)) {
            consec_hi_spoof++;
        } else {
            consec_hi_spoof = 0;
        }

        if (dry_run) {
            resp->status = FF_RESP_OK;
            resp->live_score = lr.live_score;
            resp->blink_seen = (uint32_t)blink_seen;
            resp->used_ir_only = last_used_ir_only;
            copy_str(resp->message, sizeof(resp->message), "dry-run face detected");
            matched = 1;
            break;
        }

        float thresh = use_rgb ? vp.thresh : vp.thresh_dark;

        /* Track sustained unknown face strictly inside dead-zone (< 0.25). */
        if (sim >= -0.99f && sim < FF_IMPOSTOR_LOCK_SIM) {
            if (!repeat) consec_impostor++;
        } else {
            consec_impostor = 0;
        }

        int face_ok_now = ff_vp_end_frame(&vp, &lr);
        if (enhanced && face_ok_now) {
            basic_ok = 1;
            face_ok_now = enh.turned;
        }
        resp->identity_score = ff_vp_score(&vp);
        resp->live_score = lr.live_score;
        resp->blink_seen = (uint32_t)blink_seen;
        resp->used_ir_only = last_used_ir_only;

        if (want_gesture) {
            if (face_ok_now && !face_verified) {
                face_verified = 1;
                gd.face_ok_ms = now - t_start;
                log_msg("verify user=%s face accepted", req->user);
                /* Interim message so the PAM module / HUD can show the face step as done.
                 * Carries no token and is never treated as success. */
                struct ff_response prog = *resp;
                prog.status = FF_RESP_PROGRESS;
                explicit_bzero(prog.auth_token, sizeof(prog.auth_token));
                copy_str(prog.message, sizeof(prog.message), "face recognised");
                (void)write_full(client_fd, &prog, sizeof(prog));
            }
            /* Look for the hand from the first frame, in parallel with face acceptance,
             * so the two waits overlap instead of adding up. Each counted frame still needs
             * the identity to match in that frame and the palm beside that same face. */
            int raised = 0;
            gd.frames++;
            if (sim < thresh) gd.sim_low++;
            if (lower_first) {
                int up = sim >= thresh && hand_still_up(d->pipe, fp, rgb_face, ir_face);
                lower_pics++;
                lower_up += up;
                up_run = up ? up_run + 1 : 0;
                /* Not for a hand on its way down, and only for as long as one is seen. */
                if (up_run >= 2 && !told_lower) {
                    told_lower = 1;
                    tell_hand(client_fd, resp, FF_RESP_FLAG_HAND_LOWER, "lower the hand first");
                } else if (!up && told_lower) {
                    told_lower = 0;
                    tell_hand(client_fd, resp, FF_RESP_FLAG_HAND_WAIT, "no raised hand yet");
                }
                if (up || sim < thresh) {
                    lowered = 0;
                } else {
                    if (lowered++ == 0) { lowered_ms = fp->ir_ktime_ms; lowered_colour = 0; }
                    lowered_colour += rgb_face != NULL;
                }
                if (lowered >= FF_HAND_LOWERED_FRAMES &&
                    fp->ir_ktime_ms - lowered_ms >= (lowered_colour >= FF_HAND_LOWERED_COLOUR ? FF_HAND_LOWERED_MS : FF_HAND_LOWERED_DARK_MS)) {
                    lower_first = 0;
                    lower_done_ms = ff_now_ms() - t_start;
                    tell_hand(client_fd, resp, FF_RESP_FLAG_HAND_RAISE, "the hand may be raised");
                }
            } else if (sim >= thresh && !hand_held) {
                int on_rgb = rgb_face != NULL;
                if (on_rgb) gd.src_rgb++; else gd.src_ir++;
                int n_palm = on_rgb
                    ? ff_detect_palm_yuyv(d->pipe, fp->rgb, fp->rgb_w, fp->rgb_h, fp->rgb_bytesperline,
                                          FF_GESTURE_KEEP_SCORE, palms, FF_MAX_PALMS)
                    : ff_detect_palm_grey(d->pipe, fp->ir, fp->ir_w, fp->ir_h, fp->ir_bytesperline,
                                          FF_GESTURE_KEEP_SCORE, palms, FF_MAX_PALMS);
                const struct ff_face_det *ref = on_rgb ? rgb_face : ir_face;
                int holding = ff_gesture_holding(&hold, fp->ir_ktime_ms);
                struct ff_hand_place at = {0};
                enum ff_hand_reason why = best_hand(ref, palms, n_palm, holding, &at);
                /* The colour detector can miss a raised hand, mostly right after the cameras
                 * start. When it found no palm, or none it was sure of, check the same frame
                 * on infrared. A palm it was sure of and the rule rejected is never overridden. */
                if (on_rgb && (why == FF_HAND_NONE || why == FF_HAND_UNSURE)) {
                    gd.ir_fallback++;
                    struct ff_hand_place ir_at = {0};
                    n_palm = ff_detect_palm_grey(d->pipe, fp->ir, fp->ir_w, fp->ir_h, fp->ir_bytesperline,
                                                 FF_GESTURE_KEEP_SCORE, palms, FF_MAX_PALMS);
                    enum ff_hand_reason ir_why = best_hand(ir_face, palms, n_palm, holding, &ir_at);
                    if (ir_why == FF_HAND_RAISED) gd.ir_fallback_hit++;
                    if (ir_why == FF_HAND_RAISED || why == FF_HAND_NONE) { why = ir_why; at = ir_at; }
                }
                raised = why == FF_HAND_RAISED;
                gd.why[why]++;
                if (raised) gd.on = at;
                else if (why != FF_HAND_NONE) gd.off = at;
                if (why == FF_HAND_NONE) gd.no_palm++;
                else if (!raised) gd.rule_no++;
            }
            if (raised) {
                gd.raised++;
                if (gd.first_raised_ms < 0) gd.first_raised_ms = now - t_start;
            }
            int prev_hold = hold.frames;
            double prev_start = hold.start_ms;
            if (!hand_held && ff_gesture_hold_update(&hold, fp->ir_ktime_ms, raised)) {
                hand_held = 1;
                if (!face_verified) tell_hand(client_fd, resp, FF_RESP_FLAG_HAND_SEEN, "raised hand seen");
            }
            if (prev_hold > 0 && (hold.frames == 0 || hold.start_ms != prev_start)) gd.restarts++;
            if (hold.frames == 1 && raised) gd.last_hold_start_ms = now - t_start;
            if (!(face_verified && hand_held)) continue;
            resp->status = FF_RESP_OK;
            copy_str(resp->message, sizeof(resp->message), "verified (raised hand)");
            matched = 1;
            d->hand_used_ms = ff_now_ms();
            break;
        }

        if (face_ok_now) {
            resp->status = FF_RESP_OK;
            copy_str(resp->message, sizeof(resp->message),
                     use_rgb ? "verified" : "verified (dark IR-only)");
            matched = 1;
            break;
        }
    }

    /* What the cameras did in their first moments, to see where a slow start loses its time. */
    char started[1600] = "";
    double ir_on = ring->ir.t_streamon - ring->t_open_start, rgb_on = ring->rgb.t_streamon - ring->t_open_start;
    if (!dry_run) ff_cam_ring_trace(ring, started, sizeof(started));

    /* Always power off cameras immediately upon leaving capture loop. Once accepted, the
     * answer need not wait for it; otherwise the caller may want the cameras next. */
    if (matched && !dry_run) {
        cameras_off_async(d, ring);
        ring = NULL;
    } else {
        ff_cam_ring_stop(ring);
    }

    resp->latency_ms = (uint32_t)(ff_now_ms() - t_start);
    resp->live_score = best_live;
    resp->blink_seen = (uint32_t)blink_seen;
    resp->used_ir_only = last_used_ir_only;

    if (cancelled || g_stop) {
        /* Judged as below, had it run to the end. */
        if (cancelled && !dry_run && saw_face && !(want_gesture && face_verified) &&
            (ff_vp_outcome(&vp) != FF_VP_UNDECIDED || (ff_vp_is_spoof(last_reason) && best_live < 0.5f))) {
            record_cut_short(d, req->user, vp.face_ms - first_face_ms, ff_now_ms());
        }
        resp->status = FF_RESP_CANCELLED;
        copy_str(resp->message, sizeof(resp->message), "cancelled");
    } else if (!matched) {
        if (want_gesture && face_verified) {
            /* Right person, but no deliberate confirmation: not a failed match. */
            resp->status = FF_RESP_TIMEOUT;
            copy_str(resp->message, sizeof(resp->message), "face matched; no raised hand");
        } else if (!saw_face) {
            resp->status = FF_RESP_NO_FACE;
            copy_str(resp->message, sizeof(resp->message), "no face detected");
        } else if (ff_vp_outcome(&vp) == FF_VP_SPOOF ||
                   (ff_vp_is_spoof(last_reason) && best_live < 0.5f)) {
            resp->status = FF_RESP_SPOOF;
            copy_str(resp->message, sizeof(resp->message), ff_spoof_reason_str(last_spoof));
        } else if (ff_vp_outcome(&vp) == FF_VP_NO_MATCH) {
            resp->status = FF_RESP_NO_MATCH;
            copy_str(resp->message, sizeof(resp->message), "identity mismatch");
        } else {
            resp->status = FF_RESP_TIMEOUT;
            copy_str(resp->message, sizeof(resp->message),
                     basic_ok ? FF_MSG_TURN :
                     2 * vp.no_rgb_face >= vp.judged ? FF_MSG_NO_RGB_FACE
                                                     : "verification timeout");
        }
    }

    uint32_t consec_fails = 0;
    if (!dry_run && !cancelled && !g_stop && req->user[0] != '\0') {
        consec_fails = record_verify_result(d, req->user, (enum ff_resp_status)resp->status, ff_now_ms());
    }
    if (!dry_run && !cancelled && !g_stop && !matched) {
        if ((d->config_flags & FF_FLAG_LOCK_ON_SPOOF) &&
            resp->status == FF_RESP_SPOOF &&
            consec_hi_spoof >= FF_LOCK_SPOOF_FRAMES) {
            resp->flags |= FF_RESP_FLAG_LOCK_SESSION;
            log_msg("lock_on_spoof triggered for user=%s (hi_spoof_frames=%u reason=%s)",
                    req->user[0] ? req->user : "-", consec_hi_spoof, resp->message);
        } else if ((d->config_flags & FF_FLAG_LOCK_ON_IMPOSTOR) &&
                   resp->status == FF_RESP_NO_MATCH &&
                   consec_impostor >= FF_LOCK_IMPOSTOR_FRAMES &&
                   consec_fails >= FF_LOCK_IMPOSTOR_FAILS) {
            resp->flags |= FF_RESP_FLAG_LOCK_SESSION;
            log_msg("lock_on_impostor triggered for user=%s (frames=%u fails=%u sim=%.3f)",
                    req->user[0] ? req->user : "-", consec_impostor, consec_fails, resp->identity_score);
        }
    }
    log_msg("verify user=%s status=%u (%s) latency=%ums frames=%u sim=%.3f live=%.3f blink=%u ir_only=%u",
            req->user[0] ? req->user : "-", resp->status, resp->message,
            resp->latency_ms, resp->frames_used, resp->identity_score,
            resp->live_score, resp->blink_seen, resp->used_ir_only);
    if (saw_face && !dry_run) {
        log_msg("verify timing user=%s cameras=%.0fms first_ir=%+.0fms first_pair=%+.0fms last_frame=%+.0fms "
                "answer=%ums late_pairs=%u warm=%d flash=%d early=%d",
                req->user, t_cams - t_start, first_ir_ms, first_pair_ms, last_frame_ms, resp->latency_ms, late_pairs, warm, flash_on, early_ok);
    }
    if (started[0]) log_msg("verify start user=%s ir_on=+%.0f rgb_on=+%.0f:%s", req->user, ir_on, rgb_on, started);
    if (!saw_face && !dry_run) {
        /* Nobody there, or nothing usable from the cameras? */
        log_msg("verify noface user=%s ir_frames=%u rgb_frames=%u room_ir=%.0f room_rgb=%.0f first_ir=%+.0fms "
                "last_frame=%+.0fms warm=%d",
                req->user, ir_seen, rgb_seen, ir_seen ? ir_light / ir_seen : -1.0,
                rgb_seen ? rgb_light / rgb_seen : -1.0, first_ir_ms, last_frame_ms, warm);
    }
    if (enhanced) {
        log_msg("verify enhanced user=%s turned=%d (best %.2f) wiped=%d face_ok=%d",
                req->user, enh.turned, enh.best_turn, enh.wiped, basic_ok);
    }
    if (lower_pics > 0) {
        log_msg("verify lower user=%s lowered=%+.0fms pictures=%u hand_up=%u",
                req->user[0] ? req->user : "-", lower_done_ms, lower_pics, lower_up);
    }
    if (want_gesture) {
        log_msg("verify gesture user=%s face_ok=%+.0fms first_hand=%+.0fms hold_start=%+.0fms done=%ums "
                "restarts=%u | frames=%u raised=%u no_face=%u sim_low=%u no_palm=%u rule_no=%u src_rgb=%u src_ir=%u "
                "ir_fallback=%u/%u | unsure=%u size=%u side=%u height=%u tilt=%u "
                "last_off: score=%.2f size=%.2f side=%.2f height=%.2f tilt=%.2f "
                "last_on: score=%.2f size=%.2f side=%.2f height=%.2f tilt=%.2f",
                req->user[0] ? req->user : "-", gd.face_ok_ms, gd.first_raised_ms, gd.last_hold_start_ms,
                resp->latency_ms, gd.restarts, gd.frames, gd.raised, gd.no_face, gd.sim_low, gd.no_palm,
                gd.rule_no, gd.src_rgb, gd.src_ir, gd.ir_fallback_hit, gd.ir_fallback,
                gd.why[FF_HAND_UNSURE], gd.why[FF_HAND_SIZE], gd.why[FF_HAND_SIDE], gd.why[FF_HAND_HEIGHT],
                gd.why[FF_HAND_TILT], gd.off.score, gd.off.size, gd.off.side, gd.off.height, gd.off.tilt,
                gd.on.score, gd.on.size, gd.on.side, gd.on.height, gd.on.tilt);
    }
    if (live.n > 0 && !dry_run) {
        double n = live.n, lit = live.lit ? live.lit : 1;
        log_msg("verify live user=%s status=%u face=%.0fpx side=%+.2f face_ir=%.0f room_ir=%.0f room_rgb=%.0f "
                "contrast=%.2f texture=%.2f cross=%.2f motion=%.2f best=%.3f last=%.3f blink=%d n=%u lit=%u",
                req->user, resp->status, live.px / n, live.side / n, live.ir / n, live.room_ir / n,
                live.room_rgb / lit, live.contrast / n, live.texture / n, live.cross / lit, live.motion / n,
                best_live, last_lr.live_score, blink_seen, live.n, live.lit);
    }
    if (saw_face && (resp->status != FF_RESP_OK || resp->frames_used > 10u || resp->latency_ms > 1500u)) {
        log_msg("verify diag user=%s last_reason=%s ir_mean=%.1f ir_std=%.1f ir_lap=%.2f glare=%.2f spec=%.2f xspec=%.2f "
                "counts[none=%u low_ctr=%u scr=%u flat=%u frz=%u xmis=%u norgb=%u]",
                req->user[0] ? req->user : "-", ff_spoof_reason_str(last_reason),
                last_lr.ir_mean, last_lr.ir_contrast, last_lr.ir_texture,
                last_lr.ir_glare, last_lr.ir_spec_peak, last_lr.cross_spec,
                reason_counts[FF_SPOOF_NONE], reason_counts[FF_SPOOF_LOW_IR_CONTRAST],
                reason_counts[FF_SPOOF_SCREEN_ABSORB_IR], reason_counts[FF_SPOOF_FLAT_TEXTURE],
                reason_counts[FF_SPOOF_STATIC_FROZEN], reason_counts[FF_SPOOF_CROSS_SPEC_MISMATCH],
                reason_counts[FF_SPOOF_NO_RGB_FACE]);
    }

    free(lk);
    free(fp);
    free(ring);
    free(tpl);
}

/* Somebody else is waiting for the daemon, which serves one client at a time. */
static int client_waiting(const struct ff_daemon *d) {
    struct pollfd pfd = { .fd = d->listen_fd, .events = POLLIN };
    return poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN) != 0;
}

/*
 * Is the owner still in front of the screen? Uses the IR camera alone, so it works while
 * another program has the colour camera. Seeing the owner anywhere in view is enough, even
 * small and behind somebody else: they are still watching. There is no check for a photo of
 * the owner; whoever could hold one up could as well switch this off. So the answer may only
 * keep a session open. It gives no token, and neither counts towards the lockout
 * nor clears it. Gives way at once to a client that is waiting.
 */
static void handle_presence(struct ff_daemon *d, int client_fd, const struct ff_request *req,
                            struct ff_response *resp) {
    double t_start = ff_now_ms();
    struct ff_template_store *tpl = calloc(1, sizeof(*tpl));
    struct ff_cam_ring *ring = calloc(1, sizeof(*ring));
    struct ff_frame_pair *fp = calloc(1, sizeof(*fp));
    uint8_t *crop_bgr = malloc(112 * 112 * 3);
    if (!tpl || !ring || !fp || !crop_bgr) {
        copy_str(resp->message, sizeof(resp->message), "out of memory");
        goto out;
    }
    if (ff_templates_load_any(d->cfg.store_dir, req->user, tpl) != 0 || tpl->n_ir == 0) {
        resp->status = FF_RESP_NOT_ENROLLED;
        copy_str(resp->message, sizeof(resp->message), "no enrolled templates");
        goto out;
    }

    struct ff_user_devices dev;
    load_user_devices(d, req->user, &dev);
    if (dev.pin == FF_CAMPIN_NONE) {
        refresh_cameras(d, 0);
        copy_str(dev.ir, sizeof(dev.ir), d->ir_path);
    }
    if (dev.pin == FF_CAMPIN_BAD || !dev.ir[0] ||
        ff_cam_ring_start(ring, NULL, dev.ir, d->cfg.dark_thresh) != 0) {
        copy_str(resp->message, sizeof(resp->message),
                 dev.pin == FF_CAMPIN_BAD ? FF_MSG_SETUP_AGAIN : FF_MSG_NO_IR);
        goto out;
    }

    struct ff_face_det dets[FF_MAX_DETS];
    float emb[FF_EMB_DIM];
    double first_frame = 0.0;
    float best_sim = -1.0f, best_w = 0.0f;
    int seen = 0, others = 0;      /* frames with the owner; with only other people */

    resp->status = FF_RESP_ERROR;
    copy_str(resp->message, sizeof(resp->message), "no picture from the infrared camera");
    while (ff_now_ms() - t_start < FF_PRES_TIMEOUT_MS) {
        if (g_stop || client_cancelled(client_fd)) {
            resp->status = FF_RESP_CANCELLED;
            copy_str(resp->message, sizeof(resp->message), "cancelled");
            break;
        }
        if (client_waiting(d)) {
            resp->status = FF_RESP_BUSY;
            copy_str(resp->message, sizeof(resp->message), "gave way to another request");
            break;
        }
        int pr = ff_cam_ring_pop(ring, fp, 100);
        if (pr < 0) break;
        if (pr == 0 || !fp->has_ir) continue;
        if (first_frame <= 0.0) first_frame = fp->ir_ktime_ms;

        int n = ff_detect_grey(d->pipe, fp->ir, fp->ir_w, fp->ir_h, fp->ir_bytesperline,
                               FF_DET_SCORE_VERIFY, dets, FF_MAX_DETS);
        if (n < 0) continue;
        if (n == 0) {
            if (resp->frames_used > 0) continue;
            if (fp->ir_ktime_ms - first_frame < FF_PRES_NO_FACE_MS) continue;
            resp->status = FF_RESP_NO_FACE;
            copy_str(resp->message, sizeof(resp->message), "nobody in view");
            break;
        }
        float sim = -1.0f, sim_w = 0.0f;
        int facing = 0;
        for (int i = 0; i < n; i++) {
            ff_align_grey_112(fp->ir, fp->ir_w, fp->ir_h, fp->ir_bytesperline, dets[i].kps, crop_bgr);
            int dim = ff_rec_embed_112(d->pipe, crop_bgr, emb);
            if (dim <= 0) continue;
            float s = ff_templates_best_sim(tpl, 1, emb, dim);
            if (s > sim) { sim = s; sim_w = dets[i].w; }
            facing = facing || face_straight_on(&dets[i]);
        }
        if (sim_w <= 0.0f) continue;
        resp->frames_used++;
        if (sim > best_sim) { best_sim = sim; best_w = sim_w; }

        if (sim >= d->cfg.sim_thresh && ++seen >= FF_PRES_OWNER_FRAMES) {
            resp->status = FF_RESP_OK;
            copy_str(resp->message, sizeof(resp->message), "present");
            break;
        }
        if (facing && sim < FF_VP_STRANGER_SIM) others++;
        if (best_sim < FF_VP_STRANGER_SIM && others >= FF_PRES_STRANGER_FRAMES &&
            3u * (uint32_t)others >= 2u * resp->frames_used) {
            resp->status = FF_RESP_NO_MATCH;
            copy_str(resp->message, sizeof(resp->message), "only someone else");
        } else {
            resp->status = FF_RESP_TIMEOUT;
            copy_str(resp->message, sizeof(resp->message), "a face, but not clear whose");
        }
    }
    if (resp->status == FF_RESP_TIMEOUT && resp->frames_used < 3) {
        /* The detector sees a face in an empty room now and then. */
        resp->status = FF_RESP_NO_FACE;
        copy_str(resp->message, sizeof(resp->message), "nobody in view");
    }
    ff_cam_ring_stop(ring);
    log_msg("presence user=%s status=%u (%s) latency=%.0fms frames=%u best_sim=%.3f (%.0f px) seen=%d others=%d",
            req->user, resp->status, resp->message, ff_now_ms() - t_start, resp->frames_used,
            best_sim, best_w, seen, others);

out:
    resp->latency_ms = (uint32_t)(ff_now_ms() - t_start);
    if (tpl) explicit_bzero(tpl, sizeof(*tpl));
    free(crop_bgr);
    free(fp);
    free(ring);
    free(tpl);
}

/*
 * Install a template set captured by `fastface setup` (run unprivileged, with live
 * preview). Only root may send this, i.e. fastface-enroll-helper after polkit has
 * re-authenticated the user. This is the only way to enroll. Also clears any lockout.
 */
static void handle_install(struct ff_daemon *d, int client_fd, const struct ff_request *req,
                           struct ff_response *resp) {
    struct ff_template_store *st = calloc(1, sizeof(*st));
    if (!st) {
        copy_str(resp->message, sizeof(resp->message), "out of memory");
        return;
    }
    char tpl_path[FF_PATH_MAX];
    int bad = build_tpl_path(d, req->user, tpl_path, sizeof(tpl_path)) != 0 ||
              read_full(client_fd, st, sizeof(*st)) != 0;
    if (!bad) {
        bad = st->magic != 0x4654504Cu || st->version != 1u ||
              st->emb_dim != (uint32_t)ff_face_pipe_emb_dim(d->pipe) ||
              st->n_ir < 2 || st->n_ir > FF_MAX_TEMPLATES || st->n_rgb > FF_MAX_TEMPLATES;
        bad = bad || !ff_templates_valid(st) || !ff_templates_one_person(st);
    }
    if (bad) {
        resp->status = FF_RESP_DENIED;
        copy_str(resp->message, sizeof(resp->message), "invalid template data");
        explicit_bzero(st, sizeof(*st));
        free(st);
        return;
    }

    /* Keep TPM sealing if the user's templates were already sealed. */
    char cred_path[FF_PATH_MAX];
    int cn = snprintf(cred_path, sizeof(cred_path), "%s.cred", tpl_path);
    struct stat sb;
    int had_cred = (cn > 0 && (size_t)cn < sizeof(cred_path) && lstat(cred_path, &sb) == 0);
    int use_tpm = d->cfg.tpm_seal || had_cred;
    if (mkdir_p(d->cfg.store_dir, 0700) != 0 ||
        ff_templates_save_sealed(d->cfg.store_dir, req->user, st, use_tpm) != 0) {
        resp->status = FF_RESP_ERROR;
        copy_str(resp->message, sizeof(resp->message), "failed to save templates");
    } else {
        int sealed = use_tpm && ff_tpm_available();
        if (!sealed && had_cred) (void)unlink(cred_path); /* never leave stale sealed templates winning */
        resp->status = FF_RESP_OK;
        resp->enrolled_ir = st->n_ir;
        resp->enrolled_rgb = st->n_rgb;
        clear_lockout(d, req->user);
        copy_str(resp->message, sizeof(resp->message), sealed ? "face set up (tpm2)" : "face set up");
    }
    log_msg("install user=%s status=%u ir=%u rgb=%u", req->user, resp->status, st->n_ir, st->n_rgb);
    explicit_bzero(st, sizeof(*st));
    free(st);
}

static void handle_client(struct ff_daemon *d, int client_fd) {
    struct timeval tv;
    tv.tv_sec = 0;
    tv.tv_usec = 500000;
    (void)setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct ucred cred;
    socklen_t cred_len = sizeof(cred);
    if (getsockopt(client_fd, SOL_SOCKET, SO_PEERCRED, &cred, &cred_len) != 0) {
        log_msg("SO_PEERCRED failed: %s", strerror(errno));
        return;
    }

    struct ff_request req;
    if (read_full(client_fd, &req, sizeof(req)) != 0) {
        return;
    }
    req.user[FF_USER_MAX - 1] = '\0';

    load_options(d);
    struct ff_response resp;
    init_response(d, &resp);

    if (req.magic != FF_PROTO_MAGIC || req.version != FF_PROTO_VERSION) {
        resp.status = FF_RESP_ERROR;
        copy_str(resp.message, sizeof(resp.message), "invalid protocol header");
        (void)write_full(client_fd, &resp, sizeof(resp));
        return;
    }

    uid_t self_uid = geteuid();
    int allowed = 0;
    switch ((enum ff_req_type)req.type) {
    case FF_REQ_CONFIG:
        allowed = (cred.uid == 0 || cred.uid == self_uid);
        break;
    case FF_REQ_STATUS:
        if (cred.uid == 0 || cred.uid == self_uid) {
            allowed = 1;
        } else if (req.user[0] != '\0' && sanitize_user(req.user)) {
            uid_t target_uid = (uid_t)-1;
            if (lookup_user_uid(req.user, &target_uid) == 0 && target_uid == cred.uid) {
                allowed = 1;
            }
        }
        break;
    case FF_REQ_WARM:
    case FF_REQ_VERIFY:
    case FF_REQ_PRESENCE:
        if (sanitize_user(req.user)) {
            uid_t target_uid = (uid_t)-1;
            if (lookup_user_uid(req.user, &target_uid) == 0) {
                allowed = (cred.uid == 0 || cred.uid == target_uid);
            }
        }
        break;
    case FF_REQ_DELETE:
    case FF_REQ_RESET:
    case FF_REQ_INSTALL:
        /*
         * Changing who can log in as a user, or clearing a lockout, must be backed by a
         * fresh authentication. Only root may ask; unprivileged clients go through
         * fastface-enroll-helper under pkexec (polkit auth_self), which re-verifies the
         * user before acting on their behalf.
         */
        if (cred.uid == 0 && sanitize_user(req.user)) {
            uid_t target_uid = (uid_t)-1;
            allowed = (lookup_user_uid(req.user, &target_uid) == 0);
        }
        break;
    case FF_REQ_CANCEL:
        allowed = 1;
        break;
    default:
        resp.status = FF_RESP_ERROR;
        copy_str(resp.message, sizeof(resp.message), "unknown request type");
        (void)write_full(client_fd, &resp, sizeof(resp));
        return;
    }

    if (!allowed) {
        resp.status = FF_RESP_DENIED;
        copy_str(resp.message, sizeof(resp.message), "permission denied");
        (void)write_full(client_fd, &resp, sizeof(resp));
        return;
    }

    switch ((enum ff_req_type)req.type) {
    case FF_REQ_WARM:
    case FF_REQ_VERIFY: /* takes the running cameras over */
    case FF_REQ_STATUS:
    case FF_REQ_CONFIG:
    case FF_REQ_CANCEL:
        break;
    default:            /* may need the cameras, or change what they were started for */
        (void)warm_end(d, 0);
        break;
    }

    switch ((enum ff_req_type)req.type) {
    case FF_REQ_WARM:
        handle_warm(d, client_fd, &req, &resp);
        break;
    case FF_REQ_STATUS:
        handle_status(d, &req, &resp);
        break;
    case FF_REQ_CONFIG:
        handle_config(d, &req, &resp);
        break;
    case FF_REQ_VERIFY:
        handle_verify(d, client_fd, &req, &resp);
        d->verify_end_ms = ff_now_ms();
        /* Only root PAM callers requesting FF_FLAG_REQUEST_TOKEN may receive unsealed KWallet token. */
        if (resp.status == FF_RESP_OK && (req.flags & FF_FLAG_REQUEST_TOKEN) &&
            cred.uid == 0 && sanitize_user(req.user) && d->cfg.secrets_dir) {
            char secret_path[FF_PATH_MAX];
            int sn = snprintf(secret_path, sizeof(secret_path), "%s/%s.kwallet.cred",
                              d->cfg.secrets_dir, req.user);
            if (sn > 0 && (size_t)sn < sizeof(secret_path) && access(secret_path, R_OK) == 0) {
                size_t tok_len = 0;
                if (ff_tpm_unseal_buf(secret_path, "fastface-kwallet",
                                      resp.auth_token, FF_AUTHTOK_MAX - 1, &tok_len) == 0) {
                    resp.auth_token[tok_len] = '\0';
                }
            }
        }
        break;
    case FF_REQ_PRESENCE:
        handle_presence(d, client_fd, &req, &resp);
        break;
    case FF_REQ_DELETE:
        handle_delete(d, &req, &resp);
        if (resp.status == FF_RESP_OK) clear_lockout(d, req.user);
        break;
    case FF_REQ_RESET:
        clear_lockout(d, req.user);
        resp.status = FF_RESP_OK;
        copy_str(resp.message, sizeof(resp.message), "lockout cleared");
        log_msg("lockout cleared for user=%s", req.user);
        break;
    case FF_REQ_INSTALL:
        handle_install(d, client_fd, &req, &resp);
        break;
    case FF_REQ_CANCEL:
        resp.status = FF_RESP_CANCELLED;
        copy_str(resp.message, sizeof(resp.message), "cancelled");
        break;
    }

    (void)write_full(client_fd, &resp, sizeof(resp));
    explicit_bzero(resp.auth_token, sizeof(resp.auth_token));
    cameras_off_wait(d);
}

static int open_listen_socket(const char *path) {
    if (ensure_parent_dir(path, 0755) != 0) {
        log_msg("warning: failed to create parent dir for %s: %s", path, strerror(errno));
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    if (strlen(path) >= sizeof(addr.sun_path)) {
        log_msg("socket path too long: %s", path);
        return -1;
    }
    addr.sun_family = AF_UNIX;
    copy_str(addr.sun_path, sizeof(addr.sun_path), path);

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        log_msg("socket() failed: %s", strerror(errno));
        return -1;
    }

    (void)unlink(path);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        log_msg("bind(%s) failed: %s", path, strerror(errno));
        close(fd);
        return -1;
    }

    /* Peer authorization is strictly enforced via SO_PEERCRED. */
    if (chmod(path, 0666) != 0) {
        log_msg("warning: chmod(%s, 0666) failed: %s", path, strerror(errno));
    }

    if (listen(fd, 16) != 0) {
        log_msg("listen(%s) failed: %s", path, strerror(errno));
        close(fd);
        (void)unlink(path);
        return -1;
    }

    return fd;
}

static void print_usage(const char *prog) {
    fprintf(stderr,
            "Usage: %s [options]\n"
            "  --socket <path>        Unix socket path (default: %s)\n"
            "  --store-dir <dir>      Template directory (default: %s)\n"
            "  --det-model <path>     Detector ONNX model path\n"
            "  --rec-model <path>     Recognizer ONNX model path\n"
            "  --palm-model <path>    Palm detector ONNX model (raised-hand confirmation)\n"
            "  --threads <n>          ONNX intra-op threads (default: %d)\n"
            "  --rgb <path>           Override RGB V4L2 device path\n"
            "  --ir <path>            Override IR V4L2 device path\n"
            "  --dark-thresh <val>    RGB dark-scene luma threshold (default: 20.0)\n"
            "  --sim-thresh <val>     Lit cosine similarity threshold (default: 0.42)\n"
            "  --sim-thresh-ir <val>  Dark IR-only cosine threshold; never below\n"
            "                         --sim-thresh (default: 0.42)\n"
            "  --rec-swap-rb          Swap R/B channels for recognizer (default: off)\n"
            "  --no-flash             Do not flash the infrared light, even if the camera can\n"
            "  -h, --help             Show this help message\n",
            prog, FF_DEFAULT_SOCKET, FF_DEFAULT_STORE_DIR, FF_DEFAULT_THREADS);
}

static int parse_args(int argc, char **argv, struct ff_daemon_cfg *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->socket_path = FF_DEFAULT_SOCKET;
    cfg->store_dir = FF_DEFAULT_STORE_DIR;
    cfg->secrets_dir = FF_DEFAULT_SECRETS_DIR;
    cfg->threads = FF_DEFAULT_THREADS;
    cfg->dark_thresh = 20.0;
    cfg->sim_thresh = 0.42f;
    cfg->sim_thresh_ir = 0.42f;
    cfg->rec_swap_rb = 0;
    cfg->tpm_seal = 0;
    cfg->flash = 1;
    cfg->cal_path = FF_DEFAULT_CAL_PATH;
    cfg->devices_dir = FF_DEFAULT_DEVICES_DIR;
    cfg->cameras_conf = FF_CAMERAS_CONF;
    cfg->options_file = "/var/lib/fastface/options";
    cfg->power_dir = "/sys/class/power_supply";
    cfg->warm_no_face_ms = FF_WARM_NO_FACE_MS;
    cfg->warm_cap_ms = FF_WARM_CAP_MS;
    cfg->warm_every_ms = FF_WARM_EVERY_MS;

    static const struct option opts[] = {
        { "socket",        required_argument, NULL, 's' },
        { "store-dir",     required_argument, NULL, 'd' },
        { "secrets-dir",   required_argument, NULL, 'S' },
        { "cal-file",      required_argument, NULL, 'C' },
        { "devices-dir",   required_argument, NULL, 'V' },
        { "det-model",     required_argument, NULL, 'D' },
        { "rec-model",     required_argument, NULL, 'R' },
        { "palm-model",    required_argument, NULL, 'P' },
        { "threads",       required_argument, NULL, 't' },
        { "rgb",           required_argument, NULL, 'c' },
        { "ir",            required_argument, NULL, 'i' },
        { "dark-thresh",   required_argument, NULL, 'k' },
        { "sim-thresh",    required_argument, NULL, 'm' },
        { "sim-thresh-ir", required_argument, NULL, 'I' },
        { "rec-swap-rb",   no_argument,       NULL, 'b' },
        { "tpm-seal",      no_argument,       NULL, 'T' },
        { "no-flash",      no_argument,       NULL, 'F' },
        { "help",          no_argument,       NULL, 'h' },
        { NULL,            0,                 NULL,  0  },
    };

    int opt;
    while ((opt = getopt_long(argc, argv, "h", opts, NULL)) != -1) {
        switch (opt) {
        case 's': cfg->socket_path = optarg; break;
        case 'd': cfg->store_dir = optarg; break;
        case 'S': cfg->secrets_dir = optarg; break;
        case 'C': cfg->cal_path = optarg; break;
        case 'V': cfg->devices_dir = optarg; break;
        case 'T': cfg->tpm_seal = 1; break;
        case 'D': cfg->det_model = optarg; break;
        case 'R': cfg->rec_model = optarg; break;
        case 'P': cfg->palm_model = optarg; break;
        case 't':
            cfg->threads = atoi(optarg);
            if (cfg->threads < 1) cfg->threads = 1;
            break;
        case 'c': cfg->rgb_override = optarg; break;
        case 'i': cfg->ir_override = optarg; break;
        case 'k': cfg->dark_thresh = strtod(optarg, NULL); break;
        case 'm': cfg->sim_thresh = strtof(optarg, NULL); break;
        case 'I': cfg->sim_thresh_ir = strtof(optarg, NULL); break;
        case 'b': cfg->rec_swap_rb = 1; break;
        case 'F': cfg->flash = 0; break;
        case 'h':
            print_usage(argv[0]);
            return 1;
        default:
            print_usage(argv[0]);
            return -1;
        }
    }
    return 0;
}

int main(int argc, char **argv) {
    struct ff_daemon daemon;
    memset(&daemon, 0, sizeof(daemon));

    int par = parse_args(argc, argv, &daemon.cfg);
    if (par > 0) return 0;
    if (par < 0) return 2;

    daemon.config_flags = FF_DEFAULT_FLAGS;
    load_options(&daemon);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    if (mkdir_p(daemon.cfg.store_dir, 0700) != 0) {
        log_msg("warning: mkdir_p(%s) failed: %s", daemon.cfg.store_dir, strerror(errno));
    }

    refresh_cameras(&daemon, 1);

    if (daemon.cfg.cal_path && ff_parallax_load(daemon.cfg.cal_path, &daemon.cal) == 0) {
        daemon.has_cal = 1;
        log_msg("loaded parallax calibration: %s (samples=%u ax=%.3f bx=%.3f ay=%.3f by=%.3f sr=%.3f)",
                daemon.cfg.cal_path, daemon.cal.samples,
                daemon.cal.ax, daemon.cal.bx, daemon.cal.ay, daemon.cal.by, daemon.cal.scale_ratio);
    } else {
        log_msg("no parallax calibration loaded (%s); using generous defaults",
                daemon.cfg.cal_path ? daemon.cfg.cal_path : "none");
    }

    daemon.pipe = ff_face_pipe_open(daemon.cfg.det_model, daemon.cfg.rec_model,
                                    daemon.cfg.threads, daemon.cfg.rec_swap_rb);
    if (!daemon.pipe) {
        log_msg("failed to initialize ONNX face pipeline");
        return 1;
    }
    if (ff_face_pipe_load_palm(daemon.pipe, daemon.cfg.palm_model, daemon.cfg.threads) == 0) {
        log_msg("loaded palm detector (raised-hand confirmation available)");
    } else {
        log_msg("no palm detector; requests needing a raised hand will be refused");
    }
    log_msg("loaded model=%s emb_dim=%d threads=%d",
            ff_face_pipe_rec_name(daemon.pipe),
            ff_face_pipe_emb_dim(daemon.pipe),
            daemon.cfg.threads);

    int listen_fd = open_listen_socket(daemon.cfg.socket_path);
    if (listen_fd < 0) {
        ff_face_pipe_close(daemon.pipe);
        return 1;
    }
    daemon.listen_fd = listen_fd;
    log_msg("listening on %s (cameras off)", daemon.cfg.socket_path);

    while (!g_stop) {
        struct pollfd pfd = { .fd = listen_fd, .events = POLLIN };
        if (poll(&pfd, 1, keep_awake(&daemon)) <= 0) continue;
        int client_fd = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC);
        if (client_fd < 0) {
            if (errno == EINTR) continue;
            log_msg("accept4() failed: %s", strerror(errno));
            break;
        }
        handle_client(&daemon, client_fd);
        close(client_fd);
    }

    (void)warm_end(&daemon, 0);
    close(listen_fd);
    (void)unlink(daemon.cfg.socket_path);
    ff_face_pipe_close(daemon.pipe);
    log_msg("shutdown complete");
    return 0;
}
