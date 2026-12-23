#ifndef FASTFACE_PRESENCE_H
#define FASTFACE_PRESENCE_H

#include "proto.h"

/*
 * "Lock when away": fastface-hud asks fastfaced now and then whether the owner is still
 * there (FF_REQ_PRESENCE) and locks the session when they are not. This header holds the
 * dials and the decision; it is plain C so the tests can drive what the HUD (C++) uses.
 */

/* Set by the user in System Settings, in seconds. */
struct ff_pres_times {
    int check;    /* between checks while all is well */
    int nobody;   /* next check after finding nobody */
};
#define FF_PRES_DEFAULTS       { 60, 10 }
#define FF_PRES_MIN_S          1
#define FF_PRES_MIN_CHECK_S    5       /* the camera would hardly be off otherwise */
#define FF_PRES_MAX_S          3600

static inline int ff_pres_clamp(int s, int min) {
    return s < min ? min : s > FF_PRES_MAX_S ? FF_PRES_MAX_S : s;
}

#define FF_PRES_MISSES         3       /* finding nobody this often in a row locks */

/* One check, in the daemon. */
#define FF_PRES_TIMEOUT_MS     3000    /* with a face in view */
#define FF_PRES_NO_FACE_MS     1500    /* camera on this long without any face: nobody there */
#define FF_PRES_OWNER_FRAMES   2       /* frames showing the owner, anywhere in view */
/* One check is enough to lock on someone else, so it must be clear: this many frames with a
 * face straight on, two thirds of all, and none in which any face came near the owner. The
 * owner alone has had 4 frames of 20 below the limit; another person had 30 to 34 of 40. */
#define FF_PRES_STRANGER_FRAMES 10

/* Returns the wait until the next check in ms, or 0 to lock now.
 * Answers to FF_REQ_PRESENCE:
 *   OK        the owner
 *   NO_FACE   nobody in view
 *   NO_MATCH  clearly only other people, at least one looking straight at the camera
 *   TIMEOUT   a face, but turned away or unclear: somebody is there, so not a miss
 * Anything else (camera busy, daemon gone, face not set up) says nothing about the owner
 * and never locks. */
static inline int ff_presence_step(const struct ff_pres_times *t, int *misses, int status) {
    if (status == FF_RESP_NO_FACE) ++*misses;
    if (status == FF_RESP_NO_MATCH || *misses >= FF_PRES_MISSES) {
        *misses = 0;
        return 0;
    }
    if (status == FF_RESP_OK || status == FF_RESP_TIMEOUT) *misses = 0;
    return 1000 * (*misses ? t->nobody : t->check);
}

#endif /* FASTFACE_PRESENCE_H */
