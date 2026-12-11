# Standalone QNX runtime

`memgov-run` starts guard/memgov, agent and the local C supervisor in order.
It uses `ai.provider=none`; no external PC, AI API, Python, Rust or PowerShell
is needed at runtime.

## Build and run

```powershell
scripts\build-qnx.ps1 -Standalone
```

Copy the contents of `.build/standalone-x86_64/` (eight QNX ELF executables and
two configs) to `/data/home/root/memgov` on QNX. Stop an existing runtime before
replacing its files. For Arm, build with `-Arch aarch64le` and copy
`.build/standalone-aarch64le/` instead.

On the QNX console, as root:

```sh
cd /data/home/root/memgov
chmod +x memgov-run memgov memgovctl memgov-identify memgov-guard memgov-agent memgov-supervisor memory_workload
./memgov-run
```

`ready` means memgov responds and the local supervisor holds the control lease.
Press **Ctrl+C** to stop. QNX needs `/bin/sh`, pipe, local sockets (`io-sock`)
and the standard target libraries; external networking is not required.

## Policy, data and status

Defaults are next to `memgov-run`:

- `memgov-standalone.conf`: managed app names and budgets; `memory_workload`
  starts with 12 MiB. Add your real apps; unlisted apps are not managed.
- `memgov-supervisor.conf`: planner and learning settings; the launcher selects
  local communication, data paths and AI disabled.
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

## Shutdown and failures

- Duplicate launchers and an existing controller/socket are refused.
- Ctrl+C, SIGTERM or terminal hangup stops services in reverse order and
  restores owned limits. Logs and knowledge remain.
- The guard restarts memgov after failure; recovery exceeding ten seconds or
  guard exit shuts the stack down and recovers the journal.
- Agent/supervisor exit reports **degraded**; basic memgov policy continues.
  Stop and restart to restore the full stack.
- Exit status: `0` normal stop, `1` failure/degraded, `2` invalid arguments.

SIGKILL cannot run cleanup; stop surviving services before restarting.
This launcher runs in the foreground; boot-time installation is separate.

## Verification

```powershell
scripts\advisor\test-cache-memgov.ps1
```

The existing cache test command also runs `tests/memgov_run_test.c`: 44 checks
for startup, ownership, budgets, shutdown, limit restoration and failures.
It boots one isolated x86-64 QNX guest with no network and a private QNX6 test
disk, then stops it. Results: `measurements/cache-memgov/<run>/report.json`
and `guest.log`. Add `-Live` for serial progress. This development test uses
Python; Arm and physical-laptop execution need separate target validation.
