//! Every call into libc and libpam, behind safe functions. The declarations are checked against
//! the C headers by abi_probe.c.
#![allow(unsafe_code)]

use std::ffi::{c_char, c_int, c_long, c_short, c_void, CStr};
use std::io;
use std::marker::PhantomData;
use std::os::fd::{AsFd, AsRawFd, BorrowedFd, FromRawFd, OwnedFd};
use std::os::unix::net::UnixStream;
use std::ptr;

use crate::abi;

/// libpam's `pam_handle_t`.
#[repr(C)]
pub struct RawHandle {
    _private: [u8; 0],
}

type Cleanup = extern "C" fn(*mut RawHandle, *mut c_void, c_int);

mod c {
    use super::*;

    extern "C" {
        pub fn getenv(name: *const c_char) -> *mut c_char;
        pub fn socket(domain: c_int, kind: c_int, protocol: c_int) -> c_int;
        pub fn connect(fd: c_int, addr: *const c_void, len: u32) -> c_int;
        pub fn send(fd: c_int, buf: *const c_void, len: usize, flags: c_int) -> isize;
        pub fn getsockopt(fd: c_int, level: c_int, name: c_int, val: *mut c_void, len: *mut u32) -> c_int;
        pub fn getpwnam_r(
            name: *const c_char,
            pwd: *mut c_void,
            buf: *mut c_char,
            len: usize,
            result: *mut *mut c_void,
        ) -> c_int;
        pub fn poll(fds: *mut c_void, count: usize, timeout_ms: c_int) -> c_int;
        pub fn fork() -> c_int;
        pub fn getppid() -> c_int;
        pub fn execve(path: *const c_char, argv: *const *const c_char, envp: *const *const c_char) -> c_int;
        pub fn _exit(status: c_int) -> !;
        pub fn prctl(option: c_int, ...) -> c_int;
        pub fn setpgid(pid: c_int, group: c_int) -> c_int;
        pub fn open(path: *const c_char, flags: c_int, ...) -> c_int;
        pub fn dup2(from: c_int, to: c_int) -> c_int;
        pub fn close(fd: c_int) -> c_int;
        pub fn kill(pid: c_int, signal: c_int) -> c_int;
        pub fn waitpid(pid: c_int, status: *mut c_int, options: c_int) -> c_int;
        pub fn syscall(number: c_long, ...) -> c_long;
        pub fn syslog(priority: c_int, format: *const c_char, ...);
        pub fn explicit_bzero(buf: *mut c_void, len: usize);
        pub fn strdup(text: *const c_char) -> *mut c_char;
        pub fn free(data: *mut c_void);
        pub fn __xpg_strerror_r(error: c_int, buf: *mut c_char, len: usize) -> c_int;

        pub fn pam_get_user(h: *mut RawHandle, user: *mut *const c_char, prompt: *const c_char) -> c_int;
        pub fn pam_get_item(h: *const RawHandle, item: c_int, val: *mut *const c_void) -> c_int;
        pub fn pam_set_item(h: *mut RawHandle, item: c_int, val: *const c_void) -> c_int;
        pub fn pam_set_data(h: *mut RawHandle, name: *const c_char, data: *mut c_void, cleanup: Cleanup) -> c_int;
        pub fn pam_get_data(h: *const RawHandle, name: *const c_char, data: *mut *const c_void) -> c_int;
    }
}

/// A C string constant, ending in its only 0 byte.
pub const fn cstr(bytes: &'static [u8]) -> &'static CStr {
    match CStr::from_bytes_with_nul(bytes) {
        Ok(s) => s,
        Err(_) => panic!("not a C string"),
    }
}

/// Room for a C struct whose fields are read at the offsets abi_probe.c reports.
#[repr(C, align(16))]
struct Struct<const N: usize>([u8; N]);

// ---- PAM -----------------------------------------------------------------------------------

/// The handle libpam passed to this call, and the module's options.
#[derive(Clone, Copy)]
pub struct Pam<'a> {
    handle: *mut RawHandle,
    _call: PhantomData<&'a RawHandle>,
}

