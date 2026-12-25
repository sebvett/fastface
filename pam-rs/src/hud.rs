//! The on-screen prompt, a program running as the user. It is told how far things are, and can
//! answer that Enter or Esc was pressed. Nothing it says stands in for a hardware step.

use std::ffi::CStr;
use std::fmt;
use std::fs::File;
use std::io::{ErrorKind, Read};
use std::os::unix::net::UnixStream;

use crate::abi;
use crate::options::Options;
use crate::sys;
use crate::text::{command_line, sanitize, service_word, until_nul, Text, CMDLINE_MAX};

/// Reads per wake-up. A HUD that never stops sending must not keep us from the deadline.
const MAX_READS: usize = 64;

/// The connection to the HUD, or none.
pub struct Hud(Option<UnixStream>);

#[derive(Debug, Default, PartialEq, Eq)]
pub struct Answer {
    pub enter: bool,
    pub cancel: bool,
}

impl Hud {
    pub fn absent() -> Self {
        Hud(None)
    }

    pub fn open(user: &CStr) -> Self {
        let mut scratch = [0; 4096];
        let Some(uid) = sys::uid_of(user, &mut scratch) else {
            return Hud(None);
        };
        let mut path: Text<108> = Text::new();
        path.fmt(format_args!("/run/user/{uid}/fastface-hud.sock"));
        let Ok(sock) = sys::unix_socket(true) else {
            return Hud(None);
        };
        Hud(sys::connect(&sock, path.as_bytes()).is_ok().then_some(sock))
    }

    pub fn is_open(&self) -> bool {
        self.0.is_some()
    }

    pub fn socket(&self) -> Option<&UnixStream> {
        self.0.as_ref()
    }

    pub fn close(&mut self) {
        self.0 = None;
    }

    pub fn say(&self, args: fmt::Arguments) {
        self.say_bytes(args, b"");
    }

    /// Sends one line. The HUD is only a display: what it cannot take now is lost.
    fn say_bytes(&self, args: fmt::Arguments, rest: &[u8]) {
        let Some(sock) = &self.0 else { return };
        let mut text: Text<4199> = Text::new();
        text.fmt(args).bytes(rest);
        let line = text.into_line();
        let mut left = line.as_bytes();
        while !left.is_empty() {
            match sys::send(sock, left) {
                Ok(0) => break,
                Ok(n) => left = &left[n..],
                Err(e) if e.kind() == ErrorKind::Interrupted => {}
                Err(_) => break,
            }
        }
    }

    /// What is being asked for, by which program. The third field was race_fprintd; always 0.
    pub fn announce(&self, opts: &Options, service: &[u8]) {
        if !self.is_open() {
            return;
        }
        let mut start: Text<128> = Text::new();
        start.bytes(service_word(service).as_bytes()).bytes(b" ").bytes(opts.steps().as_bytes());
        start.fmt(format_args!(" 0 {}", opts.timeout_ms));
        self.say_bytes(format_args!("START "), start.as_bytes());
        if opts.turn {
            self.say(format_args!("HINT turn"));
        }
        let parent = parent_name();
        if !parent.as_bytes().is_empty() {
            self.say_bytes(format_args!("FROM "), parent.as_bytes());
        }
        let command = own_command_line();
        if !command.as_bytes().is_empty() {
            self.say_bytes(format_args!("CMD "), command.as_bytes());
        }
    }

    /// Reads what the HUD sent, and closes the connection if it has gone.
    pub fn read(&mut self, happened: i16) -> Answer {
        let mut answer = Answer::default();
        let Some(sock) = &mut self.0 else { return answer };
        if happened & abi::POLLIN == 0 {
            if happened & (abi::POLLHUP | abi::POLLERR) != 0 {
                self.close();
            }
            return answer;
        }
        for _ in 0..MAX_READS {
            let mut buf = [0; 255];
            match sock.read(&mut buf) {
                Ok(n) if n > 0 => {
                    let said = until_nul(&buf[..n]);
                    answer.cancel |= contains(said, b"CANCELLED");
                    answer.enter |= contains(said, b"CONFIRMED");
                }
                Err(e) if e.kind() == ErrorKind::Interrupted => {}
                Err(e) if e.kind() == ErrorKind::WouldBlock => break,
                _ => {
                    self.close();
                    break;
                }
            }
        }
        answer
    }
}

