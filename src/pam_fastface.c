#define _GNU_SOURCE

#include "proto.h"
#include "enhanced.h"

#if defined(__has_include) && __has_include(<security/pam_modules.h>)
#include <security/pam_modules.h>
#else
#include "pam_abi.h"
#endif

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#define FF_PAM_DEFAULT_TIMEOUT_MS 2500
#define FF_PAM_MIN_TIMEOUT_MS     100
#define FF_PAM_MAX_TIMEOUT_MS     60000
#define FF_FPRINTD_VERIFY_PATH    "/usr/bin/fprintd-verify"
#define FF_LOGINCTL_PATH          "/usr/bin/loginctl"
#define FF_DAEMON_USER            FF_DAEMON_USER_NAME
#define FF_PAM_DATA_FACE_OK       "pam_fastface_bio_ok"
#define FF_PAM_DATA_USER          "pam_fastface_user"

/*
 * Children of this module run with root privileges but would otherwise inherit the
 * environment of whoever invoked sudo/su/pkexec. Never pass that through: variables
 * such as LD_PRELOAD or DBUS_SYSTEM_BUS_ADDRESS would let the caller run code as
 * root or impersonate fprintd. Always exec with this fixed environment.
 */
static char *const ff_child_envp[] = {
    (char *)"PATH=/usr/sbin:/usr/bin:/sbin:/bin",
    (char *)"LANG=C",
    NULL
};

struct ff_pam_opts {
    const char *socket_path;
    int         timeout_ms;
    int         no_ssh_bypass;
    int         debug;
    int         kwallet_hook;
    int         no_hud;
    /* Required steps: every selected one must pass, in any order. face, finger and
     * hand are checked by root from hardware; enter comes from the HUD, which runs as
     * the user, so it only ever proves presence. The face is always required; the others
     * are in addition to it. hand and turn are checked by the daemon on the matched face. */
    int         need_face;
    int         need_finger;
    int         need_hand;
    int         need_turn;
    int         need_enter;
    int         invalid;
};

enum ff_sock_state {
    FF_SOCK_DONE = 0,
    FF_SOCK_CONNECTING,
    FF_SOCK_WRITING,
    FF_SOCK_READING,
};

static double pam_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec * 1e-6;
}

static void pam_dbg(const struct ff_pam_opts *opts, const char *fmt, ...) {
    if (!opts->debug) return;
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    syslog(LOG_AUTHPRIV | LOG_DEBUG, "pam_fastface: %s", buf);
}

static void parse_factors(const char *list, struct ff_pam_opts *opts) {
    int known = 0;
    opts->need_face = 1;
    opts->need_enter = opts->need_hand = opts->need_turn = opts->need_finger = 0;
    char buf[64];
    snprintf(buf, sizeof(buf), "%s", list);
    char *save = NULL;
    for (char *tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        if (strcmp(tok, "face") == 0) opts->need_face = 1;
        else if (strcmp(tok, "enter") == 0) opts->need_enter = 1;
        else if (strcmp(tok, "hand") == 0) opts->need_hand = 1;
        else if (strcmp(tok, "turn") == 0) opts->need_turn = 1;
        else if (strcmp(tok, "finger") == 0) opts->need_finger = 1;
        else continue; /* unknown tokens are ignored */
        known++;
    }
    /* Nothing usable in the list: refuse rather than settle for the face alone. */
    if (!known) opts->invalid = 1;
}

static void parse_opts(int argc, const char **argv, struct ff_pam_opts *opts) {
    memset(opts, 0, sizeof(*opts));
    opts->socket_path = FF_DEFAULT_SOCKET;
    opts->timeout_ms = FF_PAM_DEFAULT_TIMEOUT_MS;
    opts->need_face = 1; /* default: face only */
    const char *factors = NULL;

    for (int i = 0; i < argc; i++) {
        const char *a = argv[i];
        if (!a) continue;
        if (strncmp(a, "socket=", 7) == 0 && a[7] != '\0') {
            opts->socket_path = a + 7;
        } else if (strncmp(a, "timeout=", 8) == 0) {
            int val = atoi(a + 8);
            if (val < FF_PAM_MIN_TIMEOUT_MS) val = FF_PAM_MIN_TIMEOUT_MS;
            if (val > FF_PAM_MAX_TIMEOUT_MS) val = FF_PAM_MAX_TIMEOUT_MS;
            opts->timeout_ms = val;
        } else if (strcmp(a, "race_fprintd") == 0) {
            /* Deprecated: a fingerprint is no longer an alternative to the face.
             * List "finger" in factors= to require it. Ignored. */
        } else if (strcmp(a, "no_ssh_bypass") == 0) {
            opts->no_ssh_bypass = 1;
        } else if (strcmp(a, "debug") == 0) {
            opts->debug = 1;
        } else if (strcmp(a, "kwallet_hook") == 0) {
            opts->kwallet_hook = 1;
        } else if (strcmp(a, "confirm") == 0) {          /* legacy: factors=face,enter */
            opts->need_enter = 1;
        } else if (strcmp(a, "gesture_confirm") == 0) {  /* legacy: factors=face,hand */
            opts->need_hand = 1;
            opts->need_enter = 0;
        } else if (strncmp(a, "factors=", 8) == 0) {
            factors = a + 8;
        } else if (strcmp(a, "no_hud") == 0) {
            opts->no_hud = 1;
        }
    }
    if (factors) {
        parse_factors(factors, opts); /* overrides legacy confirm / gesture_confirm */
    }
}

