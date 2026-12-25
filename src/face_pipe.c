#include "face_pipe.h"
#include "onnxruntime_c_api.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define FF_TPL_MAGIC   0x4654504Cu /* "FTPL" */
#define FF_TPL_VERSION 1u
#define FF_NMS_THRESH  0.3f

#ifndef FF_ORT_LIB_PRIMARY          /* Debian and Ubuntu keep it elsewhere */
#define FF_ORT_LIB_PRIMARY  "/usr/lib64/libonnxruntime.so.1"
#endif
#ifdef FF_ORT_KEEP_LOADED           /* Debian 13's 1.21 crashes at exit once unloaded */
#define FF_ORT_DLOPEN_FLAGS (RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE)
#else
#define FF_ORT_DLOPEN_FLAGS (RTLD_NOW | RTLD_LOCAL)
#endif
#define FF_ORT_LIB_FALLBACK "/usr/share/irlume/onnxruntime/lib/libonnxruntime.so.1"

typedef const OrtApiBase *(*ort_get_api_base_fn)(void);

static const float FF_ARCFACE_DST[5][2] = {
    { 38.2946f, 51.6963f },
    { 73.5318f, 51.5014f },
    { 56.0252f, 71.7366f },
    { 41.5493f, 92.3655f },
    { 70.7299f, 92.2041f },
};

static const int FF_YUNET_STRIDES[3] = { 8, 16, 32 };

struct tensor_desc {
    char *name;
    ONNXTensorElementDataType elem_type;
    size_t ndims;
    int64_t dims[8];
};

struct ort_sess {
    OrtSession *session;
    OrtAllocator *alloc;
    OrtMemoryInfo *mem;
    size_t n_in;
    size_t n_out;
    struct tensor_desc *in;
    struct tensor_desc *out;
};

struct ff_face_pipe {
    void *ort_dl;
    const OrtApi *ort;
    OrtEnv *env;

    struct ort_sess det;
    struct ort_sess rec;

    int rec_swap_rb;
    int emb_dim;
    char rec_name[128];

    /* Pre-allocated detector buffers and mappings. */
    uint32_t det_w;
    uint32_t det_h;
    float *det_buf;
    OrtValue *det_in;
    const char *det_in_names[1];
    const char **det_out_names;
    OrtValue **det_outs;
    int det_cls_idx[3];
    int det_obj_idx[3];
    int det_bbox_idx[3];
    int det_kps_idx[3];
    struct ff_face_det *cand_buf;
    size_t cand_cap;

    /* Pre-allocated recognizer buffers. */
    uint32_t rec_w;
    uint32_t rec_h;
    float *rec_buf;
    OrtValue *rec_in;
    const char *rec_in_names[1];
    const char **rec_out_names;
    OrtValue **rec_outs;

    /* Optional palm detector (raised-hand confirmation). */
    struct ort_sess palm;
    int palm_loaded;
    int palm_nhwc;
    uint32_t palm_sz;
    float *palm_buf;
    OrtValue *palm_in;
    const char *palm_in_names[1];
    const char **palm_out_names;
    OrtValue **palm_outs;
    int palm_reg_idx;
    int palm_score_idx;
    size_t palm_n_anchors;
    float *palm_anchors; /* (cx, cy) normalized, palm_n_anchors pairs */
    struct ff_palm_det *palm_cands;
};

static int ort_check(const OrtApi *ort, OrtStatus *status, const char *what) {
    if (status != NULL) {
        const char *msg = ort->GetErrorMessage(status);
        fprintf(stderr, "fastface ORT error [%s]: %s\n", what, msg ? msg : "(null)");
        ort->ReleaseStatus(status);
        return -1;
    }
    return 0;
}

static void ort_ignore(const OrtApi *ort, OrtStatus *status) {
    if (status != NULL) {
        ort->ReleaseStatus(status);
    }
}

static void copy_basename(char *dst, size_t dst_sz, const char *path) {
    if (!dst || dst_sz == 0) {
        return;
    }
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    size_t len = strlen(base);
    if (len >= dst_sz) {
        len = dst_sz - 1;
    }
    memcpy(dst, base, len);
    dst[len] = '\0';
}

static void sess_close(const OrtApi *ort, struct ort_sess *s) {
    if (!ort) {
        memset(s, 0, sizeof(*s));
        return;
    }
    if (s->in) {
        for (size_t i = 0; i < s->n_in; i++) {
            if (s->in[i].name && s->alloc) {
                ort_ignore(ort, ort->AllocatorFree(s->alloc, s->in[i].name));
            }
        }
        free(s->in);
    }
    if (s->out) {
        for (size_t i = 0; i < s->n_out; i++) {
            if (s->out[i].name && s->alloc) {
                ort_ignore(ort, ort->AllocatorFree(s->alloc, s->out[i].name));
            }
        }
        free(s->out);
    }
    if (s->mem) {
        ort->ReleaseMemoryInfo(s->mem);
    }
    if (s->session) {
        ort->ReleaseSession(s->session);
    }
    memset(s, 0, sizeof(*s));
}

static int inspect_tensor(const OrtApi *ort, OrtSession *session, OrtAllocator *alloc,
                          size_t idx, int is_input, struct tensor_desc *td) {
    memset(td, 0, sizeof(*td));
    OrtStatus *st = is_input
        ? ort->SessionGetInputName(session, idx, alloc, &td->name)
        : ort->SessionGetOutputName(session, idx, alloc, &td->name);
    if (ort_check(ort, st, is_input ? "GetInputName" : "GetOutputName") != 0) {
        return -1;
    }

    OrtTypeInfo *ti = NULL;
    st = is_input
        ? ort->SessionGetInputTypeInfo(session, idx, &ti)
        : ort->SessionGetOutputTypeInfo(session, idx, &ti);
    if (ort_check(ort, st, is_input ? "GetInputTypeInfo" : "GetOutputTypeInfo") != 0) {
        return -1;
    }

    const OrtTensorTypeAndShapeInfo *tsi = NULL;
    if (ort_check(ort, ort->CastTypeInfoToTensorInfo(ti, &tsi),
                  "CastTypeInfoToTensorInfo") != 0) {
        ort->ReleaseTypeInfo(ti);
        return -1;
    }
    if (tsi) {
        if (ort_check(ort, ort->GetTensorElementType(tsi, &td->elem_type),
                      "GetTensorElementType") != 0) {
            ort->ReleaseTypeInfo(ti);
            return -1;
        }
        size_t nd = 0;
        if (ort_check(ort, ort->GetDimensionsCount(tsi, &nd),
                      "GetDimensionsCount") != 0) {
            ort->ReleaseTypeInfo(ti);
            return -1;
        }
        if (nd > 8) {
            nd = 8;
        }
        td->ndims = nd;
        if (nd > 0 && ort_check(ort, ort->GetDimensions(tsi, td->dims, nd),
                                "GetDimensions") != 0) {
            ort->ReleaseTypeInfo(ti);
            return -1;
        }
    }
    ort->ReleaseTypeInfo(ti);
    return 0;
}

/*
 * ONNX Runtime worker threads busy-wait after each run by default. With three sessions
 * (detector, recognizer, palm) run back to back plus two camera capture threads, those
 * spinning pools starve each other: measured live, verify ran at 9-13 fps with spinning
 * and 17 fps without (recognize 28-35 ms -> 14 ms, palm 20-33 ms -> 12 ms).
 * FF_ORT_SPIN=1 restores spinning for benchmarking.
 */
static int ff_ort_allow_spinning(void) {
    const char *e = getenv("FF_ORT_SPIN");
    return (e && e[0] == '1') ? 1 : 0;
}