fn contains(text: &[u8], word: &[u8]) -> bool {
    text.windows(word.len()).any(|w| w == word)
}

/// Name of the process that invoked us. Display hint only: any process can rename itself, so the
/// HUD must never present this as verified.
fn parent_name() -> Text<64> {
    let mut path: Text<64> = Text::new();
    path.fmt(format_args!("/proc/{}/comm", std::os::unix::process::parent_id()));
    let mut raw = [0; 63];
    let read = std::str::from_utf8(path.as_bytes())
        .ok()
        .and_then(|p| File::open(p).ok())
        .and_then(|mut f| f.read(&mut raw).ok());
    sanitize(&raw[..read.unwrap_or(0)])
}

/// Fills `buf` as far as the file goes.
fn read_up_to(file: &mut File, buf: &mut [u8]) -> usize {
    let mut len = 0;
    while len < buf.len() {
        match file.read(&mut buf[len..]) {
            Ok(n) if n > 0 => len += n,
            Err(e) if e.kind() == ErrorKind::Interrupted => {}
            _ => break,
        }
    }
    len
}

fn own_command_line() -> Text<4096> {
    let Ok(mut file) = File::open("/proc/self/cmdline") else {
        return Text::new();
    };
    let mut raw = [0; CMDLINE_MAX];
    let len = read_up_to(&mut file, &mut raw);
    let mut more = 0;
    if len == raw.len() {
        let mut skipped = [0; 4096];
        loop {
            let n = read_up_to(&mut file, &mut skipped);
            more += n;
            if n < skipped.len() {
                break;
            }
        }
    }
    command_line(&raw[..len], more)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::Write;

    fn pair() -> (Hud, UnixStream) {
        let (ours, theirs) = UnixStream::pair().unwrap();
        ours.set_nonblocking(true).unwrap();
        theirs.set_nonblocking(true).unwrap();
        (Hud(Some(ours)), theirs)
    }

    #[test]
    fn answers() {
        let (mut hud, mut screen) = pair();
        assert_eq!(hud.read(0), Answer::default());
        screen.write_all(b"CONFIRMED\n").unwrap();
        assert_eq!(hud.read(abi::POLLIN), Answer { enter: true, cancel: false });
        screen.write_all(b"xx\0CONFIRMED").unwrap(); // text ends at a 0 byte
        assert_eq!(hud.read(abi::POLLIN), Answer::default());
        screen.write_all(b"CANCELLED\n").unwrap();
        drop(screen);
        assert_eq!(hud.read(abi::POLLIN), Answer { enter: false, cancel: true });
        assert!(!hud.is_open());
    }

    #[test]
    fn a_flood_does_not_hold_us() {
        let (mut hud, mut screen) = pair();
        while screen.write(&[b'x'; 4096]).is_ok() {}
        hud.read(abi::POLLIN);
        assert!(hud.is_open());
        let mut left = [0; 1];
        assert_eq!(hud.socket().unwrap().read(&mut left).unwrap(), 1);
    }

    #[test]
    fn hang_up() {
        let (mut hud, _screen) = pair();
        hud.read(abi::POLLHUP);
        assert!(!hud.is_open());
        hud.say(format_args!("DONE ok")); // no connection: nothing happens
    }

    #[test]
    fn announces_the_request() {
        let (hud, mut screen) = pair();
        let arg = CStr::from_bytes_with_nul(b"factors=turn,enter\0").unwrap();
        hud.announce(&Options::parse([arg].into_iter()), b"my sudo");
        let mut buf = [0; 8192];
        let n = screen.read(&mut buf).unwrap();
        let said = String::from_utf8_lossy(&buf[..n]).into_owned();
        assert!(said.starts_with("START my_sudo face,enter 0 2500\nHINT turn\nFROM "), "{said}");
        assert!(said.contains("\nCMD "), "{said}");
    }
}
