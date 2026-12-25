#define _GNU_SOURCE
#include "doctor.h"

#include "cam_ring.h"
#include "device_store.h"
#include "proto.h"
#include "v4l2_discover.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <pwd.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

enum verdict { OK, WARN, FAIL, UNKNOWN };
static int g_worst_fail;

/* One line of the report, and what to do about it (NULL: nothing). */
__attribute__((format(printf, 4, 5)))
static void say(enum verdict v, const char *what, const char *next, const char *fmt, ...) {
    static const char *const word[] = { "OK", "WARN", "FAIL", "not checked" };
    va_list ap;
    if (v == FAIL) g_worst_fail = 1;
    printf("%-11s  %s: ", word[v], what);
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
    if (next) printf("%-11s  -> %s\n", "", next);
}

static void format_names(unsigned f, char *out, size_t sz) {
    static const struct { unsigned bit; const char *name; } t[] = {
        { FF_FMT_GREY, "GREY" }, { FF_FMT_YUYV, "YUYV" }, { FF_FMT_Y16, "Y16" },
        { FF_FMT_NV12, "NV12" }, { FF_FMT_MJPG, "MJPG" }, { FF_FMT_OTHER, "other" },
    };
    size_t used = 0;
    snprintf(out, sz, "none");
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        if (!(f & t[i].bit) || used >= sz) continue;
        int n = snprintf(out + used, sz - used, "%s%s", used ? "+" : "", t[i].name);
        if (n > 0) used += (size_t)n;
    }
}

/* Of the sizes a camera lists, the one the driver picks when asked for w x h: the one with
 * the least area that is not shared. Asks for the list only. Returns -1 if there is none. */
static int nearest_size(int fd, uint32_t fourcc, uint32_t w, uint32_t h, uint32_t *bw, uint32_t *bh) {
    uint64_t best = UINT64_MAX;
    struct v4l2_frmsizeenum s;
    memset(&s, 0, sizeof(s));
    s.pixel_format = fourcc;
    for (s.index = 0; s.index < 256 && ioctl(fd, VIDIOC_ENUM_FRAMESIZES, &s) == 0; s.index++) {
        if (s.type != V4L2_FRMSIZE_TYPE_DISCRETE) return -1;
        uint64_t a = s.discrete.width, b = s.discrete.height;
        uint64_t both = (a < w ? a : w) * (b < h ? b : h);
        uint64_t d = a * b + (uint64_t)w * h - 2 * both;
        if (d < best) { best = d; *bw = s.discrete.width; *bh = s.discrete.height; }
    }
    return best == UINT64_MAX ? -1 : 0;
}

static const struct ff_v4l2_node *node_at(const struct ff_v4l2_node *nodes, size_t n, const char *path) {
    struct stat st;
    if (!path[0] || stat(path, &st) != 0) return NULL;
    for (size_t i = 0; i < n; i++) if (nodes[i].rdev == st.st_rdev) return &nodes[i];
    return NULL;
}