static int sess_open(struct ff_face_pipe *p, struct ort_sess *s,
                     const char *path, int intra_threads) {
    memset(s, 0, sizeof(*s));
    const OrtApi *ort = p->ort;

    OrtSessionOptions *opts = NULL;
    if (ort_check(ort, ort->CreateSessionOptions(&opts), "CreateSessionOptions") != 0) {
        return -1;
    }
    if (ort_check(ort, ort->SetIntraOpNumThreads(opts, intra_threads),
                  "SetIntraOpNumThreads") != 0 ||
        ort_check(ort, ort->SetInterOpNumThreads(opts, 1),
                  "SetInterOpNumThreads") != 0 ||
        ort_check(ort, ort->SetSessionGraphOptimizationLevel(opts, ORT_ENABLE_ALL),
                  "SetSessionGraphOptimizationLevel") != 0 ||
        ort_check(ort, ort->AddSessionConfigEntry(opts, "session.intra_op.allow_spinning",
                                                  ff_ort_allow_spinning() ? "1" : "0"),
                  "AddSessionConfigEntry(allow_spinning)") != 0) {
        ort->ReleaseSessionOptions(opts);
        return -1;
    }

    OrtStatus *st = ort->CreateSession(p->env, path, opts, &s->session);
    ort->ReleaseSessionOptions(opts);
    if (ort_check(ort, st, path) != 0) {
        return -1;
    }

    if (ort_check(ort, ort->GetAllocatorWithDefaultOptions(&s->alloc), "GetAllocator") != 0 ||
        ort_check(ort, ort->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &s->mem),
                  "CreateCpuMemoryInfo") != 0 ||
        ort_check(ort, ort->SessionGetInputCount(s->session, &s->n_in), "InputCount") != 0 ||
        ort_check(ort, ort->SessionGetOutputCount(s->session, &s->n_out), "OutputCount") != 0) {
        sess_close(ort, s);
        return -1;
    }

    if (s->n_in == 0 || s->n_out == 0) {
        sess_close(ort, s);
        return -1;
    }

    s->in = calloc(s->n_in, sizeof(*s->in));
    s->out = calloc(s->n_out, sizeof(*s->out));
    if (!s->in || !s->out) {
        sess_close(ort, s);
        return -1;
    }

    for (size_t i = 0; i < s->n_in; i++) {
        if (inspect_tensor(ort, s->session, s->alloc, i, 1, &s->in[i]) != 0) {
            sess_close(ort, s);
            return -1;
        }
    }
    for (size_t i = 0; i < s->n_out; i++) {
        if (inspect_tensor(ort, s->session, s->alloc, i, 0, &s->out[i]) != 0) {
            sess_close(ort, s);
            return -1;
        }
    }
    return 0;
}

static int resolve_nchw_shape(const struct tensor_desc *td, int64_t def_h, int64_t def_w,
                              int64_t out_dims[4], size_t *out_elems) {
    if (td->ndims != 4 || td->elem_type != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) {
        return -1;
    }
    out_dims[0] = (td->dims[0] > 0) ? td->dims[0] : 1;
    out_dims[1] = (td->dims[1] > 0) ? td->dims[1] : 3;
    out_dims[2] = (td->dims[2] > 0) ? td->dims[2] : def_h;
    out_dims[3] = (td->dims[3] > 0) ? td->dims[3] : def_w;
    if (out_dims[0] != 1 || out_dims[1] != 3 || out_dims[2] <= 0 || out_dims[3] <= 0) {
        return -1;
    }
    *out_elems = (size_t)out_dims[0] * (size_t)out_dims[1] *
                 (size_t)out_dims[2] * (size_t)out_dims[3];
    return 0;
}