impl<'a> Pam<'a> {
    /// # Safety
    /// `handle` comes from libpam and is used only during the call it was passed to.
    pub unsafe fn new(handle: *mut RawHandle) -> Self {
        Pam { handle, _call: PhantomData }
    }

    /// A text item, if set. libpam owns it and keeps it for this call: nothing here sets an item
    /// other than the password.
    fn text_item(&self, item: c_int) -> Option<&'a CStr> {
        let mut val = ptr::null();
        // SAFETY: a valid handle and out pointer; the items asked for below are C strings.
        unsafe {
            if c::pam_get_item(self.handle, item, &mut val) != abi::PAM_SUCCESS || val.is_null() {
                return None;
            }
            Some(CStr::from_ptr(val.cast()))
        }
    }

    pub fn service(&self) -> Option<&'a CStr> {
        self.text_item(abi::PAM_SERVICE)
    }

    pub fn remote_host(&self) -> Option<&'a CStr> {
        self.text_item(abi::PAM_RHOST)
    }

    pub fn tty(&self) -> Option<&'a CStr> {
        self.text_item(abi::PAM_TTY)
    }

    /// The user if already known; never asks.
    pub fn known_user(&self) -> Option<&'a CStr> {
        self.text_item(abi::PAM_USER)
    }

    /// The user, asking for the name if need be.
    pub fn user(&self) -> Option<&'a CStr> {
        let mut user = ptr::null();
        // SAFETY: a valid handle and out pointer; no prompt means the default one.
        unsafe {
            if c::pam_get_user(self.handle, &mut user, ptr::null()) != abi::PAM_SUCCESS || user.is_null() {
                return None;
            }
            Some(CStr::from_ptr(user))
        }
    }

    /// Hands the password on to later modules; libpam keeps its own copy.
    pub fn set_password(&self, password: &CStr) -> c_int {
        // SAFETY: a valid handle and a C string.
        unsafe { c::pam_set_item(self.handle, abi::PAM_AUTHTOK, password.as_ptr().cast()) }
    }

    /// Leaves a mark on the handle for later calls of this module.
    pub fn set_mark(&self, name: &CStr) {
        extern "C" fn nothing_to_free(_: *mut RawHandle, _: *mut c_void, _: c_int) {}
        static MARK: u8 = 1;
        let mark: *const u8 = &MARK;
        // SAFETY: libpam copies the name and never writes to the data; libpam keeps the module
        // loaded until it has called the cleanup.
        unsafe { c::pam_set_data(self.handle, name.as_ptr(), mark.cast_mut().cast(), nothing_to_free) };
    }

    /// Keeps a copy of `text` on the handle for later calls of this module.
    pub fn remember(&self, name: &CStr, text: &CStr) {
        extern "C" fn cleanup(_: *mut RawHandle, data: *mut c_void, _: c_int) {
            // SAFETY: the copy made below; libpam calls this once for each.
            unsafe { c::free(data) }
        }
        // SAFETY: C strings. The copy belongs to libpam once it has taken it, and to us if not.
        unsafe {
            let copy = c::strdup(text.as_ptr());
            if !copy.is_null() && c::pam_set_data(self.handle, name.as_ptr(), copy.cast(), cleanup) != abi::PAM_SUCCESS {
                c::free(copy.cast());
            }
        }
    }

    /// The text kept under that name; it stays until the name is used again.
    pub fn recall(&self, name: &CStr) -> Option<&'a CStr> {
        let mut data = ptr::null();
        // SAFETY: a valid handle and out pointer; only `remember` uses these names.
        unsafe {
            if c::pam_get_data(self.handle, name.as_ptr(), &mut data) != abi::PAM_SUCCESS || data.is_null() {
                return None;
            }
            Some(CStr::from_ptr(data.cast()))
        }
    }

    pub fn has_mark(&self, name: &CStr) -> bool {
        let mut data = ptr::null();
        // SAFETY: a valid handle and out pointer.
        unsafe { c::pam_get_data(self.handle, name.as_ptr(), &mut data) == abi::PAM_SUCCESS && !data.is_null() }
    }
}