static void check_camera(const char *what, const char *path, const struct ff_v4l2_node *node, int is_ir) {
    static const struct { unsigned bit; uint32_t fourcc; const char *name; } ir[] = {
        { FF_FMT_GREY, V4L2_PIX_FMT_GREY, "GREY" }, { FF_FMT_Y16, V4L2_PIX_FMT_Y16, "Y16" },
        { FF_FMT_NV12, V4L2_PIX_FMT_NV12, "NV12" } }, rgb[] = {
        { FF_FMT_YUYV, V4L2_PIX_FMT_YUYV, "YUYV" }, { FF_FMT_MJPG, V4L2_PIX_FMT_MJPEG, "MJPG" },
        { 0, 0, "" } };
    const char *fmt = "unknown format";
    uint32_t fourcc = 0, w = 0, h = 0;
    for (size_t i = 0; node && !fourcc && i < 3; i++) {
        unsigned bit = is_ir ? ir[i].bit : rgb[i].bit;
        if (!(node->formats & bit)) continue;
        fourcc = is_ir ? ir[i].fourcc : rgb[i].fourcc;
        fmt = is_ir ? ir[i].name : rgb[i].name;
    }
    int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    int sized = fd >= 0 && fourcc && nearest_size(fd, fourcc, is_ir ? FF_IR_WIDTH : FF_RGB_WIDTH,
                                                  is_ir ? FF_IR_HEIGHT : FF_RGB_HEIGHT, &w, &h) == 0;
    if (fd >= 0) close(fd);
    size_t need = (size_t)w * h * (is_ir ? 1 : 2), cap = is_ir ? FF_IR_BYTES : FF_RGB_BYTES;
    const char *name = strrchr(path, '/') ? strrchr(path, '/') + 1 : path;

    if (sized && need > cap) {
        say(FAIL, what, "fastface cannot use this camera yet; please report the line above",
            "%s %ux%u is larger than the %zu bytes fastface can hold (%s)", fmt, w, h, cap, name);
    } else if (fourcc == V4L2_PIX_FMT_MJPEG && !ff_conv_jpeg_available()) {
        say(FAIL, what, "install the turbojpeg library (Fedora: turbojpeg)",
            "MJPG needs libturbojpeg, which is not installed (%s)", name);
    } else if (sized) {
        say(OK, what, NULL, "%s %ux%u%s (%s)", fmt, w, h, node->is_external ? ", plugged in" : ", built in", name);
    } else {
        say(OK, what, NULL, "%s, size not listed (%s)", fmt, name);
    }
    if (node && node->is_external) {
        say(WARN, what, "prefer the built-in cameras if this laptop has them", "not known to be built in");
    }
    if (fourcc == V4L2_PIX_FMT_Y16 || fourcc == V4L2_PIX_FMT_NV12 || fourcc == V4L2_PIX_FMT_MJPEG) {
        say(WARN, what, NULL, "support for %s has only been tested with synthetic frames", fmt);
    }
}

static void check_cameras(const char *user, char *ir, size_t ir_sz) {
    struct ff_v4l2_node *nodes = calloc(FF_V4L2_MAX_NODES, sizeof(*nodes));
    char rgb[FF_PATH_MAX] = {0};
    ir[0] = '\0';
    if (!nodes) return;
    int denied = 0;
    size_t n = ff_v4l2_list(nodes, FF_V4L2_MAX_NODES, &denied);
    for (size_t i = 0; i < n; i++) {
        char f[64];
        format_names(nodes[i].formats, f, sizeof(f));
        printf("             camera device %s: %s\n", strrchr(nodes[i].path, '/') + 1, f);
    }

    struct ff_camhint hint;
    enum ff_campin conf = ff_camhint_load(FF_CAMERAS_CONF, 0, &hint);
    int any = 0;
    if (conf == FF_CAMPIN_BAD) {
        say(FAIL, "Camera choice", "correct the file, or remove it; it must belong to root and be writable by nobody else",
            "%s is not usable, so no camera is used", FF_CAMERAS_CONF);
    } else {
        any = ff_v4l2_discover_with(&hint, rgb, sizeof(rgb), ir, ir_sz) == 0;
        if (conf == FF_CAMPIN_OK && (hint.ir.set || hint.rgb.set)) {
            if (any) say(OK, "Camera choice", NULL, "the cameras in %s are there", FF_CAMERAS_CONF);
            else if (denied) say(UNKNOWN, "Camera choice", NULL, "no permission to open %d video device(s)", denied);
            else say(FAIL, "Camera choice", "correct the file, or connect the camera",
                     "a camera named in %s is not there, so none is used", FF_CAMERAS_CONF);
        }
        if (any) {
            check_camera("Infrared camera", ir, node_at(nodes, n, ir), 1);
            if (rgb[0]) check_camera("Colour camera", rgb, node_at(nodes, n, rgb), 0);
            else if (denied) say(UNKNOWN, "Colour camera", NULL, "no permission to open %d video device(s)", denied);
            else say(FAIL, "Colour camera", "fastface needs a colour camera next to the infrared one", "none found");
        } else if (denied) {
            say(UNKNOWN, "Cameras", "run this from the desktop session, or with sudo",
                "no permission to open %d video device(s)", denied);
        } else if (!hint.ir.set && !hint.rgb.set) {
            say(FAIL, "Infrared camera", "fastface needs an infrared camera (sold for Windows Hello); check that it is "
                "switched on in the firmware settings", "none found among %zu camera device(s)", n);
        }
    }
    free(nodes);

    char file[512], pr[FF_PATH_MAX], pi[FF_PATH_MAX];
    if (!user[0] || ff_device_file(FF_DEFAULT_DEVICES_DIR, user, ".cam", file, sizeof(file)) != 0) {
        say(UNKNOWN, "Cameras of your face setup", NULL, "cannot tell which user this is for");
        return;
    }
    enum ff_campin pin = ff_campin_load(file, 0, pr, sizeof(pr), pi, sizeof(pi));
    if (pin == FF_CAMPIN_BAD && access(file, R_OK) != 0 && errno == EACCES) {
        say(UNKNOWN, "Cameras of your face setup", NULL, "no permission to read the record");
    } else if (pin == FF_CAMPIN_BAD) {
        say(FAIL, "Cameras of your face setup", "set up your face again in System Settings", "the record is damaged");
    } else if (pin == FF_CAMPIN_NONE) {
        say(WARN, "Cameras of your face setup", "set up your face in System Settings", "none remembered yet");
    } else if (access(pi, F_OK) != 0 || access(pr, F_OK) != 0) {
        say(FAIL, "Cameras of your face setup", "reconnect them, or set up your face again in System Settings",
            "not connected now");
    } else if (conf == FF_CAMPIN_OK && (!ff_camera_is(pi, &hint.ir) || !ff_camera_is(pr, &hint.rgb))) {
        say(FAIL, "Cameras of your face setup", "set up your face again in System Settings",
            "not the ones in %s, so face unlock is refused", FF_CAMERAS_CONF);
    } else {
        say(OK, "Cameras of your face setup", NULL, "%s", any && (strcmp(pi, ir) || strcmp(pr, rgb))
            ? "connected (a new setup would choose others)" : "connected");
    }
}

