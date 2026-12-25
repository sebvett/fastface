/*
 * Runs the C and the Rust PAM module side by side against a fake daemon, HUD, fprintd-verify,
 * loginctl and PAM handle, and compares everything they do: return codes, bytes sent, log text,
 * items set, children started, time taken and what they leave behind in the host process.
 *
 * Only for a throwaway container (see run.sh): it uses the real paths /run/fastface,
 * /run/user/<uid> and /usr/bin/fprintd-verify.
 *
 * One program, several roles: the driver, the host process that loads a module, and (by the name
 * it is called) the fake fprintd-verify and loginctl.
 */
#define _GNU_SOURCE
#include "../../src/proto.h"

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <link.h>
#include <poll.h>
#include <pthread.h>
#include <pwd.h>
#include <security/pam_modules.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DIR_    "/tmp/ff"
#define LOG_MAX 60000

extern char **environ;

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec * 1e-6;
}

static void nap(double ms) {
    struct timespec ts = { (time_t)(ms / 1000), (long)(ms * 1e6) % 1000000000 };
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {}
}

static void addf(char *log, const char *fmt, ...) {
    size_t n = strlen(log);
    va_list ap;
    va_start(ap, fmt);
    if (n < LOG_MAX - 1) vsnprintf(log + n, LOG_MAX - n, fmt, ap);
    va_end(ap);
}

/* Bytes as text on one line. */
static void add_bytes(char *log, const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (p[i] == '\n') addf(log, "\\n\n    ");
        else if (p[i] < 0x20 || p[i] >= 0x7f) addf(log, "\\%02x", p[i]);
        else addf(log, "%c", p[i]);
    }
}

/* ---- What one run looks like ------------------------------------------------------------ */

struct scenario {
    const char *name;
    const char *opts;      /* module options, by spaces; "@" is the worker's own socket */
    const char *daemon;    /* what the daemon does, one connection after another by '|'; NULL: none */
    const char *hud;       /* what the HUD does; NULL: none */
    const char *finger;    /* what fprintd-verify does, one attempt after another by '|' */
    const char *user;      /* NULL: the worker's user; "!": lookup fails; "0": NULL name */
    const char *service, *tty, *rhost, *env;
    const char *peer;      /* who the daemon runs as: root, fastface or other */
    const char *fault;     /* what goes wrong in the host, see fault() */
    const char *calls;     /* a: authenticate, u: the service changes the user to root, c: setcred, r/f: its other flags, d: delete */
    int expect;            /* return code of the first call, or -1 */
    const char *known;     /* why the two are meant to differ, or "may: " and why they can */
    int cmdline;           /* 0: plain; otherwise a seed for arguments, <0 for long ones */
};

struct shared {
    struct scenario s;     /* pointers stay valid only in the driver */
    char opts[512], user[256], service[128], tty[64], rhost[64], env[128], fault[64], calls[16];
    int has_service, has_tty, has_rhost, user_mode;
    int rust;
    char module[256];
    /* results */
    int loaded, rc[16], n_rc, module_mallocs;
    double ms;
    char events[LOG_MAX], left[LOG_MAX], daemon[LOG_MAX], hud[LOG_MAX];
};

static struct shared *g;

static const char TOKEN[] = "\x0b\x0f\x0b\x1a\x0d\x16\x75\x0c\x17\x13\x1d\x16\x75\x68\x69\x6a"; /* xor 0x5f */

static void token(char *out) {
    for (size_t i = 0; i < sizeof(TOKEN) - 1; i++) out[i] = TOKEN[i] ^ 0x5f;
}

/* ---- Fake libpam, syslog and failing system calls (host process) -------------------------- */

static int g_in_module, g_rand = 1, g_count[8];
static uintptr_t g_lo, g_hi;
static _Thread_local struct { char name[64]; void *data; void (*cleanup)(pam_handle_t *, void *, int); } g_kept[4];

static int fault(const char *name) {
    return g && g_in_module && strstr(g->fault, name) != NULL;
}

int pam_get_item(const pam_handle_t *h, int type, const void **item) {
    (void)h;
    *item = NULL;
    if (type == PAM_SERVICE && g->has_service) *item = g->service;
    if (type == PAM_TTY && g->has_tty) *item = g->tty;
    if (type == PAM_RHOST && g->has_rhost) *item = g->rhost;
    if (type == PAM_USER && g->user_mode == 0) *item = g->user;
    if (type == PAM_USER && g->user_mode == 1) return PAM_SYSTEM_ERR;
    return PAM_SUCCESS;
}

int pam_get_user(pam_handle_t *h, const char **user, const char *prompt) {
    (void)h;
    addf(g->events, "pam_get_user prompt=%s\n", prompt ? prompt : "(null)");
    *user = g->user_mode == 0 ? g->user : NULL;
    return g->user_mode == 1 ? PAM_USER_UNKNOWN : PAM_SUCCESS;
}

int pam_set_item(pam_handle_t *h, int type, const void *item) {
    (void)h;
    unsigned sum = 5381;
    for (const char *p = item; *p; p++) sum = sum * 33 + (unsigned char)*p;
    addf(g->events, "pam_set_item %d len=%zu sum=%08x\n", type, strlen(item), sum);
    return PAM_SUCCESS;
}

int pam_set_data(pam_handle_t *h, const char *name, void *data, void (*cleanup)(pam_handle_t *, void *, int)) {
    (void)h;
    int i = 0;
    while (i < 3 && g_kept[i].name[0] && strcmp(g_kept[i].name, name) != 0) i++;
    if (g_kept[i].cleanup) g_kept[i].cleanup(h, g_kept[i].data, PAM_SUCCESS);
    snprintf(g_kept[i].name, sizeof(g_kept[i].name), "%s", name);
    g_kept[i].data = data;
    g_kept[i].cleanup = cleanup;
    addf(g->events, "pam_set_data %s data=%d cleanup=%d\n", name, data != NULL, cleanup != NULL);
    return PAM_SUCCESS;
}

int pam_get_data(const pam_handle_t *h, const char *name, const void **data) {
    (void)h;
    addf(g->events, "pam_get_data %s\n", name);
    for (int i = 0; i < 4; i++) {
        if (g_kept[i].name[0] && strcmp(name, g_kept[i].name) == 0) { *data = g_kept[i].data; return PAM_SUCCESS; }
    }
    return PAM_NO_MODULE_DATA;
}

