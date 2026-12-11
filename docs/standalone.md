# Standalone QNX runtime

`memgov-run` starts guard/memgov, agent and the local C supervisor in order.
AI is optional and configured in `memgov-supervisor.conf` (default `none`).
The C runtime needs no external PC, Python, Rust or PowerShell.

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
and the standard target libraries. Default local operation needs no network.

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

## Optional AI advisor

Set `ai.provider` in `memgov-supervisor.conf` (or your `-s` configuration):

| `ai.provider` | Required setup |
| --- | --- |
| `none` | Local forecasting and rule-based control; no AI calls (default). |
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
rule advisor is separate from the Python Studio tier/cap and Rust solver path.

Events: `runtime/memgov-supervisor.log`; answers/errors:
`runtime/supervisor-kb/sup-ai.kb`.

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

This command uses Python to run the cache, lifecycle and C advisor tests in one
isolated x86-64 QNX guest with a private disk. It uses labelled fixtures and mock
curl, with no network or real API calls; it does not measure AI quality or savings.
Results: `measurements/cache-memgov/<run>/report.json` and `guest.log`; add `-Live`
for serial progress. Arm and physical-laptop execution need separate validation.
