# Advisor input/output contract

For the subsequent real API transport, see [openai-shadow.md](openai-shadow.md).
The contract module below remains an offline validator.

This implements the provider-neutral contract preparation stage. It is an
offline Python boundary matching the observation and plan fields of
`host/memgov-studio/src/advisor.rs` and `optimizer.rs`. It does **not** replace
Studio's advisor process, invoke OpenAI, send measurements, evaluate performance,
or apply a policy. Python's standard library is sufficient.

## Run and inspect

From the repository directory:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\test-advisor-contract.ps1
```

No VM or dashboard key is required. This runs the tests and writes a synthetic
exchange under `measurements/advisor-contract/<run>/`:

| File | What to inspect |
| --- | --- |
| `request.json` | Observation, current solver candidate, request identity and expiry |
| `candidate.json` | A synthetic echo of the solver plan, explicitly not an AI result |
| `validation.json` | `candidate_valid`, `applied: false`, `requires_solver_evaluation: true` |
| `expired-validation.json` | A rejection with a simulated clock at the deadline |

Old example requests expire intentionally. Generate a new exchange to see an
accepted example; do not extend a stale response's timestamp to make it valid.
The fixture's weights/data are illustrative, not benchmark measurements or an
assertion of Studio's current weight values.

## Request fields (version 1)

| Field | Meaning |
| --- | --- |
| `schema_version`, `type` | `1`, `advisor_request` |
| `request_id` | Unique host-generated identity for this exchange |
| `issued_at_ms`, `expires_at_ms` | Host Unix time in milliseconds; TTL 100–60000 ms, default 5000 |
| `snapshot_sha256` | SHA-256 of canonical JSON containing observation and solver plan |
| `observation` | Existing Studio observation shape, described below |
| `solver_plan` | The solver candidate to compare against; not a claimed optimum |

The observation contains guest `t_ns`, `total`, `free`, `tiers`, `bounds`,
`reserve`, `horizon_s`, `weights`, `models`, and `rules`, plus
`type: observation`. Sizes are bytes. Tier values are tenths of a percent,
0–1000. Slopes are bytes/second. Each model contains `pid`, `name`, `class`,
`current`, `slope_bps`, `peak`, `cap`, and `cap_reason`, matching Studio's
`Model::to_json`. Studio excludes protected processes when constructing models;
the next integration must preserve that trusted filtering.

Guest monotonic time is never compared to the host wall clock. TTL checks only
use host time and reject clock rollback before issue time. The hash identifies
the input; it is not authentication and does not prove the snapshot is still
current. Keep the expected request locally, never accept a response-supplied
replacement for it. Current process identity/state must be checked again before
any eventual application (including PID reuse, restart and new pressure).

## Candidate fields (version 1)

```json
{
  "schema_version": 1,
  "type": "advisor_candidate",
  "request_id": "echo-the-host-request-id",
  "snapshot_sha256": "echo-the-host-snapshot-hash",
  "plan": {
    "tier_normal": 900,
    "tier_background": 750,
    "caps": [{"pid": 202, "cap": 33554432}]
  },
  "explanation": "A proposal for evaluation, not evidence of improvement."
}
```

The `plan` has the same shape as Studio `Plan::to_json`. Unlisted processes keep
their settings; cap zero proposes removal. The validator rejects unknown or
duplicate PIDs, critical/unmanaged targets, changes to existing memgov-owned
budget/leak/pressure caps, nonzero caps below 4 MiB or above guest total memory,
and tiers outside the observed bounds. Cap zero or a remotely owned cap follows
Studio's existing `Model::cappable` eligibility rule.

The current C++ cache has a memgov-owned rule budget. This contract deliberately
does not let an advisor replace that budget. A later design must explicitly
choose whether to tune the application cache within its budget or introduce a
separate authorized actuator; connecting an API alone will not change this.

All defined fields are required and extra fields are rejected. Numbers must be
integers where specified (booleans/fractions are rejected), weights finite and
nonnegative, JSON keys unique, explanations bounded, and documents at most
1 MiB. Neither `rules` nor `explanation` is executed or treated as authorization.
No commands, API keys, environment variables, or allocation contents are part of
the observation format. No fields are transmitted in this stage.

## CLI/library boundary

With the same Python executable selected by the PowerShell launcher:

```text
host/advisor_contract.py prepare --observation <studio-observation.json> --solver-plan <plan.json>
host/advisor_contract.py validate --request <request.json> --candidate <candidate.json>
```

JSON is written to stdout; exit 0 means preparation/validation succeeded, exit 2
means rejected. Successful validation returns a `studio_candidate` in the old
`type: plan` shape, but no code forwards it to Studio yet. Do not use the old
Studio parser directly for untrusted API output: it currently defaults/skips
some invalid fields. The new strict boundary must be wired before forwarding.

The [OpenAI shadow advisor](openai-shadow.md) now records proposals and structural
plan differences without changing the running policy. Its authenticated synthetic
connection check passed on 2026-12-02. [QNX shadow comparison](qnx-shadow-comparison.md)
now connects captured/recorded observations and the shared Rust objective evaluator.
The separate [Step 14 live runner](live-advisor.md) now implements continuous
input, fresh-state checks, guarded asynchronous trials and rollback. This offline
contract module still does not apply policies. Valid JSON and admissible settings
alone do not establish better memory use or latency; measured repeated comparisons
remain Step 15.

Suggested commit: `feat: define and validate offline advisor request and candidate contracts`
