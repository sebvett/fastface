/* login <service> <user> <password>: a PAM login with the real libpam. Prints every message and
 * what the calls returned. */
#include <security/pam_appl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int talk(int n, const struct pam_message **msg, struct pam_response **resp, void *password) {
    *resp = calloc((size_t)n, sizeof(**resp));
    for (int i = 0; i < n; i++) {
        printf("[%d:%s]", msg[i]->msg_style, msg[i]->msg);
        if (msg[i]->msg_style == PAM_PROMPT_ECHO_OFF) (*resp)[i].resp = strdup(password);
    }
    return PAM_SUCCESS;
}

int main(int argc, char **argv) {
    if (argc != 4) return 2;
    struct pam_conv conv = { talk, argv[3] };
    pam_handle_t *h;
    if (pam_start(argv[1], argv[2], &conv, &h) != PAM_SUCCESS) return 2;
    int rc = pam_authenticate(h, 0);
    printf("auth=%d", rc);
    if (rc == PAM_SUCCESS) printf(" cred=%d", pam_setcred(h, PAM_ESTABLISH_CRED));
    printf(" end=%d\n", pam_end(h, rc));
    return 0;
}
