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

int main(void) {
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
