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

    /* Same depth as the face. Palm breadth is ~0.6 of face width in adults (recorded
     * raises: median 0.61, 1st-99th percentile 0.51-0.75); a hand pushed towards the
     * lens (pointing reached 1.3) or held well behind the head falls outside. */
    if (psz < 0.45f * fw || psz > 0.9f * fw) return 0;

    /* Well out to the side: hands touching the head, ear, glasses or a phone stay
     * within ~0.9 face widths of the face centre. */
    float dx = fabsf(pcx - fcx);
    if (dx < 1.2f * fw || dx > 3.0f * fw) return 0;

    /* Raised: palm centre between just above the head and shoulder height
     * (natural raises sit level with the chin, 1.0-1.35 face heights down). */
    if (pcy < face->y - 0.8f * fh || pcy > face->y + 1.6f * fh) return 0;

    /* Upright: wrist -> middle-finger knuckle points up, within 35 degrees of vertical. */
    float vx = palm->kps[2][0] - palm->kps[0][0];
    float vy = palm->kps[2][1] - palm->kps[0][1];
    if (vy >= 0.0f) return 0;
    if (fabsf(vx) > 0.70f * -vy) return 0;
    if (sqrtf(vx * vx + vy * vy) < 0.25f * psz) return 0;

    return 1;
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
