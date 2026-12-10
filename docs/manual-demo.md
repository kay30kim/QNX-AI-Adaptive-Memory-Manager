# Manual QNX session with the live Studio view

Boot QNX in QEMU, start and stop applications yourself from the QNX shell, and watch the
`memgov studio` graphs in the browser. `report.html` is not the live view. The entry points are
`scripts\manual\start-manual-qnx.ps1` and `scripts\manual\start-manual-studio.ps1`; no automated benchmark is needed.

| Window | Role | What you control |
| --- | --- | --- |
| PowerShell 1 → QNX `#` shell | QEMU and QNX | start and stop applications, create load |
| PowerShell 2 | Studio server on Windows | start and stop it, see where it records |
| Browser | live Studio | graphs, Planning, Ask AI once, scenario selection |
| Optional: PowerShell 3 → SSH | a second QNX shell | application logs or `memgovctl top` |

## 1. Boot QNX

In the first PowerShell window, from the repository directory:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\manual\start-manual-qnx.ps1
```

The first run builds the current QNX programs and the manual-lab image. After boot, wait for
`QNX manual lab ready. No applications have been started.` and the `#` prompt. Only `memgov-guard`
and `memgov` are running; no application has started yet. Commands typed in this window from now on,
such as `run-nav`, are **QNX commands**.

If another VM already uses port 2222, add `-Port 2232`. Running VMs are never stopped automatically.
The VM runs the existing disk with `-snapshot`, so guest changes are discarded when it stops.

## 2. Open Studio

In the second PowerShell window:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\manual\start-manual-studio.ps1 -Observe
```

This builds Studio and opens the browser, by default at `http://127.0.0.1:8765/`; if the port is
taken, use the address Studio prints. The executable is copied to a per-session folder under
`.build/manual-studio` before it runs, so it never locks the output of a new build. If a build fails
with `Access is denied (os error 5)` on `memgov-studio.exe` because an older Studio is still open,
close only that Studio window (leave QNX running) and start again. With a current build, `-NoBuild`
opens it at once.

`-Observe` starts with host Planning off. **memgov's QNX rules still apply**, so this state is not an
unmanaged baseline.

Real OpenAI requests are possible only when the host has `OPENAI_API_KEY`; check `Real OpenAI:
ready/off` in the start log. The key is never sent to the guest or printed. `-NoApi` disables the real
API even when a key is present. Starting Studio or turning Planning on never makes a paid request.

## 3. Start applications and watch the graphs

At the QNX `#` prompt in the first window:

```sh
run-safety --requests 9000 > /tmp/manual-safety.log 2>&1 &
run-nav --requests 9000 > /tmp/manual-nav.log 2>&1 &
run-media --requests 9000 > /tmp/manual-media.log 2>&1 &
```

The three applications serve requests for about three minutes. Check that `safety-ui`, `nav-cache`
and `media-cache` appear under `Managed processes` as critical, normal and background. The graphs show
QNX private memory per process, which is not exactly the cache payload and not the QEMU working set on
Windows.

After about 30 seconds of requests, in the same QNX shell:

```sh
run-pressure
```

Watch `Free RAM`, the pressure level, and each application's memory and cap while the load rises and
falls. Click `Planning off` to switch to `Planning on`: the Windows solver takes control. Turning it
off again releases the host lease and returns control to memgov's QNX rules.

To try the real AI, click `Ask AI once` while the applications run with Planning on. The solver keeps
planning during the request. `rejected / no_meaningful_improvement` means the proposal was not better
than the solver's plan and was not applied. `confirmed` means QNX confirmed the policy was applied; it
**does not prove a measured memory saving**. `Mock (demo)` is a local demonstration algorithm, not an
external AI.

Cache hit, miss and reclaim results are in the application logs after they finish:

```sh
cat /tmp/manual-nav.log
cat /tmp/manual-media.log
```

