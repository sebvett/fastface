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
 *        fastface-enroll-helper enroll|delete --user NAME   (only when invoked by real root)
 *
 * Writing "cancel" or closing stdin aborts an in-progress enrollment.
 * Prints one line: "status=<n> ir=<n> rgb=<n> message=<text>" and exits 0 on success.
 */
#define _GNU_SOURCE

#include "proto.h"

#include <errno.h>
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
    memcpy(out, res->pw_name, n + 1);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2 || (strcmp(argv[1], "enroll") != 0 && strcmp(argv[1], "delete") != 0)) {
        fprintf(stderr, "usage: pkexec %s enroll|delete\n", argv[0]);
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

    struct ff_request req;
    memset(&req, 0, sizeof(req));
    req.magic = FF_PROTO_MAGIC;
    req.version = FF_PROTO_VERSION;
    req.type = is_enroll ? FF_REQ_ENROLL : FF_REQ_DELETE;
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
