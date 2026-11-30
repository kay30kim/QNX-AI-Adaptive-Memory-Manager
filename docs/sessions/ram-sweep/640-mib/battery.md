| Scenario | Round | Mode | Result | Checks |
|---|---|---|---|---|
| ram-contract | 1 | plain | FAIL | PASS tile_services == 2.0: 2<br>PASS tile_services_incomplete == 0.0: 0<br>PASS tile_service_mean_us.map-tiles <= 500.0: 177.400<br>FAIL tile_service_mean_us.media-thumbs <= 500.0: 3184.700<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS cluster_prealloc_failed == 0.0: 0<br>FAIL time_critical_ns == 0.0: 36997938144<br>PASS terminations == 0.0: 0<br>PASS reclaim_over_credit == 0.0: 0 |
| ram-contract | 1 | static | FAIL | PASS tile_services == 2.0: 2<br>PASS tile_services_incomplete == 0.0: 0<br>PASS tile_service_mean_us.map-tiles <= 500.0: 133.100<br>FAIL tile_service_mean_us.media-thumbs <= 500.0: 2528.900<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS cluster_prealloc_failed == 0.0: 0<br>FAIL time_critical_ns == 0.0: 39000179139<br>PASS terminations == 0.0: 0<br>PASS reclaim_over_credit == 0.0: 0 |
| ram-contract | 1 | adaptive | PASS | PASS tile_services == 2.0: 2<br>PASS tile_services_incomplete == 0.0: 0<br>PASS tile_service_mean_us.map-tiles <= 500.0: 231.700<br>PASS tile_service_mean_us.media-thumbs <= 500.0: 158.900<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS cluster_prealloc_failed == 0.0: 0<br>PASS time_critical_ns == 0.0: 0<br>PASS terminations == 0.0: 0<br>PASS reclaim_over_credit == 0.0: 0 |
| ram-contract | 2 | static | FAIL | PASS tile_services == 2.0: 2<br>PASS tile_services_incomplete == 0.0: 0<br>PASS tile_service_mean_us.map-tiles <= 500.0: 144.500<br>FAIL tile_service_mean_us.media-thumbs <= 500.0: 2906.100<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS cluster_prealloc_failed == 0.0: 0<br>FAIL time_critical_ns == 0.0: 39001809601<br>PASS terminations == 0.0: 0<br>PASS reclaim_over_credit == 0.0: 0 |
| ram-contract | 2 | adaptive | PASS | PASS tile_services == 2.0: 2<br>PASS tile_services_incomplete == 0.0: 0<br>PASS tile_service_mean_us.map-tiles <= 500.0: 222.800<br>PASS tile_service_mean_us.media-thumbs <= 500.0: 180.200<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS cluster_prealloc_failed == 0.0: 0<br>PASS time_critical_ns == 0.0: 0<br>PASS terminations == 0.0: 0<br>PASS reclaim_over_credit == 0.0: 0 |
| ram-contract | 2 | plain | FAIL | PASS tile_services == 2.0: 2<br>PASS tile_services_incomplete == 0.0: 0<br>PASS tile_service_mean_us.map-tiles <= 500.0: 158.900<br>PASS tile_service_mean_us.media-thumbs <= 500.0: 213.300<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS cluster_prealloc_failed == 0.0: 0<br>FAIL time_critical_ns == 0.0: 38998422711<br>PASS terminations == 0.0: 0<br>PASS reclaim_over_credit == 0.0: 0 |

ram-contract (managed vs plain): peak_used_bytes, lower is better. Factor median 1.06x (min 1.06x); difference median -36188160 (min -40062976, max -32313344); 2/2 complete pairs.
  also tile_service_mean_us.map-tiles: median 168.15 (plain) vs 227.25 (managed)
  also tile_service_mean_us.media-thumbs: median 1699 (plain) vs 169.55 (managed)
  also reclaim_credited_bytes: median 0.00 (plain) vs 319291392 (managed)
  also grants_after_reclaim: median 0.00 (plain) vs 8.00 (managed)
  also min_free_bytes: median 62746624 (plain) vs 98934784 (managed)

ram-contract (managed vs static): peak_used_bytes, lower is better. Factor median 1.04x (min 1.04x); difference median -21557248 (min -22192128, max -20922368); 2/2 complete pairs.
  also tile_service_mean_us.map-tiles: median 138.80 (static) vs 227.25 (managed)
  also tile_service_mean_us.media-thumbs: median 2718 (static) vs 169.55 (managed)
  also reclaim_credited_bytes: median 0.00 (static) vs 319291392 (managed)
  also grants_after_reclaim: median 0.00 (static) vs 8.00 (managed)
  also min_free_bytes: median 77377536 (static) vs 98934784 (managed)
