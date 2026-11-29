| Case | Planner | Cost | Min free (30 s) | Keeps 128 MiB reserve | Critical deficit | Caps | Tiers | Time |
|---|---|---|---|---|---|---|---|---|
| **quiet** (3 procs): nothing grows | current policy | 7.5 | 730.0 MiB | yes | 0.0 MiB*s | 0 | 900/750 | - |
|  | grid search | 4.0 | 730.0 MiB | yes | 0.0 MiB*s | 0 | 950/850 | 26 us |
|  | MILP (HiGHS) | 4.0 | 730.0 MiB | yes | 0.0 MiB*s | 0 | 950/850 | 1.9 ms (optimal) |
| **fast-leak** (2 procs): a background leak at 20 MiB/s | current policy | 4167.5 | 256.0 MiB | yes | 0.0 MiB*s | 0 | 900/750 | - |
|  | grid search | 2323.5 | 457.0 MiB | yes | 0.0 MiB*s | 1 | 950/850 | 20 us |
|  | MILP (HiGHS) | 789.0 | 202.0 MiB | yes | 0.0 MiB*s | 1 | 950/850 | 88.3 ms (optimal) |
| **slow-leak** (3 procs): a 5 MiB/s leak, below the rules' detector | current policy | 7.5 | 302.5 MiB | yes | 0.0 MiB*s | 0 | 900/750 | - |
|  | grid search | 4.0 | 302.5 MiB | yes | 0.0 MiB*s | 0 | 950/850 | 26 us |
|  | MILP (HiGHS) | 4.0 | 302.5 MiB | yes | 0.0 MiB*s | 0 | 950/850 | 14.4 ms (optimal) |
| **leak-and-ota** (3 procs): a leak while an OTA buffer holds 420 MiB | current policy | 129307.5 | 48.0 MiB | no | 0.0 MiB*s | 0 | 900/750 | - |
|  | grid search | 122353.5 | 48.0 MiB | no | 0.0 MiB*s | 1 | 950/850 | 26 us |
|  | MILP (HiGHS) | 122353.5 | 48.0 MiB | no | 0.0 MiB*s | 1 | 950/850 | 85.7 ms (optimal) |
| **two-growers** (4 procs): map update and browser grow 8 MiB/s each | current policy | 4992.5 | 153.6 MiB | yes | 0.0 MiB*s | 0 | 900/850 | - |
|  | grid search | 1851.0 | 240.0 MiB | yes | 0.0 MiB*s | 2 | 950/850 | 68 us |
|  | MILP (HiGHS) | 1382.0 | 170.0 MiB | yes | 0.0 MiB*s | 2 | 950/850 | 398.2 ms (optimal) |
| **spike-full-bg** (3 procs): nav-cache spikes 160 MiB, background holds 480 MiB | current policy | 0.0 | 157.0 MiB | yes | 0.0 MiB*s | 0 | 950/850 | - |
|  | grid search | 0.0 | 157.0 MiB | yes | 0.0 MiB*s | 0 | 950/850 | 14 us |
|  | MILP (HiGHS) | 0.0 | 157.0 MiB | yes | 0.0 MiB*s | 0 | 950/850 | 777 us (optimal) |
| **twelve-apps** (12 procs): 12 processes, some growing | current policy | 59541.0 | 102.4 MiB | no | 0.0 MiB*s | 0 | 900/750 | - |
|  | grid search | 30641.8 | 128.0 MiB | yes | 0.0 MiB*s | 2 | 875/850 | 293 us |
|  | MILP (HiGHS) | 8339.8 | 128.5 MiB | yes | 0.0 MiB*s | 10 | 950/850 | 411.4 ms (gap limit) |
| **forty-apps** (41 procs): 41 processes, many growing | current policy | 261478.5 | 0.0 MiB | no | 0.0 MiB*s | 0 | 900/750 | - |
|  | grid search | 260083.8 | 0.0 MiB | no | 0.0 MiB*s | 3 | 950/850 | 4.1 ms |
|  | MILP (HiGHS) | 220913.3 | 0.0 MiB | no | 0.0 MiB*s | 30 | 950/600 | 831.8 ms (time limit (best found)) |
