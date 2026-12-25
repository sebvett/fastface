/*
 * End-to-end tests of the accept / reject decision: the daemon's real handle_verify and
 * liveness code, fed scripted frames. Only cameras and neural networks are replaced.
 */
#define _GNU_SOURCE
#include <time.h>
static volatile double g_slept_ms;    /* pretend the computer was suspended this long */
static int test_clock(clockid_t id, struct timespec *ts) {
    int rc = clock_gettime(id, ts);
    if (id == CLOCK_BOOTTIME) ts->tv_sec += (time_t)(g_slept_ms / 1000.0);
    return rc;
}
#define clock_gettime test_clock
#define main fastfaced_main
#include "../src/fastfaced.c"
#undef main

#include "synth_frames.h"

#define ABSENT (-9.0f)   /* step.sim: no face in the frame */

struct step {
    float sim;           /* similarity of the face in this frame to the owner */
    int   colour;        /* enum ff_vp_colour */
    int   glare;         /* fails liveness, like a glossy print */
    int   shift;         /* box moved sideways by this many pixels */
    int   bystander;     /* a smaller second face, reported first by the detectors */
    double pause_ms;     /* extra time before this frame */
    float turn;          /* nose out of place for a flat picture, in eye distances */
    int   posed;         /* hold still apart from `turn` */
    int   hand;          /* an open hand raised beside the face */
    int   late;          /* the colour image of the frame before, arriving on its own */
    double rgb_early_ms; /* the colour image (or the darkness it showed) is this much older */
    int   other_clock;   /* time stamps from some other clock */
    int   skipped;       /* the frame before was never handed to the daemon */
    int   lost;          /* infrared images missing before this one */
    int   arrives_late;  /* taken before the request but not stored yet when it came */
    int   faded;         /* infrared contrast reduced by this many percent */
    double sleep_ms;     /* the computer is suspended for this long before this frame */
};

static struct step g_steps[160];
static int g_company, g_embeds;
static int g_hangup, g_peer;          /* the caller leaves at this picture; its end of the line */
static int g_n, g_pos, g_rgb_fd = 5, g_pass, g_fail, g_searches;
static char g_used_ir[FF_PATH_MAX], g_used_rgb[FF_PATH_MAX];
static double g_t;
static int g_flashing;                /* the cameras can do the infrared flash */
static double g_half_ms;              /* the unlit half of a picture is this much older */
static uint32_t g_frame;
static int g_img[160];                /* the step whose infrared image goes with each step */
static int g_cur;                     /* the step the daemon is looking at */
static int g_stored;                  /* pictures handed over from before the request */
static int g_i;                       /* step the current infrared image came from */
static uint64_t g_seq;
static int g_ir_looks, g_rgb_looks, g_late_wanted, g_flash_wanted, g_stop_ms;
static volatile int g_cams_on;
static volatile int g_starts;         /* times cameras were opened */
static double g_first_t;              /* time stamp before the first frame; 0 = arbitrary */
static pthread_t g_main;              /* plays the script; the warm thread sees g_in_view */
static volatile int g_in_view, g_warm_looks, g_look_ms;
static int g_start_ms, g_dead, g_next_dead, g_next_fails, g_next_no_rgb;
static struct ff_face_det g_ir, g_rgb;
static struct ff_daemon g_d;

int __wrap_ff_cam_ring_start(struct ff_cam_ring *r, const char *a, const char *b, double d);
int __wrap_ff_cam_ring_pop(struct ff_cam_ring *r, struct ff_frame_pair *o, int t);
int __wrap_ff_cam_ring_recent(struct ff_cam_ring *r, struct ff_frame_pair *o, int n, double since,
                              double before, uint32_t step);
void __wrap_ff_cam_ring_stop(struct ff_cam_ring *r);
int __wrap_ff_detect_grey(struct ff_face_pipe *p, const uint8_t *g, uint32_t w, uint32_t h, uint32_t b,
                          float t, struct ff_face_det *o, int m);
int __wrap_ff_detect_yuyv(struct ff_face_pipe *p, const uint8_t *g, uint32_t w, uint32_t h, uint32_t b,
                          float t, struct ff_face_det *o, int m);
int __wrap_ff_rec_embed_112(struct ff_face_pipe *p, const uint8_t *c, float *e);
int __wrap_ff_face_pipe_emb_dim(const struct ff_face_pipe *p);
const char *__wrap_ff_face_pipe_rec_name(const struct ff_face_pipe *p);
int __wrap_ff_v4l2_discover(char *a, size_t an, char *b, size_t bn);

int __wrap_ff_cam_ring_start(struct ff_cam_ring *r, const char *a, const char *b, double d) {
    (void)d;
    snprintf(g_used_rgb, sizeof(g_used_rgb), "%s", a ? a : "");
    snprintf(g_used_ir, sizeof(g_used_ir), "%s", b ? b : "");
    g_starts++;
    if (g_start_ms) (void)poll(NULL, 0, g_start_ms);
    g_dead = g_next_dead;
    g_next_dead = 0;
    if (g_next_fails) { g_next_fails = 0; return -1; }
    r->rgb.fd = g_next_no_rgb ? -1 : g_rgb_fd;
    g_next_no_rgb = 0;
    g_pos = 0;
    g_t = 1000.0;
    g_seq = 0;
    g_ir_looks = g_rgb_looks = 0;
    g_late_wanted = r->late_pairs;
    g_flash_wanted = r->flash;
    r->flash_on = g_flashing;
    g_frame = 0;
    g_cams_on = 1;
    return 0;
}
void __wrap_ff_cam_ring_stop(struct ff_cam_ring *r) {
    (void)r;
    if (g_stop_ms) (void)poll(NULL, 0, g_stop_ms);
    g_cams_on = 0;
}
int __wrap_ff_v4l2_discover(char *a, size_t an, char *b, size_t bn) {
    g_searches++;
    snprintf(a, an, "rgb");
    snprintf(b, bn, "ir");
    return 0;
}

/* Where the face is in step `s`, whose infrared image is number `i`. */
static void make_faces(const struct step *s, int i) {
    g_ir = make_ir_det((float)i * 1.5f + (float)s->shift, (float)i * 0.6f, (float)(i % 8) * 1.2f, (float)(i % 8));
    if (s->posed) {
        g_ir = make_ir_det((float)(i % 3) * 0.5f + (float)s->shift, 0.0f, 0.0f, 0.0f);
        g_ir.kps[2][0] += s->turn * 80.0f; /* eyes are 80 px apart */
    }
    g_rgb = make_rgb_det_for_offset(&g_ir, 0.0f, 0.0f, 1.0f);
}

int __wrap_ff_cam_ring_pop(struct ff_cam_ring *r, struct ff_frame_pair *o, int t) {
    (void)r;
    if (!pthread_equal(pthread_self(), g_main)) {
        o->has_ir = 1;
        return !g_dead;
    }
    if (g_dead) { (void)poll(NULL, 0, t < 5 ? t : 5); return 0; }
    if (g_hangup && g_pos == g_hangup) (void)shutdown(g_peer, SHUT_RDWR);
    if (g_pos >= g_n) return -1;
    if (g_pos == 0 && g_first_t > 0.0) g_t = g_first_t;
    const struct step *s = &g_steps[g_pos];
    if (!s->late) g_i = g_pos;
    int i = g_i;
    g_img[g_pos] = i;
    g_slept_ms += s->sleep_ms;
    g_pos++;
    memset(o, 0, sizeof(*o));
    g_seq += s->skipped ? 2 : 1;
    o->seq = g_seq;
    o->ir_repeat = s->late;
    if (!s->late) g_frame += FF_FLASH_STEP * (uint32_t)(1 + s->lost);
    o->ir_frame = g_frame;
    if (!s->late) g_t += 33.3 + s->pause_ms;
    make_faces(s, i);
    o->has_ir = 1;
    o->ir_w = IR_W; o->ir_h = IR_H; o->ir_bytesperline = IR_W;
    o->ir_ktime_ms = o->ir_arrive_ms = g_t;
    o->ir_since_ms = g_t - g_half_ms;
    o->rgb_ktime_ms = o->rgb_arrive_ms = g_t - s->rgb_early_ms;
    if (s->other_clock) { o->ir_ktime_ms += 1e9; o->rgb_ktime_ms += 1e9; }
    o->ir_luma = 100.0;
    fill_realistic_ir(o->ir, &g_ir, (float)(i % 8) * 0.8f, (float)i * 0.4f, 0);
    if (s->faded) {
        for (size_t k = 0; k < (size_t)IR_W * IR_H; k++)
            o->ir[k] = (uint8_t)(100 + ((int)o->ir[k] - 100) * (100 - s->faded) / 100);
    }
    if (s->glare) {
        for (int y = (int)g_ir.y; y < (int)(g_ir.y + g_ir.h) && y < (int)IR_H; y++)
            for (int x = (int)g_ir.x; x < (int)(g_ir.x + g_ir.w * 0.34f) && x < (int)IR_W; x++)
                if (x >= 0) o->ir[(size_t)y * IR_W + (size_t)x] = 255;
    }
    o->ir[0] = (uint8_t)g_pos;        /* tells the detectors which step this is */
    if (s->colour == FF_VP_LIT || s->colour == FF_VP_LIT_NO_FACE) {
        o->has_rgb = 1;
        o->rgb_w = RGB_W; o->rgb_h = RGB_H; o->rgb_bytesperline = RGB_W * 2u;
        o->rgb_luma = 90.0;
        fill_realistic_yuyv(o->rgb, &g_rgb, (float)i * 0.4f);
        o->rgb[0] = (uint8_t)g_pos;
    } else {
        o->rgb_dark = s->colour == FF_VP_DARK;
    }
    return 1;
}

/* Plays the script up to the request and hands over the last pictures that fit. What the real
 * one leaves out is tested in test_cam_ring. */
int __wrap_ff_cam_ring_recent(struct ff_cam_ring *r, struct ff_frame_pair *o, int n, double since,
                              double before, uint32_t step) {
    (void)step;
    struct ff_frame_pair *f = malloc(sizeof(*f));
    int k = 0;
    if (g_first_t > 0.0) g_t = g_first_t;
    double keep = g_first_t;
    g_first_t = 0.0;
    while (f && !g_dead && keep > 0.0 && g_pos < g_n && !g_steps[g_pos].arrives_late &&
           g_t + 33.3 + g_steps[g_pos].pause_ms < before) {
        if (__wrap_ff_cam_ring_pop(r, f, 0) != 1) break;
        if (!f->has_rgb || f->ir_since_ms < since) continue;
        if (k == n) memmove(o, o + 1, (size_t)(--k) * sizeof(*o));
        o[k++] = *f;
    }
    free(f);
    g_stored = k;
    return k;
}

