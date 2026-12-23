/*
 * End-to-end tests of the accept / reject decision: the daemon's real handle_verify and
 * liveness code, fed scripted frames. Only cameras and neural networks are replaced.
 */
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
};

static struct step g_steps[160];
static int g_company, g_embeds;
static int g_n, g_pos, g_rgb_fd = 5, g_pass, g_fail, g_searches;
static char g_used_ir[FF_PATH_MAX], g_used_rgb[FF_PATH_MAX];
static double g_t;
static struct ff_face_det g_ir, g_rgb;
static struct ff_daemon g_d;

int __wrap_ff_cam_ring_start(struct ff_cam_ring *r, const char *a, const char *b, double d);
int __wrap_ff_cam_ring_pop(struct ff_cam_ring *r, struct ff_frame_pair *o, int t);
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
    r->rgb.fd = g_rgb_fd;
    g_pos = 0;
    g_t = 1000.0;
    return 0;
}
void __wrap_ff_cam_ring_stop(struct ff_cam_ring *r) { (void)r; }
int __wrap_ff_v4l2_discover(char *a, size_t an, char *b, size_t bn) {
    g_searches++;
    snprintf(a, an, "rgb");
    snprintf(b, bn, "ir");
    return 0;
}

int __wrap_ff_cam_ring_pop(struct ff_cam_ring *r, struct ff_frame_pair *o, int t) {
    (void)r; (void)t;
    if (g_pos >= g_n) return -1;
    int i = g_pos++;
    const struct step *s = &g_steps[i];
    memset(o, 0, sizeof(*o));
    g_t += 33.3 + s->pause_ms;
    g_ir = make_ir_det((float)i * 1.5f + (float)s->shift, (float)i * 0.6f, (float)(i % 8) * 1.2f, (float)(i % 8));
    if (s->posed) {
        g_ir = make_ir_det((float)(i % 3) * 0.5f + (float)s->shift, 0.0f, 0.0f, 0.0f);
        g_ir.kps[2][0] += s->turn * 80.0f; /* eyes are 80 px apart */
    }
    g_rgb = make_rgb_det_for_offset(&g_ir, 0.0f, 0.0f, 1.0f);
    o->has_ir = 1;
    o->ir_w = IR_W; o->ir_h = IR_H; o->ir_bytesperline = IR_W;
    o->ir_ktime_ms = g_t;
    o->ir_luma = 100.0;
    fill_realistic_ir(o->ir, &g_ir, (float)(i % 8) * 0.8f, (float)i * 0.4f, 0);
    if (s->glare) {
        for (int y = (int)g_ir.y; y < (int)(g_ir.y + g_ir.h) && y < (int)IR_H; y++)
            for (int x = (int)g_ir.x; x < (int)(g_ir.x + g_ir.w * 0.34f) && x < (int)IR_W; x++)
                if (x >= 0) o->ir[(size_t)y * IR_W + (size_t)x] = 255;
    }
    if (s->colour == FF_VP_LIT || s->colour == FF_VP_LIT_NO_FACE) {
        o->has_rgb = 1;
        o->rgb_w = RGB_W; o->rgb_h = RGB_H; o->rgb_bytesperline = RGB_W * 2u;
        o->rgb_luma = 90.0;
        fill_realistic_yuyv(o->rgb, &g_rgb, (float)i * 0.4f);
    } else {
        o->rgb_dark = s->colour == FF_VP_DARK;
    }
    return 1;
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
    const struct step *s = &g_steps[g_pos - 1];
    return s->sim <= ABSENT ? 0 : put_dets(&g_ir, o, s->bystander);
}
int __wrap_ff_detect_yuyv(struct ff_face_pipe *p, const uint8_t *g, uint32_t w, uint32_t h, uint32_t b,
                          float t, struct ff_face_det *o, int m) {
    (void)p; (void)g; (void)w; (void)h; (void)b; (void)t; (void)m;
    const struct step *s = &g_steps[g_pos - 1];
    return s->colour != FF_VP_LIT ? 0 : put_dets(&g_rgb, o, s->bystander);
}
int __wrap_ff_rec_embed_112(struct ff_face_pipe *p, const uint8_t *c, float *e) {
    (void)p; (void)c;
    memset(e, 0, FF_EMB_DIM * sizeof(*e));
    float s = g_steps[g_pos - 1].sim;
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
    if (!g_steps[g_pos - 1].hand) return 0;
    memset(o, 0, sizeof(*o));
    float cx = f->x + 2.0f * f->w, cy = f->y + f->h;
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
static int g_hand_told; /* times the caller was told of a raised hand before the end */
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
    memcpy(q.user, "alice", 6);
    init_response(&g_d, &r);
    handle_verify(&g_d, sv[0], &q, &r);
    struct ff_response prog;
    g_hand_told = 0;
    while (recv(sv[1], &prog, sizeof(prog), MSG_DONTWAIT) == (ssize_t)sizeof(prog)) {
        g_hand_told += prog.status == FF_RESP_PROGRESS && (prog.flags & FF_RESP_FLAG_HAND_SEEN) != 0;
    }
    close(sv[0]);
    close(sv[1]);
    return r;
}

