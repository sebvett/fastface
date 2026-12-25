#ifndef FASTFACE_CAM_RING_H
#define FASTFACE_CAM_RING_H

#include "cam_convert.h"

#include <pthread.h>
#include <semaphore.h>
#include <stdint.h>

#define FF_RGB_WIDTH   640
#define FF_RGB_HEIGHT  480
#define FF_RGB_BYTES   (FF_RGB_WIDTH * FF_RGB_HEIGHT * 2) /* YUYV */

#define FF_IR_WIDTH    640
#define FF_IR_HEIGHT   360
#define FF_IR_BYTES    (FF_IR_WIDTH * FF_IR_HEIGHT)        /* GREY */

#define FF_RING_SLOTS       16
#define FF_FLASH_STEP       2   /* with the flash, every other infrared image is lit */
#define FF_V4L2_BUFFERS     4
#define FF_SYNC_TOL_MS      5.0
#define FF_FLASH_SYNC_MS    20.0  /* the same with the flash, where infrared images are 68 ms apart */
#define FF_RGB_STALE_MS     500.0 /* cameras slow down in the dark; older than this is stalled */

struct ff_frame_pair {
    uint64_t seq;
    int ir_repeat;  /* same infrared image as the previous frame, now with its colour image */

    int has_ir;
    uint32_t ir_w;
    uint32_t ir_h;
    uint32_t ir_bytesperline;
    uint32_t ir_bytesused;
    uint32_t ir_frame;    /* the camera's own number for the infrared image; gaps are lost images */
    double ir_ktime_ms;
    double ir_since_ms;   /* with the flash: the older of the lit and the unlit image; else ir_ktime_ms */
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

/* What the cameras delivered right after they were started, for the log. */
#define FF_TRACE_EVENTS 40
struct ff_cam_event {
    char kind;          /* i, c: infrared, colour image; x, y: the same but damaged;
                         * e: first infrared image, marked as faulty but complete;
                         * L, U, ?: the camera says that image was lit, unlit, or does not say;
                         * P, A: handed out with colour, without */
    uint32_t frame;     /* the camera's number; for P and A that of the infrared image */
    float taken_ms;     /* both since the start; 0 = does not apply */
    float at_ms;
    float luma;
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
    uint32_t pixfmt;        /* of the images handed out: GREY or YUYV */
    uint32_t bytesperline;
    struct ff_conv conv;    /* in use (fourcc not 0) if the camera delivers something else */
    struct ff_v4l2_buf bufs[FF_V4L2_BUFFERS];
    int nbufs;
    unsigned raw_max;       /* Y16: the largest value seen, once stopped */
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

    /* Also set before the start. Ask the infrared camera to light every other frame and hand
     * out only what its own light adds: lit minus unlit. Room light, and pictures that a
     * screen makes itself, cancel out. Cameras that cannot do it, or do not say which frames
     * were lit, run normally: see flash_on. So do cameras whose images have to be converted:
     * the subtraction has only been measured on GREY. */
    int flash;
    int flash_on;       /* the flash is running; infrared images are differences */

    struct ff_cam_dev rgb;
    struct ff_cam_dev ir;
    double dark_luma_thresh;

    /* Parallel open & first-arrival stats (monotonic ms) */
    double t_open_start;
    double t_open_done;
    double ir_first_ms;
    double rgb_first_ms;
    double first_pair_ms;

    struct ff_cam_event events[FF_TRACE_EVENTS];
    int n_events;

    int meta_fd;        /* per-frame data of the infrared camera, or -1 */
    struct ff_v4l2_buf meta_bufs[FF_V4L2_BUFFERS];
    int meta_nbufs;
    sem_t flash_set;    /* the flash must be set before either camera streams */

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

/* Moves out up to `n` stored frames, oldest first: the newest ones that have a colour image
 * and an infrared image taken before `before`, and nothing in them from before `since`. No
 * infrared image is missing between them, given that the camera's numbers go up by `step`
 * from one to the next. Neither this nor ff_cam_ring_pop returns them again. Returns how many. */
int ff_cam_ring_recent(struct ff_cam_ring *r, struct ff_frame_pair *out, int n,
                       double since, double before, uint32_t step);

void ff_cam_ring_stop(struct ff_cam_ring *r);

/* The events above in one line, at most `size` bytes. */
void ff_cam_ring_trace(struct ff_cam_ring *r, char *out, size_t size);

/* Converts YUYV image (w x h) to packed BGR uint8 buffer (w * h * 3). */
void ff_yuyv_to_bgr(const uint8_t *yuyv, uint32_t w, uint32_t h, uint32_t bytesperline,
                    uint8_t *bgr);

/* Converts GREY image (w x h) to packed BGR uint8 buffer (w * h * 3). */
void ff_grey_to_bgr(const uint8_t *grey, uint32_t w, uint32_t h, uint32_t bytesperline,
                    uint8_t *bgr);

#endif /* FASTFACE_CAM_RING_H */