static void log_line(int prio, const char *fmt, va_list ap) {
    char line[1024];
    vsnprintf(line, sizeof(line), fmt, ap);
    /* Numbers that differ from run to run. */
    char *p = strstr(line, "verify pid=");
    if (p) {
        int none = strstr(p, "pidfd=-1") != NULL;
        strcpy(p, none ? "verify pid=N pidfd=-1" : "verify pid=N pidfd=N");
    }
    addf(g->events, "syslog %d ", prio);
    add_bytes(g->events, (const uint8_t *)line, strlen(line));
    addf(g->events, "\n");
}

void syslog(int prio, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    log_line(prio, fmt, ap);
    va_end(ap);
}

void __syslog_chk(int prio, int flag, const char *fmt, ...) {
    (void)flag;
    va_list ap;
    va_start(ap, fmt);
    log_line(prio, fmt, ap);
    va_end(ap);
}

#define NEXT(name) static __typeof__(&name) next; if (!next) next = (__typeof__(&name))dlsym(RTLD_NEXT, #name)

#ifndef FOR_VALGRIND
extern void *__libc_malloc(size_t);
void *malloc(size_t n) {
    uintptr_t from = (uintptr_t)__builtin_return_address(0);
    if (g_in_module && from >= g_lo && from < g_hi) g->module_mallocs++;
    return __libc_malloc(n);
}
#endif

pid_t fork(void) {
    NEXT(fork);
    if (fault("nofork")) { errno = EAGAIN; return -1; }
    if (fault("refork") && g_count[0]++ > 0) { errno = EAGAIN; return -1; }
    return next();
}

int execve(const char *path, char *const argv[], char *const envp[]) {
    NEXT(execve);
    if (fault("noexec")) { errno = ENOENT; return -1; }
    return next(path, argv, envp);
}

int socket(int d, int t, int p) {
    NEXT(socket);
    if (fault("nosocket")) { errno = EMFILE; return -1; }
    return next(d, t, p);
}

int poll(struct pollfd *f, nfds_t n, int ms) {
    NEXT(poll);
    if (fault("pollerr")) { errno = ENOMEM; return -1; }
    if (fault("eintr") && (g_count[1]++ & 1)) { errno = EINTR; return -1; }
    if (fault("slowpoll") && g_count[1]++ == 0) nap(120);
    return next(f, n, ms);
}

int getpwnam_r(const char *u, struct passwd *p, char *b, size_t n, struct passwd **r) {
    NEXT(getpwnam_r);
    if (fault("nopasswd")) { *r = NULL; return ERANGE; }
    return next(u, p, b, n, r);
}

int getsockopt(int fd, int level, int name, void *v, socklen_t *l) {
    NEXT(getsockopt);
    if (fault("nopeer") && name == SO_PEERCRED) { errno = EINVAL; return -1; }
    return next(fd, level, name, v, l);
}

long syscall(long nr, ...) {
    va_list ap;
    va_start(ap, nr);
    long a = va_arg(ap, long), b = va_arg(ap, long);
    va_end(ap);
    if (nr != SYS_pidfd_open || fault("nopidfd")) { errno = ENOSYS; return -1; }
    static long (*next)(long, ...);
    if (!next) next = (long (*)(long, ...))dlsym(RTLD_NEXT, "syscall");
    return next(nr, a, b);
}

/* Pieces of 1 to 97 bytes, with interruptions between them. */
static int shorten(size_t *n) {
    if (!fault("shortio")) return 0;
    g_rand = (int)((unsigned)g_rand * 1103515245u + 12345u);
    unsigned r = (unsigned)g_rand >> 16;
    if (r % 5 == 0) { errno = EINTR; return 1; }
    if (*n > 1 + r % 97) *n = 1 + r % 97;
    return 0;
}

ssize_t read(int fd, void *b, size_t n) { NEXT(read); return shorten(&n) ? -1 : next(fd, b, n); }
ssize_t recv(int fd, void *b, size_t n, int f) { NEXT(recv); return shorten(&n) ? -1 : next(fd, b, n, f); }
ssize_t write(int fd, const void *b, size_t n) { NEXT(write); return shorten(&n) ? -1 : next(fd, b, n); }
ssize_t send(int fd, const void *b, size_t n, int f) { NEXT(send); return shorten(&n) ? -1 : next(fd, b, n, f); }

/* ---- The host process --------------------------------------------------------------------- */

static void describe_process(char *out, int with_fds) {
    char buf[512];
    *out = 0;
    for (int fd = 0; with_fds && fd < 256; fd++) {
        char p[64];
        snprintf(p, sizeof(p), "/proc/self/fd/%d", fd);
        ssize_t n = readlink(p, buf, sizeof(buf) - 1);
        if (n > 0) addf(out, "fd %d %.*s\n", fd, (int)n, buf);
    }
    for (int s = 1; s < 65; s++) {
        struct sigaction sa;
        if (sigaction(s, NULL, &sa) == 0 && (sa.sa_handler != SIG_DFL || sa.sa_flags)) {
            addf(out, "signal %d %p %x\n", s, (void *)sa.sa_handler, sa.sa_flags);
        }
    }
    sigset_t set;
    sigprocmask(SIG_BLOCK, NULL, &set);
    for (int s = 1; s < 65; s++) if (sigismember(&set, s) == 1) addf(out, "blocked %d\n", s);
    mode_t m = umask(0);
    umask(m);
    addf(out, "umask %o cwd %s\n", m, getcwd(buf, sizeof(buf)));
    for (char **e = environ; *e; e++) addf(out, "env %s\n", *e);
}

/* Copies of the token in writable memory other than the shared page. */
static int count_token(void) {
    int found = 0;
#ifdef FOR_VALGRIND
    return 0; /* it would complain about every unused byte */
#endif
    FILE *f = fopen("/proc/self/maps", "r");
    char line[600];
    while (f && fgets(line, sizeof(line), f)) {
        unsigned long lo, hi;
        char perm[8];
        if (sscanf(line, "%lx-%lx %7s", &lo, &hi, perm) != 3 || perm[0] != 'r' || perm[1] != 'w' || perm[3] == 's') continue;
        for (const char *p = (const char *)lo; p + sizeof(TOKEN) <= (const char *)hi; p++) {
            size_t k = 0;
            while (k < sizeof(TOKEN) - 1 && p[k] == (TOKEN[k] ^ 0x5f)) k++;
            found += k == sizeof(TOKEN) - 1;
        }
    }
    if (f) fclose(f);
    return found;
}

