#include "cam_ring.h"
#include "onnxruntime_c_api.h"

#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MODEL_DIR "/usr/share/irlume/models"

typedef const OrtApiBase *(*ort_get_api_base_fn)(void);

static const OrtApi *g_ort = NULL;
static void *g_ort_dl = NULL;
static OrtEnv *g_env = NULL;

static int ort_check(OrtStatus *status, const char *what) {
    if (status != NULL) {
        const char *msg = g_ort->GetErrorMessage(status);
        fprintf(stderr, "ORT error [%s]: %s\n", what, msg ? msg : "(null)");
        g_ort->ReleaseStatus(status);
        return -1;
    }
    return 0;
}

static int ort_init(const char *prefer_lib) {
    const char *candidates[3];
    int n = 0;
    if (prefer_lib && prefer_lib[0]) {
        candidates[n++] = prefer_lib;
    }
    candidates[n++] = "/usr/lib64/libonnxruntime.so.1";
    candidates[n++] = "/usr/share/irlume/onnxruntime/lib/libonnxruntime.so.1";

    const char *loaded_path = NULL;
    for (int i = 0; i < n; i++) {
        g_ort_dl = dlopen(candidates[i], RTLD_NOW | RTLD_LOCAL);
        if (g_ort_dl) {
            loaded_path = candidates[i];
            break;
        }
        fprintf(stderr, "dlopen(%s) failed: %s\n", candidates[i], dlerror());
    }
    if (!g_ort_dl) return -1;

    ort_get_api_base_fn get_base = NULL;
    *(void **)(&get_base) = dlsym(g_ort_dl, "OrtGetApiBase");
    if (!get_base) {
        fprintf(stderr, "dlsym(OrtGetApiBase) failed\n");
        return -1;
    }
    const OrtApiBase *base = get_base();
    if (!base) {
        fprintf(stderr, "OrtGetApiBase returned NULL\n");
        return -1;
    }

    const uint32_t versions[] = { ORT_API_VERSION, 24, 22, 20, 17 };
    uint32_t used_ver = 0;
    for (size_t i = 0; i < sizeof(versions) / sizeof(versions[0]); i++) {
        g_ort = base->GetApi(versions[i]);
        if (g_ort) {
            used_ver = versions[i];
            break;
        }
    }
    if (!g_ort) {
        fprintf(stderr, "No compatible ORT API version found\n");
        return -1;
    }

    printf("Loaded ORT: %s (runtime=%s, api=%u)\n",
           loaded_path, base->GetVersionString(), used_ver);

    if (ort_check(g_ort->CreateEnv(ORT_LOGGING_LEVEL_WARNING, "fastface", &g_env),
                  "CreateEnv") != 0) {
        return -1;
    }
    return 0;
}

static void ort_shutdown(void) {
    if (g_env && g_ort) {
        g_ort->ReleaseEnv(g_env);
        g_env = NULL;
    }
    if (g_ort_dl) {
        dlclose(g_ort_dl);
        g_ort_dl = NULL;
    }
}

static const char *elem_type_name(ONNXTensorElementDataType t) {
    switch (t) {
        case ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT:   return "f32";
        case ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT8:   return "u8";
        case ONNX_TENSOR_ELEMENT_DATA_TYPE_INT8:    return "i8";
        case ONNX_TENSOR_ELEMENT_DATA_TYPE_INT16:   return "i16";
        case ONNX_TENSOR_ELEMENT_DATA_TYPE_INT32:   return "i32";
        case ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64:   return "i64";
        case ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16: return "f16";
        case ONNX_TENSOR_ELEMENT_DATA_TYPE_BOOL:    return "bool";
        default:                                    return "other";
    }
}

