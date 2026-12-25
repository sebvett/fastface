//! pam_sm_authenticate and pam_sm_setcred, step by step.

use std::ffi::CStr;
use std::fmt;
use std::time::{Duration, Instant};

use crate::abi;
use crate::daemon::{self, Daemon, Lost};
use crate::finger::{Finger, Outcome};
use crate::hud::Hud;
use crate::options::Options;
use crate::proto::{self, Response};
use crate::sys::{self, cstr, error_text, Pam, PollFd};
use crate::text::{Score, Text};

/// On the PAM handle: the face, not a password, authenticated it.
const FACE_OK: &CStr = cstr(b"pam_fastface_bio_ok\0");
/// On the PAM handle: who was asked to prove who they are. By the time of pam_sm_setcred
/// PAM_USER can be somebody else, as sudo sets it to the user the command will run as.
const ASKED: &CStr = cstr(b"pam_fastface_user\0");

/// What pam_sm_authenticate returns.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Verdict {
    Approved,
    /// Go on with the password.
    Password,
}

fn debug(opts: &Options, write: impl FnOnce(&mut Text<256>)) {
    if opts.debug {
        let mut text = Text::new();
        write(&mut text);
        sys::log(abi::LOG_DEBUG, text.as_cstr());
    }
}

fn debug_fmt(opts: &Options, args: fmt::Arguments) {
    debug(opts, |t| {
        t.fmt(args);
    });
}

#[cfg(feature = "panic-test")]
fn trip(opts: &Options, point: &str) {
    assert!(opts.test_panic != point.as_bytes(), "induced");
}

// ---- Before anything is asked --------------------------------------------------------------

/// Somebody at another computer: the camera here does not see them.
fn is_remote(pam: &Pam, opts: &Options) -> bool {
    if let Some(host) = pam.remote_host().filter(|h| !h.to_bytes().is_empty()) {
        debug(opts, |t| {
            t.bytes(b"bypassing: PAM_RHOST=").bytes(host.to_bytes());
        });
        return true;
    }
    const VARS: [&CStr; 3] = [cstr(b"SSH_CONNECTION\0"), cstr(b"SSH_TTY\0"), cstr(b"SSH_CLIENT\0")];
    if VARS.iter().any(|v| sys::env_nonempty(v)) {
        debug_fmt(opts, format_args!("bypassing: SSH environment detected"));
        return true;
    }
    if let Some(tty) = pam.tty().filter(|t| t.to_bytes().starts_with(b"ssh")) {
        debug(opts, |t| {
            t.bytes(b"bypassing: PAM_TTY=").bytes(tty.to_bytes());
        });
        return true;
    }
    false
}

/// A name the daemon and fprintd-verify can be given: never an option, and it fits a request.
fn is_usable_name(user: &CStr) -> bool {
    let user = user.to_bytes();
    !user.starts_with(b"-") && user.len() < abi::FF_USER_MAX
}

fn wanted_user<'a>(pam: &Pam<'a>, opts: &Options) -> Option<&'a CStr> {
    let Some(user) = pam.user().filter(|u| !u.to_bytes().is_empty()) else {
        debug_fmt(opts, format_args!("failed to get PAM user"));
        return None;
    };
    if !is_usable_name(user) {
        debug_fmt(opts, format_args!("username too long"));
        return None;
    }
    Some(user)
}

fn remember_user(pam: &Pam, user: &CStr) {
    if !user.to_bytes().is_empty() && is_usable_name(user) {
        pam.remember(ASKED, user);
    }
}

fn request_flags(opts: &Options) -> u32 {
    let mut flags = 0;
    for (on, flag) in [
        (!opts.no_ssh_bypass, abi::FF_FLAG_SSH_BYPASS),
        (opts.kwallet_hook, abi::FF_FLAG_REQUEST_TOKEN),
        (opts.hand, abi::FF_FLAG_GESTURE_CONFIRM),
        (opts.turn, abi::FF_FLAG_HEAD_TURN),
    ] {
        if on {
            flags |= flag;
        }
    }
    flags
}

// ---- Steps ---------------------------------------------------------------------------------