static int find_module(struct dl_phdr_info *i, size_t sz, void *path) {
    (void)sz;
    if (!i->dlpi_name || strcmp(i->dlpi_name, path) != 0) return 0;
    g_lo = i->dlpi_addr;
    for (int k = 0; k < i->dlpi_phnum; k++) {
        uintptr_t end = i->dlpi_addr + i->dlpi_phdr[k].p_vaddr + i->dlpi_phdr[k].p_memsz;
        if (end > g_hi) g_hi = end;
    }
    return 1;
}

typedef int (*entry)(pam_handle_t *, int, int, const char **);

static int host(void) {
    int fd = atoi(getenv("FF_HOST"));
    g = mmap(NULL, sizeof(*g), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (g == MAP_FAILED) return 99;
    close(fd);
    unsetenv("FF_HOST");
    /* What the invoking user could try to hand to our children. */
    setenv("LD_PRELOAD_X", "evil", 1);
    setenv("DBUS_SYSTEM_BUS_ADDRESS", "unix:path=/tmp/evil", 1);
    setenv("RUST_BACKTRACE", "full", 1);
    if (g->env[0]) putenv(g->env);
    umask(027);
    if (strstr(g->fault, "sigmask")) {
        sigset_t s;
        sigemptyset(&s);
        sigaddset(&s, SIGUSR1);
        sigaddset(&s, SIGTERM);
        sigprocmask(SIG_BLOCK, &s, NULL);
    }
    if (strstr(g->fault, "igchld")) signal(SIGCHLD, SIG_IGN);
    dup2(open("/dev/null", O_RDWR), 0);
    int terminal = memfd_create("terminal", 0);
    dup2(terminal, 1);
    dup2(terminal, 2);

    const char *argv[64];
    int argc = 0;
    for (char *t = strtok(g->opts, " "); t && argc < 60; t = strtok(NULL, " ")) {
        argv[argc++] = strcmp(t, "NULL") == 0 ? NULL : t;
    }

    void *so = dlopen(g->module, RTLD_NOW);
    if (!so) { addf(g->events, "%s\n", dlerror()); return 98; }
    dl_iterate_phdr(find_module, g->module);
    entry auth = (entry)dlsym(so, "pam_sm_authenticate"), cred = (entry)dlsym(so, "pam_sm_setcred");
    g->loaded = 1;
    static char before[LOG_MAX], after[LOG_MAX];
    describe_process(before, 1);
    double t0 = now_ms();
    for (const char *c = g->calls; *c; c++) {
        pam_handle_t *h = (pam_handle_t *)0x10; /* only our own functions see it */
        int rc;
        if (*c == 'u') { snprintf(g->user, sizeof(g->user), "root"); g->user_mode = 0; continue; } /* as sudo does */
        g_in_module = 1;
        if (*c == 'a') rc = auth(h, 0, argc, argv);
        else rc = cred(h, *c == 'c' ? PAM_ESTABLISH_CRED | PAM_SILENT : *c == 'r' ? PAM_REINITIALIZE_CRED
                          : *c == 'f' ? PAM_REFRESH_CRED : PAM_DELETE_CRED, argc, argv);
        g_in_module = 0;
        g->rc[g->n_rc++] = rc;
    }
    g->ms = now_ms() - t0;
    for (int i = 0; i < 4; i++) if (g_kept[i].cleanup) g_kept[i].cleanup((pam_handle_t *)0x10, g_kept[i].data, PAM_SUCCESS); /* pam_end */
    int copies = count_token();
    describe_process(after, 1);
    if (strcmp(before, after) != 0) addf(g->left, "CHANGED host state from\n%sto\n%s", before, after);
    if (copies) addf(g->left, "TOKEN left in memory %d times\n", copies);
    if (waitpid(-1, NULL, WNOHANG) != -1 || errno != ECHILD) addf(g->left, "CHILD not reaped\n");
    int threads = 0;
    char p[600];
    DIR *tasks = opendir("/proc/self/task");
    for (struct dirent *e; tasks && (e = readdir(tasks));) threads += e->d_name[0] != '.';
    if (tasks) closedir(tasks);
    if (threads != 1) addf(g->left, "THREADS %d\n", threads);
    if (lseek(terminal, 0, SEEK_END) != 0) addf(g->left, "WROTE to the terminal\n");
    dlclose(so);
    FILE *f = fopen("/proc/self/maps", "r");
    while (f && fgets(p, sizeof(p), f)) if (strstr(p, "pam_fastface")) { addf(g->left, "STILL loaded\n"); break; }
    if (f) fclose(f);
    return 0;
}

/* ---- Fake fprintd-verify and loginctl ------------------------------------------------------- */

static int stub(const char *role, int argc, char **argv) {
    char path[300], text[LOG_MAX] = "";
    addf(text, "%s:", role);
    for (int i = 0; i < argc; i++) addf(text, " [%s]", argv[i]);
    int sig = 0;
    prctl(PR_GET_PDEATHSIG, &sig);
    addf(text, " leads=%d deathsig=%d\n", getpgrp() == getpid(), sig);
    describe_process(text + strlen(text), 1);
    int finger = strcmp(role, "fprintd-verify") == 0;
    if (finger) snprintf(path, sizeof(path), DIR_ "/finger-%s", argc > 2 ? argv[2] : "none");
    else snprintf(path, sizeof(path), DIR_ "/lock-%d", getppid());
    int fd = open(path, O_RDWR | O_CREAT, 0600);
    char script[512] = "";
    ssize_t n = pread(fd, script, sizeof(script) - 1, 0);
    script[n > 0 ? n : 0] = 0;
    if (!finger) { (void)!write(fd, text, strlen(text)); return 0; }
    /* First line: the attempts left. The log follows in another file. */
    char *rest = strchr(script, '|');
    char mine[512];
    snprintf(mine, sizeof(mine), "%.*s", rest ? (int)(rest - script) : (int)strlen(script), script);
    (void)!ftruncate(fd, 0);
    (void)!pwrite(fd, rest ? rest + 1 : "", rest ? strlen(rest + 1) : 0, 0);
    close(fd);
    strcat(path, ".log");
    fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0600);
    (void)!write(fd, text, strlen(text));
    close(fd);
    int code = 1;
    for (char *t = strtok(mine, " "); t; t = strtok(NULL, " ")) {
        if (strcmp(t, "hang") == 0) nap(60000);
        else if (strcmp(t, "sig") == 0) kill(getpid(), SIGKILL);
        else if (t[0] == '=') code = atoi(t + 1);
        else nap(atof(t));
    }
    return code;
}

