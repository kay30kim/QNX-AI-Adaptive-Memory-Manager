# OpenAI shadow advisor

This sends one request to OpenAI Responses API, strictly validates the proposed
policy, and records it beside the supplied solver plan. It has no SSH, memgov
command, or policy-file writer. Every outcome has `applied: false`.

For measured QNX input, solver objective evaluation and HTML comparison bars, use
[QNX shadow comparison](qnx-shadow-comparison.md). The one-shot command described
on this page remains a connection/contract check with a structural comparison.

## First connection check

Set the Windows **user** environment variable `OPENAI_API_KEY` to your complete
OpenAI Secret value, not its tracking ID. Do not store the key in this repository
or paste it into chat. The launcher checks Process, User, then Machine scope,
using the first nonempty value. It never prints the key. After replacing a key,
reload the User value in the PowerShell session used to launch the advisor so an
old process value does not override it.

For hidden entry with authentication before saving, run this single command and
paste the Secret only when the prompt appears:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\set-openai-key.ps1
```

This makes a model-list authentication request (no inference tokens), then saves
the User environment variable only on HTTP 200. Empty/invalid entries do not
erase an existing key. A restricted key must permit listing models for this
setup check. It prints `SUCCESS` or a sanitized error, never the Secret. A child
PowerShell cannot update its parent's environment. After successful setup, reload
the saved User value with the assignment below; this also works when a terminal
application still inherits an old environment. A stale Machine value is not
changed.

From the repository directory:

```powershell
$env:OPENAI_API_KEY = [Environment]::GetEnvironmentVariable('OPENAI_API_KEY', 'User')
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\run-openai-shadow.ps1
```

This makes **one billable API request**, with a 2048 output-token limit and no
automatic retries. No VM or dashboard key is required. Default input is explicitly
synthetic: the example observation and no-change reference plan from the contract
fixtures. It tests the connection, not AI optimization on a running workload.
The current default model is `gpt-6.1-terra`; override with `-Model <model-id>`
or `OPENAI_MODEL`. The model must support Responses, structured outputs, and
`reasoning.effort: low`.

The API address is fixed to `https://api.openai.com/v1/responses`. Redirects are
refused. TLS verification remains enabled. Request storage is disabled with
`store: false`; this does not mean all provider retention is disabled.

The printed folder under `measurements/openai-shadow/` contains:

| File | Meaning |
| --- | --- |
| `request.json` | Local observation, solver reference, identity and 60-second shadow expiry |
| `candidate.json` | Parsed API proposal, if the model returned a candidate |
| `validation.json` | Present only when the local contract accepted the candidate |
| `report.json` | Status, model, elapsed time, returned token usage, plan differences and `applied: false` |

`candidate_valid_not_applied` means the JSON and policy constraints passed.
`comparison.kind: plan_difference_only` compares proposed tiers/caps, **not**
solver objective cost or measured memory/latency. `better_than_solver` is null.
No numeric monetary estimate is invented; token usage is recorded when supplied
by the API. Actual charges are available in the OpenAI project usage/billing UI.

## Supply a recorded Studio observation and solver plan

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\run-openai-shadow.ps1 -Observation C:\path\observation.json -SolverPlan C:\path\solver-plan.json
```

Both inputs are required together. See [advisor-contract.md](advisor-contract.md)
for their exact format. This sends those JSON values to OpenAI. There is no live
Studio telemetry subscription yet. A fresh request deadline only bounds response
waiting; it does not make an old recorded observation current. Do not apply these
outputs without fresh process-state validation and solver/experimental evaluation.

## Failure behavior

- Missing key: rejected before any network request.
- HTTP 401: OpenAI rejected authentication. Verify a valid project Secret value
  and replace `OPENAI_API_KEY`; check for an old process-level value.
- HTTP 403/404: check project/model access. No automatic model substitution.
- HTTP 429: check project quota/rate limits. No retry loop or repeated spending.
- `network_or_timeout`: network/TLS failure or timeout. Calls have a 45-second
  socket timeout; responses past the 60-second shadow deadline are rejected.
- Refusal, incomplete answer, malformed JSON, stale identity or unsafe plan:
  rejected and recorded. The existing QNX control is untouched.

HTTP bodies/headers are not logged because authentication errors can include
sensitive details. Reports redact the active key defensively. Neither model
explanations nor observation text is treated as executable instructions.

## Test without API calls

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\test-openai-shadow.ps1
```

The 12 contract tests and 9 transport/shadow tests use synthetic responses, not
the network. They cover expiry, critical-process protection, malformed/refused
responses, authentication errors, no retry, key redaction and non-application.

## Verified connection

On 2026-12-02, an authenticated Responses API request using the synthetic fixture
completed and passed the local candidate contract validation:

| Check | Observed result |
| --- | --- |
| Model requested / returned | `gpt-6.1-terra` / `gpt-6.1-terra` |
| Status | `candidate_valid_not_applied` |
| Elapsed time | 4,485 ms for this request |
| Token usage | 747 input + 160 output = 907 total |
| Comparison | Same tiers and caps as the supplied synthetic reference plan |
| QNX application / policy change | Both `false` |

Local audit files for this check are in
`measurements/openai-shadow/20261202-224309-625943/`. These generated artifacts
are local outputs, not required checkout files. Earlier HTTP 401 authentication
failures were resolved by saving a valid Secret and reloading the User value.

This verifies authentication, structured API output and local policy validation.
It does not measure memory savings, prove a better policy, or exercise a running
QNX workload. The model retained the supplied reference plan in this example;
solver objective evaluation is still required before any proposal can be applied.

The separate QNX shadow comparison supplies captured/recorded measurements and
scores both plans in Studio's simulator. [Step 14](live-advisor.md) now provides a
dedicated live QNX runner with solver-first control, guarded asynchronous trials
and rollback. This one-shot shadow command remains non-applying. Measured paired
outcomes remain Step 15.
An API connection or a lower predicted cost alone does not establish memory savings.

Official references: [Responses structured outputs](https://developers.openai.com/api/docs/guides/structured-outputs),
[GPT-6.1 Terra](https://developers.openai.com/api/docs/models/gpt-6.1-terra).

Suggested commit: `feat: add OpenAI shadow advisor with strict validation and audit reports`
