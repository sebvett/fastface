#ifndef FASTFACE_FACE_PIPE_H
#define FASTFACE_FACE_PIPE_H

#include <stddef.h>
#include <stdint.h>

#define FF_MAX_DETS       16
#define FF_EMB_DIM        512
#define FF_MAX_TEMPLATES  8

#define FF_DEFAULT_DET_MODEL "/var/lib/fastface/models/face_detection_yunet_2023mar.onnx"
#define FF_DEFAULT_REC_MODEL "/var/lib/fastface/models/w600k_mbf.onnx"
#define FF_DEFAULT_PALM_MODEL "/var/lib/fastface/models/palm_detection_mediapipe_2023feb.onnx"
#define FF_MAX_PALMS      4

struct ff_face_det {
    float x;
    float y;
    float w;
    float h;
    float score;
    /* 5 landmarks: right_eye, left_eye, nose_tip, right_mouth, left_mouth */
    float kps[5][2];
};

/* MediaPipe palm detection. Keypoints: 0 wrist, 1 index MCP, 2 middle MCP,
 * 3 ring MCP, 4 pinky MCP, 5 thumb CMC, 6 thumb MCP. Image pixel coordinates. */
struct ff_palm_det {
    float x;
    float y;
    float w;
    float h;
    float score;
    float kps[7][2];
};

struct ff_template_store {
    uint32_t magic;
    uint32_t version;
    uint32_t emb_dim;
    uint32_t n_ir;
    uint32_t n_rgb;
    float    ir[FF_MAX_TEMPLATES][FF_EMB_DIM];
    float    rgb[FF_MAX_TEMPLATES][FF_EMB_DIM];
};

/* Stored faces must have length 1 (see ff_cosine_sim): longer ones would score high
 * against anybody. Also checks the header and counts. */
int ff_templates_valid(const struct ff_template_store *st);

/* Every IR template must resemble another, in one unbroken chain. Not "all resemble all":
 * the same person scores as low as 0.24 between head poses, but each pose is close to a
 * neighbouring one. Strangers stay below about 0.25. */
#define FF_SAME_PERSON_SIM 0.40f
int ff_templates_one_person(const struct ff_template_store *st);

struct ff_face_pipe;

/* Open ONNX Runtime (via dlopen) and load detector + recognizer sessions.
 * Pass NULL for det_model/rec_model to use defaults.
 * rec_swap_rb: 0 for RGB input, 1 for BGR input (InsightFace glintr100/w600k use RGB). */
struct ff_face_pipe *ff_face_pipe_open(const char *det_model, const char *rec_model,
                                       int intra_threads, int rec_swap_rb);

void ff_face_pipe_close(struct ff_face_pipe *p);

const char *ff_face_pipe_rec_name(const struct ff_face_pipe *p);
int ff_face_pipe_emb_dim(const struct ff_face_pipe *p);

/* Detect faces in a GREY image (e.g., 640x360 IR). Returns number of detections
 * sorted by score descending (up to max_dets), or -1 on error. */
int ff_detect_grey(struct ff_face_pipe *p, const uint8_t *grey,
                   uint32_t w, uint32_t h, uint32_t bpl,
                   float score_thresh, struct ff_face_det *out, int max_dets);

/* Detect faces in a YUYV image (e.g., 640x480 RGB). */
int ff_detect_yuyv(struct ff_face_pipe *p, const uint8_t *yuyv,
                   uint32_t w, uint32_t h, uint32_t bpl,
                   float score_thresh, struct ff_face_det *out, int max_dets);

/* Optional palm detector used for the raised-hand confirmation gesture.
 * Returns 0 on success, -1 if the model cannot be loaded (gesture unavailable). */
int ff_face_pipe_load_palm(struct ff_face_pipe *p, const char *model_path, int intra_threads);
int ff_face_pipe_has_palm(const struct ff_face_pipe *p);

/* Detect palms. Returns count sorted by score (up to max_dets), 0 if none, -1 on error. */
int ff_detect_palm_grey(struct ff_face_pipe *p, const uint8_t *grey,
                        uint32_t w, uint32_t h, uint32_t bpl,
                        float score_thresh, struct ff_palm_det *out, int max_dets);
int ff_detect_palm_yuyv(struct ff_face_pipe *p, const uint8_t *yuyv,
                        uint32_t w, uint32_t h, uint32_t bpl,
                        float score_thresh, struct ff_palm_det *out, int max_dets);

/* Umeyama 5-point similarity alignment + bilinear warp to 112x112 packed BGR. */
void ff_align_grey_112(const uint8_t *grey, uint32_t w, uint32_t h, uint32_t bpl,
                       const float kps[5][2], uint8_t out_bgr[112 * 112 * 3]);

void ff_align_yuyv_112(const uint8_t *yuyv, uint32_t w, uint32_t h, uint32_t bpl,
                       const float kps[5][2], uint8_t out_bgr[112 * 112 * 3]);

/* Run recognition backbone on 112x112 packed BGR crop and L2-normalize output.
 * Returns embedding dimension (>0) on success, -1 on error. */
int ff_rec_embed_112(struct ff_face_pipe *p, const uint8_t crop_bgr[112 * 112 * 3],
                     float out_emb[FF_EMB_DIM]);

/* Cosine similarity between two L2-normalized vectors of length dim. */
float ff_cosine_sim(const float *a, const float *b, int dim);

/* Best cosine similarity against stored IR or RGB templates. Returns -1.0f if empty. */
float ff_templates_best_sim(const struct ff_template_store *st, int is_ir,
                            const float *emb, int dim);

/* Add L2-normalized template (rotates oldest slot if full). */
int ff_templates_add(struct ff_template_store *st, int is_ir,
                     const float *emb, int dim);

/* Load/save 0600 binary template file. Load returns 0 on success, -1 if missing/invalid. */
int ff_templates_load(const char *path, struct ff_template_store *st);
int ff_templates_save(const char *path, const struct ff_template_store *st);

#endif /* FASTFACE_FACE_PIPE_H */