/* ---- Fake daemon and HUD ---------------------------------------------------------------------- */

static int listen_at(const char *path) {
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    snprintf(a.sun_path, sizeof(a.sun_path), "%s", path);
    unlink(path);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(fd, 8) != 0) {
        perror(path);
        _exit(1);
    }
    return fd;
}

static const char *const STATUS[] = { "ok", "nomatch", "spoof", "noface", "notenrolled", "timeout", "busy",
                                      "denied", "error", "cancelled", "locked", "p" };

static void put_all(int fd, const uint8_t *p, size_t n) {
    while (n > 0) {
        ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
        if (w <= 0) return;
        p += w;
        n -= (size_t)w;
    }
}

static void play_daemon(int fd, char *script) {
    size_t cut = 0;
    int bad = 0, split = 0;
    uint8_t buf[4096];
    for (char *save, *t = strtok_r(script, " ", &save); t; t = strtok_r(NULL, " ", &save)) {
        if (t[0] >= '0' && t[0] <= '9') { nap(atof(t)); continue; }
        if (strcmp(t, "r") == 0) {
            size_t got = 0;
            struct pollfd pf = { fd, POLLIN, 0 };
            while (got < sizeof(struct ff_request) && poll(&pf, 1, 3000) > 0) {
                ssize_t r = read(fd, buf + got, sizeof(buf) - got);
                if (r <= 0) break;
                got += (size_t)r;
            }
            addf(g->daemon, "request %zu bytes: ", got);
            add_bytes(g->daemon, buf, got);
            addf(g->daemon, "\n");
            continue;
        }
        if (strncmp(t, "cut:", 4) == 0) { cut = (size_t)atoi(t + 4); continue; }
        if (strcmp(t, "badmagic") == 0) { bad = 1; continue; }
        if (strcmp(t, "badver") == 0) { bad = 2; continue; }
        if (strcmp(t, "openmsg") == 0) { bad = 3; continue; }
        if (strcmp(t, "nan") == 0) { bad = 4; continue; }
        if (strcmp(t, "split") == 0) { split = 1; continue; }
        if (strncmp(t, "junk:", 5) == 0) {
            size_t n = (size_t)atoi(t + 5);
            for (size_t i = 0; i < sizeof(buf); i++) buf[i] = i % 100 ? (uint8_t)(i * 7 + 13) : 0; /* the message ends */
            for (; n > 0; n -= n < sizeof(buf) ? n : sizeof(buf)) put_all(fd, buf, n < sizeof(buf) ? n : sizeof(buf));
            continue;
        }
        if (strcmp(t, "close") == 0) { close(fd); return; }
        struct ff_response r;
        memset(&r, 0, sizeof(r));
        r.magic = bad == 1 ? 0x12345678 : FF_PROTO_MAGIC;
        r.version = bad == 2 ? 2 : FF_PROTO_VERSION;
        r.latency_ms = 412;
        r.identity_score = bad == 4 ? -__builtin_nanf("") : 0.0625f;
        r.live_score = bad == 4 ? __builtin_inff() : 0.8765f;
        snprintf(r.message, sizeof(r.message), "said %.40s", t);
        char word[64];
        snprintf(word, sizeof(word), "%s", t);
        char *mark = word + strcspn(word, "!+*");
        for (char *m = mark; *m; m++) {
            if (*m == '!') r.flags |= FF_RESP_FLAG_LOCK_SESSION;
            if (*m == '+') token(r.auth_token);
            if (*m == '*') memset(r.auth_token, 'q', sizeof(r.auth_token));
        }
        *mark = 0;
        if (bad == 3) { memset(r.message, 'm', sizeof(r.message)); token(r.auth_token); }
        r.status = 77;
        for (size_t i = 0; i < 12; i++) if (strcmp(word, STATUS[i]) == 0) r.status = (uint16_t)i;
        if (strcmp(word, "h") == 0) { r.status = FF_RESP_PROGRESS; r.flags |= FF_RESP_FLAG_HAND_SEEN; }
        if (strcmp(word, "hwait") == 0) { r.status = FF_RESP_PROGRESS; r.flags |= FF_RESP_FLAG_HAND_WAIT; }
        if (strcmp(word, "hlower") == 0) { r.status = FF_RESP_PROGRESS; r.flags |= FF_RESP_FLAG_HAND_LOWER; }
        if (strcmp(word, "hraise") == 0) { r.status = FF_RESP_PROGRESS; r.flags |= FF_RESP_FLAG_HAND_RAISE; }
        size_t n = cut ? cut : sizeof(r);
        if (split) {
            put_all(fd, (uint8_t *)&r, 5);
            nap(8);
            put_all(fd, (uint8_t *)&r + 5, 700);
            nap(8);
            put_all(fd, (uint8_t *)&r + 705, n - 705);
        } else {
            put_all(fd, (uint8_t *)&r, n);
        }
        cut = 0;
        bad = split = 0;
    }
    /* Until the module hangs up. */
    while (read(fd, buf, sizeof(buf)) > 0) addf(g->daemon, "more bytes\n");
    close(fd);
}

static pid_t start_daemon(const struct scenario *s, const char *path) {
    if (!s->daemon) { unlink(path); return -1; }
    int ready[2];
    (void)!pipe(ready);
    pid_t pid = fork();
    if (pid) { char c; close(ready[1]); (void)!read(ready[0], &c, 1); close(ready[0]); return pid; }
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    signal(SIGPIPE, SIG_IGN);
    const char *who = s->peer ? s->peer : "root";
    struct passwd *pw = getpwnam(who);
    unlink(path);
    if (pw && setresuid(pw->pw_uid, pw->pw_uid, pw->pw_uid) != 0) _exit(1);
    umask(0);
    int l = listen_at(path);
    char script[2048];
    snprintf(script, sizeof(script), "%s", s->daemon);
    (void)!write(ready[1], "", 1);
    char *conn = script;
    while (conn) {
        char *next = strchr(conn, '|');
        if (next) *next++ = 0;
        int fd = accept4(l, NULL, NULL, SOCK_CLOEXEC);
        if (fd < 0) _exit(1);
        addf(g->daemon, "connection\n");
        play_daemon(fd, conn);
        conn = next;
    }
    for (;;) { /* one more than expected is a difference */
        int fd = accept(l, NULL, NULL);
        addf(g->daemon, "EXTRA connection\n");
        close(fd);
    }
}

