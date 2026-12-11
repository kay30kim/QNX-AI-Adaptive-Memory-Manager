# Standalone QNX runtime

`memgov-run` starts guard/memgov, agent and the local C supervisor in order.
AI is optional and configured in `memgov-supervisor.conf` (default `none`).
The C runtime needs no external PC, Python, Rust or PowerShell.

## Build and run

From the development PC, with root SSH access already configured:

```powershell
scripts\deploy.ps1 -Standalone -HostAddress <target>
```

This builds and copies nine QNX ELF executables, two default configs and the shared
Studio files (`web/index.html`, `web/benchmark.js`) to
`/data/home/root/memgov`. It needs the QNX SDK and SSH, not Rust or Python.
Stop an existing runtime first; deployment refuses an active governor/launcher.
Existing configs, logs and knowledge are kept. New defaults are saved as
`*.conf.dist`; a missing config is initialized from its default.

For offline transfer, run `scripts\build-qnx.ps1 -Standalone` and copy
`.build/standalone-x86_64/` yourself, preserving any existing configs and data.
Add `-Arch aarch64le` to either command for Arm (`.build/standalone-aarch64le/`).
`deploy.ps1 -Standalone -NoBuild` reuses the bundle already built for that architecture.
Without `-Standalone`, deployment installs the separate demo/test payload.

On the QNX console, as root:

```sh
cd /data/home/root/memgov
chmod +x memgov-run memgov-session memgov memgovctl memgov-identify memgov-guard memgov-agent memgov-supervisor memory_workload
./memgov-run
```

`ready` means memgov responds and the local supervisor holds the control lease.
The start command then returns; the C launcher runs in its own session with logs in
`runtime/memgov-run.log`. Closing SSH or the terminal leaves it running. Manage it
from a QNX console or a new root SSH session:

```sh
./memgov-run status
./memgov-run restart
./memgov-run stop
```

`restart` stops the owned services, restores their limits, and starts them again using
the same config paths, data directory and environment. It returns after the new local
supervisor is ready. Changed config contents are read again; to change paths or the
API-key environment, stop and start explicitly. Restart requires a running launcher.
`stop` waits for cleanup and also succeeds if already stopped. These commands need no
`-c`, `-s` or `-d` options. Failed startup/restart returns a nonzero status.

For foreground debugging, use `./memgov-run --foreground`; **Ctrl+C** stops that run.
QNX needs `/bin/sh`, pipe, local sockets (`io-sock`)
and the standard target libraries. Default local operation needs no network.

| Location | Programs and tools |
| --- | --- |
| QNX laptop | C runtime bundle, Studio web files, configs and persistent `runtime/` data. A supported local browser can display Studio. |
| Development PC (optional) | Browser and SSH for the C-hosted Studio. Rust Studio and Python experiments remain separate development tools; PowerShell builds/deploys the bundle. |

PC tools are not copied by standalone deployment. Its launcher starts local
control; it does not start a viewer or install a local model.

## Policy, data and status

Defaults are next to `memgov-run`:

- `memgov-standalone.conf`: managed app names and budgets; `memory_workload`
  starts with 12 MiB. Add your real apps; unlisted apps are not managed.
- `memgov-supervisor.conf`: planner, learning and AI settings; the launcher selects
  local communication and data paths, preserving your AI settings.
- `runtime/`: service logs, limit journal, socket and persistent knowledge.

Use a persistent filesystem for data; QNX `/dev/shmem` lacks the required
directory/file operations. The parent must exist, directories must be owned by
root without group/other write access, and the socket path must fit QNX's limit.

Optional paths (relative to your current directory):

```sh
./memgov-run -c my-policy.conf -s my-supervisor.conf -d /persist/memgov-runtime
```

From another QNX console, inspect status or run a managed workload:

```sh
./memgovctl status
./memory_workload --mode cache --memgov --live-cache --bytes 262144 --pool-blocks 64 --cache-bytes 16777216 --requests 200
```

Apps start separately. Each service writes `runtime/<program>.log`.

## Collect, record, replay and report in C

After starting `memgov-run`, run these on QNX:

```sh
./memgov-session status
./memgov-session record runtime/sessions --name demo --duration 60
```

The recorder prints the new session directory. Use that path below:

```sh
./memgov-session replay <session-directory> --speed 2
./memgov-session report <session-directory>
./memgov-session report <baseline-directory> <managed-directory> --json
```

Recording is explicit; `memgov-run` does not automatically record to disk.
Without `--duration`, Ctrl+C or SIGTERM finishes the recording and its summary.
This recorder runs in the foreground; closing its terminal ends recording, while
the detached memory manager continues. Reconnection after a governor restart
keeps recording and removes duplicate backlog records.

Each session contains `meta.json`, `stream.ndjson`, `system.csv`, `processes.csv`
and `summary.json`. New sessions never overwrite existing ones. CSV preserves
64-bit byte/time values. Write failures return an error; partial streams remain
available for inspection. The parent of the session base must already exist.