/// The module options as libpam passes them.
///
/// # Safety
/// `argv` is null or points to `argc` pointers, each null or a C string, valid for `'a`.
pub unsafe fn arguments<'a>(argc: c_int, argv: *const *const c_char) -> impl Iterator<Item = &'a CStr> {
    let count = if argv.is_null() { 0 } else { usize::try_from(argc).unwrap_or(0) };
    (0..count).filter_map(move |i| {
        // SAFETY: see above.
        unsafe {
            let arg = *argv.add(i);
            (!arg.is_null()).then(|| CStr::from_ptr(arg))
        }
    })
}

// ---- Process and system --------------------------------------------------------------------

pub fn env_nonempty(name: &CStr) -> bool {
    // SAFETY: a C string; the value is read at once. As in the C module, a host that changes its
    // environment in another thread at this moment is on its own.
    unsafe {
        let val = c::getenv(name.as_ptr());
        !val.is_null() && *val != 0
    }
}

pub fn log(priority: c_int, text: &CStr) {
    const FORMAT: &CStr = cstr(b"pam_fastface: %s\0");
    // SAFETY: the format takes one C string.
    unsafe { c::syslog(abi::LOG_AUTHPRIV | priority, FORMAT.as_ptr(), text.as_ptr()) }
}

/// The system's text for an error, without allocating.
pub fn error_text(error: &io::Error) -> crate::text::Text<128> {
    let mut buf = [0u8; 128];
    // SAFETY: the buffer and its size; the result is a C string or an error.
    unsafe { c::__xpg_strerror_r(error.raw_os_error().unwrap_or(0), buf.as_mut_ptr().cast(), buf.len()) };
    let mut out = crate::text::Text::new();
    out.bytes(crate::text::until_nul(&buf));
    out
}

/// Overwrites with zeros; never optimised away.
pub fn wipe(buf: &mut [u8]) {
    // SAFETY: the slice's own memory.
    unsafe { c::explicit_bzero(buf.as_mut_ptr().cast(), buf.len()) }
}

/// The numeric id of a user. `scratch` holds the entry's text; too little fails the lookup.
pub fn uid_of(user: &CStr, scratch: &mut [u8]) -> Option<u32> {
    let mut entry = Struct([0; abi::PASSWD_LEN]);
    let mut found = ptr::null_mut();
    // SAFETY: room for a struct passwd, a buffer with its size, and an out pointer.
    let rc = unsafe {
        c::getpwnam_r(
            user.as_ptr(),
            entry.0.as_mut_ptr().cast(),
            scratch.as_mut_ptr().cast(),
            scratch.len(),
            &mut found,
        )
    };
    if rc != 0 || found.is_null() {
        return None;
    }
    read_u32(&entry.0, abi::PASSWD_pw_uid_AT)
}

fn read_u32(buf: &[u8], at: usize) -> Option<u32> {
    Some(u32::from_ne_bytes(buf.get(at..at + 4)?.try_into().ok()?))
}

const _: () = assert!(abi::PASSWD_pw_uid_LEN == 4 && abi::UCRED_uid_LEN == 4);

// ---- Sockets -------------------------------------------------------------------------------

pub enum Connection {
    Done,
    Pending,
}

/// A new close-on-exec stream socket.
pub fn unix_socket(nonblocking: bool) -> io::Result<UnixStream> {
    let kind = abi::SOCK_STREAM | abi::SOCK_CLOEXEC | if nonblocking { abi::SOCK_NONBLOCK } else { 0 };
    // SAFETY: no pointers; a new descriptor belongs to nobody else.
    unsafe {
        let fd = c::socket(abi::AF_UNIX, kind, 0);
        if fd < 0 {
            return Err(io::Error::last_os_error());
        }
        Ok(UnixStream::from(OwnedFd::from_raw_fd(fd)))
    }
}

