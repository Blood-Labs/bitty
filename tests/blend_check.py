#!/usr/bin/env python3
"""Wallpaper-blend acceptance: the compositor shows the wallpaper through Bitty.

Runs only on a private Xvfb display (the shared desktop is refused). It paints a
root-sized green pixmap and publishes it as `_XROOTPMAP_ID`, launches the window
demo, and checks the pixel at screen centre:

  * with no compositor, the pixel is Bitty's premultiplied background
    (0, 0, 19), so the wallpaper is hidden;
  * once a compositor owns `_NET_WM_CM_S0`, the pixel becomes 30% wallpaper
    (0, 76, 19), within 2 per channel;
  * the same Bitty process blends again after the compositor is SIGKILLed and
    restarted.

`--compositor CMD` is split with shlex and defaults to
`picom --config /dev/null --backend xrender`. It is also the acceptance gate
for a future Blood compositor: pass `--compositor '<new binary>'`.

Exit codes: 0 pass, 2 usage, 3 failed check, 4 non-private display refused.
"""

from __future__ import annotations

import argparse
import os
import shlex
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))

from bench.startup import check_private_display  # noqa: E402

from Xlib import X, Xatom, display  # noqa: E402

EXIT_OK = 0
EXIT_USAGE = 2
EXIT_FAIL = 3
EXIT_REFUSED = 4

DEFAULT_COMPOSITOR = "picom --config /dev/null --backend xrender"
DEMO_MS = 20000
WALLPAPER_RGB = (0, 255, 0)
PLAIN_RGB = (0, 0, 19)
BLEND_RGB = (0, 76, 19)
BLEND_TOLERANCE = 2
POLL_SECONDS = 5.0
CM_ATOM = "_NET_WM_CM_S0"


def walk(window):
    yield window
    for child in window.query_tree().children:
        yield from walk(child)


def find_bitty(root):
    for window in walk(root):
        try:
            name = window.get_wm_name()
        except Exception:
            continue
        if name in ("Bitty", b"Bitty"):
            return window
    return None


def pixel(window, x, y):
    """One RGBA pixel; python-xlib returns str for bytes that decode as UTF-8."""
    image = window.get_image(x, y, 1, 1, X.ZPixmap, 0xFFFFFFFF)
    data = image.data
    if not isinstance(data, (bytes, bytearray)):
        data = data.encode("latin-1")
    if len(data) != 4:
        return None
    for order in ("little", "big"):
        value = int.from_bytes(data, order)
        return (value >> 16 & 0xFF, value >> 8 & 0xFF, value & 0xFF, value >> 24)
    return None


def near(rgba, rgb, tolerance=0):
    if rgba is None:
        return False
    return all(abs(a - b) <= tolerance for a, b in zip(rgba[:3], rgb))


def compositor_owner(dpy):
    owner = dpy.get_selection_owner(dpy.intern_atom(CM_ATOM))
    return owner not in (None, 0) and getattr(owner, "id", 0) != 0


def wallpaper(dpy, screen):
    """A root-sized depth-24 green pixmap published as `_XROOTPMAP_ID`."""
    pixmap = screen.root.create_pixmap(
        screen.width_in_pixels, screen.height_in_pixels, screen.root_depth
    )
    gc = pixmap.create_gc()
    gc.change(foreground=(WALLPAPER_RGB[0] << 16) | (WALLPAPER_RGB[1] << 8) | WALLPAPER_RGB[2])
    pixmap.fill_rectangle(gc, 0, 0, screen.width_in_pixels, screen.height_in_pixels)
    dpy.sync()
    screen.root.change_property(dpy.intern_atom("_XROOTPMAP_ID"), Xatom.PIXMAP, 32, [pixmap.id])
    dpy.sync()
    return pixmap, gc


def fail(message, plain):
    prefix = "[fail]" if plain else "❌"
    print(f"{prefix} {message}", file=sys.stderr)
    return EXIT_FAIL


def stop(proc):
    if proc is not None and proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            proc.kill()
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                pass


def start_compositor(argv, env, log_path):
    log = open(log_path, "w", encoding="utf-8")
    try:
        return subprocess.Popen(
            argv, env=env, stdout=subprocess.DEVNULL, stderr=log,
        )
    finally:
        log.close()