/* max_frame: latest frame at which acceptance is still quick enough (0 = don't care). */
static void expect(const char *name, uint32_t flags, int status, int max_frame) {
    clear_lockout(&g_d, "alice");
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
        struct ff_cooldown_entry *e = find_cooldown_entry(&g_d, "alice");
        if (e) e->cooldown_until_ms = 0.0;
        r = verify(0);
        if (r.status == FF_RESP_LOCKED_OUT || r.status == FF_RESP_OK) break;
    }
    int locked = r.status == FF_RESP_LOCKED_OUT;
    int ok = locked == want_locked && r.status != FF_RESP_OK;
    printf("[%s] %-44s locked=%d want=%d after %d attempts (%s)\n", ok ? "PASS" : "FAIL", name,
           locked, want_locked, n - 1, r.message);
    if (ok) g_pass++; else g_fail++;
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
    handle_presence(&g_d, sv[0], &q, &r);
    close(sv[0]);
    close(sv[1]);
    int ok = r.status == want && !g_used_rgb[0] && !r.auth_token[0];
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
    check("presence_never_counts_towards_lockout", find_cooldown_entry(&g_d, "alice") == NULL);
    get_cooldown_entry(&g_d, "alice", 0.0)->match_fails = 4;
    script(); FRAMES(10, .sim = .87f);
    presence_is("presence_owner_with_failures", FF_RESP_OK);
    check("presence_never_clears_failures", find_cooldown_entry(&g_d, "alice")->match_fails == 4);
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

int main(void) {
    char dir[] = "/tmp/fastface-verify-XXXXXX";
    if (!mkdtemp(dir)) return 1;
    if (!freopen("/dev/null", "w", stderr)) return 1; /* daemon log */
    char *av[] = { (char *)"test", NULL };
    if (parse_args(1, av, &g_d.cfg) != 0) return 1;
    g_d.cfg.store_dir = dir;
    g_d.cfg.devices_dir = dir;
    g_d.cfg.devices_owner = geteuid();
    snprintf(g_d.ir_path, sizeof(g_d.ir_path), "ir");
    snprintf(g_d.rgb_path, sizeof(g_d.rgb_path), "rgb");
    const uint32_t defaults = FF_FLAG_SSH_BYPASS | FF_FLAG_ALLOW_DARK_IR;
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
    g_d.config_flags = FF_FLAG_SSH_BYPASS;
    script(); FRAMES(20, .sim = .87f, .colour = FF_VP_DARK);
    expect("dark_switched_off", 0, FF_RESP_TIMEOUT, 0);
    expect("dark_switched_off_client_asks", FF_FLAG_ALLOW_DARK_IR, FF_RESP_TIMEOUT, 0);
    g_d.config_flags = defaults;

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
    script(); FRAMES(24, .sim = .87f, .posed = 1, .hand = 1); FRAMES(50, .sim = .05f, .posed = 1); TURN(.35f, .sim = .87f); FRAMES(40, .sim = .87f, .posed = 1);
    expect("hand_does_not_survive_a_stranger", both, FF_RESP_TIMEOUT, 0);
    script(); FRAMES(40, .sim = .05f, .hand = 1);
    expect("strangers_hand", FF_FLAG_GESTURE_CONFIRM, FF_RESP_NO_MATCH, 0);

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
