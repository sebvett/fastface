//! The connection to fastfaced, which does the face, hand and head turn checks.

use std::ffi::CStr;
use std::io::{self, ErrorKind, Read};
use std::os::unix::net::UnixStream;
use std::time::Duration;

use crate::abi;
use crate::proto::Response;
use crate::sys::{self, cstr, Connection};

const DAEMON_USER: &CStr = cstr(abi::FF_DAEMON_USER_NAME);

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum State {
    Connecting,
    Writing,
    Reading,
}

struct Open {
    sock: UnixStream,
    state: State,
}

/// One request and the answers to it, without blocking.
pub struct Daemon {
    open: Option<Open>,
    request: [u8; abi::REQ_LEN],
    sent: usize,
    received: usize,
}

/// Why the connection ended early, for the log.
#[derive(Debug)]
pub enum Lost {
    Connect(i32),
    Write(io::Error),
}

impl Daemon {
    pub fn connect(path: &[u8], request: [u8; abi::REQ_LEN]) -> (Self, io::Result<()>) {
        let mut daemon = Daemon { open: None, request, sent: 0, received: 0 };
        let opened = sys::unix_socket(true).and_then(|sock| {
            let state = match sys::connect(&sock, path)? {
                Connection::Done => State::Writing,
                Connection::Pending => State::Connecting,
            };
            Ok(Open { sock, state })
        });
        let result = opened.map(|open| daemon.open = Some(open));
        (daemon, result)
    }

    pub fn is_open(&self) -> bool {
        self.open.is_some()
    }

    pub fn close(&mut self) {
        self.open = None;
    }

    pub fn socket(&self) -> Option<&UnixStream> {
        self.open.as_ref().map(|o| &o.sock)
    }

    pub fn events(&self) -> i16 {
        match &self.open {
            Some(o) if o.state == State::Reading => abi::POLLIN,
            _ => abi::POLLOUT,
        }
    }

    /// Finishes connecting and sends as much of the request as goes.
    pub fn advance(&mut self, happened: i16) -> Result<(), Lost> {
        let Some(open) = &mut self.open else { return Ok(()) };
        if open.state == State::Connecting {
            let failed = if happened & (abi::POLLERR | abi::POLLHUP) != 0 {
                Some(0)
            } else {
                match open.sock.take_error() {
                    Ok(None) => None,
                    Ok(Some(e)) => Some(e.raw_os_error().unwrap_or(0)),
                    Err(_) => Some(0),
                }
            };
            if let Some(error) = failed {
                self.open = None;
                return Err(Lost::Connect(error));
            }
            open.state = State::Writing;
        }
        while open.state == State::Writing {
            match sys::send(&open.sock, &self.request[self.sent..]) {
                Ok(n) if n > 0 => self.sent += n,
                Err(e) if e.kind() == ErrorKind::Interrupted => {}
                Err(e) if e.kind() == ErrorKind::WouldBlock => break,
                other => {
                    self.open = None;
                    return Err(Lost::Write(other.err().unwrap_or_else(|| ErrorKind::WriteZero.into())));
                }
            }
            if self.sent == self.request.len() {
                open.state = State::Reading;
            }
        }
        Ok(())
    }

    /// True once a whole answer has arrived in `into`. A part is kept for the next call; the end
    /// of the connection closes this side too.
    pub fn receive(&mut self, happened: i16, into: &mut Response) -> bool {
        let Some(open) = &mut self.open else { return false };
        if open.state != State::Reading || happened & (abi::POLLIN | abi::POLLHUP | abi::POLLERR) == 0 {
            return false;
        }
        while self.received < abi::RESP_LEN {
            match open.sock.read(&mut into.buf()[self.received..]) {
                Ok(n) if n > 0 => self.received += n,
                Err(e) if e.kind() == ErrorKind::Interrupted => {}
                Err(e) if e.kind() == ErrorKind::WouldBlock => return false,
                _ => {
                    self.open = None;
                    return false;
                }
            }
        }
        self.received = 0;
        true
    }

    pub fn peer_is_trusted(&self) -> bool {
        self.socket().is_some_and(peer_is_trusted)
    }
}

/// The daemon socket lives in a root-owned directory, but verify the peer anyway so a
/// misconfigured socket= path can never let an arbitrary process answer "verified".
fn peer_is_trusted(sock: &UnixStream) -> bool {
    match sys::peer_uid(sock) {
        None => false,
        Some(0) => true,
        uid => sys::uid_of(DAEMON_USER, &mut [0; 1024]) == uid,
    }
}

/// One request and its answer with a short limit, used outside the interactive part.
pub fn ask(path: &[u8], request: &[u8; abi::REQ_LEN], answer: &mut Response) -> io::Result<()> {
    let mut sock = sys::unix_socket(false)?;
    let limit = Some(Duration::from_millis(500));
    let _ = sock.set_read_timeout(limit);
    let _ = sock.set_write_timeout(limit); // also limits connect
    sys::connect(&sock, path)?;
    if !peer_is_trusted(&sock) {
        return Err(ErrorKind::PermissionDenied.into());
    }
    let mut left = &request[..];
    while !left.is_empty() {
        match sys::send(&sock, left) {
            Ok(0) => return Err(ErrorKind::WriteZero.into()),
            Ok(n) => left = &left[n..],
            Err(e) if e.kind() == ErrorKind::Interrupted => {}
            Err(e) => return Err(e),
        }
    }
    sock.read_exact(answer.buf())?;
    if answer.is_ours() {
        Ok(())
    } else {
        Err(ErrorKind::InvalidData.into())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::Write;

    fn pair() -> (Daemon, UnixStream) {
        let (ours, theirs) = UnixStream::pair().unwrap();
        ours.set_nonblocking(true).unwrap();
        let open = Some(Open { sock: ours, state: State::Writing });
        (Daemon { open, request: [7; abi::REQ_LEN], sent: 0, received: 0 }, theirs)
    }

    #[test]
    fn whole_answers_only() {
        let (mut d, mut far) = pair();
        let mut resp = Response::new();
        assert_eq!(d.events(), abi::POLLOUT);
        assert!(!d.receive(abi::POLLIN, &mut resp)); // nothing read before the request is out
        d.advance(abi::POLLOUT).unwrap();
        assert_eq!(d.events(), abi::POLLIN);
        let mut asked = [0; abi::REQ_LEN];
        far.read_exact(&mut asked).unwrap();
        assert_eq!(asked, [7; abi::REQ_LEN]);

        far.write_all(&[1; abi::RESP_LEN - 1]).unwrap();
        assert!(!d.receive(abi::POLLIN, &mut resp));
        assert!(d.is_open());
        far.write_all(&[1; 1 + abi::RESP_LEN + 5]).unwrap();
        assert!(d.receive(abi::POLLIN, &mut resp));
        assert!(d.receive(abi::POLLIN, &mut resp));
        drop(far);
        assert!(!d.receive(abi::POLLIN | abi::POLLHUP, &mut resp)); // 5 bytes and the end
        assert!(!d.is_open());
    }

    #[test]
    fn a_daemon_that_left_is_an_error_not_a_signal() {
        let (mut d, far) = pair();
        drop(far);
        assert!(matches!(d.advance(abi::POLLOUT | abi::POLLHUP), Err(Lost::Write(_))));
        assert!(!d.is_open());
    }

    #[test]
    fn too_long_a_path_is_refused() {
        let (d, result) = Daemon::connect(&[b'x'; 108], [0; abi::REQ_LEN]);
        assert!(result.is_err() && !d.is_open());
    }
}
