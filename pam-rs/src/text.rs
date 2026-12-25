//! Fixed-size text and the wording of what the HUD is told. Nothing here allocates.

use std::ffi::CStr;
use std::fmt;

/// Up to `N - 1` bytes; what does not fit is dropped, as with C's snprintf. The byte after
/// the text is always 0.
pub struct Text<const N: usize> {
    buf: [u8; N],
    len: usize,
}

impl<const N: usize> Text<N> {
    pub fn new() -> Self {
        Text { buf: [0; N], len: 0 }
    }

    pub fn bytes(&mut self, src: &[u8]) -> &mut Self {
        let n = src.len().min(N - 1 - self.len);
        self.buf[self.len..self.len + n].copy_from_slice(&src[..n]);
        self.len += n;
        self
    }

    pub fn fmt(&mut self, args: fmt::Arguments) -> &mut Self {
        let _ = fmt::write(self, args); // write_str below never fails
        self
    }

    pub fn as_bytes(&self) -> &[u8] {
        &self.buf[..self.len]
    }

    pub fn as_cstr(&self) -> &CStr {
        CStr::from_bytes_until_nul(&self.buf).unwrap_or_default()
    }

    /// The text with a newline in place of the final 0.
    pub fn into_line(mut self) -> Line<N> {
        self.buf[self.len] = b'\n';
        Line(self)
    }
}

impl<const N: usize> fmt::Write for Text<N> {
    fn write_str(&mut self, s: &str) -> fmt::Result {
        self.bytes(s.as_bytes());
        Ok(())
    }
}

pub struct Line<const N: usize>(Text<N>);

impl<const N: usize> Line<N> {
    pub fn as_bytes(&self) -> &[u8] {
        &self.0.buf[..self.0.len + 1]
    }
}

/// `src` up to its first 0 byte.
pub fn until_nul(src: &[u8]) -> &[u8] {
    match src.iter().position(|&b| b == 0) {
        Some(n) => &src[..n],
        None => src,
    }
}

/// Control characters and runs of spaces become one space; none at either end.
pub fn sanitize<const N: usize>(src: &[u8]) -> Text<N> {
    let mut out = Text::new();
    let mut prev_space = true;
    for &b in until_nul(src) {
        if out.len == N - 1 {
            break;
        }
        let b = if b < 0x20 || b == 0x7f { b' ' } else { b };
        if b != b' ' || !prev_space {
            out.bytes(&[b]);
        }
        prev_space = b == b' ';
    }
    while out.len > 0 && out.buf[out.len - 1] == b' ' {
        out.len -= 1;
        out.buf[out.len] = 0;
    }
    out
}

/// The PAM service as one word.
pub fn service_word(service: &[u8]) -> Text<40> {
    let mut out: Text<40> = sanitize(service);
    for b in &mut out.buf[..out.len] {
        if *b == b' ' {
            *b = b'_';
        }
    }
    out
}

fn needs_quotes(arg: &[u8]) -> bool {
    arg.is_empty() || arg.iter().any(|b| b" \t'\"$`;|&<>()*?[]#~!{}\\".contains(b))
}

/// Longest command line shown, less some room for a closing quote and the "not shown" marker.
const COMMAND_CAP: usize = 4096;
const COMMAND_BUDGET: usize = COMMAND_CAP - 48;
/// How much of /proc/self/cmdline is read.
pub const CMDLINE_MAX: usize = 16384;

/// How a byte is shown.
fn escaped(b: u8, quoted: bool) -> Text<8> {
    let mut out = Text::new();
    match b {
        0..=0x1f | 0x7f => out.fmt(format_args!("\\x{b:02x}")),
        b'\\' => out.bytes(b"\\\\"),
        b'\'' if quoted => out.bytes(b"'\\''"),
        _ => out.bytes(&[b]),
    };
    out
}

