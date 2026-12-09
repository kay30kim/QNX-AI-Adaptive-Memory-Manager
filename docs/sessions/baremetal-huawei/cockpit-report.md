| Metric | 20261209-064037-cockpit-baseline | 20261209-064158-cockpit-managed |
|---|---|---|
| memgov | dry-run (observe only) | enforcing |
| Duration | 65.0 s | 65.0 s |
| Cluster frames attempted | 3600 | 3600 |
| Time in system sampling gaps | 0.0 s | 0.0 s |
| Cluster frames on time | 1867 | 3600 |
| Cluster attempts on time | 51.86% | 100.00% |
| Cluster counter source | cluster.log | cluster.log |
| Last cluster frame count in stream | 3541 | 3541 |
| Cluster frames lost to memory | 1733 | 0 |
| Cluster frames late (timing) | 0 | 0 |
| Minimum free RAM | 1.1 MiB (1163264 B) | 1718.5 MiB (1802022912 B) |
| Peak RAM in use | 7121.6 MiB (7467511808 B) | 5404.1 MiB (5666652160 B) |
| Peak private RAM of normal + background processes | 6627.0 MiB (6948909056 B) | 4919.1 MiB (5158092800 B) |
| Time at LOW | 2.0 s | 19.0 s |
| Time at CRITICAL | 33.0 s | 0.0 s |
| Leak (media-indexer) peak | 4128.6 MiB (4329189376 B) | 635.8 MiB (666714112 B) |
| Leak frozen after | 4.2 s (dry-run: not applied) | 4.7 s |
| OTA buffer peak | 3124.7 MiB (3276464128 B) | 4178.7 MiB (4381720576 B) |
| OTA failed allocations | 90 | 55 |
| nav-cache peak | 1113.1 MiB (1167138816 B) | 1113.1 MiB (1167138816 B) |
| nav-cache cache drops on warning | 0 | 2 |
| Decisions (applied / refused) | 13 (0 / 0) | 23 (23 / 0) |
| Tier assignments | 4 (dry-run: not applied) | 9 |
| Caps (freezes) | 3 (dry-run: not applied) | 4 |
| Terminations | 1 (dry-run: not applied) | 0 |
| Level changes | 4 | 4 |
| Tier changes requested (optimizer) | 0 | 3 |
| Decision latency p50 | 72 us | 373 us |
| Decision latency p99 | 802 us | 1828 us |
| Decision latency max | 802 us | 1828 us |
| Reaction latency (kernel trigger to limit) p50 | 52 us | 77 us |
| Reaction latency p99 | 75 us | 524 us |
| Planner forecast checks (30 s windows) | 7 | 7 |
| Forecast error of min free, median |err| | 3147.9 MiB (3300835328 B) | 1334.2 MiB (1398959596 B) |
| Forecast error of min free, p90 |err| | 4933.8 MiB (5173460992 B) | 3207.5 MiB (3363303424 B) |
| Forecast bias, median (+ = optimistic) | +3147.9 MiB | +1334.2 MiB |
| memgov CPU time | 0.111 s | 0.092 s |
| memgov CPU (% of one core) | 0.171% | 0.141% |
| memgov private memory (max) | 3.3 MiB (3502080 B) | 3.3 MiB (3502080 B) |
| memgov lifetimes in the recording | 1 | 1 |
| Optimizer cycles | 14 | 13 |
| Optimizer median run | 3823 us | 22261 us |
| Optimizer proposals (sent) | 2 (0) | 5 (5) |
