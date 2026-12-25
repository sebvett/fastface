#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../src/device_store.h"
#include "../src/face_pipe.h"
#include "../src/liveness.h"
#include "../src/proto.h"
#include "../src/tpm_seal.h"

/* Fuzz/boundary harness for ff_template_store parsing, TPM symlink defense,
 * and ff_request socket header validation under ASan/UBSan. */

static int validate_request_smoke(const struct ff_request *req) {
    if (req->magic != FF_PROTO_MAGIC || req->version != FF_PROTO_VERSION) {
        return -1;
    }
    if (req->user[FF_USER_MAX - 1] != '\0') {
        return -1;
    }
    if (req->user[0] == '\0' || strcmp(req->user, ".") == 0 ||
        strstr(req->user, "..") != NULL) {
        return -1;
    }
    for (size_t i = 0; req->user[i] != '\0'; i++) {
        unsigned char c = (unsigned char)req->user[i];
        if (c == '/' || c == '\\' || c < 0x20 || c == 0x7f) {
            return -1;
        }
    }
    return 0;
}

static void test_request_framing(void) {
    struct ff_request req;
    memset(&req, 0, sizeof(req));
    assert(validate_request_smoke(&req) == -1);

    req.magic = FF_PROTO_MAGIC;
    req.version = FF_PROTO_VERSION;
    req.type = FF_REQ_VERIFY;
    memcpy(req.user, "alice", 6);
    assert(validate_request_smoke(&req) == 0);

    /* Unterminated username */
    memset(req.user, 'a', sizeof(req.user));
    assert(validate_request_smoke(&req) == -1);

    /* Traversal & control characters */
    memset(req.user, 0, sizeof(req.user));
    strcpy(req.user, "../root");
    assert(validate_request_smoke(&req) == -1);
    strcpy(req.user, "alice\nbad");
    assert(validate_request_smoke(&req) == -1);

    /* Randomized buffer mutation */
    unsigned int seed = 0xC0FFEE42u;
    for (int i = 0; i < 2000; i++) {
        uint8_t *p = (uint8_t *)&req;
        for (size_t j = 0; j < sizeof(req); j++) {
            seed = seed * 1103515245u + 12345u;
            p[j] = (uint8_t)(seed >> 24);
        }
        (void)validate_request_smoke(&req);
    }
}

static void test_template_parsing(void) {
    char dir_tmpl[] = "/tmp/fastface-fuzz-XXXXXX";
    char *dir = mkdtemp(dir_tmpl);
    assert(dir != NULL);

    char path[256];
    snprintf(path, sizeof(path), "%s/bad.fftpl", dir);

    struct ff_template_store st;
    /* 1. Missing file */
    assert(ff_templates_load(path, &st) == -1);

    /* 2. Truncated file */
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    const char short_buf[] = "FTPL";
    assert(fwrite(short_buf, 1, 4, f) == 4);
    fclose(f);
    assert(ff_templates_load(path, &st) == -1);

    /* 3. Bad magic / version / out-of-range counts */
    struct ff_template_store bad;
    memset(&bad, 0, sizeof(bad));
    bad.magic = 0xDEADBEEFu;
    bad.version = 1u;
    bad.emb_dim = 512u;
    f = fopen(path, "wb");
    assert(f != NULL && fwrite(&bad, 1, sizeof(bad), f) == sizeof(bad));
    fclose(f);
    assert(ff_templates_load(path, &st) == -1);

    bad.magic = 0x4654504Cu;
    bad.emb_dim = FF_EMB_DIM + 1u;
    f = fopen(path, "wb");
    assert(f != NULL && fwrite(&bad, 1, sizeof(bad), f) == sizeof(bad));
    fclose(f);
    assert(ff_templates_load(path, &st) == -1);

    bad.emb_dim = 512u;
    bad.n_ir = FF_MAX_TEMPLATES + 5u;
    f = fopen(path, "wb");
    assert(f != NULL && fwrite(&bad, 1, sizeof(bad), f) == sizeof(bad));
    fclose(f);
    assert(ff_templates_load(path, &st) == -1);

    /* 4. Symlink rejection on sealed template path (.fftpl.cred) */
    char cred_link[256];
    snprintf(cred_link, sizeof(cred_link), "%s/sym.fftpl.cred", dir);
    assert(symlink(path, cred_link) == 0);
    assert(ff_templates_load_any(dir, "sym", &st) == -1);

    /* 5. Path traversal username rejection */
    assert(ff_templates_load_any(dir, "../etc", &st) == -1);

    unlink(cred_link);
    unlink(path);
    rmdir(dir);
}

static uint32_t g_rng;

static uint32_t rnd(uint32_t below) {
    g_rng = g_rng * 1103515245u + 12345u;
    return (g_rng >> 8) % below;
}

