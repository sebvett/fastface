#ifndef FASTFACE_TPM_SEAL_H
#define FASTFACE_TPM_SEAL_H

#include "face_pipe.h"
#include <stddef.h>

/* Returns 1 if /dev/tpmrm0 and /usr/bin/systemd-creds are available, else 0. */
int ff_tpm_available(void);

/* Seal `in[0..in_len)` with TPM 2.0 via systemd-creds encrypt --with-key=tpm2.
 * Writes atomically to `out_path` with mode 0600. Zero shell interpolation. */
int ff_tpm_seal_buf(const void *in, size_t in_len, const char *cred_name,
                    const char *out_path);

/* Unseal `in_path` via systemd-creds decrypt into `out[0..out_cap)`.
 * Sets `*out_len` on success. Caller must wipe `out` with explicit_bzero(). */
int ff_tpm_unseal_buf(const char *in_path, const char *cred_name,
                      void *out, size_t out_cap, size_t *out_len);

/* Load user template from `<store_dir>/<user>.fftpl.cred` (TPM-sealed) if present,
 * otherwise fall back to `<store_dir>/<user>.fftpl`. Returns 0 on success. */
int ff_templates_load_any(const char *store_dir, const char *user,
                          struct ff_template_store *st);

/* Save user template sealed with TPM 2.0 if `use_tpm != 0` and TPM is available
 * (removing stale plaintext file on success), else save 0600 plaintext. */
int ff_templates_save_sealed(const char *store_dir, const char *user,
                             const struct ff_template_store *st, int use_tpm);

#endif /* FASTFACE_TPM_SEAL_H */