def wait_blend(dpy, screen, compositor, plain):
    """Poll until the compositor owns the selection and blends, or name the fault."""
    deadline = time.monotonic() + POLL_SECONDS
    centre = (screen.width_in_pixels // 2, screen.height_in_pixels // 2)
    got = None
    while time.monotonic() < deadline:
        dpy.sync()
        got = pixel(screen.root, *centre)
        if compositor_owner(dpy) and near(got, BLEND_RGB, BLEND_TOLERANCE):
            return True, got
        if compositor.poll() is not None:
            return fail(f"compositor exited before blending ({compositor.returncode})", plain), got
        time.sleep(0.05)
    if not compositor_owner(dpy):
        return fail(f"no compositor owns {CM_ATOM}", plain), got
    return fail(f"screen centre pixel {got}, want wallpaper blend {BLEND_RGB} within "
                f"{BLEND_TOLERANCE} per channel", plain), got


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="Check that a compositor blends the wallpaper through Bitty.",
        epilog="example: xvfb-run -a env BITTY_BENCH_PRIVATE_X=1 "
               "python3 tests/blend_check.py --plain",
    )
    parser.add_argument("--binary", default=str(ROOT / "target" / "bitty"),
                        help="Bitty executable (default: target/bitty)")
    parser.add_argument("--compositor", default=DEFAULT_COMPOSITOR,
                        help=f"compositor command (default: '{DEFAULT_COMPOSITOR}')")
    parser.add_argument("--plain", action="store_true", help="ASCII output without glyphs")
    args = parser.parse_args(argv)

    binary = Path(args.binary)
    if not binary.is_file():
        print(f"[usage] missing Bitty executable: {binary}", file=sys.stderr)
        return EXIT_USAGE
    try:
        compositor_argv = shlex.split(args.compositor)
    except ValueError as exc:
        print(f"[usage] cannot split --compositor: {exc}", file=sys.stderr)
        return EXIT_USAGE
    if not compositor_argv:
        print("[usage] --compositor is empty", file=sys.stderr)
        return EXIT_USAGE

    ok, message = check_private_display()
    if not ok:
        print(message, file=sys.stderr)
        return EXIT_REFUSED
    if not args.plain:
        print(f"🔒 {message}", file=sys.stderr)

    env = dict(os.environ)
    env["BITTY_WINDOW_DEMO_MS"] = str(DEMO_MS)
    tmp = Path(tempfile.mkdtemp(prefix="bitty-blend-"))
    bitty = None
    compositor = None
    dpy = display.Display()
    try:
        screen = dpy.screen()
        wallpaper_pixmap, wallpaper_gc = wallpaper(dpy, screen)
        centre = (screen.width_in_pixels // 2, screen.height_in_pixels // 2)

        bitty = subprocess.Popen(
            [str(binary)], env=env, stdout=subprocess.DEVNULL,
            stderr=open(tmp / "bitty.log", "w", encoding="utf-8"),
        )

        deadline = time.monotonic() + POLL_SECONDS
        window = None
        while time.monotonic() < deadline:
            dpy.sync()
            window = find_bitty(screen.root)
            if window is not None:
                break
            if bitty.poll() is not None:
                return fail(f"Bitty exited before opening a window ({bitty.returncode})", args.plain)
            time.sleep(0.02)
        if window is None:
            return fail("Bitty window never appeared", args.plain)

        deadline = time.monotonic() + POLL_SECONDS
        got = None
        while time.monotonic() < deadline:
            dpy.sync()
            got = pixel(screen.root, *centre)
            if near(got, PLAIN_RGB):
                break
            if bitty.poll() is not None:
                return fail(f"Bitty exited before painting its background ({bitty.returncode})",
                            args.plain)
            time.sleep(0.02)
        if not near(got, PLAIN_RGB):
            return fail(f"screen centre pixel {got} without a compositor, want {PLAIN_RGB}",
                        args.plain)

        compositor = start_compositor(compositor_argv, env, tmp / "compositor.log")
        result, got = wait_blend(dpy, screen, compositor, args.plain)
        if result is not True:
            return result
        if bitty.poll() is not None:
            return fail(f"Bitty exited before the compositor restart ({bitty.returncode})",
                        args.plain)

        compositor.kill()
        compositor.wait(timeout=3)
        deadline = time.monotonic() + POLL_SECONDS
        while time.monotonic() < deadline and compositor_owner(dpy):
            dpy.sync()
            time.sleep(0.02)
        if compositor_owner(dpy):
            return fail(f"a killed compositor still owns {CM_ATOM}", args.plain)

        compositor = start_compositor(compositor_argv, env, tmp / "compositor-2.log")
        result, got = wait_blend(dpy, screen, compositor, args.plain)
        if result is not True:
            return result
        if bitty.poll() is not None:
            return fail(f"Bitty exited during the compositor restart ({bitty.returncode})",
                        args.plain)

        if args.plain:
            print("[ok] wallpaper blends through Bitty and survives a compositor restart")
        else:
            print("✅ wallpaper blends through Bitty and survives a compositor restart")
        return EXIT_OK
    except RuntimeError as exc:
        return fail(str(exc), args.plain)
    finally:
        stop(compositor)
        stop(bitty)
        try:
            dpy.close()
        except Exception:
            pass
        for name in ("bitty.log", "compositor.log", "compositor-2.log"):
            (tmp / name).unlink(missing_ok=True)
        tmp.rmdir()


if __name__ == "__main__":
    raise SystemExit(main())
