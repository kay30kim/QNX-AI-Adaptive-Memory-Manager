| Scenario | Round | Mode | Result | Checks |
|---|---|---|---|---|
| ram-contract | 1 | plain | PASS | PASS tile_services == 2.0: 2<br>PASS tile_services_incomplete == 0.0: 0<br>PASS tile_service_mean_us.map-tiles <= 500.0: 112.800<br>PASS tile_service_mean_us.media-thumbs <= 500.0: 95.600<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS cluster_prealloc_failed == 0.0: 0<br>PASS time_critical_ns == 0.0: 0<br>PASS terminations == 0.0: 0<br>PASS reclaim_over_credit == 0.0: 0 |
| ram-contract | 1 | static | PASS | PASS tile_services == 2.0: 2<br>PASS tile_services_incomplete == 0.0: 0<br>PASS tile_service_mean_us.map-tiles <= 500.0: 113<br>PASS tile_service_mean_us.media-thumbs <= 500.0: 127.500<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS cluster_prealloc_failed == 0.0: 0<br>PASS time_critical_ns == 0.0: 0<br>PASS terminations == 0.0: 0<br>PASS reclaim_over_credit == 0.0: 0 |
| ram-contract | 1 | adaptive | PASS | PASS tile_services == 2.0: 2<br>PASS tile_services_incomplete == 0.0: 0<br>PASS tile_service_mean_us.map-tiles <= 500.0: 106.800<br>PASS tile_service_mean_us.media-thumbs <= 500.0: 88.500<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS cluster_prealloc_failed == 0.0: 0<br>PASS time_critical_ns == 0.0: 0<br>PASS terminations == 0.0: 0<br>PASS reclaim_over_credit == 0.0: 0 |
| ram-contract | 2 | static | PASS | PASS tile_services == 2.0: 2<br>PASS tile_services_incomplete == 0.0: 0<br>PASS tile_service_mean_us.map-tiles <= 500.0: 103.700<br>PASS tile_service_mean_us.media-thumbs <= 500.0: 104.500<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS cluster_prealloc_failed == 0.0: 0<br>PASS time_critical_ns == 0.0: 0<br>PASS terminations == 0.0: 0<br>PASS reclaim_over_credit == 0.0: 0 |
| ram-contract | 2 | adaptive | PASS | PASS tile_services == 2.0: 2<br>PASS tile_services_incomplete == 0.0: 0<br>PASS tile_service_mean_us.map-tiles <= 500.0: 92.800<br>PASS tile_service_mean_us.media-thumbs <= 500.0: 118.400<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS cluster_prealloc_failed == 0.0: 0<br>PASS time_critical_ns == 0.0: 0<br>PASS terminations == 0.0: 0<br>PASS reclaim_over_credit == 0.0: 0 |
| ram-contract | 2 | plain | PASS | PASS tile_services == 2.0: 2<br>PASS tile_services_incomplete == 0.0: 0<br>PASS tile_service_mean_us.map-tiles <= 500.0: 140.700<br>PASS tile_service_mean_us.media-thumbs <= 500.0: 112<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS cluster_prealloc_failed == 0.0: 0<br>PASS time_critical_ns == 0.0: 0<br>PASS terminations == 0.0: 0<br>PASS reclaim_over_credit == 0.0: 0 |

ram-contract (managed vs plain): peak_used_bytes, lower is better. Factor median 0.99x (min 0.99x); difference median 4372480 (min 73728, max 8671232); 2/2 complete pairs.
  also tile_service_mean_us.map-tiles: median 126.75 (plain) vs 99.80 (managed)
  also tile_service_mean_us.media-thumbs: median 103.80 (plain) vs 103.45 (managed)
  also reclaim_credited_bytes: median 0.00 (plain) vs 0.00 (managed)
  also grants_after_reclaim: median 0.00 (plain) vs 0.00 (managed)
  also min_free_bytes: median 461522944 (plain) vs 457150464 (managed)

ram-contract (managed vs static): peak_used_bytes, lower is better. Factor median 0.99x (min 0.99x); difference median 4995072 (min 1384448, max 8605696); 2/2 complete pairs.
  also tile_service_mean_us.map-tiles: median 108.35 (static) vs 99.80 (managed)
  also tile_service_mean_us.media-thumbs: median 116.00 (static) vs 103.45 (managed)
  also reclaim_credited_bytes: median 0.00 (static) vs 0.00 (managed)
  also grants_after_reclaim: median 0.00 (static) vs 0.00 (managed)
  also min_free_bytes: median 462145536 (static) vs 457150464 (managed)