static size_t elem_type_size(ONNXTensorElementDataType t) {
    switch (t) {
        case ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT:   return 4;
        case ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT8:   return 1;
        case ONNX_TENSOR_ELEMENT_DATA_TYPE_INT8:    return 1;
        case ONNX_TENSOR_ELEMENT_DATA_TYPE_INT16:   return 2;
        case ONNX_TENSOR_ELEMENT_DATA_TYPE_INT32:   return 4;
        case ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64:   return 8;
        case ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16: return 2;
        case ONNX_TENSOR_ELEMENT_DATA_TYPE_BOOL:    return 1;
        default:                                    return 4;
    }
}

struct tensor_desc {
    char *name;
    ONNXTensorElementDataType elem_type;
    size_t ndims;
    int64_t dims[8];
};

struct ff_session {
    OrtSession *session;
    OrtAllocator *alloc;
    OrtMemoryInfo *mem;
    size_t n_in;
    size_t n_out;
    struct tensor_desc *in;
    struct tensor_desc *out;
    double load_ms;
};

static void ort_ignore(OrtStatus *status) {
    if (status != NULL) {
        g_ort->ReleaseStatus(status);
    }
}

static void ff_session_close(struct ff_session *s) {
    if (s->in) {
        for (size_t i = 0; i < s->n_in; i++) {
            if (s->in[i].name) ort_ignore(g_ort->AllocatorFree(s->alloc, s->in[i].name));
        }
        free(s->in);
    }
    if (s->out) {
        for (size_t i = 0; i < s->n_out; i++) {
            if (s->out[i].name) ort_ignore(g_ort->AllocatorFree(s->alloc, s->out[i].name));
        }
        free(s->out);
    }
    if (s->mem) g_ort->ReleaseMemoryInfo(s->mem);
    if (s->session) g_ort->ReleaseSession(s->session);
    memset(s, 0, sizeof(*s));
}

static int inspect_tensor(OrtSession *session, OrtAllocator *alloc, size_t idx,
                          int is_input, struct tensor_desc *td) {
    memset(td, 0, sizeof(*td));
    OrtStatus *st = is_input
        ? g_ort->SessionGetInputName(session, idx, alloc, &td->name)
        : g_ort->SessionGetOutputName(session, idx, alloc, &td->name);
    if (ort_check(st, is_input ? "GetInputName" : "GetOutputName") != 0) return -1;

    OrtTypeInfo *ti = NULL;
    st = is_input
        ? g_ort->SessionGetInputTypeInfo(session, idx, &ti)
        : g_ort->SessionGetOutputTypeInfo(session, idx, &ti);
    if (ort_check(st, is_input ? "GetInputTypeInfo" : "GetOutputTypeInfo") != 0) return -1;

    const OrtTensorTypeAndShapeInfo *tsi = NULL;
    if (ort_check(g_ort->CastTypeInfoToTensorInfo(ti, &tsi), "CastTypeInfoToTensorInfo") != 0) {
        g_ort->ReleaseTypeInfo(ti);
        return -1;
    }
    if (tsi) {
        ort_check(g_ort->GetTensorElementType(tsi, &td->elem_type), "GetTensorElementType");
        size_t nd = 0;
        ort_check(g_ort->GetDimensionsCount(tsi, &nd), "GetDimensionsCount");
        if (nd > 8) nd = 8;
        td->ndims = nd;
        if (nd > 0) {
            ort_check(g_ort->GetDimensions(tsi, td->dims, nd), "GetDimensions");
        }
    }
    g_ort->ReleaseTypeInfo(ti);
    return 0;
}

