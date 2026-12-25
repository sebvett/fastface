#ifndef FASTFACE_PROTO_H
#define FASTFACE_PROTO_H

#include <stdint.h>

#define FF_PROTO_MAGIC       0x46415354u /* "FAST" */
#define FF_PROTO_VERSION     1u
#define FF_DEFAULT_SOCKET    "/run/fastface/fastfaced.sock"
#define FF_DEFAULT_STORE_DIR   "/var/lib/fastface/templates"
#define FF_DEFAULT_SECRETS_DIR "/var/lib/fastface/secrets"
#define FF_DAEMON_USER_NAME    "fastface"
#define FF_USER_MAX            64
#define FF_PATH_MAX            256
#define FF_MSG_MAX             128
#define FF_AUTHTOK_MAX         128

enum ff_req_type {
    FF_REQ_STATUS = 1,
    FF_REQ_VERIFY = 2,
    FF_REQ_WARM   = 10, /* a verify is likely soon: have the cameras running. Answered at once; they
                         * stay on while the client stays connected and a face is in view. That
                         * face counts for nothing in the verify. Rate-limited. */
    /* 3 was FF_REQ_ENROLL (capture inside the daemon), replaced by FF_REQ_INSTALL. Do not reuse. */
    FF_REQ_CANCEL = 4,
    FF_REQ_DELETE = 5,
    FF_REQ_CONFIG = 6,
    FF_REQ_RESET  = 7, /* root only: clear biometric lockout after a non-biometric login */
    FF_REQ_INSTALL = 8, /* root only: request is followed by a struct ff_template_store to install
                         * (from fastface setup via fastface-enroll-helper); also reloads calibration */
    FF_REQ_PRESENCE = 9, /* is the owner still there? IR camera only. Never use it to let anyone in:
                          * it is weaker than FF_REQ_VERIFY. Answers: see presence.h */
};

enum ff_resp_status {
    FF_RESP_OK           = 0,
    FF_RESP_NO_MATCH     = 1,
    FF_RESP_SPOOF        = 2,
    FF_RESP_NO_FACE      = 3,
    FF_RESP_NOT_ENROLLED = 4,
    FF_RESP_TIMEOUT      = 5,
    FF_RESP_BUSY         = 6,
    FF_RESP_DENIED       = 7,
    FF_RESP_ERROR        = 8,
    FF_RESP_CANCELLED    = 9,
    FF_RESP_LOCKED_OUT   = 10, /* too many failed matches; password required to re-enable */
    FF_RESP_PROGRESS     = 11, /* interim, not final: the face matched, a further step is pending */
};

/* Request / config flags */
#define FF_FLAG_ALLOW_DARK_IR      (1u << 0)
#define FF_FLAG_RACE_FPRINTD       (1u << 1)
#define FF_FLAG_SSH_BYPASS         (1u << 2)
#define FF_FLAG_DRY_RUN            (1u << 3)
#define FF_FLAG_REQUEST_TOKEN      (1u << 4)
#define FF_FLAG_LOCK_ON_SPOOF      (1u << 5) /* Alpha: lock session on sustained high-confidence spoof */
#define FF_FLAG_LOCK_ON_IMPOSTOR   (1u << 6) /* Experimental: lock session on sustained unknown face (<0.25) */
#define FF_FLAG_GESTURE_CONFIRM    (1u << 7) /* Only verify once the matched user raises a hand beside their face */
#define FF_FLAG_HEAD_TURN          (1u << 8) /* Only verify once the matched user has turned their head */
#define FF_FLAG_FLASH              (1u << 16) /* infrared flash, where the camera has one */
#define FF_FLAG_START_EARLY        (1u << 17) /* FF_REQ_WARM may start the cameras */
#define FF_FLAG_KEEP_AWAKE         (1u << 18) /* on mains power, the USB camera is kept from going to sleep */

/* Response-only flags (returned in ff_response.flags) */
#define FF_RESP_FLAG_LOCK_SESSION  (1u << 31)
/* With FF_RESP_PROGRESS, about the raised hand and not the face step. For display only: */
#define FF_RESP_FLAG_HAND_SEEN     (1u << 30) /* it was seen */
#define FF_RESP_FLAG_HAND_WAIT     (1u << 29) /* not yet: the last request had one just now, so first it must be down */
#define FF_RESP_FLAG_HAND_LOWER    (1u << 28) /* ... and it is still up */
#define FF_RESP_FLAG_HAND_RAISE    (1u << 27) /* it may be raised (again): it was down, or the one seen no longer counts */

struct ff_request {
    uint32_t magic;
    uint16_t version;
    uint16_t type;       /* enum ff_req_type */
    uint32_t flags;      /* FF_FLAG_* */
    uint32_t timeout_ms; /* 0 = daemon default (e.g. 2500) */
    char     user[FF_USER_MAX];
};

struct ff_response {
    uint32_t magic;
    uint16_t version;
    uint16_t status;         /* enum ff_resp_status */
    uint32_t flags;          /* active config flags (FF_FLAG_*) */
    uint32_t enrolled_ir;    /* count of enrolled IR templates for user */
    uint32_t enrolled_rgb;   /* count of enrolled RGB templates for user */
    uint32_t latency_ms;     /* end-to-end duration */
    uint32_t frames_used;    /* frames evaluated */
    float    identity_score; /* best/rolling cosine similarity */
    float    live_score;     /* rolling liveness score [0..1] */
    uint32_t blink_seen;     /* 1 if blink fast-confirm observed */
    uint32_t used_ir_only;   /* 1 if verified via dark IR-only fallback */
    char     ir_path[FF_PATH_MAX];
    char     rgb_path[FF_PATH_MAX];
    char     model_name[64];
    char     message[FF_MSG_MAX];
    char     auth_token[FF_AUTHTOK_MAX]; /* Optional KWallet token; only populated for root + FF_FLAG_REQUEST_TOKEN */
};

#endif /* FASTFACE_PROTO_H */