static int find_output_by_name(const struct ort_sess *s, const char *name) {
    for (size_t i = 0; i < s->n_out; i++) {
        if (s->out[i].name && strcmp(s->out[i].name, name) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static int map_yunet_outputs(struct ff_face_pipe *p) {
    if (p->det.n_out < 12) {
        return -1;
    }
    int all_found = 1;
    for (int s = 0; s < 3; s++) {
        char name[32];
        int st = FF_YUNET_STRIDES[s];
        snprintf(name, sizeof(name), "cls_%d", st);
        p->det_cls_idx[s] = find_output_by_name(&p->det, name);
        snprintf(name, sizeof(name), "obj_%d", st);
        p->det_obj_idx[s] = find_output_by_name(&p->det, name);
        snprintf(name, sizeof(name), "bbox_%d", st);
        p->det_bbox_idx[s] = find_output_by_name(&p->det, name);
        snprintf(name, sizeof(name), "kps_%d", st);
        p->det_kps_idx[s] = find_output_by_name(&p->det, name);
        if (p->det_cls_idx[s] < 0 || p->det_obj_idx[s] < 0 ||
            p->det_bbox_idx[s] < 0 || p->det_kps_idx[s] < 0) {
            all_found = 0;
        }
    }
    if (!all_found) {
        /* Positional fallback matching standard YuNet export order. */
        for (int s = 0; s < 3; s++) {
            p->det_cls_idx[s] = s;
            p->det_obj_idx[s] = 3 + s;
            p->det_bbox_idx[s] = 6 + s;
            p->det_kps_idx[s] = 9 + s;
        }
    }
    return 0;
}

static int load_ort_runtime(struct ff_face_pipe *p) {
    const char *candidates[2] = { FF_ORT_LIB_PRIMARY, FF_ORT_LIB_FALLBACK };
    for (size_t i = 0; i < 2; i++) {
        p->ort_dl = dlopen(candidates[i], FF_ORT_DLOPEN_FLAGS);
        if (p->ort_dl) {
            break;
        }
    }
    if (!p->ort_dl) {
        fprintf(stderr, "fastface: failed to dlopen libonnxruntime.so.1: %s\n", dlerror());
        return -1;
    }

    ort_get_api_base_fn get_base = NULL;
    *(void **)(&get_base) = dlsym(p->ort_dl, "OrtGetApiBase");
    if (!get_base) {
        fprintf(stderr, "fastface: dlsym(OrtGetApiBase) failed\n");
        return -1;
    }
    const OrtApiBase *base = get_base();
    if (!base) {
        fprintf(stderr, "fastface: OrtGetApiBase returned NULL\n");
        return -1;
    }

    const uint32_t versions[] = { ORT_API_VERSION, 24, 22, 20, 17 };
    for (size_t i = 0; i < sizeof(versions) / sizeof(versions[0]); i++) {
        p->ort = base->GetApi(versions[i]);
        if (p->ort) {
            break;
        }
    }
    if (!p->ort) {
        fprintf(stderr, "fastface: no compatible ORT API version found\n");
        return -1;
    }

    if (ort_check(p->ort, p->ort->CreateEnv(ORT_LOGGING_LEVEL_WARNING, "fastface", &p->env),
                  "CreateEnv") != 0) {
        return -1;
    }
    return 0;
}

struct ff_face_pipe *ff_face_pipe_open(const char *det_model, const char *rec_model,
                                       int intra_threads, int rec_swap_rb) {
    if (!det_model || !det_model[0]) {
        if (access(FF_DEFAULT_DET_MODEL, R_OK) == 0) {
            det_model = FF_DEFAULT_DET_MODEL;
        } else if (access("models/face_detection_yunet_2023mar.onnx", R_OK) == 0) {
            det_model = "models/face_detection_yunet_2023mar.onnx";
        } else {
            det_model = "/usr/share/irlume/models/face_detection_yunet_2023mar.onnx";
        }
    }
    if (!rec_model || !rec_model[0]) {
        if (access(FF_DEFAULT_REC_MODEL, R_OK) == 0) {
            rec_model = FF_DEFAULT_REC_MODEL;
        } else if (access("models/w600k_mbf.onnx", R_OK) == 0) {
            rec_model = "models/w600k_mbf.onnx";
        } else {
            rec_model = "/usr/share/irlume/models/glintr100.onnx";
        }
    }
    if (intra_threads < 1) {
        intra_threads = 1;
    }

    struct ff_face_pipe *p = calloc(1, sizeof(*p));
    if (!p) {
        return NULL;
    }
    p->rec_swap_rb = rec_swap_rb ? 1 : 0;
    copy_basename(p->rec_name, sizeof(p->rec_name), rec_model);

    if (load_ort_runtime(p) != 0) {
        ff_face_pipe_close(p);
        return NULL;
    }

    if (sess_open(p, &p->det, det_model, intra_threads) != 0 ||
        sess_open(p, &p->rec, rec_model, intra_threads) != 0) {
        ff_face_pipe_close(p);
        return NULL;
    }

    if (map_yunet_outputs(p) != 0) {
        fprintf(stderr, "fastface: detector must have at least 12 YuNet output tensors\n");
        ff_face_pipe_close(p);
        return NULL;
    }

    int64_t det_dims[4] = {0};
    size_t det_elems = 0;
    if (resolve_nchw_shape(&p->det.in[0], 640, 640, det_dims, &det_elems) != 0) {
        fprintf(stderr, "fastface: unsupported detector input shape\n");
        ff_face_pipe_close(p);
        return NULL;
    }
    p->det_h = (uint32_t)det_dims[2];
    p->det_w = (uint32_t)det_dims[3];
    p->det_buf = calloc(det_elems, sizeof(float));
    p->det_out_names = calloc(p->det.n_out, sizeof(*p->det_out_names));
    p->det_outs = calloc(p->det.n_out, sizeof(*p->det_outs));

    size_t total_cells = 0;
    for (int s = 0; s < 3; s++) {
        uint32_t st = (uint32_t)FF_YUNET_STRIDES[s];
        total_cells += (size_t)(p->det_w / st) * (size_t)(p->det_h / st);
    }
    p->cand_cap = total_cells ? total_cells : FF_MAX_DETS;
    p->cand_buf = malloc(p->cand_cap * sizeof(*p->cand_buf));

    if (!p->det_buf || !p->det_out_names || !p->det_outs || !p->cand_buf ||
        ort_check(p->ort, p->ort->CreateTensorWithDataAsOrtValue(
                      p->det.mem, p->det_buf, det_elems * sizeof(float),
                      det_dims, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &p->det_in),
                  "CreateTensor(det)") != 0) {
        ff_face_pipe_close(p);
        return NULL;
    }
    p->det_in_names[0] = p->det.in[0].name;
    for (size_t i = 0; i < p->det.n_out; i++) {
        p->det_out_names[i] = p->det.out[i].name;
    }

    int64_t rec_dims[4] = {0};
    size_t rec_elems = 0;
    if (resolve_nchw_shape(&p->rec.in[0], 112, 112, rec_dims, &rec_elems) != 0 ||
        rec_dims[2] != 112 || rec_dims[3] != 112) {
        fprintf(stderr, "fastface: unsupported recognizer input shape\n");
        ff_face_pipe_close(p);
        return NULL;
    }
    p->rec_h = (uint32_t)rec_dims[2];
    p->rec_w = (uint32_t)rec_dims[3];

    p->emb_dim = FF_EMB_DIM;
    if (p->rec.out[0].ndims > 0) {
        int64_t last_d = p->rec.out[0].dims[p->rec.out[0].ndims - 1];
        if (last_d > 0 && last_d <= FF_EMB_DIM) {
            p->emb_dim = (int)last_d;
        }
    }

    p->rec_buf = calloc(rec_elems, sizeof(float));
    p->rec_out_names = calloc(p->rec.n_out, sizeof(*p->rec_out_names));
    p->rec_outs = calloc(p->rec.n_out, sizeof(*p->rec_outs));
    if (!p->rec_buf || !p->rec_out_names || !p->rec_outs ||
        ort_check(p->ort, p->ort->CreateTensorWithDataAsOrtValue(
                      p->rec.mem, p->rec_buf, rec_elems * sizeof(float),
                      rec_dims, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &p->rec_in),
                  "CreateTensor(rec)") != 0) {
        ff_face_pipe_close(p);
        return NULL;
    }
    p->rec_in_names[0] = p->rec.in[0].name;
    for (size_t i = 0; i < p->rec.n_out; i++) {
        p->rec_out_names[i] = p->rec.out[i].name;
    }

    return p;
}

void ff_face_pipe_close(struct ff_face_pipe *p) {
    if (!p) {
        return;
    }
    if (p->ort) {
        if (p->det_in) {
            p->ort->ReleaseValue(p->det_in);
        }
        if (p->rec_in) {
            p->ort->ReleaseValue(p->rec_in);
        }
        if (p->palm_in) {
            p->ort->ReleaseValue(p->palm_in);
        }
        sess_close(p->ort, &p->det);
        sess_close(p->ort, &p->rec);
        sess_close(p->ort, &p->palm);
        if (p->env) {
            p->ort->ReleaseEnv(p->env);
        }
    }
    free(p->det_buf);
    free(p->det_out_names);
    free(p->det_outs);
    free(p->cand_buf);
    free(p->rec_buf);
    free(p->rec_out_names);
    free(p->rec_outs);
    free(p->palm_buf);
    free(p->palm_out_names);
    free(p->palm_outs);
    free(p->palm_anchors);
    free(p->palm_cands);
    if (p->ort_dl) {
        dlclose(p->ort_dl);
    }
    free(p);
}

const char *ff_face_pipe_rec_name(const struct ff_face_pipe *p) {
    return p ? p->rec_name : "";
}

int ff_face_pipe_emb_dim(const struct ff_face_pipe *p) {
    return p ? p->emb_dim : 0;
}

static inline float clamp01(float v) {
    if (v < 0.0f) return 0.0f;
    if (v > 1.0f) return 1.0f;
    return v;
}

static inline float clamp255(float v) {
    if (v < 0.0f) return 0.0f;
    if (v > 255.0f) return 255.0f;
    return v;
}

static inline uint8_t clamp_u8(float v) {
    if (v <= 0.0f) return 0;
    if (v >= 255.0f) return 255;
    return (uint8_t)(v + 0.5f);
}

static inline void yuyv_sample_bgr(const uint8_t *row, uint32_t x,
                                   float *b, float *g, float *r) {
    uint32_t pair = (x & ~1u) * 2u;
    float yf = (float)row[pair + ((x & 1u) ? 2u : 0u)];
    float uf = (float)row[pair + 1u] - 128.0f;
    float vf = (float)row[pair + 3u] - 128.0f;
    *b = clamp255(yf + 1.772f * uf);
    *g = clamp255(yf - 0.344136f * uf - 0.714136f * vf);
    *r = clamp255(yf + 1.402f * vf);
}

static float letterbox_grey(const uint8_t *grey, uint32_t w, uint32_t h, uint32_t bpl,
                            float *chw, uint32_t dst_w, uint32_t dst_h) {
    float sx_scale = (float)dst_w / (float)w;
    float sy_scale = (float)dst_h / (float)h;
    float scale = (sx_scale < sy_scale) ? sx_scale : sy_scale;
    uint32_t new_w = (uint32_t)lrintf((float)w * scale);
    uint32_t new_h = (uint32_t)lrintf((float)h * scale);
    if (new_w < 1) new_w = 1;
    if (new_h < 1) new_h = 1;
    if (new_w > dst_w) new_w = dst_w;
    if (new_h > dst_h) new_h = dst_h;

    size_t plane = (size_t)dst_w * (size_t)dst_h;
    float *c0 = chw;
    float *c1 = chw + plane;
    float *c2 = chw + 2 * plane;

    if (new_w == w && new_h == h) {
        for (uint32_t y = 0; y < new_h; y++) {
            const uint8_t *row = grey + (size_t)y * bpl;
            size_t base = (size_t)y * dst_w;
            for (uint32_t x = 0; x < new_w; x++) {
                float v = (float)row[x];
                c0[base + x] = v;
                c1[base + x] = v;
                c2[base + x] = v;
            }
            if (new_w < dst_w) {
                size_t pad = (size_t)(dst_w - new_w) * sizeof(float);
                memset(c0 + base + new_w, 0, pad);
                memset(c1 + base + new_w, 0, pad);
                memset(c2 + base + new_w, 0, pad);
            }
        }
    } else {
        float inv_scale = 1.0f / scale;
        float max_x = (float)(w - 1);
        float max_y = (float)(h - 1);
        for (uint32_t y = 0; y < new_h; y++) {
            float fy = (float)y * inv_scale;
            if (fy > max_y) fy = max_y;
            uint32_t y0 = (uint32_t)fy;
            uint32_t y1 = (y0 + 1 < h) ? (y0 + 1) : y0;
            float wy = fy - (float)y0;
            const uint8_t *r0 = grey + (size_t)y0 * bpl;
            const uint8_t *r1 = grey + (size_t)y1 * bpl;
            size_t base = (size_t)y * dst_w;

            for (uint32_t x = 0; x < new_w; x++) {
                float fx = (float)x * inv_scale;
                if (fx > max_x) fx = max_x;
                uint32_t x0 = (uint32_t)fx;
                uint32_t x1 = (x0 + 1 < w) ? (x0 + 1) : x0;
                float wx = fx - (float)x0;

                float top = (float)r0[x0] * (1.0f - wx) + (float)r0[x1] * wx;
                float bot = (float)r1[x0] * (1.0f - wx) + (float)r1[x1] * wx;
                float v = top * (1.0f - wy) + bot * wy;
                c0[base + x] = v;
                c1[base + x] = v;
                c2[base + x] = v;
            }
            if (new_w < dst_w) {
                size_t pad = (size_t)(dst_w - new_w) * sizeof(float);
                memset(c0 + base + new_w, 0, pad);
                memset(c1 + base + new_w, 0, pad);
                memset(c2 + base + new_w, 0, pad);
            }
        }
    }

    if (new_h < dst_h) {
        size_t start = (size_t)new_h * dst_w;
        size_t pad = (size_t)(dst_h - new_h) * dst_w * sizeof(float);
        memset(c0 + start, 0, pad);
        memset(c1 + start, 0, pad);
        memset(c2 + start, 0, pad);
    }
    return scale;
}

static float letterbox_yuyv(const uint8_t *yuyv, uint32_t w, uint32_t h, uint32_t bpl,
                            float *chw, uint32_t dst_w, uint32_t dst_h) {
    float sx_scale = (float)dst_w / (float)w;
    float sy_scale = (float)dst_h / (float)h;
    float scale = (sx_scale < sy_scale) ? sx_scale : sy_scale;
    uint32_t new_w = (uint32_t)lrintf((float)w * scale);
    uint32_t new_h = (uint32_t)lrintf((float)h * scale);
    if (new_w < 1) new_w = 1;
    if (new_h < 1) new_h = 1;
    if (new_w > dst_w) new_w = dst_w;
    if (new_h > dst_h) new_h = dst_h;

    size_t plane = (size_t)dst_w * (size_t)dst_h;
    float *c0 = chw;
    float *c1 = chw + plane;
    float *c2 = chw + 2 * plane;

    if (new_w == w && new_h == h) {
        for (uint32_t y = 0; y < new_h; y++) {
            const uint8_t *row = yuyv + (size_t)y * bpl;
            size_t base = (size_t)y * dst_w;
            for (uint32_t x = 0; x < new_w; x++) {
                float b, g, r;
                yuyv_sample_bgr(row, x, &b, &g, &r);
                c0[base + x] = b;
                c1[base + x] = g;
                c2[base + x] = r;
            }
            if (new_w < dst_w) {
                size_t pad = (size_t)(dst_w - new_w) * sizeof(float);
                memset(c0 + base + new_w, 0, pad);
                memset(c1 + base + new_w, 0, pad);
                memset(c2 + base + new_w, 0, pad);
            }
        }
    } else {
        float inv_scale = 1.0f / scale;
        float max_x = (float)(w - 1);
        float max_y = (float)(h - 1);
        for (uint32_t y = 0; y < new_h; y++) {
            float fy = (float)y * inv_scale;
            if (fy > max_y) fy = max_y;
            uint32_t y0 = (uint32_t)fy;
            uint32_t y1 = (y0 + 1 < h) ? (y0 + 1) : y0;
            float wy = fy - (float)y0;
            const uint8_t *r0 = yuyv + (size_t)y0 * bpl;
            const uint8_t *r1 = yuyv + (size_t)y1 * bpl;
            size_t base = (size_t)y * dst_w;

            for (uint32_t x = 0; x < new_w; x++) {
                float fx = (float)x * inv_scale;
                if (fx > max_x) fx = max_x;
                uint32_t x0 = (uint32_t)fx;
                uint32_t x1 = (x0 + 1 < w) ? (x0 + 1) : x0;
                float wx = fx - (float)x0;

                float b00, g00, r00, b01, g01, r01;
                float b10, g10, r10, b11, g11, r11;
                yuyv_sample_bgr(r0, x0, &b00, &g00, &r00);
                yuyv_sample_bgr(r0, x1, &b01, &g01, &r01);
                yuyv_sample_bgr(r1, x0, &b10, &g10, &r10);
                yuyv_sample_bgr(r1, x1, &b11, &g11, &r11);

                float w00 = (1.0f - wx) * (1.0f - wy);
                float w01 = wx * (1.0f - wy);
                float w10 = (1.0f - wx) * wy;
                float w11 = wx * wy;
                c0[base + x] = b00 * w00 + b01 * w01 + b10 * w10 + b11 * w11;
                c1[base + x] = g00 * w00 + g01 * w01 + g10 * w10 + g11 * w11;
                c2[base + x] = r00 * w00 + r01 * w01 + r10 * w10 + r11 * w11;
            }
            if (new_w < dst_w) {
                size_t pad = (size_t)(dst_w - new_w) * sizeof(float);
                memset(c0 + base + new_w, 0, pad);
                memset(c1 + base + new_w, 0, pad);
                memset(c2 + base + new_w, 0, pad);
            }
        }
    }

    if (new_h < dst_h) {
        size_t start = (size_t)new_h * dst_w;
        size_t pad = (size_t)(dst_h - new_h) * dst_w * sizeof(float);
        memset(c0 + start, 0, pad);
        memset(c1 + start, 0, pad);
        memset(c2 + start, 0, pad);
    }
    return scale;
}

static int cmp_det_desc(const void *a, const void *b) {
    const struct ff_face_det *da = (const struct ff_face_det *)a;
    const struct ff_face_det *db = (const struct ff_face_det *)b;
    if (da->score < db->score) return 1;
    if (da->score > db->score) return -1;
    return 0;
}

static float det_iou(const struct ff_face_det *a, const struct ff_face_det *b) {
    float x1 = (a->x > b->x) ? a->x : b->x;
    float y1 = (a->y > b->y) ? a->y : b->y;
    float ax2 = a->x + a->w;
    float ay2 = a->y + a->h;
    float bx2 = b->x + b->w;
    float by2 = b->y + b->h;
    float x2 = (ax2 < bx2) ? ax2 : bx2;
    float y2 = (ay2 < by2) ? ay2 : by2;

    float iw = x2 - x1;
    float ih = y2 - y1;
    if (iw <= 0.0f || ih <= 0.0f) {
        return 0.0f;
    }
    float inter = iw * ih;
    float ua = a->w * a->h + b->w * b->h - inter;
    return (ua > 0.0f) ? (inter / ua) : 0.0f;
}

static int get_tensor_f32(const OrtApi *ort, OrtValue *val,
                          const float **data_out, size_t *count_out) {
    *data_out = NULL;
    *count_out = 0;
    if (!val) {
        return -1;
    }
    OrtTensorTypeAndShapeInfo *info = NULL;
    if (ort_check(ort, ort->GetTensorTypeAndShape(val, &info),
                  "GetTensorTypeAndShape") != 0) {
        return -1;
    }
    size_t count = 0;
    int rc = ort_check(ort, ort->GetTensorShapeElementCount(info, &count),
                       "GetTensorShapeElementCount");
    ort->ReleaseTensorTypeAndShapeInfo(info);
    if (rc != 0) {
        return -1;
    }
    void *raw = NULL;
    if (ort_check(ort, ort->GetTensorMutableData(val, &raw),
                  "GetTensorMutableData") != 0 || !raw) {
        return -1;
    }
    *data_out = (const float *)raw;
    *count_out = count;
    return 0;
}

static int run_yunet_decode(struct ff_face_pipe *p, float scale, float score_thresh,
                            struct ff_face_det *out, int max_dets) {
    const OrtApi *ort = p->ort;
    memset(p->det_outs, 0, p->det.n_out * sizeof(*p->det_outs));

    if (ort_check(ort, ort->Run(p->det.session, NULL,
                                p->det_in_names,
                                (const OrtValue *const *)&p->det_in, 1,
                                p->det_out_names, p->det.n_out, p->det_outs),
                  "Run(det)") != 0) {
        for (size_t i = 0; i < p->det.n_out; i++) {
            if (p->det_outs[i]) {
                ort->ReleaseValue(p->det_outs[i]);
                p->det_outs[i] = NULL;
            }
        }
        return -1;
    }

    float inv_scale = (scale > 0.0f) ? (1.0f / scale) : 1.0f;
    size_t n_cands = 0;

    for (int s = 0; s < 3; s++) {
        int st = FF_YUNET_STRIDES[s];
        uint32_t grid_w = p->det_w / (uint32_t)st;
        uint32_t grid_h = p->det_h / (uint32_t)st;
        size_t cells = (size_t)grid_w * (size_t)grid_h;

        const float *cls = NULL, *obj = NULL, *bbox = NULL, *kps = NULL;
        size_t n_cls = 0, n_obj = 0, n_bbox = 0, n_kps = 0;
        if (get_tensor_f32(ort, p->det_outs[p->det_cls_idx[s]], &cls, &n_cls) != 0 ||
            get_tensor_f32(ort, p->det_outs[p->det_obj_idx[s]], &obj, &n_obj) != 0 ||
            get_tensor_f32(ort, p->det_outs[p->det_bbox_idx[s]], &bbox, &n_bbox) != 0 ||
            get_tensor_f32(ort, p->det_outs[p->det_kps_idx[s]], &kps, &n_kps) != 0) {
            continue;
        }
        if (n_cls < cells || n_obj < cells || n_bbox < cells * 4 || n_kps < cells * 10) {
            continue;
        }

        float stride_f = (float)st;
        for (uint32_t row = 0; row < grid_h; row++) {
            for (uint32_t col = 0; col < grid_w; col++) {
                size_t idx = (size_t)row * grid_w + col;
                float score = sqrtf(clamp01(cls[idx]) * clamp01(obj[idx]));
                if (score < score_thresh || n_cands >= p->cand_cap) {
                    continue;
                }

                const float *bb = bbox + idx * 4;
                const float *kp = kps + idx * 10;

                float cx = ((float)col + bb[0]) * stride_f;
                float cy = ((float)row + bb[1]) * stride_f;
                float bw = expf(bb[2]) * stride_f;
                float bh = expf(bb[3]) * stride_f;
                if (!isfinite(bw) || !isfinite(bh) || bw <= 0.0f || bh <= 0.0f) {
                    continue;
                }

                struct ff_face_det *d = &p->cand_buf[n_cands++];
                d->x = (cx - bw * 0.5f) * inv_scale;
                d->y = (cy - bh * 0.5f) * inv_scale;
                d->w = bw * inv_scale;
                d->h = bh * inv_scale;
                d->score = score;
                for (int k = 0; k < 5; k++) {
                    d->kps[k][0] = ((float)col + kp[2 * k]) * stride_f * inv_scale;
                    d->kps[k][1] = ((float)row + kp[2 * k + 1]) * stride_f * inv_scale;
                }
            }
        }
    }

    for (size_t i = 0; i < p->det.n_out; i++) {
        if (p->det_outs[i]) {
            ort->ReleaseValue(p->det_outs[i]);
            p->det_outs[i] = NULL;
        }
    }

    if (n_cands == 0) {
        return 0;
    }

    if (n_cands > 1) {
        qsort(p->cand_buf, n_cands, sizeof(*p->cand_buf), cmp_det_desc);
    }

    int kept = 0;
    for (size_t i = 0; i < n_cands && kept < max_dets; i++) {
        int suppressed = 0;
        for (int j = 0; j < kept; j++) {
            if (det_iou(&p->cand_buf[i], &out[j]) > FF_NMS_THRESH) {
                suppressed = 1;
                break;
            }
        }
        if (!suppressed) {
            out[kept++] = p->cand_buf[i];
        }
    }
    return kept;
}

int ff_detect_grey(struct ff_face_pipe *p, const uint8_t *grey,
                   uint32_t w, uint32_t h, uint32_t bpl,
                   float score_thresh, struct ff_face_det *out, int max_dets) {
    if (!p || !grey || w == 0 || h == 0 || !out || max_dets <= 0) {
        return -1;
    }
    if (bpl == 0) {
        bpl = w;
    }
    if (bpl < w) {
        return -1;
    }
    float scale = letterbox_grey(grey, w, h, bpl, p->det_buf, p->det_w, p->det_h);
    return run_yunet_decode(p, scale, score_thresh, out, max_dets);
}

int ff_detect_yuyv(struct ff_face_pipe *p, const uint8_t *yuyv,
                   uint32_t w, uint32_t h, uint32_t bpl,
                   float score_thresh, struct ff_face_det *out, int max_dets) {
    if (!p || !yuyv || w == 0 || h == 0 || !out || max_dets <= 0) {
        return -1;
    }
    if (bpl == 0) {
        bpl = w * 2;
    }
    if (bpl < w * 2) {
        return -1;
    }
    float scale = letterbox_yuyv(yuyv, w, h, bpl, p->det_buf, p->det_w, p->det_h);
    return run_yunet_decode(p, scale, score_thresh, out, max_dets);
}

/* ---------------------------------------------------------------------------
 * Palm detection (MediaPipe palm_detection, 192x192, 2016 SSD anchors).
 * Anchors: stride 8 -> 24x24 grid x 2, then stride 16 -> 12x12 grid x 6
 * (three merged stride-16 layers), centred at (x+0.5)/grid, fixed size.
 * ------------------------------------------------------------------------- */

static size_t palm_gen_anchors(float *out, uint32_t in_sz) {
    static const struct { uint32_t stride; int per_cell; } layers[2] = { { 8, 2 }, { 16, 6 } };
    size_t n = 0;
    for (int l = 0; l < 2; l++) {
        uint32_t g = in_sz / layers[l].stride;
        for (uint32_t y = 0; y < g; y++) {
            for (uint32_t x = 0; x < g; x++) {
                for (int a = 0; a < layers[l].per_cell; a++) {
                    if (out) {
                        out[2 * n] = ((float)x + 0.5f) / (float)g;
                        out[2 * n + 1] = ((float)y + 0.5f) / (float)g;
                    }
                    n++;
                }
            }
        }
    }
    return n;
}

int ff_face_pipe_has_palm(const struct ff_face_pipe *p) {
    return p && p->palm_loaded;
}

int ff_face_pipe_load_palm(struct ff_face_pipe *p, const char *model_path, int intra_threads) {
    if (!p || !p->ort) return -1;
    if (!model_path || !model_path[0]) model_path = FF_DEFAULT_PALM_MODEL;
    if (access(model_path, R_OK) != 0) return -1;
    if (intra_threads < 1) intra_threads = 1;
    if (sess_open(p, &p->palm, model_path, intra_threads) != 0) return -1;

    const struct tensor_desc *in = &p->palm.in[0];
    if (in->ndims != 4 || in->elem_type != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) goto fail;
    if (in->dims[3] == 3) {
        p->palm_nhwc = 1;
        p->palm_sz = (uint32_t)(in->dims[1] > 0 ? in->dims[1] : 192);
    } else if (in->dims[1] == 3) {
        p->palm_nhwc = 0;
        p->palm_sz = (uint32_t)(in->dims[2] > 0 ? in->dims[2] : 192);
    } else {
        goto fail;
    }
    if (p->palm_sz != 192) goto fail;

    p->palm_n_anchors = palm_gen_anchors(NULL, p->palm_sz);
    p->palm_reg_idx = -1;
    p->palm_score_idx = -1;
    for (size_t i = 0; i < p->palm.n_out; i++) {
        const struct tensor_desc *o = &p->palm.out[i];
        if (o->ndims < 2) continue;
        int64_t last = o->dims[o->ndims - 1];
        int64_t cnt = o->dims[o->ndims - 2];
        if (cnt > 0 && (size_t)cnt != p->palm_n_anchors) continue;
        if (last == 18) p->palm_reg_idx = (int)i;
        else if (last == 1) p->palm_score_idx = (int)i;
    }
    if (p->palm_reg_idx < 0 || p->palm_score_idx < 0) goto fail;

    size_t elems = 3u * (size_t)p->palm_sz * (size_t)p->palm_sz;
    int64_t dims[4];
    if (p->palm_nhwc) {
        dims[0] = 1; dims[1] = p->palm_sz; dims[2] = p->palm_sz; dims[3] = 3;
    } else {
        dims[0] = 1; dims[1] = 3; dims[2] = p->palm_sz; dims[3] = p->palm_sz;
    }
    p->palm_buf = calloc(elems, sizeof(float));
    p->palm_anchors = malloc(p->palm_n_anchors * 2 * sizeof(float));
    p->palm_cands = malloc(p->palm_n_anchors * sizeof(*p->palm_cands));
    p->palm_out_names = calloc(p->palm.n_out, sizeof(*p->palm_out_names));
    p->palm_outs = calloc(p->palm.n_out, sizeof(*p->palm_outs));
    if (!p->palm_buf || !p->palm_anchors || !p->palm_cands || !p->palm_out_names || !p->palm_outs) {
        goto fail;
    }
    palm_gen_anchors(p->palm_anchors, p->palm_sz);
    if (ort_check(p->ort, p->ort->CreateTensorWithDataAsOrtValue(
                      p->palm.mem, p->palm_buf, elems * sizeof(float),
                      dims, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &p->palm_in),
                  "CreateTensor(palm)") != 0) {
        goto fail;
    }
    p->palm_in_names[0] = p->palm.in[0].name;
    for (size_t i = 0; i < p->palm.n_out; i++) {
        p->palm_out_names[i] = p->palm.out[i].name;
    }
    p->palm_loaded = 1;
    return 0;

fail:
    fprintf(stderr, "fastface: unsupported palm model %s\n", model_path);
    if (p->palm_in) { p->ort->ReleaseValue(p->palm_in); p->palm_in = NULL; }
    sess_close(p->ort, &p->palm);
    free(p->palm_buf); p->palm_buf = NULL;
    free(p->palm_anchors); p->palm_anchors = NULL;
    free(p->palm_cands); p->palm_cands = NULL;
    free(p->palm_out_names); p->palm_out_names = NULL;
    free(p->palm_outs); p->palm_outs = NULL;
    return -1;
}

static inline void palm_store(struct ff_face_pipe *p, uint32_t x, uint32_t y,
                              float r, float g, float b) {
    size_t sz = p->palm_sz;
    if (p->palm_nhwc) {
        float *px = p->palm_buf + ((size_t)y * sz + x) * 3u;
        px[0] = r; px[1] = g; px[2] = b;
    } else {
        size_t plane = sz * sz;
        size_t i = (size_t)y * sz + x;
        p->palm_buf[i] = r;
        p->palm_buf[plane + i] = g;
        p->palm_buf[2 * plane + i] = b;
    }
}

/* Top-left letterbox, nearest-neighbour, RGB in [0,1]. Returns the scale used. */
static float palm_letterbox(struct ff_face_pipe *p, const uint8_t *img, uint32_t w, uint32_t h,
                            uint32_t bpl, int is_yuyv) {
    uint32_t sz = p->palm_sz;
    float scale = fminf((float)sz / (float)w, (float)sz / (float)h);
    uint32_t nw = (uint32_t)lrintf((float)w * scale);
    uint32_t nh = (uint32_t)lrintf((float)h * scale);
    if (nw > sz) nw = sz;
    if (nh > sz) nh = sz;
    memset(p->palm_buf, 0, 3u * (size_t)sz * (size_t)sz * sizeof(float));
    float inv = 1.0f / scale;
    for (uint32_t y = 0; y < nh; y++) {
        uint32_t sy = (uint32_t)((float)y * inv);
        if (sy >= h) sy = h - 1;
        const uint8_t *row = img + (size_t)sy * bpl;
        for (uint32_t x = 0; x < nw; x++) {
            uint32_t sx = (uint32_t)((float)x * inv);
            if (sx >= w) sx = w - 1;
            if (is_yuyv) {
                float b, g, r;
                yuyv_sample_bgr(row, sx, &b, &g, &r);
                palm_store(p, x, y, r / 255.0f, g / 255.0f, b / 255.0f);
            } else {
                /* IR has no colour, and the RGB-trained palm model misses plain grey
                 * hands. Rendering grey as constant skin-tone chroma (YUV U=112, V=150)
                 * took recorded IR raises from 0 to 62-150 detected frames out of
                 * 101-150 per pose, with no extra false approvals. */
                float v = (float)row[sx];
                palm_store(p, x, y, clamp255(v + 30.8f) / 255.0f,
                           clamp255(v - 10.2f) / 255.0f, clamp255(v - 28.4f) / 255.0f);
            }
        }
    }
    return scale;
}

static float palm_iou(const struct ff_palm_det *a, const struct ff_palm_det *b) {
    float x1 = fmaxf(a->x, b->x), y1 = fmaxf(a->y, b->y);
    float x2 = fminf(a->x + a->w, b->x + b->w), y2 = fminf(a->y + a->h, b->y + b->h);
    if (x2 <= x1 || y2 <= y1) return 0.0f;
    float inter = (x2 - x1) * (y2 - y1);
    float u = a->w * a->h + b->w * b->h - inter;
    return u > 0.0f ? inter / u : 0.0f;
}

static int cmp_palm_desc(const void *a, const void *b) {
    float sa = ((const struct ff_palm_det *)a)->score;
    float sb = ((const struct ff_palm_det *)b)->score;
    return (sa < sb) ? 1 : (sa > sb) ? -1 : 0;
}

static int palm_run_decode(struct ff_face_pipe *p, float scale, uint32_t img_w, uint32_t img_h,
                           float score_thresh, struct ff_palm_det *out, int max_dets) {
    const OrtApi *ort = p->ort;
    memset(p->palm_outs, 0, p->palm.n_out * sizeof(*p->palm_outs));
    int rc = 0;
    if (ort_check(ort, ort->Run(p->palm.session, NULL, p->palm_in_names,
                                (const OrtValue *const *)&p->palm_in, 1,
                                p->palm_out_names, p->palm.n_out, p->palm_outs),
                  "Run(palm)") != 0) {
        rc = -1;
        goto release;
    }
    const float *reg = NULL, *sc = NULL;
    size_t n_reg = 0, n_sc = 0;
    if (get_tensor_f32(ort, p->palm_outs[p->palm_reg_idx], &reg, &n_reg) != 0 ||
        get_tensor_f32(ort, p->palm_outs[p->palm_score_idx], &sc, &n_sc) != 0 ||
        n_reg < p->palm_n_anchors * 18 || n_sc < p->palm_n_anchors) {
        rc = -1;
        goto release;
    }

    float sz = (float)p->palm_sz;
    float inv = scale > 0.0f ? 1.0f / scale : 1.0f;
    size_t n = 0;
    for (size_t i = 0; i < p->palm_n_anchors; i++) {
        float raw = sc[i];
        if (raw < -80.0f) continue;
        if (raw > 80.0f) raw = 80.0f;
        float score = 1.0f / (1.0f + expf(-raw));
        if (score < score_thresh) continue;
        const float *r = reg + i * 18;
        float ax = p->palm_anchors[2 * i] * sz;
        float ay = p->palm_anchors[2 * i + 1] * sz;
        float cx = ax + r[0], cy = ay + r[1];
        float bw = r[2], bh = r[3];
        if (!isfinite(cx) || !isfinite(cy) || !(bw > 1.0f) || !(bh > 1.0f)) continue;
        struct ff_palm_det *d = &p->palm_cands[n++];
        d->x = (cx - bw * 0.5f) * inv;
        d->y = (cy - bh * 0.5f) * inv;
        d->w = bw * inv;
        d->h = bh * inv;
        d->score = score;
        for (int k = 0; k < 7; k++) {
            d->kps[k][0] = (ax + r[4 + 2 * k]) * inv;
            d->kps[k][1] = (ay + r[5 + 2 * k]) * inv;
        }
        /* Discard boxes centred outside the real (unpadded) image. */
        float mx = d->x + d->w * 0.5f, my = d->y + d->h * 0.5f;
        if (mx < 0.0f || my < 0.0f || mx >= (float)img_w || my >= (float)img_h) n--;
    }
    if (n > 1) qsort(p->palm_cands, n, sizeof(*p->palm_cands), cmp_palm_desc);
    for (size_t i = 0; i < n && rc < max_dets; i++) {
        int keep = 1;
        for (int j = 0; j < rc; j++) {
            if (palm_iou(&p->palm_cands[i], &out[j]) > FF_NMS_THRESH) { keep = 0; break; }
        }
        if (keep) out[rc++] = p->palm_cands[i];
    }

release:
    for (size_t i = 0; i < p->palm.n_out; i++) {
        if (p->palm_outs[i]) {
            ort->ReleaseValue(p->palm_outs[i]);
            p->palm_outs[i] = NULL;
        }
    }
    return rc;
}

int ff_detect_palm_grey(struct ff_face_pipe *p, const uint8_t *grey,
                        uint32_t w, uint32_t h, uint32_t bpl,
                        float score_thresh, struct ff_palm_det *out, int max_dets) {
    if (!p || !p->palm_loaded || !grey || w == 0 || h == 0 || !out || max_dets <= 0) return -1;
    if (bpl == 0) bpl = w;
    if (bpl < w) return -1;
    float scale = palm_letterbox(p, grey, w, h, bpl, 0);
    return palm_run_decode(p, scale, w, h, score_thresh, out, max_dets);
}

int ff_detect_palm_yuyv(struct ff_face_pipe *p, const uint8_t *yuyv,
                        uint32_t w, uint32_t h, uint32_t bpl,
                        float score_thresh, struct ff_palm_det *out, int max_dets) {
    if (!p || !p->palm_loaded || !yuyv || w == 0 || h == 0 || !out || max_dets <= 0) return -1;
    if (bpl == 0) bpl = w * 2;
    if (bpl < w * 2) return -1;
    float scale = palm_letterbox(p, yuyv, w, h, bpl, 1);
    return palm_run_decode(p, scale, w, h, score_thresh, out, max_dets);
}

/* Compute inverse 2D Umeyama similarity transform (dst 112x112 -> src).
 * Falls back to a centered square crop when landmarks are degenerate. */
static void compute_inv_similarity(const float kps[5][2], uint32_t w, uint32_t h,
                                   double inv_m[2][3]) {
    double mx = 0.0, my = 0.0;
    double ux = 0.0, uy = 0.0;
    for (int i = 0; i < 5; i++) {
        mx += (double)kps[i][0];
        my += (double)kps[i][1];
        ux += (double)FF_ARCFACE_DST[i][0];
        uy += (double)FF_ARCFACE_DST[i][1];
    }
    mx *= 0.2;
    my *= 0.2;
    ux *= 0.2;
    uy *= 0.2;

    double var_src = 0.0;
    double a = 0.0;
    double b = 0.0;
    for (int i = 0; i < 5; i++) {
        double dx = (double)kps[i][0] - mx;
        double dy = (double)kps[i][1] - my;
        double ex = (double)FF_ARCFACE_DST[i][0] - ux;
        double ey = (double)FF_ARCFACE_DST[i][1] - uy;
        var_src += dx * dx + dy * dy;
        a += dx * ex + dy * ey;
        b += dx * ey - dy * ex;
    }
    var_src *= 0.2;
    a *= 0.2;
    b *= 0.2;

    if (var_src > 1e-6) {
        double m00 = a / var_src;
        double m01 = -b / var_src;
        double m10 = b / var_src;
        double m11 = a / var_src;
        double m02 = ux - (m00 * mx + m01 * my);
        double m12 = uy - (m10 * mx + m11 * my);
        double det = m00 * m11 - m01 * m10;

        if (det > 1e-6 && isfinite(det)) {
            double inv_det = 1.0 / det;
            inv_m[0][0] =  m11 * inv_det;
            inv_m[0][1] = -m01 * inv_det;
            inv_m[1][0] = -m10 * inv_det;
            inv_m[1][1] =  m00 * inv_det;
            inv_m[0][2] = -(inv_m[0][0] * m02 + inv_m[0][1] * m12);
            inv_m[1][2] = -(inv_m[1][0] * m02 + inv_m[1][1] * m12);
            return;
        }
    }

    /* Degenerate fallback: centered square crop mapped to 112x112. */
    double side = (double)(w < h ? w : h);
    double s = side / 112.0;
    inv_m[0][0] = s;
    inv_m[0][1] = 0.0;
    inv_m[0][2] = ((double)w - side) * 0.5;
    inv_m[1][0] = 0.0;
    inv_m[1][1] = s;
    inv_m[1][2] = ((double)h - side) * 0.5;
}

void ff_align_grey_112(const uint8_t *grey, uint32_t w, uint32_t h, uint32_t bpl,
                       const float kps[5][2], uint8_t out_bgr[112 * 112 * 3]) {
    if (!out_bgr) {
        return;
    }
    if (!grey || !kps || w == 0 || h == 0) {
        memset(out_bgr, 0, 112 * 112 * 3);
        return;
    }
    if (bpl == 0) {
        bpl = w;
    }

    double inv_m[2][3];
    compute_inv_similarity(kps, w, h, inv_m);

    double max_x = (double)(w - 1);
    double max_y = (double)(h - 1);
    for (int dy = 0; dy < 112; dy++) {
        uint8_t *dst = out_bgr + (size_t)dy * 112 * 3;
        for (int dx = 0; dx < 112; dx++) {
            double sx = inv_m[0][0] * dx + inv_m[0][1] * dy + inv_m[0][2];
            double sy = inv_m[1][0] * dx + inv_m[1][1] * dy + inv_m[1][2];
            if (sx < 0.0 || sy < 0.0 || sx > max_x || sy > max_y) {
                dst[0] = 0;
                dst[1] = 0;
                dst[2] = 0;
            } else {
                uint32_t x0 = (uint32_t)sx;
                uint32_t y0 = (uint32_t)sy;
                uint32_t x1 = (x0 + 1 < w) ? (x0 + 1) : x0;
                uint32_t y1 = (y0 + 1 < h) ? (y0 + 1) : y0;
                float fx = (float)(sx - (double)x0);
                float fy = (float)(sy - (double)y0);
                const uint8_t *r0 = grey + (size_t)y0 * bpl;
                const uint8_t *r1 = grey + (size_t)y1 * bpl;
                float top = (float)r0[x0] * (1.0f - fx) + (float)r0[x1] * fx;
                float bot = (float)r1[x0] * (1.0f - fx) + (float)r1[x1] * fx;
                uint8_t v = clamp_u8(top * (1.0f - fy) + bot * fy);
                dst[0] = v;
                dst[1] = v;
                dst[2] = v;
            }
            dst += 3;
        }
    }
}

void ff_align_yuyv_112(const uint8_t *yuyv, uint32_t w, uint32_t h, uint32_t bpl,
                       const float kps[5][2], uint8_t out_bgr[112 * 112 * 3]) {
    if (!out_bgr) {
        return;
    }
    if (!yuyv || !kps || w == 0 || h == 0) {
        memset(out_bgr, 0, 112 * 112 * 3);
        return;
    }
    if (bpl == 0) {
        bpl = w * 2;
    }

    double inv_m[2][3];
    compute_inv_similarity(kps, w, h, inv_m);

    double max_x = (double)(w - 1);
    double max_y = (double)(h - 1);
    for (int dy = 0; dy < 112; dy++) {
        uint8_t *dst = out_bgr + (size_t)dy * 112 * 3;
        for (int dx = 0; dx < 112; dx++) {
            double sx = inv_m[0][0] * dx + inv_m[0][1] * dy + inv_m[0][2];
            double sy = inv_m[1][0] * dx + inv_m[1][1] * dy + inv_m[1][2];
            if (sx < 0.0 || sy < 0.0 || sx > max_x || sy > max_y) {
                dst[0] = 0;
                dst[1] = 0;
                dst[2] = 0;
            } else {
                uint32_t x0 = (uint32_t)sx;
                uint32_t y0 = (uint32_t)sy;
                uint32_t x1 = (x0 + 1 < w) ? (x0 + 1) : x0;
                uint32_t y1 = (y0 + 1 < h) ? (y0 + 1) : y0;
                float fx = (float)(sx - (double)x0);
                float fy = (float)(sy - (double)y0);
                const uint8_t *r0 = yuyv + (size_t)y0 * bpl;
                const uint8_t *r1 = yuyv + (size_t)y1 * bpl;

                float b00, g00, rr00, b01, g01, rr01;
                float b10, g10, rr10, b11, g11, rr11;
                yuyv_sample_bgr(r0, x0, &b00, &g00, &rr00);
                yuyv_sample_bgr(r0, x1, &b01, &g01, &rr01);
                yuyv_sample_bgr(r1, x0, &b10, &g10, &rr10);
                yuyv_sample_bgr(r1, x1, &b11, &g11, &rr11);

                float w00 = (1.0f - fx) * (1.0f - fy);
                float w01 = fx * (1.0f - fy);
                float w10 = (1.0f - fx) * fy;
                float w11 = fx * fy;
                dst[0] = clamp_u8(b00 * w00 + b01 * w01 + b10 * w10 + b11 * w11);
                dst[1] = clamp_u8(g00 * w00 + g01 * w01 + g10 * w10 + g11 * w11);
                dst[2] = clamp_u8(rr00 * w00 + rr01 * w01 + rr10 * w10 + rr11 * w11);
            }
            dst += 3;
        }
    }
}

int ff_rec_embed_112(struct ff_face_pipe *p, const uint8_t crop_bgr[112 * 112 * 3],
                     float out_emb[FF_EMB_DIM]) {
    if (!p || !crop_bgr || !out_emb) {
        return -1;
    }

    const size_t plane = 112u * 112u;
    const float inv_std = 1.0f / 127.5f;
    float *c0 = p->rec_buf;
    float *c1 = p->rec_buf + plane;
    float *c2 = p->rec_buf + 2 * plane;

    if (p->rec_swap_rb == 0) {
        /* RGB order (InsightFace glintr100 / w600k). */
        for (size_t i = 0; i < plane; i++) {
            c0[i] = ((float)crop_bgr[3 * i + 2] - 127.5f) * inv_std;
            c1[i] = ((float)crop_bgr[3 * i + 1] - 127.5f) * inv_std;
            c2[i] = ((float)crop_bgr[3 * i + 0] - 127.5f) * inv_std;
        }
    } else {
        /* BGR order. */
        for (size_t i = 0; i < plane; i++) {
            c0[i] = ((float)crop_bgr[3 * i + 0] - 127.5f) * inv_std;
            c1[i] = ((float)crop_bgr[3 * i + 1] - 127.5f) * inv_std;
            c2[i] = ((float)crop_bgr[3 * i + 2] - 127.5f) * inv_std;
        }
    }

    const OrtApi *ort = p->ort;
    memset(p->rec_outs, 0, p->rec.n_out * sizeof(*p->rec_outs));
    if (ort_check(ort, ort->Run(p->rec.session, NULL,
                                p->rec_in_names,
                                (const OrtValue *const *)&p->rec_in, 1,
                                p->rec_out_names, p->rec.n_out, p->rec_outs),
                  "Run(rec)") != 0) {
        for (size_t i = 0; i < p->rec.n_out; i++) {
            if (p->rec_outs[i]) {
                ort->ReleaseValue(p->rec_outs[i]);
                p->rec_outs[i] = NULL;
            }
        }
        return -1;
    }

    const float *emb_data = NULL;
    size_t count = 0;
    int rc = get_tensor_f32(ort, p->rec_outs[0], &emb_data, &count);
    int dim = 0;
    if (rc == 0 && emb_data && count > 0) {
        dim = (count > (size_t)FF_EMB_DIM) ? FF_EMB_DIM : (int)count;
        double sum_sq = 0.0;
        for (int i = 0; i < dim; i++) {
            float v = emb_data[i];
            out_emb[i] = v;
            sum_sq += (double)v * (double)v;
        }
        for (int i = dim; i < FF_EMB_DIM; i++) {
            out_emb[i] = 0.0f;
        }
        double norm = sqrt(sum_sq);
        if (norm > 1e-12) {
            float inv_norm = (float)(1.0 / norm);
            for (int i = 0; i < dim; i++) {
                out_emb[i] *= inv_norm;
            }
        }
        p->emb_dim = dim;
    }

    for (size_t i = 0; i < p->rec.n_out; i++) {
        if (p->rec_outs[i]) {
            ort->ReleaseValue(p->rec_outs[i]);
            p->rec_outs[i] = NULL;
        }
    }
    return (dim > 0) ? dim : -1;
}

float ff_cosine_sim(const float *a, const float *b, int dim) {
    if (!a || !b || dim <= 0) {
        return 0.0f;
    }
    float dot = 0.0f;
    for (int i = 0; i < dim; i++) {
        dot += a[i] * b[i];
    }
    return dot;
}

float ff_templates_best_sim(const struct ff_template_store *st, int is_ir,
                            const float *emb, int dim) {
    if (!st || !emb || dim <= 0) {
        return -1.0f;
    }
    uint32_t count = is_ir ? st->n_ir : st->n_rgb;
    if (count == 0) {
        return -1.0f;
    }
    if (count > FF_MAX_TEMPLATES) {
        count = FF_MAX_TEMPLATES;
    }
    int use_dim = (st->emb_dim > 0 && st->emb_dim < (uint32_t)dim)
                      ? (int)st->emb_dim
                      : dim;
    if (use_dim > FF_EMB_DIM) {
        use_dim = FF_EMB_DIM;
    }

    const float (*arr)[FF_EMB_DIM] = is_ir ? st->ir : st->rgb;
    float best = -1.0f;
    for (uint32_t i = 0; i < count; i++) {
        float sim = ff_cosine_sim(arr[i], emb, use_dim);
        if (sim > best) {
            best = sim;
        }
    }
    return best;
}

int ff_templates_add(struct ff_template_store *st, int is_ir,
                     const float *emb, int dim) {
    if (!st || !emb || dim <= 0 || dim > FF_EMB_DIM) {
        return -1;
    }
    if (st->magic == 0) {
        st->magic = FF_TPL_MAGIC;
        st->version = FF_TPL_VERSION;
        st->emb_dim = (uint32_t)dim;
        st->n_ir = 0;
        st->n_rgb = 0;
    } else if (st->emb_dim == 0) {
        st->emb_dim = (uint32_t)dim;
    } else if (st->emb_dim != (uint32_t)dim) {
        return -1;
    }

    double sum_sq = 0.0;
    for (int i = 0; i < dim; i++) {
        sum_sq += (double)emb[i] * (double)emb[i];
    }
    double norm = sqrt(sum_sq);
    if (norm <= 1e-12 || !isfinite(norm)) {
        return -1;
    }

    float norm_emb[FF_EMB_DIM];
    float inv_norm = (float)(1.0 / norm);
    for (int i = 0; i < dim; i++) {
        norm_emb[i] = emb[i] * inv_norm;
    }
    for (int i = dim; i < FF_EMB_DIM; i++) {
        norm_emb[i] = 0.0f;
    }

    uint32_t *count = is_ir ? &st->n_ir : &st->n_rgb;
    float (*arr)[FF_EMB_DIM] = is_ir ? st->ir : st->rgb;
    if (*count < FF_MAX_TEMPLATES) {
        memcpy(arr[*count], norm_emb, sizeof(norm_emb));
        (*count)++;
    } else {
        memmove(arr[0], arr[1], (FF_MAX_TEMPLATES - 1) * sizeof(arr[0]));
        memcpy(arr[FF_MAX_TEMPLATES - 1], norm_emb, sizeof(norm_emb));
        *count = FF_MAX_TEMPLATES;
    }
    return 0;
}

static int read_full(int fd, void *buf, size_t n) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, p + got, n - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) {
            return -1;
        }
        got += (size_t)r;
    }
    return 0;
}