static int ff_session_open(struct ff_session *s, const char *path, int intra_threads) {
    memset(s, 0, sizeof(*s));
    OrtSessionOptions *opts = NULL;
    if (ort_check(g_ort->CreateSessionOptions(&opts), "CreateSessionOptions") != 0) return -1;

    ort_check(g_ort->SetIntraOpNumThreads(opts, intra_threads), "SetIntraOpNumThreads");
    ort_check(g_ort->SetInterOpNumThreads(opts, 1), "SetInterOpNumThreads");
    ort_check(g_ort->SetSessionGraphOptimizationLevel(opts, ORT_ENABLE_ALL), "SetGraphOptLevel");

    double t0 = ff_now_ms();
    OrtStatus *st = g_ort->CreateSession(g_env, path, opts, &s->session);
    s->load_ms = ff_now_ms() - t0;
    g_ort->ReleaseSessionOptions(opts);
    if (ort_check(st, path) != 0) return -1;

    if (ort_check(g_ort->GetAllocatorWithDefaultOptions(&s->alloc), "GetAllocator") != 0 ||
        ort_check(g_ort->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &s->mem),
                  "CreateCpuMemoryInfo") != 0) {
        ff_session_close(s);
        return -1;
    }

    if (ort_check(g_ort->SessionGetInputCount(s->session, &s->n_in), "InputCount") != 0 ||
        ort_check(g_ort->SessionGetOutputCount(s->session, &s->n_out), "OutputCount") != 0) {
        ff_session_close(s);
        return -1;
    }
    s->in = calloc(s->n_in ? s->n_in : 1, sizeof(*s->in));
    s->out = calloc(s->n_out ? s->n_out : 1, sizeof(*s->out));
    if (!s->in || !s->out) {
        ff_session_close(s);
        return -1;
    }
    for (size_t i = 0; i < s->n_in; i++) {
        if (inspect_tensor(s->session, s->alloc, i, 1, &s->in[i]) != 0) {
            ff_session_close(s);
            return -1;
        }
    }
    for (size_t i = 0; i < s->n_out; i++) {
        if (inspect_tensor(s->session, s->alloc, i, 0, &s->out[i]) != 0) {
            ff_session_close(s);
            return -1;
        }
    }
    return 0;
}

static void print_tensor_desc(const char *kind, size_t idx, const struct tensor_desc *td) {
    printf("  %s[%zu]: %-20s %s [", kind, idx, td->name, elem_type_name(td->elem_type));
    for (size_t d = 0; d < td->ndims; d++) {
        printf("%s%lld", d ? ", " : "", (long long)td->dims[d]);
    }
    printf("]\n");
}

static int cmp_double(const void *a, const void *b) {
    double da = *(const double *)a;
    double db = *(const double *)b;
    return (da > db) - (da < db);
}

static void resolve_input_shape(const struct tensor_desc *td, int64_t override_h,
                                int64_t override_w, int64_t out_dims[8], size_t *out_count) {
    size_t count = 1;
    for (size_t d = 0; d < td->ndims; d++) {
        int64_t v = td->dims[d];
        if (v <= 0) {
            if (d == 0) {
                v = 1;
            } else if (td->ndims == 4 && d == 2 && override_h > 0) {
                v = override_h;
            } else if (td->ndims == 4 && d == 3 && override_w > 0) {
                v = override_w;
            } else {
                v = 1;
            }
        }
        out_dims[d] = v;
        count *= (size_t)v;
    }
    *out_count = count;
}

struct model_spec {
    const char *file;
    int64_t dyn_h;
    int64_t dyn_w;
    int runs;
};

