#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../src/face_pipe.h"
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

int main(void) {
    test_request_framing();
    test_template_parsing();
    printf("fuzz_parsers: OK (request framing, template store, symlink & traversal checks)\n");
    return 0;
}
