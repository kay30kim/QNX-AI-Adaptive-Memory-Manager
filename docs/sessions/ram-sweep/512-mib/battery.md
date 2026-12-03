| Scenario | Round | Mode | Result | Checks |
|---|---|---|---|---|
| ram-contract | 1 | static | FAIL | PASS tile_services == 2.0: 2<br>PASS tile_services_incomplete == 0.0: 0<br>PASS tile_service_mean_us.map-tiles <= 500.0: 109.100<br>FAIL tile_service_mean_us.media-thumbs <= 500.0: 13850.400<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS cluster_prealloc_failed == 0.0: 0<br>FAIL time_critical_ns == 0.0: 40001103898<br>PASS terminations == 0.0: 0<br>PASS reclaim_over_credit == 0.0: 0 |
| ram-contract | 1 | adaptive | PASS | PASS tile_services == 2.0: 2<br>PASS tile_services_incomplete == 0.0: 0<br>PASS tile_service_mean_us.map-tiles <= 500.0: 106.500<br>PASS tile_service_mean_us.media-thumbs <= 500.0: 87.300<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS cluster_prealloc_failed == 0.0: 0<br>PASS time_critical_ns == 0.0: 0<br>PASS terminations == 0.0: 0<br>PASS reclaim_over_credit == 0.0: 0 |
| ram-contract | 2 | adaptive | PASS | PASS tile_services == 2.0: 2<br>PASS tile_services_incomplete == 0.0: 0<br>PASS tile_service_mean_us.map-tiles <= 500.0: 117.100<br>PASS tile_service_mean_us.media-thumbs <= 500.0: 108.900<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS cluster_prealloc_failed == 0.0: 0<br>PASS time_critical_ns == 0.0: 0<br>PASS terminations == 0.0: 0<br>PASS reclaim_over_credit == 0.0: 0 |
| ram-contract | 2 | static | FAIL | PASS tile_services == 2.0: 2<br>PASS tile_services_incomplete == 0.0: 0<br>PASS tile_service_mean_us.map-tiles <= 500.0: 143.200<br>FAIL tile_service_mean_us.media-thumbs <= 500.0: 24069.900<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS cluster_prealloc_failed == 0.0: 0<br>FAIL time_critical_ns == 0.0: 39499638050<br>PASS terminations == 0.0: 0<br>PASS reclaim_over_credit == 0.0: 0 |

ram-contract (managed vs static): peak_used_bytes, lower is better. Factor median 1.05x (min 1.04x); difference median -21383168 (min -24002560, max -18763776); 2/2 complete pairs.
  also tile_service_mean_us.map-tiles: median 126.15 (static) vs 111.80 (managed)
  also tile_service_mean_us.media-thumbs: median 18960 (static) vs 98.10 (managed)
  also reclaim_credited_bytes: median 0.00 (static) vs 1203765248 (managed)
  also grants_after_reclaim: median 0.00 (static) vs 8.00 (managed)
  also min_free_bytes: median 59152384 (static) vs 80535552 (managed)
