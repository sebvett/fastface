#define _GNU_SOURCE

#include "cam_ring.h"
#include "face_pipe.h"
#include "gesture.h"
#include "liveness.h"
#include "proto.h"
#include "tpm_seal.h"
#include "v4l2_discover.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <math.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

#define FF_DEFAULT_THREADS      4
#define FF_DEFAULT_TIMEOUT_MS   2500u
#define FF_MAX_TIMEOUT_MS       60000u
#define FF_ENROLL_TIMEOUT_MS    5000u
#define FF_ENROLL_TARGET_FRAMES 6
#define FF_ENROLL_MAX_SIM       0.96f
#define FF_ENROLL_FORCE_MS      800.0
#define FF_DET_SCORE_VERIFY     0.60f
#define FF_DET_SCORE_ENROLL     0.70f
#define FF_ENROLL_MIN_BOX       60.0f
#define FF_COOLDOWN_FAILS       3u
#define FF_COOLDOWN_MS          1000.0
#define FF_COOLDOWN_SLOTS       64
/* Consecutive failed matches (wrong face or spoof) before face auth is disabled for
 * that user until a password/fingerprint login succeeds (reported by pam_sm_setcred). */
#define FF_LOCKOUT_MATCH_FAILS  5u
#define FF_CONFIG_FLAGS_MASK    (FF_FLAG_ALLOW_DARK_IR | FF_FLAG_RACE_FPRINTD | FF_FLAG_SSH_BYPASS | \
                                 FF_FLAG_LOCK_ON_SPOOF | FF_FLAG_LOCK_ON_IMPOSTOR)
#define FF_IMPOSTOR_LOCK_SIM    0.25f
#define FF_LOCK_WARMUP_MS       500.0
#define FF_LOCK_SPOOF_FRAMES    10u
#define FF_LOCK_IMPOSTOR_FRAMES 15u
#define FF_LOCK_IMPOSTOR_FAILS  2u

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
    int         threads;
    int         rec_swap_rb;
    int         tpm_seal;
    double      dark_thresh;
    float       sim_thresh;
    float       sim_thresh_ir;
};

struct ff_cooldown_entry {
    char     user[FF_USER_MAX];
    uint32_t consec_fails;
    uint32_t match_fails;
    int      locked_out;
    double   cooldown_until_ms;
    double   last_touch_ms;
};

