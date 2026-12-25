/* Measures three possible liveness cues on recordings made in flash mode. It decides nothing.
 *   cue_replay selftest                      check the measuring functions on made-up pictures
 *   cue_replay measure IR [RGB LIST] [-v]    measure one clip; -v prints every lit picture
 *   -c   take the face's place from the colour picture instead of the lit-minus-unlit one
 *   -b N use N as the lit pictures' extra black level instead of estimating it
 * LIST has a line per image: "ir|rgb <ms>". Raw files: infrared 640x360 grey, colour 640x480 YUYV.
 * Coordinates "u, v" are in eye distances: u along the eyes, v down the face, 0,0 between the eyes. */
#include "face_pipe.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 640
#define H 360
#define N (W * H)
#define CW 640
#define CH 480
#define CBYTES (CW * CH * 2)
#define MAXV 512
#define NBAND 3
#define MIN_RELIABLE 0.3   /* least agreement between two neighbouring pictures for a band to count */

/* ---------- small helpers ---------- */

struct vals { int n; double v[MAXV]; };

static void add(struct vals *s, double x) { if (s->n < MAXV) s->v[s->n++] = x; }

static int by_double(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static double pct(const struct vals *s, double p) {
    static double t[MAXV];
    if (!s->n) return NAN;
    memcpy(t, s->v, (size_t)s->n * sizeof(*t));
    qsort(t, (size_t)s->n, sizeof(*t), by_double);
    double at = p * (s->n - 1);
    int i = (int)at;
    return i + 1 < s->n ? t[i] + (at - i) * (t[i + 1] - t[i]) : t[i];
}

static void show(const char *name, const struct vals *s) {
    if (!s->n) { printf("  %-40s none measured\n", name); return; }
    printf("  %-40s n %3d  median %7.2f  quarter %7.2f to %7.2f  all %7.2f to %7.2f\n",
           name, s->n, pct(s, .5), pct(s, .25), pct(s, .75), pct(s, 0), pct(s, 1));
}

static int by_float(const void *a, const void *b) {
    float x = *(const float *)a, y = *(const float *)b;
    return (x > y) - (x < y);
}

static void blur(const float *in, float *out, double sigma) {
    static float t[N];
    float k[80];
    int r = (int)ceil(3.5 * sigma);
    double sum = 0;
    for (int i = 0; i <= r; i++) { k[i] = (float)exp(-.5 * i * i / (sigma * sigma)); sum += i ? 2 * k[i] : k[i]; }
    for (int i = 0; i <= r; i++) k[i] = (float)(k[i] / sum);
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            float s = in[y * W + x] * k[0];
            for (int i = 1; i <= r; i++)
                s += k[i] * (in[y * W + (x - i < 0 ? 0 : x - i)] + in[y * W + (x + i >= W ? W - 1 : x + i)]);
            t[y * W + x] = s;
        }
    for (int y = 0; y < H; y++) {
        float *o = out + y * W;
        for (int x = 0; x < W; x++) o[x] = t[y * W + x] * k[0];
        for (int i = 1; i <= r; i++) {
            const float *a = t + (y - i < 0 ? 0 : y - i) * W, *b = t + (y + i >= H ? H - 1 : y + i) * W;
            for (int x = 0; x < W; x++) o[x] += k[i] * (a[x] + b[x]);
        }
    }
}

/* ---------- pictures ---------- */

/* Extra brightness that the lit picture has everywhere, even where the camera's light does not
 * reach: the darkest thousandth of the smoothed difference. Too high if the light reaches all.
 * Clipped places are left out: their difference is too small. */
static double black_level(const float *diff, const uint8_t *raw) {
    static float s[N], hot[N];
    int n = 0;
    for (int i = 0; i < N; i++) hot[i] = raw[i] >= 250;
    blur(hot, s, 2.0);
    memcpy(hot, s, sizeof(hot));
    blur(diff, s, 2.0);
    for (int i = 0; i < N; i++) if (hot[i] < .001f) s[n++] = s[i];
    qsort(s, (size_t)n, sizeof(*s), by_float);
    return n ? s[n / 1000] : 0;
}

/* Colour brightness on the infrared picture's grid, averaged over the same patch of the scene
 * (4/3 colour pixels). Outside the colour picture: 0. */
static void colour_to_ir(const uint8_t *yuyv, float *out) {
    static float t[CH * W];
    memset(t, 0, sizeof(t));
    memset(out, 0, N * sizeof(*out));
    for (int pass = 0; pass < 2; pass++)
        for (int o = 0; o < (pass ? H : W); o++) {
            double c = pass ? 240 + (o - 180) / .75 : 320 + (o - 320) / .75;
            double lo = c - 2. / 3, hi = c + 2. / 3;
            int size = pass ? CH : CW;
            if (lo < -.5 || hi > size - .5) continue;
            for (int i = (int)floor(lo + .5); i <= (int)floor(hi + .5) && i < size; i++) {
                double a = fmax(lo, i - .5), b = fmin(hi, i + .5);
                float w = (float)((b - a) * .75);
                if (b <= a) continue;
                if (!pass) for (int y = 0; y < CH; y++) t[y * W + o] += w * yuyv[y * CW * 2 + i * 2];
                else for (int x = 0; x < W; x++) out[o * W + x] += w * t[i * W + x];
            }
        }
}

