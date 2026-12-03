| Metric | cockpit-baseline | cockpit-managed |
|---|---|---|
| memgov | dry-run (observe only) | enforcing |
| Duration | 62.0 s | 62.0 s |
| Cluster frames drawn | 3570 | 3574 |
| Cluster frames lost to memory | 1774 | 0 |
| Cluster frames late (timing) | 54 | 124 |
| Minimum free RAM | 0.3 MiB (315392 B) | 236.8 MiB (248336384 B) |
| Time at LOW | 2.0 s | 24.5 s |
| Time at CRITICAL | 33.0 s | 0.0 s |
| Leak (media-indexer) peak | 583.7 MiB (612048896 B) | 84.7 MiB (88838144 B) |
| Leak frozen after | 4.0 s (dry-run: not applied) | 4.0 s |
| OTA buffer peak | 327.2 MiB (343089152 B) | 481.5 MiB (504885248 B) |
| OTA failed allocations | 97 | 99 |
| nav-cache peak | 160.6 MiB (168411136 B) | 160.6 MiB (168411136 B) |
| nav-cache cache drops on warning | 0 | 1 |
| Decisions (applied / refused) | 24 (0 / 0) | 21 (21 / 0) |
| Tier assignments | 4 (dry-run: not applied) | 7 |
| Caps (freezes) | 5 (dry-run: not applied) | 6 |
| Terminations | 1 (dry-run: not applied) | 0 |
| Level changes | 12 | 4 |
| Tier changes requested (optimizer) | 0 | 2 |
| Decision latency p50 | 40 us | 203 us |
| Decision latency p99 | 4511 us | 4708 us |
| Decision latency max | 4511 us | 4708 us |
| memgov CPU time | 0.057 s | 0.071 s |
| memgov CPU (% of one core) | 0.091% | 0.114% |
| memgov private memory (max) | 3.0 MiB (3100672 B) | 3.0 MiB (3100672 B) |
| Optimizer cycles | 13 | 13 |
| Optimizer median run | 1689 us | 7747 us |
| Optimizer proposals (sent) | 0 (0) | 9 (5) |
