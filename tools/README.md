# Research and experiment tools

These tools are opt-in development utilities, not part of the QNX runtime deployment.

| Location | Purpose |
| --- | --- |
| `research/qnx_primitives_probe.c` | Initial QNX memory/ability research; instructions and findings in [research.md](../docs/research.md). |
| `experiments/ram-sweep.ps1` | VirtualBox capacity sweep; deliberately powers the selected VM off and on. |
| `experiments/run-learning.ps1` | Learned-policy and failure experiments on an explicitly selected target. |

Run the scripts from the repository root using their paths above. Each script resolves
the repository relative to its own location. Their results still go to the existing
`sessions/` or `measurements/` directories. Archived evidence has not moved.

Studio's experiment analysis lives in `host/memgov-studio/src/experiments/`.
Its existing report, battery and capacity commands still use these modules, so they
remain compiled into the host tool. QNX runtime sources, the solver, and advisor
validation/rollback are retained in their existing components.
