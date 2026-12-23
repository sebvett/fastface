#include "gesture.h"

#include <math.h>
#include <string.h>

int ff_hand_raised_beside_face(const struct ff_face_det *face, const struct ff_palm_det *palm) {
    if (!face || !palm || face->w <= 1.0f || face->h <= 1.0f) return 0;
    if (palm->score < FF_GESTURE_PALM_SCORE) return 0;

    float fw = face->w, fh = face->h;
    float fcx = face->x + fw * 0.5f;
    float psz = fmaxf(palm->w, palm->h);
    float pcx = palm->x + palm->w * 0.5f;
    float pcy = palm->y + palm->h * 0.5f;

    /* Similar depth to the face: rules out a hand far behind or right at the lens. */
    if (psz < 0.45f * fw || psz > 2.2f * fw) return 0;

    /* Beside the face, not covering it. */
    float dx = fabsf(pcx - fcx);
    if (dx < 0.6f * fw || dx > 3.0f * fw) return 0;

    /* Raised: centred between just above the head and the chin. */
    if (pcy < face->y - 0.8f * fh || pcy > face->y + 1.0f * fh) return 0;

    /* Upright: wrist -> middle-finger knuckle points up, within ~40 degrees of vertical. */
    float vx = palm->kps[2][0] - palm->kps[0][0];
    float vy = palm->kps[2][1] - palm->kps[0][1];
    if (vy >= 0.0f) return 0;
    if (fabsf(vx) > 0.84f * -vy) return 0;
    if (sqrtf(vx * vx + vy * vy) < 0.25f * psz) return 0;

    return 1;
}

void ff_gesture_hold_reset(struct ff_gesture_hold *g) {
    memset(g, 0, sizeof(*g));
}

int ff_gesture_hold_update(struct ff_gesture_hold *g, double now_ms, int raised) {
    if (!raised) {
        if (g->frames > 0 && now_ms - g->last_ms > FF_GESTURE_GAP_MS) {
            ff_gesture_hold_reset(g);
        }
        return 0;
    }
    if (g->frames == 0 || now_ms - g->last_ms > FF_GESTURE_GAP_MS) {
        g->start_ms = now_ms;
        g->frames = 0;
    }
    g->frames++;
    g->last_ms = now_ms;
    return (g->frames >= FF_GESTURE_MIN_FRAMES &&
            g->last_ms - g->start_ms >= FF_GESTURE_HOLD_MS) ? 1 : 0;
}