/* Selected steps in speed order (quickest to resolve first): face, finger, hand, enter.
 * The head turn is part of the face step in the HUD, announced by "HINT turn". */
static void factors_str(const struct ff_pam_opts *opts, char *out, size_t sz) {
    snprintf(out, sz, "%s%s%s%s",
             opts->need_face ? "face," : "",
             opts->need_finger ? "finger," : "",
             opts->need_hand ? "hand," : "",
             opts->need_enter ? "enter," : "");
    size_t n = strlen(out);
    if (n > 0 && out[n - 1] == ',') out[n - 1] = '\0';
}

static int env_nonempty(const char *name) {
    const char *v = getenv(name);
    return (v != NULL && v[0] != '\0');
}

static int is_remote_or_ssh(pam_handle_t *pamh, const struct ff_pam_opts *opts) {
    const void *item = NULL;
    if (pam_get_item(pamh, PAM_RHOST, &item) == PAM_SUCCESS &&
        item != NULL && ((const char *)item)[0] != '\0') {
        pam_dbg(opts, "bypassing: PAM_RHOST=%s", (const char *)item);
        return 1;
    }
    if (env_nonempty("SSH_CONNECTION") || env_nonempty("SSH_TTY") || env_nonempty("SSH_CLIENT")) {
        pam_dbg(opts, "bypassing: SSH environment detected");
        return 1;
    }
    item = NULL;
    if (pam_get_item(pamh, PAM_TTY, &item) == PAM_SUCCESS && item != NULL &&
        strncmp((const char *)item, "ssh", 3) == 0) {
        pam_dbg(opts, "bypassing: PAM_TTY=%s", (const char *)item);
        return 1;
    }
    return 0;
}

static int open_daemon_sock_nb(const char *path, enum ff_sock_state *state_out) {
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    if (!path || strlen(path) >= sizeof(addr.sun_path)) {
        return -1;
    }
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path, strlen(path) + 1);

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;

    int rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    if (rc == 0) {
        *state_out = FF_SOCK_WRITING;
        return fd;
    }
    if (errno == EINPROGRESS) {
        *state_out = FF_SOCK_CONNECTING;
        return fd;
    }
    close(fd);
    return -1;
}

static int open_pidfd(pid_t pid) {
#ifdef SYS_pidfd_open
    long fd = syscall(SYS_pidfd_open, pid, 0);
    if (fd >= 0) return (int)fd;
#else
    (void)pid;
#endif
    return -1;
}

static pid_t spawn_fprintd(const char *user) {
    pid_t parent = getpid();
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        /* Die with the authenticating process. Otherwise, if e.g. the polkit agent
         * kills its helper, an orphaned fprintd-verify keeps the sensor claimed and
         * swallows the next touch. */
        (void)prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (getppid() != parent) _exit(127);
        (void)setpgid(0, 0);
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            (void)dup2(devnull, STDIN_FILENO);
            (void)dup2(devnull, STDOUT_FILENO);
            (void)dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) close(devnull);
        }
        char *const argv[] = {
            (char *)"fprintd-verify",
            (char *)"--",
            (char *)user,
            NULL
        };
        execve(FF_FPRINTD_VERIFY_PATH, argv, ff_child_envp);
        _exit(127);
    }
    /* Best effort to ensure process group exists before any kill(-pid, ...). */
    (void)setpgid(pid, pid);
    return pid;
}

static void kill_and_reap_fprintd(pid_t *pid, int *pidfd) {
    if (*pid > 0) {
        (void)kill(-(*pid), SIGKILL);
        int st = 0;
        while (waitpid(*pid, &st, 0) < 0 && errno == EINTR) {
        }
        *pid = -1;
    }
    if (*pidfd >= 0) {
        close(*pidfd);
        *pidfd = -1;
    }
}

static int reap_fprintd_nonblock(pid_t *pid, int *pidfd, int *exit_ok) {
    *exit_ok = 0;
    if (*pid <= 0) return 0;

    int st = 0;
    pid_t r = waitpid(*pid, &st, WNOHANG);
    if (r == 0) return 0; /* Still running */
    if (r > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0) {
        *exit_ok = 1;
    }
    *pid = -1;
    if (*pidfd >= 0) {
        close(*pidfd);
        *pidfd = -1;
    }
    return 1; /* Finished */
}

static int open_hud_sock(const char *user) {
    struct passwd pwd;
    struct passwd *res = NULL;
    char buf[4096];
    if (getpwnam_r(user, &pwd, buf, sizeof(buf), &res) != 0 || !res) {
        return -1;
    }
    char path[108];
    int n = snprintf(path, sizeof(path), "/run/user/%lu/fastface-hud.sock",
                     (unsigned long)res->pw_uid);
    if (n < 0 || (size_t)n >= sizeof(path)) {
        return -1;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path, (size_t)n + 1);

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0 ||
        errno == EINPROGRESS) {
        return fd;
    }
    close(fd);
    return -1;
}

