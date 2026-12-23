#ifndef FASTFACE_ENHANCED_H
#define FASTFACE_ENHANCED_H

#include "face_pipe.h"

#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/*
 * Enhanced face check: the matched face must also turn, in a way no flat picture can. Uses
 * the IR landmarks alone, so it applies in the dark too.
 *
 * A flat picture, however it is moved or tilted, maps from one view to the next by
 * (nearly) an affine transform. The eyes and mouth corners give that transform; on a real
 * head the nose stands out in front of them and lands somewhere else. Measured in units of
 * the eye distance, averaged over 3 frames: simulated prints moved and turned by 30 degrees
 * reached 0.16, a person turning their head 0.25-0.56.
 *
 * Blinking was tried as well and dropped: people blink while they turn, and any rule loose
 * enough to see that also took a shaken print, whose eyes blur, for a blink.
 *
 * Not covered: a solid mask, or a print bent to stand out like a face.
 */
#define FF_ENH_TURN       0.20f
#define FF_ENH_MAX_STEP   0.15f   /* a bigger jump between frames is a swap, not a turn */
#define FF_ENH_WINDOW_MS  3000.0
#define FF_ENH_GAP_MS     300.0
#define FF_ENH_FRAMES     96
#define FF_ENH_STRANGER_MS 1500.0

struct ff_enh_frame {
    double ts_ms;
    float  kps[5][2];       /* eye midpoint at the origin, eye distance 1 */
    float  mean[5][2];      /* mean of this and the two frames before */
};

struct ff_enhanced {
    struct ff_enh_frame f[FF_ENH_FRAMES]; /* oldest first */
    int   n;
    float best_turn;
    double stranger_since;  /* 0 when the last frame was not a stranger's */
    int   wiped;            /* times a turn was cleared, for the log */
    int   turned;
};

void ff_enh_reset(struct ff_enhanced *e);

/* A frame of the same tracked face that did not match: drop the frames so far but keep a
 * turn already seen. The owner's own face scores like a stranger's (below 0.25) for
 * a moment when well turned, so only a longer spell (`stranger` set throughout) clears that
 * too. Use ff_enh_reset when the tracked face changes. */
void ff_enh_break(struct ff_enhanced *e, double ts_ms, int stranger);

/* Feed one frame of the matched face only. */
void ff_enh_update(struct ff_enhanced *e, double ts_ms, const struct ff_face_det *face);

/* ---- the setting: one root-owned word, shared by the daemon and the PAM module ---- */
#define FF_DEFAULT_LEVEL_FILE  "/var/lib/fastface/face-check"
#define FF_ENH_MIN_TIMEOUT_MS  8000

/* Missing means normal. Present but not trustworthy or not understood means enhanced. */
static inline int ff_enhanced_enabled(const char *file, uid_t owner) {
    struct stat sb;
    char buf[16] = {0};
    int fd = open(file, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return access(file, F_OK) == 0;
    ssize_t n = -1;
    if (fstat(fd, &sb) == 0 && S_ISREG(sb.st_mode) && sb.st_uid == owner && (sb.st_mode & 022) == 0) {
        n = read(fd, buf, sizeof(buf) - 1);
    }
    close(fd);
    return !(n > 0 && strcmp(buf, "normal\n") == 0);
}

#endif /* FASTFACE_ENHANCED_H */
