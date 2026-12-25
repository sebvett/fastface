/* Which steps a pam_fastface.so line asks for, and whose lockout a password clears. Includes
 * the module to reach its parts; what it keeps on the PAM handle is kept here instead. */
#define pam_get_item fake_get_item
#define pam_get_user fake_get_user
#define pam_set_data fake_set_data
#define pam_get_data fake_get_data
#include "../src/pam_fastface.c"

#include <stdio.h>

static int g_fail;
#define H ((pam_handle_t *)g_data)  /* only our own functions see it */

static const char *g_user;      /* PAM_USER */
static struct { char name[64]; void *data; void (*cleanup)(pam_handle_t *, void *, int); } g_data[4];

int fake_get_item(const pam_handle_t *h, int type, const void **item) {
    (void)h;
    *item = type == PAM_USER ? g_user : type == PAM_RHOST ? "far.example" : NULL; /* so that nothing is asked */
    return PAM_SUCCESS;
}
int fake_get_user(pam_handle_t *h, const char **user, const char *prompt) {
    (void)h; (void)prompt;
    *user = g_user;
    return PAM_SUCCESS;
}
int fake_set_data(pam_handle_t *h, const char *name, void *data, void (*cleanup)(pam_handle_t *, void *, int)) {
    int i = 0;
    while (i < 3 && g_data[i].name[0] && strcmp(g_data[i].name, name) != 0) i++;
    if (g_data[i].cleanup) g_data[i].cleanup(h, g_data[i].data, 0);
    snprintf(g_data[i].name, sizeof(g_data[i].name), "%s", name);
    g_data[i].data = data;
    g_data[i].cleanup = cleanup;
    return PAM_SUCCESS;
}
int fake_get_data(const pam_handle_t *h, const char *name, const void **data) {
    (void)h;
    for (int i = 0; i < 4; i++) if (strcmp(g_data[i].name, name) == 0) { *data = g_data[i].data; return PAM_SUCCESS; }
    return PAM_NO_MODULE_DATA;
}
static void end(void) {
    for (int i = 0; i < 4; i++) if (g_data[i].cleanup) g_data[i].cleanup(NULL, g_data[i].data, 0);
    memset(g_data, 0, sizeof(g_data));
}

static void expect_unlock(const char *what, const char *want) {
    const char *got = user_to_unlock(H);
    int ok = want ? got && strcmp(got, want) == 0 : got == NULL;
    printf("[%s] lockout, %s: %s\n", ok ? "PASS" : "FAIL", what, got ? got : "nobody");
    if (!ok) g_fail++;
}

static void lockouts(void) {
    const char *argv[] = { "no_hud" };
    expect_unlock("nobody was asked", NULL);
    g_user = "alice";
    (void)pam_sm_authenticate(H, 0, 1, argv);
    g_user = "root";
    expect_unlock("sudo changed the user", "alice");
    g_user = "bob";
    (void)pam_sm_authenticate(H, 0, 1, argv);
    expect_unlock("asked again, for another", "bob");
    struct ff_pam_opts o;
    struct ff_response r;
    parse_opts(1, argv, &o);
    memset(&r, 0, sizeof(r));
    (void)finish_success(H, &o, &r);
    expect_unlock("the face did it", NULL);
    end();
    g_user = "-x";
    (void)pam_sm_authenticate(H, 0, 1, argv);
    expect_unlock("not a user name", NULL);
    end();
}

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
    lockouts();
    return g_fail != 0;
}