static int bench_model(const struct model_spec *ms, const int *threads, size_t n_threads) {
    char path[512];
    if (ms->file[0] == '/' || strchr(ms->file, '/') != NULL) {
        snprintf(path, sizeof(path), "%s", ms->file);
    } else {
        snprintf(path, sizeof(path), "%s/%s", MODEL_DIR, ms->file);
    }

    printf("\n=== %s", ms->file);
    if (ms->dyn_h > 0 && ms->dyn_w > 0) {
        printf(" (dyn=%lldx%lld)", (long long)ms->dyn_w, (long long)ms->dyn_h);
    }
    printf(" ===\n");

    int printed_io = 0;
    for (size_t ti = 0; ti < n_threads; ti++) {
        int nth = threads[ti];
        struct ff_session s;
        if (ff_session_open(&s, path, nth) != 0) {
            printf("  [threads=%d] FAILED to load\n", nth);
            continue;
        }
        if (!printed_io) {
            for (size_t i = 0; i < s.n_in; i++) print_tensor_desc("in ", i, &s.in[i]);
            for (size_t i = 0; i < s.n_out; i++) print_tensor_desc("out", i, &s.out[i]);
            printed_io = 1;
        }

        const char **in_names = calloc(s.n_in ? s.n_in : 1, sizeof(*in_names));
        const char **out_names = calloc(s.n_out ? s.n_out : 1, sizeof(*out_names));
        OrtValue **in_vals = calloc(s.n_in ? s.n_in : 1, sizeof(*in_vals));
        void **in_bufs = calloc(s.n_in ? s.n_in : 1, sizeof(*in_bufs));
        OrtValue **out_vals = calloc(s.n_out ? s.n_out : 1, sizeof(*out_vals));
        double *times = calloc((size_t)ms->runs, sizeof(*times));
        int ok = (in_names && out_names && in_vals && in_bufs && out_vals && times);

        if (ok) {
            for (size_t i = 0; i < s.n_in; i++) {
                in_names[i] = s.in[i].name;
                int64_t dims[8] = {0};
                size_t elems = 0;
                resolve_input_shape(&s.in[i], ms->dyn_h, ms->dyn_w, dims, &elems);
                size_t nbytes = elems * elem_type_size(s.in[i].elem_type);
                in_bufs[i] = calloc(1, nbytes ? nbytes : 4);
                if (!in_bufs[i]) { ok = 0; break; }
                if (s.in[i].elem_type == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) {
                    float *f = (float *)in_bufs[i];
                    for (size_t k = 0; k < elems; k++) {
                        f[k] = (float)((k % 255) - 128) * (1.0f / 128.0f);
                    }
                }
                if (ort_check(g_ort->CreateTensorWithDataAsOrtValue(
                        s.mem, in_bufs[i], nbytes, dims, s.in[i].ndims,
                        s.in[i].elem_type, &in_vals[i]), "CreateTensor") != 0) {
                    ok = 0;
                    break;
                }
            }
            for (size_t i = 0; i < s.n_out; i++) {
                out_names[i] = s.out[i].name;
            }
        }

        int n_ok = 0;
        if (ok) {
            for (int w = 0; w < 3; w++) {
                memset(out_vals, 0, s.n_out * sizeof(*out_vals));
                if (ort_check(g_ort->Run(s.session, NULL, in_names,
                        (const OrtValue *const *)in_vals, s.n_in,
                        out_names, s.n_out, out_vals), "Run(warmup)") != 0) {
                    ok = 0;
                    break;
                }
                for (size_t o = 0; o < s.n_out; o++) {
                    if (out_vals[o]) g_ort->ReleaseValue(out_vals[o]);
                }
            }
        }
        if (ok) {
            for (int r = 0; r < ms->runs; r++) {
                memset(out_vals, 0, s.n_out * sizeof(*out_vals));
                double t0 = ff_now_ms();
                if (ort_check(g_ort->Run(s.session, NULL, in_names,
                        (const OrtValue *const *)in_vals, s.n_in,
                        out_names, s.n_out, out_vals), "Run") != 0) {
                    ok = 0;
                    break;
                }
                times[n_ok++] = ff_now_ms() - t0;
                for (size_t o = 0; o < s.n_out; o++) {
                    if (out_vals[o]) g_ort->ReleaseValue(out_vals[o]);
                }
            }
        }

        if (ok && n_ok > 0) {
            double sum = 0.0;
            for (int r = 0; r < n_ok; r++) sum += times[r];
            qsort(times, (size_t)n_ok, sizeof(double), cmp_double);
            double min_v = times[0];
            double med_v = times[n_ok / 2];
            size_t p95_idx = (size_t)((n_ok - 1) * 0.95);
            double p95_v = times[p95_idx];
            double mean_v = sum / (double)n_ok;
            printf("  threads=%d  load=%6.1fms  min=%6.2fms  med=%6.2fms  p95=%6.2fms  mean=%6.2fms  (n=%d)\n",
                   nth, s.load_ms, min_v, med_v, p95_v, mean_v, n_ok);
        }

        if (in_vals) {
            for (size_t i = 0; i < s.n_in; i++) {
                if (in_vals[i]) g_ort->ReleaseValue(in_vals[i]);
            }
        }
        if (in_bufs) {
            for (size_t i = 0; i < s.n_in; i++) free(in_bufs[i]);
        }
        free(in_names);
        free(out_names);
        free(in_vals);
        free(in_bufs);
        free(out_vals);
        free(times);
        ff_session_close(&s);
    }
    return 0;
}

