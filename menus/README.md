# QNX Control Center: menus

## Entry points

| Script | Purpose |
| --- | --- |
| `menu.ps1` | Main PowerShell dashboard with all features. |
| `menu-opciones.ps1` | Selector for the three interfaces (dashboard, Ratatui, FTXUI). Builds a compiled one if it is missing or older than its sources, then runs it. |

```powershell
powershell -ExecutionPolicy Bypass -File .\menu.ps1               # dashboard
powershell -ExecutionPolicy Bypass -File .\menu-opciones.ps1      # choose an interface
powershell -ExecutionPolicy Bypass -File .\menu-opciones.ps1 -Menu ftxui   # launch one directly
powershell -ExecutionPolicy Bypass -File .\menu-opciones.ps1 -Rebuild      # rebuild all compiled menus
```

`menu.ps1` also has non-interactive modes:
- `-Check` and `-Snapshot` print the status and the program list.
- `-Run src\path\file.cpp` compiles, uploads and runs one program.
- `-Serve` is the headless engine used by the compiled front ends, described below.

## Programs: `src` (QNX) and `src-host` (this PC)

The program list and the tree (`T`) show two folders. One program of each kind can run at the same time:

| Folder | Files | What the menu does |
| --- | --- | --- |
| `src` | C/C++ with a `main()` | Compiles it with the QNX SDP, uploads it and runs it in QNX. |
| `src-host` | `.py` (Python) or `.ps1` (Windows PowerShell) | Runs it on this PC. Its output is shown in yellow with a `host| ` prefix. |