static int put_dets(const struct ff_face_det *main_det, struct ff_face_det *o, int bystander) {
    int n = 0;
    if (bystander) {
        o[0] = *main_det;
        o[0].x = 5.0f; o[0].w *= 0.4f; o[0].h *= 0.4f;
        for (int k = 0; k < 5; k++) o[0].kps[k][0] = 10.0f + (float)k;
        n = 1;
    }
    o[n++] = *main_det;
    return n;
}
int __wrap_ff_detect_grey(struct ff_face_pipe *p, const uint8_t *g, uint32_t w, uint32_t h, uint32_t b,
                          float t, struct ff_face_det *o, int m) {
    (void)p; (void)g; (void)w; (void)h; (void)b; (void)t; (void)m;
    if (!pthread_equal(pthread_self(), g_main)) {
        g_warm_looks++;
        if (g_look_ms) (void)poll(NULL, 0, g_look_ms);
        return g_in_view;
    }
    g_cur = g[0] - 1;
    const struct step *s = &g_steps[g_cur];
    make_faces(s, g_img[g_cur]);
    g_ir_looks++;
    return s->sim <= ABSENT ? 0 : put_dets(&g_ir, o, s->bystander);
}
int __wrap_ff_detect_yuyv(struct ff_face_pipe *p, const uint8_t *g, uint32_t w, uint32_t h, uint32_t b,
                          float t, struct ff_face_det *o, int m) {
    (void)p; (void)g; (void)w; (void)h; (void)b; (void)t; (void)m;
    g_cur = g[0] - 1;
    const struct step *s = &g_steps[g_cur];
    make_faces(s, g_img[g_cur]);
    g_rgb_looks++;
    return s->colour != FF_VP_LIT ? 0 : put_dets(&g_rgb, o, s->bystander);
}
int __wrap_ff_rec_embed_112(struct ff_face_pipe *p, const uint8_t *c, float *e) {
    (void)p; (void)c;
    memset(e, 0, FF_EMB_DIM * sizeof(*e));
    float s = g_steps[g_cur].sim;
    if (g_company > 0 && ++g_embeds % 2 == 1) s = 0.05f; /* first of two faces: a friend */
    e[0] = s;
    e[1] = sqrtf(1.0f - s * s);
    return FF_EMB_DIM;
}
int __wrap_ff_face_pipe_emb_dim(const struct ff_face_pipe *p) { (void)p; return FF_EMB_DIM; }
const char *__wrap_ff_face_pipe_rec_name(const struct ff_face_pipe *p) { (void)p; return "stub"; }

int __wrap_ff_face_pipe_has_palm(const struct ff_face_pipe *p);
int __wrap_ff_detect_palm_grey(struct ff_face_pipe *p, const uint8_t *g, uint32_t w, uint32_t h, uint32_t b,
                               float t, struct ff_palm_det *o, int m);
int __wrap_ff_detect_palm_yuyv(struct ff_face_pipe *p, const uint8_t *g, uint32_t w, uint32_t h, uint32_t b,
                               float t, struct ff_palm_det *o, int m);
static int put_palm(const struct ff_face_det *f, struct ff_palm_det *o) {
    if (!g_steps[g_cur].hand) return 0;
    memset(o, 0, sizeof(*o));
    float cx = f->x + 2.0f * f->w, cy = f->y + (g_steps[g_cur].hand == 2 ? 2.1f : 1.0f) * f->h; /* 2: false palm on a sleeve */
    o->score = 0.9f;
    o->w = o->h = 0.6f * f->w;
    o->x = cx - 0.5f * o->w; o->y = cy - 0.5f * o->h;
    o->kps[0][0] = cx; o->kps[0][1] = cy + 0.5f * o->h;
    o->kps[2][0] = cx; o->kps[2][1] = cy - 0.3f * o->h;
    return 1;
}
int __wrap_ff_face_pipe_has_palm(const struct ff_face_pipe *p) { (void)p; return 1; }
int __wrap_ff_detect_palm_grey(struct ff_face_pipe *p, const uint8_t *g, uint32_t w, uint32_t h, uint32_t b,
                               float t, struct ff_palm_det *o, int m) {
    (void)p; (void)g; (void)w; (void)h; (void)b; (void)t; (void)m;
    return put_palm(&g_ir, o);
}
int __wrap_ff_detect_palm_yuyv(struct ff_face_pipe *p, const uint8_t *g, uint32_t w, uint32_t h, uint32_t b,
                               float t, struct ff_palm_det *o, int m) {
    (void)p; (void)g; (void)w; (void)h; (void)b; (void)t; (void)m;
    return put_palm(&g_rgb, o);
}

/* ---- scripting ---- */
static int g_cams_on_at_answer;
static int g_hand_told; /* times the caller was told of a raised hand before the end */
static int g_told_wait, g_told_lower, g_told_raise;
static void script(void) { g_n = 0; }
static void add(int count, struct step s) {
    for (int i = 0; i < count && g_n < 160; i++) g_steps[g_n++] = s;
}
#define FRAMES(n, ...) add((n), (struct step){ __VA_ARGS__ })

/* A head turn to `peak` and back, as a camera sees it. */
static void add_turn(float peak, struct step s) {
    s.posed = 1;
    for (int i = 0; i <= 16; i++) {
        s.turn = peak * (i <= 8 ? (float)i : (float)(16 - i)) / 8.0f;
        add(1, s);
    }
}
#define TURN(peak, ...) add_turn((peak), (struct step){ __VA_ARGS__ })

static double g_before_ms;  /* >0: cameras were running; the script starts this long before the request */
static const char *g_who = "alice";
static struct ff_response verify(uint32_t flags) {
    int sv[2];
    struct ff_request q;
    struct ff_response r;
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) abort();
    memset(&q, 0, sizeof(q));
    q.magic = FF_PROTO_MAGIC;
    q.version = FF_PROTO_VERSION;
    q.type = FF_REQ_VERIFY;
    q.flags = flags;
    q.timeout_ms = 20000;
    snprintf(q.user, sizeof(q.user), "%s", g_who);
    init_response(&g_d, &r);
    g_first_t = g_before_ms > 0.0 ? ff_now_ms() - g_before_ms : 0.0;
    g_peer = sv[1];
    handle_verify(&g_d, sv[0], &q, &r);
    g_cams_on_at_answer = g_cams_on;
    cameras_off_wait(&g_d);
    struct ff_response prog;
    g_hand_told = g_told_wait = g_told_lower = g_told_raise = 0;
    while (recv(sv[1], &prog, sizeof(prog), MSG_DONTWAIT) == (ssize_t)sizeof(prog)) {
        g_hand_told += prog.status == FF_RESP_PROGRESS && (prog.flags & FF_RESP_FLAG_HAND_SEEN) != 0;
        g_told_wait += prog.status == FF_RESP_PROGRESS && (prog.flags & FF_RESP_FLAG_HAND_WAIT) != 0;
        g_told_lower += prog.status == FF_RESP_PROGRESS && (prog.flags & FF_RESP_FLAG_HAND_LOWER) != 0;
        g_told_raise += prog.status == FF_RESP_PROGRESS && (prog.flags & FF_RESP_FLAG_HAND_RAISE) != 0;
    }
    close(sv[0]);
    close(sv[1]);
    return r;
}

/* max_frame: latest frame at which acceptance is still quick enough (0 = don't care). */
static void expect(const char *name, uint32_t flags, int status, int max_frame) {
    clear_lockout(&g_d, "alice");
    g_d.hand_used_ms = 0.0;
    struct ff_response r = verify(flags);
    int ok = r.status == status && (max_frame == 0 || g_pos <= max_frame);
    printf("[%s] %-44s status=%u want=%d frame=%d sim=%.2f (%s)\n", ok ? "PASS" : "FAIL", name,
           r.status, status, g_pos, r.identity_score, r.message);
    if (ok) g_pass++; else g_fail++;
}

static void expect_lockout(const char *name, int want_locked) {
    clear_lockout(&g_d, "alice");
    int n = 0;
    struct ff_response r;
    for (n = 1; n <= 8; n++) {
        r = verify(0);
        if (r.status == FF_RESP_LOCKED_OUT || r.status == FF_RESP_OK) break;
    }
    int locked = r.status == FF_RESP_LOCKED_OUT;
    int ok = locked == want_locked && r.status != FF_RESP_OK;
    printf("[%s] %-44s locked=%d want=%d after %d attempts (%s)\n", ok ? "PASS" : "FAIL", name,
           locked, want_locked, n - 1, r.message);
    if (ok) g_pass++; else g_fail++;
}

/* How many cancelled attempts, each cut short at that picture, until the lockout; 0 = none. */
static int cancelled_until_locked(int at, int most) {
    clear_lockout(&g_d, "alice");
    int n = 0, locked = 0;
    g_hangup = at;
    while (!locked && n < most) {
        locked = verify(0).status == FF_RESP_LOCKED_OUT;
        if (!locked) n++;
    }
    g_hangup = 0;
    return locked ? n : 0;
}

static void check(const char *name, int ok) {
    printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (ok) g_pass++; else g_fail++;
}

/* Frames needed to accept when liveness is satisfied from the start (0 = never). */
static int frames_to_accept(enum ff_vp_colour colour) {
    struct ff_verify_policy p;
    ff_vp_init(&p, 0.42f, 0.42f, 1);
    struct ff_face_det f = make_ir_det(0, 0, 0, 0);
    struct ff_liveness_result lr = { .ready_early_exit = 1, .reason = FF_SPOOF_NONE };
    for (int i = 1; i <= 10; i++) {
        (void)ff_vp_begin_frame(&p, i * 33.0, &f, 0.9f, colour);
        if (ff_vp_end_frame(&p, &lr)) return i;
    }
    return 0;
}

/* Rules that the liveness code would otherwise mask in the scripted runs. */
static void test_rules(void) {
    printf("=== Rules on their own ===\n");
    check("rule_three_lit_frames", frames_to_accept(FF_VP_LIT) == 3);
    check("rule_five_dark_frames", frames_to_accept(FF_VP_DARK) == 5);

    struct ff_verify_policy p;
    struct ff_face_det f = make_ir_det(0, 0, 0, 0), far_away = make_ir_det(-200, 0, 0, 0);
    ff_vp_init(&p, 0.42f, 0.40f, 1);
    check("rule_dark_limit_never_lower", p.thresh_dark >= p.thresh);
    check("rule_first_face_starts_fresh", ff_vp_begin_frame(&p, 0, &f, 0.9f, FF_VP_LIT) == 1);
    check("rule_same_face_keeps_evidence", ff_vp_begin_frame(&p, 33, &f, 0.9f, FF_VP_LIT) == 0);
    (void)ff_vp_begin_frame(&p, 66, &f, 0.1f, FF_VP_LIT);
    check("rule_swap_in_place_starts_fresh", ff_vp_begin_frame(&p, 99, &f, 0.9f, FF_VP_LIT) == 1);
    check("rule_other_place_starts_fresh", ff_vp_begin_frame(&p, 132, &far_away, 0.9f, FF_VP_LIT) == 1);

    struct ff_liveness_result bad = { .reason = FF_SPOOF_FLAT_TEXTURE };
    ff_vp_init(&p, 0.42f, 0.42f, 1);
    for (int i = 0; i < 2; i++) {
        p.repeat = i;
        (void)ff_vp_begin_frame(&p, 33, &f, 0.1f, i ? FF_VP_LIT : FF_VP_NO_COLOUR);
        (void)ff_vp_end_frame(&p, &bad);
    }
    check("rule_one_image_is_tallied_once", p.judged == 1 && p.strangers == 1 && p.spoofs == 1);
}

