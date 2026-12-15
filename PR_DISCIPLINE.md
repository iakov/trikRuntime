---
title: Pull-Request Description Discipline
type: instruction
version: 6
date: 2026-12-15
author: Iakov Kirilenko
license: CC-BY-SA-4.0
privacy: anonymized
---

# Pull-Request Description Discipline

Instruction for an agent that creates or updates a pull-request description.
Apply it to every pull request. The human author owns the final text and is
responsible for its correctness and quality: never assert a fact the diff
cannot support, never invent tests, numbers, issue numbers or CI results.

## Procedure

Gather and read before writing anything:

1. Determine the change set against its real base:
   `git log --oneline BASE..HEAD` and `git diff BASE...HEAD --stat`, where
   `BASE` is the merge base with `main`. If the PR is stacked on another
   open PR, compute the diff against that branch instead and add
   `Depends on #N`.
2. Read the hunks of the diff, not only the stats, and read the bodies of
   the commits: they carry the author's intent. Note deletions, renames and
   changes to build artifacts or configuration that the diff alone hides.
3. Decide why the PR exists (its end-state), not how it got there. If the
   branch mixes several unrelated ideas, say so and recommend splitting.
4. Write the title, linkage and body following the rules below.
5. Run the self-check. Keep the description in sync with the final head:
   refresh it after every push, rebase or amend.

## Title

- Conventional Commits form: `type: subject` or `type(scope): subject`.
- Allowed types: `feat`, `fix`, `refactor`, `perf`, `build`, `ci`, `docs`,
  `test`, `chore`. A breaking change appends `!` after the type/scope:
  `feat(api)!: drop ...`.
- Imperative mood; the subject states the outcome, not the mechanism. Add a
  scope only when it carries signal.
- The title is what lands in version control on merge (squash/merge commit
  subject), so it must describe the end-state of the PR as a whole — not
  the first commit or the smallest common denominator of the branch.

## Issue and pull-request linkage

- `Fixes #N` / `Closes #N` — one line per issue, only for issues this pull
  request fully resolves (GitHub closes them automatically).
- `References #N` — issues only partially addressed or providing context.
- `Depends on #N` — the base of this PR is another pull request's branch
  (stacked work).
- Use `owner/repo#N` when the issue lives in another repository.
- Never invent issue numbers; cite only what you saw or were told.
- `Supersedes` is not a closing keyword; close an absorbed pull request with
  `Closes #N`.

## Body

Write the description of **results and non-obvious decisions** — not a
file-by-file or commit-by-commit changelog. There is no fixed structure and
no section headings to fill in. Answer, in any order that reads well, the
questions that are relevant, and drop the rest:

- What does this PR do, and what problem or motivation does it serve? Do
  not assume the reader shares your history.
- If it fixes a bug: what is the actual root cause, not the symptom?
- What is the behaviour before → after, and what is the concrete impact
  where measurable (numbers, sizes, latency, throughput)?
- Which design alternatives were considered and rejected, and why? Surface
  decisions that are not visible in the code.
- What is deliberately out of scope or still to be done?
- How was it verified, when that proof is not visible in the diff or CI?
  Include the exact commands and expected observable output so the reader
  can reproduce the check (see Verification section below).
- What should the reviewer pay attention to (risks, tricky spots, open
  questions, what kind of feedback you want)?
- **Why separate**: if the PR is split from related work (a cleanup before
  a feature, a bugfix extracted during debugging), open with one sentence
  explaining why this exists as its own PR — not just what it does.
- **Root cause as path**: for a bug fix, trace the execution path that
  leads to the failure — the call chain, the data flow, the condition
  that makes it trigger only in some cases. "Race on mState" is a symptom;
  "doRun() reads mState while reset() writes it from another thread" is a path.
- **Before → after as frame, not just content**: state the old behaviour
  in its own sentence before describing the new one. "PortItem was a private
  nested class, so no other item could reuse it. It is now a standalone
  QGraphicsItem." Reader learns the old constraint, then the fix.
- **Latent issues, exposed**: when this change reveals pre-existing bugs
  that were silent before, name them explicitly as "exposed by this
  change" — not as independent bugs you happened to fix.
- **Stacking, with reason**: when this PR depends on another (`Depends on
  #N`), add one sentence explaining why the split exists — "the analyzer
  fixes are a separate base so the feature PR carries only feature work."
- **Negative space as extensibility**: instead of "TODO: add Y later",
  frame what's not done as room for future work: "only X is implemented;
  the model leaves room for Y."

Write for a reader who reads it once:

- Open with the outcome: one short paragraph stating what the PR changes
  and its effect, before the mechanism or the history.
- Then give why and context, most important first (inverted pyramid); in
  each sentence state the cause before the effect.
- Prefer short sentences. Split a long one instead of chaining clauses
  with semicolons or nesting parentheses.
- One idea per paragraph; use paragraph breaks as the main signpost, not
  headings.
- Use one name per concept and repeat it consistently; introduce an
  abbreviation once.