static void check_ir_light(int capture, const char *ir) {
    const char *what = "Infrared light";
    if (!capture) {
        say(UNKNOWN, what, "sit in front of the camera and run: fastface doctor --capture", "the camera would have to be turned on");
        return;
    }
    if (!ir[0]) {
        say(UNKNOWN, what, NULL, "no infrared camera to try");
        return;
    }
    struct ff_cam_ring *ring = calloc(1, sizeof(*ring));
    struct ff_frame_pair *fp = calloc(1, sizeof(*fp));
    if (!ring || !fp) { free(ring); free(fp); return; }
    ring->flash = 1;
    if (ff_cam_ring_start(ring, NULL, ir, 20.0) != 0) {
        say(UNKNOWN, what, "close programs that use the camera and try again", "the infrared camera did not start");
    } else {
        double end = ff_now_ms() + 2000.0, sum = 0.0;
        int n = 0, flash = ring->flash_on;
        while (ff_now_ms() < end) {
            /* The first pictures are taken while the camera still adjusts. */
            if (ff_cam_ring_pop(ring, fp, 100) == 1 && fp->has_ir && ff_now_ms() > end - 1200.0) { sum += fp->ir_luma; n++; }
        }
        uint32_t fourcc = ring->ir.conv.fourcc;
        ff_cam_ring_stop(ring);
        double mean = n ? sum / n : 0.0;
        if (!n) {
            say(FAIL, what, fourcc == V4L2_PIX_FMT_Y16 ? "check ir-bits in " FF_CAMERAS_CONF : "please report this",
                "the infrared camera started but sent no usable picture");
        } else if (mean < (flash ? 3.0 : 10.0)) {
            say(WARN, what, "sit in front of the camera and try again; if it stays dark, its infrared light is probably not on",
                "pictures are nearly black (%.0f of 255%s)", mean, flash ? ", from its own light" : "");
        } else {
            say(OK, what, NULL, "average brightness %.0f of 255%s", mean, flash ? ", from its own light alone" : "");
        }
        if (fourcc == V4L2_PIX_FMT_Y16) {
            unsigned m = ring->ir.raw_max;
            say(WARN, "Y16 scale", "if a bright, close object gives the same number again, set ir-bits in " FF_CAMERAS_CONF,
                "largest value seen %u, which fits in %d bits", m, m < 1024 ? 10 : m < 4096 ? 12 : m < 16384 ? 14 : 16);
        }
    }
    explicit_bzero(fp, sizeof(*fp));
    explicit_bzero(ring, sizeof(*ring));
    free(ring);
    free(fp);
}