/// The standard library can only connect a blocking socket without a time limit.
pub fn connect(sock: &UnixStream, path: &[u8]) -> io::Result<Connection> {
    const _: () = assert!(abi::SOCKADDR_UN_sun_family_LEN == 2);
    if path.len() >= abi::SOCKADDR_UN_sun_path_LEN {
        return Err(io::ErrorKind::InvalidInput.into());
    }
    let mut addr = Struct([0; abi::SOCKADDR_UN_LEN]);
    let family = (abi::AF_UNIX as u16).to_ne_bytes();
    addr.0[abi::SOCKADDR_UN_sun_family_AT..][..2].copy_from_slice(&family);
    addr.0[abi::SOCKADDR_UN_sun_path_AT..][..path.len()].copy_from_slice(path);
    // SAFETY: a struct sockaddr_un and its size.
    if unsafe { c::connect(sock.as_raw_fd(), addr.0.as_ptr().cast(), abi::SOCKADDR_UN_LEN as u32) } == 0 {
        return Ok(Connection::Done);
    }
    let e = io::Error::last_os_error();
    if e.raw_os_error() == Some(abi::EINPROGRESS) {
        Ok(Connection::Pending)
    } else {
        Err(e)
    }
}

/// Never raises SIGPIPE.
pub fn send(sock: &UnixStream, buf: &[u8]) -> io::Result<usize> {
    // SAFETY: the slice's own memory.
    let n = unsafe { c::send(sock.as_raw_fd(), buf.as_ptr().cast(), buf.len(), abi::MSG_NOSIGNAL) };
    usize::try_from(n).map_err(|_| io::Error::last_os_error())
}

/// The user the process at the other end was when it began to listen.
pub fn peer_uid(sock: &UnixStream) -> Option<u32> {
    let mut cred = Struct([0; abi::UCRED_LEN]);
    let mut len = abi::UCRED_LEN as u32;
    // SAFETY: room for a struct ucred, and its size.
    let rc = unsafe {
        c::getsockopt(
            sock.as_raw_fd(),
            abi::SOL_SOCKET,
            abi::SO_PEERCRED,
            cred.0.as_mut_ptr().cast(),
            &mut len,
        )
    };
    if rc != 0 || len as usize != abi::UCRED_LEN {
        return None;
    }
    read_u32(&cred.0, abi::UCRED_uid_AT)
}

/// struct pollfd. poll() skips an entry without a descriptor.
#[repr(C)]
pub struct PollFd<'a> {
    fd: Option<BorrowedFd<'a>>, // None is -1
    events: c_short,
    revents: c_short,
}

const _: () = assert!(
    std::mem::size_of::<PollFd>() == abi::POLLFD_LEN
        && abi::POLLFD_fd_AT == 0
        && abi::POLLFD_fd_LEN == 4
        && abi::POLLFD_events_AT == 4
        && abi::POLLFD_events_LEN == 2
        && abi::POLLFD_revents_AT == 6
        && abi::POLLFD_revents_LEN == 2
);

impl<'a> PollFd<'a> {
    pub fn new(fd: Option<&'a impl AsFd>, events: c_short) -> Self {
        PollFd { fd: fd.map(AsFd::as_fd), events, revents: 0 }
    }

    /// What happened; 0 is nothing.
    pub fn happened(&self) -> c_short {
        self.revents
    }
}

/// Waits up to `timeout_ms`, or without limit if negative.
pub fn poll(fds: &mut [PollFd], timeout_ms: c_int) -> io::Result<()> {
    // SAFETY: an array of struct pollfd (checked above) and its length.
    if unsafe { c::poll(fds.as_mut_ptr().cast(), fds.len(), timeout_ms) } < 0 {
        return Err(io::Error::last_os_error());
    }
    Ok(())
}

// ---- Children ------------------------------------------------------------------------------

