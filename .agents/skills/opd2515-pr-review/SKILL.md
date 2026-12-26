---
name: opd2515-pr-review
description: >-
  Pre-PR and pre-merge zero-context cold-diff software review workflow for all
  non-docs PRs on OPPO Pad Mini (OPD2515) across C++ kernel drivers, Swift macOS
  apps, and Python/Shell tooling. Uses a Two-Pass model (Checklist = Floor, Never
  Ceiling): Pass 1 open-ended adversarial cold read ([OPEN]) followed by Pass 2
  systematic 7-domain engineering audit (concurrency/locking/shutdown barriers,
  state machines/boundaries/time/arithmetic, error paths/leaks/rollback,
  data-structure invariants/ordering, lifecycle symmetry/contracts/blast radius,
  input/security/destructive-action safety, and test validity/testable boundaries).
---

# OPD2515 Pre-PR Zero-Context Cold-Diff Software Review (`opd2515-pr-review`)

> **Core Principle — Checklist = Floor, Never Ceiling (清单是底线，绝非上限).**
> Real software bugs routinely fall outside any fixed list. Every review MUST start with an **open-ended adversarial cold read** before touching any checklist; the 7 engineering domains below are a systematic safety net, never an exhaustive boundary.

---

## Why This Skill Exists (Complementary to `opd2515-rca`)

| Stage | Skill | Core Question | Input Allowed |
|---|---|---|---|
| **Pre-Code** (before editing production code) | `opd2515-rca` | *Why* did the hardware / perf / thermal / stability symptom happen? (E0–E3 closure + Skeptic) | `rca_report.md` + cited artifacts/symbols |
| **Pre-PR** (after implementation & Gate C pass, right before opening/updating a PR) | **`opd2515-pr-review`** | Could the **actual diff** crash, corrupt state, hang, leak, break a contract, or silently regress another caller? | **`git diff <base>..HEAD` + full surrounding functions of touched files ONLY** (zero investigation chat history) |

**Scope:** Mandatory for **all non-docs PRs** across every code layer in this repository — **C/C++ kernel drivers & protocol headers**, **Swift/ObjC macOS companion apps**, and **Python/Shell build, OTA, probe, and CI tooling**. Authors who just spent hours debugging carry tunnel vision on the one scenario they reproduced; a cold reviewer reading only the diff catches defects that happy-path testing misses.

---

## 1. Two-Pass Cold-Diff Review Model

### Pass 1 — Open-Ended Adversarial Cold Read (开放式红队自由通读 — Mandatory First Step)

**Before looking at any checklist**, read the entire `git diff <base>..HEAD` together with the full surrounding functions of every modified file, with zero prior debugging context. Ask:

> *"If I were on-call owning this code in production, how could this diff crash, corrupt state, hang, leak, misbehave on real input, or silently regress another caller?"*

- Think adversarially about unexpected caller orders, malformed/hostile inputs, partial failures, platform quirks, race windows, subtle logic inversions, and unintended side effects on untouched subsystems.
- **Any genuine defect found in Pass 1 is first-class (`[OPEN]`)**, regardless of whether it maps to any named domain in Pass 2. Never suppress or downgrade a real bug because "it is not on the checklist."

---

### Pass 2 — 7 General Software Engineering Audit Domains (7 大通用软件工程兜底域)

After Pass 1, sweep the diff across all 7 general engineering domains (mark a domain `N/A` only when the diff genuinely does not touch it). Examples are illustrative across C++ drivers, Swift apps, and Python/Shell scripts — never a closed list.

