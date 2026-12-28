#!/usr/bin/env bash
# Native ARM64 Unturned Dedicated Server launcher (Unity/Mono/PhysX/Steamworks 100% native ARM64)
# Usage:
#   ./ServerHelper_NativeARM64.sh +InternetServer/MyServer
#   ./ServerHelper_NativeARM64.sh +LanServer/MyServer
#
# Optional environment variables:
#   UA_BATTLEYE_BRIDGE=1      Enable optional BattlEye via lightweight box64 sidecar (default: 0)
#   STEAM_API_DEBUG=1         Enable verbose Steamworks/GNS/P2P/BattlEye debug logs (default: 0)
#   STEAM_ICE_PORT_RANGE=a-b  Optional: bind Server Code ICE to open UDP ports instead of TURN
#   STEAM_TURN_SERVER=...     Optional custom TURN relay (e.g. turn:host:3478) for zero-port-forwarding Server Codes
#   STEAM_TURN_USER=...       Optional TURN username
#   STEAM_TURN_PASS=...       Optional TURN password
#   STEAM_STUN_SERVERS=...    Optional custom comma-separated STUN server list
set -euo pipefail

UNTURNED_NATIVE_DIR="${UNTURNED_NATIVE_DIR:-$HOME/unturned_native}"
UA_HOST_BIN="${UA_HOST_BIN:-$HOME/unity_arm_research/portmaster-unity/runtime/host/out/arm64/ua_host}"

export TERM="${TERM:-xterm}"
export UA_EGL_PBUFFER=1
export EGL_PLATFORM=surfaceless
export LIBGL_ALWAYS_SOFTWARE=1
export ANDROID_SLES_OUTPUT=none
export ANDROID_WINDOW_SIZE=64x64
export UA_TICK_HZ="${UA_TICK_HZ:-50}"
export UA_UNITY_PLATFORM=43
export UA_UNITY_BATCHMODE=1
export UA_MONO64_MANAGED="$UNTURNED_NATIVE_DIR/Managed"
export UA_UNITY_ARGS="-batchmode -nographics -ThreadedConsole $*"
export UA_BATTLEYE_BRIDGE="${UA_BATTLEYE_BRIDGE:-0}"
export UA_BE_SIDECAR_BIN="${UA_BE_SIDECAR_BIN:-$UNTURNED_NATIVE_DIR/bin/beserver_sidecar_x64}"
export UA_BOX64_BIN="${UA_BOX64_BIN:-$HOME/box64/build/box64}"

# Save & restore terminal settings on exit so Mono's -ThreadedConsole doesn't leave typed text invisible
ORIG_STTY=""
if [ -t 0 ]; then
    ORIG_STTY="$(stty -g 2>/dev/null || true)"
fi
restore_tty() {
    if [ -n "$ORIG_STTY" ]; then
        stty "$ORIG_STTY" 2>/dev/null || stty sane 2>/dev/null || true
    elif [ -t 0 ]; then
        stty sane 2>/dev/null || true
    fi
}
trap restore_tty EXIT

# When no custom TURN relay (or explicit ICE port range) is configured, run via a tiny PTY wrapper
# so Mono -ThreadedConsole keeps a real TTY (interactive commands work) AND a yellow warning is
# printed directly underneath Unturned's closing Server Code slash banner.
if [ -z "${STEAM_TURN_SERVER:-}${STEAM_TURN_SERVERS:-}${STEAM_ICE_PORT_RANGE:-}${STEAM_ICE_PORT_MIN:-}" ] && command -v python3 >/dev/null 2>&1; then
    python3 -u -c '
import errno, fcntl, os, pty, select, signal, sys, termios, tty

