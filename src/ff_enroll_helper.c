/*
 * fastface-enroll-helper: the only way for an unprivileged user to enroll or delete
 * their own face templates.
 *
 * fastfaced accepts FF_REQ_ENROLL / FF_REQ_DELETE from root only. This helper is run
 * through pkexec (polkit action uk.sebvett.fastface.enroll, auth_self), so the user
 * must re-authenticate before their templates can change. The target account is taken
 * from PKEXEC_UID, never from the command line, so the caller can only act on itself.
 *
 * Usage: pkexec fastface-enroll-helper enroll|delete
 *        pkexec fastface-enroll-helper install-setup DIR
 *        fastface-enroll-helper enroll|delete --user NAME   (only when invoked by real root)
 *
 * install-setup takes the result of an unprivileged `fastface setup --out-dir DIR`
 * (user.fftpl and optionally calibration.bin). Each file must be a regular file owned by
 * the calling user with exactly the expected size, so this can never be used to read
 * someone else's or root's files.
 *
 * Writing "cancel" or closing stdin aborts an in-progress enrollment.
 * Prints one line: "status=<n> ir=<n> rgb=<n> message=<text>" and exits 0 on success.
 */
#define _GNU_SOURCE

#include "proto.h"
#include "face_pipe.h"
#include "liveness.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <sys/stat.h>
#include <poll.h>
#include <pwd.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define HELPER_ENROLL_TIMEOUT_MS 5000u
#define HELPER_IO_DEADLINE_MS    20000

static uid_t g_target_uid = (uid_t)-1;

static int resolve_target_user(int argc, char **argv, char *out, size_t out_sz) {
    const char *pk = getenv("PKEXEC_UID");
    struct passwd pwd;
    struct passwd *res = NULL;
    char buf[4096];

    if (pk && pk[0]) {
        char *end = NULL;
        errno = 0;
        unsigned long uid = strtoul(pk, &end, 10);
        if (errno != 0 || !end || *end != '\0') return -1;
        if (getpwuid_r((uid_t)uid, &pwd, buf, sizeof(buf), &res) != 0 || !res) return -1;
    } else if (getuid() == 0) {
        /* Direct root invocation (admin tooling): an explicit --user is required. */
        const char *name = NULL;
        for (int i = 2; i + 1 < argc; i++) {
            if (strcmp(argv[i], "--user") == 0) name = argv[i + 1];
        }
        if (!name) return -1;
        if (getpwnam_r(name, &pwd, buf, sizeof(buf), &res) != 0 || !res) return -1;
    } else {
        return -1;
    }
    size_t n = strlen(res->pw_name);
    if (n == 0 || n >= out_sz || n >= FF_USER_MAX) return -1;
    g_target_uid = res->pw_uid;
    memcpy(out, res->pw_name, n + 1);
    return 0;
}

/* Read exactly `len` bytes from dir/name, which must be a regular file owned by `owner`. */
static int read_user_file(const char *dir, const char *name, uid_t owner, void *out, size_t len) {
    char path[1024];
    int n = snprintf(path, sizeof(path), "%s/%s", dir, name);
    if (n < 0 || (size_t)n >= sizeof(path)) return -1;
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return -1;
    struct stat sb;
    if (fstat(fd, &sb) != 0 || !S_ISREG(sb.st_mode) || sb.st_uid != owner || sb.st_size != (off_t)len) {
        close(fd);
        return -1;
    }
    uint8_t *p = out;
    size_t off = 0;
    while (off < len) {
        ssize_t r = read(fd, p + off, len - off);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) { close(fd); return -1; }
        off += (size_t)r;
    }
    close(fd);
    return 0;
}