/// The full command line of the process authenticating (e.g. sudo's own argv), shell-quoted
/// so argument boundaries are visible, with control bytes escaped so it fits one protocol
/// line and cannot fake HUD layout. Nothing is cut silently: if it does not fit, a marker
/// outside the quotes says how much is missing. (The C module loses that marker.) Non-ASCII is
/// passed through; the HUD makes invisible and direction-changing characters visible.
///
/// `more` is how many bytes there are after `raw`.
pub fn command_line(raw: &[u8], more: usize) -> Text<COMMAND_CAP> {
    let mut out: Text<COMMAND_CAP> = Text::new();
    let mut at = 0;
    let mut cut = None; // the first byte not shown
    while at < raw.len() && cut.is_none() {
        let arg = until_nul(&raw[at..]);
        let quoted = needs_quotes(arg);
        if out.len + 3 >= COMMAND_BUDGET {
            cut = Some(at);
            break;
        }
        if out.len > 0 {
            out.bytes(b" ");
        }
        if quoted {
            out.bytes(b"'");
        }
        for (k, &b) in arg.iter().enumerate() {
            let shown = escaped(b, quoted);
            if out.len + shown.len >= COMMAND_BUDGET {
                cut = Some(at + k);
                break;
            }
            out.bytes(shown.as_bytes());
        }
        if quoted {
            out.bytes(b"'");
        }
        at += arg.len() + 1;
    }
    let missing = raw.len() - cut.unwrap_or(raw.len()) + more;
    if missing > 0 {
        out.fmt(format_args!(" [+{missing} bytes not shown]")); // hud/main.cpp looks for this
    }
    out
}

/// A score as C's "%.3f" prints it, also when it is not a number.
pub struct Score(pub f32);

impl fmt::Display for Score {
    fn fmt(&self, f: &mut fmt::Formatter) -> fmt::Result {
        if self.0.is_nan() {
            f.write_str(if self.0.is_sign_negative() { "-nan" } else { "nan" })
        } else {
            write!(f, "{:.3}", f64::from(self.0))
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn cmd(raw: &[u8]) -> String {
        String::from_utf8_lossy(command_line(raw, 0).as_bytes()).into_owned()
    }

    #[test]
    fn text_drops_what_does_not_fit() {
        let mut t: Text<4> = Text::new();
        t.bytes(b"ab").fmt(format_args!("{}", "cdef"));
        assert_eq!(t.as_bytes(), b"abc");
        assert_eq!(t.as_cstr().to_bytes(), b"abc");
        assert_eq!(t.into_line().as_bytes(), b"abc\n");
    }

    #[test]
    fn sanitize_leaves_single_spaces() {
        assert_eq!(sanitize::<16>(b"  a\n\tb \x7f c  ").as_bytes(), b"a b c");
        assert_eq!(sanitize::<4>(b"abcdef").as_bytes(), b"abc");
        assert_eq!(sanitize::<4>(b"ab  c").as_bytes(), b"ab");
        assert_eq!(service_word(b"my service\n").as_bytes(), b"my_service");
    }

    #[test]
    fn command_line_shows_argument_boundaries() {
        assert_eq!(cmd(b"sudo\0ls\0-l\0"), "sudo ls -l");
        assert_eq!(cmd(b"sudo\0rm\0a b\0\0"), "sudo rm 'a b' ''");
        assert_eq!(cmd(b"sh\0it's\0"), "sh 'it'\\''s'");
        assert_eq!(cmd(b"a\nb\0c\\d\0"), "a\\x0ab 'c\\\\d'");
        assert_eq!(cmd(b""), "");
    }

    #[test]
    fn command_line_says_what_is_missing() {
        // In the middle, in the last argument, and past what is read at all.
        let mut raw = vec![b'x'; 5000];
        raw.push(0);
        let shown = cmd(&raw);
        assert!(shown.ends_with("x [+954 bytes not shown]"), "{shown}");
        raw.extend_from_slice(b"rm\0");
        assert!(cmd(&raw).ends_with("x [+957 bytes not shown]"));
        raw[0] = b' ';
        assert!(cmd(&raw).ends_with("x' [+958 bytes not shown]"));
        for b in [b'x', b'\'', b'\n', 0] {
            let shown = command_line(&[b; CMDLINE_MAX], 7);
            assert!(shown.as_bytes().ends_with(b" bytes not shown]"));
            assert!(shown.as_bytes().len() < COMMAND_CAP - 1);
        }
    }
}
