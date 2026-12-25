#ifndef FASTFACE_CAM_CONVERT_H
#define FASTFACE_CAM_CONVERT_H

#include <stddef.h>
#include <stdint.h>

/*
 * Cameras that do not deliver the two formats the rest of fastface works on: Y16 and NV12
 * infrared become GREY (one byte per pixel, no padding), MJPG colour becomes YUYV. GREY and
 * YUYV cameras never come here.
 *
 * The brightness of an infrared image is evidence: a screen is dark in infrared. So the scale
 * is fixed for as long as the camera runs, and where it is not certain it is chosen so that a
 * picture can come out darker than it was, never brighter.
 */
struct ff_conv {
    uint32_t fourcc;      /* what the camera delivers; 0 = no conversion */
    uint32_t w, h;
    uint32_t bpl;         /* of the camera's image; not used for MJPG */
    int      bits;        /* Y16: significant bits, counted from the lowest */
    unsigned raw_max;     /* Y16: the largest value seen so far */
    uint8_t *out;
    size_t   out_len;
    void    *jpeg;        /* decoder, MJPG only */
    uint8_t *planes;
};

/* 1 if `fourcc` is a format this file converts. */
int ff_conv_supported(uint32_t fourcc);

/* `bits` (10, 12, 14 or 16) only matters for Y16. Refuses sizes whose result is larger than
 * `cap` bytes. Returns 0, or -1 with nothing left to free. */
int ff_conv_init(struct ff_conv *c, uint32_t fourcc, uint32_t w, uint32_t h, uint32_t bpl,
                 int bits, size_t cap);

/* The converted image (c->out_len bytes, valid until the next call), or NULL if `data` is
 * short, damaged, or not what the camera promised. Never reads beyond `len`. */
const uint8_t *ff_conv_frame(struct ff_conv *c, const uint8_t *data, size_t len);

void ff_conv_free(struct ff_conv *c);

/* Is the library that decodes MJPG installed? */
int ff_conv_jpeg_available(void);

#endif /* FASTFACE_CAM_CONVERT_H */
