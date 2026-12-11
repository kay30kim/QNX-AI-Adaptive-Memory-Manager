# Demo video script (2:55)

The Devpost rules ask for less than three minutes, footage of the project running on the device it
was built for, a public YouTube upload, and no third-party music or trademarks without permission.
Record the screen with a terminal on the QNX target visible beside memgov studio. Use no music, or
music you made yourself.

## Before recording

1. Choose the target. The physical laptop booted from the QNX USB image (`qnx-amd.local`) is the
   strongest proof of "running on the device"; a QEMU guest (`scripts\target.ps1 start`) or the
   VirtualBox VM also works. Build PC Studio once with `cargo build --release` from
   `host/memgov-studio/`. Deploy QNX programs: `scripts\deploy.ps1 -HostAddress <target>`.
2. Have three windows ready:
   - **A:** PowerShell in the repository.
   - **B:** an SSH terminal on the target as root (`cd /data/home/root/memgov`).
   - **C:** the browser with memgov studio.
3. Start memgov on the target (window B):
   `(nohup ./memgov-guard -- ./memgov -c memgov-battery.conf > /tmp/memgov-guard.log 2>&1 < /dev/null &)`
4. Start the studio with the OpenAI advisor behind the **Ask AI once** button (window A, needs
   `OPENAI_API_KEY`; without a key use `--advisor mock`, and say "mock" in the voice-over):

   ```powershell
   $studio = 'host\memgov-studio\target\release\memgov-studio.exe'
   & $studio live --host <target> --record video --open --advisor "python $PWD\host\studio_openai_advisor.py --out $PWD\sessions\video-api --timeout 25"
   ```

5. Rehearse each shot once. Every scenario starts from the UI (Scenario battery → Run on the VM).

## Shots

| Time | Screen | Voice-over |
|---|---|---|
| 0:00–0:15 | Replay of the cockpit baseline (`memgov-studio replay docs\sessions\battery\cockpit-baseline --speed 2 --open`) at the moment free RAM hits zero: the red "frames lost" bars | "One QNX system runs the instrument cluster and the infotainment. In QNX 8.0 every allocation takes real RAM at once and there is no OOM killer. When infotainment leaks, the next allocation fails, and here it is the cluster's: 1,774 frames lost." |
| 0:15–0:30 | Window B: `./memgovctl platform` (bare metal or QEMU, with the evidence), then `cat /dev/memgov`; browser: the process table with classes | "memgov is a QNX resource manager running on this machine. It registers /dev/memgov, discovers every process through procmgr events and gives each one a memory class, enforced with the kernel's own limits." |
| 0:30–1:00 | Browser: Scenario battery → "Digital cockpit" → managed → Run. The leak line and its dashed cap, the OTA area stopping at the background tier, the cluster panel staying empty | "Same scenario, enforced. memgov's leak rule freezes the indexer 4 seconds after it starts, the OTA download is held at the LOW level, and every 5 seconds a MILP solver, HiGHS, predicts the next 30 seconds and gives each process a RAM budget. The cluster loses zero frames." |
| 1:00–1:15 | Planner panel: Current / Grid / MILP rows with costs; then Planner bench → Run bench, the 12-process row | "Every plan is scored by the same simulation. With twelve processes the solver's plan costs 73 percent less than the heuristic's, solved in under half a second." |
| 1:15–1:35 | Click **Ask AI once**: the request, the OpenAI proposal, its simulated cost next to the solver's, and the verdict | "On top sits an AI advisor. OpenAI sees the same measurements and proposes a plan; the plan is validated and re-scored, and it is applied only if it beats the solver. In our recorded campaign every proposal was valid and none beat the solver, so none was applied: the AI can add a better plan, never a worse one." |
| 1:35–2:10 | Scenario "Fallback ladder drill" running; click nothing, the scenario injects the faults. The ladder table and the "who was in control" lanes stepping down: AI advisor → solver → memgov rules, the studio hang, then the memgov hang with the guard event | "What if a controller fails? The advisor hangs: in 2 seconds the solver takes over. The solver hangs: the studio releases its lease and memgov's own rules take over. The whole studio freezes: memgov sees the lease expire and undoes the host's changes by itself. Finally memgov itself hangs: memgov-guard detects it with a kernel timeout, clears every limit it left and restarts it. The cluster never notices." |
| 2:10–2:30 | `docs/sessions/battery-validation/battery.md` (10/10 PASS), the capacity table in the README (768 → 512 MiB), and `scripts\test-memgov.ps1` ending "48 passed, 0 failed" | "Ten preloaded scenarios run on the target and check themselves. The same work needs 512 megabytes of RAM with memgov instead of 768 with fixed budgets. And 48 integration checks pass on a VM, in QEMU, on this laptop, and on QNX for Arm in QEMU." |
| 2:30–2:48 | `memgov.c` scrolled past `resmgr_attach`, `procmgr_value_notify_add`, `prlimit`, `MsgDeliverEvent`, and `memgov_guard.c` at `TimerTimeout` | "It is built only from QNX primitives: a resource manager, procmgr memory triggers and process events, per-process limits and kernel timeouts. On a microkernel the policy is just a process: the kernel enforces the limits, and memgov can fail and restart without touching it." |
| 2:48–2:55 | Studio full screen | "memgov: critical QNX processes keep running when memory runs out." |

## After recording

- Check the length (< 3:00) and that the QNX terminal is clearly visible while memgov runs.
- If the AI shot used the mock, say so; do not present the mock as OpenAI.
- Upload to YouTube as **public**, and paste the link into the Devpost form.
