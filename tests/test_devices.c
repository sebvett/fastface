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

/* --- finding cameras: made-up names in a directory, and a table instead of real devices --- */
struct fake { const char *name; unsigned dev, formats; int external, named_ir; };
static const struct fake *g_fake;
static int g_probed;
static char g_tmp[64];

static int fake_probe(const char *path, struct ff_v4l2_node *n) {
    const char *name = strrchr(path, '/') + 1;
    for (const struct fake *f = g_fake; f->name; f++) {
        if (strcmp(f->name, name) != 0) continue;
        g_probed++;
        if (!f->formats) break;                       /* a metadata device */
        n->rdev = makedev(81, f->dev);
        n->formats = f->formats;
        n->is_external = f->external;
        n->named_ir = f->named_ir;
        return 0;
    }
    errno = ENODEV;
    return -1;
}

/* Which cameras are found? "ir rgb" by name, "-" for none. */
static const char *found(const struct fake *f, const struct ff_camhint *hint) {
    static char out[300];
    char dir[80], path[300], rgb[300], ir[300];
    g_fake = f;
    g_probed = 0;
    snprintf(dir, sizeof(dir), "%s/by-path", g_tmp);
    (void)mkdir(dir, 0700);
    for (const struct fake *x = f; x->name; x++) {
        snprintf(path, sizeof(path), "%s/%s", dir, x->name);
        int fd = open(path, O_CREAT | O_WRONLY, 0600);
        if (fd >= 0) close(fd);
    }
    g_by_path_dir = dir;
    g_probe = fake_probe;
    int rc = ff_v4l2_discover_with(hint, rgb, sizeof(rgb), ir, sizeof(ir));
    g_probe = probe_node;
    g_by_path_dir = V4L2_BY_PATH_DIR;
    for (const struct fake *x = f; x->name; x++) {
        snprintf(path, sizeof(path), "%s/%s", dir, x->name);
        (void)unlink(path);
    }
    (void)rmdir(dir);
    if (rc != 0) return ir[0] || rgb[0] ? "failed but named one" : "-";
    snprintf(out, sizeof(out), "%s %s", strrchr(ir, '/') + 1, rgb[0] ? strrchr(rgb, '/') + 1 : "-");
    return out;
}
#define FOUND(want, ...) (strcmp(found((const struct fake[]){ __VA_ARGS__, { 0 } }, NULL), want) == 0)
#define N(port, iface, index) "pci-0-usb-0:" port ":" iface "-video-index" index
#define V2(port, iface, index) "pci-0-usbv2-0:" port ":" iface "-video-index" index

static void sys_file(unsigned dev, const char *name, const char *text) {
    char p[200];
    snprintf(p, sizeof(p), "%s/81:%u", g_tmp, dev);
    (void)mkdir(p, 0700);
    snprintf(p, sizeof(p), "%s/81:%u/device", g_tmp, dev);
    (void)mkdir(p, 0700);
    snprintf(p, sizeof(p), "%s/81:%u/device/%s", g_tmp, dev, name);
    FILE *f = fopen(p, "w");
    if (f) { fputs(text, f); fclose(f); }
}

static void sys_clean(unsigned dev) {
    static const char *const names[] = { "interface", "../idVendor", "../idProduct", "../serial", "../removable", "", ".." };
    char p[200];
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        snprintf(p, sizeof(p), "%s/81:%u/%s%s", g_tmp, dev, i == 6 ? "" : "device/", i == 6 ? "" : names[i]);
        if (remove(p) != 0) (void)rmdir(p);
    }
}

