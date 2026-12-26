# Bitty exits 0 silently with no window

Typed `bitty` on a live X11 desktop and nothing happened: the process exited 0,
printed nothing and opened no window. The only working path was
`BITTY_SESSION_DEMO_MS=<ms> target/bitty`; a plain `bitty` had no default
interactive entry.

## Impact and evidence

A real-desktop launch looked like a dead product: no window, no error, exit 0.
The bootstrap contract (silence on headless machines) had been applied to every
run, not just headless ones.

- `env -u DISPLAY ./target/bitty` exited 0 with empty stdout/stderr.
- `DISPLAY=:1 ./target/bitty` also exited 0 with empty stdout/stderr and no
  window; only `BITTY_SESSION_DEMO_MS=3600000 ./target/bitty` opened the tiled
  Fish session.
- The installed `~/.local/bin/bitty` built from `3213841` behaved the same (sha256
  `2fb3992556cc027d9c6b0dbf19ffc61a47e36e0e6e256e8ba745369212fae479`).
- `tests/default_run_check.py` against that pre-change binary exited 3 with
  `[fail] Bitty exited before opening a window (0)`.

## Lookup record

Symptom-class search of the postmortem knowledge base, before any change:

- `search "bitty exits 0 silently no window default startup"` returned only
  `ext-sandbox-loopback` (score 4) and `ext-sandbox-loopback`-adjacent command
  sandbox entries: restricted command namespaces failing to initialize loopback.
- `search "terminal silently exits without opening window"` returned
  `local-artifact-interface-extraction-contract` (score 3) and an unrelated
  backtest-permission entry.
- Applicability decision: none apply. The Bitty symptom is a product startup
  policy bug (a missing default entry), not a sandbox permission failure and not
  an artifact export contract. No stored remedy was used.

## Current status

Fixed. A plain `bitty` opens the tiled interactive session when `DISPLAY` names
a usable X server and runs until the window is closed or the last shell exits.

## Root cause

`app/main.blood` treated every run as the bootstrap smoke case: it read the
demo variables and returned `0u8` immediately when `BITTY_SESSION_DEMO_MS` was
unset, long before any window or shell existed. The display was never inspected,
so `DISPLAY` set with a live X server and `DISPLAY` unset were indistinguishable.

## Resolution

- `app/main.blood` now ends the demo chain with the default entry: empty
  `DISPLAY` keeps the silent headless exit 0; otherwise it calls
  `session_run(default_session_options())` with the ordinary one-tile Fish
  session and the default geometry, theme and shell. A session window failure
  prints exactly one stderr line naming the display and returns 3.
- `app/session.blood` treats a zero hold as "no deadline" (`hold_deadline`), so
  the interactive run ends only on `WM_DELETE_WINDOW` or when the last shell
  exits; demo holds are unchanged. `session_run` is the unbounded entry and
  `session_demo` keeps its finite JSON-diagnostic behavior.
- `scripts/build --check` runs the smoke executable under `env -u DISPLAY`, so
  the documented silent 10 s check cannot open a window on a live desktop or
  hang on it.

### Follow-up found during orchestrator verification

`scripts/install --check` had the same blind spot and was not in the card's
owned files: it smoke-ran the binary with the caller's environment, so on a live
desktop it now opened the session and timed out (`exited 124 (want 0)`; exit 3).
`scripts/install` `smoke_source` now also runs the binary under `env -u DISPLAY`,
with the same rationale as the build check. `delivery_check.py` had masked this
because it invokes the installer with `env -u DISPLAY` itself.

## Verification

```bash
env -u DISPLAY BLOOD_TOOLCHAIN=0.0.22 scripts/build --check --json
DISPLAY=:1 BLOOD_TOOLCHAIN=0.0.22 scripts/build --check --json
BLOOD_TOOLCHAIN=0.0.22 blood check && BLOOD_TOOLCHAIN=0.0.22 blood test && BLOOD_TOOLCHAIN=0.0.22 blood lint
xvfb-run -a --server-args="-screen 0 1280x800x24" env BITTY_BENCH_PRIVATE_X=1 python3 tests/default_run_check.py --plain --json
xvfb-run -a --server-args="-screen 0 1280x800x24" env BITTY_BENCH_PRIVATE_X=1 python3 tests/default_run_check.py --binary /tmp/opencode/bitty-default-before/bitty --plain --json
```

The acceptance harness observes only X11: Bitty's `_NET_WM_PID` window,
an interactive Fish child on a PTY, an `XSendEvent`-typed `touch` proof, a
silent exit 0 after `WM_DELETE_WINDOW`, a reaped child, no window, a silent
headless exit 0 and exit 3 with one display line. Run three times; the
pre-change binary fails the first window assertion.

## Residual risks

- The default entry has no runtime configuration (by design): tile count,
  geometry and shell stay compile-time/default. `BITTY_SHELL`, `BITTY_TILES`
  and paste remain demo-only knobs.
- A window failure other than an unreachable display (for example a server with
  no 32-bit ARGB visual) reports the same display line and exit 3; the message
  is actionable but not cause-specific.
- Real-desktop behavior (i3 focus, picom blending, normal Fish configuration,
  multi-monitor placement) is still covered only by the owner's manual check;
  the acceptance proof is a private Xvfb display.
- Input typed into Bitty's own stdin is still forwarded to the focused pane,
  matching the existing session loop; the default entry does not add a second
  input model.
- Any other tool that smoke-runs the binary with an inherited `DISPLAY` would
  hit the same hang. `scripts/build` and `scripts/install` are the two known
  callers and both are display-free now.