static int g_warm_client = -1;
static void hang_up(void) {
    if (g_warm_client >= 0) close(g_warm_client);
    g_warm_client = -1;
}

/* Has the daemon hung up on the client that asked for warm cameras? */
static int hung_up(void) {
    struct pollfd p = { .fd = g_warm_client, .events = POLLRDHUP };
    return poll(&p, 1, 0) > 0;
}

/* The client stays connected until hang_up. */
static int warm_as(const char *user) {
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) abort();
    struct ff_request q;
    struct ff_response r;
    memset(&q, 0, sizeof(q));
    snprintf(q.user, sizeof(q.user), "%s", user);
    init_response(&g_d, &r);
    handle_warm(&g_d, sv[0], &q, &r);
    close(sv[0]);
    if (r.status == FF_RESP_OK) {
        hang_up();
        g_warm_client = sv[1];
    } else {
        close(sv[1]);
    }
    return r.status;
}

/* A request as it comes in over the socket, from a process of this user. */
static int ask(int type, const char *user, double *took_ms) {
    int sv[2];
    struct ff_request q;
    struct ff_response r;
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) abort();
    memset(&q, 0, sizeof(q));
    q.magic = FF_PROTO_MAGIC;
    q.version = FF_PROTO_VERSION;
    q.type = (uint16_t)type;
    snprintf(q.user, sizeof(q.user), "%s", user);
    if (write(sv[1], &q, sizeof(q)) != (ssize_t)sizeof(q)) abort();
    double t = ff_now_ms();
    handle_client(&g_d, sv[0]);
    if (took_ms) *took_ms = ff_now_ms() - t;
    int st = recv(sv[1], &r, sizeof(r), MSG_DONTWAIT) == (ssize_t)sizeof(r) ? r.status : -1;
    close(sv[0]);
    if (type == FF_REQ_WARM && st == FF_RESP_OK) {
        hang_up();
        g_warm_client = sv[1];
    } else {
        close(sv[1]);
    }
    return st;
}

/* A fresh warm period with the cameras surely open. */
static void rewarm(void) {
    (void)warm_end(&g_d, 0);
    clear_lockout(&g_d, "alice");
    g_in_view = 1;
    g_d.warm_paid_ms = 0.0;
    g_d.verify_end_ms = 0.0;
    g_starts = 0;
    int st = warm_as("alice");
    if (st != FF_RESP_OK) { printf("rewarm: status %d\n", st); fflush(stdout); abort(); }
    for (int i = 0; i < 400 && !(g_starts && g_cams_on); i++) (void)poll(NULL, 0, 5);
}

/* `before` frames the running cameras delivered before the request; the last one 10 ms before.
 * The next frame needs .pause_ms = LATER to be safely after it. */
#define LATER 200.0
static void expect_warm(const char *name, int before, uint32_t flags, int status, int max_frame, int opened) {
    rewarm();
    g_before_ms = 33.3 * before + 10.0;
    expect(name, flags, status, max_frame);
    g_before_ms = 0.0;
    if (g_starts != opened) {
        printf("[FAIL] %s: cameras opened %d times, want %d\n", name, g_starts, opened);
        g_fail++;
    }
    if (g_cams_on || g_d.warm.started) {
        printf("[FAIL] %s: cameras left on\n", name);
        g_fail++;
    }
}

static void test_warm(const char *dir) {
    char cam[128], me[FF_USER_MAX], path[256];
    const char *IR_P = "/dev/v4l/by-path/pci-0-usb-0:8:1.2-video-index0";
    const char *RGB_P = "/dev/v4l/by-path/pci-0-usb-0:8:1.0-video-index0";
    snprintf(cam, sizeof(cam), "%s/alice.cam", dir);

    printf("=== Cameras started ahead of the request ===\n");
    check("warm_needs_remembered_cameras", warm_as("alice") == FF_RESP_NOT_ENROLLED && g_d.warm.started == 0);
    (void)ff_campin_save(cam, RGB_P, IR_P);

    script(); FRAMES(10, .sim = .87f); FRAMES(1, .sim = .87f, .pause_ms = LATER); FRAMES(6, .sim = .87f);
    expect_warm("warm_owner", 10, 0, FF_RESP_OK, 13, 1);
    check("warm_accepts_on_third_new_frame", g_pos == 13 && g_ir_looks == 3);
    script(); FRAMES(30, .sim = .87f); FRAMES(1, .sim = .87f, .pause_ms = LATER); FRAMES(1, .sim = .87f);
    expect_warm("warm_earlier_frames_do_not_count", 30, 0, FF_RESP_TIMEOUT, 0, 1);
    check("warm_earlier_frames_not_looked_at", g_ir_looks == 2);
    script(); FRAMES(30, .sim = .87f); FRAMES(1, .sim = .05f, .pause_ms = LATER); FRAMES(20, .sim = .05f);
    expect_warm("warm_owner_leaves_stranger_asks", 30, 0, FF_RESP_NO_MATCH, 0, 1);
    script(); FRAMES(30, .sim = .87f, .glare = 1); FRAMES(1, .sim = .87f, .pause_ms = LATER); FRAMES(6, .sim = .87f);
    expect_warm("warm_earlier_spoof_signs_do_not_count", 30, 0, FF_RESP_OK, 33, 1);
    script(); FRAMES(5, .sim = .87f); FRAMES(1, .sim = .87f, .pause_ms = LATER, .rgb_early_ms = 230.0); FRAMES(2, .sim = .87f);
    expect_warm("warm_pair_across_the_request", 5, 0, FF_RESP_TIMEOUT, 0, 1);
    script(); FRAMES(5, .sim = .87f); FRAMES(1, .sim = .87f, .pause_ms = LATER, .rgb_early_ms = 230.0); FRAMES(3, .sim = .87f);
    expect_warm("warm_pair_across_then_three", 5, 0, FF_RESP_OK, 9, 1);
    script(); FRAMES(5, .sim = .62f, .colour = FF_VP_DARK); FRAMES(1, .sim = .62f, .colour = FF_VP_DARK, .pause_ms = LATER, .rgb_early_ms = 230.0);
    FRAMES(4, .sim = .62f, .colour = FF_VP_DARK);
    expect_warm("warm_darkness_seen_before_the_request", 5, 0, FF_RESP_TIMEOUT, 0, 1);
    script(); FRAMES(5, .sim = .62f, .colour = FF_VP_DARK); FRAMES(1, .sim = .62f, .colour = FF_VP_DARK, .pause_ms = LATER); FRAMES(4, .sim = .62f, .colour = FF_VP_DARK);
    expect_warm("warm_dark_needs_five_new_frames", 5, 0, FF_RESP_OK, 10, 1);
    check("warm_dark_accepts_on_fifth", g_pos == 10);
    script(); FRAMES(1, .sim = .87f, .pause_ms = LATER); FRAMES(30, .sim = .87f, .hand = 1);
    expect_warm("warm_with_a_raised_hand", 0, FF_FLAG_GESTURE_CONFIRM, FF_RESP_OK, 0, 1);
    script(); FRAMES(1, .sim = .87f, .colour = FF_VP_DARK, .pause_ms = LATER); FRAMES(1, .sim = .87f, .late = 1); FRAMES(30, .sim = .87f, .hand = 1);
    expect_warm("warm_late_image_with_a_raised_hand", 0, FF_FLAG_GESTURE_CONFIRM, FF_RESP_OK, 0, 1);
    check("warm_late_image_left_out", g_hand_told + g_rgb_looks == g_hand_told + g_pos - 2);

    printf("=== Falling back to opening the cameras ===\n");
    script(); FRAMES(8, .sim = .87f);
    g_next_dead = 1;
    expect_warm("warm_stream_has_stalled", 0, 0, FF_RESP_OK, 3, 2);
    g_next_fails = 1;
    expect_warm("warm_cameras_did_not_open", 0, 0, FF_RESP_OK, 3, 2);
    g_next_no_rgb = 1;
    expect_warm("warm_colour_camera_was_busy", 0, 0, FF_RESP_OK, 3, 2);
    /* The same script is played again once the cameras are reopened, where stamps do not matter. */
    script(); FRAMES(8, .sim = .87f, .other_clock = 1);
    expect_warm("warm_stamps_from_another_clock", 0, 0, FF_RESP_OK, 3, 2);
    script(); FRAMES(8, .sim = .87f);
    rewarm();
    g_slept_ms += 60000.0;
    expect("warm_suspended_since", 0, FF_RESP_OK, 3);
    check("warm_reopened_after_suspend", g_starts == 2);
    rewarm();
    g_slept_ms += 60000.0;
    (void)poll(NULL, 0, 400);
    check("warm_off_after_suspend_by_itself", !g_cams_on);
    check("warm_again_after_suspend", warm_as("alice") == FF_RESP_OK);
    rewarm();
    expect("warm_then_dry_run", FF_FLAG_DRY_RUN, FF_RESP_OK, 1);
    check("warm_dry_run_opens_its_own", g_starts == 2);
    rewarm();
    (void)ff_campin_save(cam, RGB_P, "/dev/v4l/by-path/pci-0-usb-0:9:1.2-video-index0");
    expect("warm_other_cameras_remembered_since", 0, FF_RESP_OK, 3);
    check("warm_only_the_remembered_cameras", g_starts == 2 && strstr(g_used_ir, "0:9:1.2") != NULL);
    (void)ff_campin_save(cam, RGB_P, IR_P);

    printf("=== How long they stay on ===\n");
    g_d.cfg.warm_no_face_ms = 600;
    rewarm();
    (void)poll(NULL, 0, 1500);
    check("warm_stays_on_with_a_face", g_cams_on && !hung_up() && g_warm_looks > 0);
    g_in_view = 0;
    (void)poll(NULL, 0, 300);
    check("warm_face_gone_for_a_moment", g_cams_on);
    g_in_view = 1;
    (void)poll(NULL, 0, 600);
    check("warm_face_back_in_time", g_cams_on);
    g_in_view = 0;
    (void)poll(NULL, 0, 1100);
    check("warm_off_after_the_face_leaves", !g_cams_on && hung_up());
    rewarm();
    g_in_view = 0;
    int looks = g_warm_looks;
    (void)poll(NULL, 0, 1100);
    check("warm_off_without_a_face", !g_cams_on && hung_up());
    check("warm_looks_a_few_times_a_second", g_warm_looks - looks <= 4);
    script(); FRAMES(8, .sim = .87f);
    expect("warm_off_then_verify", 0, FF_RESP_OK, 3);
    check("warm_off_opens_again", g_starts == 2);
    rewarm();
    hang_up(); /* display off, unlocked, lid closed, or the client crashed */
    (void)poll(NULL, 0, 150);
    check("warm_off_when_the_client_goes", !g_cams_on);
    g_d.cfg.warm_cap_ms = 700;
    rewarm();
    (void)poll(NULL, 0, 400);
    int before = g_cams_on, again = warm_as("alice");
    (void)poll(NULL, 0, 600);
    check("warm_cap_despite_a_face", before && !g_cams_on && hung_up());
    check("warm_second_request_changes_nothing", again == FF_RESP_BUSY && g_starts == 1);
    g_d.cfg.warm_cap_ms = FF_WARM_CAP_MS;

    printf("=== A face in view is not an approval ===\n");
    script(); FRAMES(1, .sim = .05f, .pause_ms = LATER); FRAMES(30, .sim = .05f);
    expect_warm("warm_face_then_stranger", 0, 0, FF_RESP_NO_MATCH, 0, 1);
    script(); FRAMES(1, .sim = ABSENT, .pause_ms = LATER); FRAMES(30, .sim = ABSENT);
    expect_warm("warm_face_then_nobody", 0, 0, FF_RESP_NO_FACE, 0, 1);

    printf("=== Limits ===\n");
    rewarm();
    g_look_ms = 25;
    int n = g_warm_looks;
    while (g_warm_looks == n) (void)poll(NULL, 0, 1);
    double t0 = ff_now_ms();
    struct ff_user_devices dev;
    load_user_devices(&g_d, "alice", &dev);
    struct ff_cam_ring *got = warm_take(&g_d, "alice", &dev);
    double waited = ff_now_ms() - t0;
    printf("       takeover during a 25 ms look: %.0f ms\n", waited);
    check("warm_takeover_waits_for_one_look_at_most", got && g_cams_on && waited < 60.0);
    if (got) { ff_cam_ring_stop(got); free(got); }
    g_look_ms = 0;

    rewarm();
    (void)warm_end(&g_d, 0);
    int second = warm_as("alice");
    (void)warm_end(&g_d, 0);
    int third = warm_as("alice");
    (void)warm_end(&g_d, 0);
    check("warm_nudge_pause_nudge", second == FF_RESP_OK && third == FF_RESP_OK);
    check("warm_rate_limited", warm_as("alice") == FF_RESP_BUSY && !g_cams_on);
    g_slept_ms += 25000.0;
    check("warm_rate_limit_before_time", warm_as("alice") == FF_RESP_BUSY);
    g_slept_ms += 10000.0;
    check("warm_allowed_again_later", warm_as("alice") == FF_RESP_OK);
    (void)warm_end(&g_d, 0);
    check("warm_only_once_more", warm_as("alice") == FF_RESP_BUSY);
    /* A program that wants the cameras on all the time, with a face in view. */
    double on = 0.0, clock = 0.0;
    while (clock < 3600e3) {
        if (warm_as("alice") == FF_RESP_OK) {
            g_d.warm.start_ms -= FF_WARM_CAP_MS; /* as if on until the cap */
            on += FF_WARM_CAP_MS;
            clock += FF_WARM_CAP_MS;
            g_slept_ms += FF_WARM_CAP_MS;
            (void)warm_end(&g_d, 0);
        }
        clock += 5000.0;
        g_slept_ms += 5000.0;
    }
    printf("       on for %.0f s of an hour\n", on / 1000.0);
    check("warm_on_a_quarter_of_the_time_at_most", on <= 0.25 * clock + FF_WARM_BURST * FF_WARM_CAP_MS);
    g_d.cfg.warm_no_face_ms = FF_WARM_NO_FACE_MS;
    g_d.warm_paid_ms = 0.0;
    g_starts = 0;
    get_lockout_entry(&g_d, "alice", 0.0)->locked_out = 1;
    check("warm_ignored_when_locked_out", warm_as("alice") == FF_RESP_LOCKED_OUT && g_starts == 0);
    clear_lockout(&g_d, "alice");
    check("warm_unknown_user", warm_as("nobody-here") == FF_RESP_NOT_ENROLLED && warm_as("../x") == FF_RESP_DENIED);

    printf("=== Other requests meanwhile ===\n");
    const struct passwd *pw = getpwuid(getuid());
    snprintf(me, sizeof(me), "%s", pw ? pw->pw_name : "root");
    snprintf(path, sizeof(path), "%s/%s.cam", dir, me);
    (void)ff_campin_save(path, RGB_P, IR_P);
    struct ff_template_store t;
    char from[160], to[256];
    snprintf(from, sizeof(from), "%s/alice.fftpl", dir);
    snprintf(to, sizeof(to), "%s/%s.fftpl", dir, me);
    if (ff_templates_load(from, &t) != 0 || ff_templates_save(to, &t) != 0) abort();
    if (getuid() != 0) check("warm_only_for_oneself", ask(FF_REQ_WARM, "root", NULL) == FF_RESP_DENIED && !g_d.warm.started);
    double took = 0.0;
    g_start_ms = 400;
    check("warm_answered_at_once", ask(FF_REQ_WARM, me, &took) == FF_RESP_OK && took < 200.0);
    check("status_does_not_wait", ask(FF_REQ_STATUS, me, &took) == FF_RESP_OK && took < 200.0);
    check("cancel_does_not_wait", ask(FF_REQ_CANCEL, me, &took) == FF_RESP_CANCELLED && took < 200.0);
    script(); FRAMES(1, .sim = .87f, .pause_ms = LATER); FRAMES(8, .sim = .87f);
    g_first_t = ff_now_ms() + 1000.0;
    check("verify_while_still_opening", ask(FF_REQ_VERIFY, me, &took) == FF_RESP_OK && g_starts == 1 && took < 3000.0);
    check("cameras_off_after_verify", !g_cams_on && !g_d.warm.started);
    int starts = g_starts;
    check("warm_right_behind_its_verify_is_dropped", ask(FF_REQ_WARM, me, NULL) == FF_RESP_BUSY && g_starts == starts && !g_cams_on);
    g_d.verify_end_ms = 0.0;
    g_first_t = 0.0;
    double cold_ms = 0.0, both_ms = 0.0;
    script(); FRAMES(8, .sim = .87f);
    int cold = ask(FF_REQ_VERIFY, me, &cold_ms);
    g_d.verify_end_ms = 0.0;
    g_d.warm_paid_ms = 0.0;
    g_starts = 0;
    (void)ask(FF_REQ_WARM, me, NULL);
    script(); FRAMES(1, .sim = .87f, .pause_ms = LATER); FRAMES(8, .sim = .87f);
    g_first_t = ff_now_ms() + 1000.0;
    int both = ask(FF_REQ_VERIFY, me, &both_ms);
    printf("       cold %.0f ms, warm request just before %.0f ms\n", cold_ms, both_ms);
    check("key_press_first_is_no_slower_than_cold", cold == FF_RESP_OK && both == FF_RESP_OK && g_starts == 1 &&
          both_ms < cold_ms + 50.0);
    g_start_ms = 0;
    g_first_t = 0.0;
    rewarm();
    script(); FRAMES(8, .sim = .87f);
    check("verify_for_somebody_else", ask(FF_REQ_VERIFY, me, NULL) == FF_RESP_OK && g_starts == 2 && !g_cams_on);

    hang_up();
    (void)unlink(path);
    (void)unlink(to);
    (void)unlink(cam);
}

