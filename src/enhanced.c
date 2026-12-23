#include "enhanced.h"

#include <math.h>
#include <string.h>

void ff_enh_reset(struct ff_enhanced *e) {
    e->n = 0;
    e->stranger_since = 0.0;
    e->wiped += e->turned;
    e->turned = 0;
}

void ff_enh_break(struct ff_enhanced *e, double ts_ms, int stranger) {
    e->n = 0;
    if (!stranger) {
        e->stranger_since = 0.0;
    } else if (e->stranger_since <= 0.0) {
        e->stranger_since = ts_ms;
    } else if (ts_ms - e->stranger_since >= FF_ENH_STRANGER_MS) {
        e->wiped += e->turned;
        e->turned = 0;
    }
}

/* Horizontal distance between the nose in `b` and where a flat picture showing `a` would
 * have it, from the least-squares affine map through eyes and mouth corners. */
static float nose_offset(const float a[5][2], const float b[5][2]) {
    static const int idx[4] = { 0, 1, 3, 4 };
    double m[3][4] = {{0}};
    for (int i = 0; i < 4; i++) {
        const double v[3] = { a[idx[i]][0], a[idx[i]][1], 1.0 };
        for (int r = 0; r < 3; r++) {
            for (int c = 0; c < 3; c++) m[r][c] += v[r] * v[c];
            m[r][3] += v[r] * b[idx[i]][0];
        }
    }
    for (int i = 0; i < 3; i++) {
        int k = i;
        for (int r = i + 1; r < 3; r++) if (fabs(m[r][i]) > fabs(m[k][i])) k = r;
        if (fabs(m[k][i]) < 1e-6) return 0.0f;
        for (int c = 0; c < 4; c++) { double t = m[i][c]; m[i][c] = m[k][c]; m[k][c] = t; }
        for (int r = 0; r < 3; r++) {
            if (r == i) continue;
            double q = m[r][i] / m[i][i];
            for (int c = 0; c < 4; c++) m[r][c] -= q * m[i][c];
        }
    }
    double x = m[0][3] / m[0][0] * a[2][0] + m[1][3] / m[1][1] * a[2][1] + m[2][3] / m[2][2];
    return (float)fabs(b[2][0] - x);
}

void ff_enh_update(struct ff_enhanced *e, double ts_ms, const struct ff_face_det *face) {
    e->stranger_since = 0.0;
    float ex = face->kps[1][0] - face->kps[0][0], ey = face->kps[1][1] - face->kps[0][1];
    float ed = hypotf(ex, ey);
    if (!(ed >= 8.0f) || !isfinite(ed)) return;

    if (e->n > 0 && ts_ms - e->f[e->n - 1].ts_ms > FF_ENH_GAP_MS) e->n = 0;
    if (e->n == FF_ENH_FRAMES) {
        memmove(&e->f[0], &e->f[1], (FF_ENH_FRAMES - 1) * sizeof(e->f[0]));
        e->n--;
    }
    struct ff_enh_frame *f = &e->f[e->n];
    f->ts_ms = ts_ms;
    float mx = 0.5f * (face->kps[0][0] + face->kps[1][0]), my = 0.5f * (face->kps[0][1] + face->kps[1][1]);
    for (int k = 0; k < 5; k++) {
        f->kps[k][0] = (face->kps[k][0] - mx) / ed;
        f->kps[k][1] = (face->kps[k][1] - my) / ed;
        if (!isfinite(f->kps[k][0]) || !isfinite(f->kps[k][1])) return;
    }

    /* Two pictures of different poses, swapped, would look like a turn without the middle. */
    if (e->n > 0 && nose_offset(e->f[e->n - 1].kps, f->kps) > FF_ENH_MAX_STEP) {
        e->f[0] = *f;
        e->n = 0;
    }
    e->n++;
    if (e->n < 3) return;

    f = &e->f[e->n - 1];
    for (int k = 0; k < 5; k++)
        for (int c = 0; c < 2; c++) f->mean[k][c] = (f->kps[k][c] + f[-1].kps[k][c] + f[-2].kps[k][c]) / 3.0f;
    for (int i = 2; i < e->n - 1; i++) {
        if (ts_ms - e->f[i].ts_ms > FF_ENH_WINDOW_MS) continue;
        float t = nose_offset(e->f[i].mean, f->mean);
        if (t > e->best_turn) e->best_turn = t;
        if (t >= FF_ENH_TURN) e->turned = 1;
    }
}