struct face { float k[5][2]; double ed, cx, cy, ux, uy; };

static void face_from(struct face *f, const float k[5][2]) {
    memcpy(f->k, k, sizeof(f->k));
    double dx = k[1][0] - k[0][0], dy = k[1][1] - k[0][1];
    f->ed = hypot(dx, dy);
    f->ux = dx / f->ed;
    f->uy = dy / f->ed;
    f->cx = (k[0][0] + k[1][0]) / 2;
    f->cy = (k[0][1] + k[1][1]) / 2;
}

static void to_px(const struct face *f, double u, double v, double *x, double *y) {
    *x = f->cx + f->ed * (u * f->ux - v * f->uy);
    *y = f->cy + f->ed * (u * f->uy + v * f->ux);
}

/* Median in a round patch; NAN if it leaves the picture or over 2% of it is clipped in `raw`. */
static double patch(const float *im, const uint8_t *raw, double x, double y, double r) {
    static float v[4096];
    int n = 0, hot = 0;
    if (x - r < 0 || y - r < 0 || x + r > W - 1 || y + r > H - 1) return NAN;
    for (int j = (int)ceil(y - r); j <= y + r; j++)
        for (int i = (int)ceil(x - r); i <= x + r; i++) {
            if (hypot(i - x, j - y) > r || n >= 4096) continue;
            if (raw && raw[j * W + i] >= 250) hot++;
            v[n++] = im[j * W + i];
        }
    if (!n || hot * 50 > n) return NAN;
    qsort(v, (size_t)n, sizeof(*v), by_float);
    return v[n / 2];
}

/* ---------- cue 1: point of light in the eye ---------- */

struct glint { double peak, around, ring, x, y; int size; };

/* The brightest point within r, the median there, the median of a ring 4-6 pixels from the
 * point, and how many connected-by-distance pixels are over half of its height. */
static int find_glint(const float *im, double cx, double cy, double r, struct glint *g) {
    static float v[4096], q[256];
    int n = 0, m = 0;
    memset(g, 0, sizeof(*g));
    g->peak = -1e9;
    if (cx - r < 8 || cy - r < 8 || cx + r > W - 9 || cy + r > H - 9) return -1;
    for (int y = (int)ceil(cy - r); y <= cy + r; y++)
        for (int x = (int)ceil(cx - r); x <= cx + r && n < 4096; x++) {
            float p = im[y * W + x];
            v[n++] = p;
            if (p > g->peak) { g->peak = p; g->x = x; g->y = y; }
        }
    if (!n) return -1;
    qsort(v, (size_t)n, sizeof(*v), by_float);
    g->around = v[n / 2];
    for (int j = -6; j <= 6; j++)
        for (int i = -6; i <= 6; i++)
            if (hypot(i, j) >= 4 && hypot(i, j) <= 6) q[m++] = im[((int)g->y + j) * W + (int)g->x + i];
    qsort(q, (size_t)m, sizeof(*q), by_float);
    g->ring = q[m / 2];
    for (int j = -4; j <= 4; j++)
        for (int i = -4; i <= 4; i++)
            g->size += im[((int)g->y + j) * W + (int)g->x + i] > (g->peak + g->ring) / 2;
    return 0;
}

/* ---------- cue 3: fine detail by size ---------- */

/* Three bands of detail (blur widths 0.7-1.4, 1.4-2.8, 2.8-5.6 pixels) divided by the local
 * brightness, so overall brightness and tone do not matter. */
struct bands { float b[NBAND][N], mean[N]; };

static void split(const float *im, struct bands *o) {
    static float g[NBAND + 1][N];
    for (int i = 0; i <= NBAND; i++) blur(im, g[i], .7 * (1 << i));
    blur(im, o->mean, 12.0);
    for (int i = 0; i < NBAND; i++)
        for (int p = 0; p < N; p++) o->b[i][p] = o->mean[p] > 1 ? (g[i][p] - g[i + 1][p]) / o->mean[p] : 0;
}

/* Mean product over a region: of a picture with the next one it is the detail both share, which
 * leaves out the noise. */
static double shared(const float *a, const float *b, const uint8_t *mask) {
    double s = 0;
    int n = 0;
    for (int i = 0; i < N; i++) if (mask[i]) { s += (double)a[i] * b[i]; n++; }
    return n ? s / n : 0;
}

/* Infrared detail over colour detail (amplitude) in one band, NAN when either is mostly noise. */
static double detail_ratio(const float *a, const float *a2, const float *c, const float *c2,
                           const uint8_t *mask, double *ra, double *rc) {
    double ea = shared(a, a2, mask), ec = shared(c, c2, mask);
    double na = sqrt(shared(a, a, mask) * shared(a2, a2, mask)), nc = sqrt(shared(c, c, mask) * shared(c2, c2, mask));
    *ra = na > 0 ? ea / na : 0;
    *rc = nc > 0 ? ec / nc : 0;
    return *ra > MIN_RELIABLE && *rc > MIN_RELIABLE ? sqrt(ea / ec) : NAN;
}

/* How far infrared detail lies from the same colour detail: the shift (up to 4 pixels) with the
 * highest correlation. Returns that correlation; *here is the one without a shift. */