static void hud_send_line(int hud_fd, const char *line) {
    if (hud_fd < 0 || !line) return;
    size_t len = strlen(line);
    size_t off = 0;
    while (off < len) {
        ssize_t w = send(hud_fd, line + off, len - off, MSG_NOSIGNAL);
        if (w > 0) {
            off += (size_t)w;
        } else if (w < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
}

static void sanitize_text(char *dst, size_t dst_sz, const char *src) {
    size_t j = 0;
    int prev_space = 1;
    for (size_t i = 0; src && src[i] != '\0' && j + 1 < dst_sz; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c < 0x20 || c == 0x7f) {
            c = ' ';
        }
        if (c == ' ') {
            if (prev_space) continue;
            prev_space = 1;
        } else {
            prev_space = 0;
        }
        dst[j++] = (char)c;
    }
    while (j > 0 && dst[j - 1] == ' ') j--;
    dst[j] = '\0';
}

/* Name of the process that invoked us. Display hint only: any process can rename
 * itself, so the HUD must never present this as verified. */
static void read_parent_comm(char *out, size_t out_sz) {
    out[0] = '\0';
    char ppath[64];
    snprintf(ppath, sizeof(ppath), "/proc/%ld/comm", (long)getppid());
    int pfd = open(ppath, O_RDONLY | O_CLOEXEC);
    if (pfd < 0) return;
    char raw[64] = {0};
    ssize_t n = read(pfd, raw, sizeof(raw) - 1);
    close(pfd);
    if (n > 0) {
        raw[n] = '\0';
        sanitize_text(out, out_sz, raw);
    }
}

static int needs_quotes(const char *a, size_t n) {
    if (n == 0) return 1;
    for (size_t i = 0; i < n; i++) {
        if (strchr(" \t'\"$`;|&<>()*?[]#~!{}\\", a[i]) != NULL) return 1;
    }
    return 0;
}

/* How a byte is shown; returns the length. */
static size_t escaped(char out[8], unsigned char c, int quoted) {
    int n;
    if (c < 0x20 || c == 0x7f) n = snprintf(out, 8, "\\x%02x", c);
    else if (c == '\\') n = snprintf(out, 8, "\\\\");
    else if (c == '\'' && quoted) n = snprintf(out, 8, "'\\''");
    else { out[0] = (char)c; n = 1; }
    return (size_t)n;
}

/*
 * The full command line of the process authenticating (e.g. sudo's own argv), shell-
 * quoted so argument boundaries are visible, with control bytes escaped so it fits one
 * protocol line and cannot fake HUD layout. Nothing is cut silently: if it does not fit,
 * a marker outside the quotes says how much is missing. Non-ASCII is passed through; the
 * HUD makes invisible and direction-changing characters visible.
 *
 * `more` is how many bytes there are after `raw`.
 */
static void format_command_line(char *out, size_t cap, const char *raw, size_t len, size_t more) {
    size_t budget = cap - 48; /* room for a closing quote and the marker */
    size_t pos = 0, i = 0;
    size_t cut = len;         /* the first byte not shown */
    while (i < len && cut == len) {
        const char *a = raw + i;
        size_t alen = strnlen(a, len - i);
        int quoted = needs_quotes(a, alen);
        if (pos + 3 >= budget) {
            cut = i;
            break;
        }
        if (pos > 0) out[pos++] = ' ';
        if (quoted) out[pos++] = '\'';
        for (size_t k = 0; k < alen; k++) {
            char shown[8];
            size_t n = escaped(shown, (unsigned char)a[k], quoted);
            if (pos + n >= budget) {
                cut = i + k;
                break;
            }
            memcpy(out + pos, shown, n);
            pos += n;
        }
        if (quoted) out[pos++] = '\'';
        i += alen + 1;
    }
    out[pos] = '\0';
    size_t missing = len - cut + more;
    if (missing > 0) snprintf(out + pos, cap - pos, " [+%zu bytes not shown]", missing); /* hud/main.cpp looks for this */
}

static void build_command_line(char *out, size_t cap) {
    out[0] = '\0';
    static char raw[16384];
    int fd = open("/proc/self/cmdline", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    size_t len = 0, more = 0;
    for (;;) {
        char rest[512];
        int full = len == sizeof(raw);
        ssize_t r = full ? read(fd, rest, sizeof(rest)) : read(fd, raw + len, sizeof(raw) - len);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        if (full) more += (size_t)r;
        else len += (size_t)r;
    }
    close(fd);
    format_command_line(out, cap, raw, len, more);
}

static void hud_printf(int hud_fd, const char *fmt, ...) {
    if (hud_fd < 0) return;
    char line[4200];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof(line) - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n >= sizeof(line) - 1) n = (int)sizeof(line) - 2;
    line[n] = '\n';
    line[n + 1] = '\0';
    hud_send_line(hud_fd, line);
}

static const char *fail_reason(const struct ff_pam_opts *opts, const struct ff_response *r,
                               int face_ok) {
    switch (r->status) {
    case FF_RESP_NO_MATCH:     return "nomatch";
    case FF_RESP_SPOOF:        return "spoof";
    case FF_RESP_NO_FACE:      return "noface";
    case FF_RESP_LOCKED_OUT:   return "locked";
    case FF_RESP_NOT_ENROLLED: return "notenrolled";
    case FF_RESP_TIMEOUT:      return (opts->need_hand && face_ok) ? "nohand" : "timeout";
    default:                   return "error";
    }
}

static const char *get_pam_service(pam_handle_t *pamh) {
    const void *item = NULL;
    if (pam_get_item(pamh, PAM_SERVICE, &item) == PAM_SUCCESS &&
        item != NULL && ((const char *)item)[0] != '\0') {
        return (const char *)item;
    }
    return "auth";
}

static void lock_current_session(const struct ff_pam_opts *opts) {
    /* Only lock to the password screen via loginctl; never disables password login. */
    pid_t pid = fork();
    if (pid < 0) {
        pam_dbg(opts, "lock_session fork failed: %s", strerror(errno));
        return;
    }
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            (void)dup2(devnull, STDIN_FILENO);
            (void)dup2(devnull, STDOUT_FILENO);
            (void)dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) close(devnull);
        }
        /* No session-id argument: loginctl locks the caller's own session, which it
         * resolves from our cgroup, so the invoker cannot redirect it via the environment. */
        char *const argv[] = {
            (char *)"loginctl", (char *)"lock-session", NULL
        };
        execve(FF_LOGINCTL_PATH, argv, ff_child_envp);
        _exit(127);
    }
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
    }
    pam_dbg(opts, "lock_session executed (status=%d)", st);
}

