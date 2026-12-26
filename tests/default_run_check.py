#!/usr/bin/env python3
"""Default-run acceptance: a plain `bitty` opens the tiled interactive session.

Runs only on a private Xvfb display (the shared desktop is refused). It starts
the executable with no `BITTY_*` demo variables and checks, through X11
observation only:

  * a mapped window whose `_NET_WM_PID` is Bitty's own pid;
  * an interactive Fish child whose stdin is a PTY slave;
  * `XSendEvent` keys type `touch <proof>` plus Return into Bitty's window and
    the shell runs it (the file appears), so input is the real X11 path;
  * `WM_DELETE_WINDOW` reaches the session: Bitty exits 0 with empty stdout and
    stderr, the shell child is reaped and no window remains.

It also pins the two non-windowed contracts: an unset/empty `DISPLAY` exits 0
silently without attempting a window, and an unusable `DISPLAY` exits 3 with
exactly one actionable stderr line naming the display.

Usage:
  xvfb-run -a env BITTY_BENCH_PRIVATE_X=1 python3 tests/default_run_check.py [--plain] [--json]

Exit codes: 0 pass, 2 usage, 3 failed check, 4 non-private display refused.
"""

from __future__ import annotations

import argparse
import json
import os
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))

from bench.startup import check_private_display  # noqa: E402

from Xlib import X, XK, display  # noqa: E402
from Xlib.protocol import event as xevent  # noqa: E402

EXIT_OK = 0
EXIT_USAGE = 2
EXIT_FAIL = 3
EXIT_REFUSED = 4

BG_ALPHA = 179
BG_RGB = (0, 0, 19)
PROMPT_PIXEL_MIN = 300
PROMPT_COLOUR_MIN = 4
WINDOW_TIMEOUT_S = 6.0
SHELL_TIMEOUT_S = 5.0
PROMPT_TIMEOUT_S = 6.0
PROOF_TIMEOUT_S = 6.0
EXIT_TIMEOUT_S = 10.0
HEADLESS_TIMEOUT_S = 10.0
BROKEN_DISPLAY = ":404"


def walk(window):
    yield window
    for child in window.query_tree().children:
        yield from walk(child)


def find_bitty(dpy, pid):
    """Match Bitty's window by `_NET_WM_PID`, not the title.

    The session renames the window to the focused shell as soon as the first
    pane exists, so a title lookup races startup and can miss the window.
    """
    atom = dpy.intern_atom("_NET_WM_PID")
    for window in walk(dpy.screen().root):
        try:
            prop = window.get_full_property(atom, X.AnyPropertyType)
        except Exception:
            continue
        if prop is not None and len(prop.value) > 0 and int(prop.value[0]) == pid:
            return window
    return None


def mapped(window):
    try:
        return window.get_attributes().map_state == X.IsViewable
    except Exception:
        return False


def proc_stat(pid):
    """Return (comm, ppid) or None when the process is gone."""
    try:
        text = Path(f"/proc/{pid}/stat").read_text(encoding="utf-8", errors="replace")
    except (FileNotFoundError, ProcessLookupError):
        return None
    rest = text[text.rfind(")") + 1:].split()
    return text[text.find("(") + 1:text.rfind(")")], int(rest[1])


def children(pid):
    try:
        text = Path(f"/proc/{pid}/task/{pid}/children").read_text(encoding="utf-8")
    except FileNotFoundError:
        return []
    return [int(part) for part in text.split() if part.isdigit()]


def interactive_child(pid):
    """Direct child running an interactive Fish on a PTY slave, or None."""
    for child in children(pid):
        stat = proc_stat(child)
        if stat is None or stat[1] != pid:
            continue
        comm, _ = stat
        try:
            tty = os.readlink(f"/proc/{child}/fd/0")
            raw_argv0 = Path(f"/proc/{child}/cmdline").read_bytes().split(b"\0")[0]
            argv0 = Path(raw_argv0.decode("utf-8", "replace")).name
        except (FileNotFoundError, PermissionError, IndexError):
            continue
        if "/dev/pts/" in tty and (argv0 == "fish" or comm.startswith("fish")):
            return child
    return None