static void check_tpm(void) {
    char v[8] = "";
    FILE *f = fopen("/sys/class/tpm/tpm0/tpm_version_major", "re");
    if (f) {
        if (!fgets(v, sizeof(v), f)) v[0] = '\0';
        fclose(f);
    }
    if (v[0] == '2' && access("/dev/tpmrm0", F_OK) == 0) say(OK, "TPM 2.0", NULL, "present");
    else if (v[0] == '1') say(WARN, "TPM 2.0", NULL, "this computer has version 1.2; face data cannot be sealed (optional)");
    else if (access("/dev/tpmrm0", F_OK) == 0) say(UNKNOWN, "TPM 2.0", NULL, "a TPM is present, its version cannot be read");
    else say(WARN, "TPM 2.0", "switch it on in the firmware settings if you want to seal your face data (optional)", "not found");
}

static const char *first_there(const char *a, const char *b) {
    return access(a, F_OK) == 0 ? a : access(b, F_OK) == 0 ? b : NULL;
}

static void check_selinux(void) {
    const char *what = "SELinux labels", *tool = first_there("/usr/bin/matchpathcon", "/usr/sbin/matchpathcon");
    char mode = 0;
    FILE *f = fopen("/sys/fs/selinux/enforce", "re");
    if (!f) {
        if (access("/sys/fs/selinux/enforce", F_OK) != 0) say(OK, what, NULL, "SELinux is not in use");
        else say(UNKNOWN, what, NULL, "no permission to read the SELinux state");
        return;
    }
    if (fread(&mode, 1, 1, f) != 1) mode = 0;
    fclose(f);
    if (!tool) {
        say(UNKNOWN, what, NULL, "matchpathcon is not installed");
        return;
    }
    const char *files[] = {
        first_there("/usr/lib64/security/pam_fastface.so", "/usr/local/lib64/security/pam_fastface.so"),
        first_there("/usr/bin/fastfaced", "/usr/local/bin/fastfaced"),
        first_there("/var/lib/fastface", "/var/lib/fastface"),
        first_there("/etc/pam.d/sudo", "/etc/pam.d/sudo"),
        first_there("/etc/pam.d/polkit-1", "/etc/pam.d/polkit-1"),
        first_there("/etc/pam.d/kde-face", "/etc/pam.d/kde-face"),
        first_there("/etc/pam.d/plasmalogin", "/etc/pam.d/plasmalogin"),
    };
    int good = 0, bad = 0, unsure = 0;
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        if (!files[i]) continue;
        char cmd[256], line[512] = "";
        snprintf(cmd, sizeof(cmd), "LC_ALL=C %s -V %s 2>&1", tool, files[i]); /* both from fixed lists */
        FILE *p = popen(cmd, "re");
        if (p) {
            if (!fgets(line, sizeof(line), p)) line[0] = '\0';
            pclose(p);
        }
        if (strstr(line, "verified")) good++;
        else if (strstr(line, "should be")) {
            char next[160];
            snprintf(next, sizeof(next), "sudo restorecon -v %s", files[i]);
            say(mode == '1' ? FAIL : WARN, what, next, "wrong label on %s", files[i]);
            bad++;
        } else unsure++;
    }
    if (unsure) say(UNKNOWN, what, NULL, "%d file(s) could not be compared", unsure);
    if (good && !bad) say(OK, what, NULL, "%d file(s) as the policy wants them%s", good, mode == '1' ? "" : " (not enforcing)");
}

static void check_daemon(void) {
    const char *what = "fastfaced", *next = "sudo systemctl enable --now fastfaced.service";
    struct sockaddr_un a = { .sun_family = AF_UNIX, .sun_path = FF_DEFAULT_SOCKET };
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return;
    int rc = connect(fd, (struct sockaddr *)&a, sizeof(a)), e = errno;
    close(fd);
    if (rc == 0) say(OK, what, NULL, "running");
    else if (e == EACCES || e == EPERM) say(UNKNOWN, what, NULL, "no permission to reach its socket");
    else say(FAIL, what, next, "not running");
}

/* Is somebody listening at `path`? Looks at the kernel's list, so the other side never notices. */
static int listening(FILE *list, const char *path) {
    char line[512];
    while (fgets(line, sizeof(line), list)) {
        unsigned flags;
        int at = 0;
        line[strcspn(line, "\n")] = '\0';
        if (sscanf(line, "%*s %*x %*x %x %*x %*x %*u %n", &flags, &at) == 1 && at > 0 &&
            (flags & 0x10000u) && strcmp(line + at, path) == 0) return 1;
    }
    return 0;
}