static void maybe_apply_kwallet_hook(pam_handle_t *pamh, const struct ff_pam_opts *opts,
                                     struct ff_response *resp) {
    if (!resp) return;
    if (opts->kwallet_hook) {
        resp->auth_token[FF_AUTHTOK_MAX - 1] = '\0';
        if (resp->auth_token[0] != '\0') {
            int rc = pam_set_item(pamh, PAM_AUTHTOK, resp->auth_token);
            pam_dbg(opts, "kwallet_hook applied PAM_AUTHTOK (rc=%d)", rc);
        } else {
            pam_dbg(opts, "kwallet_hook enabled (no sealed token returned)");
        }
    }
    explicit_bzero(resp->auth_token, sizeof(resp->auth_token));
}

/* The daemon socket lives in a root-owned directory, but verify the peer anyway so a
 * misconfigured socket= path can never let an arbitrary process answer "verified". */
static int daemon_peer_trusted(int fd) {
    struct ucred cred;
    socklen_t len = sizeof(cred);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0 || len != sizeof(cred)) {
        return 0;
    }
    if (cred.uid == 0) return 1;
    struct passwd pwd;
    struct passwd *res = NULL;
    char buf[1024];
    if (getpwnam_r(FF_DAEMON_USER, &pwd, buf, sizeof(buf), &res) == 0 && res &&
        res->pw_uid == cred.uid && cred.uid != 0) {
        return 1;
    }
    return 0;
}

static void face_ok_cleanup(pam_handle_t *pamh, void *data, int error_status) {
    (void)pamh;
    (void)data;
    (void)error_status;
}

static void user_cleanup(pam_handle_t *pamh, void *data, int error_status) {
    (void)pamh;
    (void)error_status;
    free(data);
}

/* Who is being asked to prove who they are. Kept for pam_sm_setcred: by then PAM_USER can be
 * somebody else, as sudo sets it to the user the command will run as. */
static void remember_user(pam_handle_t *pamh, const char *user) {
    if (!user || user[0] == '\0' || user[0] == '-' || strlen(user) >= FF_USER_MAX) return;
    char *copy = strdup(user);
    if (copy && pam_set_data(pamh, FF_PAM_DATA_USER, copy, user_cleanup) != PAM_SUCCESS) free(copy);
}

/* The user who has just proved who they are other than by face; NULL if nobody has. */
static const char *user_to_unlock(pam_handle_t *pamh) {
    const void *data = NULL;
    if (pam_get_data(pamh, FF_PAM_DATA_FACE_OK, &data) == PAM_SUCCESS && data != NULL) return NULL;
    data = NULL;
    if (pam_get_data(pamh, FF_PAM_DATA_USER, &data) != PAM_SUCCESS) return NULL;
    return data;
}

static int finish_success(pam_handle_t *pamh, const struct ff_pam_opts *opts,
                          struct ff_response *resp) {
    static int marker = 1;
    /* Tell pam_sm_setcred that biometrics, not a password, authenticated this handle. */
    (void)pam_set_data(pamh, FF_PAM_DATA_FACE_OK, &marker, face_ok_cleanup);
    maybe_apply_kwallet_hook(pamh, opts, resp);
    return PAM_SUCCESS;
}

