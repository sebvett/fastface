#include "gesture.h"

#include <math.h>
#include <string.h>

/* Limits in face widths and heights; tilt is sideways over upwards. */
struct limits { float score, size_min, size_max, side_min, side_max, top, bottom, tilt; };

/* To start: palm breadth is ~0.6 of face width in adults (recorded raises: 1st-99th
 * percentile 0.49-0.78); a hand pushed towards the lens (pointing reached 1.3) or held well
 * behind the head falls outside. Hands touching the head, ear, glasses or a phone mostly stay
 * within ~0.9 face widths of the face centre. Held raises are at 0.2-1.4 face heights;
 * folds in a sleeve were taken for a palm at 2.1-2.2. */
static const struct limits START = { FF_GESTURE_PALM_SCORE, 0.38f, 1.0f, 1.2f, 3.0f, -0.8f, 1.6f, 1.0f };
/* To go on: nobody holds a hand quite still, and real raises sit close to the limits above. */
static const struct limits KEEP  = { FF_GESTURE_KEEP_SCORE, 0.35f, 1.1f, 1.05f, 3.2f, -1.0f, 1.8f, 1.2f };

enum ff_hand_reason ff_hand_check(const struct ff_face_det *face, const struct ff_palm_det *palm,
                                  int holding, struct ff_hand_place *at) {
    const struct limits *l = holding ? &KEEP : &START;
    struct ff_hand_place p = {0};
    if (at) *at = p;
    if (!face || !palm || face->w <= 1.0f || face->h <= 1.0f) return FF_HAND_NONE;
    float size = fmaxf(palm->w, palm->h);
    float vx = palm->kps[2][0] - palm->kps[0][0];   /* wrist to middle-finger knuckle */
    float vy = palm->kps[2][1] - palm->kps[0][1];
    p.score = palm->score;
    p.size = size / face->w;
    p.side = fabsf(palm->x + palm->w * 0.5f - (face->x + face->w * 0.5f)) / face->w;
    p.height = (palm->y + palm->h * 0.5f - face->y) / face->h;
    p.tilt = vy < 0.0f ? fabsf(vx) / -vy : 99.0f;
    if (at) *at = p;
    if (!(p.score >= l->score)) return FF_HAND_UNSURE;
    if (!(p.size >= l->size_min && p.size <= l->size_max)) return FF_HAND_SIZE;
    if (!(p.side >= l->side_min && p.side <= l->side_max)) return FF_HAND_SIDE;
    if (!(p.height >= l->top && p.height <= l->bottom)) return FF_HAND_HEIGHT;
    if (!(p.tilt <= l->tilt) || sqrtf(vx * vx + vy * vy) < 0.25f * size) return FF_HAND_TILT;
    return FF_HAND_RAISED;
}

int ff_hand_raised_beside_face(const struct ff_face_det *face, const struct ff_palm_det *palm) {
    return ff_hand_check(face, palm, 0, NULL) == FF_HAND_RAISED;
}

int ff_gesture_holding(const struct ff_gesture_hold *g, double now_ms) {
    double gap = g->gap_ms > 0.0 ? g->gap_ms : FF_GESTURE_GAP_MS;
    return g->frames > 0 && now_ms - g->last_ms <= gap;
}

int ff_hand_near_head(const struct ff_face_det *face, const struct ff_palm_det *palm) {
    if (!face || !palm || face->w <= 1.0f || face->h <= 1.0f) return 0;
    float dx = fabsf(palm->x + palm->w * 0.5f - (face->x + face->w * 0.5f));
    float y = palm->y + palm->h * 0.5f;
    return dx > 0.9f * face->w && dx < 4.0f * face->w && y < face->y + FF_GESTURE_NEAR_LOW * face->h;
}

void ff_gesture_hold_reset(struct ff_gesture_hold *g) {
    double gap = g->gap_ms;
    memset(g, 0, sizeof(*g));
    g->gap_ms = gap;
}

int ff_gesture_hold_update(struct ff_gesture_hold *g, double now_ms, int raised) {
    double gap = g->gap_ms > 0.0 ? g->gap_ms : FF_GESTURE_GAP_MS;
    if (!raised) {
        if (g->frames > 0 && now_ms - g->last_ms > gap) {
            ff_gesture_hold_reset(g);
        }
        return 0;
    }
    if (g->frames == 0 || now_ms - g->last_ms > gap) {
        g->start_ms = now_ms;
        g->frames = 0;
    }
    g->frames++;
    g->last_ms = now_ms;
    return (g->frames >= FF_GESTURE_MIN_FRAMES &&
            g->last_ms - g->start_ms >= FF_GESTURE_HOLD_MS) ? 1 : 0;
}
