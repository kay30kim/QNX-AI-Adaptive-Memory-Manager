# Devpost submission notes

Deadline: **December 15, 2026, 2:00 pm Eastern Time** (Official Rules §1).

## Category

The form takes exactly one category. A project can also win one bonus prize and the Community Choice prize.

| Category | Fit | Notes |
|---|---|---|
| **Automotive & Mobility** (recommended) | memgov is a runtime component for software-defined vehicles, and the demo is a digital cockpit | The strongest "Potential Impact" case: a credible, specific problem in QNX's main market |
| Developer Tooling & Host Tools | memgov studio (record, replay, report, verify, offline optimizer, PLMS export) and memgovctl | A good fit too, but the core is a runtime service rather than a build tool |
| Low-level Software | Not eligible: this category is for components built with the Driver Development Kit, and memgov deliberately uses no DDK | |

**Bonus to aim for: Best Use of QNX-specific Technologies.** The rules list "native message passing,
resource managers, microkernel architecture, … real-time services, and security policies", and memgov
is built from exactly those. The Codelab/Tutorial bonus is a separate prize, but a project can win only
one bonus.

## Judging criteria (equally weighted) and where the project answers them

| Criterion | Evidence |
|---|---|
| Technological Implementation | memgov resource manager, procmgr triggers and events, prlimit tiers and caps, control lease, crash-safe journal, memgov-guard with `TimerTimeout`; MILP solver (HiGHS); per-process budgets with a policy API (`DCMD_MEMGOV_POLICY`); admission requests and verified reclaim between processes (held replies, `MsgDeliverEvent`, credit = observed private-memory drop); exact limit ownership with process identity (PID, program, start time); learned rules with target-side activation and demotion; target identification (CPUID, PCI server). 48/48 integration checks on a VirtualBox VM, in QEMU and on a physical laptop; engine, rule, agent and platform tests on host and target; 61 studio tests; 151 AI-advisor tests; every test audited in docs/test-audit.md |
| Design | Fallback ladder with one-click fault injection, live UI with a who-was-in-control timeline, preloaded scenario battery that checks itself, record/replay/report/verify, dry-run, documented API and protocol, a one-command demonstration (`scripts\demo.ps1`) on a private QEMU guest |
| Potential Impact | Cockpit A/B: 1,774 → 0 allocation failures in the cluster, 33.0 s → 0 s at CRITICAL, 0.114% of one core; on the laptop 1,733 → 0. Two counterbalanced pairs improved on-time frames by 48.56 and 49.41 percentage points. Less RAM for the same work: in a capacity sweep (VM rebooted at 1024/768/640/512/448 MiB, two rounds each, one contract, same answers in all 26 runs) the smallest guest RAM was 768 MiB with fixed budgets and 512 MiB with memgov grants and verified reclaim, 33.3% less; a budget-aware process verified the same 8 MiB image with 6.98x less private RAM (4/4 paired rounds, same CRC) |
| Innovation & AI Creativity | A planner ladder (OpenAI advisor → MILP → kernel-side rules → plain QNX) where no level can leave the system worse than the one below it: the AI's plan is validated, re-scored by the same simulation and applied only if it beats the solver. Learned rules mined from investigated incidents, verified in shadow on the target before memgov activates them. **Weak spot:** in the recorded campaign all 10 OpenAI proposals were valid and none beat the solver, so the AI has not yet shown a benefit |

## Self-assessment (0–100, chance of placing)