/* Blocking request with a short deadline, used outside the interactive auth loop. */
static int simple_request(const char *socket_path, const struct ff_request *req,
                          struct ff_response *resp) {
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    if (!socket_path || strlen(socket_path) >= sizeof(addr.sun_path)) return -1;
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, socket_path, strlen(socket_path) + 1);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct timeval tv = { .tv_sec = 0, .tv_usec = 500000 };
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || !daemon_peer_trusted(fd)) {
        close(fd);
        return -1;
    }
    const uint8_t *wp = (const uint8_t *)req;
    size_t off = 0;
    while (off < sizeof(*req)) {
        ssize_t w = send(fd, wp + off, sizeof(*req) - off, MSG_NOSIGNAL);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) { close(fd); return -1; }
        off += (size_t)w;
    }
    uint8_t *rp = (uint8_t *)resp;
    off = 0;
    while (off < sizeof(*resp)) {
        ssize_t r = read(fd, rp + off, sizeof(*resp) - off);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) { close(fd); return -1; }
        off += (size_t)r;
    }
    close(fd);
    explicit_bzero(resp->auth_token, sizeof(resp->auth_token));
    return (resp->magic == FF_PROTO_MAGIC && resp->version == FF_PROTO_VERSION) ? 0 : -1;
}