static double best_shift(const float *a, const float *c, const uint8_t *mask, int *bx, int *by, double *here) {
    double best = -2;
    for (int dy = -4; dy <= 4; dy++)
        for (int dx = -4; dx <= 4; dx++) {
            double aa = 0, cc = 0, ac = 0;
            for (int y = 4; y < H - 4; y++)
                for (int x = 4; x < W - 4; x++) {
                    if (!mask[y * W + x]) continue;
                    double p = a[y * W + x], q = c[(y + dy) * W + x + dx];
                    aa += p * p; cc += q * q; ac += p * q;
                }
            double r = ac / sqrt(aa * cc + 1e-30);
            if (r > best) { best = r; *bx = dx; *by = dy; }
            if (!dx && !dy) *here = r;
        }
    return best;
}

enum { R_FOREHEAD, R_CHEEKS, R_EYES, R_CLOTHES, R_BACK, NREG };
static const char *const reg_name[NREG] = { "forehead", "cheeks", "eyes and brows", "below the chin", "background" };

static int in_region(int r, double u, double v) {
    double a = fabs(u);
    switch (r) {
    case R_FOREHEAD: return a < .45 && v > -.75 && v < -.45;
    case R_CHEEKS:   return a > .35 && a < .75 && v > .4 && v < .8;
    case R_EYES:     return a < .85 && v > -.4 && v < .15;
    case R_CLOTHES:  return a < 2 && v > 2.6;
    default:         return (a > 1.9 && v < 1.2) || v < -2.0;
    }
}

/* ---------- one lit picture ---------- */

struct shot {
    float diff[N], lit[N], unlit[N], col[N];
    uint8_t raw[N];
    struct face f;
    int ok, has_col;
};

static struct {
    struct vals ed, black, skin, spot[2], over[2], raw_ratio[2], unlit_spot[2], unlit_over[2], size[2], x[2], y[2], apart, ctrl;
    int eyes_both, eyes_n, ctrl_n, unlit_n, unlit_seen;
    struct vals nose, outer, prof[9], cprof[9], uprof[9], fore, chin, lr, fall, cfall, away;
    int fall_skip;
    struct vals rat[3][NREG][NBAND], rel[3][NREG][NBAND], crel[NREG][NBAND], soft[3][NREG], alike[NREG][NBAND], move;
    struct vals skin_vs[3][2][NREG]; /* forehead and cheeks apart: either may be too noisy */
    struct vals sh, sx, sy, shere, ctrl_max, clip_h;
    int point_clipped, faint;
    int noisy[3][NREG][NBAND], small[NREG], pairs, moved;
} g;

static const double prof_u[9] = { -1.0, -.8, -.6, -.4, 0, .4, .6, .8, 1.0 };
static int verbose;

#define SPOT_MIN 0.5 /* only for counting: point over its ring, as a part of cheek brightness */

static void eyes(const struct shot *s) {
    const struct face *f = &s->f;
    double r = f->ed * .13, x, y, cheek[2];
    for (int i = 0; i < 2; i++) {
        to_px(f, i ? .45 : -.45, .55, &x, &y);
        cheek[i] = patch(s->diff, NULL, x, y, f->ed * .1);
    }
    double skin = (cheek[0] + cheek[1]) / 2;
    if (!(skin > 5)) { g.faint++; return; }
    add(&g.skin, skin);
    struct glint e[2], n;
    if (find_glint(s->diff, f->k[0][0], f->k[0][1], r, &e[0]) || find_glint(s->diff, f->k[1][0], f->k[1][1], r, &e[1])) return;
    int both = 1;
    g.eyes_n++;
    for (int i = 0; i < 2; i++) {
        double h = (e[i].peak - e[i].ring) / skin;
        both &= h > SPOT_MIN;
        g.point_clipped += s->raw[(int)e[i].y * W + (int)e[i].x] >= 250;
        add(&g.spot[i], h);
        add(&g.over[i], e[i].peak / fmax(e[i].around, 1));
        add(&g.size[i], e[i].size);
        add(&g.x[i], (e[i].x - f->k[i][0]) / f->ed);
        add(&g.y[i], (e[i].y - f->k[i][1]) / f->ed);
        if (!find_glint(s->lit, f->k[i][0], f->k[i][1], r, &n)) add(&g.raw_ratio[i], n.peak / fmax(n.around, 1));
        if (!find_glint(s->unlit, f->k[i][0], f->k[i][1], r, &n)) {
            /* Against the same skin seen without the flash, and in grey levels. */
            double us[2];
            for (int c = 0; c < 2; c++) { to_px(f, c ? .45 : -.45, .55, &x, &y); us[c] = patch(s->unlit, NULL, x, y, f->ed * .1); }
            add(&g.unlit_over[i], n.peak - n.ring);
            add(&g.unlit_spot[i], (n.peak - n.ring) / fmax((us[0] + us[1]) / 2, 1));
            g.unlit_n++;
            g.unlit_seen += n.peak - n.ring > SPOT_MIN * skin;
        }
    }
    g.eyes_both += both;
    double ex = (e[1].x - e[0].x) / f->ed, ey = (e[1].y - e[0].y) / f->ed;
    add(&g.apart, hypot(ex, ey));
    /* The same search where no eye is. */
    static const double cu[4] = { -.45, .45, 0, 0 }, cv[4] = { .55, .55, -.55, 0 };
    double most = 0;
    for (int i = 0; i < 4; i++) {
        to_px(f, cu[i], cv[i], &x, &y);
        if (find_glint(s->diff, x, y, r, &n)) continue;
        double h = (n.peak - n.ring) / skin;
        add(&g.ctrl, h);
        g.ctrl_n += h > SPOT_MIN;
        most = fmax(most, n.peak - n.ring);
    }
    add(&g.ctrl_max, fmin(e[0].peak - e[0].ring, e[1].peak - e[1].ring) / fmax(most, 1));
    if (verbose)
        printf("   eyes: point %.0f/%.0f ring %.0f/%.0f around %.0f/%.0f skin %.0f size %d/%d\n",
               e[0].peak, e[1].peak, e[0].ring, e[1].ring, e[0].around, e[1].around, skin, e[0].size, e[1].size);
}

