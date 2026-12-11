# memgov controller protocol (mgp/1)

This is the contract between a target and its supervisory controllers. Every target runs memgov (the
resource manager that enforces memory policy) and memgov-agent, the gateway that implements this
protocol. A supervisory controller is memgov-supervisor or any other program that speaks mgp/1.

The design rules come first, because the rest follows from them:

1. **The target keeps final authority.** Controllers propose; memgov decides. Every command and
   every ruleset is re-checked by memgov itself (token, age, bounds, grammar, activation guard),
   whatever the controller already checked.
2. **No networking or serialization in the real-time path.** memgov never talks to a network. It
   publishes telemetry into a bounded in-memory ring and accepts binary devctl requests. JSON,
   sockets and SSH live in memgov-agent, at normal priority.
3. **Losing every controller is a normal state.** When the lease is not renewed, memgov falls back to
   its own policy and to the validated rules stored on the target.

## Transport, identity, authentication

| Layer | Local controller | Remote controller |
|---|---|---|
| byte stream | Unix socket `/data/home/root/memgov/agent.sock` (mode 0600, root only) | `ssh root@target /data/home/root/memgov/memgov-agent --link`: stdin/stdout bridged to the same socket |
| authentication | the socket's file permissions (root) | OpenSSH public key (root's `authorized_keys`) |
| encryption | not needed (same host) | OpenSSH |
| liveness | agent heartbeat every 1 s | the same, plus `ServerAliveInterval=1 ServerAliveCountMax=3` on ssh |

No custom TCP listener exists. An attacker who can reach the target's network but holds no key
cannot speak the protocol. Authorization after authentication works in three layers:

* **Role.** In `hello` the controller declares `observer`, `standby` or `primary`. An observer cannot
  hold the lease, send commands or deploy rules.
* **Lease.** Commands and deployments need the fenced lease (below).
* **memgov's own checks.** Classes and targets are bounded: never critical, protected or unmanaged
  processes. Commands and rules are rate- and size-limited. New rules can only be activated through
  the shadow-first guard.

Identity: the target reports its host name and a per-connection session id in the `hello` ack. A
controller names itself (`controller`) and that name is recorded as the lease holder and as the
source of every command in memgov's journal and telemetry.

## Framing and versioning

* One JSON object per line (NDJSON), UTF-8/ASCII, `\n` terminated.
* Every message carries `"v": 1`. A message with another version is answered with
  `error/version` and ignored. A new major version gets a new number. Fields may be added within a
  version; receivers ignore unknown fields.
* Line limits: 64 KiB from a controller and 128 KiB from the agent. A longer line is dropped whole
  and never split into fragments that could parse as something else. The parser (`mg_json.h`) is
  bounded in tokens and depth and structurally strict.

## Sequence numbers, duplicates, idempotency

* Every request carries `seq`, strictly increasing within a session (one connection).
* The agent answers every request with exactly one `ack` (or `error`) whose `re` is the request's
  `seq`.
* A request whose `seq` is not above the last one is a duplicate. If its ack is still in the 16-entry
  ack cache, the same ack is sent again and the request is **not executed again**. Otherwise the
  answer is `error/stale_seq`.
* Idempotent by content:
  * deploying the ruleset that is already installed answers `already installed (idempotent)`;
  * renewing a lease with the current token only extends it;
  * a command carries its target-clock basis and TTL, so a late replay is refused as stale.
* Agent-to-controller messages carry their own `seq` (per agent), so a controller can detect gaps
  in telemetry.

## Timeouts, backpressure, bounded queues