/* Fill planar BGRCHW float buffer (3 x dst_h x dst_w) by nearest-neighbor resize from GREY. */
static void grey_to_bgr_chw_f32(const uint8_t *grey, uint32_t src_w, uint32_t src_h,
                                uint32_t src_bpl, float *chw, uint32_t dst_w, uint32_t dst_h) {
    size_t plane = (size_t)dst_w * dst_h;
    for (uint32_t y = 0; y < dst_h; y++) {
        uint32_t sy = (y * src_h) / dst_h;
        const uint8_t *row = grey + (size_t)sy * src_bpl;
        for (uint32_t x = 0; x < dst_w; x++) {
            uint32_t sx = (x * src_w) / dst_w;
            float v = (float)row[sx];
            size_t idx = (size_t)y * dst_w + x;
            chw[idx] = v;
            chw[plane + idx] = v;
            chw[2 * plane + idx] = v;
        }
    }
}

/* Decode top YuNet classification score across strides {8, 16, 32}. */
static float yunet_top_score(OrtValue **outs, size_t n_out) {
    float best = 0.0f;
    size_t limit = n_out < 3 ? n_out : 3;
    for (size_t s = 0; s < limit; s++) {
        if (!outs[s]) continue;
        OrtTensorTypeAndShapeInfo *info = NULL;
        if (g_ort->GetTensorTypeAndShape(outs[s], &info) != NULL) continue;
        size_t count = 0;
        if (ort_check(g_ort->GetTensorShapeElementCount(info, &count),
                      "GetTensorShapeElementCount") != 0) {
            g_ort->ReleaseTensorTypeAndShapeInfo(info);
            continue;
        }
        g_ort->ReleaseTensorTypeAndShapeInfo(info);

        float *cls = NULL;
        if (ort_check(g_ort->GetTensorMutableData(outs[s], (void **)&cls),
                      "GetTensorMutableData(cls)") != 0 || !cls) continue;

        float *obj = NULL;
        if (s + 3 < n_out && outs[s + 3]) {
            ort_ignore(g_ort->GetTensorMutableData(outs[s + 3], (void **)&obj));
        }
        for (size_t i = 0; i < count; i++) {
            float sc = cls[i];
            if (obj) {
                float o = obj[i];
                if (sc < 0.0f) sc = 0.0f;
                if (o < 0.0f) o = 0.0f;
                sc = sqrtf(sc * o);
            }
            if (sc > best) best = sc;
        }
    }
    return best;
}

