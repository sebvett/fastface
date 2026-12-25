/* The parts of `fastface doctor` that read files, without touching the system. */
#include "../src/doctor.c"

static int g_pass, g_fail;
static void check(const char *name, int ok) {
    printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (ok) g_pass++; else g_fail++;
}

static int pam_text(const char *file, const char *text, char *module, size_t sz) {
    FILE *f = fopen(file, "w");
    if (!f) return -9;
    fputs(text, f);
    fclose(f);
    module[0] = '\0';
    return pam_module(file, module, sz);
}

int main(void) {
    char dir[] = "/tmp/fastface-doctor-XXXXXX", file[64], m[128];
    if (!mkdtemp(dir)) return 1;
    snprintf(file, sizeof(file), "%s/pam", dir);
    check("pam_missing", pam_module(file, m, sizeof(m)) == -1);
    check("pam_found", pam_text(file, "#%PAM-1.0\nauth [success=1 default=ignore]\t/usr/x/pam_fastface.so timeout=4000\n",
                                m, sizeof(m)) == 1 && !strcmp(m, "/usr/x/pam_fastface.so"));
    check("pam_commented_out", pam_text(file, "# auth sufficient pam_fastface.so\nauth include x # pam_fastface.so\n",
                                        m, sizeof(m)) == 0);
    check("pam_other_module", pam_text(file, "auth sufficient not_pam_fastface.so\n", m, sizeof(m)) == 0);
    if (geteuid() != 0) {
        (void)chmod(file, 0);
        check("pam_unreadable_is_not_checked", pam_module(file, m, sizeof(m)) == -2);
    }
    (void)unlink(file);
    (void)rmdir(dir);

    static char list[] = "Num       RefCount Protocol Flags    Type St Inode Path\n"
        "0000000063351fb2: 00000003 00000000 00000000 0001 03 390308\n"
        "0000000063351fb3: 00000003 00000000 00000000 0001 03 390309 /run/a.sock\n"
        "0000000063351fb4: 00000002 00000000 00010000 0001 01 390310 /run/b.sock\n";
    FILE *f = fmemopen(list, sizeof(list) - 1, "r");
    int b = f && listening(f, "/run/b.sock");
    if (f) rewind(f);
    int a = f && listening(f, "/run/a.sock");
    if (f) rewind(f);
    int c = f && listening(f, "/run/b.soc");
    if (f) fclose(f);
    check("listening_socket", b && !a && !c);

    char s[64];
    format_names(FF_FMT_GREY | FF_FMT_MJPG, s, sizeof(s));
    check("format_names", !strcmp(s, "GREY+MJPG"));
    printf("\nSummary: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
