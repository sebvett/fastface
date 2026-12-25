//! The options on the module's line in /etc/pam.d.

use std::ffi::CStr;

use crate::abi;
use crate::text::Text;

const DEFAULT_TIMEOUT_MS: i32 = 2500;
const MIN_TIMEOUT_MS: i32 = 100;
const MAX_TIMEOUT_MS: i32 = 60000;
/// Longest `factors=` list read, as in the C module.
const FACTORS_MAX: usize = 63;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Options<'a> {
    pub socket: &'a [u8],
    pub timeout_ms: i32,
    pub no_ssh_bypass: bool,
    pub debug: bool,
    pub kwallet_hook: bool,
    pub no_hud: bool,
    /// Steps on top of the face, which is always required. All of them must pass, in any order.
    /// finger, hand and turn are checked by root from hardware (hand and turn by the daemon, on
    /// the matched face); enter comes from the HUD, which runs as the user, so it only ever
    /// proves presence.
    pub finger: bool,
    pub hand: bool,
    pub turn: bool,
    pub enter: bool,
    /// `factors=` named no known step: refuse rather than settle for the face alone.
    pub invalid: bool,
    #[cfg(feature = "panic-test")]
    pub test_panic: &'a [u8],
}

impl<'a> Options<'a> {
    pub fn parse(args: impl Iterator<Item = &'a CStr>) -> Self {
        let mut o = Options {
            socket: crate::text::until_nul(abi::FF_DEFAULT_SOCKET),
            timeout_ms: DEFAULT_TIMEOUT_MS,
            no_ssh_bypass: false,
            debug: false,
            kwallet_hook: false,
            no_hud: false,
            finger: false,
            hand: false,
            turn: false,
            enter: false,
            invalid: false,
            #[cfg(feature = "panic-test")]
            test_panic: b"",
        };
        let mut factors = None;
        for arg in args {
            let arg = arg.to_bytes();
            if let Some(path) = arg.strip_prefix(b"socket=") {
                if !path.is_empty() {
                    o.socket = path;
                }
            } else if let Some(ms) = arg.strip_prefix(b"timeout=") {
                o.timeout_ms = atoi(ms).clamp(MIN_TIMEOUT_MS, MAX_TIMEOUT_MS);
            } else if let Some(list) = arg.strip_prefix(b"factors=") {
                factors = Some(list);
            } else {
                #[cfg(feature = "panic-test")]
                if let Some(point) = arg.strip_prefix(b"test_panic=") {
                    o.test_panic = point;
                }
                match arg {
                    b"no_ssh_bypass" => o.no_ssh_bypass = true,
                    b"debug" => o.debug = true,
                    b"kwallet_hook" => o.kwallet_hook = true,
                    b"no_hud" => o.no_hud = true,
                    // Legacy: factors=face,enter and factors=face,hand.
                    b"confirm" => o.enter = true,
                    b"gesture_confirm" => {
                        o.hand = true;
                        o.enter = false;
                    }
                    // Also race_fprintd: a fingerprint is no longer an alternative to the face.
                    _ => {}
                }
            }
        }
        if let Some(list) = factors {
            o.set_factors(list); // overrides confirm and gesture_confirm
        }
        o
    }

    fn set_factors(&mut self, list: &[u8]) {
        (self.finger, self.hand, self.turn, self.enter) = (false, false, false, false);
        let mut known = false;
        for step in list[..list.len().min(FACTORS_MAX)].split(|&b| b == b',') {
            match step {
                b"face" => {}
                b"finger" => self.finger = true,
                b"hand" => self.hand = true,
                b"turn" => self.turn = true,
                b"enter" => self.enter = true,
                _ => continue, // unknown steps are ignored
            }
            known = true;
        }
        self.invalid = !known;
    }