def wait_for(test, deadline_s, step_s=0.02):
    deadline = time.monotonic() + deadline_s
    while time.monotonic() < deadline:
        value = test()
        if value is not None:
            return value
        time.sleep(step_s)
    return None


def fail(message, plain, result=None, json_output=False):
    prefix = "[fail]" if plain else "❌"
    print(f"{prefix} {message}", file=sys.stderr)
    if json_output:
        payload = dict(result or {"ok": False})
        payload["ok"] = False
        payload["error"] = message
        print(json.dumps(payload, sort_keys=True))
    return EXIT_FAIL


def parse_pixels(data):
    """Return a pixel accessor for the window image, or None if not translucent."""
    if len(data) < 8:
        return None
    for order in ("little", "big"):
        value = int.from_bytes(data[-4:], order)
        got = (value >> 16 & 0xFF, value >> 8 & 0xFF, value & 0xFF, value >> 24)
        if got == (*BG_RGB, BG_ALPHA):
            def pixel(at, order=order):
                raw = data[at:at + 4]
                if len(raw) != 4:
                    return None
                value = int.from_bytes(raw, order)
                return (value >> 16 & 0xFF, value >> 8 & 0xFF,
                        value & 0xFF, value >> 24)
            return pixel
    return None


def text_pixels(window):
    geo = window.get_geometry()
    image = window.get_image(0, 0, geo.width, geo.height, X.ZPixmap, 0xFFFFFFFF)
    pixel = parse_pixels(image.data)
    if pixel is None:
        return None
    count = 0
    colors = set()
    for at in range(0, geo.width * geo.height * 4, 4):
        p = pixel(at)
        if p is None:
            continue
        if p[3] >= 200 and sum(p[:3]) > 500:
            count += 1
            colors.add(p[:3])
    return count, len(colors)


def prompt_ready(window):
    counts = text_pixels(window)
    # A lone white cursor block is 1 colour; a real Fish prompt paints
    # theme-coloured glyphs plus antialiased fringes.
    if counts is not None and counts[0] >= PROMPT_PIXEL_MIN and counts[1] >= PROMPT_COLOUR_MIN:
        return True
    return None


def send_key(dpy, window, keysym, delay=0.008, state=0):
    keycode = dpy.keysym_to_keycode(keysym)
    if keycode == 0:
        raise RuntimeError(f"no keycode for keysym 0x{keysym:x}")
    event = xevent.KeyPress(
        time=X.CurrentTime,
        root=dpy.screen().root,
        window=window,
        same_screen=1,
        child=X.NONE,
        root_x=0,
        root_y=0,
        event_x=0,
        event_y=0,
        state=state,
        detail=keycode,
    )
    window.send_event(event, event_mask=0, propagate=False)
    dpy.sync()
    time.sleep(delay)


def type_text(dpy, window, text):
    for ch in text:
        if ch == "\r":
            send_key(dpy, window, XK.string_to_keysym("Return"))
            continue
        keysym = XK.string_to_keysym(ch)
        if keysym == 0:
            keysym = ord(ch)
        keycode = dpy.keysym_to_keycode(keysym)
        # Shifted-level symbols (underscore, upper case) need ShiftMask.
        state = X.ShiftMask if dpy.keycode_to_keysym(keycode, 0) != keysym else 0
        send_key(dpy, window, keysym, state=state)


def send_delete(dpy, window):
    protocols = dpy.intern_atom("WM_PROTOCOLS")
    delete = dpy.intern_atom("WM_DELETE_WINDOW")
    event = xevent.ClientMessage(
        window=window,
        client_type=protocols,
        data=(32, [delete, X.CurrentTime, 0, 0, 0]),
    )
    window.send_event(event, event_mask=0, propagate=False)
    dpy.sync()