static int write_full(int fd, const void *buf, size_t n) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < n) {
        ssize_t w = write(fd, p + sent, n - sent);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        sent += (size_t)w;
    }
    return 0;
}

static int unit_length(const float *v, uint32_t dim) {
    double sum = 0.0;
    for (uint32_t i = 0; i < dim; i++) sum += (double)v[i] * (double)v[i];
    return sum >= 0.98 && sum <= 1.02; /* false for NaN and infinity */
}

int ff_templates_valid(const struct ff_template_store *st) {
    if (!st || st->magic != FF_TPL_MAGIC || st->version != FF_TPL_VERSION ||
        st->emb_dim == 0 || st->emb_dim > FF_EMB_DIM ||
        st->n_ir > FF_MAX_TEMPLATES || st->n_rgb > FF_MAX_TEMPLATES) return 0;
    for (uint32_t i = 0; i < st->n_ir; i++) if (!unit_length(st->ir[i], st->emb_dim)) return 0;
    for (uint32_t i = 0; i < st->n_rgb; i++) if (!unit_length(st->rgb[i], st->emb_dim)) return 0;
    return 1;
}

int ff_templates_one_person(const struct ff_template_store *st) {
    if (!st || st->n_ir == 0 || st->n_ir > FF_MAX_TEMPLATES) return 0;
    uint32_t linked = 1u; /* bit i: reachable from template 0 */
    for (uint32_t pass = 0; pass < st->n_ir; pass++) {
        for (uint32_t i = 0; i < st->n_ir; i++) {
            if (!(linked & (1u << i))) continue;
            for (uint32_t j = 0; j < st->n_ir; j++) {
                if (ff_cosine_sim(st->ir[i], st->ir[j], (int)st->emb_dim) >= FF_SAME_PERSON_SIM) linked |= 1u << j;
            }
        }
    }
    return linked == (1u << st->n_ir) - 1u;
}

