# Demo video script (2:40)

The Devpost rules ask for less than three minutes, footage of the project running on the device it
was built for, a public YouTube upload, and no third-party music or trademarks without permission.
Record the screen with the QNX VM window visible (its console or an SSH terminal on the target) beside
memgov studio. Use no music, or music you made yourself.

## Before recording

1. Start the VM and close the QNX menus. Check that `cat /dev/memgov` fails (memgov is not running yet).
2. Have three windows ready:
   - **A:** PowerShell in the repository.
   - **B:** an SSH terminal on the target as root.
   - **C:** the browser, which the script opens.
3. Rehearse once with `scripts\demo.ps1 -Scenario managed -Seconds 60 -NoBuild`.

## Shots

| Time | Screen | Voice-over |
|---|---|---|
| 0:00–0:15 | Replay of `docs/sessions/cockpit-baseline` at the moment free RAM hits zero: the red "frames lost" bars | "One QNX system runs the instrument cluster and the infotainment. In QNX 8.0 every allocation takes real RAM at once, and there is no OOM killer. When infotainment leaks, the next allocation fails, and here it is the cluster's: 1,756 frames lost." |
| 0:15–0:30 | Terminal B: `./memgov -c memgov-cockpit.conf &`, then `cat /dev/memgov` | "memgov is a QNX resource manager. It registers /dev/memgov, discovers every process through procmgr events, and gives each one a memory class." |
| 0:30–0:45 | Terminal A: `scripts\demo.ps1 -Scenario managed -Seconds 60 -NoBuild -Open`; the browser opens memgov studio | "memgov studio connects over one SSH session and records everything: exact bytes, every decision and its reason." |
| 0:45–1:05 | Studio: the media-indexer line rising, then the decision row "optimizer cap … grows 18.8 MiB/s" | "media-indexer leaks 20 MiB per second. The optimizer predicts the next 30 seconds for every policy set and freezes it 1.6 seconds after it starts. Freezing is an RLIMIT_DATA cap below its usage: it keeps what it has and cannot grow." |
| 1:05–1:30 | Studio at 0:25–0:35: the OTA area grows to the background tier line; level LOW; decision "pressure low … frozen"; nav-cache drops | "The OTA update asks for 600 MiB at once. The kernel stops it at the background tier, through RLIMIT_FREEMEM, with no polling. memgov's free-memory trigger fires within microseconds and warns nav-cache, which drops its cache. The cluster has not lost a single frame." |
| 1:30–1:50 | Terminal A: `memgov-studio report docs\sessions\cockpit-baseline docs\sessions\cockpit-managed` (zoom on the first rows) | "Same scenario, same VM. Without enforcement: 1,756 frames lost and 32 seconds at critical. With memgov: zero, and at least 240 MiB always free. memgov itself uses 0.1% of one core and 2.9 MiB." |
| 1:50–2:15 | `docs/architecture.md` diagram, then `memgov.c` scrolled past `resmgr_attach`, `procmgr_value_notify_add`, `prlimit` | "It is built only from QNX primitives: a resource manager and message passing, procmgr memory triggers and process events, registered pulses, and per-process limits set with PROCMGR_AID_RLIMIT_PEER. There are no kernel changes and no DDK." |
| 2:15–2:35 | Terminal A: `scripts\test-memgov.ps1` ending "18 passed, 0 failed"; then `memgov-studio plms …` output | "Every guard is tested on the target. Sessions can be replayed and compared, and the tuned classes export as PLMS launch limits for production." |
| 2:35–2:40 | Studio full screen | "memgov: memory freedom-from-interference for QNX." |

## After recording

- Check the length (< 3:00) and that the QNX window is clearly visible while memgov runs.
- Upload to YouTube as **public**, and paste the link into the Devpost form.