/* Brightness along a line across the face just below the eyes, over the inner cheeks' mean.
 * Returns that mean, or 0 when it cannot be measured. */
static double profile(const float *im, const uint8_t *raw, const struct face *f, double p[9]) {
    double x, y;
    for (int i = 0; i < 9; i++) {
        to_px(f, prof_u[i], .5, &x, &y);
        if (i == 4) { x = f->k[2][0]; y = f->k[2][1]; }
        p[i] = patch(im, raw, x, y, f->ed * .08);
    }
    double in = (p[3] + p[5]) / 2;
    if (!(in > 5)) return 0;
    for (int i = 0; i < 9; i++) p[i] /= in;
    return in;
}

static void light_fall(const struct shot *s) {
    double p[9], c[9], x, y;
    const struct face *f = &s->f;
    double in = profile(s->diff, s->raw, f, p);
    if (!(in > 0) || isnan(p[4]) || isnan(p[1]) || isnan(p[7])) { g.fall_skip++; return; }
    for (int i = 0; i < 9; i++) if (!isnan(p[i])) add(&g.prof[i], p[i]);
    add(&g.nose, p[4]);
    double out = (p[1] + p[7]) / 2;
    add(&g.outer, out);
    add(&g.fall, p[4] / out);
    add(&g.lr, p[1] / p[7]);
    add(&g.away, hypot(f->k[2][0] - W / 2, f->k[2][1] - H / 2));
    to_px(f, 0, -.55, &x, &y);
    double q = patch(s->diff, s->raw, x, y, f->ed * .08);
    if (!isnan(q)) add(&g.fore, q / in);
    to_px(f, 0, 1.6, &x, &y);
    q = patch(s->diff, s->raw, x, y, f->ed * .08);
    if (!isnan(q)) add(&g.chin, q / in);
    if (s->has_col && profile(s->col, NULL, f, c) > 0) {
        for (int i = 0; i < 9; i++) if (!isnan(c[i])) add(&g.cprof[i], c[i]);
        if (!isnan(c[1] + c[7])) add(&g.cfall, c[4] / ((c[1] + c[7]) / 2));
    }
    if (profile(s->unlit, NULL, f, c) > 0) for (int i = 0; i < 9; i++) if (!isnan(c[i])) add(&g.uprof[i], c[i]);
    if (verbose) {
        printf("   fall:");
        for (int i = 0; i < 9; i++) printf(" %.2f", p[i]);
        printf("\n");
    }
}

static void detail(const struct shot *a, const struct shot *b) {
    static struct bands A[3], B[3], C, C2;
    static uint8_t mask[N];
    double mv = hypot(a->f.cx - b->f.cx, a->f.cy - b->f.cy);
    add(&g.move, mv);
    if (mv > 1.5) { g.moved++; return; }
    g.pairs++;
    split(a->diff, &A[0]); split(b->diff, &B[0]);
    split(a->lit, &A[1]); split(b->lit, &B[1]);
    split(a->unlit, &A[2]); split(b->unlit, &B[2]);
    split(a->col, &C); split(b->col, &C2);
    for (int k = 0; k < 3; k++) {
        double soft[NREG];
        for (int r = 0; r < NREG; r++) {
            int n = 0;
            soft[r] = NAN;
            for (int y = 0; y < H; y++)
                for (int x = 0; x < W; x++) {
                    int i = y * W + x;
                    double dx = (x - a->f.cx) / a->f.ed, dy = (y - a->f.cy) / a->f.ed;
                    /* 95..545 and 15..345: the colour picture's part, less the widest band's reach */
                    n += mask[i] = x > 95 && x < 545 && y > 15 && y < 345 && a->raw[i] < 250 && b->raw[i] < 250 &&
                        C.mean[i] > 20 && C.mean[i] < 225 && A[k].mean[i] > 5 && B[k].mean[i] > 5 &&
                        in_region(r, dx * a->f.ux + dy * a->f.uy, -dx * a->f.uy + dy * a->f.ux);
                }
            if (n < 200) { if (!k) g.small[r]++; continue; }
            double q[NBAND], ra, rc;
            if (!k && r == R_EYES) {
                int bx = 0, by = 0;
                double here = 0;
                add(&g.sh, best_shift(A[k].b[1], C.b[1], mask, &bx, &by, &here));
                add(&g.sx, bx); add(&g.sy, by); add(&g.shere, here);
            }
            for (int i = 0; i < NBAND; i++) {
                q[i] = detail_ratio(A[k].b[i], B[k].b[i], C.b[i], C2.b[i], mask, &ra, &rc);
                add(&g.rel[k][r][i], ra);
                if (!k) add(&g.crel[r][i], rc);
                if (isnan(q[i])) { g.noisy[k][r][i]++; continue; }
                add(&g.rat[k][r][i], q[i]);
                if (!k) add(&g.alike[r][i], shared(A[k].b[i], C.b[i], mask) /
                            sqrt(shared(A[k].b[i], B[k].b[i], mask) * shared(C.b[i], C2.b[i], mask)));
            }
            soft[r] = q[0] / q[2];
            if (!isnan(soft[r])) add(&g.soft[k][r], soft[r]);
        }
        for (int q = R_FOREHEAD; q <= R_CHEEKS; q++)
            for (int r = R_EYES; r < NREG; r++)
                if (!isnan(soft[q] / soft[r])) add(&g.skin_vs[k][q][r], soft[q] / soft[r]);
    }
}