int pam_sm_authenticate(pam_handle_t *pamh, int flags, int argc, const char **argv) {
    (void)flags;

    struct ff_pam_opts opts;
    parse_opts(argc, argv, &opts);

    const void *known = NULL;
    if (pam_get_item(pamh, PAM_USER, &known) == PAM_SUCCESS) remember_user(pamh, known);

    if (!opts.no_ssh_bypass && is_remote_or_ssh(pamh, &opts)) {
        return PAM_IGNORE;
    }

    const char *user = NULL;
    if (pam_get_user(pamh, &user, NULL) != PAM_SUCCESS || !user || user[0] == '\0') {
        pam_dbg(&opts, "failed to get PAM user");
        return PAM_IGNORE;
    }
    if (user[0] == '-' || strlen(user) >= FF_USER_MAX) {
        pam_dbg(&opts, "username too long");
        return PAM_IGNORE;
    }
    if (!known) remember_user(pamh, user);

    if (opts.invalid) {
        pam_dbg(&opts, "factors= names no known step; falling back to password");
        return PAM_IGNORE;
    }

    /* Turning the head takes longer than a glance. */
    if (opts.need_turn && opts.timeout_ms < FF_ENH_MIN_TIMEOUT_MS) opts.timeout_ms = FF_ENH_MIN_TIMEOUT_MS;

    const char *service = get_pam_service(pamh);
    char factors[48];
    factors_str(&opts, factors, sizeof(factors));

    int hud_fd = -1;
    if (!opts.no_hud) {
        hud_fd = open_hud_sock(user);
    }
    if (hud_fd >= 0) {
        /* START <service> <factors> 0 <timeout_ms>, then FROM / CMD lines.
         * (The third field was race_fprintd; always 0 now.) */
        char svc[40];
        sanitize_text(svc, sizeof(svc), service);
        for (char *c = svc; *c; c++) if (*c == ' ') *c = '_';
        hud_printf(hud_fd, "START %s %s 0 %d", svc, factors, opts.timeout_ms);
        if (opts.need_turn) hud_printf(hud_fd, "HINT turn");
        char parent[64];
        read_parent_comm(parent, sizeof(parent));
        if (parent[0]) hud_printf(hud_fd, "FROM %s", parent);
        static char cmd[4096];
        build_command_line(cmd, sizeof(cmd));
        if (cmd[0]) hud_printf(hud_fd, "CMD %s", cmd);
    } else if (opts.need_enter) {
        pam_dbg(&opts, "Enter step required but fastface-hud unavailable; falling back to password");
        return PAM_IGNORE;
    }

    struct ff_request req;
    memset(&req, 0, sizeof(req));
    req.magic = FF_PROTO_MAGIC;
    req.version = FF_PROTO_VERSION;
    req.type = FF_REQ_VERIFY;
    req.flags = (opts.no_ssh_bypass ? 0u : FF_FLAG_SSH_BYPASS) |
                (opts.kwallet_hook ? FF_FLAG_REQUEST_TOKEN : 0u) |
                (opts.need_hand ? FF_FLAG_GESTURE_CONFIRM : 0u) |
                (opts.need_turn ? FF_FLAG_HEAD_TURN : 0u);
    req.timeout_ms = (uint32_t)opts.timeout_ms;
    memcpy(req.user, user, strlen(user) + 1);

    enum ff_sock_state sock_state = FF_SOCK_DONE;
    int sock_fd = -1;
    if (opts.need_face) {
        sock_fd = open_daemon_sock_nb(opts.socket_path, &sock_state);
    }
    if (opts.need_face && sock_fd < 0) {
        pam_dbg(&opts, "cannot connect to %s: %s", opts.socket_path, strerror(errno));
    }

    pid_t fprint_pid = -1;
    int fprint_pidfd = -1;
    /* fprintd refuses a claim while a previous client still holds the sensor, and
     * fprintd-verify then exits at once. Retry a few times when it dies that quickly. */
    double fprint_started_ms = 0.0;
    double fprint_retry_at = 0.0;
    int fprint_retries = 0;
    if (opts.need_finger) {
        fprint_started_ms = pam_now_ms();
        fprint_pid = spawn_fprintd(user);
        if (fprint_pid > 0) {
            fprint_pidfd = open_pidfd(fprint_pid);
            pam_dbg(&opts, "fprintd-verify pid=%ld pidfd=%d", (long)fprint_pid, fprint_pidfd);
        } else {
            pam_dbg(&opts, "failed to fork fprintd-verify: %s", strerror(errno));
        }
    }

    struct ff_response resp;
    memset(&resp, 0, sizeof(resp));
    size_t req_off = 0;
    size_t resp_off = 0;
    char hud_buf[256];
    size_t hud_off = 0;

    /* Step state. Only face/hand (daemon) and finger (fprintd) are hardware-backed;
     * enter_ok comes from the HUD and is consulted only when an Enter step is configured. */
    int face_ok = 0, hand_ok = 0, finger_ok = 0, enter_ok = 0;
    int face_sent = 0, hand_sent = 0;
    int cancelled = 0;
    const char *reason = NULL;

    double deadline = pam_now_ms() + (double)opts.timeout_ms + 500.0;

    for (;;) {
        /* Every selected step is required; they may complete in any order. */
        int bio_done = (!opts.need_face || face_ok) && (!opts.need_hand || hand_ok) &&
                       (!opts.need_finger || finger_ok);

        if (bio_done && (!opts.need_enter || enter_ok)) {
            if (sock_fd >= 0) close(sock_fd);
            kill_and_reap_fprintd(&fprint_pid, &fprint_pidfd);
            hud_printf(hud_fd, "DONE ok");
            if (hud_fd >= 0) close(hud_fd);
            return finish_success(pamh, &opts, &resp);
        }
        if (bio_done) {
            /* Hardware steps are complete; stop the camera / sensor early. */
            if (sock_fd >= 0) { close(sock_fd); sock_fd = -1; }
            kill_and_reap_fprintd(&fprint_pid, &fprint_pidfd);
            fprint_retry_at = 0.0;
        }

        /* Scheduled fprintd-verify restart. */
        if (fprint_retry_at > 0.0 && fprint_pid <= 0 && pam_now_ms() >= fprint_retry_at) {
            fprint_retry_at = 0.0;
            fprint_started_ms = pam_now_ms();
            fprint_pid = spawn_fprintd(user);
            if (fprint_pid > 0) {
                fprint_pidfd = open_pidfd(fprint_pid);
                pam_dbg(&opts, "fprintd-verify restarted (attempt %d)", fprint_retries + 1);
            } else {
                hud_printf(hud_fd, "LOST finger");
                if (opts.need_finger && !reason) reason = "nofinger";
            }
        }

        /* Can we still succeed? */
        int face_possible = !opts.need_face || face_ok || sock_fd >= 0;
        int hand_possible = !opts.need_hand || hand_ok || sock_fd >= 0;
        int fprint_pending = fprint_pid > 0 || fprint_retry_at > 0.0;
        int finger_possible = !opts.need_finger || finger_ok || fprint_pending;
        int bio_possible = bio_done || (face_possible && hand_possible && finger_possible);
        int enter_possible = !opts.need_enter || enter_ok || hud_fd >= 0;
        if (cancelled || !bio_possible || !enter_possible) {
            if (!reason) {
                reason = cancelled ? NULL
                       : (!enter_possible ? "nohud"
                       : (opts.need_finger && !finger_possible ? "nofinger" : "error"));
            }
            break;
        }

        /* Waiting only for Enter after all hardware steps passed: no deadline. */
        int wait_ms = -1;
        if (!bio_done) {
            double now = pam_now_ms();
            if (now >= deadline) {
                pam_dbg(&opts, "authentication deadline reached");
                if (!reason) reason = "timeout";
                break;
            }
            wait_ms = (int)(deadline - now);
            if (fprint_pid > 0 && fprint_pidfd < 0 && wait_ms > 50) {
                wait_ms = 50; /* Fallback polling interval if pidfd_open is unavailable. */
            }
        }
        if (fprint_retry_at > 0.0) {
            int until_retry = (int)(fprint_retry_at - pam_now_ms());
            if (until_retry < 1) until_retry = 1;
            if (wait_ms < 0 || until_retry < wait_ms) wait_ms = until_retry;
        }

        struct pollfd fds[3];
        int nfds = 0, sock_idx = -1, pid_idx = -1, hud_idx = -1;
        if (sock_fd >= 0) {
            sock_idx = nfds;
            fds[nfds].fd = sock_fd;
            fds[nfds].events = (sock_state == FF_SOCK_READING) ? POLLIN : POLLOUT;
            fds[nfds].revents = 0;
            nfds++;
        }
        if (fprint_pid > 0 && fprint_pidfd >= 0) {
            pid_idx = nfds;
            fds[nfds].fd = fprint_pidfd;
            fds[nfds].events = POLLIN;
            fds[nfds].revents = 0;
            nfds++;
        }
        if (hud_fd >= 0) {
            hud_idx = nfds;
            fds[nfds].fd = hud_fd;
            fds[nfds].events = POLLIN;
            fds[nfds].revents = 0;
            nfds++;
        }

        int pr = poll(fds, (nfds_t)nfds, wait_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            pam_dbg(&opts, "poll error: %s", strerror(errno));
            break;
        }

        /* HUD: Esc cancels; Enter only counts when an Enter step is configured. */
        if (hud_idx >= 0 && fds[hud_idx].revents != 0) {
            short hre = fds[hud_idx].revents;
            int hud_gone = 0;
            if (hre & POLLIN) {
                for (;;) {
                    if (hud_off >= sizeof(hud_buf) - 1) hud_off = 0;
                    ssize_t r = read(hud_fd, hud_buf + hud_off, sizeof(hud_buf) - 1 - hud_off);
                    if (r > 0) {
                        hud_off += (size_t)r;
                        hud_buf[hud_off] = '\0';
                        if (strstr(hud_buf, "CANCELLED") != NULL) {
                            cancelled = 1;
                        }
                        if (strstr(hud_buf, "CONFIRMED") != NULL && opts.need_enter && !enter_ok) {
                            enter_ok = 1;
                            pam_dbg(&opts, "Enter step confirmed via HUD");
                        }
                        hud_off = 0;
                    } else if (r < 0 && errno == EINTR) {
                        continue;
                    } else if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                        break;
                    } else {
                        hud_gone = 1;
                        break;
                    }
                }
            } else if (hre & (POLLHUP | POLLERR)) {
                hud_gone = 1;
            }
            if (hud_gone) {
                close(hud_fd);
                hud_fd = -1;
                if (opts.need_enter && !enter_ok) cancelled = 1;
            }
            if (cancelled) continue;
        }

        /* fastfaced socket. */
        if (sock_idx >= 0 && fds[sock_idx].revents != 0) {
            short re = fds[sock_idx].revents;
            if (sock_state == FF_SOCK_CONNECTING) {
                int so_err = 0;
                socklen_t slen = sizeof(so_err);
                if ((re & (POLLERR | POLLHUP)) ||
                    getsockopt(sock_fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) != 0 ||
                    so_err != 0) {
                    pam_dbg(&opts, "async connect failed: %d", so_err);
                    close(sock_fd);
                    sock_fd = -1;
                    sock_state = FF_SOCK_DONE;
                } else {
                    sock_state = FF_SOCK_WRITING;
                }
            }

            if (sock_fd >= 0 && sock_state == FF_SOCK_WRITING) {
                const uint8_t *p = (const uint8_t *)&req;
                while (req_off < sizeof(req)) {
                    /* A daemon that has just left must not end the host (sudo) with SIGPIPE. */
                    ssize_t w = send(sock_fd, p + req_off, sizeof(req) - req_off, MSG_NOSIGNAL);
                    if (w > 0) {
                        req_off += (size_t)w;
                    } else if (w < 0 && errno == EINTR) {
                        continue;
                    } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                        break;
                    } else {
                        pam_dbg(&opts, "socket write failed: %s", strerror(errno));
                        close(sock_fd);
                        sock_fd = -1;
                        sock_state = FF_SOCK_DONE;
                        break;
                    }
                }
                if (sock_fd >= 0 && req_off == sizeof(req)) {
                    sock_state = FF_SOCK_READING;
                }
            }

            /* The daemon may send progress messages (face recognised) before the final
             * answer, so keep reading whole responses until a final one arrives. */
            while (sock_fd >= 0 && sock_state == FF_SOCK_READING &&
                   (re & (POLLIN | POLLHUP | POLLERR))) {
                uint8_t *p = (uint8_t *)&resp;
                int would_block = 0;
                while (resp_off < sizeof(resp)) {
                    ssize_t r = read(sock_fd, p + resp_off, sizeof(resp) - resp_off);
                    if (r > 0) {
                        resp_off += (size_t)r;
                    } else if (r < 0 && errno == EINTR) {
                        continue;
                    } else if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                        would_block = 1;
                        break;
                    } else {
                        close(sock_fd);
                        sock_fd = -1;
                        sock_state = FF_SOCK_DONE;
                        break;
                    }
                }
                if (sock_fd < 0 || would_block || resp_off < sizeof(resp)) break;
                resp_off = 0;

                int trusted = daemon_peer_trusted(sock_fd);
                int valid = trusted && resp.magic == FF_PROTO_MAGIC && resp.version == FF_PROTO_VERSION;
                if (!trusted) pam_dbg(&opts, "ignoring response from untrusted socket peer");

                if (valid && resp.status == FF_RESP_PROGRESS) {
                    if (resp.flags & (FF_RESP_FLAG_HAND_WAIT | FF_RESP_FLAG_HAND_LOWER | FF_RESP_FLAG_HAND_RAISE)) {
                        if (opts.need_hand) {
                            hud_printf(hud_fd, resp.flags & FF_RESP_FLAG_HAND_WAIT ? "HINT wait" :
                                               resp.flags & FF_RESP_FLAG_HAND_LOWER ? "HINT lower" : "HINT raise");
                            if (resp.flags & FF_RESP_FLAG_HAND_RAISE) hand_sent = 0; /* one shown before no longer counts */
                        }
                        continue;
                    }
                    if (resp.flags & FF_RESP_FLAG_HAND_SEEN) {
                        /* Shown as done; it only counts with the daemon's final answer. */
                        if (opts.need_hand && !hand_sent) { hud_printf(hud_fd, "STEP hand"); hand_sent = 1; }
                        continue;
                    }
                    if (!face_ok) {
                        face_ok = 1;
                        if (!face_sent) { hud_printf(hud_fd, "STEP face"); face_sent = 1; }
                        pam_dbg(&opts, "face recognised; waiting for next step");
                    }
                    continue;
                }

                close(sock_fd);
                sock_fd = -1;
                sock_state = FF_SOCK_DONE;

                if (valid && resp.status == FF_RESP_OK) {
                    pam_dbg(&opts, "face verified (%ums sim=%.3f live=%.3f)",
                            resp.latency_ms, resp.identity_score, resp.live_score);
                    face_ok = 1;
                    if (!face_sent) { hud_printf(hud_fd, "STEP face"); face_sent = 1; }
                    if (opts.need_hand) {
                        hand_ok = 1;
                        if (!hand_sent) { hud_printf(hud_fd, "STEP hand"); hand_sent = 1; }
                    }
                } else {
                    if (!valid) resp.status = FF_RESP_ERROR;
                    pam_dbg(&opts, "face verification failed status=%u msg=%s",
                            resp.status, resp.message);
                    if (!reason) reason = fail_reason(&opts, &resp, face_ok);
                    if (valid && (resp.flags & FF_RESP_FLAG_LOCK_SESSION) != 0 &&
                        (resp.status == FF_RESP_SPOOF || resp.status == FF_RESP_NO_MATCH) &&
                        !cancelled) {
                        pam_dbg(&opts, "daemon requested session lock (status=%u)", resp.status);
                        lock_current_session(&opts);
                    }
                }
            }
        }

        /* fprintd-verify completion (via pidfd or fallback poll). */
        if (fprint_pid > 0 && (pid_idx < 0 || (fds[pid_idx].revents & (POLLIN | POLLHUP | POLLERR)))) {
            int fprint_ok = 0;
            if (reap_fprintd_nonblock(&fprint_pid, &fprint_pidfd, &fprint_ok)) {
                if (fprint_ok) {
                    pam_dbg(&opts, "fingerprint matched");
                    finger_ok = 1;
                    hud_printf(hud_fd, "STEP finger");
                } else if (fprint_retries < 3 && pam_now_ms() + 1000.0 < deadline) {
                    /* fprintd-verify makes a single attempt: restart it after a misread
                     * (like pam_fprintd's max-tries), or after an immediate exit when the
                     * sensor was still claimed. */
                    int quick = pam_now_ms() - fprint_started_ms < 1500.0;
                    fprint_retries++;
                    fprint_retry_at = pam_now_ms() + (quick ? 700.0 : 250.0);
                    pam_dbg(&opts, "fprintd-verify ended without match (%s); retry %d",
                            quick ? "claim race" : "no match", fprint_retries);
                } else {
                    pam_dbg(&opts, "fprintd-verify exited without match");
                    hud_printf(hud_fd, "LOST finger");
                    if (opts.need_finger && !reason) reason = "nofinger";
                }
            }
        }
    }

    if (sock_fd >= 0) close(sock_fd);
    kill_and_reap_fprintd(&fprint_pid, &fprint_pidfd);
    if (hud_fd >= 0) {
        if (cancelled) hud_printf(hud_fd, "DONE cancel");
        else hud_printf(hud_fd, "DONE fail %s", reason ? reason : "error");
        close(hud_fd);
    }
    explicit_bzero(resp.auth_token, sizeof(resp.auth_token));
    return PAM_IGNORE;
}