#### D1 — Concurrency, Locking, Object Lifetime & Shutdown Barriers (并发、锁序、生命周期与停机屏障)
- **Locking & blocking:** Lock ordering / ABBA deadlocks; holding spinlocks or mutexes across blocking calls, `IOSleep`/sleep, I/O, IPC, or external callbacks; XNU interrupt/preemption lock rules (e.g., `L-09`).
- **Races & object lifetime:** Lockless data races, missing atomics/memory barriers, TOCTOU (check-then-act across files, leases, or shared state), use-after-free, dangling pointers, or async callbacks/timers/observers firing after object teardown (C++ `thread_call`/IOKit, Swift closures/KVO/AppKit main-thread rules, Python threads/subprocesses).
- **Two-phase shutdown barrier (`docs/LESSONS_LEARNED.md` `L-20`):** `stop` / `recover` / `sleep` / `teardown` MUST clear the **exact** entry gate checked by every concurrent producer/TX/RX/IRQ/IOCTL/timer entry point (under lock or with acquire/release barrier) **BEFORE** draining queues, deleting HW peers/SMMU mappings/resources, or waiting on HW/FW responses; purge pending async work queues and re-check the gate under lock at enqueue sites whenever the fast entry check is lockless.

#### D2 — State Machines, Boundaries, Time & Arithmetic Safety (状态机、边界条件、时间与数值安全)
- **Time & window semantics:** Distinguish *event duration* (`lastEvent - firstEvent`) from *wall-clock elapsed time* (`now - firstEvent`) so periodic polling alone never escalates a stopped short burst into a sustained fault; guard against clock jumps, stale-entry carry-over past cooldowns (`now - lastEvent > maxGap`), 32-bit tick wrap, and unsigned subtraction underflow (`now >= ts`, `last >= first`).
- **Boundary & malformed inputs:** `0`, empty string/slice, `null`/`nil`, off-by-one indices, signed/unsigned conversion, integer overflow/truncation, short buffers/partial reads, and malformed wire/JSON/CLI/plist payloads.
- **State-machine liveness:** Stuck or absorbing states, missing flag resets on error/cancel branches, unbounded retry loops, or missing backoff/attempt caps.

#### D3 — Error Paths, Resource Leaks & Partial-Failure Rollback (错误路径、资源泄漏与部分失败回滚)
- **Resource cleanup on every exit:** Verify early `return`, `goto`, `throw`, `catch`, and timeout branches do not leak heap allocations, locks, file descriptors, DMA/SMMU mappings, `device_lease` locks, temp files, or orphan child processes.
- **Partial-failure atomicity / rollback:** When step A succeeds and step B fails (multi-step HW init, firmware load, atomic bundle swap, dual-slot ESP/OTA update, config rewrite), verify dirty global state, half-created objects, or half-written disk files are rolled back cleanly rather than left wedged.
- **Zero silent error swallowing:** Reject misleading `return true`/`0` on failure, ignored return codes, or error/miss logging throttled by total success counters (`L-06`).

#### D4 — Data-Structure Invariants, Ordering & Cross-Path Consistency (数据结构不变量、保序与多路径一致性)
- **Container invariants under mutation & reuse:** Verify fixed slot pools, hash maps, ring buffers, and caches preserve invariants under deletion, wrap, and reuse — e.g., per-key FIFO surviving arbitrary slot release/reuse (prefer monotonic `seq` over lowest-index scans or coarse ms-only timestamps), correct LRU/eviction behavior, and explicit full-capacity drop/backpressure accounting.
- **Multi-path & cache-vs-truth consistency:** Whenever traffic or state transitions between two queues or paths (e.g., slow/wake queue ↔ fast path, cached state ↔ disk/HW truth), verify an ordered drain/handoff barrier so newer items cannot overtake older queued items, and confirm stale caches are invalidated on state changes.

#### D5 — Lifecycle Symmetry, Cross-Layer Contracts & Regression Blast Radius (全路径对称性、跨层契约与回归影响面)
- **Lifecycle symmetry matrix:** Whenever touching `init / create / start / restart / recover / stop / sleep / teardown`, build and check the 4-column matrix:

| Resource / Parameter / State | Cold Create/Start | Warm Restart (after stop/sleep without delete) | Error Recovery / Retry | Stop / Sleep / Teardown |
|---|---|---|---|---|
| HW/FW params, subscriptions, routes, filters | Applied at right phase? | Re-applied identically (e.g. post-start / post-up)? | Re-applied identically? | Quiesced / cleared safely? |
| Queues, timers, caches, counters, peer/session state | Initialized cleanly? | Reset cleanly with no stale carry-over? | Purged & re-armed? | Drained / cancelled before free? |