/// The steps passed so far. face and hand come from the daemon's answers and finger from
/// fprintd; enter comes from the HUD and is only looked at when that step is configured.
#[derive(Debug, Default, Clone, Copy, PartialEq, Eq)]
struct Passed {
    face: bool,
    hand: bool,
    finger: bool,
    enter: bool,
}

impl Passed {
    /// Every step that hardware proves.
    fn hardware(&self, opts: &Options) -> bool {
        self.face && (!opts.hand || self.hand) && (!opts.finger || self.finger)
    }

    fn all(&self, opts: &Options) -> bool {
        self.hardware(opts) && (!opts.enter || self.enter)
    }
}

/// What the missing steps can still come from.
#[derive(Debug, Clone, Copy)]
struct Sources {
    daemon: bool,
    finger: bool,
    hud: bool,
}

/// Why it can no longer succeed, as the HUD words it; None while it can.
fn dead_end(opts: &Options, passed: &Passed, from: Sources) -> Option<&'static str> {
    if opts.enter && !passed.enter && !from.hud {
        return Some("nohud");
    }
    if passed.hardware(opts) {
        return None;
    }
    if opts.finger && !passed.finger && !from.finger {
        return Some("nofinger");
    }
    let daemon_done = passed.face && (!opts.hand || passed.hand);
    (!daemon_done && !from.daemon).then_some("error")
}

fn fail_reason(opts: &Options, status: u16, face_passed: bool) -> &'static str {
    match status {
        abi::FF_RESP_NO_MATCH => "nomatch",
        abi::FF_RESP_SPOOF => "spoof",
        abi::FF_RESP_NO_FACE => "noface",
        abi::FF_RESP_LOCKED_OUT => "locked",
        abi::FF_RESP_NOT_ENROLLED => "notenrolled",
        abi::FF_RESP_TIMEOUT if opts.hand && face_passed => "nohand",
        abi::FF_RESP_TIMEOUT => "timeout",
        _ => "error",
    }
}

fn whole_ms(d: Duration) -> i32 {
    i32::try_from(d.as_millis()).unwrap_or(i32::MAX)
}

/// How long to wait for the next event, in ms: until the deadline (none once only Enter is
/// missing), the next look at a fprintd-verify that cannot be waited for, or its restart.
fn wait_ms(left: Option<Duration>, poll_finger: bool, retry_in: Option<Duration>) -> i32 {
    let mut wait = left.map(whole_ms);
    if poll_finger {
        wait = wait.map(|w| w.min(50));
    }
    if let Some(retry) = retry_in {
        let retry = whole_ms(retry).max(1);
        wait = Some(wait.map_or(retry, |w| w.min(retry)));
    }
    wait.unwrap_or(-1)
}

/// What poll() reported for each source; 0 is nothing.
#[derive(Default)]
struct Happened {
    daemon: i16,
    finger: i16,
    hud: i16,
}

/// One request for approval. Dropping it closes the connections, ends fprintd-verify and wipes
/// the answer, also after a panic.
struct Attempt<'a> {
    opts: &'a Options<'a>,
    user: &'a CStr,
    hud: Hud,
    daemon: Daemon,
    finger: Finger,
    passed: Passed,
    cancelled: bool,
    /// The first cause of failure is the one shown.
    reason: Option<&'static str>,
    face_shown: bool,
    hand_shown: bool,
    deadline: Instant,
}

impl<'a> Attempt<'a> {
    /// Starts the camera check and the fingerprint reader, in that order.
    fn start(opts: &'a Options<'a>, user: &'a CStr, hud: Hud) -> Self {
        let request = proto::request(abi::FF_REQ_VERIFY, request_flags(opts), opts.timeout_ms as u32, user);
        let (daemon, connected) = Daemon::connect(opts.socket, request);
        if let Err(e) = connected {
            debug(opts, |t| {
                t.bytes(b"cannot connect to ").bytes(opts.socket).bytes(b": ").bytes(error_text(&e).as_bytes());
            });
        }
        let mut finger = Finger::default();
        if opts.finger {
            match finger.start(user) {
                Ok((pid, pidfd)) => {
                    use std::os::fd::AsRawFd;
                    let fd = pidfd.map_or(-1, |f| f.as_raw_fd());
                    debug_fmt(opts, format_args!("fprintd-verify pid={pid} pidfd={fd}"));
                }
                Err(e) => debug(opts, |t| {
                    t.bytes(b"failed to fork fprintd-verify: ").bytes(error_text(&e).as_bytes());
                }),
            }
        }
        Attempt {
            opts,
            user,
            hud,
            daemon,
            finger,
            passed: Passed::default(),
            cancelled: false,
            reason: None,
            face_shown: false,
            hand_shown: false,
            deadline: Instant::now() + Duration::from_millis(opts.timeout_ms as u64 + 500),
        }
    }

