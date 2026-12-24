#include "verify_policy.h"

#include <math.h>
#include <string.h>

static float box_iou(const struct ff_face_det *a, const struct ff_face_det *b) {
    float x0 = fmaxf(a->x, b->x), y0 = fmaxf(a->y, b->y);
    float x1 = fminf(a->x + a->w, b->x + b->w), y1 = fminf(a->y + a->h, b->y + b->h);
    if (!(x1 > x0) || !(y1 > y0)) return 0.0f;
    float inter = (x1 - x0) * (y1 - y0);
    float total = a->w * a->h + b->w * b->h - inter;
    return total > 0.0f ? inter / total : 0.0f;
}

static int same_face(const struct ff_verify_policy *p, const struct ff_face_det *f, double ts_ms) {
    return p->have_face && ts_ms - p->face_ms <= FF_VP_MAX_GAP_MS &&
           box_iou(&p->face, f) >= FF_VP_MIN_IOU;
}

int ff_vp_is_spoof(enum ff_spoof_reason r) {
    return r != FF_SPOOF_NONE && r != FF_SPOOF_INSUFFICIENT_DATA && r != FF_SPOOF_NO_RGB_FACE;
}

void ff_vp_init(struct ff_verify_policy *p, float thresh, float thresh_dark, int allow_dark) {
    memset(p, 0, sizeof(*p));
    p->thresh = thresh;
    p->thresh_dark = thresh_dark > thresh ? thresh_dark : thresh;
    p->allow_dark = allow_dark;
    p->best_sim = -1.0f;
}

int ff_vp_pick_face(const struct ff_verify_policy *p, const struct ff_face_det *dets, int n,
                    double ts_ms) {
    int best = 0;
    float best_iou = 0.0f;
    for (int i = 0; i < n; i++) {
        if (!same_face(p, &dets[i], ts_ms)) continue;
        float iou = box_iou(&p->face, &dets[i]);
        if (iou > best_iou) { best_iou = iou; best = i; }
    }
    if (best_iou > 0.0f) return best;
    for (int i = 1; i < n; i++) {
        if (dets[i].w * dets[i].h > dets[best].w * dets[best].h) best = i;
    }
    return best;
}

int ff_vp_pick_rgb(const struct ff_face_det *ir, uint32_t ir_w, uint32_t ir_h,
                   const struct ff_face_det *rgb, int n, uint32_t rgb_w, uint32_t rgb_h,
                   const struct ff_parallax_cal *cal) {
    if (n <= 1 || !ir_w || !ir_h || !rgb_w || !rgb_h) return 0;
    float cx = (ir->x + 0.5f * ir->w) / (float)ir_w;
    float cy = (ir->y + 0.5f * ir->h) / (float)ir_h;
    if (cal) {
        float d = hypotf(ir->kps[1][0] - ir->kps[0][0], ir->kps[1][1] - ir->kps[0][1]) / (float)ir_w;
        cx += cal->ax + cal->bx * d;
        cy += cal->ay + cal->by * d;
    }
    int best = 0;
    float best_d = INFINITY;
    for (int i = 0; i < n; i++) {
        float dist = hypotf((rgb[i].x + 0.5f * rgb[i].w) / (float)rgb_w - cx,
                            (rgb[i].y + 0.5f * rgb[i].h) / (float)rgb_h - cy);
        if (dist < best_d) { best_d = dist; best = i; }
    }
    return best;
}

int ff_vp_begin_frame(struct ff_verify_policy *p, double ts_ms, const struct ff_face_det *face,
                      float sim, enum ff_vp_colour colour) {
    float need = colour == FF_VP_DARK ? p->thresh_dark : p->thresh;
    int match = sim >= need; /* false for NaN */

    /* A swap in the same place (a photo lowered to show a face, or the reverse) keeps the
     * box, so going from "not the owner" to "the owner" also starts afresh. */
    p->new_face = !same_face(p, face, ts_ms);
    int restart = p->new_face || (match && p->unmatched);
    if (restart) p->streak = 0;

    p->have_face = 1;
    p->face = *face;
    p->face_ms = ts_ms;
    p->unmatched = !match;
    p->sim = sim;
    p->colour = colour;

    if (!p->repeat) {
        p->judged++;
        if (match) p->matched++;
        if (!(sim >= FF_VP_STRANGER_SIM)) p->strangers++;
    }
    if (colour == FF_VP_LIT_NO_FACE) p->no_rgb_face++;
    if (sim > p->best_sim) p->best_sim = sim;
    return restart;
}

int ff_vp_end_frame(struct ff_verify_policy *p, const struct ff_liveness_result *lr) {
    int spoof = ff_vp_is_spoof(lr->reason);
    if (spoof && !(p->repeat && p->spoof)) p->spoofs++;
    p->spoof = spoof;
    if (p->unmatched || spoof) {
        p->streak = 0;
        return 0;
    }
    /* The right face, but one camera cannot confirm it. The detector does miss real faces
     * now and then, so this frame does not count but does not undo the others either. */
    if (p->colour == FF_VP_LIT_NO_FACE || p->colour == FF_VP_NO_COLOUR ||
        (p->colour == FF_VP_DARK && !p->allow_dark)) {
        return 0;
    }
    if (p->streak > 0 &&
        (p->colour != p->streak_colour || p->face_ms - p->streak_ms > FF_VP_MAX_GAP_MS)) {
        p->streak = 0;
    }
    if (p->streak == 0) p->streak_sim = 0.0f;
    p->streak++;
    p->streak_sim += p->sim;
    p->streak_colour = p->colour;
    p->streak_ms = p->face_ms;

    int need = p->colour == FF_VP_DARK ? FF_VP_DARK_FRAMES : FF_VP_LIT_FRAMES;
    return p->streak >= need && lr->ready_early_exit;
}

float ff_vp_score(const struct ff_verify_policy *p) {
    return p->streak > 0 ? p->streak_sim / (float)p->streak : p->best_sim;
}

enum ff_vp_outcome ff_vp_outcome(const struct ff_verify_policy *p) {
    if (p->judged == 0) return FF_VP_UNDECIDED;
    if (p->spoofs >= FF_VP_CLEAR_FRAMES && 2 * p->spoofs >= p->judged) return FF_VP_SPOOF;
    if (p->matched == 0 || 2 * p->strangers >= p->judged) return FF_VP_NO_MATCH;
    return FF_VP_UNDECIDED;
}