- **Cross-layer ABI & protocol contracts:** Check host ↔ firmware TLV/struct layout/size/endianness/alignment, C++ ↔ Swift/IOUserClient structs, CLI flags/JSON schemas ↔ calling scripts, and cross-version firmware parity (`.310` baseline vs. `.500` target).
- **Regression blast radius:** Inspect every caller of modified shared helpers, defaults, or global policies to ensure fixing one scenario does not silently regress another caller, OS mode, or fallback path.

#### D6 — Input Validation, Security, Privacy & Destructive-Action Safety (输入校验、安全边界与破坏性操作防护)
- **Injection & untrusted input:** Check for shell/command injection, unescaped arguments, path traversal (`../`, symlink traps), and unsafe parsing of untrusted wire, IPC, file, or PR metadata inputs across C++, Swift, Python, and Shell.
- **Destructive-action guards:** Verify partitioning, flashing, file deletion, slot promotion, and reboot operations enforce explicit confirmation, dry-run/validation checks, and repository hard safety redlines (never `fastboot flash/erase/format` core partitions, never `adb reboot bootloader`, never `EF00` for `p17`).
- **Privacy & proprietary boundaries:** Confirm no secrets, credentials, PII, private LAN IPs, personal `/Users/<name>/` paths, or proprietary firmware/Apple blobs leak into logs, tests, commits, or PR artifacts.

#### D7 — Test Validity, Testable Boundaries & Verification Blind Spots (测试有效性、可测边界与验证盲区)
- **Non-self-proving assertions:** Verify tests use independent authoritative vectors (RFC / IEEE / AOSP / real captures) and demonstrate `Red → Green` (fail before fix, pass after fix), never asserting against the modified code's own output.
- **Negative & edge coverage:** Check coverage of error paths, boundary inputs, concurrency/slot-reuse cases, and—for any sliding-window / `MinSpan` / cooldown policy—the **time-advance invariance triad** (pre-burst silence, immediately after burst, and post-burst silence advancing past `MinSpan` with zero new events).
- **Testable architecture:** Non-trivial stateful logic (queues, pools, timers, parsers, state machines) **MUST** be extracted into zero-kernel-dependency headers/modules (`Opd2515*Proto.h` or standalone Swift/Python modules) tested directly in Gate C, never left untestable inline inside monolithic `.cpp` drivers.
- **Lifecycle re-test discipline:** When live hardware verification applies to lifecycle-touching PRs (`start/stop/sleep/recover`), confirm testing exercised warm restart (`stop → start`) and concurrent load during quiesce—not only first-boot cold start—or explicitly disclose untested transitions under `已知未覆盖场景 / 局限性`.

---

## 2. Zero-Context Execution Protocol

1. **Freeze candidate diff first:** Complete implementation and confirm `python3 scripts/check_pr_hygiene.py --base origin/main --head HEAD` and `python3 scripts/preflight_audit.py --public --gate-c-only --no-cache` are green.
2. **Spawn an independent read-only cold reviewer:**
   - Use a fresh read-only subagent, a separate review thread, or (preferred) a **cross-model reviewer**.
   - **Zero investigation context:** Do **NOT** pass debugging logs, hypotheses, chat history, or rationale essays. Pass **ONLY**:
     1. `git diff <base>..HEAD` (or exact commit range);
     2. The full surrounding functions of every touched file so the reviewer can inspect sibling paths, callers, lock hierarchy, and lifecycle counterparts.
3. **Run Pass 1 FIRST, then Pass 2:** Require `[OPEN]` findings from open-ended reading before the `[D1..D7]` sweep.
4. **Enforce tiered verdict:**
   - **`PASS`**: No blocking defects in `[OPEN]` or `[D1..D7]` → proceed to open/update PR and check the cold-diff item in `.github/PULL_REQUEST_TEMPLATE.md`.
   - **`PASS_WITH_NOTES`**: No correctness, concurrency, safety, or contract bugs; only minor documentation, comment, or disclosure notes → apply notes or disclose under `已知未覆盖场景 / 局限性` and proceed.
   - **`FIX_BEFORE_PR`**: Any real defect found in **`[OPEN]` or `[D1..D7]`** (including untestable stateful code or missing negative/edge regression tests) → **MUST** fix the defect, add a `Red → Green` Gate C regression test, and re-run the cold-diff review on the updated diff before pushing/opening the PR.