    fn fail(&mut self, reason: &'static str) {
        self.reason.get_or_insert(reason);
    }

    fn debug(&self, args: fmt::Arguments) {
        debug_fmt(self.opts, args);
    }

    /// Runs until every selected step has passed, or one no longer can.
    fn run(&mut self, resp: &mut Response) -> Verdict {
        loop {
            if self.passed.all(self.opts) {
                self.stop_hardware();
                self.hud.say(format_args!("DONE ok"));
                self.hud.close();
                return Verdict::Approved;
            }
            let hardware_done = self.passed.hardware(self.opts);
            if hardware_done {
                self.stop_hardware(); // only Enter is missing: camera and sensor off early
            }
            self.restart_finger();
            if self.cancelled {
                break;
            }
            let from = Sources {
                daemon: self.daemon.is_open(),
                finger: self.finger.is_pending(),
                hud: self.hud.is_open(),
            };
            if let Some(reason) = dead_end(self.opts, &self.passed, from) {
                self.fail(reason);
                break;
            }

            let now = Instant::now();
            let left = (!hardware_done).then(|| self.deadline.saturating_duration_since(now));
            if left == Some(Duration::ZERO) {
                self.debug(format_args!("authentication deadline reached"));
                self.fail("timeout");
                break;
            }
            let wait = wait_ms(left, self.finger.needs_polling(), self.finger.retry_in(now));
            let happened = match self.wait(wait) {
                Ok(h) => h,
                Err(e) if e.kind() == std::io::ErrorKind::Interrupted => continue,
                Err(e) => {
                    debug(self.opts, |t| {
                        t.bytes(b"poll error: ").bytes(error_text(&e).as_bytes());
                    });
                    break;
                }
            };
            self.on_hud(happened.hud);
            if self.cancelled {
                continue;
            }
            self.on_daemon(happened.daemon, resp);
            #[cfg(feature = "panic-test")]
            if self.passed.face {
                trip(self.opts, "loop");
            }
            self.on_finger(happened.finger);
        }
        self.stop_hardware();
        if self.cancelled {
            self.hud.say(format_args!("DONE cancel"));
        } else {
            self.hud.say(format_args!("DONE fail {}", self.reason.unwrap_or("error")));
        }
        self.hud.close();
        Verdict::Password
    }

    fn stop_hardware(&mut self) {
        self.daemon.close();
        self.finger.stop();
    }

    fn wait(&self, timeout_ms: i32) -> std::io::Result<Happened> {
        let mut fds = [
            PollFd::new(self.daemon.socket(), self.daemon.events()),
            PollFd::new(self.finger.pidfd(), abi::POLLIN),
            PollFd::new(self.hud.socket(), abi::POLLIN),
        ];
        sys::poll(&mut fds, timeout_ms)?;
        let [daemon, finger, hud] = fds.map(|f| f.happened());
        Ok(Happened { daemon, finger, hud })
    }

    /// Esc cancels; Enter only counts when that step is configured.
    fn on_hud(&mut self, happened: i16) {
        if happened == 0 {
            return;
        }
        let answer = self.hud.read(happened);
        if answer.cancel {
            self.cancelled = true;
        }
        if answer.enter && self.opts.enter && !self.passed.enter {
            self.passed.enter = true;
            self.debug(format_args!("Enter step confirmed via HUD"));
        }
        if !self.hud.is_open() && self.opts.enter && !self.passed.enter {
            self.cancelled = true;
        }
    }