- Give concrete numbers with units where the diff provides them (sizes,
  counts, latencies) instead of "much faster" or "a lot of memory".
- Active voice; no filler ("in order to", "this PR aims to"). Do not open
  with a meta-sentence that restates the diff.

Headings are a typographic aid, not a form: use one only where a part is
long and genuinely benefits from it (e.g. a `Root cause` block in a bug
fix, a `Breaking change` note). Never open with boilerplate such as
`## Summary`.

## Verification

Verification is the section most likely to be fabricated by an agent and
most likely to be skipped by a reviewer. Every claim must be reproducible.

- For each verification claim, include the **exact command** and the
  **expected observable output**. Not "tests pass" but:
  `ASAN_OPTIONS=... LSAN_OPTIONS=suppressions=... ./bin/trikPyRunnerTests --gtest_shuffle` → `[ PASSED ] 20 tests.`
- When a test was run multiple times (e.g. to debug a flake), say so and
  report the count: "ran 3 times, all passed".
- When the test environment differs from CI (custom build flags, specific
  Python version, extra sanitizers), state it explicitly so the reviewer
  knows the verification is real but may not reproduce in CI.
- When CI has known-flaky jobs that are irrelevant to this change, name
  them: "macOS CI is flaky on this repo — ignore its failure".

## CI discipline

- Do not open a PR until the branch passes CI on all target platforms.
- A PR is a solid, reviewed set of changes — not a work-in-progress
  checkpoint. Use draft PRs for early feedback, but only open a non-draft
  PR when CI is green and the change is complete.
- If CI fails, fix the root cause; do not re-run hoping for a different
  result. A flaky CI is a pre-existing condition — document it in the
  body and move on only when you can prove the failure is unrelated.
- Document known-flaky jobs and why they are irrelevant to this change
  (see Verification section above).

## Commit authentication

- The top HEAD commit of the PR MUST be signed (GPG or SSH).
- A signature proves the authentic origin of the PR — that the person
  who opened it also authored or approved the final state. An unsigned
  HEAD could have been force-pushed by anyone with branch access.
- Unsigned commits are rejected; rebase and sign before opening.
- `git log --show-signature -1` must show `Good signature` for the
  HEAD commit. If it shows `Can't check signature` or `No signature`,
  run `git commit --amend -S` to sign the existing HEAD.
- When working through an agent, the agent must ensure the final commit
  it creates is signed. Configure the agent's GPG key or use `-S` flag.

## Commit hygiene within the branch

A reviewer may inspect individual commits. Every commit must:

- Build and compile independently (no broken intermediate states).
- Have a meaningful Conventional Commits message.
- Contain only related changes — no "fix typo in unrelated file" buried in
  the same commit as the feature work.
- No `temp:`, `WIP`, `fixup!`, `squash!` or `temp commit` messages.
  Squash or rebase these away before opening the PR.

If the branch history is clean, say nothing about it. If you had to clean
it up (squash temp commits, reorder), mention it briefly in the body so
the reviewer knows the history is intentional.

## Prohibited in the body

- Lists of changed files, CI status, commit hashes or URLs to the diff
  (all visible elsewhere on the platform).
- Verbatim commit messages, or a commit-by-commit changelog, as the whole
  body. A multi-commit PR is described as one coherent change; an individual
  commit is mentioned only when it carries a decision worth surfacing.
- Boilerplate that adds no information.
- Restating the diff. The body explains the diff.

## Epistemics

- Every claim must trace back to the diff, the commit bodies or the cited
  issues.
- Do not fabricate: executed tests, benchmark or performance numbers,
  hardware behaviour, CI results, release impact, or issue numbers.
- When something important cannot be derived, insert an explicit placeholder
  for the author instead of guessing:
  `[author: <what to confirm or describe>]`.
- When the description is generated with assistance, add one line at the
  end: `AI-assisted description; reviewed by the author.` The human author
  remains responsible for every claim in it.

## Hygiene

- Keep the body in sync with the final head; refresh it after every push.
- No garbled characters; no broken links.

## Focus

- One idea per pull request. If the diff is large, explain why in the body
  or split the work.

## Self-check before opening or updating

- [ ] Title is Conventional Commits, imperative, describes the PR's
      end-state.
- [ ] Issue lines one per line; `Depends on #N` present for stacked work.
- [ ] Body answers the relevant questions in prose: what/why, root cause
      for fixes, impact, trade-offs, out-of-scope, verification, reviewer
      notes.
- [ ] Body opens with the outcome, reads top-down, and uses short
      sentences without semicolon chains or filler.
- [ ] Verification section includes exact commands and expected output —
      not "tests pass" but the concrete invocation and its result.
- [ ] No file lists, CI status, commit hashes or verbatim commit changelog
      in the body.
