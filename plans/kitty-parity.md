# Bitty: Kitty parity for fonts and wallpaper transparency

## Context

The screenshot shows Bitty drawing empty boxes for `.blood` files and an opaque background. These have two separate causes, and only one is in Bitty.

| Symptom | Measured cause | Fix |
|---|---|---|
| Empty boxes | `bls` prints U+1FA78 (blood drop). `native/render.c` opens one `XftFont`, Hack Nerd Font Mono, which lacks it. There is no fallback. | Per-glyph fallback, with colour emoji |
| No wallpaper | picom died on 2026-12-26 at 16:01:53 with SIGABRT: `backend.c:204: paint_all_new: Assertion '!(w->flags & WIN_FLAGS_PIXMAP_NONE)' failed`. Nothing owns `_NET_WM_CM_S0`, so Kitty cannot blend either. | Supervise the compositor and restart it |
| Bold/italic look regular | `draw_row` ignores `ATTR_BOLD` and `ATTR_ITALIC` | Open the matching Hack faces |

**Bitty's transparency code already works.** On a private Xvfb with a green root, the current binary's background read `(0,0,19)` without a compositor and `(0,76,19)` with picom. That is 30% wallpaper, as configured.

Decisions made by the owner:
- Restart picom automatically, and leave a place to swap in a future Blood compositor.
- Use colour emoji.
- Include bold and italic.

**Out of scope:** writing the Blood compositor (no repo for it exists), underline and strikethrough, ZWJ emoji shaping, fallback in tab and tile titles, pseudo-transparency, and patching picom. The link between Bitty and the picom crash is unproven.

## Run it: one eco orchestrator, one eco worker

Both roles use `opendesign/deepseek-v4.1-flash-eco`. One worker runs at a time, each in a fresh process. Because nothing runs in parallel, workers use the current checkouts and need no worktrees.

Start the orchestrator from the Bitty root:

```bash
opencode run -m opendesign/deepseek-v4.1-flash-eco --title "Orchestrate kitty-parity" "Act as the sole orchestrator of plans/kitty-parity.md. Follow its section 'Run it' one card at a time, then 'Finish and verify'. Write no card code yourself. Stop before any step marked ask user."
```

| Order | Card | Repo |
|---|---|---|
| 1 | [x] `blend-check` | bitty |
| 2 | [ ] `glyph-contract` | bitty |
| 3 | [ ] `font-fallback` | bitty |
| 4 | [ ] `font-faces` | bitty |
| 5 | [ ] `compositor-service` | linux-config |

For each card, the orchestrator does the following:

1. **Check state.** Run `pgrep -af '^opencode run -m opendesign/'` and wait for any worker already on this plan. Record `git status --short` and `git rev-parse HEAD` in the card's repo. If a file the card owns is already dirty, stop and ask the user.
2. **Launch one worker**, replacing `CARD` and `REPO` with the card's values. Leave `REPO` unquoted so the shell expands `~`. Wait for it to exit; a quiet log does not mean it passed.

```bash
mkdir -p .harness/kitty-parity
sed -e 's|{{CARD}}|CARD|g' -e 's|{{REPO}}|REPO|g' prompts/kitty-parity-worker.md > .harness/kitty-parity/CARD.md
prompt=$(cat .harness/kitty-parity/CARD.md); log=$PWD/.harness/kitty-parity/CARD.log
set -o pipefail; (cd REPO && opencode run -m opendesign/deepseek-v4.1-flash-eco "$prompt") 2>&1 | tee "$log"
```

3. **Verify.** Read the full diff from the recorded HEAD. Reject edits outside the card's files and any weakened check. Rerun every done-check command yourself.
4. **On the first failure**, keep the work and log. Relaunch once with the failing command, exit code and output appended to the prompt. **On the second failure**, stop and report in at most eight lines.
5. **On a pass**, tick the card here and commit that as `docs(plan): record CARD`. Fetch, rebase, rerun the done-check if the rebase brought in new commits, then push. Never force-push. Start the next card only after the push.