static void hud_drain(int fd, int ms) {
    uint8_t buf[8192];
    struct pollfd pf = { fd, POLLIN, 0 };
    while (poll(&pf, 1, ms) > 0) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n <= 0) { addf(g->hud, "(hung up)\n"); close(fd); _exit(0); }
        add_bytes(g->hud, buf, (size_t)n);
        if (ms > 0) ms = 1;
    }
}

static pid_t start_hud(const struct scenario *s, const char *path) {
    unlink(path);
    if (!s->hud) return -1;
    int l = listen_at(path);
    if (strcmp(s->hud, "refuse") == 0) { close(l); return -1; }
    pid_t pid = fork();
    if (pid) { close(l); return pid; }
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    signal(SIGPIPE, SIG_IGN);
    int fd = accept(l, NULL, NULL);
    char script[512];
    snprintf(script, sizeof(script), "%s", s->hud);
    for (char *save, *t = strtok_r(script, " ", &save); t; t = strtok_r(NULL, " ", &save)) {
        const char *say = NULL;
        size_t n = 0;
        if (t[0] >= '0' && t[0] <= '9') nap(atof(t));
        else if (strcmp(t, "w") == 0) hud_drain(fd, 5000);
        else if (strcmp(t, "close") == 0) { hud_drain(fd, 0); close(fd); addf(g->hud, "(closed)\n"); _exit(0); }
        else if (strcmp(t, "C") == 0) say = "CONFIRMED\n";
        else if (strcmp(t, "X") == 0) say = "CANCELLED\n";
        else if (strcmp(t, "CX") == 0) say = "CONFIRMED\nCANCELLED\n";
        else if (strcmp(t, "junk") == 0) say = "CONFIRM CANCEL confirmed hello\n";
        else if (strcmp(t, "half") == 0) { put_all(fd, (const uint8_t *)"CONFI", 5); nap(15); say = "RMED\n"; }
        else if (strcmp(t, "nul") == 0) { say = "x\0CONFIRMED\nCANCELLED\n"; n = 22; }
        else if (strcmp(t, "flood") == 0) {
            uint8_t b[4096];
            memset(b, 'f', sizeof(b));
            double end = now_ms() + 3000;
            while (now_ms() < end && send(fd, b, sizeof(b), MSG_NOSIGNAL) > 0) {}
        }
        if (say) put_all(fd, (const uint8_t *)say, n ? n : strlen(say));
    }
    for (;;) hud_drain(fd, 20000);
}

/* ---- Driver ------------------------------------------------------------------------------------ */

static char g_so[2][256];
static int g_worker;

static void stop(pid_t pid) {
    if (pid > 0) { kill(pid, SIGKILL); waitpid(pid, NULL, 0); }
}

static void copy(char *dst, size_t sz, const char *src) { snprintf(dst, sz, "%s", src ? src : ""); }

/* Arguments the HUD has to show: any bytes. */
static char **make_args(int seed) {
    static char store[300000];
    static char *argv[70];
    int n = 0;
    argv[n++] = "sudo";
    if (seed == 0) { argv[n++] = "ls"; argv[n] = NULL; return argv; }
    unsigned r = (unsigned)abs(seed) * 2654435761u;
    size_t at = 0;
    if (seed < 0) { /* long ones */
        size_t lens[] = { 4030, 4041, 4042, 4043, 4044, 5000, 16377, 16378, 16379, 20000, 120000 };
        size_t len = lens[(size_t)(-seed - 1) / 3 % 11];
        memset(store, 'a', len);
        store[len] = 0;
        if ((-seed - 1) % 3 == 1) store[0] = ' ';
        argv[n++] = store;
        if ((-seed - 1) % 3 == 2) argv[n++] = "rm";
        argv[n] = NULL;
        return argv;
    }
    int count = 1 + (int)(r >> 8) % 6;
    for (int i = 0; i < count; i++) {
        argv[n++] = store + at;
        r = r * 1103515245u + 12345u;
        int len = (int)(r >> 16) % 60, kind = (int)(r >> 24) % 3;
        for (int k = 0; k < len; k++) {
            r = r * 1103515245u + 12345u;
            unsigned c = r >> 16;
            store[at++] = kind == 0 ? (char)(1 + c % 255) : kind == 1 ? " '\"\\\n$a;~"[c % 10] ? " '\"\\\n$a;~"[c % 9] : 'x'
                                                                     : (char)('a' + c % 26);
        }
        store[at++] = 0;
    }
    argv[n] = NULL;
    return argv;
}

static void read_log(char *out, const char *path) {
    int fd = open(path, O_RDONLY);
    size_t n = strlen(out);
    if (fd >= 0) {
        ssize_t r = read(fd, out + n, LOG_MAX - 1 - n);
        out[n + (size_t)(r > 0 ? r : 0)] = 0;
        close(fd);
    }
    unlink(path);
}

struct result {
    char text[LOG_MAX * 2];
    double ms;
    int rc, mallocs;
};