| Item | Bound |
|---|---|
| controller request without an answer | the controller gives up after 5 s (memgov-supervisor logs a timeout) |
| link silence | 5 s without any message (heartbeats are every 1 s): the controller drops and reconnects the link with backoff 1, 2, 4 ... 30 s |
| agent output queue per controller | 1 MiB. Above 75 % full, telemetry is dropped first (counted in `tel_dropped` and reported in every heartbeat). If even an essential message (ack, incident, rule outcome) does not fit, the controller is not reading and is disconnected. |
| controllers per agent | 4. A fifth connection is refused with `error/busy`. |
| probes | 4 per second per controller; each result at most 24 KiB |
| memgov's telemetry ring | 256 records. A slow reader loses the oldest ones and gets an `overflow` record; memgov never blocks on a reader. |
| supervisor send queue | 256 messages, written by its own thread, so a stalled network never blocks the control loop |

## Arbitration: the fenced lease

Exactly one controller steers memgov at a time. The lease lives **in memgov**, not in the agent or
the controllers, so it survives agent restarts and controller crashes.

* `DCMD_MEMGOV_LEASE2`: the request carries holder, mode, priority (1–9), duration and token. The
  token is (epoch, nonce): the epoch increases on every grant; the nonce is random per grant.
* Outcomes:
  * `granted`: the lease was free;
  * `renewed`: the right token;
  * `released`: the right token with ms = 0;
  * `preempted`: a strictly higher priority took it from a live holder; memgov first falls back,
    then grants;
  * `busy`: a live holder with equal or higher priority;
  * `stale`: a wrong or expired token.
* **Fencing.** Every command (`DCMD_MEMGOV_COMMAND`) and every deployment while a fenced lease is live
  must present the current token. A controller that lost the lease, through expiry, preemption or a
  partition, gets `stale` and changes nothing, even if its messages arrive late. While a fenced lease
  is live, the older token-less requests (`SET_PROC`, `SET_TIER`, `LEASE`, `LIVE_PLAN`) are refused
  with `EBUSY`, so a legacy tool cannot steer around the holder.
* **Split brain.** Two controllers can both believe they are primary, for example on both sides of a
  partition. Only the one whose token memgov accepts can act. The other sees `stale`, `busy` or
  `fenced` and steps down.
* **Expiry and fallback.** If the holder does not renew within `ms`, memgov falls back on its own
  tick: it reverts the tiers the controller set, drops remote caps and runs its rules. If the
  controller's link closes, the agent releases the lease at once instead of waiting.
* **Hysteresis.** memgov-supervisor, as standby, takes a free lease only after it has stayed free for
  `standby.takeover_ms` (2 s). As primary, it preempts a lower-priority holder only after its own link
  has been up for `primary.preempt_after_ms` (5 s). A flapping primary therefore does not keep
  preempting the standby.

## Messages

Controller to agent (requests):

| type | fields | effect |
|---|---|---|
| `hello` | `controller`, `role` (primary/standby/observer), `priority`, `telemetry` (all/events/none) | capability negotiation; must come first |
| `lease` | `op` (acquire/renew/release), `ms`, `mode` | relayed to `DCMD_MEMGOV_LEASE2` with the session's token (the token stays on the target) |
| `command` | `epoch`, `op` (ping/set_tier/set_cap/reclaim), `cls`, `tier`, `glob`, `mib`, `basis_t_ns`, `ttl_ms`, `reason` | relayed to `DCMD_MEMGOV_COMMAND`. The agent refuses an epoch that is not the session's own (fencing at the agent too). memgov refuses stale or out-of-bounds commands. |
| `rules` | `text` (a whole ruleset, at most 10 KiB) | parsed by the agent, then by memgov (`DCMD_MEMGOV_RULES`). On success the agent persists it to the target's knowledge base atomically with a CRC. |
| `probe` | `probe` (accounting/shm/vmstat/history/incidents/profiles/rules/ruleset/heap), `glob`, `seconds`, `n` | typed, bounded diagnostics; rate-limited |
| `ping` | | `pong` |
| `bye` | | releases the lease if held, then closes |

