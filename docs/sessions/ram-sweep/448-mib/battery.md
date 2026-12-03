| Scenario | Round | Mode | Result | Checks |
|---|---|---|---|---|
| ram-contract | 1 | static | FAIL | PASS tile_services == 2.0: 2<br>PASS tile_services_incomplete == 0.0: 0<br>PASS tile_service_mean_us.map-tiles <= 500.0: 82.800<br>FAIL tile_service_mean_us.media-thumbs <= 500.0: 17816.600<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS cluster_prealloc_failed == 0.0: 0<br>FAIL time_critical_ns == 0.0: 39998646055<br>PASS terminations == 0.0: 0<br>PASS reclaim_over_credit == 0.0: 0 |
| ram-contract | 1 | adaptive | PASS | PASS tile_services == 2.0: 2<br>PASS tile_services_incomplete == 0.0: 0<br>PASS tile_service_mean_us.map-tiles <= 500.0: 479.400<br>PASS tile_service_mean_us.media-thumbs <= 500.0: 335<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS cluster_prealloc_failed == 0.0: 0<br>PASS time_critical_ns == 0.0: 0<br>PASS terminations == 0.0: 0<br>PASS reclaim_over_credit == 0.0: 0 |
| ram-contract | 2 | adaptive | FAIL | PASS tile_services == 2.0: 2<br>PASS tile_services_incomplete == 0.0: 0<br>FAIL tile_service_mean_us.map-tiles <= 500.0: 1128.300<br>FAIL tile_service_mean_us.media-thumbs <= 500.0: 1266.400<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS cluster_prealloc_failed == 0.0: 0<br>PASS time_critical_ns == 0.0: 0<br>PASS terminations == 0.0: 0<br>PASS reclaim_over_credit == 0.0: 0 |
| ram-contract | 2 | static | FAIL | PASS tile_services == 2.0: 2<br>PASS tile_services_incomplete == 0.0: 0<br>PASS tile_service_mean_us.map-tiles <= 500.0: 70.900<br>FAIL tile_service_mean_us.media-thumbs <= 500.0: 18503<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS cluster_prealloc_failed == 0.0: 0<br>FAIL time_critical_ns == 0.0: 39499572097<br>PASS terminations == 0.0: 0<br>PASS reclaim_over_credit == 0.0: 0 |

ram-contract (managed vs static): peak_used_bytes, lower is better. Factor median 1.03x (min 1.03x); difference median -13537280 (min -14823424, max -12251136); 2/2 complete pairs.
  also tile_service_mean_us.map-tiles: median 76.85 (static) vs 803.85 (managed)
  also tile_service_mean_us.media-thumbs: median 18160 (static) vs 800.70 (managed)
  also reclaim_credited_bytes: median 0.00 (static) vs 1578631168 (managed)
  also grants_after_reclaim: median 0.00 (static) vs 8.00 (managed)
  also min_free_bytes: median 53700608 (static) vs 67237888 (managed)