Replay prints telemetry, including recorded decisions, without applying any
commands. `--speed 0` skips delays. This is a data replay, not a QNX GUI.
Reports include memory pressure, sampling gaps, CPU across governor restarts,
decisions, reaction latency, planner forecasts and final cluster counters.
OTA footprint and elastic-service experiment judgements remain PC Studio tools.

The same C module supplies Studio's history, recording, replay and common report
metrics. Studio still provides the PC screen, SSH transport, MILP and experiment
extensions. Building Studio now requires a C compiler (`gcc`/MSVC on PATH, or
`CC` set to the compiler executable; `AR` may select its archiver). No new Rust
crate is needed. `scripts/build-host.ps1` builds the portable C command and test.
On the development PC, `record ... --stdin` accepts piped NDJSON; replay and
report read copied QNX recordings without a QNX OS.

The viewer keeps at most 16 MiB of raw records and 8 MiB of recent samples
(also capped at 200,000 records and 360 samples). Recording streams to disk;
replay reads one line at a time. Reports stop with an error above one million
samples/values per metric, or a 256 KiB record/report, rather than truncate data.

## Studio on QNX and an external PC

The same C `memgov-session` executable serves the existing Studio HTML/JavaScript
and its data API. No Rust or Python process is needed to view it.
After starting the manager, run it from the installed directory on QNX:

```sh
./memgov-session serve
```

It listens on `127.0.0.1:8765`. On the **QNX laptop**, open
`http://127.0.0.1:8765/` in its browser. On an **external PC** with SSH access, forward
that port and keep this SSH connection open:

```sh
ssh -N -L 8765:127.0.0.1:8765 root@QNX_IP
```

Open `http://127.0.0.1:8765/` in the PC browser too. Both screens read the same
QNX server; each has its own chart window and report selection. Recording is shared:
start/stop in one screen is visible in the other. The page shows memory graphs,
processes, policy decisions, recent solver/AI activity, saved sessions and reports.
PC-only experiment and policy controls are hidden; the local supervisor keeps control.

The QNX image must already provide working graphics and a modern JavaScript/canvas
browser. These files do not install either. Local browsing has not yet been verified
on the physical QNX laptop; external viewing works without target graphics.

`serve` stays in the foreground: Ctrl+C/SIGTERM stops the server and finishes
its recording. Closing its terminal stops this server; the detached manager keeps
running. Start it from a persistent QNX console when the viewing SSH link may close.

| Method and path | Result |
| --- | --- |
| `GET /api/status` | Connection state, latest sample, sample age, recording path and capabilities. |
| `GET /api/records?after=0` | Raw events, a `next` cursor and status. At most 64 records per page; `reset` marks an expired/future cursor. |
| `GET /api/sessions` | Up to 256 saved session directory names; `truncated` indicates the limit. |
| `GET /api/report?id=SESSION_ID` | The common C report for a listed session. Without `id`, reports the active recording or the loaded replay. |
| `GET /api/supervisor` | Complete JSON events from the last 64 KiB of `runtime/memgov-supervisor.log`, including solver and AI activity. |
| `POST /api/recording` | Body `start` or `stop`; start requires a live connection. |

The default is read-only. To enable recording commands, set `MEMGOV_WEB_TOKEN`
before starting the server: 32–128 random ASCII letters/digits, `-` or `_`.
Enter the same token in Studio's **Access token** field to enable recording.
It stays in page memory, not a cookie, browser storage or URL. API clients send
`Authorization: Bearer TOKEN` with each POST. Cross-origin browser requests
are rejected. No token is printed or accepted in a URL. Memory-policy commands,
AI calls and runtime start/stop are not HTTP routes; the existing C supervisor
and `memgov-run` remain responsible for them.

Use `--sessions DIRECTORY` and `--runtime DIRECTORY` for nondefault paths.
The default screen directory is `web` relative to the current directory;
`--web DIRECTORY` selects another copy of the same Studio files.
The default session base is `runtime/sessions`; its parent must already exist.
`--listen IPv4:port` changes the address (port `0` picks and prints a free port).
For a trusted network without an SSH tunnel, set the token and use
`--listen 0.0.0.0:8765`; browse to `http://QNX_IP:8765/` from the external PC.
Listening outside loopback requires the token on **every API** request. Only the
two public screen files load before login. This small server uses HTTP; use the
SSH tunnel for encrypted remote access, including the token.

On the development PC, copied records can exercise the same server:

```powershell
.build\host\memgov-session.exe serve --replay PATH_TO_SESSION --web host/memgov-studio/web
```

Replay serving loads a bounded history and never controls QNX or records again.
The same graphs and report button work for a copied session; current supervisor
logs are excluded from replay. Reloading a screen never restarts the manager.
HTTP requests, responses and clients are bounded; one slow client does not block
other clients. Reporting a stream over 16 MiB returns HTTP 413; use the existing
`report` command for those files. Write errors stop recording and appear in `last_error`
while viewing continues. The QNX build now links `memgov-session` to `libsocket`,
which is already used by the agent and must be present on the target.

