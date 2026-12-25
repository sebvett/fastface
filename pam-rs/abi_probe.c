/*
 * Run by build.rs: prints the constants and struct layouts the Rust module uses, taken from
 * the C headers, as Rust constants. src/proto.h so has one definition, and a field that is
 * renamed, removed or resized breaks the build here or in src/proto.rs.
 */
#define _GNU_SOURCE
#include "../src/proto.h"
#include "../src/enhanced.h"

#if defined(__has_include) && __has_include(<security/pam_modules.h>)
#include <security/pam_modules.h>
#else
#include "../third_party/pam_abi.h"
#endif

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <syslog.h>
#include <unistd.h>

/* The prototypes src/sys.rs declares, again in C: the compiler rejects any that differ. */
_Static_assert(sizeof(int) == 4 && sizeof(pid_t) == 4 && sizeof(uid_t) == 4 && sizeof(socklen_t) == 4 &&
               sizeof(short) == 2 && sizeof(nfds_t) == sizeof(size_t) && sizeof(ssize_t) == sizeof(size_t),
               "types assumed by src/sys.rs");
_Static_assert((pid_t)-1 < 0 && (uid_t)-1 > 0, "signedness assumed by src/sys.rs");
extern char *getenv(const char *);
extern int socket(int, int, int);
extern ssize_t send(int, const void *, size_t, int);
extern int getsockopt(int, int, int, void *, socklen_t *);
extern int getpwnam_r(const char *, struct passwd *, char *, size_t, struct passwd **);
extern int poll(struct pollfd *, nfds_t, int);
extern pid_t fork(void);
extern pid_t getppid(void);
extern int execve(const char *, char *const *, char *const *);
extern void _exit(int);
extern int prctl(int, ...);
extern int setpgid(pid_t, pid_t);
extern int open(const char *, int, ...);
extern int dup2(int, int);
extern int close(int);
extern int kill(pid_t, int);
extern pid_t waitpid(pid_t, int *, int);
extern long syscall(long, ...);
extern void syslog(int, const char *, ...);
extern void explicit_bzero(void *, size_t);
extern char *strdup(const char *);
extern void free(void *);
extern int __xpg_strerror_r(int, char *, size_t);
extern int pam_get_user(pam_handle_t *, const char **, const char *);
extern int pam_get_item(const pam_handle_t *, int, const void **);
extern int pam_set_item(pam_handle_t *, int, const void *);
extern int pam_set_data(pam_handle_t *, const char *, void *, void (*)(pam_handle_t *, void *, int));
extern int pam_get_data(const pam_handle_t *, const char *, const void **);

#define NUM(type, name, value) printf("pub const %s: %s = %lld;\n", name, type, (long long)(value))
#define INT(name) NUM("i32", #name, name)
#define U32(name) NUM("u32", #name, name)
#define U16(name) NUM("u16", #name, name)
#define SIZE(name) NUM("usize", #name, name)
#define STR(name) printf("pub const %s: &[u8] = b\"%s\\0\";\n", #name, name)
/* Offset and size of one field. */
#define FIELD(prefix, type, field) do { \
        NUM("usize", prefix "_" #field "_AT", offsetof(struct type, field)); \
        NUM("usize", prefix "_" #field "_LEN", sizeof(((struct type *)0)->field)); \
    } while (0)

int main(void) {
    U32(FF_PROTO_MAGIC);
    U16(FF_PROTO_VERSION);
    STR(FF_DEFAULT_SOCKET);
    STR(FF_DAEMON_USER_NAME);
    SIZE(FF_USER_MAX);
    INT(FF_ENH_MIN_TIMEOUT_MS);
    U16(FF_REQ_VERIFY);
    U16(FF_REQ_RESET);
    U16(FF_RESP_OK);
    U16(FF_RESP_NO_MATCH);
    U16(FF_RESP_SPOOF);
    U16(FF_RESP_NO_FACE);
    U16(FF_RESP_NOT_ENROLLED);
    U16(FF_RESP_TIMEOUT);
    U16(FF_RESP_ERROR);
    U16(FF_RESP_LOCKED_OUT);
    U16(FF_RESP_PROGRESS);
    U32(FF_FLAG_SSH_BYPASS);
    U32(FF_FLAG_REQUEST_TOKEN);
    U32(FF_FLAG_GESTURE_CONFIRM);
    U32(FF_FLAG_HEAD_TURN);
    U32(FF_RESP_FLAG_LOCK_SESSION);
    U32(FF_RESP_FLAG_HAND_SEEN);
    U32(FF_RESP_FLAG_HAND_WAIT);
    U32(FF_RESP_FLAG_HAND_LOWER);
    U32(FF_RESP_FLAG_HAND_RAISE);

    NUM("usize", "REQ_LEN", sizeof(struct ff_request));
    FIELD("REQ", ff_request, magic);
    FIELD("REQ", ff_request, version);
    FIELD("REQ", ff_request, type);
    FIELD("REQ", ff_request, flags);
    FIELD("REQ", ff_request, timeout_ms);
    FIELD("REQ", ff_request, user);
    NUM("usize", "RESP_LEN", sizeof(struct ff_response));
    FIELD("RESP", ff_response, magic);
    FIELD("RESP", ff_response, version);
    FIELD("RESP", ff_response, status);
    FIELD("RESP", ff_response, flags);
    FIELD("RESP", ff_response, latency_ms);
    FIELD("RESP", ff_response, identity_score);
    FIELD("RESP", ff_response, live_score);
    FIELD("RESP", ff_response, message);
    FIELD("RESP", ff_response, auth_token);

    NUM("usize", "SOCKADDR_UN_LEN", sizeof(struct sockaddr_un));
    FIELD("SOCKADDR_UN", sockaddr_un, sun_family);
    FIELD("SOCKADDR_UN", sockaddr_un, sun_path);
    NUM("usize", "PASSWD_LEN", sizeof(struct passwd));
    FIELD("PASSWD", passwd, pw_uid);
    NUM("usize", "UCRED_LEN", sizeof(struct ucred));
    FIELD("UCRED", ucred, uid);
    NUM("usize", "POLLFD_LEN", sizeof(struct pollfd));
    FIELD("POLLFD", pollfd, fd);
    FIELD("POLLFD", pollfd, events);
    FIELD("POLLFD", pollfd, revents);

    INT(AF_UNIX);
    INT(SOCK_STREAM);
    INT(SOCK_NONBLOCK);
    INT(SOCK_CLOEXEC);
    INT(SOL_SOCKET);
    INT(SO_PEERCRED);
    INT(MSG_NOSIGNAL);
    NUM("i16", "POLLIN", POLLIN);
    NUM("i16", "POLLOUT", POLLOUT);
    NUM("i16", "POLLERR", POLLERR);
    NUM("i16", "POLLHUP", POLLHUP);
    INT(O_RDWR);
    INT(PR_SET_PDEATHSIG);
    INT(SIGKILL);
    INT(WNOHANG);
    INT(EINPROGRESS);
    INT(LOG_AUTHPRIV);
    INT(LOG_DEBUG);
    INT(LOG_ERR);
    NUM("std::ffi::c_long", "SYS_pidfd_open", SYS_pidfd_open);

    INT(PAM_SUCCESS);
    INT(PAM_IGNORE);
    INT(PAM_ESTABLISH_CRED);
    INT(PAM_REINITIALIZE_CRED);
    INT(PAM_REFRESH_CRED);
    INT(PAM_SERVICE);
    INT(PAM_USER);
    INT(PAM_TTY);
    INT(PAM_RHOST);
    INT(PAM_AUTHTOK);
    return 0;
}
