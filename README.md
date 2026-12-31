# Bitty

**A transparent, spiral-tiled terminal written in Blood, measured against Kitty's startup — installed
side by side, so your current terminal stays the default.**

[Build](#build) · [Install](#install-side-by-side) · [Benchmarks](#benchmarks) · [Performance evidence](docs/performance.md) · [Plan](plans/bitty.md) · [License](#license)

There is no screenshot in this repo: every graphical check runs on a private Xvfb display, so the shots would not show what you get. The acceptance harnesses below are the evidence instead.

## Why it exists

Bitty is a side-by-side experiment, not a replacement: it installs as its own `bitty` executable,
leaves Kitty and i3 untouched, and asks whether it can put a usable Fish prompt on screen faster
than Kitty. It is aimed at tiling-window-manager users who want translucent, tiled shells without
changing their terminal, and at developers curious how far Blood can carry a real X11 application.
Build, side-by-side install, benchmark protocol, acceptance harnesses and known limits all live in
tracked files, with the full evidence log in [`plans/bitty.md`](plans/bitty.md).

## What works today

Every implementation card through `optimize` has landed and is independently verified: the
transparent X11 window, interactive Fish sessions over a PTY, VT rendering through Xft, input and
tmux forwarding, appearance parity, scrollback and clipboard, spiral tiling, Kitty PNG previews,
`BITTY_GRAPHICS` export, compile-time profiles and the measured startup optimization. The `delivery`
card adds these docs, the side-by-side installer and the fixture provenance note. A plain `bitty` is
the interactive entry: with a usable `DISPLAY` it opens the tiled Fish session and runs until you close
the window or exit the last shell, then exits 0 with no output. An unusable `DISPLAY` exits 3 with one
actionable stderr line, a host without `DISPLAY` keeps the silent bootstrap exit 0, and
`BITTY_SESSION_DEMO_MS=<ms>` is the bounded verification mode with its JSON diagnostics.

| Area | Behaviour |
|---|---|
| Window | 32-bit ARGB visual, 70% background opacity, opaque text, pywal Kitty palette, white cursor, Blood-red pane outline, Hack Nerd Font Mono 19 pt |
| Layout | Deterministic halving-spiral tiling with a one-row tab strip; the strip hides when one shell remains |
| Shells | Fish on a private PTY per tile; reaping on close, resize and window exit |
| Input | Keyboard, mouse, focus reports, bracketed paste and terminal replies routed through the VT |
| Shortcuts | `Alt+W` new, `Alt+P`/`N` prev/next, `Alt+H/J/K/L` directional focus, `Alt+A` rename, `Alt+Q` close, `Ctrl+Left/Right` reorder, `Ctrl+Shift+R` rename alternate, `Alt+Right` focus-right; tmux translation when tmux owns the foreground |
| History | 500,000-line lazy scrollback, selection, PRIMARY/CLIPBOARD copy, `Ctrl+Shift+C`/`V`, middle-click paste, Kitty-shaped scrollbar |
| Images | Kitty PNG protocol (direct and `t=f` file transfer) with bounded decoding through libpng |
| Profiles | `daily` keeps PNG and clipboard; `minimal` links neither libpng nor zlib |
| tmux | Existing bindings, modified wheels, `Ctrl+Shift+C` -> `ESC[99~`, and a clean detach survive when tmux owns the pane |

**One honest gap:** the release gate has only been measured on private Xvfb displays with a synthetic
Fish prompt and title. The plan requires the owner's real desktop, normal Fish configuration,
i3/picom and randomized fresh launches before the speed target can be claimed; the release-gate and
blocking-idle boxes stay open. See [`docs/performance.md`](docs/performance.md).

## Tech stack and why chosen

| Layer | Evidence in this repo | Why chosen |
|---|---|---|
| Blood 0.0.25 | `workspace.blood` pins `toolchain: "0.0.25"`; `app/` is Blood | Compile-time configuration and no runtime framework keep the executable small and the startup path short, which is the budget this project is trying to win. |
| X11 with an ARGB visual | `app/window.blood`, `native/x11.c` | Transparency already works on the target desktop, and an ARGB window needs no compositor shim of its own. |
| Xft and XRender | `native/render.c` | Cached glyphs and XRender compositing are the cheapest path to crisp text over a translucent background. |
| Blood VT and Blood PTY | `vendor/vt`, `vendor/pty`, pinned by `scripts/vendor` | Reusing the emulator and PTY lifecycle avoids writing a second terminal state machine and its escape-sequence bugs. |
| libpng | `native/png.c`, linked only by the daily profile | Bounded, validated PNG decoding keeps malformed image payloads from becoming memory bugs. |
| clang-19 | `scripts/build` resolves `$BLOOD_CC`, then `clang` on `PATH`, then the newest `/usr/lib/llvm-*/bin/clang` | Native code generation with an actionable failure when no compiler exists. |

## Build

Prerequisites: Blood 0.0.25 on `PATH`, clang 16+ (or `BLOOD_CC`), `rsync` for the minimal profile, and X11/Xft/XRender development libraries. From the checkout:

```bash
export PATH="$HOME/.blood/bin:$PATH"
scripts/build                 # daily release build -> target/bitty
scripts/build --check         # build, run it, require exit 0 with silent output
scripts/build --profile minimal --check
```

If the installed `blood` is newer than the checkout pin, it refuses the 0.0.25 `toolchain` pin. Either raise the pin in `workspace.blood` deliberately, or select the pinned toolchain for the command:

```bash
BLOOD_TOOLCHAIN=0.0.25 scripts/build --check
BLOOD_TOOLCHAIN=0.0.25 blood test
```

`scripts/build` exit codes are `0` success, `2` usage and `3` build or smoke failure. `--dev`, `--json`, `--quiet`, `--plain`, `--details`, `-o PATH` and `--profile daily|minimal` are documented in `scripts/build --help`.

## Install side-by-side

Installation copies one executable and a hash manifest into a user-local prefix. It never edits Kitty,
i3, shell or compositor configuration, so your current terminal stays the default.

```bash
scripts/install                          # ~/.local/bin/bitty + ~/.local/share/bitty/manifest
scripts/install --prefix DIR --check     # verify the binary and prefix, write nothing
scripts/install --dry-run                # print the plan, write nothing
scripts/install --json                   # machine-readable result
```

`scripts/install` refuses to overwrite a `bin/bitty` it did not install unless `--force` is passed,
verifies the copied hash against the manifest, and exits `0` success, `2` usage or `3` refusal/failure.
Its smoke run, like `scripts/build --check`, runs without `DISPLAY`, so it never opens the interactive
session or hangs on a live desktop. Run the installed binary; it opens the tiled interactive session
until you close the window:

```bash
~/.local/bin/bitty
BITTY_SESSION_DEMO_MS=3600000 ~/.local/bin/bitty   # bounded demo mode
```

`app/config.blood` owns the font family, 19 pt size, zoom step and 70% opacity; `app/theme.blood`
owns the background, foreground, cursor and ANSI colours plus Blood's red pane outline. Background,
foreground and cursor stay on the live Kitty palette, while the focused pane outline uses Bloodwork's
`--red` `#ea2a43` from the local site. Change either file, rebuild, and the private-Xvfb acceptance
harness (`tests/appearance_check.py`, see [`docs/smoke-tests.md`](docs/smoke-tests.md)) fails if the
palette drifts from the live Kitty files or the outline drifts from Blood's red.

## Benchmarks

The benchmark measures Kitty, st and Bitty from spawn to a visible, responsive Fish prompt on a
private Xvfb display, rejecting blank-window false positives:

```bash
scripts/bench --xvfb --self-check                 # unit + smoke checks
scripts/bench --xvfb --samples 5 --plain          # short evidence run
scripts/bench --xvfb --samples 100 --terminals kitty,bitty --json .harness/bitty/bench/run.json --plain
```

Automated measurement refuses a non-private display with exit `4`; `--real-desktop` is refused by
design. Methodology, the release-gate table, measured private-Xvfb numbers, the optimization
experiment and the manual real-desktop protocol live in [`docs/performance.md`](docs/performance.md).

## Checks

```bash
env -u DISPLAY blood check
env -u DISPLAY blood test
env -u DISPLAY blood lint
env -u DISPLAY scripts/build --check --json
scripts/check --plain --json            # both compile-time profiles, 15 steps
scripts/vendor --check                  # vendored PTY/VT/token digests
```

GUI acceptance harnesses each need a private Xvfb and the private marker; `docs/smoke-tests.md`
lists every command with its expected result:

```bash
xvfb-run -a env BITTY_BENCH_PRIVATE_X=1 python3 tests/fibonacci_check.py --plain
xvfb-run -a env BITTY_BENCH_PRIVATE_X=1 tests/tmux.sh --plain
env -u DISPLAY python3 tests/delivery_check.py --plain
```

## Profiles

`--profile daily` is the full daily-driver build with PNG images and clipboard support.
`--profile minimal` stages the tree under `.profiles/minimal/work`, replaces the PNG decoder and
clipboard owner with fail-closed stubs, and links neither libpng nor zlib. `scripts/check` builds, lints and tests both profiles and asserts each binary's direct `NEEDED` entries.

## Rollback

Remove only what the installer wrote; the manifest is hash-checked first, so a foreign `bin/bitty` is
never deleted:

```bash
scripts/install --uninstall              # removes ~/.local/bin/bitty + manifest, keeps everything else
scripts/install --prefix DIR --uninstall
```

If you installed from a checkout without the manifest, remove `target/bitty` and your own copy
yourself. Benchmark data and raw results stay under the locally ignored `.harness/` directory.

## Known limitations

- The idle loop is a 10 ms poll slice (~1.0% CPU with three panes), not the plan's blocking event loop.
- Underline, strike and blink faces, ZWJ emoji sequences and font fallback in tab and tile titles are not drawn.
- Images are absolute placements only; no Unicode placeholder runs, relative children, animation or z-order below text.
- Clipboard transfers are ordinary properties only: no INCR, `COMPOUND_TEXT` or multi-format negotiation; writes truncate at 64 KiB and foreign reads at 4 KiB.
- tmux 3.4 is the only multiplexer exercised; nested tmux and Zellij/screen are out of scope.
- The real desktop (i3 focus, picom blending, multi-monitor placement, wallpaper-through-transparency, typing latency) remains a manual owner check.

## Fixture attribution

`tests/fixtures/banger-code-preview.png` and `tests/fixtures/banger-window-grid.png` are byte copies
of Banger's MIT-licensed screenshots; see [`tests/fixtures/NOTICE`](tests/fixtures/NOTICE). Vendored
PTY, VT and token sources keep their upstream MIT licences under `vendor/`.

## License

No repository-wide licence has been chosen yet. Vendored and fixture sources retain their own MIT terms.