## Local C solver

`solver=1` (default) runs the port of Studio's trend/peak model, 30-second
simulation and tier/freeze grid search inside the supervisor. `solver.reserve_mib`
sets the reserve floor (128 MiB by default); the critical exit threshold plus
16 MiB is also respected. Use `solver=0` to keep only the existing reclaim/rule path.

It keeps bounded history for at most 256 processes, waits for six samples spanning
five seconds, and discards incomplete, stale or dry-run telemetry. Searches run
at most once per five seconds with a 50 ms deadline. A timeout discards the result
and keeps the existing policy. Changes require at least 5% and 10 predicted cost
units of improvement, with at most one command per 15 seconds. Caps precede tier
relaxations; each subsequent decision uses fresh telemetry. The governor checks
the lease token, sample age, process identity and current policy before enforcing.

This ports the fast Rust grid planner, not HiGHS MILP: it considers tier pairs and
freezing up to three growing background processes. It does not search all normal
process budgets or remove old remote caps. Lease loss/release restores those caps.
Rust Studio, its MILP experiments, screen and experiment tests remain PC tools;
they are not needed by this standalone runtime. Predicted scores are not measured
memory savings. Inspect `solver`, `solver_command` and `command_ack` in the supervisor log.

## Optional AI advisor

Set `ai.provider` in `memgov-supervisor.conf` (or your `-s` configuration):

| `ai.provider` | Required setup |
| --- | --- |
| `none` | Local C solver, forecasting and rule-based control; no AI calls (default). |
| `openai` | QNX `curl` on `PATH`, its shared libraries, trusted CA certificates, DNS/network access and `OPENAI_API_KEY` in the target environment. Set `ai.model` if needed. |
| `command` | Set `ai.command` to a local executable that reads one request from stdin, returns one JSON answer and exits; an on-device model is not bundled. |
| `replay` | Set `ai.replay` to recorded test answers; records are labelled replay, not live AI. |

Install OpenAI's curl/TLS dependencies through your QNX image setup; the bundle
contains the C programs. Keep the key in the environment, not a config or command
argument. Curl receives it over stdin and verifies TLS.

An investigated memory incident triggers consultation within cooldown/hourly
limits. AI runs separately; errors and timeouts leave local control running.

Answers are validated before use. Proposed rules pass grammar, target-safety
and incident replay checks, then shadow observation before promotion. This C
rule advisor is separate from the Python Studio tier/cap advisor; porting that
advisor contract is not part of the local solver.

Events: `runtime/memgov-supervisor.log`; answers/errors:
`runtime/supervisor-kb/sup-ai.kb`.

## Shutdown and failures

- Duplicate launchers and an existing controller/socket are refused.
- `stop` or SIGTERM stops services in reverse order and restores owned limits.
  Logs and knowledge remain. Detached mode ignores terminal hangup; `--foreground`
  retains Ctrl+C and terminal-hangup shutdown.
- The guard restarts memgov after failure; recovery exceeding ten seconds or
  guard exit shuts the stack down and recovers the journal.
- Agent/supervisor exit reports **degraded**; basic memgov policy continues.
  Stop and restart to restore the full stack.
- Exit status: `0` success, `1` failure/degraded/not running for status or restart,
  `2` invalid arguments. After detached startup, use `status` and the logs for health.

SIGKILL cannot run cleanup; stop surviving services before restarting.
No boot settings are installed or changed. After reboot, start `./memgov-run` manually.

## Verification

`powershell -NoProfile -File tests\test_deploy.ps1` checks bundle selection and
deployment failure handling with fake SSH/SCP; it never connects to a target.

```powershell
scripts\advisor\test-cache-memgov.ps1
```

This command uses Python to run the cache, lifecycle, C session, advisor and solver tests in one
isolated x86-64 QNX guest with a private disk. It uses labelled fixtures and mock
curl, with no network or real API calls; it does not measure AI quality or savings.
Results: `measurements/cache-memgov/<run>/report.json` and `guest.log`; add `-Live`
for serial progress. Arm and physical-laptop execution need separate validation.
Lifecycle tests cover detached startup, terminal hangup, status/stop/restart,
failed startup/restart cleanup, retained knowledge and restored memory limits.
Session tests cover exact CSV/NDJSON, invalid files, bounded history, report
metrics and local QNX collection/reconnection/replay, including signal shutdown.
The same C test also covers HTTP framing/authentication, two clients, recording,
reports, solver/AI log reads, shared screen files and live HTTP recovery after a
governor restart. Deployment tests check that both screen files are included.
Solver tests retain Rust reference scores and check real QNX cap enforcement,
identity/staleness rejection, preemption and restoration of the original limits.