/* Cameras flashing already: a picture every 136 ms, each from two images 68 ms apart. */
#define PERIOD (136.0 - 33.3)
static void early_script(int before, struct step old, int after, struct step new) {
    g_n = 0;
    old.pause_ms += PERIOD;
    new.pause_ms += PERIOD;
    add(before, old);
    add(after, new);
}
#define STEP(...) (struct step){ __VA_ARGS__ }

/* The last of `before` pictures was taken `ago` ms before the request. */
static void expect_early(const char *name, int before, double ago, uint32_t flags, int status, int frame) {
    rewarm();
    g_before_ms = 136.0 * before + ago;
    g_stored = -1;
    clear_lockout(&g_d, "alice");
    struct ff_response r = verify(flags);
    g_before_ms = 0.0;
    int ok = r.status == status && (frame == 0 || g_pos == frame) && !g_cams_on;
    printf("[%s] %-44s status=%u want=%d frame=%d want=%d stored=%d (%s)\n", ok ? "PASS" : "FAIL", name,
           r.status, status, g_pos, frame, g_stored, r.message);
    if (ok) g_pass++; else g_fail++;
}

static void test_early(const char *dir) {
    char cam[128];
    snprintf(cam, sizeof(cam), "%s/alice.cam", dir);
    (void)ff_campin_save(cam, "/dev/v4l/by-path/pci-0-usb-0:8:1.0-video-index0",
                         "/dev/v4l/by-path/pci-0-usb-0:8:1.2-video-index0");
    g_flashing = 1;
    g_half_ms = 68.0;
    const struct step me = { .sim = .87f, .posed = 1 };

    printf("=== Pictures from just before the request ===\n");
    /* The next picture comes 136 - 60 = 76 ms after the request, its unlit half 8 ms after. */
    early_script(6, me, 6, me);
    expect_early("early_two_and_one_new", 6, 60.0, 0, FF_RESP_OK, 7);
    check("early_only_the_last_two_are_looked_at", g_stored == 2 && g_ir_looks == 3);
    early_script(1, me, 6, me);
    expect_early("early_one_and_two_new", 1, 60.0, 0, FF_RESP_OK, 3);
    early_script(0, me, 6, me);
    expect_early("early_none_stored", 0, 60.0, 0, FF_RESP_OK, 3);
    early_script(6, me, 0, me);
    expect_early("early_nothing_new", 6, 60.0, 0, FF_RESP_OK, 3);
    check("early_nothing_new_opens_the_cameras_again", g_starts == 2);
    early_script(6, me, 6, me);
    expect_early("early_last_one_half_new", 6, 100.0, 0, FF_RESP_OK, 8);
    early_script(6, me, 6, me);
    g_steps[5].arrives_late = 1;
    expect_early("early_last_one_still_on_its_way", 6, 20.0, 0, FF_RESP_OK, 7);
    early_script(6, me, 6, me);
    g_flashing = 0;
    expect_early("early_only_with_the_flash", 6, 60.0, 0, FF_RESP_OK, 9);
    check("early_not_asked_for_without_it", g_stored == -1);
    g_flashing = 1;

    printf("=== Otherwise three new ones ===\n");
    struct step s;
#define NEW(name, before, ago, ...) do { s = me; __VA_ARGS__; early_script(6, me, 1, s); \
        for (int i_ = 0; i_ < 6; i_++) add(1, (struct step){ .sim = .87f, .posed = 1, .pause_ms = PERIOD }); \
        expect_early(name, before, ago, 0, FF_RESP_OK, want); } while (0)
    int want = 9;
    NEW("early_new_one_turned_away", 6, 60.0, s.turn = .5f);
    want = 10;
    NEW("early_new_one_is_another_face", 6, 60.0, s.sim = .05f);
    NEW("early_new_one_without_a_face", 6, 60.0, s.sim = ABSENT);
    NEW("early_new_one_shows_a_spoof_sign", 6, 60.0, s.glare = 1);
    NEW("early_new_one_without_a_colour_face", 6, 60.0, s.colour = FF_VP_LIT_NO_FACE);
    want = 9;
    NEW("early_picture_lost_in_between", 6, 60.0, s.lost = 1);
    early_script(6, STEP(.sim = .87f), 6, STEP(.sim = .87f));
    g_steps[6].faded = 30; /* good enough with the two before it, but not alone */
    expect_early("early_new_one_not_good_enough_alone", 6, 60.0, 0, FF_RESP_OK, 9);
    want = 0;
    NEW("early_suspended_in_between", 6, 60.0, s.sleep_ms = 60000.0);
    check("early_not_used_after_suspend", g_pos >= 9);
    early_script(6, me, 6, me);
    for (int i = 6; i < 12; i++) g_steps[i].shift = -170;
    expect_early("early_face_somewhere_else", 6, 60.0, 0, FF_RESP_OK, 9);
    static const char *const names[] = { "early_old_one_is_another_face", "early_old_one_without_a_face",
        "early_old_one_shows_a_spoof_sign", "early_old_one_without_a_colour_face" };
    for (int k = 0; k < 4; k++) {
        early_script(6, me, 6, me);
        if (k == 0) g_steps[5].sim = .05f;
        if (k == 1) g_steps[5].sim = ABSENT;
        if (k == 2) g_steps[5].glare = 1;
        if (k == 3) g_steps[5].colour = FF_VP_LIT_NO_FACE;
        expect_early(names[k], 6, 60.0, 0, FF_RESP_OK, 9);
    }
    early_script(6, me, 8, me);
    g_steps[6].pause_ms += 400.0;
    expect_early("early_ones_too_old", 6, 460.0, 0, FF_RESP_OK, 9);

    early_script(6, me, 6, me);
    for (int i = 0; i < 12; i++) g_steps[i].pause_ms = 300.0 - 33.3;
    rewarm(); /* a slower camera: 215 and 515 ms before, and 85 ms after */
    g_before_ms = 300.0 * 6 + 215.0;
    check("early_one_too_old", verify(0).status == FF_RESP_OK && g_stored == 1 && g_pos == 8);
    g_before_ms = 0.0;

    printf("=== The new pictures decide ===\n");
    early_script(6, me, 20, STEP(.sim = .05f, .posed = 1));
    expect_early("early_then_another_face", 6, 60.0, 0, FF_RESP_NO_MATCH, 0);
    early_script(6, me, 20, STEP(.sim = ABSENT));
    expect_early("early_then_nobody", 6, 60.0, 0, FF_RESP_NO_FACE, 0);
    early_script(6, me, 20, STEP(.sim = .90f, .posed = 1, .glare = 1));
    expect_early("early_then_spoof_signs", 6, 60.0, 0, FF_RESP_SPOOF, 0);
    early_script(6, me, 2, me);
    g_steps[6].turn = .5f;
    expect_early("early_does_not_count_after_giving_up", 6, 60.0, 0, FF_RESP_TIMEOUT, 0);
    early_script(6, STEP(.sim = .05f, .posed = 1), 6, me);
    expect_early("early_another_face_then_owner", 6, 60.0, 0, FF_RESP_OK, 9);
    early_script(6, STEP(.sim = .05f, .posed = 1), 20, STEP(.sim = ABSENT));
    expect_early("early_another_face_is_not_an_attempt", 6, 60.0, 0, FF_RESP_NO_FACE, 0);

    printf("=== Not for the extra steps ===\n");
    early_script(6, me, 40, STEP(.sim = .87f, .posed = 1, .hand = 1));
    expect_early("early_hand", 6, 60.0, FF_FLAG_GESTURE_CONFIRM, FF_RESP_OK, 0);
    check("early_not_used_for_a_hand", g_stored == -1);
    script(); add(7, STEP(.sim = .87f, .posed = 1, .pause_ms = PERIOD)); TURN(.35f, .sim = .87f);
    expect_early("early_head_turn", 6, 60.0, FF_FLAG_HEAD_TURN, FF_RESP_OK, 0);
    check("early_not_used_for_a_turn", g_stored == -1);
    early_script(3, me, 3, me);
    expect_early("early_dry_run", 3, 60.0, FF_FLAG_DRY_RUN, FF_RESP_OK, 1);
    check("early_not_used_for_a_dry_run", g_stored == -1);

    printf("=== Once only ===\n");
    early_script(6, me, 1, STEP(.sim = ABSENT));
    expect_early("early_attempt_fails", 6, 60.0, 0, FF_RESP_NO_FACE, 0);
    g_stored = -1;
    script(); add(6, me);
    expect("early_next_attempt_starts_from_nothing", 0, FF_RESP_OK, 3);
    check("early_nothing_left_for_it", g_stored == -1 && g_starts == 2);
    early_script(6, me, 6, me);
    g_next_dead = 1;
    expect_early("early_cameras_stalled", 6, 60.0, 0, FF_RESP_OK, 3);
    check("early_stalled_cameras_opened_again", g_starts == 2);

    g_flashing = 0;
    g_half_ms = 0.0;
    hang_up();
    (void)unlink(cam);
}

