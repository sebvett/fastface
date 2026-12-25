/* The cases written by hand, and every combination of steps. IGN and OK are the return codes. */
#define IGN PAM_IGNORE
#define OK  PAM_SUCCESS
#define LONG63 "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx"
#define D "@ debug timeout=300 "

static const struct scenario TABLE[] = {
    /* Face alone */
    { .name = "face ok", .opts = D, .daemon = "r 20 ok", .hud = "w", .expect = OK },
    { .name = "daemon runs as fastface", .opts = D, .daemon = "r ok", .peer = "fastface", .expect = OK },
    { .name = "daemon runs as somebody else", .opts = D, .daemon = "r ok+", .peer = "other", .hud = "w", .expect = IGN },
    { .name = "somebody else says progress", .opts = D, .daemon = "r p 20 ok", .peer = "other", .hud = "w", .expect = IGN },
    { .name = "peer cannot be read", .opts = D, .daemon = "r ok", .fault = "nopeer", .expect = IGN },
    { .name = "no fastface user", .opts = D, .daemon = "r ok", .peer = "fastface", .fault = "nopasswd", .expect = IGN },
    { .name = "no HUD", .opts = D, .daemon = "r ok", .expect = OK },
    { .name = "HUD refuses", .opts = D, .daemon = "r ok", .hud = "refuse", .expect = OK },
    { .name = "no_hud", .opts = D "no_hud", .daemon = "r ok", .hud = "w", .expect = OK },
    { .name = "no_hud with enter", .opts = D "no_hud factors=enter", .daemon = "r ok", .hud = "w C", .expect = IGN },
    { .name = "default socket and options", .opts = "debug", .daemon = "r ok", .hud = "w", .expect = OK },
    { .name = "no debug", .opts = "@", .daemon = "r nomatch", .hud = "w", .expect = IGN },
    /* Final answers */
    { .name = "nomatch", .opts = D, .daemon = "r nomatch", .hud = "w", .expect = IGN },
    { .name = "spoof", .opts = D, .daemon = "r spoof", .hud = "w", .expect = IGN },
    { .name = "noface", .opts = D, .daemon = "r noface", .hud = "w", .expect = IGN },
    { .name = "notenrolled", .opts = D, .daemon = "r notenrolled", .hud = "w", .expect = IGN },
    { .name = "timeout answer", .opts = D, .daemon = "r timeout", .hud = "w", .expect = IGN },
    { .name = "busy", .opts = D, .daemon = "r busy", .hud = "w", .expect = IGN },
    { .name = "denied", .opts = D, .daemon = "r denied", .hud = "w", .expect = IGN },
    { .name = "error", .opts = D, .daemon = "r error", .hud = "w", .expect = IGN },
    { .name = "cancelled", .opts = D, .daemon = "r cancelled", .hud = "w", .expect = IGN },
    { .name = "locked out", .opts = D, .daemon = "r locked", .hud = "w", .expect = IGN },
    { .name = "unknown status", .opts = D, .daemon = "r other", .hud = "w", .expect = IGN },
    { .name = "no hand", .opts = D "factors=hand", .daemon = "r p 20 timeout", .hud = "w", .expect = IGN },
    /* Session lock */
    { .name = "lock on spoof", .opts = D, .daemon = "r spoof!", .hud = "w", .expect = IGN },
    { .name = "lock on nomatch", .opts = D, .daemon = "r nomatch!", .hud = "w", .expect = IGN },
    { .name = "no lock on noface", .opts = D, .daemon = "r noface!", .hud = "w", .expect = IGN },
    { .name = "no lock for somebody else", .opts = D, .daemon = "r spoof!", .peer = "other", .hud = "w", .expect = IGN },
    { .name = "lock without fork", .opts = D, .daemon = "r spoof!", .fault = "nofork", .expect = IGN },
    { .name = "lock without loginctl", .opts = D, .daemon = "r spoof!", .fault = "noexec", .expect = IGN },
    { .name = "lock, children ignored", .opts = D, .daemon = "r spoof!", .fault = "igchld", .expect = IGN },
    /* Bad or missing answers */
    { .name = "daemon absent", .opts = D, .hud = "w", .expect = IGN },
    { .name = "daemon silent", .opts = D, .daemon = "r", .hud = "w", .expect = IGN },
    { .name = "daemon never reads", .opts = D, .daemon = "2000", .hud = "w", .expect = IGN },
    { .name = "daemon slow but in time", .opts = D, .daemon = "r 500 ok", .hud = "w", .expect = OK },
    { .name = "daemon too slow", .opts = D, .daemon = "r 1000 ok", .hud = "w", .expect = IGN },
    { .name = "closes after the request", .opts = D, .daemon = "r close", .hud = "w", .expect = IGN },
    { .name = "answer cut short", .opts = D, .daemon = "r cut:875 ok close", .hud = "w", .expect = IGN },
    { .name = "answer cut short, stays open", .opts = D, .daemon = "r cut:10 ok", .hud = "w", .expect = IGN },
    { .name = "answer in pieces", .opts = D, .daemon = "r split ok", .hud = "w", .expect = OK },
    { .name = "wrong magic", .opts = D, .daemon = "r badmagic ok", .hud = "w", .expect = IGN },
    { .name = "wrong version", .opts = D, .daemon = "r badver ok", .hud = "w", .expect = IGN },
    { .name = "wrong version progress", .opts = D "factors=hand", .daemon = "r badver p 20 ok", .hud = "w", .expect = IGN },
    { .name = "junk", .opts = D, .daemon = "r junk:876", .hud = "w", .expect = IGN },
    { .name = "far too much", .opts = D, .daemon = "r junk:500000", .hud = "w", .expect = IGN },
    { .name = "answer and more", .opts = D, .daemon = "r ok junk:4000", .hud = "w", .expect = OK },
    { .name = "answers before the request", .opts = D, .daemon = "ok 100 r", .hud = "w", .fault = "slowpoll", .expect = OK },
    { .name = "scores are not numbers", .opts = D, .daemon = "r nan ok", .expect = OK },
    { .name = "message without an end", .opts = D, .daemon = "r openmsg nomatch", .expect = IGN,
      .known = "C reads past the message and writes the wallet token to the log" },
    { .name = "daemon leaves before the request", .opts = D, .daemon = "close", .hud = "w", .fault = "slowpoll", .expect = IGN },
    /* Hand, and the order of events */
    { .name = "face, hand", .opts = D "factors=hand", .daemon = "r p 40 ok", .hud = "w", .expect = OK },
    { .name = "hand first", .opts = D "factors=hand", .daemon = "r h 40 p 40 ok", .hud = "w", .expect = OK },
    { .name = "hand to be lowered first", .opts = D "factors=hand", .daemon = "r hwait p 40 hlower 40 hraise 40 ok", .hud = "w", .expect = OK },
    { .name = "told of the hand is not a face", .opts = D "factors=hand", .daemon = "r hwait hlower hraise 40 close", .hud = "w", .expect = IGN },
    { .name = "told of a hand nobody asked for", .opts = D, .daemon = "r hwait hlower hraise p 40 ok", .hud = "w", .expect = OK },
    { .name = "hand seen is not a hand", .opts = D "factors=hand", .daemon = "r p h 40 close", .hud = "w", .expect = IGN },
    { .name = "hand seen is not a face", .opts = D, .daemon = "r h 40 close", .hud = "w", .expect = IGN },
    { .name = "progress twice", .opts = D "factors=hand", .daemon = "r p p h h 40 ok", .hud = "w", .expect = OK },
    { .name = "progress then nomatch", .opts = D "factors=hand", .daemon = "r p 30 nomatch", .hud = "w", .expect = IGN },
    { .name = "progress alone, face only", .opts = D, .daemon = "r p 40 nomatch", .hud = "w", .expect = OK },
    { .name = "head turn", .opts = D "factors=turn", .daemon = "r 700 ok", .hud = "w", .expect = OK },
    { .name = "head turn has 8 s", .opts = D "factors=turn", .daemon = "r", .hud = "w", .expect = IGN },
    /* Finger */
    { .name = "face, finger", .opts = D "factors=finger", .daemon = "r ok", .finger = "60 =0", .hud = "w", .expect = OK },
    { .name = "finger, face", .opts = D "factors=finger", .daemon = "r 90 ok", .finger = "10 =0", .hud = "w", .expect = OK },
    { .name = "finger fails, no time to retry", .opts = D "factors=finger", .daemon = "r ok", .finger = "30 =1", .hud = "w", .expect = IGN },
    { .name = "finger busy, then right", .opts = "@ debug timeout=4000 factors=finger", .daemon = "r ok", .finger = "=1|20 =0", .hud = "w", .expect = OK },
    { .name = "finger misread, then right", .opts = "@ debug timeout=4500 factors=finger", .daemon = "r ok", .finger = "1600 =1|20 =0", .hud = "w", .expect = OK },
    { .name = "finger wrong 4 times", .opts = "@ debug timeout=6000 factors=finger", .daemon = "r ok", .finger = "=1|=1|=1|=1|=0", .hud = "w", .expect = IGN },
    { .name = "finger never comes", .opts = D "factors=finger", .daemon = "r ok", .finger = "hang", .hud = "w", .expect = IGN },
    { .name = "finger reader killed", .opts = D "factors=finger", .daemon = "r 80 ok", .finger = "sig", .hud = "w", .expect = IGN },
    { .name = "fprintd-verify missing", .opts = D "factors=finger", .daemon = "r 80 ok", .fault = "noexec", .hud = "w", .expect = IGN },
    { .name = "no fork", .opts = D "factors=finger", .daemon = "r ok", .fault = "nofork", .hud = "w", .expect = IGN },
    { .name = "no fork for the retry", .opts = "@ debug timeout=4000 factors=finger", .daemon = "r ok", .finger = "=1|=0", .fault = "refork", .hud = "w", .expect = IGN },
    { .name = "no pidfd", .opts = D "factors=finger", .daemon = "r 90 ok", .finger = "20 =0", .fault = "nopidfd", .hud = "w", .expect = OK },
    { .name = "host ignores SIGCHLD", .opts = D "factors=finger", .daemon = "r 90 ok", .finger = "20 =0", .fault = "igchld", .hud = "w", .expect = IGN },
    { .name = "host blocks signals", .opts = D "factors=finger", .daemon = "r 20 ok", .finger = "60 =0", .fault = "sigmask", .hud = "w", .expect = OK },
    { .name = "daemon absent, finger ready", .opts = D "factors=finger", .finger = "hang", .hud = "w", .expect = IGN },
    /* Enter and Esc */
    { .name = "enter after face", .opts = D "factors=enter", .daemon = "r ok", .hud = "w 80 C", .expect = OK },
    { .name = "enter before face", .opts = D "factors=enter", .daemon = "r 90 ok", .hud = "w C", .expect = OK },
    { .name = "enter has no deadline", .opts = D "factors=enter", .daemon = "r ok", .hud = "w 1500 C", .expect = OK },
    { .name = "enter is not the face", .opts = D "factors=enter", .daemon = "r 60 nomatch", .hud = "w C", .expect = IGN },
    { .name = "enter without that step", .opts = D "factors=hand", .daemon = "r 60 nomatch", .hud = "w C", .expect = IGN },
    { .name = "enter without HUD", .opts = D "factors=enter", .daemon = "r ok", .expect = IGN },
    { .name = "enter in two pieces", .opts = D "factors=enter", .daemon = "r ok", .hud = "w 40 half 200 close", .expect = IGN },
    { .name = "enter after a 0 byte", .opts = D "factors=enter", .daemon = "r ok", .hud = "w 40 nul 100 close", .expect = IGN },
    { .name = "enter and Esc at once", .opts = D "factors=enter", .daemon = "r ok", .hud = "w 60 CX", .expect = OK },
    { .name = "Esc", .opts = D, .daemon = "r 200 ok", .hud = "w 20 X", .expect = IGN },
    { .name = "Esc while waiting for enter", .opts = D "factors=enter", .daemon = "r ok", .hud = "w 60 X", .expect = IGN },
    { .name = "Esc ends the finger reader", .opts = D "factors=finger", .daemon = "r ok", .finger = "hang", .hud = "w 60 X", .expect = IGN },
    { .name = "HUD leaves, enter needed", .opts = D "factors=enter", .daemon = "r ok", .hud = "w 60 close", .expect = IGN },
    { .name = "HUD leaves after enter", .opts = D "factors=enter", .daemon = "r 120 ok", .hud = "w C 30 close", .expect = OK },
    { .name = "HUD leaves, not needed", .opts = D "factors=hand", .daemon = "r p 100 ok", .hud = "w 30 close", .expect = OK },
    { .name = "HUD leaves at once", .opts = D, .daemon = "r 60 ok", .hud = "close", .expect = OK },
    { .name = "HUD says something else", .opts = D "factors=enter", .daemon = "r ok", .hud = "w junk 50 close", .expect = IGN },
    { .name = "HUD floods", .opts = D, .daemon = "r", .hud = "w flood 5000", .expect = IGN,
      .known = "may: C reads for as long as the HUD keeps up, also past the deadline" },
    /* Remote */
    { .name = "PAM_RHOST", .opts = D, .rhost = "10.0.0.1", .hud = "w", .expect = IGN },
    { .name = "PAM_RHOST empty", .opts = D, .daemon = "r ok", .rhost = "", .expect = OK },
    { .name = "PAM_TTY ssh", .opts = D, .tty = "ssh", .hud = "w", .expect = IGN },
    { .name = "PAM_TTY pts", .opts = D, .daemon = "r ok", .tty = "/dev/pts/1", .expect = OK },
    { .name = "SSH_CONNECTION", .opts = D, .env = "SSH_CONNECTION=1 2 3 4", .expect = IGN },
    { .name = "SSH_TTY", .opts = D, .env = "SSH_TTY=/dev/pts/0", .expect = IGN },
    { .name = "SSH_CLIENT", .opts = D, .env = "SSH_CLIENT=x", .expect = IGN },
    { .name = "SSH_CLIENT empty", .opts = D, .daemon = "r ok", .env = "SSH_CLIENT=", .expect = OK },
    { .name = "no_ssh_bypass", .opts = D "no_ssh_bypass", .daemon = "r ok", .rhost = "h", .tty = "ssh", .env = "SSH_TTY=x", .expect = OK },
    { .name = "long PAM_RHOST", .opts = D, .rhost = LONG63, .expect = IGN },
    /* Users */
    { .name = "user lookup fails", .opts = D, .user = "!", .expect = IGN },
    { .name = "no user", .opts = D, .user = "0", .expect = IGN },
    { .name = "empty user", .opts = D, .user = "", .expect = IGN },
    { .name = "user is an option", .opts = D "factors=finger", .user = "-h", .expect = IGN },
    { .name = "user of 64 bytes", .opts = D, .user = LONG63 "x", .expect = IGN },
    { .name = "user of 63 bytes", .opts = D, .user = LONG63, .daemon = "r ok", .expect = OK },
    { .name = "unknown user, enter", .opts = D "factors=enter", .user = "nobody-here", .daemon = "r ok", .hud = "w C", .expect = IGN },
    { .name = "user not ASCII", .opts = D, .user = "j\xc3\xb6rg \xff", .daemon = "r ok", .expect = OK },
    { .name = "passwd unreadable", .opts = D, .daemon = "r ok", .hud = "w", .fault = "nopasswd", .expect = OK },
    /* Options */
    { .name = "no usable step", .opts = D "factors=nonsense", .daemon = "r ok", .hud = "w", .expect = IGN },
    { .name = "empty list", .opts = D "factors=", .hud = "w", .expect = IGN },
    { .name = "unknown step ignored", .opts = D "factors=face,hnad", .daemon = "r ok", .hud = "w", .expect = OK },
    { .name = "list longer than 63 bytes", .opts = D "factors=face,face,face,face,face,face,face,face,face,face,face,face,hand", .daemon = "r ok", .hud = "w", .expect = OK },
    { .name = "confirm", .opts = D "confirm", .daemon = "r ok", .hud = "w 60 C", .expect = OK },
    { .name = "gesture_confirm", .opts = D "gesture_confirm", .daemon = "r p 30 ok", .hud = "w", .expect = OK },
    { .name = "confirm gesture_confirm", .opts = D "confirm gesture_confirm", .daemon = "r p 30 ok", .hud = "w", .expect = OK },
    { .name = "gesture_confirm confirm", .opts = D "gesture_confirm confirm", .daemon = "r p 30 ok", .hud = "w 90 C", .expect = OK },
    { .name = "factors over confirm", .opts = D "factors=hand confirm", .daemon = "r ok", .hud = "w", .expect = OK },
    { .name = "race_fprintd", .opts = D "race_fprintd", .daemon = "r ok", .finger = "=0", .hud = "w", .expect = OK },
    { .name = "unknown options and NULL", .opts = D "x=y NULL factor=enter Debug", .daemon = "r ok", .hud = "w", .expect = OK },
    { .name = "timeouts", .opts = "@ debug timeout=99999", .daemon = "r ok", .hud = "w", .expect = OK },
    { .name = "timeout wraps", .opts = "@ debug timeout=4294967796", .daemon = "r ok", .hud = "w", .expect = OK },
    { .name = "timeout not a number", .opts = "@ debug timeout=abc", .daemon = "r", .hud = "w", .expect = IGN },
    { .name = "socket path too long", .opts = "debug socket=/" LONG63 LONG63, .hud = "w", .expect = IGN },
    { .name = "service missing", .opts = D, .daemon = "r ok", .service = "0", .hud = "w", .expect = OK },
    { .name = "service odd", .opts = D, .daemon = "r ok", .service = " my\n\todd  service " LONG63, .hud = "w", .expect = OK },
    /* Trouble in the host */
    { .name = "no sockets", .opts = D, .daemon = "r ok", .hud = "w", .fault = "nosocket", .expect = IGN },
    { .name = "poll fails", .opts = D, .daemon = "r ok", .hud = "w", .fault = "pollerr", .expect = IGN },
    { .name = "interrupted", .opts = D "factors=hand,enter", .daemon = "r p 40 ok", .hud = "w 90 C", .fault = "eintr", .expect = OK },
    { .name = "small pieces", .opts = D "factors=hand", .daemon = "r p 40 ok", .hud = "w", .fault = "shortio", .expect = OK },
    /* Wallet token */
    { .name = "token", .opts = D "kwallet_hook", .daemon = "r ok+", .hud = "w", .expect = OK },
    { .name = "token not asked for", .opts = D, .daemon = "r ok+", .hud = "w", .expect = OK },
    { .name = "token without an end", .opts = D "kwallet_hook", .daemon = "r ok*", .expect = OK },
    { .name = "token missing", .opts = D "kwallet_hook", .daemon = "r ok", .expect = OK },
    { .name = "token with a refusal", .opts = D "kwallet_hook", .daemon = "r nomatch+", .expect = IGN },
    { .name = "token cut off", .opts = D "kwallet_hook", .daemon = "r cut:800 ok+ 30 close", .expect = IGN },
    { .name = "token, then Esc", .opts = D "kwallet_hook factors=enter", .daemon = "r ok+", .hud = "w 60 X", .expect = IGN },
    { .name = "token, then finger", .opts = D "kwallet_hook factors=finger", .daemon = "r ok+", .finger = "60 =0", .expect = OK },
    /* setcred */
    { .name = "setcred after a password", .opts = "@ debug factors=", .daemon = "r ok", .calls = "ac", .expect = IGN },
    { .name = "setcred after the face", .opts = "@ debug", .daemon = "r ok", .calls = "ac", .expect = OK },
    { .name = "setcred after a refusal", .opts = "@ debug", .daemon = "r nomatch|r ok", .calls = "ac", .expect = IGN },
    { .name = "setcred reinitialize, refresh", .opts = "@ debug factors=", .daemon = "r ok|r ok", .calls = "arf", .expect = IGN },
    { .name = "setcred delete", .opts = "@ debug factors=", .daemon = "r ok", .calls = "ad", .expect = IGN },
    { .name = "setcred, sudo changed the user", .opts = "@ debug factors=", .daemon = "r ok", .calls = "auc", .expect = IGN },
    { .name = "setcred, nobody was asked", .opts = "@ debug", .daemon = "r ok", .calls = "c", .expect = OK },
    { .name = "setcred without daemon", .opts = "@ debug factors=", .calls = "ac", .expect = IGN },
    { .name = "setcred, daemon silent", .opts = "@ debug factors=", .daemon = "r", .calls = "ac", .expect = IGN },
    { .name = "setcred, somebody else", .opts = "@ debug factors=", .daemon = "r ok", .peer = "other", .calls = "ac", .expect = IGN },
    { .name = "setcred, bad answer", .opts = "@ debug factors=", .daemon = "r badmagic ok", .calls = "ac", .expect = IGN },
    { .name = "setcred, short answer", .opts = "@ debug factors=", .daemon = "r cut:200 ok close", .calls = "ac", .expect = IGN },
    { .name = "setcred, daemon leaves", .opts = "@ debug factors=", .daemon = "close", .calls = "ac", .expect = IGN },
    { .name = "setcred without a user", .opts = "@ debug factors=", .daemon = "r ok", .user = "!", .calls = "ac", .expect = IGN },
    { .name = "setcred, user of 64 bytes", .opts = "@ debug factors=", .daemon = "r ok", .user = LONG63 "x", .calls = "ac", .expect = IGN },
    { .name = "setcred, user is an option", .opts = "@ debug factors=", .daemon = "r ok", .user = "-x", .calls = "ac", .expect = IGN },
    { .name = "setcred, small pieces", .opts = "@ debug factors=", .daemon = "r ok", .calls = "ac", .fault = "shortio", .expect = IGN },
    { .name = "setcred over ssh", .opts = "@ debug factors=", .daemon = "r ok", .calls = "ac", .env = "SSH_TTY=x", .expect = IGN },
    { .name = "three times in one process", .opts = D "factors=finger", .daemon = "r nomatch|r ok|r ok", .finger = "30 =0|30 =0|30 =0", .hud = NULL, .calls = "aaa", .expect = IGN },
    /* Command lines on the HUD; negative ones are long (see make_args) */
    { .name = "long command that fits", .opts = D, .daemon = "r ok", .hud = "w", .cmdline = -1, .expect = OK },
    { .name = "last argument cut", .opts = D, .daemon = "r ok", .hud = "w", .cmdline = -16, .expect = OK },
    { .name = "quoted argument cut", .opts = D, .daemon = "r ok", .hud = "w", .cmdline = -17, .expect = OK },
    { .name = "argument cut, another hidden", .opts = D, .daemon = "r ok", .hud = "w", .cmdline = -18, .expect = OK },
    { .name = "huge command", .opts = D, .daemon = "r ok", .hud = "w", .cmdline = -33, .expect = OK },
};

