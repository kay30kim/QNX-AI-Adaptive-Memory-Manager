| Scenario | Round | Mode | Result | Checks |
|---|---|---|---|---|
| cockpit | 1 | baseline (sizes x2) | recorded (baseline) |  |
| cockpit | 1 | managed (sizes x2) | PASS | PASS caps_by_process.media-indexer >= 1.0: 1<br>PASS peak_reported_held.ota-update >= 33554432.0: 1233125376<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS time_critical_ns == 0.0: 0<br>PASS min_free_bytes >= 134217728.0: 523534336 |

cockpit (managed vs baseline): cluster_on_time_percent, higher is better. Factor median 1.92x (min 1.92x); difference median 37.17 (min 37.17, max 37.17); 1/1 complete pairs.
  also peak_noncritical_private_bytes: median 1928142848 (baseline) vs 1405374464 (managed)
  also peak_used_bytes: median 2146521088 (baseline) vs 1623949312 (managed)
  also time_critical_ns: median 29502494992 (baseline) vs 0.00 (managed)