/* Atomically replace the system calibration (root-owned, world-readable, not secret). */
static int write_calibration(const struct ff_parallax_cal *cal) {
    char tmp[sizeof(FF_DEFAULT_CAL_PATH) + 16];
    snprintf(tmp, sizeof(tmp), "%s.XXXXXX", FF_DEFAULT_CAL_PATH);
    int fd = mkstemp(tmp);
    if (fd < 0) return -1;
    const uint8_t *p = (const uint8_t *)cal;
    size_t off = 0;
    int ok = fchmod(fd, 0644) == 0;
    while (ok && off < sizeof(*cal)) {
        ssize_t w = write(fd, p + off, sizeof(*cal) - off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) ok = 0; else off += (size_t)w;
    }
    ok = ok && fsync(fd) == 0;
    close(fd);
    if (!ok || rename(tmp, FF_DEFAULT_CAL_PATH) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

int main(int argc, char **argv) {
    int is_install = argc >= 3 && strcmp(argv[1], "install-setup") == 0;
    if (argc < 2 || (!is_install && strcmp(argv[1], "enroll") != 0 && strcmp(argv[1], "delete") != 0)) {
        fprintf(stderr, "usage: pkexec %s enroll|delete|install-setup DIR\n", argv[0]);
        return 2;
    }
    if (geteuid() != 0) {
        fprintf(stderr, "must be run through pkexec\n");
        return 2;
    }
    int is_enroll = strcmp(argv[1], "enroll") == 0;

    char user[FF_USER_MAX];
    if (resolve_target_user(argc, argv, user, sizeof(user)) != 0) {
        fprintf(stderr, "cannot determine target user\n");
        return 2;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, FF_DEFAULT_SOCKET, sizeof(FF_DEFAULT_SOCKET));
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0 || connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        printf("status=%u ir=0 rgb=0 message=fastfaced is not running\n", (unsigned)FF_RESP_ERROR);
        return 1;
    }

    struct ff_template_store *tpl = NULL;
    if (is_install) {
        tpl = calloc(1, sizeof(*tpl));
        if (!tpl || read_user_file(argv[2], "user.fftpl", g_target_uid, tpl, sizeof(*tpl)) != 0 ||
            tpl->magic != 0x4654504Cu || tpl->n_ir < 2) {
            printf("status=%u ir=0 rgb=0 message=no valid setup result to install\n", (unsigned)FF_RESP_DENIED);
            return 1;
        }
        struct ff_parallax_cal cal;
        if (read_user_file(argv[2], "calibration.bin", g_target_uid, &cal, sizeof(cal)) == 0 &&
            cal.magic == FF_CAL_MAGIC && cal.version == FF_CAL_VERSION && cal.samples > 0 &&
            isfinite(cal.ax) && isfinite(cal.bx) && isfinite(cal.ay) && isfinite(cal.by) &&
            isfinite(cal.scale_ratio) && isfinite(cal.tol_x) && isfinite(cal.tol_y) && isfinite(cal.tol_scale)) {
            if (write_calibration(&cal) != 0) {
                fprintf(stderr, "warning: could not write %s\n", FF_DEFAULT_CAL_PATH);
            }
        }
    }

    struct ff_request req;
    memset(&req, 0, sizeof(req));
    req.magic = FF_PROTO_MAGIC;
    req.version = FF_PROTO_VERSION;
    req.type = is_install ? FF_REQ_INSTALL : (is_enroll ? FF_REQ_ENROLL : FF_REQ_DELETE);
    req.timeout_ms = is_enroll ? HELPER_ENROLL_TIMEOUT_MS : 0;
    memcpy(req.user, user, strlen(user) + 1);

    const uint8_t *wp = (const uint8_t *)&req;
    size_t off = 0;
    while (off < sizeof(req)) {
        ssize_t w = send(fd, wp + off, sizeof(req) - off, MSG_NOSIGNAL);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) {
            printf("status=%u ir=0 rgb=0 message=write failed\n", (unsigned)FF_RESP_ERROR);
            return 1;
        }
        off += (size_t)w;
    }
    if (tpl) {
        const uint8_t *tp = (const uint8_t *)tpl;
        off = 0;
        while (off < sizeof(*tpl)) {
            ssize_t w = send(fd, tp + off, sizeof(*tpl) - off, MSG_NOSIGNAL);
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) {
                printf("status=%u ir=0 rgb=0 message=write failed\n", (unsigned)FF_RESP_ERROR);
                return 1;
            }
            off += (size_t)w;
        }
        explicit_bzero(tpl, sizeof(*tpl));
        free(tpl);
        tpl = NULL;
    }

    struct ff_response resp;
    memset(&resp, 0, sizeof(resp));
    uint8_t *rp = (uint8_t *)&resp;
    off = 0;
    int stdin_open = 1;
    int waited_ms = 0;
    while (off < sizeof(resp)) {
        struct pollfd fds[2] = {
            { .fd = fd, .events = POLLIN, .revents = 0 },
            { .fd = STDIN_FILENO, .events = POLLIN, .revents = 0 },
        };
        int pr = poll(fds, stdin_open ? 2 : 1, 250);
        if (pr < 0 && errno == EINTR) continue;
        if (pr < 0) break;
        if (pr == 0) {
            waited_ms += 250;
            if (waited_ms >= HELPER_IO_DEADLINE_MS) break;
            continue;
        }
        if (stdin_open && fds[1].revents) {
            char cbuf[64];
            ssize_t n = read(STDIN_FILENO, cbuf, sizeof(cbuf));
            if (n <= 0 || memmem(cbuf, (size_t)n, "cancel", 6) != NULL) {
                /* Closing the socket makes fastfaced abort and power off the cameras. */
                close(fd);
                printf("status=%u ir=0 rgb=0 message=cancelled\n", (unsigned)FF_RESP_CANCELLED);
                return 1;
            }
        }
        if (fds[0].revents) {
            ssize_t r = read(fd, rp + off, sizeof(resp) - off);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) break;
            off += (size_t)r;
        }
    }
    close(fd);
    explicit_bzero(resp.auth_token, sizeof(resp.auth_token));

    if (off != sizeof(resp) || resp.magic != FF_PROTO_MAGIC || resp.version != FF_PROTO_VERSION) {
        printf("status=%u ir=0 rgb=0 message=no valid response from fastfaced\n", (unsigned)FF_RESP_ERROR);
        return 1;
    }
    resp.message[FF_MSG_MAX - 1] = '\0';
    for (char *p = resp.message; *p; p++) {
        if ((unsigned char)*p < 0x20) *p = ' ';
    }
    printf("status=%u ir=%u rgb=%u message=%s\n",
           (unsigned)resp.status, resp.enrolled_ir, resp.enrolled_rgb, resp.message);
    return resp.status == FF_RESP_OK ? 0 : 1;
}
