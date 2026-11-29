| Metric | cockpit-baseline | cockpit-managed |
|---|---|---|
| memgov | dry-run (observe only) | enforcing |
| Duration | 67.5 s | 67.5 s |
| Cluster frames drawn | 3494 | 3495 |
| Cluster frames lost to memory | 1756 | 0 |
| Cluster frames late (timing) | 45 | 82 |
| Minimum free RAM | 1.4 MiB (1499136 B) | 240.1 MiB (251711488 B) |
| Time at LOW | 2.0 s | 24.5 s |
| Time at CRITICAL | 32.0 s | 0.0 s |
| Leak (media-indexer) peak | 579.7 MiB (607846400 B) | 36.6 MiB (38408192 B) |
| Leak frozen after | 4.0 s (dry-run: not applied) | 1.6 s |
| OTA buffer peak | 337.2 MiB (353595392 B) | 539.6 MiB (565821440 B) |
| OTA failed allocations | 96 | 100 |
| nav-cache peak | 160.6 MiB (168411136 B) | 160.6 MiB (168411136 B) |
| nav-cache cache drops on warning | 0 | 1 |
| Decisions (applied / refused) | 22 (0 / 0) | 20 (20 / 0) |
| Tier assignments | 4 (dry-run: not applied) | 8 |
| Caps (freezes) | 5 (dry-run: not applied) | 3 |
| Terminations | 1 (dry-run: not applied) | 0 |
| Level changes | 10 | 4 |
| Tier changes requested (optimizer) | 0 | 3 |
| Decision latency p50 | 32 us | 62 us |
| Decision latency p99 | 1642 us | 492 us |
| Decision latency max | 1642 us | 492 us |
| memgov CPU time | 0.049 s | 0.082 s |
| memgov CPU (% of one core) | 0.072% | 0.121% |
| memgov private memory (max) | 2.9 MiB (3051520 B) | 2.9 MiB (3051520 B) |
| Optimizer cycles | 13 | 13 |
| Optimizer median run | 20 us | 19 us |
| Optimizer proposals (sent) | 3 (0) | 5 (4) |