    /// Selected steps for the HUD in speed order, quickest first. The head turn is part of the
    /// face step there, announced by "HINT turn".
    pub fn steps(&self) -> Text<48> {
        let mut out = Text::new();
        out.bytes(b"face");
        for (on, name) in [(self.finger, ",finger"), (self.hand, ",hand"), (self.enter, ",enter")] {
            if on {
                out.bytes(name.as_bytes());
            }
        }
        out
    }
}

/// C's atoi as glibc does it: a long, cut down to an int.
fn atoi(s: &[u8]) -> i32 {
    let s = &s[s.iter().take_while(|b| b.is_ascii_whitespace() || **b == 0x0b).count()..];
    let (negative, digits) = match s {
        [b'-', rest @ ..] => (true, rest),
        [b'+', rest @ ..] => (false, rest),
        _ => (false, s),
    };
    let mut val: i64 = 0;
    for d in digits.iter().take_while(|b| b.is_ascii_digit()) {
        let d = i64::from(d - b'0');
        val = val.saturating_mul(10);
        val = if negative { val.saturating_sub(d) } else { val.saturating_add(d) };
    }
    val as i32
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::ffi::CString;

    fn with<R>(args: &[&str], check: impl Fn(Options) -> R) -> R {
        let args: Vec<CString> = args.iter().map(|a| CString::new(*a).unwrap()).collect();
        check(Options::parse(args.iter().map(|a| a.as_c_str())))
    }

    /// invalid, finger, hand, turn, enter: the cases of tests/test_pam_factors.c and more.
    fn steps(args: &[&str]) -> [bool; 5] {
        with(args, |o| [o.invalid, o.finger, o.hand, o.turn, o.enter])
    }

    #[test]
    fn factors() {
        const F: bool = false;
        const T: bool = true;
        assert_eq!(steps(&[]), [F, F, F, F, F]); // lock screen and login: never a turn
        assert_eq!(steps(&["factors=face,enter"]), [F, F, F, F, T]);
        assert_eq!(steps(&["factors=face,finger,hand,turn,enter"]), [F, T, T, T, T]);
        assert_eq!(steps(&["factors=turn"]), [F, F, F, T, F]);
        assert_eq!(steps(&["factors=finger"]), [F, T, F, F, F]);
        assert_eq!(steps(&["factors="]), [T, F, F, F, F]);
        assert_eq!(steps(&["factors=nonsense"]), [T, F, F, F, F]);
        assert_eq!(steps(&["factors=,,hand,,x"]), [F, F, T, F, F]);
        assert_eq!(steps(&["gesture_confirm"]), [F, F, T, F, F]);
        assert_eq!(steps(&["confirm", "gesture_confirm"]), [F, F, T, F, F]);
        assert_eq!(steps(&["gesture_confirm", "confirm"]), [F, F, T, F, T]);
        assert_eq!(steps(&["factors=finger", "confirm"]), [F, T, F, F, F]);
        assert_eq!(steps(&["race_fprintd"]), [F, F, F, F, F]);
    }

    #[test]
    fn steps_for_the_hud() {
        with(&["factors=enter,turn,hand,finger"], |o| {
            assert_eq!(o.steps().as_bytes(), b"face,finger,hand,enter");
        });
        with(&[], |o| assert_eq!(o.steps().as_bytes(), b"face"));
    }

    #[test]
    fn timeout() {
        for (arg, ms) in [
            ("timeout=4000", 4000),
            ("timeout=1", 100),
            ("timeout=-5", 100),
            ("timeout=x", 100),
            ("timeout= +700ms", 700),
            ("timeout=99999", 60000),
            ("timeout=4294968296", 1000), // glibc keeps the low 32 bits
            ("timeout=99999999999999999999", 100),
        ] {
            assert_eq!(with(&[arg], |o| o.timeout_ms), ms, "{arg}");
        }
    }

    #[test]
    fn socket() {
        with(&["socket=/a"], |o| assert_eq!(o.socket, b"/a"));
        with(&["socket="], |o| assert_eq!(o.socket, b"/run/fastface/fastfaced.sock"));
    }
}
