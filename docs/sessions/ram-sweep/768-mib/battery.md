| Scenario | Round | Mode | Result | Checks |
|---|---|---|---|---|
| ram-contract | 1 | plain | PASS | PASS tile_services == 2.0: 2<br>PASS tile_services_incomplete == 0.0: 0<br>PASS tile_service_mean_us.map-tiles <= 500.0: 101.500<br>PASS tile_service_mean_us.media-thumbs <= 500.0: 95.700<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS cluster_prealloc_failed == 0.0: 0<br>PASS time_critical_ns == 0.0: 0<br>PASS terminations == 0.0: 0<br>PASS reclaim_over_credit == 0.0: 0 |
| ram-contract | 1 | static | PASS | PASS tile_services == 2.0: 2<br>PASS tile_services_incomplete == 0.0: 0<br>PASS tile_service_mean_us.map-tiles <= 500.0: 118.500<br>PASS tile_service_mean_us.media-thumbs <= 500.0: 111.400<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS cluster_prealloc_failed == 0.0: 0<br>PASS time_critical_ns == 0.0: 0<br>PASS terminations == 0.0: 0<br>PASS reclaim_over_credit == 0.0: 0 |
| ram-contract | 1 | adaptive | PASS | PASS tile_services == 2.0: 2<br>PASS tile_services_incomplete == 0.0: 0<br>PASS tile_service_mean_us.map-tiles <= 500.0: 100<br>PASS tile_service_mean_us.media-thumbs <= 500.0: 112.300<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS cluster_prealloc_failed == 0.0: 0<br>PASS time_critical_ns == 0.0: 0<br>PASS terminations == 0.0: 0<br>PASS reclaim_over_credit == 0.0: 0 |
| ram-contract | 2 | static | PASS | PASS tile_services == 2.0: 2<br>PASS tile_services_incomplete == 0.0: 0<br>PASS tile_service_mean_us.map-tiles <= 500.0: 98.900<br>PASS tile_service_mean_us.media-thumbs <= 500.0: 108.500<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS cluster_prealloc_failed == 0.0: 0<br>PASS time_critical_ns == 0.0: 0<br>PASS terminations == 0.0: 0<br>PASS reclaim_over_credit == 0.0: 0 |
| ram-contract | 2 | adaptive | PASS | PASS tile_services == 2.0: 2<br>PASS tile_services_incomplete == 0.0: 0<br>PASS tile_service_mean_us.map-tiles <= 500.0: 99.800<br>PASS tile_service_mean_us.media-thumbs <= 500.0: 114.700<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS cluster_prealloc_failed == 0.0: 0<br>PASS time_critical_ns == 0.0: 0<br>PASS terminations == 0.0: 0<br>PASS reclaim_over_credit == 0.0: 0 |
| ram-contract | 2 | plain | PASS | PASS tile_services == 2.0: 2<br>PASS tile_services_incomplete == 0.0: 0<br>PASS tile_service_mean_us.map-tiles <= 500.0: 107.300<br>PASS tile_service_mean_us.media-thumbs <= 500.0: 98.100<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS cluster_prealloc_failed == 0.0: 0<br>PASS time_critical_ns == 0.0: 0<br>PASS terminations == 0.0: 0<br>PASS reclaim_over_credit == 0.0: 0 |

ram-contract (managed vs plain): peak_used_bytes, lower is better. Factor median 0.99x (min 0.98x); difference median 4988928 (min 86016, max 9891840); 2/2 complete pairs.
  also tile_service_mean_us.map-tiles: median 104.40 (plain) vs 99.90 (managed)
  also tile_service_mean_us.media-thumbs: median 96.90 (plain) vs 113.50 (managed)
  also reclaim_credited_bytes: median 0.00 (plain) vs 0.00 (managed)
  also grants_after_reclaim: median 0.00 (plain) vs 0.00 (managed)
  also min_free_bytes: median 195717120 (plain) vs 190728192 (managed)

ram-contract (managed vs static): peak_used_bytes, lower is better. Factor median 1.00x (min 1.00x); difference median 563200 (min 49152, max 1077248); 2/2 complete pairs.
  also tile_service_mean_us.map-tiles: median 108.70 (static) vs 99.90 (managed)
  also tile_service_mean_us.media-thumbs: median 109.95 (static) vs 113.50 (managed)
  also reclaim_credited_bytes: median 0.00 (static) vs 0.00 (managed)
  also grants_after_reclaim: median 0.00 (static) vs 0.00 (managed)
  also min_free_bytes: median 191291392 (static) vs 190728192 (managed)