cmd = sys.argv[1:]
is_tty = os.isatty(0) and os.isatty(1)
nl_seq = b"\r\n" if is_tty else b"\n"
WARN = (
    b"\033[1;33m[WARNING] Server Code will not work because no custom TURN relay is configured." + nl_seq +
    b"          Set STEAM_TURN_SERVER (and STEAM_TURN_USER / STEAM_TURN_PASS) for zero-port-forwarding Server Codes," + nl_seq +
    b"          or set STEAM_ICE_PORT_RANGE=<min>-<max> if using open UDP ports.\033[0m" + nl_seq
)
SLASHES = b"//////////////////////////////////////////////////////"

master, slave = pty.openpty()

def sync_winsize(*_):
    if is_tty:
        try:
            ws = fcntl.ioctl(0, termios.TIOCGWINSZ, b"\x00" * 8)
            fcntl.ioctl(master, termios.TIOCSWINSZ, ws)
        except OSError:
            pass

sync_winsize()
if is_tty:
    signal.signal(signal.SIGWINCH, sync_winsize)

pid = os.fork()
if pid == 0:
    os.close(master)
    os.setsid()
    try:
        fcntl.ioctl(slave, termios.TIOCSCTTY, 0)
    except OSError:
        pass
    os.dup2(slave, 0)
    os.dup2(slave, 1)
    os.dup2(slave, 2)
    if slave > 2:
        os.close(slave)
    os.execv(cmd[0], cmd)
    os._exit(127)

os.close(slave)
orig_termios = None
signal.signal(signal.SIGTERM, lambda *_: os.kill(pid, signal.SIGTERM))
if is_tty:
    try:
        orig_termios = termios.tcgetattr(0)
        tty.setraw(0)
    except termios.error:
        orig_termios = None
else:
    signal.signal(signal.SIGINT, lambda *_: os.kill(pid, signal.SIGINT))

def write_all(fd, data):
    mv = memoryview(data)
    while mv:
        n = os.write(fd, mv)
        mv = mv[n:]

seen_code = False
warned = False
buf = b""
stdin_open = True

try:
    while True:
        rfds = [master] + ([0] if stdin_open else [])
        try:
            r, _, _ = select.select(rfds, [], [])
        except InterruptedError:
            continue
        if 0 in r:
            try:
                inp = os.read(0, 4096)
            except OSError:
                inp = b""
            if not inp:
                stdin_open = False
            else:
                try:
                    write_all(master, inp)
                except OSError:
                    break
        if master in r:
            try:
                chunk = os.read(master, 4096)
            except OSError as e:
                if e.errno == errno.EIO:
                    break
                raise
            if not chunk:
                break
            if warned:
                write_all(1, chunk)
                continue
            buf += chunk
            if not seen_code:
                sc = buf.find(b"Server Code:")
                if sc == -1:
                    write_all(1, chunk)
                    if len(buf) > 128:
                        buf = buf[-128:]
                    continue
                seen_code = True
                buf = buf[sc + len(b"Server Code:"):]
            idx = buf.find(SLASHES)
            if idx != -1:
                nl = buf.find(b"\n", idx + len(SLASHES))
                if nl != -1:
                    tail_after_nl = len(buf) - (nl + 1)
                    cut = len(chunk) - tail_after_nl
                    if cut > 0:
                        write_all(1, chunk[:cut])
                    write_all(1, WARN)
                    if cut < len(chunk):
                        write_all(1, chunk[cut:])
                    warned = True
                    buf = b""
                    continue
            write_all(1, chunk)
            if len(buf) > 1024:
                buf = buf[-256:]
finally:
    if orig_termios is not None:
        try:
            termios.tcsetattr(0, termios.TCSADRAIN, orig_termios)
        except termios.error:
            pass
    os.close(master)

_, status = os.waitpid(pid, 0)
if os.WIFEXITED(status):
    sys.exit(os.WEXITSTATUS(status))
sys.exit(128 + os.WTERMSIG(status) if os.WIFSIGNALED(status) else 1)
' "$UA_HOST_BIN" "$UNTURNED_NATIVE_DIR"
else
    "$UA_HOST_BIN" "$UNTURNED_NATIVE_DIR"
fi