static void put(const char *path, const char *text) {
    FILE *f = fopen(path, "w");
    if (!f || fputs(text, f) < 0 || fclose(f) != 0) abort();
}
static uint32_t options_with(const char *path, const char *text) {
    put(path, text);
    g_d.options_time.tv_sec = 0;
    g_d.config_flags = FF_DEFAULT_FLAGS;
    load_options(&g_d);
    return g_d.config_flags;
}
static void supply(const char *dir, const char *name, const char *type, const char *online, const char *scope) {
    char p[256];
    snprintf(p, sizeof(p), "%s/%s", dir, name); (void)mkdir(p, 0700);
    snprintf(p, sizeof(p), "%s/%s/type", dir, name); put(p, type);
    if (online) { snprintf(p, sizeof(p), "%s/%s/online", dir, name); put(p, online); }
    if (scope) { snprintf(p, sizeof(p), "%s/%s/scope", dir, name); put(p, scope); }
}

static void test_options(const char *dir) {
    printf("=== Options ===\n");
    char path[128], pw[128], cmd[160];
    snprintf(path, sizeof(path), "%s/options", dir);
    g_d.cfg.options_file = path;
    g_d.config_flags = FF_DEFAULT_FLAGS;
    load_options(&g_d);
    check("options_file_missing", g_d.config_flags == FF_DEFAULT_FLAGS);
    check("options_flash_off", options_with(path, "flash=off\n") == (FF_DEFAULT_FLAGS & ~FF_FLAG_FLASH) && !use_flash(&g_d));
    script(); FRAMES(8, .sim = .87f);
    expect("options_check_without_flash", 0, FF_RESP_OK, 3);
    check("options_flash_not_asked_for", !g_flash_wanted);
    check("options_several", options_with(path, "keep-awake=off\nlock-on-spoof=on\nstart-early=off\n") ==
          ((FF_DEFAULT_FLAGS & ~(FF_FLAG_KEEP_AWAKE | FF_FLAG_START_EARLY)) | FF_FLAG_LOCK_ON_SPOOF));
    check("options_start_early_off", warm_as("alice") == FF_RESP_BUSY && !g_d.warm.started);
    check("options_keep_awake_off", keep_awake(&g_d) == -1);
    check("options_nonsense_ignored", options_with(path, "flash\n=off\nflash=maybe\nother=off\n\xff\n") == FF_DEFAULT_FLAGS);
    (void)chmod(path, 0666);
    g_d.options_time.tv_sec = 0;
    put(path, "flash=off\n");
    load_options(&g_d);
    check("options_only_if_nobody_else_can_write", g_d.config_flags == FF_DEFAULT_FLAGS);
    (void)unlink(path);
    g_d.cfg.options_file = NULL;
    g_d.config_flags = FF_DEFAULT_FLAGS;

    snprintf(pw, sizeof(pw), "%s/power", dir);
    (void)mkdir(pw, 0700);
    check("mains_without_any_battery", on_mains(pw));
    supply(pw, "hidpp_battery_0", "Battery", NULL, "Device");
    check("mains_mouse_battery_does_not_count", on_mains(pw));
    supply(pw, "BAT0", "Battery", NULL, NULL);
    check("mains_on_battery", !on_mains(pw));
    supply(pw, "AC", "Mains", "0", NULL);
    check("mains_unplugged", !on_mains(pw));
    g_d.cfg.power_dir = pw;
    check("keep_awake_not_on_battery", keep_awake(&g_d) == FF_AWAKE_LOOK_MS);
    supply(pw, "usb1", "USB", "1", NULL);
    check("mains_over_usb", on_mains(pw));
    check("keep_awake_without_a_face_set_up", keep_awake(&g_d) == FF_AWAKE_LOOK_MS);
    char cam[128];
    snprintf(cam, sizeof(cam), "%s/alice.cam", dir);
    (void)ff_campin_save(cam, "/dev/v4l/by-path/pci-0-usb-0:8:1.0-video-index0", "/dev/v4l/by-path/pci-0-usb-0:8:1.2-video-index0");
    check("keep_awake_on_mains", keep_awake(&g_d) == FF_AWAKE_EVERY_MS);
    (void)unlink(cam);
    snprintf(cmd, sizeof(cmd), "rm -r '%s'", pw);
    if (system(cmd) != 0) abort();
}

static void presence_is(const char *name, int want) {
    int sv[2];
    struct ff_request q;
    struct ff_response r;
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) abort();
    memset(&q, 0, sizeof(q));
    q.type = FF_REQ_PRESENCE;
    memcpy(q.user, "alice", 6);
    init_response(&g_d, &r);
    g_used_rgb[0] = '\0';
    g_flash_wanted = 0;
    handle_presence(&g_d, sv[0], &q, &r);
    close(sv[0]);
    close(sv[1]);
    int ok = r.status == want && !g_used_rgb[0] && !r.auth_token[0] && !g_flash_wanted;
    printf("[%s] %-44s status=%u want=%d frames=%u (%s)\n", ok ? "PASS" : "FAIL", name, r.status, want,
           r.frames_used, r.message);
    if (ok) g_pass++; else g_fail++;
}

/* Runs answers through the lock decision; returns the check that locks, or 0. */
static const struct ff_pres_times g_times = FF_PRES_DEFAULTS;
static int locks_after(const int *status, int n) {
    int misses = 0;
    for (int i = 0; i < n; i++) if (ff_presence_step(&g_times, &misses, status[i]) == 0) return i + 1;
    return 0;
}
#define LOCKS(...) locks_after((const int[]){ __VA_ARGS__ }, \
    (int)(sizeof((const int[]){ __VA_ARGS__ }) / sizeof(int)))