struct ff_daemon {
    struct ff_daemon_cfg     cfg;
    struct ff_face_pipe     *pipe;
    uint32_t                 config_flags;
    char                     rgb_path[FF_PATH_MAX];
    char                     ir_path[FF_PATH_MAX];
    int                      has_cal;
    struct ff_parallax_cal   cal;
    struct ff_cooldown_entry cooldown[FF_COOLDOWN_SLOTS];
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

static void refresh_cameras(struct ff_daemon *d, int force_discover) {
    if (d->cfg.ir_override && d->cfg.ir_override[0]) {
        copy_str(d->ir_path, sizeof(d->ir_path), d->cfg.ir_override);
    }
    if (d->cfg.rgb_override && d->cfg.rgb_override[0]) {
        copy_str(d->rgb_path, sizeof(d->rgb_path), d->cfg.rgb_override);
    }

    int need_ir = !(d->cfg.ir_override && d->cfg.ir_override[0]);
    int need_rgb = !(d->cfg.rgb_override && d->cfg.rgb_override[0]);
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

static int start_cameras_with_heal(struct ff_daemon *d, struct ff_cam_ring *ring) {
    if (!d->ir_path[0]) {
        refresh_cameras(d, 1);
    }
    if (d->ir_path[0]) {
        const char *rgb = d->rgb_path[0] ? d->rgb_path : NULL;
        if (ff_cam_ring_start(ring, rgb, d->ir_path, d->cfg.dark_thresh) == 0) {
            return 0;
        }
    }
    /* Re-discover once to self-heal hotplug / /dev/video* renumbering. */
    log_msg("camera open failed; attempting rediscovery");
    refresh_cameras(d, 1);
    if (!d->ir_path[0]) return -1;
    const char *rgb = d->rgb_path[0] ? d->rgb_path : NULL;
    return ff_cam_ring_start(ring, rgb, d->ir_path, d->cfg.dark_thresh);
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

static struct ff_cooldown_entry *find_cooldown_entry(struct ff_daemon *d, const char *user) {
    for (int i = 0; i < FF_COOLDOWN_SLOTS; i++) {
        if (d->cooldown[i].user[0] != '\0' && strcmp(d->cooldown[i].user, user) == 0) {
            return &d->cooldown[i];
        }
    }
    return NULL;
}

/* Returns NULL only when every slot holds an active lockout (caller must fail closed). */
static struct ff_cooldown_entry *get_cooldown_entry(struct ff_daemon *d, const char *user,
                                                    double now_ms) {
    struct ff_cooldown_entry *e = find_cooldown_entry(d, user);
    if (e) {
        e->last_touch_ms = now_ms;
        return e;
    }
    int victim = -1;
    for (int i = 0; i < FF_COOLDOWN_SLOTS; i++) {
        if (d->cooldown[i].user[0] == '\0') {
            victim = i;
            break;
        }
        /* Never evict a locked-out user: otherwise touching enough other accounts
         * (e.g. via su) would silently clear someone else's lockout. */
        if (d->cooldown[i].locked_out) continue;
        if (victim < 0 || d->cooldown[i].last_touch_ms < d->cooldown[victim].last_touch_ms) {
            victim = i;
        }
    }
    if (victim < 0) return NULL;
    memset(&d->cooldown[victim], 0, sizeof(d->cooldown[victim]));
    copy_str(d->cooldown[victim].user, sizeof(d->cooldown[victim].user), user);
    d->cooldown[victim].last_touch_ms = now_ms;
    return &d->cooldown[victim];
}

static void clear_lockout(struct ff_daemon *d, const char *user) {
    struct ff_cooldown_entry *e = find_cooldown_entry(d, user);
    if (e) memset(e, 0, sizeof(*e));
}

static uint32_t record_verify_result(struct ff_daemon *d, const char *user,
                                     enum ff_resp_status status, double now_ms) {
    struct ff_cooldown_entry *e = get_cooldown_entry(d, user, now_ms);
    if (!e) return 0;
    if (status == FF_RESP_OK) {
        e->consec_fails = 0;
        e->match_fails = 0;
        e->cooldown_until_ms = 0.0;
    } else if (status == FF_RESP_NO_MATCH || status == FF_RESP_SPOOF ||
               status == FF_RESP_NO_FACE || status == FF_RESP_TIMEOUT) {
        e->consec_fails++;
        if (e->consec_fails >= FF_COOLDOWN_FAILS) {
            e->cooldown_until_ms = now_ms + FF_COOLDOWN_MS;
        }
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
        const struct ff_cooldown_entry *e = find_cooldown_entry((struct ff_daemon *)d, req->user);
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

static void handle_verify(struct ff_daemon *d, int client_fd,
                          const struct ff_request *req, struct ff_response *resp) {
    double t_start = ff_now_ms();
    int dry_run = (req->flags & FF_FLAG_DRY_RUN) != 0;
    int allow_dark_ir = ((d->config_flags | req->flags) & FF_FLAG_ALLOW_DARK_IR) != 0;
    int want_gesture = !dry_run && (req->flags & FF_FLAG_GESTURE_CONFIRM) != 0;
    if (want_gesture && !ff_face_pipe_has_palm(d->pipe)) {
        /* Fail closed: the caller asked for a raised hand and we cannot check for one. */
        resp->status = FF_RESP_ERROR;
        copy_str(resp->message, sizeof(resp->message), "gesture model unavailable");
        return;
    }

    uint32_t timeout_ms = req->timeout_ms ? req->timeout_ms : FF_DEFAULT_TIMEOUT_MS;
    if (timeout_ms > FF_MAX_TIMEOUT_MS) timeout_ms = FF_MAX_TIMEOUT_MS;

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
        struct ff_cooldown_entry *cd = get_cooldown_entry(d, req->user, t_start);
        const char *why = NULL;
        if (!cd || cd->locked_out) {
            resp->status = FF_RESP_LOCKED_OUT;
            why = "locked out: password required";
        } else if (t_start < cd->cooldown_until_ms) {
            resp->status = FF_RESP_BUSY;
            why = "cooldown active";
        }
        if (why) {
            copy_str(resp->message, sizeof(resp->message), why);
            explicit_bzero(tpl, sizeof(tpl[0]));
            free(tpl);
            return;
        }
    }

    ring = calloc(1, sizeof(*ring));
    fp = calloc(1, sizeof(*fp));
    if (!ring || !fp) {
        resp->status = FF_RESP_ERROR;
        copy_str(resp->message, sizeof(resp->message), "out of memory");
        free(fp);
        free(ring);
        free(tpl);
        return;
    }

    if (start_cameras_with_heal(d, ring) != 0) {
        resp->status = FF_RESP_ERROR;
        copy_str(resp->message, sizeof(resp->message), "failed to open cameras");
        free(fp);
        free(ring);
        free(tpl);
        return;
    }
    copy_str(resp->ir_path, sizeof(resp->ir_path), d->ir_path);
    copy_str(resp->rgb_path, sizeof(resp->rgb_path), d->rgb_path);

    struct ff_liveness_ctx live_ctx;
    ff_liveness_reset(&live_ctx);
    if (d->has_cal) {
        ff_liveness_set_calibration(&live_ctx, &d->cal);
    }

    uint8_t *crop_bgr = malloc(112 * 112 * 3);
    if (!crop_bgr) {
        ff_cam_ring_stop(ring);
        resp->status = FF_RESP_ERROR;
        copy_str(resp->message, sizeof(resp->message), "out of memory");
        free(fp);
        free(ring);
        free(tpl);
        return;
    }

    double deadline = t_start + (double)timeout_ms;
    int saw_face = 0;
    int matched = 0;
    int cancelled = 0;
    int eval_count = 0;
    float top1_sim = -1.0f;
    float top2_sim = -1.0f;
    float last_thresh = d->cfg.sim_thresh;
    float best_live = 0.0f;
    int blink_seen = 0;
    uint32_t last_used_ir_only = 0;
    uint32_t consec_hi_spoof = 0;
    uint32_t consec_impostor = 0;
    enum ff_spoof_reason last_reason = FF_SPOOF_INSUFFICIENT_DATA;
    struct ff_liveness_result last_lr;
    memset(&last_lr, 0, sizeof(last_lr));
    uint32_t reason_counts[8] = {0};

    struct ff_face_det ir_dets[FF_MAX_DETS];
    struct ff_face_det rgb_dets[FF_MAX_DETS];
    struct ff_palm_det palms[FF_MAX_PALMS];
    float emb[FF_EMB_DIM];
    float rgb_emb[FF_EMB_DIM];
    int face_verified = 0;
    struct ff_gesture_hold hold;
    ff_gesture_hold_reset(&hold);
    /* Per-verify gesture timing, logged once at the end: when the face was accepted,
     * when a raised hand was first counted, how often the hold restarted, and why
     * frames did not count. */
    struct {
        double face_ok_ms, first_raised_ms, last_hold_start_ms;
        unsigned frames, no_face, sim_low, src_rgb, src_ir, no_palm, rule_no, raised, restarts;
        unsigned ir_fallback, ir_fallback_hit;
    } gd = { -1.0, -1.0, -1.0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };

    while (!g_stop) {
        double now = ff_now_ms();
        if (now >= deadline) break;
        if (client_cancelled(client_fd)) {
            cancelled = 1;
            break;
        }

        int rem_ms = (int)(deadline - now);
        if (rem_ms > 100) rem_ms = 100;
        if (rem_ms < 1) rem_ms = 1;

        int pr = ff_cam_ring_pop(ring, fp, rem_ms);
        if (pr == 0) continue;
        if (pr < 0) break;
        if (!fp->has_ir) continue;

        int n_ir = ff_detect_grey(d->pipe, fp->ir, fp->ir_w, fp->ir_h, fp->ir_bytesperline,
                                  FF_DET_SCORE_VERIFY, ir_dets, FF_MAX_DETS);
        if (n_ir <= 0 && want_gesture) {
            int prev = hold.frames;
            (void)ff_gesture_hold_update(&hold, now, 0);
            gd.frames++;
            gd.no_face++;
            if (prev > 0 && hold.frames == 0) gd.restarts++;
        }
        if (n_ir <= 0) continue;

        ff_align_grey_112(fp->ir, fp->ir_w, fp->ir_h, fp->ir_bytesperline,
                          ir_dets[0].kps, crop_bgr);
        int dim = ff_rec_embed_112(d->pipe, crop_bgr, emb);
        if (dim <= 0) continue;

        saw_face = 1;
        resp->frames_used++;

        int use_rgb = (fp->has_rgb && fp->rgb_luma >= d->cfg.dark_thresh);
        int n_rgb = 0;
        if (use_rgb) {
            n_rgb = ff_detect_yuyv(d->pipe, fp->rgb, fp->rgb_w, fp->rgb_h, fp->rgb_bytesperline,
                                   FF_DET_SCORE_VERIFY, rgb_dets, FF_MAX_DETS);
        }

        struct ff_liveness_result lr;
        memset(&lr, 0, sizeof(lr));
        ff_liveness_update(&live_ctx, fp->ir_ktime_ms,
                           fp->ir, fp->ir_w, fp->ir_h, fp->ir_bytesperline, &ir_dets[0],
                           use_rgb,
                           use_rgb ? fp->rgb : NULL, fp->rgb_w, fp->rgb_h, fp->rgb_bytesperline,
                           (use_rgb && n_rgb > 0) ? &rgb_dets[0] : NULL,
                           &lr);

        if (lr.live_score > best_live) best_live = lr.live_score;
        if (lr.blink_seen) blink_seen = 1;
        last_reason = lr.reason;
        last_lr = lr;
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

        float sim = -1.0f;
        if (tpl->n_ir > 0) {
            sim = ff_templates_best_sim(tpl, 1, emb, dim);
        } else if (use_rgb && n_rgb > 0 && tpl->n_rgb > 0) {
            ff_align_yuyv_112(fp->rgb, fp->rgb_w, fp->rgb_h, fp->rgb_bytesperline,
                              rgb_dets[0].kps, crop_bgr);
            int rdim = ff_rec_embed_112(d->pipe, crop_bgr, rgb_emb);
            if (rdim > 0) {
                sim = ff_templates_best_sim(tpl, 0, rgb_emb, rdim);
            }
        }

        float thresh = use_rgb ? d->cfg.sim_thresh : d->cfg.sim_thresh_ir;
        last_thresh = thresh;

        /* Track sustained unknown face strictly inside dead-zone (< 0.25). */
        if (sim >= -0.99f && sim < FF_IMPOSTOR_LOCK_SIM) {
            consec_impostor++;
        } else {
            consec_impostor = 0;
        }

        if (sim > top1_sim) {
            top2_sim = top1_sim;
            top1_sim = sim;
        } else if (sim > top2_sim) {
            top2_sim = sim;
        }
        eval_count++;

        float eff_sim = (eval_count >= 2 && top2_sim >= -0.99f)
                            ? (0.5f * (top1_sim + top2_sim))
                            : top1_sim;
        resp->identity_score = eff_sim;
        resp->live_score = lr.live_score;
        resp->blink_seen = (uint32_t)blink_seen;
        resp->used_ir_only = last_used_ir_only;

        int face_ok_now = lr.ready_early_exit && eff_sim >= thresh && (use_rgb || allow_dark_ir);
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
            if (sim >= thresh) {
                int on_rgb = (use_rgb && n_rgb > 0);
                if (on_rgb) gd.src_rgb++; else gd.src_ir++;
                int n_palm = on_rgb
                    ? ff_detect_palm_yuyv(d->pipe, fp->rgb, fp->rgb_w, fp->rgb_h, fp->rgb_bytesperline,
                                          FF_GESTURE_PALM_SCORE, palms, FF_MAX_PALMS)
                    : ff_detect_palm_grey(d->pipe, fp->ir, fp->ir_w, fp->ir_h, fp->ir_bytesperline,
                                          FF_GESTURE_PALM_SCORE, palms, FF_MAX_PALMS);
                const struct ff_face_det *ref = on_rgb ? &rgb_dets[0] : &ir_dets[0];
                for (int k = 0; k < n_palm && !raised; k++) {
                    raised = ff_hand_raised_beside_face(ref, &palms[k]);
                }
                /* The RGB palm detector misses a raised hand in some frames (live: 25 of 45,
                 * mostly right after the cameras start), restarting the hold. When RGB found
                 * no palm at all, check the same frame on IR. A palm RGB saw and the rule
                 * rejected is never overridden. On recorded sessions this keeps 6/6 raises
                 * and 0/10 near-misses; no near-miss streak got longer (max 239 ms). */
                if (on_rgb && n_palm <= 0) {
                    gd.ir_fallback++;
                    n_palm = ff_detect_palm_grey(d->pipe, fp->ir, fp->ir_w, fp->ir_h, fp->ir_bytesperline,
                                                 FF_GESTURE_PALM_SCORE, palms, FF_MAX_PALMS);
                    for (int k = 0; k < n_palm && !raised; k++) {
                        raised = ff_hand_raised_beside_face(&ir_dets[0], &palms[k]);
                    }
                    if (raised) gd.ir_fallback_hit++;
                }
                if (n_palm <= 0) gd.no_palm++;
                else if (!raised) gd.rule_no++;
            }
            if (raised) {
                gd.raised++;
                if (gd.first_raised_ms < 0) gd.first_raised_ms = now - t_start;
            }
            int prev_hold = hold.frames;
            double prev_start = hold.start_ms;
            int held = ff_gesture_hold_update(&hold, now, raised);
            if (prev_hold > 0 && (hold.frames == 0 || hold.start_ms != prev_start)) gd.restarts++;
            if (hold.frames == 1 && raised) gd.last_hold_start_ms = now - t_start;
            if (!(face_verified && held)) continue;
            resp->status = FF_RESP_OK;
            copy_str(resp->message, sizeof(resp->message), "verified (raised hand)");
            matched = 1;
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

    /* Always power off cameras immediately upon leaving capture loop. */
    ff_cam_ring_stop(ring);

    resp->latency_ms = (uint32_t)(ff_now_ms() - t_start);
    resp->live_score = best_live;
    resp->blink_seen = (uint32_t)blink_seen;
    resp->used_ir_only = last_used_ir_only;

    if (cancelled || g_stop) {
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
        } else if (last_reason != FF_SPOOF_NONE &&
                   last_reason != FF_SPOOF_INSUFFICIENT_DATA &&
                   best_live < 0.5f) {
            resp->status = FF_RESP_SPOOF;
            copy_str(resp->message, sizeof(resp->message), ff_spoof_reason_str(last_reason));
        } else if (resp->identity_score < last_thresh) {
            resp->status = FF_RESP_NO_MATCH;
            copy_str(resp->message, sizeof(resp->message), "identity mismatch");
        } else {
            resp->status = FF_RESP_TIMEOUT;
            copy_str(resp->message, sizeof(resp->message), "verification timeout");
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
    if (want_gesture) {
        log_msg("verify gesture user=%s face_ok=%+.0fms first_hand=%+.0fms hold_start=%+.0fms done=%ums "
                "restarts=%u | frames=%u raised=%u no_face=%u sim_low=%u no_palm=%u rule_no=%u src_rgb=%u src_ir=%u "
                "ir_fallback=%u/%u",
                req->user[0] ? req->user : "-", gd.face_ok_ms, gd.first_raised_ms, gd.last_hold_start_ms,
                resp->latency_ms, gd.restarts, gd.frames, gd.raised, gd.no_face, gd.sim_low, gd.no_palm,
                gd.rule_no, gd.src_rgb, gd.src_ir, gd.ir_fallback_hit, gd.ir_fallback);
    }
    if (saw_face && (resp->status != FF_RESP_OK || resp->frames_used > 10u || resp->latency_ms > 1500u)) {
        log_msg("verify diag user=%s last_reason=%s ir_mean=%.1f ir_std=%.1f ir_lap=%.2f glare=%.2f spec=%.2f xspec=%.2f "
                "counts[none=%u low_ctr=%u scr=%u flat=%u frz=%u xmis=%u]",
                req->user[0] ? req->user : "-", ff_spoof_reason_str(last_reason),
                last_lr.ir_mean, last_lr.ir_contrast, last_lr.ir_texture,
                last_lr.ir_glare, last_lr.ir_spec_peak, last_lr.cross_spec,
                reason_counts[FF_SPOOF_NONE], reason_counts[FF_SPOOF_LOW_IR_CONTRAST],
                reason_counts[FF_SPOOF_SCREEN_ABSORB_IR], reason_counts[FF_SPOOF_FLAT_TEXTURE],
                reason_counts[FF_SPOOF_STATIC_FROZEN], reason_counts[FF_SPOOF_CROSS_SPEC_MISMATCH]);
    }

    free(crop_bgr);
    free(fp);
    free(ring);
    free(tpl);
}

static void handle_enroll(struct ff_daemon *d, int client_fd,
                          const struct ff_request *req, struct ff_response *resp) {
    double t_start = ff_now_ms();
    char tpl_path[FF_PATH_MAX];
    if (build_tpl_path(d, req->user, tpl_path, sizeof(tpl_path)) != 0) {
        resp->status = FF_RESP_DENIED;
        copy_str(resp->message, sizeof(resp->message), "invalid username");
        return;
    }

    uint32_t timeout_ms = req->timeout_ms ? req->timeout_ms : FF_ENROLL_TIMEOUT_MS;
    if (timeout_ms > FF_ENROLL_TIMEOUT_MS) timeout_ms = FF_ENROLL_TIMEOUT_MS;

    struct ff_template_store *tpl = calloc(1, sizeof(*tpl));
    struct ff_cam_ring *ring = calloc(1, sizeof(*ring));
    struct ff_frame_pair *fp = calloc(1, sizeof(*fp));
    uint8_t *crop_bgr = malloc(112 * 112 * 3);
    if (!tpl || !ring || !fp || !crop_bgr) {
        free(crop_bgr);
        free(fp);
        free(ring);
        free(tpl);
        resp->status = FF_RESP_ERROR;
        copy_str(resp->message, sizeof(resp->message), "out of memory");
        return;
    }

    tpl->emb_dim = (uint32_t)ff_face_pipe_emb_dim(d->pipe);

    if (start_cameras_with_heal(d, ring) != 0) {
        free(crop_bgr);
        free(fp);
        free(ring);
        free(tpl);
        resp->status = FF_RESP_ERROR;
        copy_str(resp->message, sizeof(resp->message), "failed to open cameras");
        return;
    }
    copy_str(resp->ir_path, sizeof(resp->ir_path), d->ir_path);
    copy_str(resp->rgb_path, sizeof(resp->rgb_path), d->rgb_path);

    double deadline = t_start + (double)timeout_ms;
    double last_accept_ms = t_start;
    int cancelled = 0;
    int seen_ir_frames = 0;
    struct ff_face_det ir_dets[FF_MAX_DETS];
    struct ff_face_det rgb_dets[FF_MAX_DETS];
    float emb[FF_EMB_DIM];
    float rgb_emb[FF_EMB_DIM];

    while (!g_stop && tpl->n_ir < FF_ENROLL_TARGET_FRAMES) {
        double now = ff_now_ms();
        if (now >= deadline) break;
        if (client_cancelled(client_fd)) {
            cancelled = 1;
            break;
        }

        int rem_ms = (int)(deadline - now);
        if (rem_ms > 100) rem_ms = 100;
        if (rem_ms < 1) rem_ms = 1;

        int pr = ff_cam_ring_pop(ring, fp, rem_ms);
        if (pr == 0) continue;
        if (pr < 0) break;
        if (!fp->has_ir) continue;
        seen_ir_frames++;
        /* Skip unsettled initial auto-exposure frames during enrollment. */
        if (seen_ir_frames <= 2 && fp->ir_luma < 35.0) continue;

        int n_ir = ff_detect_grey(d->pipe, fp->ir, fp->ir_w, fp->ir_h, fp->ir_bytesperline,
                                  FF_DET_SCORE_ENROLL, ir_dets, FF_MAX_DETS);
        if (n_ir <= 0) continue;
        if (ir_dets[0].w < FF_ENROLL_MIN_BOX || ir_dets[0].h < FF_ENROLL_MIN_BOX) continue;

        ff_align_grey_112(fp->ir, fp->ir_w, fp->ir_h, fp->ir_bytesperline,
                          ir_dets[0].kps, crop_bgr);
        int dim = ff_rec_embed_112(d->pipe, crop_bgr, emb);
        if (dim <= 0) continue;
        resp->frames_used++;

        /* Enforce pose/frame diversity unless waiting too long for a still user. */
        if (tpl->n_ir > 0 && (now - last_accept_ms) < FF_ENROLL_FORCE_MS) {
            float max_sim = ff_templates_best_sim(tpl, 1, emb, dim);
            if (max_sim > FF_ENROLL_MAX_SIM) continue;
        }

        if (ff_templates_add(tpl, 1, emb, dim) == 0) {
            last_accept_ms = now;
        }

        if (fp->has_rgb && fp->rgb_luma >= d->cfg.dark_thresh &&
            tpl->n_rgb < FF_ENROLL_TARGET_FRAMES) {
            int n_rgb = ff_detect_yuyv(d->pipe, fp->rgb, fp->rgb_w, fp->rgb_h, fp->rgb_bytesperline,
                                       FF_DET_SCORE_ENROLL, rgb_dets, FF_MAX_DETS);
            if (n_rgb > 0 && rgb_dets[0].w >= FF_ENROLL_MIN_BOX && rgb_dets[0].h >= FF_ENROLL_MIN_BOX) {
                ff_align_yuyv_112(fp->rgb, fp->rgb_w, fp->rgb_h, fp->rgb_bytesperline,
                                  rgb_dets[0].kps, crop_bgr);
                int rdim = ff_rec_embed_112(d->pipe, crop_bgr, rgb_emb);
                if (rdim > 0) {
                    (void)ff_templates_add(tpl, 0, rgb_emb, rdim);
                }
            }
        }
    }

    ff_cam_ring_stop(ring);
    resp->latency_ms = (uint32_t)(ff_now_ms() - t_start);

    if (cancelled || g_stop) {
        resp->status = FF_RESP_CANCELLED;
        copy_str(resp->message, sizeof(resp->message), "cancelled");
    } else if (tpl->n_ir == 0) {
        resp->status = FF_RESP_NO_FACE;
        copy_str(resp->message, sizeof(resp->message), "no usable face frames captured");
    } else {
        if (mkdir_p(d->cfg.store_dir, 0700) != 0) {
            resp->status = FF_RESP_ERROR;
            copy_str(resp->message, sizeof(resp->message), "failed to create store dir");
        } else if (ff_templates_save_sealed(d->cfg.store_dir, req->user, tpl, d->cfg.tpm_seal) != 0) {
            resp->status = FF_RESP_ERROR;
            copy_str(resp->message, sizeof(resp->message), "failed to save template");
        } else {
            resp->status = FF_RESP_OK;
            resp->enrolled_ir = tpl->n_ir;
            resp->enrolled_rgb = tpl->n_rgb;
            clear_lockout(d, req->user);
            copy_str(resp->message, sizeof(resp->message),
                     (d->cfg.tpm_seal && ff_tpm_available()) ? "enrolled (tpm2)" : "enrolled");
        }
    }

    log_msg("enroll user=%s status=%u (%s) latency=%ums ir=%u rgb=%u",
            req->user[0] ? req->user : "-", resp->status, resp->message,
            resp->latency_ms, resp->enrolled_ir, resp->enrolled_rgb);
    free(crop_bgr);
    free(fp);
    free(ring);
    free(tpl);
}

/*
 * Install a template set captured by `fastface setup` (run unprivileged, with live
 * preview). Only root may send this, i.e. fastface-enroll-helper after polkit has
 * re-authenticated the user, so it is equivalent to FF_REQ_ENROLL. Also reloads the
 * calibration file the helper has just written, and clears any lockout.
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
        for (uint32_t i = 0; !bad && i < st->n_ir; i++)
            for (uint32_t k = 0; !bad && k < st->emb_dim; k++) bad = !isfinite(st->ir[i][k]);
        for (uint32_t i = 0; !bad && i < st->n_rgb; i++)
            for (uint32_t k = 0; !bad && k < st->emb_dim; k++) bad = !isfinite(st->rgb[i][k]);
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
        if (d->cfg.cal_path && ff_parallax_load(d->cfg.cal_path, &d->cal) == 0) {
            d->has_cal = 1;
        }
        copy_str(resp->message, sizeof(resp->message), sealed ? "face set up (tpm2)" : "face set up");
    }
    log_msg("install user=%s status=%u ir=%u rgb=%u calibration=%s", req->user, resp->status,
            st->n_ir, st->n_rgb, d->has_cal ? "loaded" : "none");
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
    case FF_REQ_VERIFY:
        if (sanitize_user(req.user)) {
            uid_t target_uid = (uid_t)-1;
            if (lookup_user_uid(req.user, &target_uid) == 0) {
                allowed = (cred.uid == 0 || cred.uid == target_uid);
            }
        }
        break;
    case FF_REQ_ENROLL:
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
    case FF_REQ_STATUS:
        handle_status(d, &req, &resp);
        break;
    case FF_REQ_CONFIG:
        handle_config(d, &req, &resp);
        break;
    case FF_REQ_VERIFY:
        handle_verify(d, client_fd, &req, &resp);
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
    case FF_REQ_ENROLL:
        handle_enroll(d, client_fd, &req, &resp);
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
            "  --sim-thresh-ir <val>  Dark IR-only cosine threshold (default: 0.40)\n"
            "  --rec-swap-rb          Swap R/B channels for recognizer (default: off)\n"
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
    cfg->sim_thresh_ir = 0.40f;
    cfg->rec_swap_rb = 0;
    cfg->tpm_seal = 0;
    cfg->cal_path = FF_DEFAULT_CAL_PATH;

    static const struct option opts[] = {
        { "socket",        required_argument, NULL, 's' },
        { "store-dir",     required_argument, NULL, 'd' },
        { "secrets-dir",   required_argument, NULL, 'S' },
        { "cal-file",      required_argument, NULL, 'C' },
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

    daemon.config_flags = FF_FLAG_SSH_BYPASS | FF_FLAG_ALLOW_DARK_IR;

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
    log_msg("listening on %s (cameras idle / 0W)", daemon.cfg.socket_path);

    while (!g_stop) {
        int client_fd = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC);
        if (client_fd < 0) {
            if (errno == EINTR) continue;
            log_msg("accept4() failed: %s", strerror(errno));
            break;
        }
        handle_client(&daemon, client_fd);
        close(client_fd);
    }

    close(listen_fd);
    (void)unlink(daemon.cfg.socket_path);
    ff_face_pipe_close(daemon.pipe);
    log_msg("shutdown complete");
    return 0;
}