    fn on_daemon(&mut self, happened: i16, resp: &mut Response) {
        if happened == 0 {
            return;
        }
        match self.daemon.advance(happened) {
            Ok(()) => {}
            Err(Lost::Connect(error)) => self.debug(format_args!("async connect failed: {error}")),
            Err(Lost::Write(e)) => debug(self.opts, |t| {
                t.bytes(b"socket write failed: ").bytes(error_text(&e).as_bytes());
            }),
        }
        // It may send progress messages (face recognised) before the final answer, so keep
        // reading whole answers until a final one arrives.
        while self.daemon.receive(happened, resp) {
            let trusted = self.daemon.peer_is_trusted();
            if !trusted {
                self.debug(format_args!("ignoring response from untrusted socket peer"));
            }
            let valid = trusted && resp.is_ours();
            if valid && resp.status() == abi::FF_RESP_PROGRESS {
                self.on_progress(resp);
            } else {
                self.daemon.close();
                self.on_answer(valid, resp);
            }
        }
    }

    fn on_progress(&mut self, resp: &Response) {
        // Whether the hand may be raised yet: for display only.
        let hints = [
            (abi::FF_RESP_FLAG_HAND_WAIT, "wait"),
            (abi::FF_RESP_FLAG_HAND_LOWER, "lower"),
            (abi::FF_RESP_FLAG_HAND_RAISE, "raise"),
        ];
        if let Some((_, hint)) = hints.iter().find(|(flag, _)| resp.has_flag(*flag)) {
            if self.opts.hand {
                self.hud.say(format_args!("HINT {hint}"));
                if *hint == "raise" {
                    self.hand_shown = false; // one shown before no longer counts
                }
            }
            return;
        }
        if resp.has_flag(abi::FF_RESP_FLAG_HAND_SEEN) {
            // Shown as done; it only counts with the daemon's final answer.
            if self.opts.hand {
                self.show_hand();
            }
        } else if !self.passed.face {
            self.passed.face = true;
            self.show_face();
            self.debug(format_args!("face recognised; waiting for next step"));
        }
    }

    fn on_answer(&mut self, valid: bool, resp: &Response) {
        let status = if valid { resp.status() } else { abi::FF_RESP_ERROR };
        if status == abi::FF_RESP_OK {
            self.debug(format_args!(
                "face verified ({}ms sim={} live={})",
                resp.latency_ms(),
                Score(resp.identity_score()),
                Score(resp.live_score())
            ));
            self.passed.face = true;
            self.show_face();
            if self.opts.hand {
                self.passed.hand = true;
                self.show_hand();
            }
            return;
        }
        debug(self.opts, |t| {
            t.fmt(format_args!("face verification failed status={status} msg=")).bytes(resp.message());
        });
        self.fail(fail_reason(self.opts, status, self.passed.face));
        let lock_on = [abi::FF_RESP_SPOOF, abi::FF_RESP_NO_MATCH];
        if valid && resp.has_flag(abi::FF_RESP_FLAG_LOCK_SESSION) && lock_on.contains(&status) {
            self.debug(format_args!("daemon requested session lock (status={status})"));
            lock_session(self.opts);
        }
    }

    fn show_face(&mut self) {
        if !std::mem::replace(&mut self.face_shown, true) {
            self.hud.say(format_args!("STEP face"));
        }
    }

    fn show_hand(&mut self) {
        if !std::mem::replace(&mut self.hand_shown, true) {
            self.hud.say(format_args!("STEP hand"));
        }
    }

    fn on_finger(&mut self, happened: i16) {
        let ended = happened & (abi::POLLIN | abi::POLLHUP | abi::POLLERR) != 0;
        if !ended && !self.finger.needs_polling() {
            return;
        }
        match self.finger.check(self.deadline) {
            Outcome::StillRunning => {}
            Outcome::Matched => {
                self.debug(format_args!("fingerprint matched"));
                self.passed.finger = true;
                self.hud.say(format_args!("STEP finger"));
            }
            Outcome::Retrying { quick, retry } => {
                let why = if quick { "claim race" } else { "no match" };
                self.debug(format_args!("fprintd-verify ended without match ({why}); retry {retry}"));
            }
            Outcome::Failed => {
                self.debug(format_args!("fprintd-verify exited without match"));
                self.lose_finger();
            }
        }
    }