static void test_presence(void) {
    enum { OK = FF_RESP_OK, GONE = FF_RESP_NO_FACE, OTHER = FF_RESP_NO_MATCH, UNCLEAR = FF_RESP_TIMEOUT };
    printf("=== Lock when away ===\n");
    script(); FRAMES(10, .sim = .87f);
    presence_is("presence_owner_ir_only", FF_RESP_OK);
    g_rgb_fd = -1;
    presence_is("presence_colour_camera_busy", FF_RESP_OK);
    g_rgb_fd = 5;
    g_company = 1;
    script(); FRAMES(10, .sim = .87f, .bystander = 1);
    presence_is("presence_owner_with_a_friend", FF_RESP_OK);
    script(); FRAMES(30, .sim = .05f, .bystander = 1, .posed = 1); FRAMES(1, .sim = .5f, .bystander = 1);
    FRAMES(10, .sim = .05f, .bystander = 1, .posed = 1); FRAMES(1, .sim = .5f, .bystander = 1);
    presence_is("presence_owner_glimpsed_behind_other", FF_RESP_OK);
    script(); FRAMES(30, .sim = .05f, .bystander = 1, .posed = 1); FRAMES(1, .sim = .5f, .bystander = 1);
    presence_is("presence_one_glimpse_is_not_a_miss", FF_RESP_TIMEOUT);
    script(); FRAMES(30, .sim = .05f, .bystander = 1, .posed = 1);
    presence_is("presence_two_strangers", FF_RESP_NO_MATCH);
    g_company = 0;
    script(); FRAMES(60, .sim = ABSENT);
    presence_is("presence_nobody", FF_RESP_NO_FACE);
    script(); FRAMES(20, .sim = ABSENT); FRAMES(1, .sim = .1f, .posed = 1); FRAMES(60, .sim = ABSENT);
    presence_is("presence_one_false_face", FF_RESP_NO_FACE);
    script(); FRAMES(30, .sim = .05f, .posed = 1);
    presence_is("presence_stranger_straight_on", FF_RESP_NO_MATCH);
    script(); FRAMES(30, .sim = .05f, .posed = 1, .turn = .5f);
    presence_is("presence_face_turned_away", FF_RESP_TIMEOUT);
    script(); FRAMES(30, .sim = .33f, .posed = 1);
    presence_is("presence_unclear_match", FF_RESP_TIMEOUT);
    /* As recorded live: the owner alone, in a pose that mostly scores badly. */
    script(); FRAMES(15, .sim = .05f, .posed = 1); FRAMES(1, .sim = .30f, .posed = 1); FRAMES(15, .sim = .05f, .posed = 1);
    presence_is("presence_hint_of_owner_is_not_a_stranger", FF_RESP_TIMEOUT);
    script(); FRAMES(9, .sim = .05f, .posed = 1);
    presence_is("presence_too_few_frames_for_a_stranger", FF_RESP_TIMEOUT);
    script(); FRAMES(12, .sim = .05f, .posed = 1); FRAMES(12, .sim = .05f, .posed = 1, .turn = .5f);
    presence_is("presence_stranger_mostly_turned_away", FF_RESP_TIMEOUT);
    script(); FRAMES(30, .sim = .87f, .posed = 1, .glare = 1);
    presence_is("presence_poor_quality_still_owner", FF_RESP_OK);
    script(); FRAMES(20, .sim = .05f, .posed = 1, .turn = .5f); FRAMES(10, .sim = .87f, .posed = 1);
    presence_is("presence_owner_looks_back", FF_RESP_OK);

    clear_lockout(&g_d, "alice");
    script(); FRAMES(30, .sim = .05f, .posed = 1);
    for (int i = 0; i < 8; i++) presence_is("presence_stranger_again", FF_RESP_NO_MATCH);
    check("presence_never_counts_towards_lockout", find_lockout_entry(&g_d, "alice") == NULL);
    get_lockout_entry(&g_d, "alice", 0.0)->match_fails = 4;
    script(); FRAMES(10, .sim = .87f);
    presence_is("presence_owner_with_failures", FF_RESP_OK);
    check("presence_never_clears_failures", find_lockout_entry(&g_d, "alice")->match_fails == 4);
    clear_lockout(&g_d, "alice");

    int p[2];
    if (pipe(p) != 0 || write(p[1], "x", 1) != 1) abort();
    g_d.listen_fd = p[0];
    presence_is("presence_gives_way_to_sudo", FF_RESP_BUSY);
    g_d.listen_fd = -1;
    close(p[0]); close(p[1]);

    struct ff_pres_times own = { 45, 7 };
    int m = 0;
    check("own_times_used", ff_presence_step(&own, &m, OK) == 45000 && ff_presence_step(&own, &m, GONE) == 7000 &&
          ff_presence_step(&own, &m, OK) == 45000);
    check("times_kept_in_range", ff_pres_clamp(0, FF_PRES_MIN_CHECK_S) == 5 && ff_pres_clamp(-9, FF_PRES_MIN_S) == 1 &&
          ff_pres_clamp(99999, 1) == 3600 && ff_pres_clamp(45, 5) == 45);
    check("lock_after_three_misses", LOCKS(GONE, GONE, GONE) == 3);
    check("lock_on_first_sight_of_someone_else", LOCKS(OK, OTHER) == 2);
    check("no_lock_if_owner_returns", LOCKS(GONE, GONE, OK, GONE, GONE) == 0);
    check("no_lock_when_looking_away", LOCKS(UNCLEAR, UNCLEAR, UNCLEAR, UNCLEAR) == 0);
    check("no_lock_on_camera_or_daemon_trouble",
          LOCKS(FF_RESP_ERROR, FF_RESP_BUSY, FF_RESP_NOT_ENROLLED, FF_RESP_DENIED, FF_RESP_CANCELLED) == 0);
    check("trouble_does_not_forgive_misses", LOCKS(GONE, GONE, FF_RESP_BUSY, GONE) == 4);
}

/* The administrator's cameras.conf against the record made when a face was set up. */
static void test_camera_limits(const char *dir) {
    char cam[160], conf[160];
    struct ff_user_devices dev;
    snprintf(cam, sizeof(cam), "%s/carol.cam", dir);
    snprintf(conf, sizeof(conf), "%s/cameras.conf", dir);
    int ok = ff_campin_save(cam, "/dev/v4l/by-path/none:1.0-video-index0", "/dev/v4l/by-path/none:1.2-video-index0") == 0;
    g_d.cfg.cameras_conf = conf;
    load_user_devices(&g_d, "carol", &dev);
    check("limits_without_a_file", ok && dev.pin == FF_CAMPIN_OK);
    ok = ff_write_public_file(conf, "ir-bits=10\n", 11) == 0;
    load_user_devices(&g_d, "carol", &dev);
    check("limits_naming_no_camera", ok && dev.pin == FF_CAMPIN_OK);
    ok = ff_write_public_file(conf, "ir=5986:2145\n", 13) == 0;
    load_user_devices(&g_d, "carol", &dev);
    check("limits_other_camera_refused", ok && dev.pin == FF_CAMPIN_BAD);
    ok = ff_write_public_file(conf, "ir=what\n", 8) == 0;
    load_user_devices(&g_d, "carol", &dev);
    check("limits_unreadable_file_refused", ok && dev.pin == FF_CAMPIN_BAD);
    g_d.cfg.cameras_conf = NULL;
    (void)unlink(cam);
    (void)unlink(conf);
}