static void check_hud(uid_t uid) {
    const char *what = "HUD", *next = "systemctl --user enable --now fastface-hud.service (package fastface-hud)";
    char path[128];
    struct stat st;
    snprintf(path, sizeof(path), "/run/user/%lu/fastface-hud.sock", (unsigned long)uid);
    if (lstat(path, &st) != 0) {
        if (errno == EACCES) say(UNKNOWN, what, NULL, "no permission to look at its socket");
        else say(WARN, what, next, "not running: sudo prompts will not show their steps");
        return;
    }
    FILE *f = fopen("/proc/net/unix", "re");
    if (!f) {
        say(UNKNOWN, what, NULL, "cannot tell whether it is running");
        return;
    }
    if (!S_ISSOCK(st.st_mode) || st.st_uid != uid) say(FAIL, what, next, "its socket is not a socket of yours");
    else if (listening(f, path)) say(OK, what, NULL, "running");
    else say(WARN, what, "systemctl --user restart fastface-hud.service", "its socket is there but nobody is listening");
    fclose(f);
}

/* The module named on the first active fastface line of a PAM file. 1 found, 0 not in it,
 * -1 no such file, -2 no permission. */
static int pam_module(const char *file, char *module, size_t sz) {
    FILE *f = fopen(file, "re");
    if (!f) return errno == EACCES || errno == EPERM ? -2 : -1;
    char line[1024];
    int found = 0;
    while (!found && fgets(line, sizeof(line), f)) {
        line[strcspn(line, "#\n")] = '\0';
        char *save = NULL;
        for (char *t = strtok_r(line, " \t", &save); t; t = strtok_r(NULL, " \t", &save)) {
            const char *base = strrchr(t, '/') ? strrchr(t, '/') + 1 : t;
            if (strcmp(base, "pam_fastface.so") != 0) continue;
            snprintf(module, sz, "%s", t);
            found = 1;
            break;
        }
    }
    fclose(f);
    return found;
}

static void check_pam(void) {
    static const struct { const char *name, *what; } t[] = {
        { "kde-face", "Lock screen" }, { "plasmalogin", "Login" }, { "sudo", "sudo" }, { "polkit-1", "Admin prompts" },
    };
    int on = 0, unread = 0;
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        char file[128], module[512] = "";
        snprintf(file, sizeof(file), "/etc/pam.d/%s", t[i].name);
        int rc = pam_module(file, module, sizeof(module));
        if (rc == -1) {
            snprintf(file, sizeof(file), "/usr/lib/pam.d/%s", t[i].name);
            rc = pam_module(file, module, sizeof(module));
        }
        if (rc == -2) {
            say(UNKNOWN, t[i].what, NULL, "no permission to read %s", file);
            unread++;
        } else if (rc <= 0) {
            say(OK, t[i].what, NULL, "face not switched on");
        } else if (module[0] == '/' ? access(module, F_OK) != 0
                   : !first_there("/usr/lib64/security/pam_fastface.so", "/usr/lib/security/pam_fastface.so")) {
            say(FAIL, t[i].what, "reinstall fastface", "%s names a module that is not installed", file);
            on++;
        } else {
            say(OK, t[i].what, NULL, "face switched on");
            on++;
        }
    }
    if (!on && !unread) {
        say(WARN, "PAM", "System Settings, Face Authentication, Enabled For", "face unlock is not switched on anywhere");
    }
}

int ff_doctor(int capture) {
    /* Under sudo, report on the user who called it. */
    uid_t uid = getuid();
    const char *su = getenv("SUDO_UID");
    if (uid == 0 && su && su[0] && su[strspn(su, "0123456789")] == '\0') uid = (uid_t)strtoul(su, NULL, 10);
    struct passwd *pw = getpwuid(uid);
    char user[FF_USER_MAX] = "", ir[FF_PATH_MAX];
    if (pw && strlen(pw->pw_name) < sizeof(user)) memcpy(user, pw->pw_name, strlen(pw->pw_name) + 1);

    g_worst_fail = 0;
    check_cameras(user, ir, sizeof(ir));
    check_ir_light(capture, ir);
    check_tpm();
    check_selinux();
    check_daemon();
    check_hud(uid);
    check_pam();
    return g_worst_fail;
}
