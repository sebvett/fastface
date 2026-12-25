//! pam_fastface.so in Rust: a port of src/pam_fastface.c, loaded into sudo, polkit and the lock
//! screen. Whatever goes wrong in here, the password must keep working: every exported function
//! catches panics and answers as the C module does on failure.
//!
//! Memory: the normal path does not allocate, since running out of memory would end the host.
//! Threads: none.

#![deny(unsafe_code)]
#![deny(unsafe_op_in_unsafe_fn)]

#[cfg(not(panic = "unwind"))]
compile_error!("a panic would end sudo: build with panic=unwind");

mod auth;
mod daemon;
mod finger;
mod hud;
mod options;
mod proto;
mod sys;
mod text;

/// Constants and layouts from the C headers, printed by abi_probe.c.
#[allow(non_upper_case_globals, dead_code)]
mod abi {
    include!(concat!(env!("OUT_DIR"), "/abi.rs"));
}

use std::ffi::{c_char, c_int};
use std::panic::{catch_unwind, set_hook, AssertUnwindSafe, Location};
use std::sync::Once;

use options::Options;
use sys::{Pam, RawHandle};

/// Runs `body`; after a panic the answer is `failed`.
fn guard(failed: c_int, body: impl FnOnce() -> c_int) -> c_int {
    static HOOK: Once = Once::new();
    let result = catch_unwind(AssertUnwindSafe(|| {
        // The default hook writes to the host's stderr, and looks at the invoking user's
        // RUST_BACKTRACE. This one is for this module alone; other Rust code has its own.
        HOOK.call_once(|| set_hook(Box::new(|info| log_panic(info.location()))));
        body()
    }));
    result.unwrap_or_else(|payload| {
        std::mem::forget(payload); // dropping it could panic again
        failed
    })
}

/// Where it happened, to the log; the message could hold anything.
fn log_panic(at: Option<&Location>) {
    let mut text: text::Text<256> = text::Text::new();
    text.fmt(format_args!("internal error, using the password"));
    if let Some(at) = at {
        text.fmt(format_args!(" ({}:{})", at.file(), at.line()));
    }
    sys::log(abi::LOG_ERR, text.as_cstr());
}

/// # Safety
/// Called by libpam, with its handle and the module's options.
#[allow(unsafe_code)]
#[no_mangle]
pub unsafe extern "C" fn pam_sm_authenticate(
    handle: *mut RawHandle,
    _flags: c_int,
    argc: c_int,
    argv: *const *const c_char,
) -> c_int {
    guard(abi::PAM_IGNORE, || {
        // SAFETY: as promised by the caller.
        let (pam, args) = unsafe { (Pam::new(handle), sys::arguments(argc, argv)) };
        match auth::authenticate(&pam, Options::parse(args)) {
            auth::Verdict::Approved => abi::PAM_SUCCESS,
            auth::Verdict::Password => abi::PAM_IGNORE,
        }
    })
}

/// # Safety
/// Called by libpam, with its handle and the module's options.
#[allow(unsafe_code)]
#[no_mangle]
pub unsafe extern "C" fn pam_sm_setcred(
    handle: *mut RawHandle,
    flags: c_int,
    argc: c_int,
    argv: *const *const c_char,
) -> c_int {
    guard(abi::PAM_SUCCESS, || {
        // SAFETY: as promised by the caller.
        let (pam, args) = unsafe { (Pam::new(handle), sys::arguments(argc, argv)) };
        auth::credentials_set(&pam, flags, &Options::parse(args));
        abi::PAM_SUCCESS
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_panic_becomes_the_failure_code() {
        assert_eq!(guard(25, || 0), 0);
        assert_eq!(guard(25, || panic!("no")), 25);
        assert_eq!(guard(0, || [0][std::hint::black_box(1)]), 0);
        assert_eq!(guard(25, || i32::MAX + std::hint::black_box(1)), 25);
    }
}