/* ---------- a clip ---------- */

static int measure(int argc, char **argv) {
    const char *file[3] = { 0 };
    int nf = 0, by_colour = 0;
    double fixed = NAN;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "-v")) verbose = 1;
        else if (!strcmp(argv[i], "-c")) by_colour = 1;
        else if (!strcmp(argv[i], "-b") && i + 1 < argc) fixed = atof(argv[++i]);
        else if (nf < 3) file[nf++] = argv[i];
    }
    if (nf != 1 && nf != 3) return 2;
    FILE *fi = fopen(file[0], "rb"), *fc = nf == 3 ? fopen(file[1], "rb") : NULL, *fl = nf == 3 ? fopen(file[2], "r") : NULL;
    if (!fi || (nf == 3 && (!fc || !fl))) { fprintf(stderr, "cannot open the recording\n"); return 1; }
    fseek(fi, 0, SEEK_END);
    int nir = (int)(ftell(fi) / N), nrgb = 0, li = 0, lr = 0;
    static double ti[2048], tc[2048];
    if (ftell(fi) % N) { fprintf(stderr, "infrared file has a partial picture\n"); return 1; }
    if (fc) {
        char kind[8];
        double t;
        fseek(fc, 0, SEEK_END);
        nrgb = (int)(ftell(fc) / CBYTES);
        while (fscanf(fl, "%7s %lf", kind, &t) == 2) {
            if (kind[0] == 'i' && li < 2048) ti[li++] = t;
            else if (kind[0] == 'r' && lr < 2048) tc[lr++] = t;
        }
        if (li != nir || lr != nrgb || ftell(fc) % CBYTES) { fprintf(stderr, "list and files do not match: %d/%d infrared, %d/%d colour\n", li, nir, lr, nrgb); return 1; }
    }
    if (nir < 3) return 1;
    uint8_t *ir = malloc((size_t)nir * N), *yuyv = malloc(CBYTES);
    double *mean = calloc((size_t)nir, sizeof(*mean));
    struct shot *s = calloc(1, sizeof(*s)), *prev = calloc(1, sizeof(*prev));
    struct ff_face_pipe *p = ff_face_pipe_open(NULL, NULL, 2, 0);
    if (!ir || !yuyv || !mean || !s || !prev || !p) return 1;
    rewind(fi);
    if (fread(ir, N, (size_t)nir, fi) != (size_t)nir) return 1;
    for (int k = 0; k < nir; k++) { for (int i = 0; i < N; i++) mean[k] += ir[(size_t)k * N + i]; mean[k] /= N; }

    int lit = 0, broken = 0, step = 0, noface = 0, face_diff = 0, face_lit = 0, face_col = 0, with_col = 0, edge = 0, used = 0, clipped = 0;
    for (int k = 1; k + 1 < nir; k++) {
        if (!(mean[k] > mean[k - 1] && mean[k] > mean[k + 1])) {
            if (!(mean[k] < mean[k - 1] && mean[k] < mean[k + 1])) { broken++; prev->ok = 0; }
            continue;
        }
        lit++;
        const uint8_t *on = ir + (size_t)k * N, *of = on - N, *of2 = on + N;
        s->ok = 0;
        /* The unlit neighbours must agree, or the camera changed its exposure in between. */
        if (fabs(mean[k - 1] - mean[k + 1]) > fmax(1.5, .15 * mean[k + 1])) { step++; prev->ok = 0; continue; }
        for (int i = 0; i < N; i++) { s->raw[i] = on[i]; s->unlit[i] = of2[i]; s->diff[i] = (float)on[i] - (of[i] + of2[i]) / 2.f; }
        double black = isnan(fixed) ? black_level(s->diff, s->raw) : fixed;
        static uint8_t seen[N];
        for (int i = 0; i < N; i++) {
            s->diff[i] -= (float)black;
            s->lit[i] = on[i] - (float)black;
            seen[i] = (uint8_t)fmaxf(0, fminf(255, s->diff[i]));
        }
        struct ff_face_det d[FF_MAX_DETS], dl[FF_MAX_DETS], dc[FF_MAX_DETS];
        int a = ff_detect_grey(p, seen, W, H, W, .6f, d, FF_MAX_DETS) > 0;
        int b = ff_detect_grey(p, on, W, H, W, .6f, dl, FF_MAX_DETS) > 0, c = 0;
        face_diff += a;
        face_lit += b;
        s->has_col = 0;
        if (fc) {
            int best = 0;
            for (int j = 1; j < nrgb; j++) if (fabs(tc[j] - ti[k]) < fabs(tc[best] - ti[k])) best = j;
            if (fabs(tc[best] - ti[k]) <= 5 && !fseek(fc, (long)best * CBYTES, SEEK_SET) && fread(yuyv, CBYTES, 1, fc) == 1) {
                s->has_col = 1;
                with_col++;
                colour_to_ir(yuyv, s->col);
                c = ff_detect_yuyv(p, yuyv, CW, CH, CW * 2, .6f, dc, FF_MAX_DETS) > 0;
                face_col += c;
            }
        }
        if (by_colour ? !c : !a) { noface++; prev->ok = 0; continue; }
        if (by_colour)
            for (int i = 0; i < 5; i++) {
                dc[0].kps[i][0] = 320 + (dc[0].kps[i][0] - 320) * .75f;
                dc[0].kps[i][1] = 180 + (dc[0].kps[i][1] - 240) * .75f;
            }
        face_from(&s->f, by_colour ? dc[0].kps : d[0].kps);
        double x0, x1, y;
        to_px(&s->f, -1.1, .5, &x0, &y);
        to_px(&s->f, 1.1, .5, &x1, &y);
        if (x0 < 0 || x1 > W - 1) { edge++; prev->ok = 0; continue; }
        s->ok = 1;
        used++;
        add(&g.ed, s->f.ed);
        add(&g.black, black);
        int hot = 0, all = 0;
        for (int yy = (int)fmax(0, s->f.cy - s->f.ed * .6); yy < fmin(H, s->f.cy + s->f.ed * 1.4); yy++)
            for (int x = (int)fmax(0, s->f.cx - s->f.ed * .8); x < fmin(W, s->f.cx + s->f.ed * .8); x++) { all++; hot += on[yy * W + x] >= 250; }
        if (verbose) printf("%3d: lit %.0f unlit %.0f black %.1f eyes %.0f px apart, %.1f%% clipped\n", k, mean[k], mean[k + 1], black, s->f.ed, 100. * hot / (all ? all : 1));
        if (hot * 20 > all) {
            struct glint e[2];
            clipped++;
            s->ok = 0;
            if (!find_glint(s->diff, s->f.k[0][0], s->f.k[0][1], s->f.ed * .13, &e[0]) &&
                !find_glint(s->diff, s->f.k[1][0], s->f.k[1][1], s->f.ed * .13, &e[1]))
                add(&g.clip_h, fmin(e[0].peak - e[0].ring, e[1].peak - e[1].ring));
        }
        else {
            eyes(s);
            light_fall(s);
        }
        if (s->ok && s->has_col && prev->ok && prev->has_col) detail(prev, s);
        struct shot *t = prev; prev = s; s = t;
    }

    printf("lit pictures %d, with colour %d; face found in lit minus unlit %d, in lit %d, in colour %d\n", lit, with_col, face_diff, face_lit, face_col);
    printf("skipped: exposure changed %d, no face %d, face at the edge %d, over 5%% of the face clipped %d; out of step %d; measured %d\n",
           step, noface, edge, clipped, broken, used - clipped);
    show("eye distance, pixels", &g.ed);
    show("extra black level when lit", &g.black);
    show("clipped faces: weaker eye point, levels", &g.clip_h);
    if (used == clipped) return 0;
    puts("EYES (skin = cheek brightness, lit minus unlit)");
    show("skin, grey levels", &g.skin);
    for (int e = 0; e < 2; e++) {
        printf(" eye %d\n", e);
        show("point over its ring / skin", &g.spot[e]);
        show("point / around", &g.over[e]);
        show("same in the lit picture itself", &g.raw_ratio[e]);
        show("unlit: point over ring, levels", &g.unlit_over[e]);
        show("unlit: point over ring / unlit skin", &g.unlit_spot[e]);
        show("size, pixels", &g.size[e]);
        show("place across, eye distances", &g.x[e]);
        show("place down, eye distances", &g.y[e]);
    }
    show("points apart, eye distances", &g.apart);
    show("no-eye places: point over ring / skin", &g.ctrl);
    show("weaker eye / strongest no-eye place", &g.ctrl_max);
    printf("  eye points that are clipped themselves %d of %d; no measurement, too little light on the skin: %d\n", g.point_clipped, 2 * g.eyes_n, g.faint);
    printf("  over %.1f of skin: both eyes %d of %d, unlit eyes %d of %d, no-eye places %d of %d\n", SPOT_MIN,
           g.eyes_both, g.eyes_n, g.unlit_seen, g.unlit_n, g.ctrl_n, g.ctrl.n);
    printf("LIGHT FALL (inner cheeks = 1), not measured in %d\n", g.fall_skip);
    char name[64];
    for (int i = 0; i < 9; i++) {
        snprintf(name, sizeof(name), i == 4 ? "nose tip" : "across %+.1f", prof_u[i]);
        show(name, &g.prof[i]);
        if (g.cprof[i].n) printf("  %40s colour %.2f, unlit infrared %.2f\n", "", pct(&g.cprof[i], .5), pct(&g.uprof[i], .5));
    }
    show("forehead", &g.fore);
    show("chin", &g.chin);
    show("nose / outer cheeks", &g.fall);
    show("nose / outer cheeks, colour", &g.cfall);
    show("one side / other side", &g.lr);
    show("nose from picture middle, pixels", &g.away);
    if (!fc) return 0;
    printf("FINE DETAIL, infrared over colour; %d neighbouring pairs, %d left out for movement\n", g.pairs, g.moved);
    show("movement between them, pixels", &g.move);
    puts(" does infrared lie on colour? (eyes and brows, band 2)");
    show("correlation in place", &g.shere);
    show("best correlation within 4 pixels", &g.sh);
    show("shift across, pixels", &g.sx);
    show("shift down, pixels", &g.sy);
    static const char *const kind[3] = { "lit minus unlit", "lit", "unlit" };
    for (int k = 0; k < 3; k++) {
        printf(" %s\n", kind[k]);
        for (int r = 0; r < NREG; r++) {
            if (!k && g.small[r]) printf("  %s: too few pixels in %d pairs\n", reg_name[r], g.small[r]);
            for (int b = 0; b < NBAND; b++) {
                snprintf(name, sizeof(name), "%s, band %d", reg_name[r], b + 1);
                show(name, &g.rat[k][r][b]);
                printf("  %40s too noisy %d; repeats %.2f", "", g.noisy[k][r][b], pct(&g.rel[k][r][b], .5));
                if (!k) printf(", colour %.2f, like colour %.2f", pct(&g.crel[r][b], .5), pct(&g.alike[r][b], .5));
                printf("\n");
            }
            snprintf(name, sizeof(name), "%s, finest / coarsest", reg_name[r]);
            show(name, &g.soft[k][r]);
        }
        for (int q = R_FOREHEAD; q <= R_CHEEKS; q++)
            for (int r = R_EYES; r < NREG; r++) {
                snprintf(name, sizeof(name), "%s / %s", reg_name[q], reg_name[r]);
                show(name, &g.skin_vs[k][q][r]);
            }
    }
    return 0;
}

