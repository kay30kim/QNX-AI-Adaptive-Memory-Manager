# Devpost submission notes

Deadline: **December 15, 2026, 2:00 pm Eastern Time** (Official Rules §1).

## Category

The form takes exactly one category. A project can also win one bonus prize and the Community Choice prize.

| Category | Fit | Notes |
|---|---|---|
| **Automotive & Mobility** (recommended) | memgov is a runtime component for software-defined vehicles, and the demo is a digital cockpit | The strongest "Potential Impact" case: a credible, specific problem in QNX's main market |
| Developer Tooling & Host Tools | memgov studio (record, replay, report, offline optimizer, PLMS export) and memgovctl | A good fit too, but the core is a runtime service rather than a build tool |
| Low-level Software | Not eligible: this category is for components built with the Driver Development Kit, and memgov deliberately uses no DDK | |

**Bonus to aim for: Best Use of QNX-specific Technologies.** The rules list "native message passing,
resource managers, microkernel architecture, … real-time services, and security policies", and memgov
is built from exactly those. The Codelab/Tutorial bonus is a separate prize, but a project can win only
one bonus.

## Judging criteria (equally weighted) and where the project answers them

| Criterion | Evidence |
|---|---|
| Technological Implementation | memgov resource manager, procmgr triggers and events, prlimit tiers and caps, control lease, crash-safe state file, memgov-guard with `TimerTimeout`; MILP solver (HiGHS); per-process memory budgets with a policy API (`DCMD_MEMGOV_POLICY`); admission requests and verified reclaim between processes (held replies, `MsgDeliverEvent`, credit = observed private-memory drop); exact limit ownership with a CRC journal and process identity (PID, program, start time); 48/48 integration checks on QNX; engine tests on host and target; 45 studio tests; every test audited in docs/test-audit.md |
| Design | Fallback ladder with one-click fault injection, live UI with a who-was-in-control timeline, preloaded scenario battery that checks itself, record/replay/report, dry-run, documented API |
| Potential Impact | Original cockpit A/B recorded 1,774 → 0 allocation failures, 33.0 s → 0 s at CRITICAL, and 0.114% of one core with enforcement. Two additional counterbalanced pairs improved the share of attempted frames delivered on time by 48.56 and 49.41 percentage points. Less RAM for the same work: in a capacity sweep (VM rebooted at 1024/768/640/512/448 MiB, two rounds each, one contract, same answers in all 26 runs) the smallest guest RAM was 768 MiB with fixed budgets and 512 MiB with memgov grants and verified reclaim, 33.3% less; a budget-aware process verified the same 8 MiB image with 6.98x less private RAM under a memgov budget (4/4 paired rounds, same CRC); non-critical peak RAM in the cockpit fell 1.41x while on-time frames doubled. |
| Innovation & AI Creativity | A planner ladder (AI slot → MILP → kernel-side rules → plain QNX) where no level can leave the system worse than the one below it; the solver budgets every process at once. **Weak spot:** the AI advisor slot exists (protocol, deadline, overruling, fallback) but the AI model is not built yet |

## Self-assessment (0–100, chance of placing)

