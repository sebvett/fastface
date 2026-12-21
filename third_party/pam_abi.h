#ifndef FASTFACE_PAM_ABI_H
#define FASTFACE_PAM_ABI_H

/*
 * Minimal Linux-PAM C ABI declarations used when <security/pam_modules.h>
 * is not installed on the build host (e.g. libpam runtime present without
 * pam-devel headers). Matches the Linux-PAM 1.x ABI.
 */

#ifdef __cplusplus
extern "C" {
#endif

typedef struct pam_handle pam_handle_t;

/* Return status codes */
#define PAM_SUCCESS           0
#define PAM_SERVICE_ERR       3
#define PAM_AUTH_ERR          7
#define PAM_CRED_INSUFFICIENT 8
#define PAM_AUTHINFO_UNAVAIL  9
#define PAM_USER_UNKNOWN      10
#define PAM_MAXTRIES          11
#define PAM_IGNORE            25

/* Module flags */
#define PAM_SILENT            0x8000

/* Item types */
#define PAM_SERVICE           1
#define PAM_USER              2
#define PAM_TTY               3
#define PAM_RHOST             4
#define PAM_CONV              5
#define PAM_AUTHTOK           6

/* Core PAM library functions resolved at runtime from libpam.so.0 */
int pam_get_user(pam_handle_t *pamh, const char **user, const char *prompt);
int pam_get_item(const pam_handle_t *pamh, int item_type, const void **item);
int pam_set_item(pam_handle_t *pamh, int item_type, const void *item);

/* Service module entry points exported by pam_fastface.so */
int pam_sm_authenticate(pam_handle_t *pamh, int flags, int argc, const char **argv);
int pam_sm_setcred(pam_handle_t *pamh, int flags, int argc, const char **argv);

#ifdef __cplusplus
}
#endif

#endif /* FASTFACE_PAM_ABI_H */
