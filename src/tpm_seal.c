#define _GNU_SOURCE
#include "tpm_seal.h"
#include "proto.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pwd.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define FF_TPM_DEV          "/dev/tpmrm0"
#define FF_SYSTEMD_CREDS    "/usr/bin/systemd-creds"
#define FF_TPL_CRED_NAME    "fastface-tpl"
#define FF_TPL_MAGIC        0x4654504Cu /* "FTPL" */
#define FF_TPL_VERSION      1u

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

static int valid_username(const char *user) {
    if (!user || !user[0]) {
        return 0;
    }
    if (strcmp(user, ".") == 0 || strstr(user, "..") != NULL) {
        return 0;
    }
    for (const unsigned char *p = (const unsigned char *)user; *p; p++) {
        if (*p == '/' || *p == '\\' || *p < 0x20 || *p == 0x7f) {
            return 0;
        }
    }
    return 1;
}

static int valid_cred_name(const char *name) {
    if (!name || !name[0] || name[0] == '-') {
        return 0;
    }
    for (const unsigned char *p = (const unsigned char *)name; *p; p++) {
        if (*p == '/' || *p == '\\' || *p < 0x20 || *p == 0x7f) {
            return 0;
        }
    }
    return 1;
}

/*
 * fastfaced runs as the unprivileged "fastface" user, which can only use credentials
 * through systemd's io.systemd.Credentials service, and only user-scoped ones. So:
 *   - unprivileged callers (the daemon) use --user (scoped to themselves);
 *   - root (CLI seal-* commands) encrypts for --uid=fastface so the daemon can read it;
 *   - root without a fastface account falls back to legacy system-scoped tpm2.
 * User-scoped credentials require the host key as well as the TPM (host+tpm2).
 */
struct cred_scope {
    char uid_arg[96];
    const char *key_arg;
    int scoped;
};

static void get_cred_scope(struct cred_scope *sc) {
    memset(sc, 0, sizeof(*sc));
    if (geteuid() != 0) {
        snprintf(sc->uid_arg, sizeof(sc->uid_arg), "--user");
        sc->key_arg = "--with-key=host+tpm2";
        sc->scoped = 1;
        return;
    }
    struct passwd pwd;
    struct passwd *res = NULL;
    char buf[1024];
    if (getpwnam_r(FF_DAEMON_USER_NAME, &pwd, buf, sizeof(buf), &res) == 0 && res) {
        snprintf(sc->uid_arg, sizeof(sc->uid_arg), "--uid=%lu", (unsigned long)res->pw_uid);
        sc->key_arg = "--with-key=host+tpm2";
        sc->scoped = 1;
        return;
    }
    sc->key_arg = "--with-key=tpm2";
    sc->scoped = 0;
}

static int wait_child(pid_t pid, int *status_out) {
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno == EINTR) {
            continue;
        }
        return -1;
    }
    if (status_out) {
        *status_out = status;
    }
    return 0;
}

static void redirect_to_devnull(int target_fd, int flags) {
    int fd = open("/dev/null", flags | O_CLOEXEC);
    if (fd >= 0) {
        if (fd != target_fd) {
            (void)dup2(fd, target_fd);
            close(fd);
        } else {
            int fl = fcntl(target_fd, F_GETFD);
            if (fl >= 0) {
                (void)fcntl(target_fd, F_SETFD, fl & ~FD_CLOEXEC);
            }
        }
    }
}

static int setup_child_fd(int src_fd, int target_fd) {
    if (src_fd != target_fd) {
        if (dup2(src_fd, target_fd) < 0) {
            return -1;
        }
        close(src_fd);
    } else {
        int fl = fcntl(target_fd, F_GETFD);
        if (fl < 0 || fcntl(target_fd, F_SETFD, fl & ~FD_CLOEXEC) < 0) {
            return -1;
        }
    }
    return 0;
}

/* Thread-safe write_all that suppresses SIGPIPE without altering process signal handlers. */
static int write_all_pipe(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t off = 0;

    sigset_t pipe_set, old_set, pending_set;
    sigemptyset(&pipe_set);
    sigaddset(&pipe_set, SIGPIPE);

    int was_blocked = 0;
    int masked = 0;
    int pipe_was_pending = 0;

    if (pthread_sigmask(SIG_BLOCK, &pipe_set, &old_set) == 0) {
        masked = 1;
        was_blocked = sigismember(&old_set, SIGPIPE) > 0;
        if (sigpending(&pending_set) == 0 && sigismember(&pending_set, SIGPIPE) > 0) {
            pipe_was_pending = 1;
        }
    }

    int rc = 0;
    int saw_epipe = 0;
    while (off < len) {
        ssize_t n = write(fd, p + off, len - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EPIPE) {
                saw_epipe = 1;
            }
            rc = -1;
            break;
        }
        if (n == 0) {
            rc = -1;
            break;
        }
        off += (size_t)n;
    }

    if (masked) {
        if (saw_epipe && !pipe_was_pending) {
            struct timespec ts = {0, 0};
            while (sigtimedwait(&pipe_set, NULL, &ts) < 0 && errno == EINTR) {
            }
        }
        if (!was_blocked) {
            (void)pthread_sigmask(SIG_SETMASK, &old_set, NULL);
        }
    }

    return rc;
}