/// Children of this module run with root privileges but would otherwise inherit the environment
/// of whoever invoked sudo/su/pkexec. Never pass that through: variables such as LD_PRELOAD or
/// DBUS_SYSTEM_BUS_ADDRESS would let the caller run code as root or impersonate fprintd.
const CHILD_ENV: [&CStr; 2] = [cstr(b"PATH=/usr/sbin:/usr/bin:/sbin:/bin\0"), cstr(b"LANG=C\0")];

/// Starts a program with /dev/null for its input and output. If `tied`, it leads its own process
/// group and dies with this process.
///
/// The standard library's Command is not used: it reports a program that cannot be started
/// differently, resets the signal mask, and allocates.
pub fn spawn(program: &CStr, args: &[&CStr], tied: bool) -> io::Result<c_int> {
    let mut argv = [ptr::null(); 4];
    assert!(args.len() < argv.len()); // the last one stays null
    for (slot, arg) in argv.iter_mut().zip(args) {
        *slot = arg.as_ptr();
    }
    let envp = [CHILD_ENV[0].as_ptr(), CHILD_ENV[1].as_ptr(), ptr::null()];
    let dev_null = cstr(b"/dev/null\0").as_ptr();
    let parent = std::process::id() as c_int;
    // SAFETY: the host may have other threads, so between fork and exec the child makes only
    // async-signal-safe calls: no allocation, no panic, no destructor. All pointers were
    // prepared above and stay valid.
    unsafe {
        let pid = c::fork();
        if pid < 0 {
            return Err(io::Error::last_os_error());
        }
        if pid == 0 {
            if tied {
                // Otherwise, if e.g. the polkit agent kills its helper, an orphaned
                // fprintd-verify keeps the sensor claimed and swallows the next touch.
                c::prctl(abi::PR_SET_PDEATHSIG, abi::SIGKILL as c_long);
                if c::getppid() != parent {
                    c::_exit(127);
                }
                c::setpgid(0, 0);
            }
            let null = c::open(dev_null, abi::O_RDWR);
            if null >= 0 {
                c::dup2(null, 0);
                c::dup2(null, 1);
                c::dup2(null, 2);
                if null > 2 {
                    c::close(null);
                }
            }
            c::execve(program.as_ptr(), argv.as_ptr(), envp.as_ptr());
            c::_exit(127);
        }
        if tied {
            // Best effort: the group exists before anyone calls kill_group().
            c::setpgid(pid, pid);
        }
        Ok(pid)
    }
}

/// A descriptor that becomes readable when the process ends; none on kernels without it.
pub fn pidfd(pid: c_int) -> Option<OwnedFd> {
    // SAFETY: no pointers; a new descriptor belongs to nobody else.
    unsafe {
        let fd = c::syscall(abi::SYS_pidfd_open, pid as c_long, 0 as c_long);
        (fd >= 0).then(|| OwnedFd::from_raw_fd(fd as c_int))
    }
}

pub fn kill_group(pid: c_int) {
    // SAFETY: no pointers.
    unsafe { c::kill(-pid, abi::SIGKILL) };
}

/// Waits for the child to end. An error means there is no such child, e.g. because the host
/// ignores SIGCHLD.
pub fn wait(pid: c_int) -> io::Result<c_int> {
    loop {
        let mut status = 0;
        // SAFETY: an out pointer.
        if unsafe { c::waitpid(pid, &mut status, 0) } >= 0 {
            return Ok(status);
        }
        let e = io::Error::last_os_error();
        if e.kind() != io::ErrorKind::Interrupted {
            return Err(e);
        }
    }
}

/// None while the child is still running.
pub fn try_wait(pid: c_int) -> Option<io::Result<c_int>> {
    let mut status = 0;
    // SAFETY: an out pointer.
    match unsafe { c::waitpid(pid, &mut status, abi::WNOHANG) } {
        0 => None,
        r if r < 0 => Some(Err(io::Error::last_os_error())),
        _ => Some(Ok(status)),
    }
}
