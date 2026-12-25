//! Messages to and from fastfaced (src/proto.h), read and written at the offsets the C
//! compiler gives for them.

use std::ffi::CStr;

use crate::abi::*;
use crate::sys;
use crate::text::until_nul;

// The sizes the code below assumes.
const _: () = assert!(
    REQ_magic_LEN == 4 && REQ_version_LEN == 2 && REQ_type_LEN == 2 && REQ_flags_LEN == 4 && REQ_timeout_ms_LEN == 4
);
const _: () = assert!(REQ_user_LEN == FF_USER_MAX);
const _: () = assert!(
    RESP_magic_LEN == 4
        && RESP_version_LEN == 2
        && RESP_status_LEN == 2
        && RESP_flags_LEN == 4
        && RESP_latency_ms_LEN == 4
        && RESP_identity_score_LEN == 4
        && RESP_live_score_LEN == 4
);
// The layout of protocol version 1. A daemon of another build may be running, so a change here
// needs a new FF_PROTO_VERSION, not only a rebuild.
const _: () = assert!(FF_PROTO_VERSION == 1);
const _: () = assert!(REQ_LEN == 80 && REQ_version_AT == 4 && REQ_type_AT == 6 && REQ_flags_AT == 8);
const _: () = assert!(REQ_magic_AT == 0 && REQ_timeout_ms_AT == 12 && REQ_user_AT == 16);
const _: () = assert!(RESP_LEN == 876 && RESP_magic_AT == 0 && RESP_version_AT == 4 && RESP_status_AT == 6);
const _: () = assert!(RESP_flags_AT == 8 && RESP_latency_ms_AT == 20 && RESP_identity_score_AT == 28);
const _: () = assert!(RESP_live_score_AT == 32 && RESP_message_AT == 620 && RESP_auth_token_AT == 748);
const _: () = assert!(RESP_message_LEN == 128 && RESP_auth_token_LEN == 128);

fn put(buf: &mut [u8], at: usize, val: &[u8]) {
    buf[at..at + val.len()].copy_from_slice(val);
}

fn get<const N: usize>(buf: &[u8], at: usize) -> [u8; N] {
    let mut out = [0; N];
    out.copy_from_slice(&buf[at..at + N]);
    out
}

/// `user` must be shorter than FF_USER_MAX.
pub fn request(kind: u16, flags: u32, timeout_ms: u32, user: &CStr) -> [u8; REQ_LEN] {
    let mut buf = [0; REQ_LEN];
    put(&mut buf, REQ_magic_AT, &FF_PROTO_MAGIC.to_ne_bytes());
    put(&mut buf, REQ_version_AT, &FF_PROTO_VERSION.to_ne_bytes());
    put(&mut buf, REQ_type_AT, &kind.to_ne_bytes());
    put(&mut buf, REQ_flags_AT, &flags.to_ne_bytes());
    put(&mut buf, REQ_timeout_ms_AT, &timeout_ms.to_ne_bytes());
    let user = user.to_bytes();
    assert!(user.len() < REQ_user_LEN);
    put(&mut buf, REQ_user_AT, user);
    buf
}

/// The latest answer. It may hold the wallet token, so it is wiped when dropped. Moving it would
/// leave a copy behind: keep it where it was made and pass it by reference.
pub struct Response {
    buf: [u8; RESP_LEN],
}

impl Response {
    pub fn new() -> Self {
        Response { buf: [0; RESP_LEN] }
    }

    pub fn buf(&mut self) -> &mut [u8; RESP_LEN] {
        &mut self.buf
    }

    pub fn is_ours(&self) -> bool {
        u32::from_ne_bytes(get(&self.buf, RESP_magic_AT)) == FF_PROTO_MAGIC
            && u16::from_ne_bytes(get(&self.buf, RESP_version_AT)) == FF_PROTO_VERSION
    }

    pub fn status(&self) -> u16 {
        u16::from_ne_bytes(get(&self.buf, RESP_status_AT))
    }

    pub fn has_flag(&self, flag: u32) -> bool {
        u32::from_ne_bytes(get(&self.buf, RESP_flags_AT)) & flag != 0
    }

    pub fn latency_ms(&self) -> u32 {
        u32::from_ne_bytes(get(&self.buf, RESP_latency_ms_AT))
    }

    pub fn identity_score(&self) -> f32 {
        f32::from_ne_bytes(get(&self.buf, RESP_identity_score_AT))
    }

    pub fn live_score(&self) -> f32 {
        f32::from_ne_bytes(get(&self.buf, RESP_live_score_AT))
    }

    /// Never past the field: the token comes right after it.
    pub fn message(&self) -> &[u8] {
        until_nul(&self.buf[RESP_message_AT..RESP_message_AT + RESP_message_LEN])
    }

    /// The wallet token, if the daemon sent one.
    pub fn token(&mut self) -> Option<&CStr> {
        let field = &mut self.buf[RESP_auth_token_AT..RESP_auth_token_AT + RESP_auth_token_LEN];
        field[RESP_auth_token_LEN - 1] = 0;
        CStr::from_bytes_until_nul(field).ok().filter(|t| !t.to_bytes().is_empty())
    }

    pub fn wipe(&mut self) {
        sys::wipe(&mut self.buf);
    }
}

impl Drop for Response {
    fn drop(&mut self) {
        self.wipe();
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn request_bytes() {
        let user = CStr::from_bytes_with_nul(b"ann\0").unwrap();
        let r = request(FF_REQ_VERIFY, FF_FLAG_HEAD_TURN, 2500, user);
        assert_eq!(r[..4], *b"TSAF"); // "FAST", least significant byte first
        assert_eq!(r[4..16], [1, 0, 2, 0, 0, 1, 0, 0, 0xc4, 9, 0, 0]);
        assert_eq!(&r[16..20], b"ann\0");
        assert!(r[20..].iter().all(|&b| b == 0));
    }

    #[test]
    fn unterminated_message_and_token() {
        let mut r = Response::new();
        r.buf().fill(b'x');
        assert!(!r.is_ours());
        assert_eq!(r.message().len(), 128);
        assert_eq!(r.token().unwrap().to_bytes().len(), 127);
        r.wipe();
        assert!(r.buf().iter().all(|&b| b == 0));
        assert!(r.token().is_none());
    }
}