static int run_live_bench(void) {
    const char *det_path = MODEL_DIR "/face_detection_yunet_2023mar.onnx";
    const char *rec_path = MODEL_DIR "/glintr100.onnx";
    const int threads = 4;

    printf("\n=== Live Dual-Camera + ORT Pipeline Benchmark ===\n");
    struct ff_session det, rec;
    if (ff_session_open(&det, det_path, threads) != 0) return 1;
    printf("Loaded YuNet (threads=%d) in %.1f ms\n", threads, det.load_ms);
    for (size_t i = 0; i < det.n_in; i++) print_tensor_desc("in ", i, &det.in[i]);
    for (size_t i = 0; i < det.n_out; i++) print_tensor_desc("out", i, &det.out[i]);

    if (ff_session_open(&rec, rec_path, threads) != 0) {
        ff_session_close(&det);
        return 1;
    }
    printf("Loaded glintr100 (threads=%d) in %.1f ms\n", threads, rec.load_ms);

    /* Resolve YuNet input size (prefer 640x360 if dynamic, else fixed). */
    int64_t det_dims[8] = {0};
    size_t det_elems = 0;
    resolve_input_shape(&det.in[0], FF_IR_HEIGHT, FF_IR_WIDTH, det_dims, &det_elems);
    uint32_t det_h = (uint32_t)det_dims[2];
    uint32_t det_w = (uint32_t)det_dims[3];
    float *det_buf = calloc(det_elems, sizeof(float));
    OrtValue *det_in = NULL;
    if (!det_buf || ort_check(g_ort->CreateTensorWithDataAsOrtValue(
            det.mem, det_buf, det_elems * sizeof(float), det_dims, det.in[0].ndims,
            det.in[0].elem_type, &det_in), "CreateTensor(det)") != 0) {
        free(det_buf);
        ff_session_close(&det);
        ff_session_close(&rec);
        return 1;
    }

    int64_t rec_dims[8] = {0};
    size_t rec_elems = 0;
    resolve_input_shape(&rec.in[0], 112, 112, rec_dims, &rec_elems);
    float *rec_buf = calloc(rec_elems, sizeof(float));
    OrtValue *rec_in = NULL;
    if (!rec_buf || ort_check(g_ort->CreateTensorWithDataAsOrtValue(
            rec.mem, rec_buf, rec_elems * sizeof(float), rec_dims, rec.in[0].ndims,
            rec.in[0].elem_type, &rec_in), "CreateTensor(rec)") != 0) {
        g_ort->ReleaseValue(det_in);
        free(det_buf);
        free(rec_buf);
        ff_session_close(&det);
        ff_session_close(&rec);
        return 1;
    }

    const char *det_in_names[1] = { det.in[0].name };
    const char **det_out_names = calloc(det.n_out, sizeof(*det_out_names));
    OrtValue **det_outs = calloc(det.n_out, sizeof(*det_outs));
    for (size_t i = 0; i < det.n_out; i++) det_out_names[i] = det.out[i].name;

    const char *rec_in_names[1] = { rec.in[0].name };
    const char **rec_out_names = calloc(rec.n_out, sizeof(*rec_out_names));
    OrtValue **rec_outs = calloc(rec.n_out, sizeof(*rec_outs));
    for (size_t i = 0; i < rec.n_out; i++) rec_out_names[i] = rec.out[i].name;

    /* Warm up both sessions before timing cold camera open. */
    memset(det_outs, 0, det.n_out * sizeof(*det_outs));
    if (ort_check(g_ort->Run(det.session, NULL, det_in_names,
            (const OrtValue *const *)&det_in, 1, det_out_names, det.n_out, det_outs),
            "det warmup") == 0) {
        for (size_t i = 0; i < det.n_out; i++) if (det_outs[i]) g_ort->ReleaseValue(det_outs[i]);
    }
    memset(rec_outs, 0, rec.n_out * sizeof(*rec_outs));
    if (ort_check(g_ort->Run(rec.session, NULL, rec_in_names,
            (const OrtValue *const *)&rec_in, 1, rec_out_names, rec.n_out, rec_outs),
            "rec warmup") == 0) {
        for (size_t i = 0; i < rec.n_out; i++) if (rec_outs[i]) g_ort->ReleaseValue(rec_outs[i]);
    }

    struct ff_cam_ring *ring = calloc(1, sizeof(*ring));
    struct ff_frame_pair *pair = calloc(1, sizeof(*pair));
    if (!ring || !pair) {
        free(ring);
        free(pair);
        return 1;
    }

    printf("\nStarting parallel camera open (YuNet input=%ux%u, dark_thresh=20.0)...\n", det_w, det_h);
    if (ff_cam_ring_start(ring, "/dev/video1", "/dev/video3", 20.0) != 0) {
        free(ring);
        free(pair);
        return 1;
    }
    double t0 = ring->t_open_start;
    printf("Parallel open done: total=%.1fms (RGB open=%.1fms streamon=%.1fms | IR open=%.1fms streamon=%.1fms)\n",
           ring->t_open_done - t0,
           ring->rgb.open_rc == 0 ? ring->rgb.t_opened - ring->rgb.t_open_start : -1.0,
           ring->rgb.open_rc == 0 ? ring->rgb.t_streamon - ring->rgb.t_opened : -1.0,
           ring->ir.t_opened - ring->ir.t_open_start,
           ring->ir.t_streamon - ring->ir.t_opened);

    double t_first_ir_pop = 0.0;
    double t_first_pair_pop = 0.0;
    double t_first_det = 0.0;
    double t_first_rec = 0.0;
    double det_ms_sum = 0.0;
    double rec_ms_sum = 0.0;
    int det_runs = 0;
    int rec_runs = 0;
    int popped = 0;
    int ran_rec = 0;
    double deadline = t0 + 1500.0;

    while (ff_now_ms() < deadline) {
        int rc = ff_cam_ring_pop(ring, pair, 200);
        if (rc < 0) break;
        if (rc == 0) continue;
        popped++;
        double now = ff_now_ms();
        if (t_first_ir_pop == 0.0) t_first_ir_pop = now - t0;
        if (pair->has_rgb && t_first_pair_pop == 0.0) t_first_pair_pop = now - t0;

        double tp0 = ff_now_ms();
        grey_to_bgr_chw_f32(pair->ir, pair->ir_w, pair->ir_h, pair->ir_bytesperline,
                            det_buf, det_w, det_h);
        double prep_ms = ff_now_ms() - tp0;

        double td0 = ff_now_ms();
        memset(det_outs, 0, det.n_out * sizeof(*det_outs));
        if (ort_check(g_ort->Run(det.session, NULL, det_in_names,
                (const OrtValue *const *)&det_in, 1, det_out_names, det.n_out, det_outs),
                "det live") != 0) {
            break;
        }
        double det_ms = ff_now_ms() - td0;
        float top_score = yunet_top_score(det_outs, det.n_out);
        for (size_t i = 0; i < det.n_out; i++) if (det_outs[i]) g_ort->ReleaseValue(det_outs[i]);

        det_ms_sum += det_ms;
        det_runs++;
        if (t_first_det == 0.0) t_first_det = ff_now_ms() - t0;

        double rec_ms = 0.0;
        if (!ran_rec) {
            ran_rec = 1;
            double tr0 = ff_now_ms();
            memset(rec_outs, 0, rec.n_out * sizeof(*rec_outs));
            if (ort_check(g_ort->Run(rec.session, NULL, rec_in_names,
                    (const OrtValue *const *)&rec_in, 1, rec_out_names, rec.n_out, rec_outs),
                    "rec live") == 0) {
                rec_ms = ff_now_ms() - tr0;
                rec_ms_sum += rec_ms;
                rec_runs++;
                t_first_rec = ff_now_ms() - t0;
                for (size_t i = 0; i < rec.n_out; i++) if (rec_outs[i]) g_ort->ReleaseValue(rec_outs[i]);
            }
        }

        if (popped <= 8 || pair->seq % 10 == 0) {
            printf("  seq=%02llu  t=%6.1fms  mode=%s  dt=%+5.2fms  ir_luma=%5.1f  rgb_luma=%5.1f  prep=%4.2fms  det=%5.2fms  top=%.3f%s\n",
                   (unsigned long long)pair->seq,
                   ff_now_ms() - t0,
                   pair->has_rgb ? "RGB+IR" : "IR-ONLY",
                   pair->dt_ms,
                   pair->ir_luma,
                   pair->rgb_luma,
                   prep_ms,
                   det_ms,
                   top_score,
                   rec_ms > 0.0 ? " [+glintr100]" : "");
        }
    }

    printf("\n--- Live Latency Summary (from parallel open t0) ---\n");
    printf("  1. First IR arrival (cap thread): %.1f ms (popped: %.1f ms)\n",
           ring->ir_first_ms ? ring->ir_first_ms - t0 : -1.0, t_first_ir_pop);
    printf("  2. First RGB arrival (cap thread): %.1f ms\n",
           ring->rgb_first_ms ? ring->rgb_first_ms - t0 : -1.0);
    printf("  3. First RGB+IR pair (cap thread): %.1f ms (popped: %.1f ms)\n",
           ring->first_pair_ms ? ring->first_pair_ms - t0 : -1.0, t_first_pair_pop);
    printf("  4. First YuNet detection done:     %.1f ms (mean=%.2f ms over %d runs)\n",
           t_first_det, det_runs ? det_ms_sum / det_runs : 0.0, det_runs);
    printf("  5. First glintr100 embed done:     %.1f ms (%.2f ms)\n",
           t_first_rec, rec_runs ? rec_ms_sum / rec_runs : 0.0);
    printf("  Frames: paired=%llu  ir_only=%llu  dropped=%llu  popped=%d\n",
           (unsigned long long)ring->paired_count,
           (unsigned long long)ring->ir_only_count,
           (unsigned long long)ring->dropped,
           popped);

    ff_cam_ring_stop(ring);
    free(ring);
    free(pair);
    free(det_out_names);
    free(det_outs);
    free(rec_out_names);
    free(rec_outs);
    g_ort->ReleaseValue(det_in);
    g_ort->ReleaseValue(rec_in);
    free(det_buf);
    free(rec_buf);
    ff_session_close(&det);
    ff_session_close(&rec);
    return 0;
}