int main(void) {
    g_main = pthread_self();
    char dir[] = "/tmp/fastface-verify-XXXXXX";
    if (!mkdtemp(dir)) return 1;
    if (!freopen("/dev/null", "w", stderr)) return 1; /* daemon log */
    char *av[] = { (char *)"test", NULL };
    if (parse_args(1, av, &g_d.cfg) != 0) return 1;
    g_d.cfg.store_dir = dir;
    g_d.cfg.flash = 1;
    g_d.cfg.options_file = NULL;
    g_d.cfg.devices_dir = dir;
    g_d.cfg.cameras_conf = NULL;
    g_d.cfg.devices_owner = geteuid();
    snprintf(g_d.ir_path, sizeof(g_d.ir_path), "ir");
    snprintf(g_d.rgb_path, sizeof(g_d.rgb_path), "rgb");
    const uint32_t defaults = FF_DEFAULT_FLAGS;
    g_d.config_flags = defaults;
    g_d.listen_fd = -1;

    struct ff_template_store t;
    memset(&t, 0, sizeof(t));
    float e[FF_EMB_DIM] = { 1.0f };
    char tpl[128];
    snprintf(tpl, sizeof(tpl), "%s/alice.fftpl", dir);
    (void)ff_templates_add(&t, 1, e, FF_EMB_DIM);
    if (ff_templates_save(tpl, &t) != 0) return 1;

    test_rules();
    test_options(dir);
    test_camera_limits(dir);
    test_presence();
    printf("=== The owner gets in ===\n");
    script(); FRAMES(8, .sim = .87f);
    expect("owner_lit", 0, FF_RESP_OK, 3);
    script(); FRAMES(10, .sim = .62f, .colour = FF_VP_DARK);
    expect("owner_dark", 0, FF_RESP_OK, 5);
    script(); FRAMES(3, .sim = .87f, .colour = FF_VP_NO_COLOUR); FRAMES(6, .sim = .87f);
    expect("owner_colour_camera_starts_late", 0, FF_RESP_OK, 6);
    script(); FRAMES(2, .sim = .87f, .colour = FF_VP_DARK); FRAMES(6, .sim = .87f);
    expect("owner_colour_exposure_ramps_up", 0, FF_RESP_OK, 5);
    script(); FRAMES(1, .sim = .87f);
    for (int i = 0; i < 5; i++) { FRAMES(1, .sim = .87f, .colour = FF_VP_LIT_NO_FACE); FRAMES(1, .sim = .87f); }
    expect("owner_colour_misses_every_other_frame", 0, FF_RESP_OK, 5);
    script(); FRAMES(2, .sim = .87f); FRAMES(2, .sim = ABSENT); FRAMES(4, .sim = .87f);
    expect("owner_two_frames_not_detected", 0, FF_RESP_OK, 5);
    script(); FRAMES(3, .sim = .30f); FRAMES(8, .sim = .87f);
    expect("owner_turns_to_camera", 0, FF_RESP_OK, 6);
    script(); FRAMES(8, .sim = .87f, .bystander = 1);
    expect("owner_with_someone_behind", 0, FF_RESP_OK, 3);

    printf("=== Colour image arriving after its infrared image ===\n");
    script(); FRAMES(1, .sim = .87f, .colour = FF_VP_NO_COLOUR); FRAMES(1, .sim = .87f, .late = 1); FRAMES(6, .sim = .87f);
    expect("late_colour_image_counts", 0, FF_RESP_OK, 4);
    check("infrared_image_checked_once", g_late_wanted && g_ir_looks == 3);
    check("face_check_flashes", g_flash_wanted);
    script(); FRAMES(1, .sim = .87f, .colour = FF_VP_NO_COLOUR); FRAMES(1, .sim = .87f, .late = 1); FRAMES(1, .sim = .87f);
    expect("still_three_different_images", 0, FF_RESP_TIMEOUT, 0);
    script(); FRAMES(4, .sim = .62f, .colour = FF_VP_DARK); FRAMES(1, .sim = .62f, .late = 1);
    expect("late_image_does_not_finish_a_dark_check", 0, FF_RESP_TIMEOUT, 0);
    script(); FRAMES(1, .sim = .05f, .colour = FF_VP_NO_COLOUR); FRAMES(1, .sim = .87f, .late = 1); FRAMES(2, .sim = .87f);
    expect("late_image_keeps_the_first_verdict", 0, FF_RESP_TIMEOUT, 0);
    script(); FRAMES(1, .sim = .05f, .colour = FF_VP_NO_COLOUR); FRAMES(1, .sim = .87f, .late = 1, .skipped = 1); FRAMES(2, .sim = .87f);
    expect("unseen_infrared_image_is_checked", 0, FF_RESP_OK, 4);
    check("nothing_reused_after_a_skip", g_ir_looks == 4);
    script(); FRAMES(1, .sim = .87f, .colour = FF_VP_NO_COLOUR); FRAMES(1, .sim = .87f, .colour = FF_VP_LIT_NO_FACE, .late = 1); FRAMES(2, .sim = .87f);
    expect("late_image_without_a_face_does_not_count", 0, FF_RESP_TIMEOUT, 0);

    printf("=== Cameras go off, but the answer does not wait ===\n");
    g_stop_ms = 300;
    script(); FRAMES(8, .sim = .87f);
    expect("accepted", 0, FF_RESP_OK, 3);
    check("answer_before_cameras_are_off", g_cams_on_at_answer && !g_cams_on);
    script(); FRAMES(12, .sim = .05f);
    expect("refused", 0, FF_RESP_NO_MATCH, 0);
    check("refusal_waits_for_cameras", !g_cams_on_at_answer);
    g_stop_ms = 0;

    printf("=== Nobody else does ===\n");
    script(); FRAMES(20, .sim = .05f);
    expect("stranger", 0, FF_RESP_NO_MATCH, 0);
    script(); FRAMES(2, .sim = .90f, .glare = 1); FRAMES(28, .sim = .05f);
    expect("photo_then_own_face", 0, FF_RESP_NO_MATCH, 0);
    script(); FRAMES(2, .sim = .90f); FRAMES(28, .sim = .05f, .shift = -120);
    expect("owner_leaves_stranger_elsewhere", 0, FF_RESP_NO_MATCH, 0);
    script(); FRAMES(12, .sim = .05f); FRAMES(2, .sim = .90f); FRAMES(12, .sim = .05f);
    expect("own_face_then_photo_briefly", 0, FF_RESP_NO_MATCH, 0);
    script(); for (int i = 0; i < 12; i++) { FRAMES(1, .sim = .90f); FRAMES(1, .sim = .05f); }
    expect("photo_and_face_alternating", 0, FF_RESP_NO_MATCH, 0);
    script(); FRAMES(30, .sim = .87f, .colour = FF_VP_LIT_NO_FACE);
    expect("lit_but_no_colour_face", 0, FF_RESP_TIMEOUT, 0);
    script(); FRAMES(30, .sim = .87f, .colour = FF_VP_NO_COLOUR);
    expect("colour_camera_stalled", 0, FF_RESP_TIMEOUT, 0);
    script(); FRAMES(20, .sim = .41f, .colour = FF_VP_DARK);
    expect("dark_is_not_more_lenient", 0, FF_RESP_NO_MATCH, 0);
    script(); FRAMES(4, .sim = .62f, .colour = FF_VP_DARK);
    expect("dark_needs_more_frames", 0, FF_RESP_TIMEOUT, 0);
    script(); FRAMES(2, .sim = .87f); FRAMES(1, .sim = .87f, .pause_ms = 900.0);
    expect("long_gap_starts_again", 0, FF_RESP_TIMEOUT, 0);
    g_rgb_fd = -1;
    script(); FRAMES(30, .sim = .87f, .colour = FF_VP_NO_COLOUR);
    expect("colour_camera_missing_or_busy", 0, FF_RESP_ERROR, 0);
    g_rgb_fd = 5;
    g_d.config_flags = FF_DEFAULT_FLAGS & ~FF_FLAG_ALLOW_DARK_IR;
    script(); FRAMES(20, .sim = .87f, .colour = FF_VP_DARK);
    expect("dark_switched_off", 0, FF_RESP_TIMEOUT, 0);
    expect("dark_switched_off_client_asks", FF_FLAG_ALLOW_DARK_IR, FF_RESP_TIMEOUT, 0);
    g_d.config_flags = defaults;

    test_warm(dir);
    test_early(dir);

    printf("=== Lockout ===\n");
    script(); FRAMES(12, .sim = .05f);
    expect_lockout("stranger_locks", 1);
    script(); FRAMES(1, .sim = .90f); FRAMES(11, .sim = .90f, .glare = 1);
    expect_lockout("spoof_with_one_clean_frame_locks", 1);
    script(); FRAMES(2, .sim = .90f, .glare = 1); FRAMES(12, .sim = .05f);
    expect_lockout("photo_then_own_face_locks", 1);
    script(); FRAMES(20, .sim = .87f, .colour = FF_VP_LIT_NO_FACE);
    expect_lockout("missing_colour_face_does_not_lock", 0);
    script(); FRAMES(20, .sim = ABSENT);
    expect_lockout("empty_chair_does_not_lock", 0);
    /* Plasma drops face unlock after a few instant answers, so every try must be a real one. */
    clear_lockout(&g_d, "alice");
    int looked = 1;
    for (int i = 0; i < 6; i++) looked &= verify(0).status == FF_RESP_NO_FACE && g_pos == g_n && g_n > 0;
    check("every_retry_after_misses_looks_again", looked);
    script(); FRAMES(40, .sim = 0.75f, .colour = FF_VP_LIT);
    check("owner_accepted_right_after_misses", verify(0).status == FF_RESP_OK);

    printf("=== Cancelled attempts ===\n");
    script(); FRAMES(100, .sim = .05f);
    check("a_stranger_cancelling_late_gets_5_tries", cancelled_until_locked(98, 50) == 5);
    int early = cancelled_until_locked(10, 200);
    printf("       cancelling at the 10th picture: locked after %d\n", early);
    check("cancelling_early_only_delays_it", early > 5 && early < 100);
    script(); FRAMES(100, .sim = .87f, .glare = 1);
    check("a_fake_cancelling_late_gets_5_tries", cancelled_until_locked(98, 50) == 5);
    check("one_picture_is_no_verdict", cancelled_until_locked(1, 100) == 0);
    script(); FRAMES(100, .sim = ABSENT);
    check("nobody_there", cancelled_until_locked(98, 50) == 0);
    script(); FRAMES(100, .sim = .87f, .colour = FF_VP_LIT_NO_FACE);
    check("the_owner_badly_lit", cancelled_until_locked(98, 50) == 0);
    script(); FRAMES(30, .sim = .05f);
    clear_lockout(&g_d, "alice"); g_hangup = 28;
    for (int i = 0; i < 2; i++) (void)verify(0);
    g_hangup = 0;
    double before = find_lockout_entry(&g_d, "alice")->cut_short_ms;
    script(); FRAMES(20, .sim = .87f);
    check("recognised_starts_afresh", before > 0.0 && verify(0).status == FF_RESP_OK &&
          find_lockout_entry(&g_d, "alice")->cut_short_ms == 0.0);
    clear_lockout(&g_d, "alice");

    printf("=== Remembered cameras ===\n");
    char cam[128], cal[128];
    snprintf(cam, sizeof(cam), "%s/alice.cam", dir);
    snprintf(cal, sizeof(cal), "%s/alice.cal", dir);
    const char *IR_P = "/dev/v4l/by-path/pci-0-usb-0:8:1.2-video-index0";
    const char *RGB_P = "/dev/v4l/by-path/pci-0-usb-0:8:1.0-video-index0";
    script(); FRAMES(8, .sim = .87f);
    check("pin_saved", ff_campin_save(cam, RGB_P, IR_P) == 0);
    expect("owner_with_remembered_cameras", 0, FF_RESP_OK, 3);
    check("only_remembered_cameras_opened", strcmp(g_used_ir, IR_P) == 0 && strcmp(g_used_rgb, RGB_P) == 0);
    g_searches = 0;
    g_rgb_fd = -1;
    expect("remembered_camera_missing", 0, FF_RESP_ERROR, 0);
    check("no_search_for_replacement", g_searches == 0 && strcmp(g_used_rgb, RGB_P) == 0);
    g_rgb_fd = 5;

    /* The user's own calibration is used: one that expects the face elsewhere rejects. */
    struct ff_parallax_cal c = { .magic = FF_CAL_MAGIC, .version = FF_CAL_VERSION, .ax = 0.28f,
                                 .scale_ratio = 1.0f, .tol_x = 0.06f, .tol_y = 0.06f, .tol_scale = 0.3f,
                                 .samples = 20 };
    g_d.has_cal = 1;
    g_d.cal = c;
    expect("shared_calibration_ignored_once_remembered", 0, FF_RESP_OK, 3);
    check("own_calibration_saved", ff_write_public_file(cal, &c, sizeof(c)) == 0);
    expect("own_calibration_applies", 0, FF_RESP_SPOOF, 0);
    g_d.has_cal = 0;
    (void)unlink(cal);
    FILE *cf = fopen(cam, "w");
    if (cf) { fputs("ir=/dev/video7\n", cf); fclose(cf); }
    expect("damaged_record_refuses", 0, FF_RESP_ERROR, 0);
    (void)unlink(cam);
    expect("no_record_still_works", 0, FF_RESP_OK, 3);

    printf("=== Head turn required ===\n");
    script(); FRAMES(8, .sim = .87f);
    expect("not_asked_for", 0, FF_RESP_OK, 3);
    script(); FRAMES(60, .sim = .87f);
    expect("looking_is_not_enough", FF_FLAG_HEAD_TURN, FF_RESP_TIMEOUT, 0);
    check("no_late_images_with_extra_steps", !g_late_wanted);
    check("extra_steps_flash_too", g_flash_wanted);
    script(); FRAMES(4, .sim = .87f, .posed = 1); TURN(.35f, .sim = .87f);
    expect("turn", FF_FLAG_HEAD_TURN, FF_RESP_OK, 14);
    script(); TURN(-.35f, .sim = .87f);
    expect("turn_other_way", FF_FLAG_HEAD_TURN, FF_RESP_OK, 12);
    script(); TURN(.35f, .sim = .62f, .colour = FF_VP_DARK);
    expect("works_in_the_dark", FF_FLAG_HEAD_TURN, FF_RESP_OK, 14);
    /* The colour camera sees no face until after the turn, so the turn must be remembered. */
    script(); TURN(.35f, .sim = .87f, .colour = FF_VP_LIT_NO_FACE); FRAMES(8, .sim = .10f, .posed = 1); FRAMES(8, .sim = .87f, .posed = 1);
    expect("own_face_scoring_badly_mid_turn", FF_FLAG_HEAD_TURN, FF_RESP_OK, 0);
    script(); TURN(.16f, .sim = .87f); TURN(-.02f, .sim = .87f); TURN(.16f, .sim = .87f);
    expect("tilted_print", FF_FLAG_HEAD_TURN, FF_RESP_TIMEOUT, 0);
    script(); FRAMES(8, .sim = .87f, .posed = 1); FRAMES(8, .sim = .87f, .posed = 1, .turn = .35f); FRAMES(8, .sim = .87f, .posed = 1);
    expect("two_photos_of_different_poses", FF_FLAG_HEAD_TURN, FF_RESP_TIMEOUT, 0);
    script(); TURN(.35f, .sim = .87f, .colour = FF_VP_LIT_NO_FACE); FRAMES(3, .sim = .05f, .posed = 1, .shift = -170); FRAMES(12, .sim = .87f, .posed = 1);
    expect("turn_does_not_survive_a_face_change", FF_FLAG_HEAD_TURN, FF_RESP_TIMEOUT, 0);
    script(); TURN(.35f, .sim = .87f, .colour = FF_VP_LIT_NO_FACE); FRAMES(50, .sim = .05f, .posed = 1); FRAMES(12, .sim = .87f, .posed = 1);
    expect("turn_does_not_survive_a_stranger", FF_FLAG_HEAD_TURN, FF_RESP_NO_MATCH, 0);
    script(); TURN(.35f, .sim = .05f);
    expect("stranger_turns", FF_FLAG_HEAD_TURN, FF_RESP_NO_MATCH, 0);

    printf("=== Raised hand, alone and with a head turn ===\n");
    const uint32_t both = FF_FLAG_GESTURE_CONFIRM | FF_FLAG_HEAD_TURN;
    script(); FRAMES(5, .sim = .87f); FRAMES(24, .sim = .87f, .hand = 1);
    expect("hand", FF_FLAG_GESTURE_CONFIRM, FF_RESP_OK, 27);
    script(); FRAMES(5, .sim = .87f); FRAMES(12, .sim = .87f, .hand = 1); FRAMES(20, .sim = .87f);
    expect("hand_too_short", FF_FLAG_GESTURE_CONFIRM, FF_RESP_TIMEOUT, 0);
    script(); FRAMES(24, .sim = .87f, .posed = 1, .hand = 1); FRAMES(10, .sim = .87f, .posed = 1); TURN(.35f, .sim = .87f);
    expect("hand_lowered_then_turn", both, FF_RESP_OK, 48);
    check("hand_reported_before_the_turn", g_hand_told == 1);
    check("and_not_asked_for_again", g_told_raise == 0);
    script(); TURN(.35f, .sim = .87f); FRAMES(5, .sim = .87f, .posed = 1); FRAMES(24, .sim = .87f, .posed = 1, .hand = 1);
    expect("turn_then_hand", both, FF_RESP_OK, 0);
    script(); FRAMES(24, .sim = .87f, .posed = 1, .hand = 1); FRAMES(6, .sim = .10f, .posed = 1); TURN(.35f, .sim = .87f);
    expect("hand_survives_a_badly_scoring_moment", both, FF_RESP_OK, 0);
    script(); FRAMES(60, .sim = .87f, .posed = 1, .hand = 1);
    expect("hand_without_turn", both, FF_RESP_TIMEOUT, 0);
    script(); TURN(.35f, .sim = .87f); FRAMES(30, .sim = .87f, .posed = 1);
    expect("turn_without_hand", both, FF_RESP_TIMEOUT, 0);
    script(); FRAMES(24, .sim = .87f, .posed = 1, .hand = 1); FRAMES(3, .sim = .05f, .posed = 1, .shift = -170); TURN(.35f, .sim = .87f); FRAMES(10, .sim = .87f, .posed = 1);
    expect("hand_does_not_survive_a_face_change", both, FF_RESP_TIMEOUT, 0);
    check("and_is_asked_for_again", g_hand_told == 1 && g_told_raise == 1);
    script(); FRAMES(24, .sim = .87f, .posed = 1, .hand = 1); FRAMES(50, .sim = .05f, .posed = 1); TURN(.35f, .sim = .87f); FRAMES(40, .sim = .87f, .posed = 1);
    expect("hand_does_not_survive_a_stranger", both, FF_RESP_TIMEOUT, 0);
    script(); FRAMES(40, .sim = .05f, .hand = 1);
    expect("strangers_hand", FF_FLAG_GESTURE_CONFIRM, FF_RESP_NO_MATCH, 0);
    script(); FRAMES(24, .sim = .87f, .hand = 1, .glare = 1); FRAMES(3, .sim = .05f, .shift = -170); FRAMES(40, .sim = .87f, .hand = 1);
    check("hand_seen_before_the_face_restarts", verify(FF_FLAG_GESTURE_CONFIRM).status == FF_RESP_OK && g_hand_told == 1);
    check("is_asked_for_once_more", g_told_raise == 1);

    printf("=== One raised hand, one approval ===\n");
    script(); FRAMES(30, .sim = .87f, .hand = 1);
    expect("first_request", FF_FLAG_GESTURE_CONFIRM, FF_RESP_OK, 27);
    check("not_told_to_lower_the_first_time", g_told_wait + g_told_lower + g_told_raise == 0);
    check("a_second_one_right_after_is_not_approved", verify(FF_FLAG_GESTURE_CONFIRM).status == FF_RESP_TIMEOUT);
    check("told_to_lower_it", g_told_wait == 1 && g_told_lower == 1 && g_told_raise == 0);
    check("nor_a_third", verify(FF_FLAG_GESTURE_CONFIRM).status == FF_RESP_TIMEOUT);
    script(); FRAMES(10, .sim = .87f, .hand = 1); FRAMES(6, .sim = .87f); FRAMES(30, .sim = .87f, .hand = 1);
    check("missed_for_a_moment_is_not_lowered", verify(FF_FLAG_GESTURE_CONFIRM).status == FF_RESP_TIMEOUT);
    script(); FRAMES(10, .sim = .87f, .hand = 1); FRAMES(6, .sim = .87f); FRAMES(1, .sim = .87f, .hand = 1);
    FRAMES(6, .sim = .87f); FRAMES(30, .sim = .87f, .hand = 1);
    check("two_short_moments_do_not_add_up", verify(FF_FLAG_GESTURE_CONFIRM).status == FF_RESP_TIMEOUT);
    script(); FRAMES(10, .sim = .87f, .hand = 1); FRAMES(45, .sim = ABSENT); FRAMES(30, .sim = .87f, .hand = 1);
    check("out_of_view_is_not_lowered", verify(FF_FLAG_GESTURE_CONFIRM).status == FF_RESP_TIMEOUT);
    script(); FRAMES(20, .sim = .87f, .hand = 1);
    check("the_face_alone_is_not_affected", verify(0).status == FF_RESP_OK);
    check("and_hears_nothing_of_hands", g_told_wait + g_told_lower + g_told_raise == 0);
    script(); FRAMES(10, .sim = .87f, .hand = 1); FRAMES(35, .sim = .87f); FRAMES(30, .sim = .87f, .hand = 1);
    check("lowered_and_raised_again", verify(FF_FLAG_GESTURE_CONFIRM).status == FF_RESP_OK);
    check("told_to_lower_then_quiet_then_to_raise", g_told_lower == 1 && g_told_wait == 2 && g_told_raise == 1);
    script(); FRAMES(5, .sim = .87f, .hand = 1); FRAMES(9, .sim = .87f); FRAMES(30, .sim = .87f, .hand = 1);
    check("a_quarter_of_a_second_is_enough_in_colour", verify(FF_FLAG_GESTURE_CONFIRM).status == FF_RESP_OK);
    script(); FRAMES(4, .sim = .87f, .colour = FF_VP_NO_COLOUR); FRAMES(5, .sim = .87f); FRAMES(30, .sim = .87f, .hand = 1);
    check("colour_may_start_late", verify(FF_FLAG_GESTURE_CONFIRM).status == FF_RESP_OK && g_told_lower == 0);
    script(); FRAMES(8, .sim = .87f, .colour = FF_VP_NO_COLOUR); FRAMES(1, .sim = .87f); FRAMES(30, .sim = .87f, .hand = 1);
    check("one_image_in_colour_is_not_enough", verify(FF_FLAG_GESTURE_CONFIRM).status == FF_RESP_TIMEOUT);
    script(); FRAMES(5, .sim = .87f, .colour = FF_VP_DARK, .hand = 1); FRAMES(20, .sim = .87f, .colour = FF_VP_DARK);
    FRAMES(30, .sim = .87f, .colour = FF_VP_DARK, .hand = 1);
    check("but_not_in_the_dark", verify(FF_FLAG_GESTURE_CONFIRM).status == FF_RESP_TIMEOUT);
    script(); FRAMES(5, .sim = .87f, .colour = FF_VP_DARK, .hand = 1); FRAMES(35, .sim = .87f, .colour = FF_VP_DARK);
    FRAMES(30, .sim = .87f, .colour = FF_VP_DARK, .hand = 1);
    check("a_second_is", verify(FF_FLAG_GESTURE_CONFIRM).status == FF_RESP_OK);
    script(); FRAMES(40, .sim = .87f); FRAMES(30, .sim = .87f, .hand = 1);
    check("already_lowered", verify(FF_FLAG_GESTURE_CONFIRM).status == FF_RESP_OK);
    check("not_told_to_lower_it_then", g_told_wait == 1 && g_told_lower == 0 && g_told_raise == 1);
    script(); FRAMES(30, .sim = .87f, .hand = 2); FRAMES(30, .sim = .87f, .hand = 1);
    check("a_palm_seen_on_a_sleeve_is_not_a_hand_up", verify(FF_FLAG_GESTURE_CONFIRM).status == FF_RESP_OK && g_told_lower == 0);
    script(); FRAMES(100, .sim = .87f, .hand = 2);
    check("and_never_approves", verify(FF_FLAG_GESTURE_CONFIRM).status == FF_RESP_TIMEOUT);
    script(); FRAMES(1, .sim = .87f, .hand = 1); FRAMES(40, .sim = .87f); FRAMES(30, .sim = .87f, .hand = 1);
    check("nothing_said_of_a_hand_going_down", verify(FF_FLAG_GESTURE_CONFIRM).status == FF_RESP_OK && g_told_lower == 0);
    g_d.hand_used_ms = ff_now_ms() - FF_HAND_AGAIN_MS;
    script(); FRAMES(30, .sim = .87f, .hand = 1);
    check("a_hand_already_up_later_on_is_fine", verify(FF_FLAG_GESTURE_CONFIRM).status == FF_RESP_OK);
    g_d.hand_used_ms = 0.0;

    struct ff_liveness_ctx dirty;
    memset(&dirty, 0xAB, sizeof(dirty));
    ff_liveness_reset(&dirty);
    int clean = dirty.has_cal == 0 && dirty.count == 0;
    printf("[%s] liveness_reset_ignores_old_memory\n", clean ? "PASS" : "FAIL");
    if (clean) g_pass++; else g_fail++;

    (void)unlink(tpl);
    (void)rmdir(dir);
    printf("\nSummary: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
