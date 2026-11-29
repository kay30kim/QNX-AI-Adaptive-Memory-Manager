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
| Technological Implementation | memgov resource manager, procmgr triggers and events, prlimit tiers and caps; 18/18 integration checks on QNX; engine tests on host and target |
| Design | One-command demo, live UI, record/replay/report, dry-run, documented API |
| Potential Impact | Cockpit A/B: 1,756 → 0 cluster frames lost, 32 s → 0 s at CRITICAL, 0.12% CPU overhead |
| Innovation & AI Creativity | Kernel-enforced tiers plus a predictive optimizer that froze a leak 1.6 s after it started; AI advisor designed behind the same guards (not implemented yet) |

## Requirements checklist (Official Rules §4, "Submission Requirements")

| Requirement | Status |
|---|---|
| Public GitHub/GitLab/Bitbucket repository with all source, assets and instructions | Code is in branch `nico/memory` of `kay30kim/QNX-AI-Adaptive-Memory-Manager`. **To do:** push, merge into `main`, make the repository public |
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
> memgov studio, a Rust tool on the host, shows the system live, records and replays sessions,
> compares runs, and runs a predictive optimizer that simulates the next 30 seconds for every policy
> set and proposes the best one through the same guards.
>
> In a 60-second digital-cockpit scenario on the same QNX 8.0 VM, the cluster renderer lost 1,756
> frames to failed allocations without enforcement and none with memgov. Free RAM never fell below
> 240 MiB, against 1.4 MiB without enforcement. memgov used 0.12% of one core and 2.9 MiB, and applied
> decisions with a median latency of 62 µs.
>
> QNX files to look at:
>
> - `src/memgov/memgov.c`: `resmgr_attach`, `procmgr_value_notify_add`, `procmgr_event_notify_add`, `prlimit`, `MsgDeliverEvent`;
> - `src/libmemgov/libmemgov.h`;
> - `scripts/build-qnx.ps1` (qcc, SDP 8.0).
