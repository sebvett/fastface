#ifndef FASTFACE_GESTURE_H
#define FASTFACE_GESTURE_H

#include "face_pipe.h"

/*
 * Raised-hand confirmation. The daemon reads the camera itself, so unlike a key press
 * in the user session this cannot be forged by software running as the user.
 */

#define FF_GESTURE_PALM_SCORE  0.60f
#define FF_GESTURE_KEEP_SCORE  0.50f
#define FF_GESTURE_HOLD_MS     600.0
#define FF_GESTURE_MIN_FRAMES  3
#define FF_GESTURE_GAP_MS      150.0
#define FF_GESTURE_GAP_FLASH_MS 300.0  /* with the infrared flash images come every 136 ms: one may miss */

/* Is `palm` an upright open hand raised beside (not over) `face`, at a similar distance from
 * the camera? Both must be in the same image's pixel coordinates.
 *
 * Starting a hold takes a hand well in place; going on with one (`holding`) allows for drift.
 * From recorded sessions (tools/gesture_record), thinned to about 7 images a second and with
 * drift added: raises approved within 1.2 s went from 59% with one strict rule to 97%, while
 * the longest hold by a near-miss (head scratch, ear, glasses, phone, drink, pointing) went
 * from 239 to 407 ms, against the 600 ms needed. */
enum ff_hand_reason {
    FF_HAND_RAISED = 0,
    FF_HAND_NONE, FF_HAND_UNSURE, FF_HAND_SIZE, FF_HAND_SIDE, FF_HAND_HEIGHT, FF_HAND_TILT,
    FF_HAND_REASONS
};
struct ff_hand_place { float score, size, side, height, tilt; };
enum ff_hand_reason ff_hand_check(const struct ff_face_det *face, const struct ff_palm_det *palm,
                                  int holding, struct ff_hand_place *at);
int ff_hand_raised_beside_face(const struct ff_face_det *face, const struct ff_palm_det *palm);

/* 1 if there may still be a hand up beside the head: any palm there, whatever its angle and
 * size, and also one the detector is not sure of (look for them with FF_GESTURE_NEAR_SCORE).
 * Made to miss a raised hand rarely, not to recognise one. On the recorded raises it saw the
 * hand in 88-100% of the infrared images, against 50-100% for the rule above, with at most
 * 1.0 s between two sightings at 4 images a second; with the hands down it saw none. */
int ff_hand_near_head(const struct ff_face_det *face, const struct ff_palm_det *palm);
#define FF_GESTURE_NEAR_SCORE  0.35f
/* How far down that goes, in face heights from the top of the face. Held raises were at 0.2-1.4;
 * below that the detector takes folds in a sleeve for a palm (seen at 2.1-2.2). */
#define FF_GESTURE_NEAR_LOW    1.8f

struct ff_gesture_hold {
    double start_ms;
    double last_ms;
    int    frames;
    double gap_ms;  /* 0 = FF_GESTURE_GAP_MS; kept by a reset */
};

/* 1 while a hold is running at that moment. */
int ff_gesture_holding(const struct ff_gesture_hold *g, double now_ms);

void ff_gesture_hold_reset(struct ff_gesture_hold *g);

/* Feed one evaluated frame. Returns 1 once the gesture has been held long enough. */
int ff_gesture_hold_update(struct ff_gesture_hold *g, double now_ms, int raised);

#endif /* FASTFACE_GESTURE_H */