int pam_sm_setcred(pam_handle_t *pamh, int flags, int argc, const char **argv) {
    /*
     * pam_setcred() is only called after the whole auth stack succeeded. If that
     * success did not come from us (password, or fingerprint via another module),
     * a human just proved who they are: clear any biometric lockout for that user. If the
     * service asked nobody, e.g. sudo with NOPASSWD, nobody proved anything.
     */
    int action = flags & (PAM_ESTABLISH_CRED | PAM_REINITIALIZE_CRED | PAM_REFRESH_CRED);
    if (action == 0) return PAM_SUCCESS;

    const char *user = user_to_unlock(pamh);
    if (!user) return PAM_SUCCESS;

    struct ff_pam_opts opts;
    parse_opts(argc, argv, &opts);

    struct ff_request req;
    memset(&req, 0, sizeof(req));
    req.magic = FF_PROTO_MAGIC;
    req.version = FF_PROTO_VERSION;
    req.type = FF_REQ_RESET;
    memcpy(req.user, user, strlen(user) + 1);
    struct ff_response resp;
    memset(&resp, 0, sizeof(resp));
    if (simple_request(opts.socket_path, &req, &resp) == 0) {
        pam_dbg(&opts, "cleared biometric lockout after non-biometric auth (status=%u)", resp.status);
    }
    return PAM_SUCCESS;
}