int ff_templates_load(const char *path, struct ff_template_store *st) {
    if (!path || !path[0] || !st) {
        return -1;
    }
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return -1;
    }

    struct stat sb;
    if (fstat(fd, &sb) != 0 || sb.st_size != (off_t)sizeof(*st)) {
        close(fd);
        return -1;
    }

    struct ff_template_store tmp;
    if (read_full(fd, &tmp, sizeof(tmp)) != 0) {
        close(fd);
        return -1;
    }
    close(fd);

    if (!ff_templates_valid(&tmp)) {
        return -1;
    }

    *st = tmp;
    return 0;
}

int ff_templates_save(const char *path, const struct ff_template_store *st) {
    if (!path || !path[0] || !st) {
        return -1;
    }
    if (st->emb_dim == 0 || st->emb_dim > FF_EMB_DIM ||
        st->n_ir > FF_MAX_TEMPLATES || st->n_rgb > FF_MAX_TEMPLATES) {
        return -1;
    }

    /* Create single-level parent directory if missing. */
    const char *slash = strrchr(path, '/');
    if (slash && slash > path) {
        size_t dir_len = (size_t)(slash - path);
        char dir[512];
        if (dir_len < sizeof(dir)) {
            memcpy(dir, path, dir_len);
            dir[dir_len] = '\0';
            if (mkdir(dir, 0700) != 0 && errno != EEXIST) {
                return -1;
            }
        }
    }

    char tmp_path[544];
    int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.XXXXXX", path);
    if (n < 0 || (size_t)n >= sizeof(tmp_path)) {
        return -1;
    }

    int fd = mkstemp(tmp_path);
    if (fd < 0) {
        return -1;
    }

    struct ff_template_store out = *st;
    out.magic = FF_TPL_MAGIC;
    out.version = FF_TPL_VERSION;

    if (fchmod(fd, 0600) != 0 ||
        write_full(fd, &out, sizeof(out)) != 0 ||
        fsync(fd) != 0) {
        close(fd);
        unlink(tmp_path);
        return -1;
    }
    if (close(fd) != 0) {
        unlink(tmp_path);
        return -1;
    }
    if (rename(tmp_path, path) != 0) {
        unlink(tmp_path);
        return -1;
    }
    return 0;
}
