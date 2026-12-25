#ifndef FASTFACE_GESTURE_H
#define FASTFACE_GESTURE_H

#include "face_pipe.h"

/*
 * Raised-hand confirmation. The daemon reads the camera itself, so unlike a key press
 * in the user session this cannot be forged by software running as the user.
 */

#define FF_GESTURE_PALM_SCORE  0.60f
#define FF_GESTURE_HOLD_MS     600.0
#define FF_GESTURE_MIN_FRAMES  3
#define FF_GESTURE_GAP_MS      150.0
#define FF_GESTURE_GAP_FLASH_MS 300.0  /* with the infrared flash images come every 136 ms: one may miss */

/* 1 if `palm` is an upright open hand raised beside (not over) `face`, at a similar
 * distance from the camera. Both must be in the same image's pixel coordinates.
 *
 * Thresholds come from recorded sessions (tools/gesture_record): natural raises put the
 * palm 1.3-1.7 face widths out and level with the chin/shoulder; near-misses (head
 * scratch, ear/glasses, phone, drink, pointing, chin/thinking) stay within ~0.9 face
 * widths of the face, and none held a raise-like pose for more than 480 ms. */
int ff_hand_raised_beside_face(const struct ff_face_det *face, const struct ff_palm_det *palm);

struct ff_gesture_hold {
    double start_ms;
    double last_ms;
    int    frames;
    double gap_ms;  /* 0 = FF_GESTURE_GAP_MS; kept by a reset */
};

void ff_gesture_hold_reset(struct ff_gesture_hold *g);

/* Feed one evaluated frame. Returns 1 once the gesture has been held long enough. */
int ff_gesture_hold_update(struct ff_gesture_hold *g, double now_ms, int raised);

#endif /* FASTFACE_GESTURE_H */