These applications are synthetic cache loads, not services that download maps from a real server.
The cockpit and OTA scenarios below are also memory-load and file-verification demonstrations.

## 4. Showing a comparison on video

Changing Planning in the middle of one run changes the time window and the cache state. For a
comparison, run the **same scenario twice from the start** from `Scenario battery` at the bottom of
Studio. Stop the manual applications first:

```sh
reset-manual-apps
```

1. Select `Digital cockpit: leak + OTA burst`.
2. Choose the `baseline (dry-run)` mode and click `Run on the VM`.
3. Record 60 seconds of cache growth, OTA load, Free RAM and cluster frames.
4. When it finishes, select `managed` for the same scenario and run it again.
5. Compare peak memory, minimum Free RAM, frames lost to memory and completion over the same window.

This mode restarts the governor and the applications on every run. In baseline memgov only observes;
in managed, memgov's QNX rules and the host planner are in control. The difference is therefore the
effect of **the whole management stack**, not of OpenAI alone, and no paid AI request is made. The
scenario applications do not report the health format the AI controller needs, so the real `Ask AI
once` test uses the manual cache applications of step 3.

For a short, clear capacity comparison, run `The same OTA verification inside a 2 MiB budget` in each
mode. It keeps the same file, the same CRC and all bytes processed, and compares memory and processing
time. That saving comes from memgov's fixed budget. Show the mode, the result and the graphs on video,
and keep failed runs labelled as such.

Scenarios use their own governor configuration. To repeat the manual cache and AI session of step 3
after a scenario, stop Studio and the manual VM and start a new session from step 1.

## 5. Optional: an observation-only QNX shell

In a third PowerShell window:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\manual\start-manual-studio.ps1 -Shell
```

Run `memgovctl top` in that QNX shell. `Ctrl+C` ends top and `exit` closes only the SSH session; the
VM keeps running. The SSH address, key and host key are read from the session file.

## Stopping and records

Press `Ctrl+C` in the Studio window, and `Ctrl+A` then `X` in the QEMU window. When the host goes away,
memgov's lease expires and host control is released. Studio telemetry is saved in
`measurements/manual-studio`, and the evidence for each API request in the `*-api` subfolders there.
API calls and candidate validation are recorded separately from confirmed application. Copy guest
`/tmp` logs before stopping the VM if you need them.

After the first build, add `-NoBuild` to both start scripts to skip rebuilding. Do not skip the build
after changing the sources.

## Manual-path check (2026-12-08, host date)

38 Windows launcher and adapter tests and 59 Studio release tests passed (one test ignored, as
before). On the snapshot VM we checked SSH, the class and health reports of the three applications,
the return from LOW to OK after a 600 MiB load, the browser graphs, and the lease release when
Planning is turned off. No API request was made at start. One explicit request returned a valid
candidate in 3,812 ms (958 tokens) and was rejected with `no_meaningful_improvement`: it is not a case
of AI applying a policy or saving memory.

The same Studio's Scenario battery path also completed this comparison:

| Scenario | baseline | managed |
| --- | ---: | ---: |
| OTA budget: private memory | 8,949,760 B | 1,282,048 B |
| OTA budget: bytes processed / CRC32 | 8,388,645 / 3953109707 | 8,388,645 / 3953109707 |
| Cockpit: frames lost to memory | 1,726 | 0 |
| Cockpit: time at CRITICAL | 31.50 s | 0 s |

Both managed runs met all of their scenario's expectations. The baseline runs are recorded as the
comparison, so their `pass` does not mean there was no memory shortage. These numbers are the effect
of management, fixed budget, QNX rules and solver included, not of OpenAI. The Windows-side records are
`measurements/manual-studio/20261209-000441-ota-budget-baseline`, `20261209-000505-ota-budget-managed`,
`20261209-000529-cockpit-baseline` and `20261209-000647-cockpit-managed` (folder times are UTC). The
manual path working does not mean the remaining RPC issue of the full 30-job campaign is solved.