static void test_discovery(void) {
    /* The development laptop, both names of each device. */
    check("laptop_as_before", FOUND(N("8","1.2","0") " " N("8","1.0","0"),
          { N("8","1.0","0"), 1, FF_FMT_YUYV | FF_FMT_MJPG, 0, 0 }, { N("8","1.0","1"), 2, 0, 0, 0 },
          { N("8","1.2","0"), 3, FF_FMT_GREY, 0, 0 }, { N("8","1.2","1"), 4, 0, 0, 0 },
          { V2("8","1.0","0"), 1, FF_FMT_YUYV | FF_FMT_MJPG, 0, 0 }, { V2("8","1.2","0"), 3, FF_FMT_GREY, 0, 0 }));
    check("laptop_opens_nothing_more_than_before", g_probed == 4);
    /* However attractive the rest: a built-in pair in new formats, and one on other indexes. */
    check("complete_old_choice_wins", FOUND(N("8","1.2","0") " " N("8","1.0","0"),
          { N("8","1.0","0"), 1, FF_FMT_YUYV, 1, 0 }, { N("8","1.2","0"), 3, FF_FMT_GREY, 1, 0 },
          { N("3","1.0","0"), 5, FF_FMT_MJPG, 0, 0 }, { N("3","1.2","0"), 6, FF_FMT_Y16, 0, 1 },
          { N("4","1.0","2"), 7, FF_FMT_GREY, 0, 0 }, { N("4","1.0","0"), 8, FF_FMT_MJPG, 0, 0 }));
    check("mjpg_colour", FOUND(N("8","1.2","0") " " N("8","1.0","0"),
          { N("8","1.0","0"), 1, FF_FMT_MJPG, 0, 0 }, { N("8","1.2","0"), 3, FF_FMT_GREY, 0, 0 }));
    check("mjpg_does_not_move_the_infrared_camera", FOUND(N("8","1.2","0") " " N("3","1.0","0"),
          { N("8","1.2","0"), 3, FF_FMT_GREY, 0, 0 },
          { N("3","1.0","0"), 5, FF_FMT_MJPG, 0, 0 }, { N("3","1.2","2"), 6, FF_FMT_Y16, 0, 0 }));
    check("y16_infrared", FOUND(N("8","1.2","0") " " N("8","1.0","0"),
          { N("8","1.0","0"), 1, FF_FMT_YUYV | FF_FMT_NV12, 0, 0 }, { N("8","1.2","0"), 3, FF_FMT_Y16, 0, 0 }));
    check("y16_next_to_colour_is_no_infrared", FOUND("-", { N("8","1.0","0"), 1, FF_FMT_YUYV | FF_FMT_Y16, 0, 1 }));
    check("nv12_named_infrared", FOUND(N("8","1.2","0") " " N("8","1.0","0"),
          { N("8","1.0","0"), 1, FF_FMT_YUYV, 0, 0 }, { N("8","1.2","0"), 3, FF_FMT_NV12, 0, 1 }));
    check("nv12_not_named_is_no_infrared", FOUND("-",
          { N("8","1.0","0"), 1, FF_FMT_YUYV, 0, 0 }, { N("8","1.2","0"), 3, FF_FMT_NV12, 0, 0 }));
    check("colour_camera_is_never_infrared", FOUND("-",
          { N("8","1.0","0"), 1, FF_FMT_YUYV | FF_FMT_MJPG | FF_FMT_NV12, 0, 1 }));
    check("all_on_one_interface", FOUND(N("8","1.0","2") " " N("8","1.0","0"),
          { N("8","1.0","0"), 1, FF_FMT_YUYV, 0, 0 }, { N("8","1.0","1"), 2, 0, 0, 0 },
          { N("8","1.0","2"), 3, FF_FMT_GREY, 0, 0 }, { N("8","1.0","3"), 4, 0, 0, 0 },
          { V2("8","1.0","2"), 3, FF_FMT_GREY, 0, 0 }, { V2("8","1.0","0"), 1, FF_FMT_YUYV, 0, 0 }));
    check("metadata_only_is_no_camera", FOUND("-", { N("8","1.0","0"), 1, 0, 0, 0 }, { N("8","1.0","1"), 2, 0, 0, 0 }));
    check("built_in_first_in_new_formats_too", FOUND(N("8","1.2","0") " " N("8","1.0","0"),
          { N("1","1.0","0"), 5, FF_FMT_MJPG, 1, 0 }, { N("1","1.2","0"), 6, FF_FMT_Y16, 1, 0 },
          { N("8","1.0","0"), 1, FF_FMT_MJPG, 0, 0 }, { N("8","1.2","0"), 3, FF_FMT_NV12, 0, 1 }));
    check("odd_names_ignored", FOUND("-", { "pci-0-usb-0:8:1.2-video-indexx", 3, FF_FMT_GREY, 0, 0 },
          { "pci-0-usb-0:8:1.2-video-index0x", 4, FF_FMT_GREY, 0, 0 }, { "pci-0-usb-0:8:1.2-audio", 5, FF_FMT_GREY, 0, 0 }));

    check("name_infrared", names_infrared("Integrated IR Camera") && names_infrared("Infrared Camera") &&
          names_infrared("Webcam: ir") && names_infrared("IR"));
    check("name_not_infrared", !names_infrared("Integrated RGB Camera: Integrat") && !names_infrared("First Camera") &&
          !names_infrared("RGB-IR Camera") && !names_infrared("AIR") && !names_infrared(""));
}