static void run_one(const struct scenario *s, int rust, struct result *out) {
    int mem = memfd_create("ff", 0);
    (void)!ftruncate(mem, sizeof(*g));
    if (g) munmap(g, sizeof(*g));
    g = mmap(NULL, sizeof(*g), PROT_READ | PROT_WRITE, MAP_SHARED, mem, 0);
    char me[32], sock[64], hud_path[108], finger[300], log[320];
    snprintf(me, sizeof(me), "w%d", g_worker);
    snprintf(sock, sizeof(sock), DIR_ "/%d.sock", g_worker);
    int by_default = strstr(s->opts, "@") == NULL && strstr(s->opts, "socket=") == NULL;
    const char *d_path = by_default ? FF_DEFAULT_SOCKET : sock;

    char *o = g->opts;
    for (const char *p = s->opts; *p; p++) {
        if (*p == '@') o += sprintf(o, "socket=%s", sock);
        else *o++ = *p;
    }
    g->user_mode = !s->user ? 0 : strcmp(s->user, "!") == 0 ? 1 : strcmp(s->user, "0") == 0 ? 2 : 0;
    copy(g->user, sizeof(g->user), s->user ? s->user : me);
    copy(g->service, sizeof(g->service), s->service ? s->service : "sudo");
    g->has_service = !s->service || strcmp(s->service, "0") != 0;
    copy(g->tty, sizeof(g->tty), s->tty);
    g->has_tty = s->tty != NULL;
    copy(g->rhost, sizeof(g->rhost), s->rhost);
    g->has_rhost = s->rhost != NULL;
    copy(g->env, sizeof(g->env), s->env);
    copy(g->fault, sizeof(g->fault), s->fault ? s->fault : "-");
    copy(g->calls, sizeof(g->calls), s->calls ? s->calls : "a");
    copy(g->module, sizeof(g->module), g_so[rust]);
    snprintf(finger, sizeof(finger), DIR_ "/finger-%s", g->user);
    snprintf(log, sizeof(log), "%s.log", finger);
    unlink(log);
    if (strlen(g->user) < 200 && !strchr(g->user, '/')) {
        int fd = open(finger, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (s->finger) (void)!write(fd, s->finger, strlen(s->finger));
        close(fd);
    }
    snprintf(hud_path, sizeof(hud_path), "/run/user/%d/fastface-hud.sock", 2000 + g_worker);

    pid_t d = start_daemon(s, d_path), h = start_hud(s, hud_path);
    pid_t pid = fork();
    if (pid == 0) {
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        char var[32];
        snprintf(var, sizeof(var), "FF_HOST=%d", mem);
        char *env[] = { var, "HOME=/root", NULL };
        char **args = make_args(s->cmdline);
        const char *under = getenv("FF_VALGRIND"); /* a pam_diff built for it */
        if (under) {
            const char *v[80] = { "valgrind", "-q", "--error-exitcode=77", "--track-fds=no", under };
            for (int i = 1; args[i] && i < 70; i++) v[i + 4] = args[i];
            execve("/usr/bin/valgrind", (char *const *)v, env);
        }
        execve("/proc/self/exe", args, env);
        _exit(97);
    }
    int st = 0, hung = 1;
    for (double end = now_ms() + 15000; now_ms() < end;) {
        if (waitpid(pid, &st, WNOHANG) == pid) { hung = 0; break; }
        nap(0.5);
    }
    if (hung) { kill(pid, SIGKILL); waitpid(pid, &st, 0); }
    if (h > 0) { /* let it read the last line */
        for (int i = 0; i < 100 && waitpid(h, NULL, WNOHANG) == 0; i++) nap(1);
    }
    stop(h);
    stop(d);

    out->text[0] = 0;
    out->ms = g->ms;
    out->mallocs = g->module_mallocs;
    out->rc = g->n_rc ? g->rc[0] : -1;
    if (hung) addf(out->text, "HUNG\n");
    else if (WIFSIGNALED(st)) addf(out->text, "KILLED by signal %d\n", WTERMSIG(st));
    else if (WEXITSTATUS(st)) addf(out->text, "host failed %d\n", WEXITSTATUS(st));
    for (int i = 0; i < g->n_rc; i++) addf(out->text, "returned %d\n", g->rc[i]);
    addf(out->text, "%s%s-- daemon\n%s-- hud\n%s\n-- children\n", g->events, g->left, g->daemon, g->hud);
    char children[LOG_MAX] = "";
    read_log(children, log);
    char lock[64];
    snprintf(lock, sizeof(lock), DIR_ "/lock-%d", pid);
    read_log(children, lock);
    addf(out->text, "%s", children);
    close(mem);
}

static void show(const struct scenario *s, const struct result *r) {
    printf("  opts=%s\n  daemon=%s\n  hud=%s\n  finger=%s\n  fault=%s calls=%s cmdline=%d\n", s->opts, s->daemon ? s->daemon : "-",
           s->hud ? s->hud : "-", s->finger ? s->finger : "-", s->fault ? s->fault : "-", s->calls ? s->calls : "a", s->cmdline);
    printf("  ---- C (%.0f ms)\n%s\n  ---- Rust (%.0f ms)\n%s\n", r[0].ms, r[0].text, r[1].ms, r[1].text);
}

static const char *const LEFTOVERS[] = { "CHANGED", "TOKEN left", "CHILD not", "THREADS", "WROTE", "STILL loaded", "HUNG", "KILLED", "host failed" };

struct tally { int done, unstable, bad, known, mallocs; double ms[2]; };

/* Same text, and the same time up to scheduling noise. */
static void compare(const struct scenario *s, struct tally *t) {
    static struct result r[2];
    int tries = 0, same;
    do {
        run_one(s, 0, &r[0]);
        run_one(s, 1, &r[1]);
        double d = r[0].ms - r[1].ms;
        same = strcmp(r[0].text, r[1].text) == 0 && ((d < 45 && d > -45) || getenv("FF_VALGRIND"));
    } while (!same && !s->known && !getenv("FF_VALGRIND") && ++tries < 4);
    const char *wrong = NULL;
    for (size_t i = 0; i < sizeof(LEFTOVERS) / sizeof(*LEFTOVERS); i++) {
        if (!strstr(r[1].text, LEFTOVERS[i])) continue;
        /* Waiting for Enter has no end in either. */
        if (strcmp(LEFTOVERS[i], "HUNG") != 0 || !strstr(r[0].text, "HUNG")) wrong = LEFTOVERS[i];
    }
    /* Under valgrind the module can be so slow that the two halves arrive as one. */
    int halves = getenv("FF_VALGRIND") && s->hud && strstr(s->hud, "half");
    if (s->expect >= 0 && r[1].rc != s->expect && !halves) wrong = "unexpected return code";
    /* Under valgrind everything is slow, so events come in another order. */
    if (!same && !s->known && !getenv("FF_VALGRIND")) wrong = "C and Rust differ";
    if (same && s->known && !getenv("FF_VALGRIND") && strncmp(s->known, "may: ", 5) != 0) wrong = "expected C and Rust to differ";
    t->done++;
    t->mallocs += r[1].mallocs;
    t->ms[0] += r[0].ms;
    t->ms[1] += r[1].ms;
    if (wrong) {
        t->bad++;
        printf("[FAIL] %s: %s\n", s->name, wrong);
        show(s, r);
    } else if (s->known) {
        t->known++;
        printf("[PASS] %s: differs as intended: %s\n", s->name, s->known);
    } else {
        if (tries) { t->unstable++; printf("[note] %s: same on try %d (opts=%s daemon=%s hud=%s finger=%s)\n", s->name, tries + 1,
                                           s->opts, s->daemon ? s->daemon : "-", s->hud ? s->hud : "-", s->finger ? s->finger : "-"); }
        if (s->name[0] != '~') printf("[PASS] %s\n", s->name);
    }
    if (!wrong && getenv("FF_SHOW")) show(s, r);
    fflush(stdout);
}

#include "scenarios.h"

static unsigned g_seed;
static int rnd(int n) {
    g_seed = g_seed * 1103515245u + 12345u;
    return (int)((g_seed >> 16) % (unsigned)n);
}

/* Any mix of options, answers, key presses and fingerprints. Times are apart from each other so
 * that the order of events is the same for both modules. */
static void random_scenario(struct scenario *s, char *store, unsigned seed) {
    static const char *const say[] = { "ok", "ok+", "p", "h", "nomatch", "spoof", "noface", "notenrolled", "timeout", "busy", "denied",
        "error", "cancelled", "locked", "p+", "h+", "p", "spoof!", "nomatch!", "noface!", "ok!", "other", "badmagic ok+", "badver ok",
        "cut:400 ok", "junk:900", "split ok", "split p", "nan ok", "ok*", "close" };
    static const char *const press[] = { "C", "X", "CX", "junk", "half", "nul", "close", "C", "C" };
    static const char *const extra[] = { "kwallet_hook", "no_ssh_bypass", "confirm", "gesture_confirm", "race_fprintd", "no_hud",
        "timeout=300", "timeout=1", "bogus", "NULL" };
    static const char *const faults[] = { "-", "-", "-", "eintr", "shortio", "nopidfd", "sigmask", "igchld", "nopeer", "noexec", "nofork" };
    g_seed = seed * 2654435761u + 99;
    memset(s, 0, sizeof(*s));
    char *opts = store, *daemon = store + 512, *hud = store + 1024, *finger = store + 1536;
    strcpy(opts, "@ debug timeout=200");
    if (rnd(5)) {
        strcat(opts, " factors=face");
        if (rnd(3) == 0) strcat(opts, ",enter");
        if (rnd(3) == 0) strcat(opts, ",hand");
        if (rnd(3) == 0) strcat(opts, ",finger");
        if (rnd(9) == 0) strcat(opts, ",turn");
        if (rnd(9) == 0) strcat(opts, ",x");
    }
    for (int n = rnd(3); n > 0; n--) { strcat(opts, " "); strcat(opts, extra[rnd(10)]); }
    strcpy(daemon, "r");
    for (int n = rnd(4); n >= 0; n--) sprintf(daemon + strlen(daemon), " %d %s", 60 * rnd(2) + 30, say[rnd(31)]);
    if (strstr(opts, "turn")) strcat(daemon, " 30 close"); /* or it takes 8 seconds */
    strcpy(hud, "w");
    for (int n = rnd(3); n > 0; n--) sprintf(hud + strlen(hud), " %d %s", 60 * rnd(3) + 50, press[rnd(9)]);
    strcat(hud, " 900 close"); /* or it may wait for Enter for ever */
    finger[0] = 0;
    for (int n = rnd(3); n >= 0; n--) sprintf(finger + strlen(finger), "%s%d =%d", finger[0] ? "|" : "", 60 * rnd(3) + 10, rnd(3) == 0);
    s->name = "~random";
    s->opts = opts;
    s->daemon = rnd(12) ? daemon : NULL;
    s->hud = rnd(5) ? hud : NULL;
    s->finger = finger;
    s->peer = rnd(8) == 0 ? "other" : rnd(2) ? "root" : "fastface";
    s->fault = faults[rnd(11)];
    s->calls = rnd(3) ? "a" : "ac";
    if (strcmp(s->calls, "ac") == 0 && s->daemon) strcat(daemon, "|r ok");
    s->cmdline = rnd(3) ? 0 : 1 + rnd(100000);
    s->expect = -1;
}

/* A daemon that answers every connection alike, for the tests with the real libpam. */
static int serve(const char *path, const char *script) {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_IGN);
    umask(0);
    int l = listen_at(path);
    for (;;) {
        int fd = accept4(l, NULL, NULL, SOCK_CLOEXEC);
        if (fork() == 0) {
            char copy_[2048];
            copy(copy_, sizeof(copy_), script);
            play_daemon(fd, copy_);
            _exit(0);
        }
        close(fd);
    }
}

