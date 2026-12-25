/* Starts the cameras N times as a cold face check does, stops after the third usable picture,
 * and prints what they delivered meanwhile. Looks at no faces and keeps no pictures.
 *   start_trace [N] [GAP_MS] */
#include "cam_ring.h"
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv) {
    int n = argc > 1 ? atoi(argv[1]) : 10, gap = argc > 2 ? atoi(argv[2]) : 1500;
    struct ff_cam_ring *r = calloc(1, sizeof(*r));
    struct ff_frame_pair *fp = calloc(1, sizeof(*fp));
    char line[1600];
    if (!r || !fp) return 1;
    setvbuf(stdout, NULL, _IOLBF, 0);
    for (int k = 0; k < n; k++) {
        r->flash = r->late_pairs = 1;
        if (ff_cam_ring_start(r, "/dev/video1", "/dev/video3", 20.0) != 0) return 1;
        double at[3] = { 0 };
        int got = 0;
        while (got < 3 && ff_now_ms() - r->t_open_start < 3000.0) {
            if (ff_cam_ring_pop(r, fp, 100) == 1 && fp->has_rgb) at[got++] = ff_now_ms() - r->t_open_start;
        }
        ff_cam_ring_trace(r, line, sizeof(line));
        printf("%2d flash=%d ir_on %.0f rgb_on %.0f pairs %.0f %.0f %.0f |%s\n", k, r->flash_on,
               r->ir.t_streamon - r->t_open_start, r->rgb.t_streamon - r->t_open_start, at[0], at[1], at[2], line);
        ff_cam_ring_stop(r);
        (void)poll(NULL, 0, gap);
    }
    return 0;
}
