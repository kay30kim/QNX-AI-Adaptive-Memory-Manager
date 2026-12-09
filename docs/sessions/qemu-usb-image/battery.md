| Scenario | Round | Mode | Result | Checks |
|---|---|---|---|---|
| cockpit | 1 | baseline (sizes x1.99) | recorded (baseline) |  |
| cockpit | 1 | managed (sizes x1.99) | PASS | PASS caps_by_process.media-indexer >= 1.0: 1<br>PASS peak_reported_held.ota-update >= 33386660.0: 1109393408<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS time_critical_ns == 0.0: 0<br>PASS min_free_bytes >= 133546639.0: 566034432 |

cockpit (managed vs baseline): cluster_on_time_percent, higher is better. Factor median 2.80x (min 2.80x); difference median 57.60 (min 57.60, max 57.60); 1/1 complete pairs.
  also peak_noncritical_private_bytes: median 1892913152 (baseline) vs 1329655808 (managed)
  also peak_used_bytes: median 2146250752 (baseline) vs 1580515328 (managed)
  also time_critical_ns: median 33000213821 (baseline) vs 0.00 (managed)
