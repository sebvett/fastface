//! The fingerprint step: fprintd-verify, run as root, reads the sensor.

use std::ffi::CStr;
use std::io;
use std::os::fd::OwnedFd;
use std::os::unix::process::ExitStatusExt;
use std::process::ExitStatus;
use std::time::{Duration, Instant};

use crate::sys::{self, cstr};

const PROGRAM: &CStr = cstr(b"/usr/bin/fprintd-verify\0");
const MAX_RETRIES: u32 = 3;
/// No retry with less than this left.
const RETRY_MARGIN: Duration = Duration::from_millis(1000);

struct Running {
    pid: i32,
    pidfd: Option<OwnedFd>,
    since: Instant,
}

/// Ending the step, also by a panic, ends the program too: it would keep the sensor claimed.
#[derive(Default)]
pub struct Finger {
    running: Option<Running>,
    retry_at: Option<Instant>,
    retries: u32,
}

#[derive(Debug, PartialEq, Eq)]
pub enum Outcome {
    StillRunning,
    Matched,
    Retrying { quick: bool, retry: u32 },
    Failed,
}

impl Finger {
    /// Returns the process id and whether its end can be waited for.
    pub fn start(&mut self, user: &CStr) -> io::Result<(i32, Option<&OwnedFd>)> {
        let since = Instant::now();
        let pid = sys::spawn(PROGRAM, &[cstr(b"fprintd-verify\0"), cstr(b"--\0"), user], true)?;
        let running = self.running.insert(Running { pid, pidfd: sys::pidfd(pid), since });
        Ok((pid, running.pidfd.as_ref()))
    }

    pub fn retries(&self) -> u32 {
        self.retries
    }

    /// Running, or about to be again.
    pub fn is_pending(&self) -> bool {
        self.running.is_some() || self.retry_at.is_some()
    }

    pub fn pidfd(&self) -> Option<&OwnedFd> {
        self.running.as_ref()?.pidfd.as_ref()
    }

    /// Whether its end shows only by asking (kernels without pidfd_open).
    pub fn needs_polling(&self) -> bool {
        self.running.as_ref().is_some_and(|r| r.pidfd.is_none())
    }

    pub fn retry_in(&self, now: Instant) -> Option<Duration> {
        self.retry_at.map(|at| at.saturating_duration_since(now))
    }

    /// True once, when it is time to start again.
    pub fn retry_is_due(&mut self, now: Instant) -> bool {
        let due = self.running.is_none() && self.retry_at.is_some_and(|at| now >= at);
        if due {
            self.retry_at = None;
        }
        due
    }

    /// Looks whether the program has ended, and what that means.
    ///
    /// It makes a single attempt: start it again after a misread (like pam_fprintd's max-tries),
    /// or after an immediate exit because the sensor was still claimed by a previous client.
    pub fn check(&mut self, deadline: Instant) -> Outcome {
        let Some(running) = &self.running else {
            return Outcome::StillRunning;
        };
        let Some(end) = sys::try_wait(running.pid) else {
            return Outcome::StillRunning;
        };
        let since = running.since;
        self.running = None;
        if end.is_ok_and(|status| ExitStatus::from_raw(status).success()) {
            return Outcome::Matched;
        }
        let now = Instant::now();
        if self.retries >= MAX_RETRIES || now + RETRY_MARGIN >= deadline {
            return Outcome::Failed;
        }
        let quick = now - since < Duration::from_millis(1500);
        self.retries += 1;
        self.retry_at = Some(now + Duration::from_millis(if quick { 700 } else { 250 }));
        Outcome::Retrying { quick, retry: self.retries }
    }

    pub fn stop(&mut self) {
        self.retry_at = None;
        if let Some(running) = self.running.take() {
            sys::kill_group(running.pid);
            let _ = sys::wait(running.pid);
        }
    }
}

impl Drop for Finger {
    fn drop(&mut self) {
        self.stop();
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    /// Any program; `true` and `sleep` stand in for fprintd-verify.
    fn run(program: &'static [u8], arg: &'static [u8]) -> Finger {
        let pid = sys::spawn(cstr(program), &[cstr(b"x\0"), cstr(arg)], true).unwrap();
        Finger { running: Some(Running { pid, pidfd: sys::pidfd(pid), since: Instant::now() }), ..Finger::default() }
    }

    fn outcome(f: &mut Finger, deadline: Instant) -> Outcome {
        loop {
            match f.check(deadline) {
                Outcome::StillRunning => std::thread::sleep(Duration::from_millis(2)),
                o => return o,
            }
        }
    }

    #[test]
    fn match_needs_exit_0() {
        let later = Instant::now() + Duration::from_secs(30);
        assert_eq!(outcome(&mut run(b"/usr/bin/true\0", b"\0"), later), Outcome::Matched);
        for program in [&b"/usr/bin/false\0"[..], b"/nonexistent\0"] {
            let mut f = run(program, b"\0");
            assert_eq!(outcome(&mut f, later), Outcome::Retrying { quick: true, retry: 1 });
            assert!(f.is_pending());
            assert!(!f.retry_is_due(Instant::now()));
            assert!(f.retry_is_due(Instant::now() + Duration::from_millis(700)));
            assert!(!f.is_pending());
        }
        // Killed is not a match either.
        let mut f = run(b"/usr/bin/sleep\0", b"60\0");
        sys::kill_group(f.running.as_ref().unwrap().pid);
        assert_ne!(outcome(&mut f, later), Outcome::Matched);
    }

    #[test]
    fn retries_end() {
        let mut f = run(b"/usr/bin/false\0", b"\0");
        assert_eq!(outcome(&mut f, Instant::now() + RETRY_MARGIN), Outcome::Failed);
        let mut f = run(b"/usr/bin/false\0", b"\0");
        f.retries = MAX_RETRIES;
        assert_eq!(outcome(&mut f, Instant::now() + Duration::from_secs(30)), Outcome::Failed);
        assert!(!f.is_pending());
    }

    #[test]
    fn dropping_ends_the_program() {
        let f = run(b"/usr/bin/sleep\0", b"60\0");
        let pid = f.running.as_ref().unwrap().pid;
        drop(f);
        assert!(sys::try_wait(pid).unwrap().is_err()); // already reaped
    }
}
