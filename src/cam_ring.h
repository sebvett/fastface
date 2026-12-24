#ifndef FASTFACE_CAM_RING_H
#define FASTFACE_CAM_RING_H

#include <pthread.h>
#include <stdint.h>

#define FF_RGB_WIDTH   640
#define FF_RGB_HEIGHT  480
#define FF_RGB_BYTES   (FF_RGB_WIDTH * FF_RGB_HEIGHT * 2) /* YUYV */

#define FF_IR_WIDTH    640
#define FF_IR_HEIGHT   360
#define FF_IR_BYTES    (FF_IR_WIDTH * FF_IR_HEIGHT)        /* GREY */

#define FF_RING_SLOTS       16
#define FF_V4L2_BUFFERS     4
#define FF_SYNC_TOL_MS      5.0
#define FF_RGB_STALE_MS     500.0 /* cameras slow down in the dark; older than this is stalled */

struct ff_frame_pair {
    uint64_t seq;
    int ir_repeat;  /* same infrared image as the previous frame, now with its colour image */

    int has_ir;
    uint32_t ir_w;
    uint32_t ir_h;
    uint32_t ir_bytesperline;
    uint32_t ir_bytesused;
    double ir_ktime_ms;
    double ir_arrive_ms;
    double ir_luma;
    uint8_t ir[FF_IR_BYTES];

    int has_rgb;
    uint32_t rgb_w;
    uint32_t rgb_h;
    uint32_t rgb_bytesperline;
    uint32_t rgb_bytesused;
    double rgb_ktime_ms;
    double rgb_arrive_ms;
    double rgb_luma;
    int rgb_dark;  /* no RGB frame because the camera is working and the scene is dark;
                    * rgb_ktime_ms is then the time of the image that showed it */
    uint8_t rgb[FF_RGB_BYTES];

    double dt_ms; /* rgb_ktime_ms - ir_ktime_ms when paired, else 0.0 */
};

struct ff_v4l2_buf {
    void *start;
    size_t length;
};

struct ff_cam_dev {
    const char *name;
    const char *path;
    int fd;
    uint32_t width;
    uint32_t height;
    uint32_t pixfmt;
    uint32_t bytesperline;
    struct ff_v4l2_buf bufs[FF_V4L2_BUFFERS];
    int nbufs;
    int open_rc;
    int frames;
    double t_open_start;
    double t_opened;
    double t_streamon;
    double t_first_frame;
    double t_last_frame;
};

struct ff_cam_ring {
    /* Set before ff_cam_ring_start (which clears everything else). An infrared image is
     * handed out alone while the colour camera has shown nothing usable. With this set, its
     * colour image, if it still arrives, gives a second frame with ir_repeat = 1. */
    int late_pairs;

    struct ff_cam_dev rgb;
    struct ff_cam_dev ir;
    double dark_luma_thresh;

    /* Parallel open & first-arrival stats (monotonic ms) */
    double t_open_start;
    double t_open_done;
    double ir_first_ms;
    double rgb_first_ms;
    double first_pair_ms;

    /* Capture thread state */
    pthread_t cap_thread;
    int cap_started;
    int stop_flag;

    /* Ring buffer (producer: cap_thread, consumer: caller) */
    pthread_mutex_t mu;
    pthread_cond_t cv;
    struct ff_frame_pair slots[FF_RING_SLOTS];
    uint64_t head;      /* next write index (monotonic) */
    uint64_t tail;      /* next read index (monotonic) */
    uint64_t seq;
    uint64_t dropped;
    uint64_t paired_count;
    uint64_t ir_only_count;
};

double ff_now_ms(void);

/* `r` must be zeroed (calloc) apart from late_pairs. */
int ff_cam_ring_start(struct ff_cam_ring *r, const char *rgb_path, const char *ir_path,
                      double dark_luma_thresh);

/* Copies the latest available frame pair (dropping stale unread ones).
 * Returns 1 on frame, 0 on timeout, -1 on stop/error. */
int ff_cam_ring_pop(struct ff_cam_ring *r, struct ff_frame_pair *out, int timeout_ms);

void ff_cam_ring_stop(struct ff_cam_ring *r);

/* Converts YUYV image (w x h) to packed BGR uint8 buffer (w * h * 3). */
void ff_yuyv_to_bgr(const uint8_t *yuyv, uint32_t w, uint32_t h, uint32_t bytesperline,
                    uint8_t *bgr);

/* Converts GREY image (w x h) to packed BGR uint8 buffer (w * h * 3). */
void ff_grey_to_bgr(const uint8_t *grey, uint32_t w, uint32_t h, uint32_t bytesperline,
                    uint8_t *bgr);

#endif /* FASTFACE_CAM_RING_H */