Bitty and linux-config are both public. Never stage `build/`, `.harness/` or files that were already dirty.

All Bitty commands need `BLOOD_TOOLCHAIN=0.0.22`, because the installed Blood is 0.0.23. `GUI` below means `xvfb-run -a env BITTY_BENCH_PRIVATE_X=1`.

---

### `blend-check`: a test that proves the wallpaper shows through

- **CARD** `blend-check` · **REPO** `~/coding/blood/bitty`
- **Files:** create `tests/blend_check.py`; edit `docs/smoke-tests.md`.
- **Contract:** `tests/blend_check.py [--binary PATH] [--compositor CMD] [--plain]`. The default compositor is `picom --config /dev/null --backend xrender`, split with `shlex.split`. Exit codes match `tests/render_check.py`: 0, 2, 3 and 4. Reuse `check_private_display` from `bench.startup`.
- **Steps:**
  1. Create a root-sized depth-24 pixmap filled with `0x00ff00`. Store its ID in `_XROOTPMAP_ID` (type PIXMAP) on the root window.
  2. Start Bitty with `BITTY_WINDOW_DEMO_MS=20000`. Without a compositor, the root pixel at screen centre must be `(0,0,19)`.
  3. Start the compositor. Poll for up to 5 s until `_NET_WM_CM_S0` has an owner and the pixel is `(0,76,19)`, within 2 per channel.
  4. Send the compositor SIGKILL, start it again and repeat step 3 against the same Bitty process.
  5. Stop only the processes the test started, in `finally`.
- **RED:** `--compositor 'sleep 30'` must exit 3 with `no compositor owns _NET_WM_CM_S0`.
- **Done-check:** `GUI python3 tests/blend_check.py --plain` prints `[ok] wallpaper blends through Bitty and survives a compositor restart`.
- **Commit:** `test: prove wallpaper blending under a compositor`

This is also the acceptance gate for the Blood compositor: `--compositor '<new binary>'`.

### `glyph-contract`: one drawing call that knows cell width and face

- **CARD** `glyph-contract` · **REPO** `~/coding/blood/bitty`
- **Files:** `native/render.h`, `native/render.c`, `native/render.blood`, `app/render.blood`
- **Contract:**

```c
/* Draw one cell's text. cells is 1 or 2; face bit 0 is bold, bit 1 italic. */
int32_t bitty_render_cell(uint64_t render, uint32_t x, uint32_t baseline, uint32_t argb,
                          uint32_t cells, uint32_t face, const uint8_t *bytes, uint64_t len);
```

```
fn cell(render: u64, x: u32, baseline: u32, argb: u32, cells: u32, face: u32, utf8: [u8]) -> i32 = "bitty_render_cell"
```

- **Steps:**
  1. Return 1 if `cells` is not 1 or 2, or if `face > 3`. Otherwise call `bitty_render_text`.
  2. In `draw_row`, set `span` to 2 when `cell.width() is .Wide`, else 1. Use `Renderer.cell` with `span` and face 0 for both glyph draws.
  3. Use `s.cell_w * span` as the width of the selection, background and cursor fills. Today the right half of a wide cell is never filled.
  4. Leave `Renderer.text` for the titles in `paint_tab_strip` and `app/session.blood`.
- **RED then GREEN:** this step only prepares the interface. The existing pixel checks must stay green; the next card tests wide cells.
- **Done-check:** `scripts/build --check`, `blood test`, `GUI python3 tests/render_check.py --plain` and `GUI python3 tests/appearance_check.py --plain` all exit 0.
- **Commit:** `refactor(render): draw cells with width and face`

### `font-fallback`: no more boxes