QNX describes this as its [first global hackathon](https://qnx.software/en/press-release/2026/qnx-launches-global-developer-hackathon).
Its [earlier winners catalog](https://qnx.software/en/blog/2026/qnx-hackathon-projects-2026h1) lists
AgniSense for vehicle cockpit safety. [Praxis](https://qnx.software/en/blog/2026/how-hack-the-6ix-winners-built-praxis)
won first overall and Best Use of QNX at Hack the 6ix with a rehabilitation measurement platform.
Our benchmark follows that emphasis on a concrete user outcome. It measures how often the instrument
cluster finishes a frame before its deadline and preserves both sides of each comparison for review.

An honest score against the four equally weighted criteria, assuming a good video. Without a public
repository and a video the submission is not eligible at all.

| Criterion | Before the solver and ladder | 2026-11-29 | 2026-11-30 | What would raise it |
|---|---|---|---|---|
| Technological Implementation | 20/25 | 23/25 | 24/25 | Real hardware (Raspberry Pi 4/5 or an x86_64 board with QNX 8.0) |
| Design | 17/25 | 20/25 | 21/25 | Video polish; a shorter README opening with the three results |
| Potential Impact | 17/25 | 18/25 | 22/25 | The 768 → 512 MiB result on hardware; a workload sized for a real cockpit SoC |
| Innovation & AI Creativity | 10/25 | 13/25 | 15/25 | Plug a real AI model (a demand forecast) into the advisor slot, checked by the solver as designed |
| **Total** | **64** | **74** | **82** | about 90 with a learned forecast and a hardware video |

The 2026-11-30 column reflects verified reclaim between processes, exact limit ownership and the
capacity sweep (33.3% less guest RAM for the same work). Scores are engineering judgement, not a
probability of winning; eligibility (public repository, video) is a separate pass/fail gate.

## Requirements checklist (Official Rules §4, "Submission Requirements")

| Requirement | Status |
|---|---|
| Public GitHub/GitLab/Bitbucket repository with all source, assets and instructions | Code is in branch `nico/memory` of `kay30kim/QNX-AI-Adaptive-Memory-Manager` (pushed 2026-11-29). **To do:** merge into `main`, make the repository public |
| Open-source license detectable in the repository's About section | `LICENSE` (MIT) added. **To do:** check that GitHub shows "MIT license" in About after the push |
| Shows that it genuinely builds for or runs on QNX 8.0 | qcc build script, QNX-specific source (`src/memgov`), test outputs, recorded sessions from the target |
| Build and run instructions with QNX version, target and toolchain | README "Build and run" (QNX 8.0.0 x86_64, VirtualBox VM, SDP 8.0 qcc `gcc_ntox86_64`) |
| Text description of features | Draft below |
| Demo video < 3 min, public on YouTube, showing it running on the device | Script in [demo-script.md](demo-script.md). **To do:** record and upload |
| Evidence of QNX use, with files and functions named | README "How it uses QNX" |
| English | All project text is in English |
| Significantly updated during the period | Everything in `src/memgov`, `src/libmemgov`, `src/demo`, `host/memgov-studio` and `docs/` was written in November 2026 |

## Text description (draft)

> **memgov: memory freedom-from-interference for QNX 8.0.**
>
> On QNX 8.0 every allocation takes physical RAM at once and there is no OOM killer, so when one
> process leaks, the next allocation anywhere fails, even in the instrument cluster. memgov is a QNX
> resource manager (`/dev/memgov`) that gives every process a memory class and enforces it with QNX's
> own primitives:
>
> - RLIMIT_FREEMEM tiers that the kernel checks at allocation time;
> - RLIMIT_DATA caps that freeze a leaking process without killing it;
> - procmgr free-memory and per-process growth triggers that fire within microseconds;
> - process-creation and process-death events;
> - pulses that warn cooperative processes to release caches.
>
> memgov studio, a Rust tool on the host, plans on a fallback ladder: an AI advisor slot, then a MILP
> solver (HiGHS) that gives every process a RAM budget for the next 30 seconds, then memgov's own rules,
> then plain QNX. A controller that hangs or fails hands control down within seconds: the studio holds
> a lease that memgov revokes by itself, and memgov-guard clears every limit and restarts memgov if it
> hangs. A preloaded battery of seven automotive scenarios runs on the target and checks itself.
>
> In a 60-second digital-cockpit scenario on the same QNX 8.0 VM, the cluster renderer lost 1,774
> frames to failed allocations without enforcement and none with memgov. Free RAM never fell below
> 236 MiB, against 0.3 MiB without enforcement. memgov used 0.114% of one core and 3 MiB.
>
> QNX files to look at:
>
> - `src/memgov/memgov.c`: `resmgr_attach`, `procmgr_value_notify_add`, `procmgr_event_notify_add`, `prlimit`, `MsgDeliverEvent`, the control lease;
> - `src/memgov/memgov_guard.c`: `TimerTimeout`, `posix_spawn`, stale-limit recovery;
> - `src/libmemgov/libmemgov.h`;
> - `scripts/build-qnx.ps1` (qcc, SDP 8.0).
