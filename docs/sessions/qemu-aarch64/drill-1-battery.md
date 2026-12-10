| Scenario | Round | Mode | Result | Checks |
|---|---|---|---|---|
| fallback-drill | 1 | managed (sizes x2) | FAIL | FAIL control_fallbacks >= 2.0: 1<br>PASS control_recoveries >= 1.0: 1<br>FAIL lease_fallbacks >= 2.0: 1<br>PASS memgov_restarts >= 1.0: 1<br>PASS cluster_frames_lost_to_memory == 0.0: 0 |
