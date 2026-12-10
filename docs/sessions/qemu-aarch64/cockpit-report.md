| Metric | 20261210-050246-cockpit-baseline | 20261210-050400-cockpit-managed |
|---|---|---|
| Target (detected by memgov-identify) | unknown | unknown |
| Target profile (requested) | qemu | qemu |
| memgov | dry-run (observe only) | enforcing |
| Duration | 62.0 s | 62.0 s |
| Cluster frames attempted | 3586 | 3577 |
| Time in system sampling gaps | 0.0 s | 0.0 s |
| Cluster frames on time | 1442 | 2768 |
| Cluster attempts on time | 40.21% | 77.38% |
| Cluster counter source | cluster.log | cluster.log |
| Last cluster frame count in stream | 3586 | 3577 |
| Cluster frames lost to memory | 1711 | 0 |
| Cluster frames late (timing) | 433 | 809 |
| Minimum free RAM | 0.9 MiB (962560 B) | 499.3 MiB (523534336 B) |
| Peak RAM in use | 2047.1 MiB (2146521088 B) | 1548.7 MiB (1623949312 B) |
| Peak private RAM of normal + background processes | 1838.8 MiB (1928142848 B) | 1340.3 MiB (1405374464 B) |
| Time at LOW | 0.5 s | 23.0 s |
| Time at CRITICAL | 29.5 s | 0.0 s |
| Leak (media-indexer) peak | 988.5 MiB (1036533760 B) | 128.8 MiB (135098368 B) |
| Leak frozen after | 3.5 s (dry-run: not applied) | 4.0 s |
| OTA buffer peak | 998.5 MiB (1047040000 B) | 1178.9 MiB (1236152320 B) |
| OTA failed allocations | 79 | 79 |
| nav-cache peak | 320.7 MiB (336261120 B) | 320.7 MiB (336261120 B) |
| nav-cache cache drops on warning | 0 | 2 |
| Decisions (applied / refused) | 16 (0 / 0) | 23 (23 / 0) |
| Tier assignments | 4 (dry-run: not applied) | 9 |
| Caps (freezes) | 3 (dry-run: not applied) | 5 |
| Terminations | 1 (dry-run: not applied) | 0 |
| Level changes | 6 | 4 |
| Tier changes requested (optimizer) | 0 | 3 |
| Decision latency p50 | 605 us | 3499 us |
| Decision latency p99 | 14652 us | 15907 us |
| Decision latency max | 14652 us | 15907 us |
| Reaction latency (kernel trigger to limit) p50 | 479 us | 822 us |
| Reaction latency p99 | 679 us | 3499 us |
| Planner forecast checks (30 s windows) | 6 | 6 |
| Forecast error of min free, median |err| | 962.5 MiB (1009225728 B) | 775.4 MiB (813083420 B) |
| Forecast error of min free, p90 |err| | 1410.5 MiB (1479061504 B) | 907.0 MiB (951018055 B) |
| Forecast bias, median (+ = optimistic) | +962.5 MiB | +775.4 MiB |
| memgov CPU time | 0.539 s | 0.443 s |
| memgov CPU (% of one core) | 0.869% | 0.714% |
| memgov private memory (max) | 3.5 MiB (3633152 B) | 3.5 MiB (3633152 B) |
| memgov lifetimes in the recording | 1 | 1 |
| Optimizer cycles | 13 | 13 |
| Optimizer median run | 1628 us | 16223 us |
| Optimizer proposals (sent) | 2 (0) | 5 (5) |

20261210-050246-cockpit-baseline target: unknown because CPUID evidence unavailable; PCI evidence unavailable (the PCI server listed no device); a missing hypervisor bit alone does not prove bare metal.

20261210-050400-cockpit-managed target: unknown because CPUID evidence unavailable; PCI evidence unavailable (the PCI server listed no device); a missing hypervisor bit alone does not prove bare metal.