---

## 3. Copy-Paste Cold-Diff Reviewer Prompt

```text
You are an independent read-only Cold-Diff Software Reviewer auditing an OPD2515 PR right before submission.
You have ZERO prior investigation context—judge ONLY from `git diff <base>..HEAD` and the full surrounding functions of the touched files.
Do NOT edit any files. Follow `.agents/skills/opd2515-pr-review/SKILL.md`:

CORE PRINCIPLE: Checklist = Floor, Never Ceiling. Real bugs often fall outside any fixed list.

PASS 1 — OPEN-ENDED ADVERSARIAL COLD READ (DO THIS FIRST, BEFORE ANY CHECKLIST):
Read the entire diff and surrounding functions as the on-call owner of this code in production.
Hunt freely for ANY bug, crash, state corruption, hang, leak, logic inversion, misbehavior on real input, contract break, or unintended regression on other callers—regardless of whether it fits any category below. Tag every Pass 1 finding as `[OPEN]`.

PASS 2 — 7-DOMAIN ENGINEERING SWEEP (FLOOR, NOT CEILING; mark truly untouched domains `N/A`):
- [D1] Concurrency, Locking, Object Lifetime & Shutdown Barriers: lock order/ABBA, locks held across blocking/sleep/IPC, lockless races, TOCTOU, UAF/post-teardown callbacks, and L-20 two-phase shutdown (clear the exact concurrent entry gate BEFORE draining queues, freeing resources, or waiting on HW/FW; purge async queues; re-check gate under lock).
- [D2] State Machines, Boundaries, Time & Arithmetic Safety: event span vs wall-clock elapsed time, staleness expiry, wrap/unsigned underflow, 0/empty/null/off-by-one/overflow/partial-parse inputs, stuck states, missing flag resets on error, unbounded retries.
- [D3] Error Paths, Resource Leaks & Partial-Failure Rollback: early return/exception leaks (memory, locks, FDs, DMA/SMMU, leases, temp files, child processes), partial-failure dirty state without rollback, silent error swallowing or L-06 success-counter-throttled error logs.
- [D4] Data-Structure Invariants, Ordering & Cross-Path Consistency: slot-pool/map reuse FIFO (monotonic `seq`), eviction/backpressure, ordered drain/handoff when switching queues/paths, stale cache invalidation.
- [D5] Lifecycle Symmetry, Cross-Layer Contracts & Regression Blast Radius: if lifecycle paths are touched, build a 4-column matrix (Cold create/start, Warm restart, Error recovery, Stop/sleep/teardown); check ABI/TLV/IOUC/CLI/cross-firmware (`.310`/`.500`) contracts and caller blast radius.
- [D6] Input Validation, Security, Privacy & Destructive-Action Safety: command/shell injection, path/symlink traversal, untrusted input parsing, destructive-action guards & redlines, no leaked secrets/PII/local paths/proprietary blobs.
- [D7] Test Validity, Testable Boundaries & Verification Blind Spots: non-self-proving Red->Green tests, negative/edge/time-advance/slot-reuse coverage, stateful logic extracted into testable zero-kernel-dependency headers/modules, and warm-restart/concurrent-quiesce re-test (or explicit disclosure under `已知未覆盖场景 / 局限性`).

Output EXACTLY one verdict:
- PASS
- PASS_WITH_NOTES (no real correctness/concurrency/safety/contract defects; minor doc/disclosure notes only)
- FIX_BEFORE_PR (any real bug from [OPEN] or [D1..D7], or missing mandatory Gate C testability/regression coverage; must fix + add Red->Green test before PR)

Followed by:
1) Pass 1 `[OPEN]` findings (or `None` if clean),
2) A concise 4-column lifecycle symmetry matrix (if lifecycle paths were touched, else `N/A`),
3) Pass 2 `[D1..D7]` findings with exact `file:line` references and concrete failure scenarios (marking untouched domains `N/A`).
```