static int read_up_to(int fd, void *out, size_t cap, size_t *out_len, int *overflow) {
    uint8_t *p = (uint8_t *)out;
    size_t total = 0;
    *overflow = 0;

    while (total < cap) {
        ssize_t n = read(fd, p + total, cap - total);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            *out_len = total;
            return 0;
        }
        total += (size_t)n;
    }

    /* Probe one extra byte to detect output exceeding out_cap. */
    uint8_t extra = 0;
    for (;;) {
        ssize_t n = read(fd, &extra, 1);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n > 0) {
            *overflow = 1;
            explicit_bzero(&extra, sizeof(extra));
        }
        break;
    }

    *out_len = total;
    return 0;
}

int ff_tpm_available(void) {
    /* Existence, not our own access: unprivileged callers reach the TPM via systemd. */
    return (access(FF_TPM_DEV, F_OK) == 0 &&
            access(FF_SYSTEMD_CREDS, X_OK) == 0) ? 1 : 0;
}

int ff_tpm_seal_buf(const void *in, size_t in_len, const char *cred_name,
                    const char *out_path) {
    if ((!in && in_len > 0) || !valid_cred_name(cred_name) ||
        !out_path || !out_path[0]) {
        return -1;
    }

    char name_arg[192];
    int nn = snprintf(name_arg, sizeof(name_arg), "--name=%s", cred_name);
    if (nn < 0 || (size_t)nn >= sizeof(name_arg)) {
        return -1;
    }

    char tmp_path[PATH_MAX];
    int nt = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.XXXXXX", out_path);
    if (nt < 0 || (size_t)nt >= sizeof(tmp_path)) {
        return -1;
    }

    int tmp_fd = mkstemp(tmp_path);
    if (tmp_fd < 0) {
        return -1;
    }
    if (fchmod(tmp_fd, 0600) != 0) {
        close(tmp_fd);
        unlink(tmp_path);
        return -1;
    }
    close(tmp_fd);

    int in_pipe[2];
    if (pipe2(in_pipe, O_CLOEXEC) != 0) {
        unlink(tmp_path);
        return -1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(in_pipe[0]);
        close(in_pipe[1]);
        unlink(tmp_path);
        return -1;
    }

    if (pid == 0) {
        close(in_pipe[1]);
        if (setup_child_fd(in_pipe[0], STDIN_FILENO) != 0) {
            _exit(127);
        }
        redirect_to_devnull(STDOUT_FILENO, O_WRONLY);
        redirect_to_devnull(STDERR_FILENO, O_WRONLY);

        struct cred_scope sc;
        get_cred_scope(&sc);
        char *argv[8];
        int ai = 0;
        argv[ai++] = (char *)"systemd-creds";
        argv[ai++] = (char *)"encrypt";
        if (sc.scoped) argv[ai++] = sc.uid_arg;
        argv[ai++] = (char *)sc.key_arg;
        argv[ai++] = name_arg;
        argv[ai++] = (char *)"-";
        argv[ai++] = tmp_path;
        argv[ai] = NULL;
        char *const envp[] = {
            (char *)"PATH=/usr/bin:/bin",
            NULL
        };
        execve(FF_SYSTEMD_CREDS, argv, envp);
        _exit(127);
    }

    close(in_pipe[0]);
    int wrc = (in_len > 0) ? write_all_pipe(in_pipe[1], in, in_len) : 0;
    close(in_pipe[1]);

    int status = 0;
    int wait_rc = wait_child(pid, &status);
    if (wrc != 0 || wait_rc != 0 ||
        !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        unlink(tmp_path);
        return -1;
    }

    if (geteuid() == 0) {
        /* Sealed by root (fastface seal-*) for the daemon: hand the file to its account. */
        struct passwd pwd;
        struct passwd *res = NULL;
        char pbuf[1024];
        if (getpwnam_r(FF_DAEMON_USER_NAME, &pwd, pbuf, sizeof(pbuf), &res) == 0 && res &&
            chown(tmp_path, res->pw_uid, res->pw_gid) != 0) {
            unlink(tmp_path);
            return -1;
        }
    }
    if (chmod(tmp_path, 0600) != 0 || rename(tmp_path, out_path) != 0) {
        unlink(tmp_path);
        return -1;
    }
    return 0;
}