QNX describes this as its [first global hackathon](https://qnx.software/en/press-release/2026/qnx-launches-global-developer-hackathon).
Its [earlier winners catalog](https://qnx.software/en/blog/2026/qnx-hackathon-projects-2026h1) lists
AgniSense for vehicle cockpit safety. [Praxis](https://qnx.software/en/blog/2026/how-hack-the-6ix-winners-built-praxis)
won first overall and Best Use of QNX at Hack the 6ix with a rehabilitation measurement platform.
Our benchmark follows that emphasis on a concrete user outcome: how often the instrument cluster
finishes a frame before its deadline, with both sides of each comparison kept for review.

An honest score against the four equally weighted criteria, assuming a good video. Without a public
repository and a video the submission is not eligible at all.

| Criterion | 2026-11-29 | 2026-11-30 | 2026-12-09 | What would raise it |
|---|---|---|---|---|
| Technological Implementation | 23/25 | 24/25 | 25/25 | — |
| Design | 20/25 | 21/25 | 22/25 | Video polish |
| Potential Impact | 18/25 | 22/25 | 22/25 | The 768 → 512 MiB result on hardware; a workload sized for a real cockpit SoC |
| Innovation & AI Creativity | 13/25 | 15/25 | 17/25 | An AI proposal that measurably beats the solver (for example a learned demand forecast), checked by the solver as designed |
| **Total** | **74** | **82** | **86** | |

The 2026-12-09 column reflects the bare-metal and QEMU runs, target identification, the one-command
demo, the learning layer and the OpenAI advisor on the ladder. Scores are engineering judgement, not a
probability of winning; eligibility (public repository, video) is a separate pass/fail gate.

## Requirements checklist (Official Rules §4, "Submission Requirements")

| Requirement | Status |
|---|---|
| Public GitHub/GitLab/Bitbucket repository with all source, assets and instructions | `main` of `kay30kim/QNX-AI-Adaptive-Memory-Manager` (merged 2026-12-09). **To do:** make the repository public |
| Open-source license detectable in the repository's About section | `LICENSE` (MIT). **To do:** check that GitHub shows "MIT license" in About |
| Shows that it genuinely builds for or runs on QNX 8.0 | qcc build script, QNX-specific source (`src/memgov`), test outputs, recorded sessions from the VM, QEMU and the laptop, the target identification in each session |
| Build and run instructions with QNX version, target and toolchain | README "Quick start" and "Build and run" (QNX 8.0.0 x86_64, SDP 8.0 qcc `gcc_ntox86_64`) |
| Text description of features | Draft below |
| Demo video < 3 min, public on YouTube, showing it running on the device | Script in [demo-script.md](demo-script.md). **To do:** record and upload |
| Evidence of QNX use, with files and functions named | README "How it uses QNX" |
| English | All project text is in English |
| Significantly updated during the period | Everything in `src/`, `host/`, `scripts/` and `docs/` was written between November 13 and December 9, 2026 |

## Text description (draft)

> **memgov: memory freedom-from-interference for QNX 8.0.**
>
> On QNX 8.0 every allocation takes physical RAM at once and there is no OOM killer, so when one
> process leaks, the next allocation anywhere fails, even in the instrument cluster. memgov is a QNX
> resource manager (`/dev/memgov`) that gives every process a memory class and enforces it with QNX's
> own primitives:
>
> - RLIMIT_FREEMEM tiers that the kernel checks at allocation time;
> - RLIMIT_DATA caps and budgets that freeze a leaking process without killing it;
> - procmgr free-memory and per-process growth triggers that fire within microseconds;
> - process-creation and process-death events;
> - pulses and events that warn cooperative processes and ask them to release memory, credited only
>   by what their private memory really dropped.
>
> memgov studio, on the host, plans on a fallback ladder: an OpenAI advisor, then a MILP solver
> (HiGHS) that gives every process a RAM budget for the next 30 seconds, then memgov's own rules, then
> plain QNX. The AI's plan is applied only if the same simulation scores it better than the solver's.
> A controller that hangs or fails hands control down within seconds: the studio holds a lease that
> memgov revokes by itself, and memgov-guard clears every limit and restarts memgov if it hangs. A
> preloaded battery of ten automotive scenarios runs on the target and checks itself.
>
> In a 60-second digital-cockpit scenario the cluster renderer lost 1,774 frames to failed allocations
> without enforcement and none with memgov, on a VM and (1,733 → 0) on a physical laptop. memgov used
> 0.114% of one core and 3 MiB. In a capacity sweep the same work needed 512 MiB of RAM with memgov
> instead of 768 MiB with fixed budgets.
>
> QNX files to look at:
>
> - `src/memgov/memgov.c`: `resmgr_attach`, `procmgr_value_notify_add`, `procmgr_event_notify_add`, `prlimit`, `MsgDeliverEvent`, the control lease;
> - `src/memgov/memgov_guard.c`: `TimerTimeout`, `posix_spawn`, stale-limit recovery;
> - `src/libmemgov/libmemgov.h`;
> - `scripts/build-qnx.ps1` (qcc, SDP 8.0).