A host program gets the QNX connection in environment variables: `QNX_HOST`, `QNX_PORT`, `QNX_USER`, `QNX_SSH_OPTIONS` (the dashboard's SSH options), `QNX_POLICY_FILE` (`/tmp/qnx-policy.conf`) and `QNX_ROOT`. Python is found on `PATH` (`python`, then `py`), or set with `Python` in `qnx.local.json`. To stop a host program, the menu closes its stdin, so it can clean up; if it is still running 3 s later, its process tree is killed.

### Example: an external max-RAM policy

- `src/memory-AM/memory-am.cpp` allocates an AM wave of 100 to 700 MiB: a 3 s carrier whose amplitude follows a 30 s sine. Every 200 ms it reads the policy file and allocates `min(wave, max_ram_mib)`, so a cap clips the peaks of the wave.
- `src-host/policy-AM/policy-am.py` writes that file over SSH. It runs the schedule *no cap → 550 → 400 → 250 MiB*, 30 s per step, repeated. Press Tab to type commands to it:
  - `cap <MiB>` sets a cap now and pauses the schedule.
  - `off` removes the cap and pauses the schedule.
  - `auto` resumes the schedule.
  - `invalid` writes a malformed policy, which memory-am must reject.
  - `quit` stops it. When it stops it removes the file, and memory-am goes back to no cap.

Start both in either order using the numbers next to `policy-am.py` and `memory-am.cpp` in the program list. The QNX RAM chart then shows the clipped wave.

**Policy file** (`/tmp/qnx-policy.conf` in QNX), `key=value` lines. The writer creates a temporary file and renames it, so a reader never sees a half-written policy:

```
version=1
seq=3
max_ram_mib=250      # or "off"
```

The program re-reads the file when its content changes:
- A missing file means no policy (no cap).
- A file with an unknown `version`, a `seq` that is not a positive integer, or a non-numeric `max_ram_mib` is rejected. The program keeps the policy in force and prints `[policy] rejected: ...` (red).
- Every applied policy prints `[policy] applied ...` (green).

**Application metrics (`@@M`).** A QNX program can print lines like this:

```
@@M seq=12 t_ns=6000312345 wave_mib=420 max_ram_mib=250 allocated_bytes=262144000 policy_seq=3 alloc_ops=30 alloc_ns_total=36000000 alloc_ns_max=2310000 free_ops=0 late_ns_max=4200000
```

- Values are integers, or `off`, that the program counts itself, so they are exact.
- The menu hides these lines from the output pane and writes them unchanged to `app-metrics.csv`.
- The PROGRAM panel shows the latest values.
- `samples.csv` copies `allocated_bytes`, `policy_seq` and `max_ram_mib`.

memory-am prints one line every 500 ms. The counters cover that interval:
- `alloc_*` are the 1 MiB blocks allocated: `mmap` + `memset`.
- `free_ops` are `munmap` calls.
- `late_ns_max` is the worst wake-up delay of its 100 ms loop.
- `t_ns` is the program's own monotonic clock.

## Telemetry: guest view and host view

The dashboard shows two independent memory views:

| View | Source | Runs inside QNX? |
| --- | --- | --- |
| **QNX guest** | `/proc/vm/stats` page counters × page size (exact free/total RAM), `pidin info` (visible processes and threads), `top -b` (per-core busy % = 100 − idle), `pidin -p <pid> mem` (data/heap/stack of the program you launched) | Yes, over **one persistent SSH session**. Memory is sampled every `GuestProbeSeconds` (0.5 s = 2 Hz): the pause starts before each sample, so sampling time does not lengthen the period. CPU comes from one continuous `top` in the same session, once per second, because QNX `top` cannot measure shorter windows |
| **VM host** | VirtualBox `VBoxManage metrics` (`RAM/Usage/Used`) or the QEMU process working set on Windows | No |

- Press **`P`**, then Enter, to turn the guest probe off or on. With the probe off, nothing runs inside QNX and only the host view is measured. The setting is saved in `qnx.local.json`.
- The host figure is what the hypervisor process costs Windows. It is not guest free RAM or heap usage.
- `qnxuser` can see only its own processes, so the process and thread counts and `pidin mem` exclude system processes.
- The program memory panel works for programs launched from the dashboard. Uploaded binaries are named `/tmp/qnx-menu-<hex>`, and they are matched by their hexadecimal suffix because `pidin` truncates names to 18 characters. When the program exits, its peak data and heap values are written to the output pane.
- The charts and the on-screen figures are illustrative and rounded for display. The CSV stores exact values only.

### Runs (`measurements/runs/<id>/`)

Every QNX program launched from the menu is recorded automatically. Recording starts at `> RUN`, so the build and upload give an idle baseline. It stops 3 s after the program exits, so the release of its memory is measured too. The folder contains:

| File | Content |
| --- | --- |
| `run.json` | `schema_version`, program, host programs, status (`completed`, `stopped`, `failed`, `build_failed`, `interrupted`), exit code, UTC times, git commit/branch/dirty, target, probe period, policy file |
| `samples.csv` | The CSV rows below, with `phase` = `pre` (build and upload), `run` or `post` |
| `app-metrics.csv` | Every `@@M` line of the program, unchanged, plus `host_received_utc` |
| `output.log` | Every line of the output pane during the run, with its UTC time |
| `summary.json` | The run report, also printed in the output pane: duration, rows, achieved guest rate and gaps, QNX RAM idle/peak/mean, CPU mean/max, app peak and allocation latency, policies applied/rejected, empty cells per column |

A *gap* is an interval between two guest samples longer than twice the probe period. The status line shows the achieved rate and the gaps of the current run.

### CSV recording (`G`)

`G` starts or stops a free recording, independent of runs. It creates `measurements/qnx-metrics-<timestamp>.csv`, with the same columns as `samples.csv`. Rows are written as follows:
- **Guest probe running:** one row per QNX sample, at 2 Hz.
- **Probe off or SSH down:** one row per host sample.

The files are UTF-8 without a BOM. The first 7 columns are the original format; the others were added in schema 2:

| Column | Meaning | Exactness |
| --- | --- | --- |
| `timestamp_utc` | When the QNX page counters of the sample arrived on this PC. The time is recorded by a background reader, so it does not depend on how busy the engine is. When there is no guest sample, it is the time of the host sample. | |
| `program` | Repository-relative path of the program launched from the menu, such as `src/workloads/memory_ramp.cpp` (forward slashes). Empty when none is running. | |
| `guest_used_bytes`, `guest_free_bytes` | QNX RAM used and free. Total = used + free. | Exact: `/proc/vm/stats` page counters × page size |
| `guest_cpu_busy_percent` | Mean CPU busy over all cores. | Exact mean of what `top` reports: 100 − idle % per core, 0.1 % resolution, 1 s window. Changes once per second. |
| `program_heap_bytes` | Heap of the launched program. | Exact when `pidin` prints it in bytes or `K`. Empty when `pidin` rounds it to `M` or `G`, which is the usual case for heaps larger than a few MiB. Use `app_allocated_bytes` instead. |
| `host_resident_bytes` | Memory that the VM process uses on Windows. | Exact: VirtualBox in KiB, QEMU in bytes |
| `guest_cpu_sample_utc` | When the `top` sample behind `guest_cpu_busy_percent` arrived. Consecutive rows with the same value repeat one measurement. | |
| `app_sample_seq` | `seq` of the latest `@@M` line of the program. | |
| `app_allocated_bytes` | Bytes the program reports as allocated. | Exact: counted by the program |
| `policy_seq`, `policy_max_ram_mib` | The policy the program has applied. `policy_max_ram_mib` is empty when no cap is in force (`app_sample_seq` set) or when the program sends no metrics (`app_sample_seq` empty). | Exact |
| `host_program` | `src-host` program running at that time. | |
| `phase` | `pre`, `run` or `post` inside a run; empty otherwise. | |

**The CSV holds exact data only.** An empty cell means the value is unavailable, or only available rounded. An empty cell is never an estimate.

`qnxuser` cannot read `/proc/<pid>/*` (`vmstat`, `pmap`, `mappings` and `devctl` all return "Operation not permitted"), so the exact size of a large program heap is not available from outside the process.

## Dashboard keys

The bottom-left footer spells out each action. Type its letter and press Enter;
these are keyboard commands, not clickable buttons. M, P and G descriptions
change with the panel, sampling and recording state to show what pressing them
will do next. Short windows omit the decorative logo and paginate programs to
keep the help and input prompt visible. Minimum terminal size is 70 columns
by 28 rows; the middle metrics/chart panel needs 100 columns.

| Key | Action |
| --- | --- |
| number + Enter | Run program *n*. A `src` program is compiled, uploaded and run in QNX; a `src-host` program runs on this PC. |
| **Tab** | Type into the running program: menu → QNX program → host program → menu |
| `?` | Show the keys in the output pane |
| `T` | Browse `src` and `src-host` as a tree |
| `M` | Show or hide the metrics column. It needs at least 100 columns. |
| `H` | Show host details and run `pidin info; pidin mem` in the output pane |
| `P` | Turn the guest probe on or off |
| `G` | Start or stop CSV recording |
| `A` | Show the latest saved benchmark and offline AI evaluation in the output pane; use PgUp/PgDn to scroll. Press again to reload. |
| `S` | Run a single SSH command |
| `I` | Start the VM (VirtualBox, or QEMU with `QemuExecutable`) |
| `C` | Set host, user, port and VM |
| `V` | Show hypervisor diagnostics |
| `K` or Ctrl+C | Stop everything that runs. A program in QNX first gets Ctrl+C (SIGINT); after 3 s it is forced with `kill -9` and its binary is removed. A host program first has its stdin closed and is killed after 3 s. A build, upload or other command has its whole process tree killed. With nothing running, Ctrl+C quits. |
| `KQ` / `KH` | Stop only the QNX program (or build) / only the host program |
| `Q` | Quit |

Up/Down, PgUp/PgDn and End scroll the output pane. The bottom line shows the status:
- what is running: QNX program and run time, host program;
- the active run, with its phase and rows;
- the achieved guest sampling rate against the target, and the gaps of the run.

### AI/cache results (`A` + Enter)

For **live cache-control bars**, use **L + Enter** in the PowerShell dashboard.
It builds and boots a separate diskless QNX/QEMU lab without SSH and shows five
real runs (fixed, absent governor, budget reduction, reclaim, disconnect).
Use **M** for memory metrics, **A** for saved AI results, **L** to reopen the live
run, **K** to stop. Each key is followed by Enter. See
[the live cache guide](../docs/cache-memgov.md) for units and comparison limits.

Restart `menu.ps1` after updating, then type `A` and Enter. The middle column
shows colored horizontal bars for memory and latency prediction MAE: AI (cyan),
Last/persistence (yellow), and Mean/training mean (green). Lower is better.
Each chart has its own linear scale from zero to its maximum value; units are
bytes and microseconds respectively. Exact values appear beside the bars.
An asterisk means a positive value too small to fill one cell; missing values
show N/A, not zero. Press `M` and Enter to return to guest/host metrics, or `A`
again to refresh saved results. Widen the terminal to at least 100 columns to
show the middle panel. The output pane shows saved baseline,
pool and cache results by pattern/seed: peak owned payload, p99, throughput,
hit ratio and failures. The AI section compares held-out MAE for ridge,
persistence and training-mean predictions (lower is better).

This reads the newest benchmark manifest under `measurements/benchmarks`
each time you press A. The batch path, saved UTC time and completion status
are displayed. Incomplete batches and missing/corrupt files are reported;
they are not silently replaced with older successful results. These are saved
measurements, not live AI control or proof of memory savings. The resize API
is available, but AI policy application remains unconnected.

Without opening the dashboard or running QNX:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\show-ai-status.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\show-ai-chart.ps1
```

Use `-BatchPath <directory>` to inspect a particular saved benchmark. Generate
new recordings with `scripts/benchmark-workload.ps1` when QNX/SSH is ready.
The underlying `report.html` path is printed for full charts. This feature
does not launch benchmarks automatically.

## Configuration (`qnx.local.json`, git-ignored)

| Key | Default | Meaning |
| --- | --- | --- |
| `Vm` | `noname` | VirtualBox VM name |
| `Backend` | `auto` | `auto`, `virtualbox` or `qemu` |
| `Host` / `Port` / `User` | auto / `22` / `qnxuser` | SSH target. Leave `Host` empty for VirtualBox auto-detection. QEMU always needs it, typically `127.0.0.1` with a `hostfwd` port. |
| `GuestProbe` | `true` | Run `pidin`/`top` inside QNX for the guest view |
| `GuestProbeSeconds` | `0.5` | Guest memory sampling period in seconds (0.5 = 2 Hz; minimum 0.2) |
| `QemuExecutable` / `QemuArguments` / `QemuPid` / `QemuRamMiB` | — | QEMU launch, process selection and configured RAM |
| `SdkEnv` | `%USERPROFILE%\qnx800\qnxsdp-env.bat` | QNX SDP environment script |
| `Python` | — | Python executable for `src-host\*.py`; empty = `python`, then `py`, from `PATH` |

Without `Host`, the guest address is detected (about 1 s) and reused for 60 s. Setting `Host` skips detection.

SSH must work without a password prompt (key-based authentication).

## Compiled front ends

| Folder | Library | Language |
| --- | --- | --- |
| `ratatui/` | [Ratatui](https://ratatui.rs) | Rust |
| `ftxui/` | [FTXUI](https://github.com/ArthurSonzogni/FTXUI) | C++ |

FTXUI keeps its C++ implementation in `ftxui/src/` and its private headers in
`ftxui/include/`; CMake supplies the header search path. Ratatui uses its
standard Cargo layout in `ratatui/src/`. Both are host programs, separate
from the QNX target programs in the repository's top-level `src/` directory.

Both front ends have the same layout and keys as the dashboard:
- **Left column:** logo, target, address, guest and host RAM, programs and prompt.
- **Middle column:** QNX GUEST, PROGRAM and VM HOST. It is hidden below 100 columns or with `M`.
  - **Gauges:** RAM and each CPU core.
  - **Live charts:** QNX RAM used, QNX CPU busy and VM host resident. Each chart is a multi-row bar chart with a Y axis, with the newest sample on the right. Charts fill the free rows of the column. When space is short, the host chart is dropped first, then CPU.
  - **Commands:** a dark `$ ...` line under each metric shows the exact command that produces it: `ssh`, `grep ... /proc/vm/stats`, `top -b -D 1 -z 5`, `pidin info`, `pidin -p <pid> mem`, and `VBoxManage metrics query` or the QEMU `WorkingSet64`. The engine defines each command once in `menu.ps1` (`$GuestCommands`, `Get-HostMetricCommand`) and uses the same definition to measure and to display, so the two always match.
  - **Width:** the column takes about 35% of the terminal width (32 to 60 characters), taken from OUTPUT, to fit the command lines and the charts.
  - **Chart columns:** each chart column groups 2 samples (about 1 s) and shows the higher one.
  - **History and rate:** the engine samples at 2 Hz and keeps the last 240 samples, about 2 minutes. QNX CPU changes once per second, the minimum of QNX `top`. The VirtualBox host metric also changes once per second, its minimum period. QEMU is sampled at a true 2 Hz.
- **PROGRAM panel:** under the `pidin` figures, the program's own `@@M` metrics: allocated MiB, the AM wave, the policy in force, and the maximum allocation and loop delays.
- **Right column:** OUTPUT, with scrollback. Tab selects the input line: ` QNX INPUT > ` or ` HOST INPUT > `.
- **Bottom line:** the engine's status line, the same in the three interfaces.

The front ends contain no logic of their own. Each one starts `menu.ps1 -Serve`, the dashboard engine without its console UI, which does VM discovery, both telemetry views, build, upload and run, SSH, CSV and configuration. The front end renders the engine's state with its own widgets: Ratatui `Gauge`/`Sparkline` and FTXUI `gauge`/`separator`. A fix in `dashboard.ps1` therefore applies to all three interfaces.

Each executable looks for `menu.ps1` in `QNX_ROOT`, then in its own folder and that folder's parents, so it can be started from any directory. When the front end exits or is closed, the engine stops its SSH sessions. FTXUI also runs it in a kill-on-close job object.

### Engine protocol (`menu.ps1 -Serve`)

- **stdout:** `@@LOG<TAB>kind<TAB>text` lines and state blocks.
  - `kind` is `cmd`, `err`, `ok`, `host` or `text`.
  - A state block runs from `@@FRAME` to `@@END` and is made of `key<TAB>value` lines, such as `state`, `guest_used`, `core`, `hist`, `program_heap`, `app_line`, `host_resident`, `status`, `src` or `node`. A block is sent only when the state changes.
  - `busy` is 1 while a QNX task or a host program runs. With 1, Ctrl+C sends `stop`; with 0 it quits.
  - `interactive` and `host_interactive` tell which input lines exist.
- **stdin:** these commands:
  - `submit<TAB>text`, which is the same as typing in the Select prompt;
  - `escape`;
  - `stop`, which stops everything;
  - `program<TAB>text`, input for the QNX program;
  - `hostinput<TAB>text`, input for the host program;
  - `tree<TAB>up|down|left|right|enter|esc`;
  - `quit`.

  Closing stdin also stops the engine.

### Building

```powershell
powershell -ExecutionPolicy Bypass -File .\menus\build.ps1                    # all
powershell -ExecutionPolicy Bypass -File .\menus\build.ps1 -Target ftxui
powershell -ExecutionPolicy Bypass -File .\menus\build.ps1 -Clean             # rebuild from scratch
```

Requirements on `PATH`: `git`, `cmake`, MinGW-w64 (`gcc`, `g++`, `mingw32-make`) and Rust (`cargo`, MSVC host toolchain). Third-party sources are cloned into `.build/` at pinned revisions. The output in `menus/bin/` is linked statically, with no MinGW or VC++ runtime DLLs, and is git-ignored. `menu-opciones.ps1` rebuilds it automatically when needed.