`set_cap` additionally requires `pid`, `start_ns`, `name_crc` (CRC-32 of the
telemetry process name), `expected_cap`, `cls` (expected class) and `cap` in bytes.
The governor rechecks identity, current usage and policy; critical/protected/unmanaged
processes and configured/leak/pressure budgets cannot be changed. A positive cap
must be at least current usage and `cap.min`; zero removes a remote cap. The native
command keeps its original size by sharing the reclaim-pattern storage with cap
identity fields. Deploy matching governor/agent/supervisor binaries for this new op.

Agent to controller:

| type | content |
|---|---|
| `ack` | `re`, `ok`, `code` (errno), `message`, plus request-specific fields: `outcome`, `epoch`, `holds` for leases, `applied` for commands, `installed`, `set_version`, `persisted` for rules, `probe` and `data` for probes |
| `tel` | `rec`: one memgov record (sample, decision, event, lease event) as memgov published it |
| `hb` | every 1 s: memgov up, level, free, total, lease holder and time left, `you_hold`, `epoch`, `queue`, `tel_dropped`, `incident_open` |
| `incident` | `phase: open` (trigger, bounded evidence at the trigger) and `phase: close` (the full record with the investigator's finding, recurrence and novelty) |
| `rule_outcome` | a learned rule's firing judged 30 s later: `incident_followed` (with lead time), `no_incident`, `during_incident` |
| `agent` | `memgov_up` / `memgov_down` |
| `error` | `re`, `code` (bad_json, version, no_seq, stale_seq, no_hello, unknown_type, busy), `message` |

## Telemetry, snapshots, reconciliation

* Telemetry is memgov's own record stream, wrapped in `tel` and forwarded without being reinterpreted.
  `telemetry: events` sends only decisions and events, for low-bandwidth links.
  Samples include configured tier bounds, critical exit percentage and minimum cap,
  so a planner connecting after startup can use the actual target configuration.
* A snapshot of the target's state is available at any time:
  * `hello` ack: memgov status, lease, ruleset version, knowledge-base counts;
  * the `rules` and `ruleset` probes: what memgov runs and what is persisted;
  * the `incidents` and `profiles` probes: recent incidents and workload knowledge.
* **Reconciliation after a reconnect.** The controller reads the target's ruleset (`ruleset` probe)
  and compares it with what it decided. A rule memgov demoted while the controller was away is
  adopted as demoted. Otherwise the controller redeploys only if the two differ.
* **Knowledge synchronization.** The target's knowledge base is the reference for what the target
  runs. The controller keeps its own: candidates and their evidence, the incident history used for
  mining and replay, and its AI consultation log. On a reconnect, nothing in the target's knowledge
  is overwritten except the ruleset, and only through the same guarded deployment.

## Resource limits on the target

| Component | Bound |
|---|---|
| memgov-agent | static buffers; 4 controllers × (1 MiB output + 64 KiB input); 80 samples × 96 processes of history; 32 incidents, 64 fingerprints, 64 profiles, 32 rule statistics |
| a `/dev/shmem` mapping scan | at most 512 processes × 1024 mappings |
| memgov's learned rules | at most 32 rules × 4 conditions, 64 distinct globs, 10 KiB of text. Evaluation costs O(rules × conditions × processes) bit tests per tick. |

## Failure behaviour (measured: docs/experiments.md)

| Failure | What happens |
|---|---|
| controller process dies or the PC disappears (TCP closes) | the link process sees end of input; the agent closes the session and releases the lease at once; memgov falls back |
| network stalls (no FIN, no RST) | the lease is no longer renewed; memgov's lease expires after `ms` and memgov falls back on its own tick; the stalled controller's late messages are refused by fencing |
| memgov-agent dies | the lease is not renewed and memgov falls back on expiry; telemetry for controllers stops; memgov is unaffected |
| memgov restarts | it reloads the validated ruleset from the knowledge base (CRC-checked); the agent reconnects its stream (`memgov_down`/`memgov_up`) |
| a knowledge file is damaged | its CRC fails, it is ignored and reported, and the defaults apply |