static void test_ids(void) {
    static const struct fake two[] = {
        { N("1","1.0","0"), 10, FF_FMT_YUYV, 1, 0 }, { N("1","1.2","0"), 11, FF_FMT_GREY, 1, 0 },
        { N("8","1.0","0"), 12, FF_FMT_YUYV, 0, 0 }, { N("8","1.2","0"), 13, FF_FMT_GREY, 0, 0 }, { 0 } };
    g_sys_char = g_tmp;
    for (unsigned d = 10; d < 14; d++) {
        sys_file(d, "../idVendor", d < 12 ? "046d\n" : "5986\n");
        sys_file(d, "../idProduct", d < 12 ? "085e\n" : "2145\n");
        if (d < 12) sys_file(d, "../serial", "AB:12\n");
    }
    struct ff_camhint h = { .ir = { 1, 0x046d, 0x085e, "" }, .rgb = { 1, 0x046d, 0x085e, "AB:12" }, .ir_bits = 0 };
    check("without_ids_built_in", !strcmp(found(two, NULL), N("8","1.2","0") " " N("8","1.0","0")));
    check("ids_choose_the_other_camera", !strcmp(found(two, &h), N("1","1.2","0") " " N("1","1.0","0")));
    strcpy(h.rgb.serial, "AB:13");
    check("wrong_serial_refused", !strcmp(found(two, &h), "-"));
    h.rgb.set = 0;
    h.ir.pid = 0x085f;
    check("missing_infrared_refused", !strcmp(found(two, &h), "-"));
    h = (struct ff_camhint){ .rgb = { 1, 0x1111, 0x2222, "" } };
    check("missing_colour_refused", !strcmp(found(two, &h), "-"));
    static const struct fake no_id[] = { { N("8","1.2","0"), 50, FF_FMT_GREY, 0, 0 }, { 0 } };
    h = (struct ff_camhint){ .ir = { 1, 0x5986, 0x2145, "" } };
    check("device_without_id_refused", !strcmp(found(no_id, &h), "-"));
    check("not_a_device_is_not_it", !ff_camera_is("/dev/null", &h.ir) && !ff_camera_is(g_tmp, &h.ir) &&
          !ff_camera_is(NULL, &h.ir) && !ff_camera_is("/nonexistent", &h.ir));
    h.ir.set = 0;
    check("no_id_asked_for_is_fine", ff_camera_is("/nonexistent", &h.ir));

    sys_file(10, "interface", "Integrated IR Camera\n");
    sys_file(10, "../removable", "fixed\n");
    char v[8];
    read_attr(makedev(81, 10), "interface", v, sizeof(v));
    check("attributes_cut_to_size", !strcmp(v, "Integra") && !is_external_camera(makedev(81, 10)) &&
          is_external_camera(makedev(81, 11)));
    for (unsigned d = 10; d < 14; d++) sys_clean(d);
    g_sys_char = "/sys/dev/char";
}

static enum ff_campin hint_text(const char *file, const char *text, mode_t mode, struct ff_camhint *h) {
    FILE *f = fopen(file, "w");
    if (!f) return FF_CAMPIN_NONE;
    fputs(text, f);
    fclose(f);
    (void)chmod(file, mode);
    return ff_camhint_load(file, geteuid(), h);
}

static void test_hint_file(const char *dir) {
    struct ff_camhint h;
    char file[300];
    snprintf(file, sizeof(file), "%s/cameras.conf", dir);
    check("conf_absent", ff_camhint_load(file, geteuid(), &h) == FF_CAMPIN_NONE && !h.ir.set);
    check("conf_good", hint_text(file, "# mine\n\nir=5986:2145\nrgb=046D:085e:A:1 b\r\nir-bits=12\n", 0644, &h) == FF_CAMPIN_OK &&
          h.ir.set && h.ir.vid == 0x5986 && h.ir.pid == 0x2145 && !h.ir.serial[0] &&
          h.rgb.vid == 0x046d && !strcmp(h.rgb.serial, "A:1 b") && h.ir_bits == 12);
    check("conf_empty_limits_nothing", hint_text(file, "", 0644, &h) == FF_CAMPIN_OK && !h.ir.set && !h.rgb.set);
    check("conf_writable_by_others_refused", hint_text(file, "ir=5986:2145\n", 0666, &h) == FF_CAMPIN_BAD && !h.ir.set);
    check("conf_other_owner_refused", hint_text(file, "ir=5986:2145\n", 0644, &h) == FF_CAMPIN_OK &&
          ff_camhint_load(file, geteuid() + 1, &h) == FF_CAMPIN_BAD);
    static const char *const bad[] = { "ir=5986\n", "ir=5986:214\n", "ir=5986:21455\n", "ir=5986:2145:\n", "ir=0x59:2145\n",
        "ir= 5986:2145\n", "ir=5986:2145\nir=5986:2145\n", "ir-bits=8\n", "ir-bits=\n", "ir-bits=10\nir-bits=10\n",
        "camera=1\n", "ir=/dev/video3\n", "IR=5986:2145\n" };
    int all = 1;
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) all = all && hint_text(file, bad[i], 0644, &h) == FF_CAMPIN_BAD && !h.ir.set;
    check("conf_mistakes_refused", all);
    (void)unlink(file);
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
    check("record_other_index", load_text(file, "ir=" P "a:1.0-video-index2\nrgb=" P "a:1.0-video-index0\n", 0644) == FF_CAMPIN_OK);
    check("record_bad_index_refused",
          load_text(file, "ir=" P "a:1.0-video-index\nrgb=" P "a:1.0-video-index0\n", 0644) == FF_CAMPIN_BAD &&
          load_text(file, "ir=" P "a:1.0-video-index2x\nrgb=" P "a:1.0-video-index0\n", 0644) == FF_CAMPIN_BAD &&
          load_text(file, "ir=" P "-video-index2\nrgb=" P "a:1.0-video-index0\n", 0644) == FF_CAMPIN_BAD);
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
    snprintf(g_tmp, sizeof(g_tmp), "%s", dir);
    test_choice();
    test_discovery();
    test_ids();
    test_hint_file(dir);
    test_record(dir);
    test_templates(dir);
    (void)rmdir(dir);
    printf("\nSummary: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
