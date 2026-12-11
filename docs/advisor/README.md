# AI advisor (OpenAI) on the fallback ladder

This directory covers PC-side Studio/Python experiments. For local C control and
the optional QNX rule advisor, see the [standalone runtime](../standalone.md).

The top rung of memgov's planning ladder is an OpenAI model. It never controls QNX directly. It
receives a measured QNX observation and the MILP solver's plan, and proposes a plan. That proposal is
validated against a strict contract, re-scored by the same simulation on fresh measurements, and
applied only if it beats the solver and passes every guard; a degradation restores the rules. The
solver below it, memgov's rules below that and plain QNX at the bottom are unchanged
([architecture](../architecture.md)).

These experiments build that rung step by step, each on real QNX guests:

| Experiment | What it adds | Result | Details |
|---|---|---|---|
| Contract | Request and candidate format; invalid proposals rejected offline | Contract and validation complete | [advisor-contract.md](advisor-contract.md) |
| Shadow comparison | The real API on recorded or freshly measured QNX snapshots; both plans scored by Studio's simulator; nothing applied | The verified run was a tie with the solver | [openai-shadow.md](openai-shadow.md), [qnx-shadow-comparison.md](qnx-shadow-comparison.md) |
| Live advisor | Solver-first control of a running guest; validated AI candidates trialled asynchronously, with rollback | Real API runs kept the solver; synthetic fault drills exercise application and rollback | [live-advisor.md](live-advisor.md) |
| Policy benchmark | Rules vs solver vs solver + OpenAI on one cache workload, repeated and matched | 9/9 runs and 3/3 matched groups valid; no AI benefit shown | [policy-benchmark.md](policy-benchmark.md) |
| Multi-application advisor | One guarded policy for three applications, critical application protected, whole-policy rollback | 16/16 fault-drill checks, 12/12 real-API checks; the real proposal tied the solver | [multi-app-advisor.md](multi-app-advisor.md) |
| Multi-application benchmark | 30 jobs: steady, burst and pressure profiles and three 10-minute soaks | 29/30 jobs and 9/10 groups valid; 480,600 requests; all 10 OpenAI proposals valid, none applied | [multi-app-benchmark.md](multi-app-benchmark.md), [stability-validation.md](stability-validation.md), [evidence](../evidence/multi-benchmark/) |
| Cache workload | The C cache service (`src/workloads/memory_workload.c`) on memgov budgets and verified reclaim | 15/15 integration checks | [cache-memgov.md](cache-memgov.md) |
| Memory-control reproduction | Budgets and reclaim on the map/media services, rerun with this toolchain | 6.98x less private RAM for the same OTA input; the 500 µs mean service-time target failed (1,057–1,535 µs) | [memory-control-verification.md](memory-control-verification.md) |

## Bottom line

The guarded path works end to end on QNX: measured input, API call, validation, simulation, trial,
rollback and lease fallback. **No OpenAI proposal has yet beaten the solver**, so no AI policy has
been applied in a measured comparison. Still open:

- an AI proposal that measurably improves memory without a service regression;
- the two RPC timeouts in the hybrid soak of the 2026-12-08 campaign;
- the 500 µs mean service-time target of the memory-control reproduction.

## Run

Python 3 on the host. `OPENAI_API_KEY` is optional: every runner has a mode without API calls, and
Studio never calls a paid API by itself. Set the key with `scripts\advisor\set-openai-key.ps1`, which
checks it against the API and never writes it to a project file.

```powershell
scripts\manual\start-manual-studio.ps1             # Studio with an "Ask AI once" button (see ../manual-demo.md)
scripts\advisor\run-live-advisor.ps1 -FaultDrill   # live advisor, synthetic candidates, no API
scripts\advisor\run-multi-advisor.ps1              # three applications under one policy
scripts\advisor\benchmark-advisor.ps1 -Apps multi        # rules vs solver vs solver + OpenAI, repeated
python tests\test_live_advisor.py                  # one of the 13 host test files (151 tests, no VM, no API)
```

These runners boot their own diskless QNX guests in QEMU from a separate boot template
(`..\qnx-hello-vm`). The one-command demonstration in the [README](../../README.md#quick-start) does
not need it.