- **CARD** `font-fallback` · **REPO** `~/coding/blood/bitty`
- **Files:** `native/render.c`, `app/render.blood` (only `APPEARANCE_INITIAL` and its comment), `tests/appearance_check.py`
- **RED first:**
  1. In `APPEARANCE_INITIAL`, insert `\x1b[4;1H🩸 中 \x1b[44m🩸\x1b[0m` before the final `\x1b[3;1H`. The glyphs land on row index 3 at columns 0-1, 3-4 and 6-7.
  2. In frame 1, columns 0-1 need at least 100 pixels with R > 150 and B < 100. The box currently gives about 22.
  3. Columns 3-4 need at least 60 bright pixels, and the bottom-right pixel of column 7 must be the ANSI blue.
  4. Repeat the red-pixel check after the zoom.
- **Contract:** add to `BittyRender`: `XftFont *emoji`, `XftFont *fallback[16]`, `uint32_t fallback_cells[16]`, `uint32_t fallback_len`, `uint32_t missing[256]`. For each cell, choose the font from the first scalar:
  1. **Emoji:** the scalar counts as emoji if `cells == 2` and it is in U+2300-2BFF or U+1F000-1FAFF, or if the text contains U+FE0F. Use the `emoji` font if it has the glyph, and draw only the first scalar.
  2. **Primary font**, if `XftCharExists`.
  3. **Known missing:** if `missing[cp % 256] == cp`, use the primary font.
  4. **An open fallback** with the same `cells` that has the glyph.
  5. **A new fallback**, opened by name as `<family>:charset=<hex>`. If it lacks the glyph, close it, record `missing` and use the primary font. If all 16 slots are used, use the primary font.
- **Fit to the cell:** open at `:size=<size_pt>` and measure `xOff`. If it exceeds `cells * cell_w`, reopen at `size_pt * cells * cell_w / xOff`, rounded down to one decimal. Colour emoji at 19 pt measures 33 px against a 32 px limit.
- **Constraints:** open fonts only on first use, so startup time is unchanged. Use `XftFontOpenName`, not `Fc*` functions, because `fontconfig` is not linked. Write a small UTF-8 decoder. Close all fallback fonts and clear `missing` in both `bitty_render_set_font` and `bitty_render_close`.
- **Done-check:** the four `glyph-contract` commands exit 0, and so does `scripts/check --plain --json`.
- **Commit:** `feat(render): fall back to colour emoji and system fonts`

### `font-faces`: bold and italic

- **CARD** `font-faces` · **REPO** `~/coding/blood/bitty`
- **Files:** `native/render.c`, `app/render.blood`, `tests/appearance_check.py`, `README.md`
- **RED first:** add `\x1b[5;1HM \x1b[1mM\x1b[0m \x1b[3mM\x1b[0m \x1b[1;3mM\x1b[0m` before the final `\x1b[3;1H`. The letters land on row index 4 at columns 0, 2, 4 and 6. All four must have different pixels, and bold must have more bright pixels than regular. Today all four are identical.
- **Contract:** add `XftFont *faces[4]`, where slot 0 stays unused because `font` is the regular face. Open the others on first use as `<family>[:bold][:italic]:size=<size_pt>`. If a face fails to open or lacks the glyph, continue with the regular font and the fallback order above. Close faces on zoom and on close. All faces measured the same 16 px advance, so the grid does not change.
- **Steps:** in `draw_row`, compute `face` from `style.has_attr(vt.ATTR_BOLD)` (1) and `vt.ATTR_ITALIC` (2). In the README's known limitations, remove bold, italic, CJK fallback and colour emoji. Add ZWJ sequences and title fallback.
- **Done-check:** same as `font-fallback`.
- **Commit:** `feat(render): draw bold and italic faces`

### `compositor-service`: the compositor comes back after a crash

- **CARD** `compositor-service` · **REPO** `~/linux-config` (expand `~`)
- **Files:** create `dot_config/systemd/user/compositor.service`; edit `scripts/executable_ubuntu-start`, `tests/test_ubuntu_start.sh`, `sync-paths`. Do not touch `dot_config/picom/picom.conf`.
- **Contract:** the unit is named for its role, not for picom:

```ini
[Unit]
Description=X11 compositor (picom; replaceable by drop-in)
# To swap: add compositor.service.d/override.conf with an empty ExecStart=
# followed by the new command. It must stay in the foreground, own
# _NET_WM_CM_S0 and exit non-zero on failure.
StartLimitIntervalSec=60
StartLimitBurst=10

[Service]
ExecStart=/usr/bin/picom
Restart=on-failure
RestartSec=1
```

- **Steps:**
  1. In `tests/test_ubuntu_start.sh`, replace the two picom `assert_contains` lines with assertions for `systemctl --user restart compositor.service` and `command -v systemctl`. Assert that the script does not contain `pgrep -x picom`. Run it and see it fail.
  2. In `ubuntu-start`, replace the whole picom `if` block with:

```bash
if command -v systemctl >/dev/null 2>&1; then
  systemctl --user import-environment DISPLAY XAUTHORITY
  systemctl --user reset-failed compositor.service 2>/dev/null
  systemctl --user restart compositor.service
fi
```

  3. Add `"dot_config/systemd/user/compositor.service"` to `sync-paths`, sorted after `claude-usage-notify.timer`.
- **Done-check:** `bash tests/test_ubuntu_start.sh && systemd-analyze --user verify dot_config/systemd/user/compositor.service` exits 0.
- **Commit:** `fix(desktop): supervise the X11 compositor`

## Worker prompt

**Target:** a new repo-agent user prompt for `opendesign/deepseek-v4.1-flash-eco`, one card per process.
- Expert gap: separate the compositor failure from the renderer fault.
- Raw material: the picom core dump, live X properties and the code.
- Methods: pixel tests on a private X server, RED before GREEN.
- Outside judge: pixel values and exit codes, rerun by the orchestrator.

**Success Criteria:** each card's done-check.

**External Context:** `plans/kitty-parity.md` and the card's files are loaded. `docs/smoke-tests.md` and `tasks/lessons.md` are referenced.

**Optimized Prompt:** [`prompts/kitty-parity-worker.md`](../prompts/kitty-parity-worker.md).

**Adapter Notes:** plain Markdown with no provider-specific syntax. The variables are `CARD` and `REPO`; every card gives both.

**Eval Set** (prepared, not run):
- A normal card ends in one scoped commit.
- A RED test that already passes makes the worker stop.
- A needed file outside the card is reported, not edited.

**Optimization Log:** one shared template replaced five prompts. Card details stay in the plan. The rule about the user's display was added because picom handling is part of this work. Writing the Blood compositor was rejected as scope growth.

**Residual Risks:** the prompt has not been tested on this model. The orchestrator must read each diff and rerun each done-check.

## Finish and verify (orchestrator)

1. Confirm that all five cards are ticked and pushed in both repos.
2. **Ask the user before this step, because it changes the live desktop.** Run `refresh-config` in Fish, then `systemctl --user daemon-reload` and `systemctl --user start compositor.service`.
3. Test recovery with `systemctl --user kill -s ABRT compositor.service`. Within 3 s, `systemctl --user is-active compositor.service` must print `active`.
4. Run `scripts/build --check && scripts/install`, open a new Bitty and run `bls` in the `bssh` checkout. Expect red blood drops, no boxes and visible wallpaper.
5. Run `scripts/bench --xvfb --samples 5 --plain` to look for an obvious startup regression.
6. Record the picom crash in `docs/postmortem/` in linux-config, linked to `2026-10-29-kitty-missing-compositor.md`, and update the `ubuntu-start` section of its README.

**Existing Kitty windows may stay opaque** after picom returns. The October incident found that they had to be reopened. Bitty does not: it blended when picom started after it.

**Rollback:** revert the card's commit. For the service, run `systemctl --user stop compositor.service`, revert, run `refresh-config` and start `picom` by hand.

## Risks

- Restarting hides the picom assertion but does not fix it. Expect a brief flicker at each crash.
- A fallback font is sized by the first glyph that opens it, so a wider glyph from the same font may overlap slightly.
- `appearance_check.py` now needs a colour emoji font and a CJK font. Both are installed here.