int ff_tpm_unseal_buf(const char *in_path, const char *cred_name,
                      void *out, size_t out_cap, size_t *out_len) {
    if (!in_path || !in_path[0] || !valid_cred_name(cred_name) ||
        !out || out_cap == 0 || !out_len) {
        return -1;
    }
    *out_len = 0;

    char name_arg[192];
    int nn = snprintf(name_arg, sizeof(name_arg), "--name=%s", cred_name);
    if (nn < 0 || (size_t)nn >= sizeof(name_arg)) {
        return -1;
    }

    int out_pipe[2];
    if (pipe2(out_pipe, O_CLOEXEC) != 0) {
        return -1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(out_pipe[0]);
        close(out_pipe[1]);
        return -1;
    }

    if (pid == 0) {
        close(out_pipe[0]);
        if (setup_child_fd(out_pipe[1], STDOUT_FILENO) != 0) {
            _exit(127);
        }
        redirect_to_devnull(STDIN_FILENO, O_RDONLY);
        redirect_to_devnull(STDERR_FILENO, O_WRONLY);

        struct cred_scope sc;
        get_cred_scope(&sc);
        char *argv[7];
        int ai = 0;
        argv[ai++] = (char *)"systemd-creds";
        argv[ai++] = (char *)"decrypt";
        if (sc.scoped) argv[ai++] = sc.uid_arg;
        argv[ai++] = name_arg;
        argv[ai++] = (char *)in_path;
        argv[ai++] = (char *)"-";
        argv[ai] = NULL;
        char *const envp[] = {
            (char *)"PATH=/usr/bin:/bin",
            NULL
        };
        execve(FF_SYSTEMD_CREDS, argv, envp);
        _exit(127);
    }

    close(out_pipe[1]);
    size_t got = 0;
    int overflow = 0;
    int rrc = read_up_to(out_pipe[0], out, out_cap, &got, &overflow);
    close(out_pipe[0]);

    int status = 0;
    int wait_rc = wait_child(pid, &status);
    if (rrc != 0 || overflow || wait_rc != 0 ||
        !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        explicit_bzero(out, out_cap);
        *out_len = 0;
        return -1;
    }

    *out_len = got;
    return 0;
}

int ff_templates_load_any(const char *store_dir, const char *user,
                          struct ff_template_store *st) {
    if (!store_dir || !store_dir[0] || !valid_username(user) || !st) {
        return -1;
    }

    char cred_path[PATH_MAX];
    char plain_path[PATH_MAX];
    int nc = snprintf(cred_path, sizeof(cred_path), "%s/%s.fftpl.cred",
                      store_dir, user);
    int np = snprintf(plain_path, sizeof(plain_path), "%s/%s.fftpl",
                      store_dir, user);
    if (nc < 0 || (size_t)nc >= sizeof(cred_path) ||
        np < 0 || (size_t)np >= sizeof(plain_path)) {
        return -1;
    }

    struct stat sb;
    if (lstat(cred_path, &sb) == 0) {
        if (!S_ISREG(sb.st_mode)) {
            return -1;
        }
        struct ff_template_store tmp;
        size_t got = 0;
        if (ff_tpm_unseal_buf(cred_path, FF_TPL_CRED_NAME,
                              &tmp, sizeof(tmp), &got) != 0) {
            explicit_bzero(&tmp, sizeof(tmp));
            return -1;
        }
        if (got != sizeof(tmp) ||
            tmp.magic != FF_TPL_MAGIC ||
            tmp.version != FF_TPL_VERSION ||
            tmp.emb_dim == 0 || tmp.emb_dim > FF_EMB_DIM ||
            tmp.n_ir > FF_MAX_TEMPLATES || tmp.n_rgb > FF_MAX_TEMPLATES) {
            explicit_bzero(&tmp, sizeof(tmp));
            return -1;
        }
        *st = tmp;
        explicit_bzero(&tmp, sizeof(tmp));
        return 0;
    }

    if (errno != ENOENT) {
        return -1;
    }

    return ff_templates_load(plain_path, st);
}

int ff_templates_save_sealed(const char *store_dir, const char *user,
                             const struct ff_template_store *st, int use_tpm) {
    if (!store_dir || !store_dir[0] || !valid_username(user) || !st) {
        return -1;
    }
    if (st->emb_dim == 0 || st->emb_dim > FF_EMB_DIM ||
        st->n_ir > FF_MAX_TEMPLATES || st->n_rgb > FF_MAX_TEMPLATES) {
        return -1;
    }

    if (mkdir(store_dir, 0700) != 0 && errno != EEXIST) {
        return -1;
    }

    char cred_path[PATH_MAX];
    char plain_path[PATH_MAX];
    int nc = snprintf(cred_path, sizeof(cred_path), "%s/%s.fftpl.cred",
                      store_dir, user);
    int np = snprintf(plain_path, sizeof(plain_path), "%s/%s.fftpl",
                      store_dir, user);
    if (nc < 0 || (size_t)nc >= sizeof(cred_path) ||
        np < 0 || (size_t)np >= sizeof(plain_path)) {
        return -1;
    }

    if (use_tpm && ff_tpm_available()) {
        struct ff_template_store out = *st;
        out.magic = FF_TPL_MAGIC;
        out.version = FF_TPL_VERSION;

        int rc = ff_tpm_seal_buf(&out, sizeof(out), FF_TPL_CRED_NAME, cred_path);
        explicit_bzero(&out, sizeof(out));
        if (rc != 0) {
            return -1;
        }
        if (unlink(plain_path) != 0 && errno != ENOENT) {
            return -1;
        }
        return 0;
    }

    return ff_templates_save(plain_path, st);
}