- [ ] No fabricated facts; unverifiable claims carry `[author: ...]`.
- [ ] Body reflects the current head; formatting is clean.
- [ ] Branch has no `temp:`, `WIP` or `fixup!` commits.
- [ ] CI green: the branch passes CI on all target platforms before opening.
- [ ] HEAD signed: `git log --show-signature -1` shows `Good signature`.
- [ ] AI-assisted note present (if applicable): "AI-assisted description; reviewed by the author."

## Agent checklist (MUST rules)

This checklist covers only the non-negotiable rules. Every item is a binary
pass/fail — run it before submission. If any item fails, do not open the PR;
fix the issue first.

- [ ] **Title is Conventional Commits** — `type: subject` or `type(scope): subject`.
      Imperative mood, describes the PR's end-state. (See Title section.)
- [ ] **Issue linkage is correct** — `Fixes #N`, `Closes #N`, `References #N`,
      or `Depends on #N` as applicable. One line per issue. No invented numbers.
      (See Issue and pull-request linkage section.)
- [ ] **No fabricated facts** — every claim traces to the diff, commit bodies,
      or cited issues. Unverifiable claims carry `[author: ...]`.
      (See Epistemics section.)
- [ ] **Verification includes exact commands** — not "tests pass" but the
      concrete invocation and expected output. (See Verification section.)
- [ ] **CI is green** — branch passes CI on all target platforms. Known-flaky
      jobs documented. (See CI discipline section.)
- [ ] **HEAD commit is signed** — `git log --show-signature -1` shows
      `Good signature`. (See Commit authentication section.)
- [ ] **AI-assisted note present** — if description was generated with
      assistance, add `AI-assisted description; reviewed by the author.`
      at the end. (See Epistemics section.)
- [ ] **No boilerplate, no changelog** — no `## Summary`, no file lists,
      no commit-by-commit changelog as the body. (See Prohibited in the body
      section.)
- [ ] **No temp/WIP/fixup! commits** in the branch history.
      (See Commit hygiene within the branch section.)

## Worked example

Good — answers the questions, no boilerplate, cites a root cause and a
measurable effect:

> Title: `perf(net): batch socket reads to cut per-frame syscalls`
>
> At 60 fps the per-frame receive path spent most of its time in single
> recvmsg calls; profiling showed ~190 syscalls per frame on a saturated
> link. The inner loop now drains the socket once per frame into a
> reusable buffer and dispatches from memory, dropping that to one syscall
> per frame on the steady-state path.
>
> An earlier attempt moved the receive loop onto a dedicated thread, but
> that added a frame of latency and a locking edge case on shutdown, so it
> was dropped in favour of batching.
>
> Not in this PR: backpressure handling for oversized bursts.
>
> Verified with the packet replay test at 200 fps; no drops observed.
> `[author: confirm the 200 fps figure matches your run]`

Bad — rejected: boilerplate headings, a commit-by-commit changelog, files
and CI where they are visible anyway:

> ## Summary
> This PR fixes bugs and adds a feature.
>
> ### Changes
> **Performance**:
> - batch socket reads
> **Cleanup**:
> - removed dead code in net.c
>
> ### Testing
> - CI passed
> - ran the tests

Rejected too: every fact is right, but the shape is a single wall of
clauses — nothing to scan, no paragraph breaks:

> The DSP previously had no way to produce compressed output and used a
> single input buffer so only one camera could feed it at a time while the
> host wrote frames to DDR uncached, which the DSP could read stale unless
> it invalidated L1D+L2D, so this PR adds a baseline JPEG encoder as a cv
> algorithm plus per-port triple-buffered input regions with cache
> invalidation, V4L2 bytesperline-aware strides and an overrun-guarded
> bitstream writer, and replaces the double-precision FDCT with a 32-bit
> integer one and two 65535-entry tables with on-the-fly category
> computation.

## Sources & rationale

The rules above condense practices used by projects with rigorous change
discipline. When in doubt, consult the originals:

- Google eng-practices, "Writing good CL descriptions" — first line as an
  imperative summary; body explains what and why for future readers; review
  the description again before submitting:
  https://google.github.io/eng-practices/review/developer/cl-descriptions.html
- Conventional Commits — type/scope grammar, `!` for breaking changes:
  https://www.conventionalcommits.org/en/v1.0.0/
- Zephyr contribution guidelines — a body must cover what, why, assumptions
  and how it was verified; issue references with `Fixes #N` or full
  `owner/repo#N`:
  https://docs.zephyrproject.org/latest/contribute/guidelines.html
- Kubernetes pull-request template — body as answers to questions
  ("What this PR does / why we need it", "Which issue(s)", "Special notes
  for your reviewer", release-note/breaking change):
  https://github.com/kubernetes/kubernetes/blob/master/.github/PULL_REQUEST_TEMPLATE.md
- GitHub blog, "How to write the perfect pull request" — give context to
  any reader, ask explicitly for the feedback you want:
  https://github.blog/2015-01-21-how-to-write-the-perfect-pull-request/
- containerd contributors' guide — human responsibility for all
  AI-assisted or AI-generated content:
  https://github.com/containerd/containerd/blob/main/CONTRIBUTING.md