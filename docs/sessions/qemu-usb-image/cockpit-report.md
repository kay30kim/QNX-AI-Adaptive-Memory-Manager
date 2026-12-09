| Metric | 20261209-071056-cockpit-baseline | 20261209-071214-cockpit-managed |
|---|---|---|
| memgov | dry-run (observe only) | enforcing |
| Duration | 64.0 s | 62.0 s |
| Cluster frames attempted | 3266 | 3578 |
| Time in system sampling gaps | 0.0 s | 0.0 s |
| Cluster frames on time | 1047 | 3208 |
| Cluster attempts on time | 32.06% | 89.66% |
| Cluster counter source | cluster.log | cluster.log |
| Last cluster frame count in stream | 3266 | 3519 |
| Cluster frames lost to memory | 1576 | 0 |
| Cluster frames late (timing) | 643 | 370 |
| Minimum free RAM | 0.3 MiB (299008 B) | 539.8 MiB (566034432 B) |
| Peak RAM in use | 2046.8 MiB (2146250752 B) | 1507.3 MiB (1580515328 B) |
| Peak private RAM of normal + background processes | 1805.2 MiB (1892913152 B) | 1268.1 MiB (1329655808 B) |
| Time at LOW | 3.0 s | 0.5 s |
| Time at CRITICAL | 33.0 s | 0.0 s |
| Leak (media-indexer) peak | 1050.6 MiB (1101672448 B) | 126.8 MiB (132997120 B) |
| Leak frozen after | 3.5 s (dry-run: not applied) | 3.5 s |
| OTA buffer peak | 892.3 MiB (935673856 B) | 1060.7 MiB (1112178688 B) |
| OTA failed allocations | 63 | 79 |
| nav-cache peak | 312.7 MiB (327868416 B) | 312.7 MiB (327868416 B) |
| nav-cache cache drops on warning | 0 | 7 |
| Decisions (applied / refused) | 13 (0 / 0) | 30 (30 / 0) |
| Tier assignments | 4 (dry-run: not applied) | 7 |
| Caps (freezes) | 3 (dry-run: not applied) | 5 |
| Terminations | 1 (dry-run: not applied) | 0 |
| Level changes | 4 | 14 |
| Tier changes requested (optimizer) | 0 | 2 |
| Decision latency p50 | 3798 us | 1030 us |
| Decision latency p99 | 13685 us | 49684 us |
| Decision latency max | 13685 us | 49684 us |
| Reaction latency (kernel trigger to limit) p50 | 2538 us | 718 us |
| Reaction latency p99 | 3798 us | 3859 us |
| Planner forecast checks (30 s windows) | 7 | 6 |
| Forecast error of min free, median |err| | 1150.2 MiB (1206067200 B) | 773.9 MiB (811463245 B) |
| Forecast error of min free, p90 |err| | 1468.3 MiB (1539596288 B) | 876.3 MiB (918863872 B) |
| Forecast bias, median (+ = optimistic) | +1150.2 MiB | +773.9 MiB |
| memgov CPU time | 1.615 s | 1.384 s |
| memgov CPU (% of one core) | 2.523% | 2.232% |
| memgov private memory (max) | 3.3 MiB (3502080 B) | 3.3 MiB (3502080 B) |
| memgov lifetimes in the recording | 1 | 1 |
| Optimizer cycles | 14 | 13 |
| Optimizer median run | 3167 us | 28350 us |
| Optimizer proposals (sent) | 2 (0) | 3 (3) |
