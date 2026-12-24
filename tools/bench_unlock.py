#!/usr/bin/env python3
"""Time real face-only checks by the running fastfaced, as its caller sees them.

    python3 tools/bench_unlock.py [--warm] [runs=12] [user]

Uses the cameras: sit in front of them. Each run waits until USB has suspended the cameras,
so that every start is a cold one. With --warm it first asks for the cameras to be started, as
fastface-hud does when the display of the locked laptop turns on, and checks the face 2 s later; the daemon
allows that about every 30 s, so 12 runs take about 6 minutes. Stops at the first check that is not accepted, so it cannot
add up to a lockout.
"""
import getpass, glob, os, socket, statistics, struct, sys, time

SOCKET = os.environ.get("FF_SOCKET", "/run/fastface/fastfaced.sock")
REQ = struct.Struct("=IHHII64s")
RESP = struct.Struct("=IHHIIIIIffII256s256s64s128s128s")
MAGIC, VERSION, VERIFY, WARM, OK, BUSY = 0x46415354, 1, 2, 10, 0, 6


def cameras_asleep():
    states = []
    for dev in glob.glob("/sys/class/video4linux/video*/device"):
        with open(os.path.join(os.path.realpath(dev), "..", "power", "runtime_status")) as f:
            states.append(f.read().strip())
    return bool(states) and all(s == "suspended" for s in states)


def ask(kind, user, keep=None):
    s = socket.socket(socket.AF_UNIX)
    try:
        t0 = time.monotonic()
        s.connect(SOCKET)
        s.sendall(REQ.pack(MAGIC, VERSION, kind, 0, 4000, user.encode()))
        data = b""
        while len(data) < RESP.size:
            part = s.recv(RESP.size - len(data))
            if not part:
                sys.exit("fastfaced closed the connection")
            data += part
        ms = (time.monotonic() - t0) * 1000
    finally:
        if keep is None:
            s.close()
        else:
            keep.append(s)
    r = RESP.unpack(data)
    return ms, r[2], r[6], r[7], r[11], r[15].split(b"\0")[0].decode()


def warm(user):
    """The cameras stay on while the returned connection is open and a face is in view."""
    for _ in range(300):
        connection = []
        _, status, *_, message = ask(WARM, user, connection)
        if status == OK:
            time.sleep(2)
            return connection
        connection[0].close()
        if status != BUSY:
            break
        time.sleep(1)
    sys.exit(f"could not start the cameras early: {message}")


def main():
    args = [a for a in sys.argv[1:] if a != "--warm"]
    warmed = len(args) < len(sys.argv) - 1
    runs = int(args[0]) if args else 12
    user = args[1] if len(args) > 1 else getpass.getuser()
    times = []
    for i in range(runs):
        time.sleep(3)
        for _ in range(100):
            if cameras_asleep():
                break
            time.sleep(0.2)
        else:
            sys.exit("the cameras never went to sleep; is something else using them?")
        if warmed:
            connection = warm(user)
        ms, status, daemon_ms, frames, ir_only, message = ask(VERIFY, user)
        if warmed:
            connection[0].close()
        print(f"{i + 1:2d}  {ms:6.0f} ms  (daemon {daemon_ms} ms, {frames} frames"
              f"{', dark' if ir_only else ''})  {message}", flush=True)
        if status != OK:
            sys.exit("not accepted; stopping")
        times.append(ms)
    print(f"{runs} {'warm' if warmed else 'cold'} runs: median {statistics.median(times):.0f} ms, best {min(times):.0f} ms, "
          f"worst {max(times):.0f} ms, under 500 ms: {sum(t < 500 for t in times)}/{runs}")


if __name__ == "__main__":
    main()
