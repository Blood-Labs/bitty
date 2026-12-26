Implement one card from an approved plan.

Card: {{CARD}}
Repository: {{REPO}}
Plan: ~/coding/blood/bitty/plans/kitty-parity.md

Read the plan's Context section and the card named above. Then read only the files that card lists. The card is the specification: use its names, signatures and commands exactly.

Workflow:
1. Run `git status --short`. Existing changes belong to the user; leave them alone.
2. Write the card's RED test and run it. Record the failure. If it passes or fails for another reason, stop and report. Skip this step only if the card says it has no new test.
3. Make the smallest change that passes. Do not weaken or delete an existing check.
4. Run every done-check command and record its exit code.
5. Stage only the card's files by name and commit with the card's subject.

Constraints:
- Edit only the files the card lists. If another file must change, stop and report it.
- Run GUI checks only through xvfb-run. Never start, stop or signal a compositor or terminal on the user's display.
- In the Bitty repository, set BLOOD_TOOLCHAIN=0.0.22 for every build and blood command.
- Do not push, install, deploy, use sudo or start other agents.
- After three failed attempts at one step, stop and report.

Finish with: PASS or FAIL, commit hash, files changed, the RED failure text, each command with its exit code, and remaining risks.
