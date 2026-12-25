/* Which steps a pam_fastface.so line asks for. Includes the module to reach its parser. */
#include "../src/pam_fastface.c"

#include <stdio.h>

static int g_fail;

static void expect(const char *arg, int invalid, int finger, int hand, int turn, int enter) {
    const char *argv[] = { arg };
    struct ff_pam_opts o;
    parse_opts(arg ? 1 : 0, argv, &o);
    int ok = o.invalid == invalid &&
             (invalid || (o.need_face && o.need_finger == finger && o.need_hand == hand &&
                          o.need_turn == turn && o.need_enter == enter));
    printf("[%s] %s\n", ok ? "PASS" : "FAIL", arg ? arg : "(no options)");
    if (!ok) g_fail++;
}

/* A long command line must say how much of it is missing. */
static void expect_line(const char *what, const char *raw, size_t len, size_t more, const char *end, size_t max) {
    char out[4096];
    format_command_line(out, sizeof(out), raw, len, more);
    size_t n = strlen(out), e = strlen(end);
    int ok = n <= max && n >= e && strcmp(out + n - e, end) == 0;
    printf("[%s] command line, %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_fail++;
}

static void command_lines(void) {
    static char raw[16384];
    expect_line("short", "sudo\0a b\0it's", 13, 0, "sudo 'a b' 'it'\\''s'", 21);
    memset(raw, 'x', 5000);
    expect_line("last argument cut", raw, 5000, 0, "x [+953 bytes not shown]", 4095);
    raw[0] = ' ';
    expect_line("cut inside quotes", raw, 5000, 0, "x' [+954 bytes not shown]", 4095);
    memset(raw, '\'', sizeof(raw));
    expect_line("longest escapes, more after it", raw, sizeof(raw), 7, " bytes not shown]", 4095);
    memset(raw, 0, sizeof(raw));
    expect_line("only empty arguments", raw, sizeof(raw), 0, " bytes not shown]", 4095);
}

int main(void) {
    command_lines();
    expect(NULL, 0, 0, 0, 0, 0); /* lock screen and login: never a turn */
    expect("factors=face,enter", 0, 0, 0, 0, 1);
    expect("factors=face,finger,hand,turn,enter", 0, 1, 1, 1, 1);
    expect("factors=turn", 0, 0, 0, 1, 0);
    expect("factors=finger", 0, 1, 0, 0, 0); /* the face is required all the same */
    expect("factors=enter", 0, 0, 0, 0, 1);
    expect("factors=", 1, 0, 0, 0, 0);
    expect("factors=nonsense", 1, 0, 0, 0, 0);
    expect("gesture_confirm", 0, 0, 1, 0, 0);
    return g_fail != 0;
}
