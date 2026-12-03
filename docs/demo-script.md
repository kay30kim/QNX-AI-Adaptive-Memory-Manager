# Demo video script (2:55)

The Devpost rules ask for less than three minutes, footage of the project running on the device it
was built for, a public YouTube upload, and no third-party music or trademarks without permission.
Record the screen with the QNX VM window visible (its console or an SSH terminal on the target) beside
memgov studio. Use no music, or music you made yourself.

## Before recording

1. Start the VM and close the QNX menus. Deploy once: `scripts\deploy.ps1 -HostAddress <vm-ip>`.
2. Have three windows ready:
   - **A:** PowerShell in the repository.
   - **B:** an SSH terminal on the target as root (`cd /data/home/root/memgov`).
   - **C:** the browser with memgov studio.
3. Start the studio with the advisor slot on, so the whole ladder is visible:
   `host\memgov-studio\target\release\memgov-studio.exe live --host <vm-ip> --advisor mock --open`
4. Rehearse each shot once. Every scenario can be started from the UI (Scenario battery → Run on the VM).

## Shots

| Time | Screen | Voice-over |
|---|---|---|
| 0:00–0:15 | Replay of the cockpit baseline (`memgov-studio replay docs\sessions\cockpit-baseline --speed 2 --open`) at the moment free RAM hits zero: the red "frames lost" bars | "One QNX system runs the instrument cluster and the infotainment. In QNX 8.0 every allocation takes real RAM at once and there is no OOM killer. When infotainment leaks, the next allocation fails, and here it is the cluster's: 1,774 frames lost." |
| 0:15–0:30 | Terminal B: `cat /dev/memgov` (status table); browser: the process table with classes | "memgov is a QNX resource manager. It registers /dev/memgov, discovers every process through procmgr events and gives each one a memory class, enforced with the kernel's own limits." |
| 0:30–1:00 | Browser: Scenario battery → "Digital cockpit" → Run. The leak line, its dashed cap, the OTA area stopping at the background tier, the cluster panel staying empty | "Same scenario, enforced. memgov's leak rule freezes the indexer 4 seconds after it starts; the OTA download is held at the LOW level; and every 5 seconds a MILP solver, HiGHS, predicts the next 30 seconds and gives each process a RAM budget. The cluster loses zero frames." |
| 1:00–1:20 | Planner panel: Current / Grid / MILP rows with costs; then Planner bench → Run bench, the 12-process row | "Every plan, from the heuristic, the solver or an AI advisor, is scored by the same simulation. With twelve processes the solver's plan costs 73 percent less than the heuristic's, solved in under a second." |
| 1:20–2:05 | Scenario "Fallback ladder drill" running. Click nothing: the scenario injects the faults. Show the ladder table and the "who was in control" lanes stepping down: AI advisor → Solver → memgov rules, the studio hang, then "Hang memgov" with the guard event | "What if a controller fails? The AI advisor slot hangs: in 2 seconds the solver takes over. The solver hangs: the studio releases its lease and memgov's own rules take over. The whole studio freezes: memgov notices the lease expired and undoes the host's changes by itself. Finally memgov itself hangs: memgov-guard sees it within 2 seconds with TimerTimeout, clears every limit it left and restarts it. The cluster never notices." |
| 2:05–2:25 | `docs/sessions/battery/battery.md` (7 scenarios PASS) and the slow-leak comparison (rules only: 16.5 s at CRITICAL; with the solver: 0 s); then `scripts\test-memgov.ps1` ending "27 passed, 0 failed" | "Seven preloaded scenarios run on the target and check themselves. A slow leak below the leak detector puts the system in CRITICAL for 16 seconds with the rules alone; with the solver, never. 27 integration checks pass on QNX." |
| 2:25–2:45 | `docs/architecture.md` diagram, then `memgov.c` scrolled past `resmgr_attach`, `procmgr_value_notify_add`, `prlimit`, and `memgov_guard.c` at `TimerTimeout` | "It is built only from QNX primitives: a resource manager and message passing, procmgr memory triggers and process events, pulses, per-process limits and kernel timeouts. No kernel changes, no DDK." |
| 2:45–2:55 | Studio full screen | "memgov: memory freedom-from-interference for QNX." |

## After recording

- Check the length (< 3:00) and that the QNX window is clearly visible while memgov runs.
- Say "AI advisor slot" and show the mock label: the AI model itself is not built yet.
- Upload to YouTube as **public**, and paste the link into the Devpost form.