/* A module built with the panic-test feature, twice: nothing may be left behind. */
static const struct scenario PANICS[] = {
    { .name = "panic at the start", .opts = D "test_panic=auth", .hud = "w", .expect = IGN },
    { .name = "panic with everything open and a token", .opts = D "test_panic=loop kwallet_hook factors=finger,enter", .daemon = "r ok+",
      .finger = "hang", .hud = "w", .expect = IGN },
    { .name = "panic three times", .opts = D "test_panic=loop factors=finger", .daemon = "r ok|r ok|r ok", .finger = "hang|hang|hang", .calls = "aaa", .expect = IGN },
    { .name = "panic in setcred", .opts = D "test_panic=setcred", .calls = "c", .expect = OK },
};

/* Every combination of steps with every way each can go. */
static void all_steps(int workers, struct tally *t) {
    static const char *const daemons[] = { "r 30 ok", "r 30 p 60 ok", "r 30 h 60 p 60 ok", "r 30 p 60 timeout", "r 30 nomatch", "r 30 close" };
    static const char *const huds[] = { NULL, "w", "w 170 C", "w 10 C", "w 70 X", "w 70 close" };
    static const char *const fingers[] = { "10 =0", "130 =0", "50 =1" };
    int i = 0;
    for (int f = 0; f < 16; f++) for (size_t d = 0; d < 6; d++) for (size_t h = 0; h < 6; h++) for (size_t p = 0; p < 3; p++) {
        if (!(f & 2) && p > 0) continue;               /* no finger step */
        if ((f & 1) && h == 1) continue;               /* would wait for Enter for ever */
        if (i++ % workers != g_worker) continue;
        char opts[128], daemon[64];
        snprintf(opts, sizeof(opts), "@ debug timeout=100 factors=face%s%s%s%s", f & 1 ? ",enter" : "", f & 2 ? ",finger" : "",
                 f & 4 ? ",hand" : "", f & 8 ? ",turn" : "");
        snprintf(daemon, sizeof(daemon), "%s", daemons[d]);
        struct scenario s = { .name = "~steps", .opts = opts, .daemon = daemon, .hud = huds[h], .finger = fingers[p], .expect = -1 };
        /* With turn the finger may be retried for 8 seconds; the other half shows that already. */
        if ((f & 8) && p == 2) continue;
        compare(&s, t);
    }
}