int main(int argc, char **argv) {
    int live = 0;
    const char *lib_override = NULL;
    const char *model_override = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--live") == 0) {
            live = 1;
        } else if (strcmp(argv[i], "--lib") == 0 && i + 1 < argc) {
            lib_override = argv[++i];
        } else if (strcmp(argv[i], "--model") == 0 && i + 1 < argc) {
            model_override = argv[++i];
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("Usage: %s [--live] [--lib /path/to/libonnxruntime.so.1] [--model /path/to/model.onnx]\n", argv[0]);
            return 0;
        }
    }

    if (ort_init(lib_override) != 0) return 1;

    int rc = 0;
    if (live) {
        rc = run_live_bench();
    } else if (model_override) {
        const int threads[] = { 1, 2, 4, 6 };
        const struct model_spec ms = { model_override, 112, 112, 30 };
        bench_model(&ms, threads, sizeof(threads) / sizeof(threads[0]));
    } else {
        const struct model_spec models[] = {
            { "face_detection_yunet_2023mar.onnx", 240, 320, 15 },
            { "face_detection_yunet_2023mar.onnx", 360, 640, 15 },
            { "blaze_face_short_range.onnx",       128, 128, 15 },
            { "flir.onnx",                           0,   0, 15 },
            { "face_landmark.onnx",                  0,   0, 15 },
            { "glintr100.onnx",                      0,   0, 15 },
            { "liveness_vit.onnx",                   0,   0,  5 },
        };
        const int threads[] = { 1, 2, 4, 6 };
        for (size_t i = 0; i < sizeof(models) / sizeof(models[0]); i++) {
            bench_model(&models[i], threads, sizeof(threads) / sizeof(threads[0]));
        }
    }

    ort_shutdown();
    return rc;
}