static entry g_auth;

static void *many_times(void *failed) {
    const char *args[] = { "socket=" DIR_ "/threads.sock", "factors=finger" };
    for (int i = 0; i < 40; i++) {
        /* With and without a child process. */
        if (g_auth((pam_handle_t *)0x10, 0, 1 + (i % 8 == 0), args) != PAM_SUCCESS) __atomic_add_fetch((int *)failed, 1, __ATOMIC_SEQ_CST);
    }
    return NULL;
}

static long resident_kb(void) {
    long all, res = 0;
    FILE *f = fopen("/proc/self/statm", "r");
    if (f && fscanf(f, "%ld %ld", &all, &res) != 2) res = 0;
    if (f) fclose(f);
    return res * 4;
}

/* The lock screen authenticates in threads, and hosts load and unload the module again and
 * again: 8 threads with small stacks at once, 100 times over. */
static int threads(const char *so) {
    g = mmap(NULL, sizeof(*g), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    copy(g->user, sizeof(g->user), "w0");
    pid_t d = fork();
    if (d == 0) return serve(DIR_ "/threads.sock", "r ok");
    nap(100);
    int failed = 0;
    long before = 0;
    for (int round = 0; round < 100; round++) {
        void *m = dlopen(so, RTLD_NOW);
        g_auth = (entry)dlsym(m, "pam_sm_authenticate");
        pthread_t t[8];
        pthread_attr_t a;
        pthread_attr_init(&a);
        pthread_attr_setstacksize(&a, 128 * 1024);
        for (int i = 0; i < 8; i++) pthread_create(&t[i], &a, many_times, &failed);
        for (int i = 0; i < 8; i++) pthread_join(t[i], NULL);
        dlclose(m);
        if (dlopen(so, RTLD_NOW | RTLD_NOLOAD)) { printf("still loaded\n"); failed++; }
        if (round == 20) before = resident_kb();
    }
    long grown = resident_kb() - before;
    kill(d, SIGKILL);
    int fds = 0;
    for (int i = 3; i < 256; i++) fds += fcntl(i, F_GETFD) != -1;
    printf("[%s] threads, %s: %d of 32000 failed, %ld kB more after 80 more loads, %d descriptors open\n",
           failed || grown > 500 || fds ? "FAIL" : "PASS", so, failed, grown, fds);
    return failed || grown > 500 || fds;
}

static int by_size(const void *a, const void *b) {
    double d = *(const double *)a - *(const double *)b;
    return (d > 0) - (d < 0);
}

/* Time to load each module and to authenticate against a daemon that answers at once, in a new
 * process each time, by turns. Unlike a real host this one has no libpam loaded beforehand, so
 * load it first. */
static int speed(const char *c, const char *rust) {
    enum { N = 1500 };
    static const char *const what[] = { "load", "first authenticate", "second authenticate", "unload", "load, not in cache" };
    double *ms = mmap(NULL, sizeof(double) * 2 * 5 * N, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    g = mmap(NULL, sizeof(*g), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    const char *so[] = { c, rust }, *args[] = { "socket=" DIR_ "/speed.sock" };
    copy(g->user, sizeof(g->user), "w0");
    copy(g->service, sizeof(g->service), "sudo");
    g->has_service = 1;
    pid_t d = fork();
    if (d == 0) return serve(DIR_ "/speed.sock", "r ok");
    nap(100);
    dlopen("libpam.so.0", RTLD_NOW);
    for (int i = 0; i < 2 * N; i++) {
        double *out = ms + (i & 1) * 5 * N + i / 2;
        pid_t pid = fork();
        if (pid == 0) {
            double t[5];
            t[0] = now_ms();
            void *m = dlopen(so[i & 1], RTLD_NOW);
            entry auth = (entry)dlsym(m, "pam_sm_authenticate");
            t[1] = now_ms();
            int rc = auth((pam_handle_t *)0x10, 0, 1, args);
            t[2] = now_ms();
            rc |= auth((pam_handle_t *)0x10, 0, 1, args);
            t[3] = now_ms();
            dlclose(m);
            t[4] = now_ms();
            for (int k = 0; k < 4; k++) out[k * N] = t[k + 1] - t[k];
            _exit(rc);
        }
        int st;
        waitpid(pid, &st, 0);
        if (st) { printf("speed: failed %x\n", st); return 1; }
    }
    int cold = 60;
    for (int i = 0; i < 2 * cold; i++) {
        int fd = open(so[i & 1], O_RDONLY);
        fsync(fd);
        posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
        close(fd);
        pid_t pid = fork();
        if (pid == 0) {
            double t = now_ms();
            void *m = dlopen(so[i & 1], RTLD_NOW);
            ms[(i & 1) * 5 * N + 4 * N + i / 2] = now_ms() - t;
            _exit(m == NULL);
        }
        waitpid(pid, NULL, 0);
    }
    for (int k = 0; k < 5; k++) {
        printf("%-22s", what[k]);
        for (int m = 0; m < 2; m++) {
            double *v = ms + m * 5 * N + k * N;
            int n = k == 4 ? cold : N;
            qsort(v, (size_t)n, sizeof(*v), by_size);
            printf("  %s median %4.0f us, 95%% under %4.0f us", m ? "Rust" : "C", v[n / 2] * 1e3, v[n * 95 / 100] * 1e3);
        }
        printf("\n");
    }
    kill(d, SIGKILL);
    return 0;
}

int main(int argc, char **argv) {
    const char *role = strrchr(argv[0], '/');
    role = role ? role + 1 : argv[0];
    if (getenv("FF_HOST")) return host();
    if (strcmp(role, "fprintd-verify") == 0 || strcmp(role, "loginctl") == 0) return stub(role, argc, argv);
    if (argc == 4 && strcmp(argv[1], "serve") == 0) {
        g = mmap(NULL, sizeof(*g), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
        return serve(argv[2], argv[3]);
    }
    if (argc == 4 && strcmp(argv[1], "speed") == 0) return speed(argv[2], argv[3]);
    if (argc == 3 && strcmp(argv[1], "threads") == 0) return threads(argv[2]);
    if (argc < 5) {
        fprintf(stderr, "usage: %s <c module> <rust module> table|steps|random|panic <workers> [seed count]\n", argv[0]);
        return 2;
    }
    copy(g_so[0], sizeof(g_so[0]), argv[1]);
    copy(g_so[1], sizeof(g_so[1]), argv[2]);
    int workers = atoi(argv[4]);
    unsigned seed = argc > 5 ? (unsigned)atoi(argv[5]) : 1;
    int count = argc > 6 ? atoi(argv[6]) : 100;
    struct tally *sum = mmap(NULL, sizeof(*sum) * 16, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    setvbuf(stdout, NULL, _IOLBF, 0);
    for (g_worker = 0; g_worker < workers; g_worker++) {
        if (fork() != 0) continue;
        struct tally *t = &sum[g_worker];
        if (strcmp(argv[3], "random") == 0) {
            for (int i = g_worker; i < count; i += workers) {
                static char store[2048];
                struct scenario s;
                random_scenario(&s, store, seed + (unsigned)i);
                compare(&s, t);
            }
        } else if (strcmp(argv[3], "panic") == 0) {
            if (g_worker == 0) for (size_t i = 0; i < sizeof(PANICS) / sizeof(*PANICS); i++) compare(&PANICS[i], t);
        } else if (strcmp(argv[3], "steps") == 0) {
            all_steps(workers, t);
        } else {
            for (int i = g_worker; i < (int)(sizeof(TABLE) / sizeof(*TABLE)); i += workers) {
                if (argc > 5 && !strstr(TABLE[i].name, argv[5])) continue;
                compare(&TABLE[i], t);
            }
        }
        _exit(0);
    }
    int st, crashed = 0;
    while (wait(&st) > 0) crashed |= st;
    struct tally all = { 0 };
    for (int i = 0; i < workers; i++) {
        all.done += sum[i].done;
        all.bad += sum[i].bad;
        all.unstable += sum[i].unstable;
        all.known += sum[i].known;
        all.mallocs += sum[i].mallocs;
        all.ms[0] += sum[i].ms[0];
        all.ms[1] += sum[i].ms[1];
    }
    printf("%s: %d runs of each module, %d failed, %d differ as intended, %d the same only on a later try; "
           "allocations by the Rust module: %d; time in the module: C %.0f ms, Rust %.0f ms\n",
           argv[3], all.done, all.bad, all.known, all.unstable, all.mallocs, all.ms[0], all.ms[1]);
    return all.bad || crashed || !all.done;
}