    fn restart_finger(&mut self) {
        if !self.finger.retry_is_due(Instant::now()) {
            return;
        }
        if self.finger.start(self.user).is_ok() {
            self.debug(format_args!("fprintd-verify restarted (attempt {})", self.finger.retries() + 1));
        } else {
            self.lose_finger();
        }
    }

    fn lose_finger(&mut self) {
        self.hud.say(format_args!("LOST finger"));
        self.fail("nofinger");
    }
}

/// Only locks to the password screen; never disables password login. With no session named,
/// loginctl locks the caller's own, which it finds from our cgroup, so whoever invoked us cannot
/// redirect it.
fn lock_session(opts: &Options) {
    const PROGRAM: &CStr = cstr(b"/usr/bin/loginctl\0");
    match sys::spawn(PROGRAM, &[cstr(b"loginctl\0"), cstr(b"lock-session\0")], false) {
        Ok(pid) => {
            let status = sys::wait(pid).unwrap_or(0);
            debug_fmt(opts, format_args!("lock_session executed (status={status})"));
        }
        Err(e) => debug(opts, |t| {
            t.bytes(b"lock_session fork failed: ").bytes(error_text(&e).as_bytes());
        }),
    }
}

/// Passes on the wallet token, if asked for and sent.
fn unlock_wallet(pam: &Pam, opts: &Options, resp: &mut Response) {
    if !opts.kwallet_hook {
        return;
    }
    match resp.token() {
        Some(token) => {
            let rc = pam.set_password(token);
            debug_fmt(opts, format_args!("kwallet_hook applied PAM_AUTHTOK (rc={rc})"));
        }
        None => debug_fmt(opts, format_args!("kwallet_hook enabled (no sealed token returned)")),
    }
}

pub fn authenticate(pam: &Pam, mut opts: Options) -> Verdict {
    #[cfg(feature = "panic-test")]
    trip(&opts, "auth");
    let known = pam.known_user();
    if let Some(user) = known {
        remember_user(pam, user);
    }
    if !opts.no_ssh_bypass && is_remote(pam, &opts) {
        return Verdict::Password;
    }
    let Some(user) = wanted_user(pam, &opts) else {
        return Verdict::Password;
    };
    if known.is_none() {
        remember_user(pam, user);
    }
    if opts.invalid {
        debug_fmt(&opts, format_args!("factors= names no known step; falling back to password"));
        return Verdict::Password;
    }
    if opts.turn {
        opts.timeout_ms = opts.timeout_ms.max(abi::FF_ENH_MIN_TIMEOUT_MS); // longer than a glance
    }

    let service = pam.service().map(CStr::to_bytes).filter(|s| !s.is_empty()).unwrap_or(b"auth");
    let hud = if opts.no_hud { Hud::absent() } else { Hud::open(user) };
    if opts.enter && !hud.is_open() {
        let why = "Enter step required but fastface-hud unavailable; falling back to password";
        debug_fmt(&opts, format_args!("{why}"));
        return Verdict::Password;
    }
    hud.announce(&opts, service);

    let mut resp = Response::new(); // stays here: see Response
    let verdict = Attempt::start(&opts, user, hud).run(&mut resp);
    if verdict == Verdict::Approved {
        pam.set_mark(FACE_OK);
        unlock_wallet(pam, &opts, &mut resp);
    }
    verdict
}

