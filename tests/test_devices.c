/* Camera choice, the per-user camera record, and stored-face validation. No hardware. */
#include "../src/v4l2_discover.c"

#include "../src/device_store.h"
#include "../src/face_pipe.h"
#include "../src/tpm_seal.h"

#include <math.h>
#include <stdlib.h>

static int g_pass, g_fail;
static void check(const char *name, int ok) {
    printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (ok) g_pass++; else g_fail++;
}

static struct v4l2_cand cand(const char *port, const char *iface, int external, unsigned dev) {
    struct v4l2_cand c;
    memset(&c, 0, sizeof(c));
    snprintf(c.prefix, sizeof(c.prefix), "pci-usb-0:%s:", port);
    snprintf(c.path, sizeof(c.path), V4L2_BY_PATH_DIR "/pci-usb-0:%s:%s-video-index0", port, iface);
    c.is_external = external;
    c.rdev = dev;
    return c;
}

static void test_choice(void) {
    /* The plugged-in pair sorts first by path, as port 1 against the built-in port 8. */
    struct v4l2_cand ir[2] = { cand("1", "1.2", 1, 11), cand("8", "1.2", 0, 13) };
    struct v4l2_cand rgb[2] = { cand("1", "1.0", 1, 10), cand("8", "1.0", 0, 12) };
    const struct v4l2_cand *bi, *br;
    pick_best(ir, 2, rgb, 2, &bi, &br);
    check("built_in_pair_beats_plugged_in", bi == &ir[1] && br == &rgb[1]);
    pick_best(ir, 1, rgb, 1, &bi, &br);
    check("plugged_in_pair_used_if_only_one", bi == &ir[0] && br == &rgb[0]);
    struct v4l2_cand lone_rgb = cand("9", "1.0", 0, 20);
    pick_best(ir, 2, &lone_rgb, 1, &bi, &br);
    check("built_in_ir_beats_plugged_in_unpaired", bi == &ir[1] && br == &lone_rgb);
}

static enum ff_campin load_text(const char *file, const char *text, mode_t mode) {
    char a[256], b[256];
    FILE *f = fopen(file, "w");
    if (!f) return FF_CAMPIN_NONE;
    fputs(text, f);
    fclose(f);
    (void)chmod(file, mode);
    return ff_campin_load(file, geteuid(), a, sizeof(a), b, sizeof(b));
}

static void test_record(const char *dir) {
#define P "/dev/v4l/by-path/"
    const char *good = "ir=" P "a:1.2-video-index0\nrgb=" P "a:1.0-video-index0\n";
    char file[300], link[300], out[300], a[256], b[256];
    snprintf(file, sizeof(file), "%s/u.cam", dir);
    snprintf(link, sizeof(link), "%s/l.cam", dir);
    check("record_absent", ff_campin_load(file, geteuid(), a, sizeof(a), b, sizeof(b)) == FF_CAMPIN_NONE);
    check("record_good", load_text(file, good, 0644) == FF_CAMPIN_OK);
    check("record_other_owner_refused",
          ff_campin_load(file, geteuid() + 1, a, sizeof(a), b, sizeof(b)) == FF_CAMPIN_BAD);
    check("record_symlink_refused", symlink(file, link) == 0 &&
          ff_campin_load(link, geteuid(), a, sizeof(a), b, sizeof(b)) == FF_CAMPIN_BAD);
    check("record_writable_by_others_refused", load_text(file, good, 0666) == FF_CAMPIN_BAD);
    check("record_empty_refused", load_text(file, "", 0644) == FF_CAMPIN_BAD);
    check("record_one_camera_refused", load_text(file, "ir=" P "a:1.2-video-index0\n", 0644) == FF_CAMPIN_BAD);
    check("record_junk_refused", load_text(file, "hello\n", 0644) == FF_CAMPIN_BAD);
    check("record_unstable_name_refused",
          load_text(file, "ir=/dev/video3\nrgb=/dev/video1\n", 0644) == FF_CAMPIN_BAD);
    check("record_escape_refused",
          load_text(file, "ir=" P "../../video3-video-index0\nrgb=" P "a:1.0-video-index0\n", 0644) == FF_CAMPIN_BAD);
    check("save_refuses_unstable_name", ff_campin_save(file, "/dev/video1", "/dev/video3") != 0);
    check("file_name_cannot_escape", ff_device_file(dir, "../x", ".cam", out, sizeof(out)) != 0 &&
          ff_device_file(dir, "a/b", ".cam", out, sizeof(out)) != 0);
    (void)unlink(link);
    (void)unlink(file);
}

/* Unit vector at `deg` degrees in the plane of axes 0 and `axis`. */
static void add_at(struct ff_template_store *st, float deg, int axis) {
    float e[FF_EMB_DIM] = { 0 };
    e[0] = cosf(deg * 0.01745329f);
    e[axis] = sinf(deg * 0.01745329f);
    (void)ff_templates_add(st, 1, e, FF_EMB_DIM);
}

static void test_templates(const char *dir) {
    struct ff_template_store st, got;
    char file[300];
    snprintf(file, sizeof(file), "%s/u.fftpl", dir);

    memset(&st, 0, sizeof(st));
    for (int i = 0; i < 4; i++) add_at(&st, 0.0f, 1);
    check("faces_valid", ff_templates_valid(&st) && ff_templates_save(file, &st) == 0 &&
          ff_templates_load(file, &got) == 0);
    st.ir[2][0] = 50.0f;
    check("scaled_face_not_loaded", ff_templates_save(file, &st) == 0 && ff_templates_load(file, &got) != 0);
    st.ir[2][0] = NAN;
    check("nan_face_not_valid", !ff_templates_valid(&st));

    /* Head poses 50 degrees apart: neighbours 0.64, ends of the chain below zero. */
    memset(&st, 0, sizeof(st));
    add_at(&st, 0.0f, 1); add_at(&st, 100.0f, 1); add_at(&st, 50.0f, 1);
    check("one_person_many_poses", ff_templates_one_person(&st));
    /* Two people, two samples each: every sample has a twin, but the pairs do not join. */
    memset(&st, 0, sizeof(st));
    add_at(&st, 0.0f, 1); add_at(&st, 10.0f, 1); add_at(&st, 80.0f, 2); add_at(&st, 88.0f, 2);
    check("two_people_refused", !ff_templates_one_person(&st));
    (void)unlink(file);
}

int main(void) {
    char dir[] = "/tmp/fastface-dev-XXXXXX";
    if (!mkdtemp(dir)) return 1;
    test_choice();
    test_record(dir);
    test_templates(dir);
    (void)rmdir(dir);
    printf("\nSummary: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