/* ---------- self-test ---------- */

static int bad;
static void want(const char *what, double got, double expect, double within) {
    int ok = fabs(got - expect) <= within;
    printf("%s %-58s got %8.3f, expected %8.3f +- %.3f\n", ok ? "ok  " : "FAIL", what, got, expect, within);
    bad += !ok;
}

static uint32_t seed = 1;
static double rnd(void) { seed = seed * 1664525u + 1013904223u; return (seed >> 8) / 16777216.0; }
static double gauss(void) { return sqrt(-2 * log(rnd() + 1e-9)) * cos(6.283185307 * rnd()); }

/* Energy of a band (widths a, b) of white noise that was first blurred by t. */
static double band_energy(double a, double b, double t) {
    double A = a * a + t * t, B = b * b + t * t;
    return .5 / A - 2 / (A + B) + .5 / B;
}

static int selftest(void) {
    static float im[N], tex[N], soft[N], a[N], a2[N], c[N], c2[N];
    static uint8_t yuyv[CBYTES], raw[N], mask[N];
    static struct bands A, A2, C, C2;
    const float k[5][2] = { { 280, 150 }, { 360, 150 }, { 320, 190 }, { 290, 225 }, { 350, 225 } };
    struct face f;
    double x, y;

    /* turned face: 3-4-5 triangle, so 90 degrees from the eye line is known */
    const float turned[5][2] = { { 100, 100 }, { 180, 160 }, { 0, 0 }, { 0, 0 }, { 0, 0 } };
    face_from(&f, turned);
    to_px(&f, .5, 1, &x, &y);
    want("turned face: eye distance", f.ed, 100, .01);
    want("turned face: x of a place below the left eye", x, 120, .01);
    want("turned face: y of a place below the left eye", y, 240, .01);
    face_from(&f, k);

    /* colour point and brightness land where the 4/3 zoom says */
    memset(yuyv, 0, sizeof(yuyv));
    for (int j = 418; j <= 422; j++) for (int i = 518; i <= 522; i++) yuyv[j * CW * 2 + i * 2] = 200;
    colour_to_ir(yuyv, im);
    double sx = 0, sy = 0, sum = 0;
    for (int i = 0; i < N; i++) { sum += im[i]; sx += im[i] * (i % W); sy += im[i] * (i / W); }
    want("colour 520,420 seen at infrared x", sx / sum, 470, .05);
    want("colour 520,420 seen at infrared y", sy / sum, 315, .05);
    memset(yuyv, 90, sizeof(yuyv));
    colour_to_ir(yuyv, im);
    want("flat colour stays flat", im[100 * W + 200], 90, .01);
    want("outside the colour picture", im[100 * W + 40], 0, 0);

    /* black level: dark corner without the camera's light */
    for (int i = 0; i < N; i++) im[i] = (float)((i % W < 60 ? 26 : 26 + 40) + gauss());
    want("black level", black_level(im, raw), 26, .7);
    for (int i = 0; i < N; i++) if (i % W > 600) { im[i] = 0; raw[i] = 255; }
    want("black level beside a clipped window", black_level(im, raw), 26, .7);
    memset(raw, 0, sizeof(raw));

    /* eye point */
    struct glint q;
    for (int i = 0; i < N; i++) im[i] = 40;
    for (int j = -1; j <= 1; j++) for (int i = -1; i <= 1; i++) im[(151 + j) * W + 283 + i] = 120;
    want("eye point found", find_glint(im, 280, 150, 10.4, &q), 0, 0);
    want("eye point height over ring", q.peak - q.ring, 80, .01);
    want("eye point over surroundings", q.peak / q.around, 3, .01);
    want("eye point size", q.size, 9, 0);
    want("eye point place", hypot(q.x - 283, q.y - 151), 0, 1.5);
    find_glint(im, 360, 150, 10.4, &q);
    want("no point: height", q.peak - q.ring, 0, .01);
    for (int j = 0; j < H; j++) for (int i = 0; i < W; i++) im[j * W + i] = i;
    find_glint(im, 360, 150, 10.4, &q);
    want("slope is not a point: height", q.peak - q.ring, 0, 1);
    want("eye at the edge refused", find_glint(im, 5, 150, 10.4, &q), -1, 0);

    /* light fall: a flat picture, then a ball lit from the camera, brightness = cosine */
    double p[9];
    for (int i = 0; i < N; i++) im[i] = 80;
    want("flat: inner cheeks", profile(im, raw, &f, p), 80, .01);
    want("flat: nose / outer", p[4] / ((p[1] + p[7]) / 2), 1, .001);
    for (int j = 0; j < H; j++) for (int i = 0; i < W; i++) {
        double d = hypot(i - 320., j - 190.) / 100;
        im[j * W + i] = d < 1 ? (float)(100 * sqrt(1 - d * d)) : 0;
    }
    profile(im, raw, &f, p);
    want("ball: nose / outer", p[4] / ((p[1] + p[7]) / 2), 1 / sqrt(1 - .64 * .64), .01); /* 64 of 100 pixels out */
    want("ball: sides equal", p[1] / p[7], 1, .01);
    for (int i = 0; i < N; i++) if (i % W > 370) raw[i] = 255;
    profile(im, raw, &f, p);
    want("clipped side is refused", isnan(p[7]), 1, 0);

    /* fine detail: the same random surface, infrared blurred by a known amount, noise in all */
    memset(mask, 0, sizeof(mask));
    for (int j = 40; j < 320; j++) for (int i = 40; i < 600; i++) mask[j * W + i] = 1;
    for (int i = 0; i < N; i++) im[i] = (float)gauss();
    const double base = .8;
    blur(im, tex, base);
    for (int test = 0; test < 3; test++) {
        double extra = test == 1 ? 1.0 : 0, noise = test == 2 ? 6 : 1;
        if (extra > 0) blur(tex, soft, extra); else memcpy(soft, tex, sizeof(soft));
        for (int i = 0; i < N; i++) {
            a[i] = (float)(60 + 20 * soft[i] + noise * gauss());
            a2[i] = (float)(60 + 20 * soft[i] + noise * gauss());
            c[i] = (float)(120 + 40 * tex[i] + gauss());
            c2[i] = (float)(120 + 40 * tex[i] + gauss());
        }
        split(a, &A); split(a2, &A2); split(c, &C); split(c2, &C2);
        for (int b = 0; b < NBAND; b++) {
            double ra, rc, lo = .7 * (1 << b), t = hypot(base, extra);
            char what[80];
            snprintf(what, sizeof(what), "detail, %s, band %d", test == 0 ? "same sharpness" : test == 1 ? "infrared softer by 1 pixel" : "same sharpness, 6x noise", b + 1);
            want(what, detail_ratio(A.b[b], A2.b[b], C.b[b], C2.b[b], mask, &ra, &rc),
                 sqrt(band_energy(lo, 2 * lo, t) / band_energy(lo, 2 * lo, base)), .03);
        }
    }
    for (int i = 0; i < N; i++) { a[i] = (float)(60 + gauss()); a2[i] = (float)(60 + gauss()); }
    split(a, &A); split(a2, &A2);
    double ra, rc, here;
    int bx = 0, by = 0;
    for (int i = 0; i < N; i++) c2[i] = i > 2 * W + 3 ? c[i - 2 * W - 3] : 0;
    split(c2, &C2);
    want("shift found: correlation", best_shift(C.b[1], C2.b[1], mask, &bx, &by, &here), 1, .01);
    want("shift found: across", bx, 3, 0);
    want("shift found: down", by, 2, 0);
    split(c, &C2);
    want("noise alone is refused", isnan(detail_ratio(A.b[0], A2.b[0], C.b[0], C2.b[0], mask, &ra, &rc)), 1, 0);
    printf("%s\n", bad ? "SELFTEST FAILED" : "selftest passed");
    return bad != 0;
}

int main(int argc, char **argv) {
    int r = 2;
    if (argc == 2 && !strcmp(argv[1], "selftest")) r = selftest();
    else if (argc > 2 && !strcmp(argv[1], "measure")) r = measure(argc, argv);
    if (r == 2) fprintf(stderr, "usage: %s selftest | measure IR [RGB LIST] [-v] [-c] [-b LEVEL]\n", argv[0]);
    return r;
}