/* Change 0 to 4 bytes of a good file, sometimes cut it short or lengthen it, and write it. */
static void write_mutated(const char *path, const void *good, size_t len, size_t edit_within) {
    uint8_t *buf = malloc(len + 16);
    assert(buf != NULL);
    memcpy(buf, good, len);
    for (uint32_t k = rnd(5); k > 0; k--) buf[rnd((uint32_t)edit_within)] = (uint8_t)rnd(256);
    size_t n = len;
    if (rnd(4) == 0) n = rnd((uint32_t)len + 1);
    else if (rnd(8) == 0) {
        n = len + 1 + rnd(16);
        for (size_t j = len; j < n; j++) buf[j] = (uint8_t)rnd(256);
    }
    FILE *f = fopen(path, "wb");
    assert(f != NULL && fwrite(buf, 1, n, f) == n);
    fclose(f);
    free(buf);
}

/* The daemon's own loaders on damaged copies of valid files. Whatever they accept must
 * satisfy the checks the rest of the code relies on. */
static void test_mutated_files(unsigned iterations) {
    char dir_tmpl[] = "/tmp/fastface-fuzz-XXXXXX";
    char *dir = mkdtemp(dir_tmpl);
    assert(dir != NULL);
    char path[256];
    snprintf(path, sizeof(path), "%s/f", dir);

    static struct ff_template_store good, st;
    good.magic = 0x4654504Cu;
    good.version = 1u;
    good.emb_dim = FF_EMB_DIM;
    good.n_ir = 2;
    good.n_rgb = 1;
    good.ir[0][0] = good.ir[1][0] = good.rgb[0][0] = 1.0f;
    assert(ff_templates_valid(&good));

    struct ff_parallax_cal cal, got;
    memset(&cal, 0, sizeof(cal));
    cal.magic = FF_CAL_MAGIC;
    cal.version = FF_CAL_VERSION;
    cal.scale_ratio = 1.0f;
    cal.tol_x = cal.tol_y = cal.tol_scale = 0.1f;
    cal.samples = 100;

    static const char cam[] = "ir=/dev/v4l/by-path/pci-0000:00:14.0-usb-0:5:1.2-video-index0\n"
                              "rgb=/dev/v4l/by-path/pci-0000:00:14.0-usb-0:5:1.0-video-index0\n";
    unsigned ok_tpl = 0, ok_cal = 0, ok_cam = 0;
    for (unsigned i = 0; i < iterations; i++) {
        /* Header and the start of the first face; the rest is only numbers. */
        write_mutated(path, &good, sizeof(good), 64);
        if (ff_templates_load(path, &st) == 0) {
            assert(ff_templates_valid(&st));
            assert(st.n_ir <= FF_MAX_TEMPLATES && st.n_rgb <= FF_MAX_TEMPLATES && st.emb_dim <= FF_EMB_DIM);
            ok_tpl++;
        }
        write_mutated(path, &cal, sizeof(cal), sizeof(cal));
        ok_cal += ff_parallax_load(path, &got) == 0;

        char rgb[128], ir[128];
        write_mutated(path, cam, sizeof(cam) - 1, sizeof(cam) - 1);
        enum ff_campin r = ff_campin_load(path, getuid(), rgb, sizeof(rgb), ir, sizeof(ir));
        assert(r != FF_CAMPIN_NONE);
        if (r == FF_CAMPIN_OK) {
            assert(ff_camera_path_stable(rgb) && ff_camera_path_stable(ir) && strcmp(rgb, ir) != 0);
            ok_cam++;
        } else {
            assert(rgb[0] == '\0' && ir[0] == '\0');
        }
        unlink(path);
    }
    rmdir(dir);
    printf("mutated files: %u rounds, accepted %u templates, %u calibrations, %u camera records\n",
           iterations, ok_tpl, ok_cal, ok_cam);
    /* Some copies are left as they were, so all-rejected means the harness is broken. */
    assert(iterations < 100 || (ok_tpl > 0 && ok_cal > 0 && ok_cam > 0));
}

/* Usage: fuzz_parsers [seed [rounds]]. The seed is fixed, so a failure repeats. */
int main(int argc, char **argv) {
    g_rng = argc > 1 ? (uint32_t)strtoul(argv[1], NULL, 0) : 0xC0FFEE42u;
    unsigned rounds = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 0) : 3000u;
    printf("fuzz_parsers: seed=0x%08x rounds=%u\n", g_rng, rounds);
    fflush(stdout);

    test_request_framing();
    test_template_parsing();
    test_mutated_files(rounds);
    printf("fuzz_parsers: OK (request framing, template store, symlink & traversal checks)\n");
    return 0;
}
