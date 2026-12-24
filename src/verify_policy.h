#ifndef FASTFACE_VERIFY_POLICY_H
#define FASTFACE_VERIFY_POLICY_H

#include "face_pipe.h"
#include "liveness.h"

/*
 * The accept / reject decision for one verification attempt. Pure: no cameras, sockets
 * or clock, so tests can drive it directly.
 *
 * A frame counts only if the SAME face, in THAT frame, matches the owner, shows no spoof
 * sign, and is seen by both cameras (or the room is genuinely dark and that is allowed).
 * Several such frames are needed, with no contradicting frame in between.
 */

#define FF_VP_LIT_FRAMES   3
#define FF_VP_DARK_FRAMES  5       /* one camera only, so ask for more evidence */
#define FF_VP_MAX_GAP_MS   500.0   /* longer than this without the face: start again */
#define FF_VP_MIN_IOU      0.30f   /* box overlap between frames for "the same face" */
#define FF_VP_STRANGER_SIM 0.25f   /* below this it is clearly somebody else */
#define FF_VP_CLEAR_FRAMES 5       /* spoof frames needed to call an attempt a spoof */

enum ff_vp_colour {
    FF_VP_LIT = 0,       /* colour camera sees a face */
    FF_VP_LIT_NO_FACE,   /* colour image is bright enough but has no face */
    FF_VP_DARK,          /* colour camera works and reports a dark scene */
    FF_VP_NO_COLOUR,     /* no colour image: not started yet, or stalled */
};

enum ff_vp_outcome {
    FF_VP_UNDECIDED = 0, /* not clearly wrong; must not count towards lockout */
    FF_VP_NO_MATCH,
    FF_VP_SPOOF,
};

struct ff_verify_policy {
    float thresh;
    float thresh_dark;   /* never below thresh */
    int   allow_dark;

    int                have_face;
    struct ff_face_det face;
    double             face_ms;
    int                unmatched;     /* the previous frame did not match the owner */
    int                new_face;      /* this frame is not the face tracked so far */
    int                repeat;        /* set by the caller before ff_vp_begin_frame: the same
                                       * infrared image again, now with colour. It may complete
                                       * the evidence but is not tallied twice below. */
    int                spoof;         /* the previous frame showed a spoof sign */

    int               streak;
    enum ff_vp_colour streak_colour;
    float             streak_sim;
    double            streak_ms;

    float             sim;            /* current frame */
    enum ff_vp_colour colour;

    float best_sim;
    int   judged, matched, strangers, spoofs, no_rgb_face;
};

void ff_vp_init(struct ff_verify_policy *p, float thresh, float thresh_dark, int allow_dark);

/* Which detection to follow: the one overlapping the tracked face, else the largest. */
int ff_vp_pick_face(const struct ff_verify_policy *p, const struct ff_face_det *dets, int n,
                    double ts_ms);

/* Which colour detection belongs to `ir`: the one nearest where it should appear. */
int ff_vp_pick_rgb(const struct ff_face_det *ir, uint32_t ir_w, uint32_t ir_h,
                   const struct ff_face_det *rgb, int n, uint32_t rgb_w, uint32_t rgb_h,
                   const struct ff_parallax_cal *cal);

/* Before the liveness update. Returns 1 if this may not be the face the evidence so far
 * came from: the caller must then discard its liveness history. */
int ff_vp_begin_frame(struct ff_verify_policy *p, double ts_ms, const struct ff_face_det *face,
                      float sim, enum ff_vp_colour colour);

/* After the liveness update. Returns 1 to accept. */
int ff_vp_end_frame(struct ff_verify_policy *p, const struct ff_liveness_result *lr);

/* Mean similarity of the frames counted so far; the best single frame if there are none. */
float ff_vp_score(const struct ff_verify_policy *p);

/* 1 if the reason is a positive sign of a spoof, not just missing evidence. */
int ff_vp_is_spoof(enum ff_spoof_reason r);

/* What to call an attempt that was not accepted. */
enum ff_vp_outcome ff_vp_outcome(const struct ff_verify_policy *p);

#endif /* FASTFACE_VERIFY_POLICY_H */