def private_env(tmp):
    """A private HOME so Fish never loads the owner's real configuration."""
    home = tmp / "home"
    (home / ".config").mkdir(parents=True, exist_ok=True)
    (home / ".local" / "state").mkdir(parents=True, exist_ok=True)
    (home / ".cache").mkdir(exist_ok=True)
    sandbox = home / "tmp"
    sandbox.mkdir(exist_ok=True)
    env = {
        k: v
        for k, v in os.environ.items()
        if not k.startswith("BITTY_") and k not in ("TMUX", "TMUX_PANE")
    }
    env.update(
        {
            "HOME": str(home),
            "XDG_CONFIG_HOME": str(home / ".config"),
            "XDG_DATA_HOME": str(home / ".local" / "share"),
            "XDG_STATE_HOME": str(home / ".local" / "state"),
            "XDG_CACHE_HOME": str(home / ".cache"),
            "TMPDIR": str(sandbox),
            "TERM": "xterm-256color",
        }
    )
    return env


def run_captured(binary, env, timeout_s):
    """Run the binary without a window expectation; return (rc, out, err)."""
    proc = subprocess.run(
        [str(binary)],
        env=env,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        timeout=timeout_s,
    )
    return proc.returncode, proc.stdout, proc.stderr


def stop_case(bitty, seen):
    if bitty.poll() is None:
        bitty.terminate()
        try:
            bitty.wait(timeout=3)
        except subprocess.TimeoutExpired:
            bitty.kill()
            bitty.wait(timeout=3)
    for child in seen:
        stat = proc_stat(child)
        if stat is not None and stat[1] == bitty.pid:
            try:
                os.kill(child, signal.SIGKILL)
            except ProcessLookupError:
                pass


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="Check that a plain `bitty` opens the interactive session.",
        epilog="example: xvfb-run -a env BITTY_BENCH_PRIVATE_X=1 python3 tests/default_run_check.py",
    )
    parser.add_argument("--binary", default=str(ROOT / "target" / "bitty"),
                        help="Bitty executable (default: target/bitty)")
    parser.add_argument("--json", action="store_true", help="print one JSON result object")
    parser.add_argument("--plain", action="store_true", help="ASCII output instead of glyphs")
    args = parser.parse_args(argv)

    binary = Path(args.binary)
    if not binary.is_file():
        print(f"[usage] missing Bitty executable: {binary}", file=sys.stderr)
        return EXIT_USAGE

    ok, message = check_private_display()
    if not ok:
        print(message, file=sys.stderr)
        return EXIT_REFUSED
    if not args.plain and not args.json:
        print(f"🔒 {message}", file=sys.stderr)

    tmp = Path(tempfile.mkdtemp(prefix="bitty-default-run-"))
    dpy = display.Display()
    result = {"ok": False, "binary": str(binary), "steps": {}, "error": None}
    seen = []
    bitty = None
    try:
        env = private_env(tmp)
        proof = tmp / "typed-proof"
        bitty = subprocess.Popen(
            [str(binary)],
            env=env,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        result["steps"]["pid"] = bitty.pid

        window = wait_for(lambda: find_bitty(dpy, bitty.pid), WINDOW_TIMEOUT_S)
        if window is None:
            code = bitty.poll()
            if code is not None:
                return fail(f"Bitty exited before opening a window ({code})", args.plain,
                            result, args.json)
            return fail("Bitty window never appeared", args.plain, result, args.json)
        if not mapped(window):
            return fail("Bitty window exists but is not mapped", args.plain, result, args.json)
        result["steps"]["window_mapped_from_pid"] = True

        child = wait_for(lambda: interactive_child(bitty.pid), SHELL_TIMEOUT_S)
        if child is None:
            if bitty.poll() is not None:
                return fail(f"Bitty exited before spawning a shell ({bitty.returncode})",
                            args.plain, result, args.json)
            return fail("interactive Fish child on a PTY never appeared", args.plain,
                        result, args.json)
        seen.append(child)
        result["steps"]["interactive_shell"] = {
            "pid": child,
            "tty": os.readlink(f"/proc/{child}/fd/0"),
        }

        # Fish must paint its prompt before synthetic keys are meaningful; a
        # cold Xvfb start otherwise loses the typed command.
        if wait_for(lambda: prompt_ready(window), PROMPT_TIMEOUT_S) is None:
            return fail("Fish never painted a prompt before keyboard input",
                        args.plain, result, args.json)

        command = f"touch {proof}"
        attempts = 0
        for attempt in (1, 2):
            attempts = attempt
            type_text(dpy, window, command + "\r")
            if wait_for(lambda: proof.exists() or None, PROOF_TIMEOUT_S) is not None:
                break
            if attempt == 1:
                # One synthetic send is occasionally dropped on a cold display;
                # cancel the partial line and retype, as a user would.
                send_key(dpy, window, XK.string_to_keysym("c"), state=X.ControlMask)
                time.sleep(0.2)
        if not proof.exists():
            return fail("typed X11 input never ran in the shell (no proof file)",
                        args.plain, result, args.json)
        result["steps"]["typed_proof"] = {"path": str(proof), "attempts": attempts}

        send_delete(dpy, window)
        try:
            out, err = bitty.communicate(timeout=EXIT_TIMEOUT_S)
        except subprocess.TimeoutExpired:
            return fail("Bitty did not exit after WM_DELETE_WINDOW", args.plain, result, args.json)
        if bitty.returncode != 0:
            return fail(f"Bitty exit status {bitty.returncode}, want 0", args.plain,
                        result, args.json)
        result["steps"]["exit_zero_on_close"] = 0
        if out != b"" or err != b"":
            return fail(f"Bitty printed output (stdout={len(out)}B stderr={len(err)}B), "
                        "want silence", args.plain, result, args.json)
        result["steps"]["empty_output"] = {"stdout_bytes": len(out), "stderr_bytes": len(err)}

        if proc_stat(child) is not None:
            return fail(f"shell child {child} still alive after exit (orphan)",
                        args.plain, result, args.json)
        result["steps"]["child_reaped"] = True
        if find_bitty(dpy, bitty.pid) is not None:
            return fail("Bitty window still mapped after exit", args.plain, result, args.json)
        result["steps"]["window_gone"] = True

        # Headless: no display means the bootstrap contract, not a window.
        headless = dict(env)
        headless.pop("DISPLAY", None)
        code, out, err = run_captured(binary, headless, HEADLESS_TIMEOUT_S)
        if code != 0 or out != b"" or err != b"":
            return fail(f"headless run rc {code} stdout={len(out)}B stderr={len(err)}B, "
                        "want rc 0 and silence", args.plain, result, args.json)
        result["steps"]["headless_rc0_silent"] = True

        # A display that cannot be reached must fail loudly, not silently.
        broken = dict(env)
        broken["DISPLAY"] = BROKEN_DISPLAY
        code, out, err = run_captured(binary, broken, HEADLESS_TIMEOUT_S)
        if code != 3:
            return fail(f"broken display rc {code}, want 3", args.plain, result, args.json)
        lines = [line for line in err.decode("utf-8", "replace").splitlines() if line.strip()]
        if out != b"" or len(lines) != 1:
            return fail(f"broken display stdout={len(out)}B stderr lines={len(lines)}, "
                        "want one stderr line", args.plain, result, args.json)
        if BROKEN_DISPLAY not in lines[0]:
            return fail(f"broken display line does not name the display: {lines[0]!r}",
                        args.plain, result, args.json)
        result["steps"]["broken_display_rc3_one_line"] = lines[0]

        result["ok"] = True
        if args.json:
            print(json.dumps(result, sort_keys=True))
        else:
            for name in (
                "window_mapped_from_pid",
                "interactive_shell",
                "typed_proof",
                "exit_zero_on_close",
                "empty_output",
                "child_reaped",
                "window_gone",
                "headless_rc0_silent",
                "broken_display_rc3_one_line",
            ):
                print(f"[ok] {name}")
        return EXIT_OK
    except subprocess.TimeoutExpired:
        return fail("Bitty did not exit in time", args.plain, result, args.json)
    finally:
        if bitty is not None:
            stop_case(bitty, seen)
        try:
            dpy.close()
        except Exception:
            pass
        for leftover in tmp.glob("*"):
            if leftover.is_dir():
                continue
            leftover.unlink(missing_ok=True)
        try:
            tmp.rmdir()
        except OSError:
            pass


if __name__ == "__main__":
    raise SystemExit(main())