/// Called only after the whole auth stack succeeded. If that success did not come from us
/// (password, or fingerprint via another module), a human just proved who they are: clear any
/// biometric lockout for that user. If the service asked nobody, e.g. sudo with NOPASSWD, nobody
/// proved anything.
pub fn credentials_set(pam: &Pam, flags: i32, opts: &Options) {
    let actions = abi::PAM_ESTABLISH_CRED | abi::PAM_REINITIALIZE_CRED | abi::PAM_REFRESH_CRED;
    if flags & actions == 0 || pam.has_mark(FACE_OK) {
        return;
    }
    #[cfg(feature = "panic-test")]
    trip(opts, "setcred");
    let Some(user) = pam.recall(ASKED) else {
        return;
    };
    let request = proto::request(abi::FF_REQ_RESET, 0, 0, user);
    let mut resp = Response::new();
    if daemon::ask(opts.socket, &request, &mut resp).is_ok() {
        let status = resp.status();
        debug_fmt(opts, format_args!("cleared biometric lockout after non-biometric auth (status={status})"));
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::ffi::CString;

    fn opts(line: &str, check: impl Fn(&Options)) {
        let args: Vec<CString> = line.split(' ').map(|a| CString::new(a).unwrap()).collect();
        check(&Options::parse(args.iter().map(|a| a.as_c_str())));
    }

    #[test]
    fn every_selected_step_is_required() {
        for bits in 0..16 {
            let on = |b: i32| bits & b != 0;
            let passed = Passed { face: on(1), hand: on(2), finger: on(4), enter: on(8) };
            opts("no_hud", |o| assert_eq!(passed.all(o), on(1)));
            opts("factors=turn", |o| assert_eq!(passed.all(o), on(1)));
            opts("factors=hand", |o| assert_eq!(passed.all(o), on(1) && on(2)));
            opts("factors=finger", |o| assert_eq!(passed.all(o), on(1) && on(4)));
            opts("factors=enter", |o| assert_eq!(passed.all(o), on(1) && on(8)));
            opts("factors=finger,hand,enter", |o| assert_eq!(passed.all(o), bits == 15));
        }
    }

    #[test]
    fn dead_ends() {
        let none = Sources { daemon: false, finger: false, hud: false };
        let start = Passed::default();
        let face = Passed { face: true, ..start };
        opts("factors=face", |o| {
            assert_eq!(dead_end(o, &start, none), Some("error"));
            assert_eq!(dead_end(o, &start, Sources { daemon: true, ..none }), None);
        });
        opts("factors=hand", |o| assert_eq!(dead_end(o, &face, none), Some("error")));
        opts("factors=finger", |o| {
            assert_eq!(dead_end(o, &start, Sources { daemon: true, ..none }), Some("nofinger"));
            assert_eq!(dead_end(o, &start, Sources { finger: true, ..none }), Some("error"));
            assert_eq!(dead_end(o, &face, Sources { finger: true, ..none }), None);
        });
        opts("factors=enter", |o| {
            assert_eq!(dead_end(o, &face, none), Some("nohud"));
            assert_eq!(dead_end(o, &face, Sources { hud: true, ..none }), None);
        });
    }

    #[test]
    fn waits() {
        let ms = Duration::from_millis;
        assert_eq!(wait_ms(Some(ms(3000)), false, None), 3000);
        assert_eq!(wait_ms(Some(ms(3000)), true, None), 50);
        assert_eq!(wait_ms(Some(ms(3000)), false, Some(ms(700))), 700);
        assert_eq!(wait_ms(Some(ms(3000)), false, Some(ms(0))), 1);
        assert_eq!(wait_ms(None, false, None), -1);
    }

    #[test]
    fn reasons_and_flags() {
        opts("factors=hand,turn kwallet_hook", |o| {
            assert_eq!(fail_reason(o, abi::FF_RESP_TIMEOUT, true), "nohand");
            assert_eq!(fail_reason(o, abi::FF_RESP_TIMEOUT, false), "timeout");
            assert_eq!(request_flags(o), 0b1_1001_0100);
        });
        opts("no_ssh_bypass", |o| {
            assert_eq!(fail_reason(o, abi::FF_RESP_TIMEOUT, true), "timeout");
            assert_eq!(fail_reason(o, 77, false), "error");
            assert_eq!(request_flags(o), 0);
        });
    }

    #[test]
    fn names() {
        let ok = |n: &str| is_usable_name(&CString::new(n).unwrap());
        assert!(ok("ann") && ok(&"x".repeat(63)));
        assert!(!ok("-ann") && !ok(&"x".repeat(64)));
    }
}
