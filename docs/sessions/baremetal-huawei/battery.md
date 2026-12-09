| Scenario | Round | Mode | Result | Checks |
|---|---|---|---|---|
| ota-footprint | 1 | managed | PASS | PASS ota_ram.bytes == 8388645.0: 8388645<br>PASS ota_ram.crc32 == 3953109707.0: 3953109707<br>PASS ota_ram.private_factor >= 4.0: 10.871 |
| ota-budget | 1 | baseline | recorded (baseline) |  |
| ota-budget | 1 | managed | PASS | PASS ota_adaptive.bytes == 8388645.0: 8388645<br>PASS ota_adaptive.crc32 == 3953109707.0: 3953109707<br>PASS ota_adaptive.limit_bytes == 2097152.0: 2097152<br>PASS ota_adaptive.private_bytes <= 2097152.0: 1282048<br>PASS caps_by_source.rules >= 1.0: 1 |
| cockpit | 1 | baseline (sizes x6.95) | recorded (baseline) |  |
| cockpit | 1 | managed (sizes x6.95) | PASS | PASS caps_by_process.media-indexer >= 1.0: 1<br>PASS peak_reported_held.ota-update >= 116601651.0: 4372561920<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS time_critical_ns == 0.0: 0<br>PASS min_free_bytes >= 466406605.0: 1802022912 |
| slow-leak | 1 | rules (sizes x6.95) | recorded (rules) |  |
| slow-leak | 1 | managed (sizes x6.95) | PASS | PASS caps_by_process.hmi-app >= 1.0: 1<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS failed_allocations.camera-pipeline == 0.0: 0<br>PASS time_critical_ns == 0.0: 0<br>PASS caps_by_source.solver >= 1.0: 1 |
| bursty-apps | 1 | managed (sizes x6.95) | PASS | PASS peak_reported_held.voice-assistant >= 699609907.0: 874512384<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS caps_by_class.normal == 0.0: 0<br>PASS failed_allocations.voice-assistant == 0.0: 0 |
| ota-under-load | 1 | managed (sizes x6.95) | PASS | PASS peak_reported_held.map-updater >= 1865626419.0: 2185232384<br>PASS peak_reported_held.ota-update >= 116601651.0: 1801453568<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS failed_allocations.camera-pipeline == 0.0: 0<br>PASS time_critical_ns == 0.0: 0 |
| slow-growth | 1 | managed (sizes x6.95) | PASS | PASS peak_reported_held.telemetry-logger >= 728760320.0: 872415232<br>PASS caps_by_process.telemetry-logger == 0.0: 0<br>PASS failed_allocations.telemetry-logger == 0.0: 0<br>PASS cluster_frames_lost_to_memory == 0.0: 0 |
| shm-gap | 1 | managed (sizes x6.95) | PASS | PASS peak_reported_held.ipc-broker >= 1865626419.0: 5081399296<br>PASS failed_allocations.ipc-broker >= 1.0: 185<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS min_free_bytes >= 233203302.0: 1867640832<br>PASS peak_private.ipc-broker <= 116601651.0: 618496 |
| fallback-drill | 1 | managed (sizes x6.95) | PASS | PASS control_fallbacks >= 2.0: 2<br>PASS control_recoveries >= 1.0: 2<br>PASS lease_fallbacks >= 2.0: 2<br>PASS memgov_restarts >= 1.0: 1<br>PASS cluster_frames_lost_to_memory == 0.0: 0 |
| ram-contract | 1 | plain | PASS | PASS tile_services == 2.0: 2<br>PASS tile_services_incomplete == 0.0: 0<br>PASS tile_service_mean_us.map-tiles <= 500.0: 33.100<br>PASS tile_service_mean_us.media-thumbs <= 500.0: 34.100<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS cluster_prealloc_failed == 0.0: 0<br>PASS time_critical_ns == 0.0: 0<br>PASS terminations == 0.0: 0<br>PASS reclaim_over_credit == 0.0: 0 |
| ram-contract | 1 | static | PASS | PASS tile_services == 2.0: 2<br>PASS tile_services_incomplete == 0.0: 0<br>PASS tile_service_mean_us.map-tiles <= 500.0: 35.500<br>PASS tile_service_mean_us.media-thumbs <= 500.0: 36.200<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS cluster_prealloc_failed == 0.0: 0<br>PASS time_critical_ns == 0.0: 0<br>PASS terminations == 0.0: 0<br>PASS reclaim_over_credit == 0.0: 0 |
| ram-contract | 1 | adaptive | PASS | PASS tile_services == 2.0: 2<br>PASS tile_services_incomplete == 0.0: 0<br>PASS tile_service_mean_us.map-tiles <= 500.0: 33.600<br>PASS tile_service_mean_us.media-thumbs <= 500.0: 34.500<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS cluster_prealloc_failed == 0.0: 0<br>PASS time_critical_ns == 0.0: 0<br>PASS terminations == 0.0: 0<br>PASS reclaim_over_credit == 0.0: 0 |

OTA round 1: whole 8949760 B / streamed 823296 B = 10.87x private RAM, 90.80% saved.

cockpit (managed vs baseline): cluster_on_time_percent, higher is better. Factor median 1.93x (min 1.93x); difference median 48.14 (min 48.14, max 48.14); 1/1 complete pairs.
  also peak_noncritical_private_bytes: median 6948909056 (baseline) vs 5158092800 (managed)
  also peak_used_bytes: median 7467511808 (baseline) vs 5666652160 (managed)
  also time_critical_ns: median 33000002380 (baseline) vs 0.00 (managed)

ota-budget (managed vs baseline): ota_adaptive.private_bytes, lower is better. Factor median 6.98x (min 6.98x); difference median -7667712 (min -7667712, max -7667712); 1/1 complete pairs. PASS
  also ota_adaptive.service_ns: median 25246991 (baseline) vs 21002929 (managed)
  also ota_adaptive.buffer_bytes: median 8388645 (baseline) vs 720896 (managed)

ram-contract (managed vs plain): peak_used_bytes, lower is better. Factor median 1.00x (min 1.00x); difference median 3964928 (min 3964928, max 3964928); 1/1 complete pairs.
  also tile_service_mean_us.map-tiles: median 33.10 (plain) vs 33.60 (managed)
  also tile_service_mean_us.media-thumbs: median 34.10 (plain) vs 34.50 (managed)
  also reclaim_credited_bytes: median 0.00 (plain) vs 0.00 (managed)
  also grants_after_reclaim: median 0.00 (plain) vs 0.00 (managed)
  also min_free_bytes: median 6577807360 (plain) vs 6573842432 (managed)

ram-contract (managed vs static): peak_used_bytes, lower is better. Factor median 1.00x (min 1.00x); difference median 3821568 (min 3821568, max 3821568); 1/1 complete pairs.
  also tile_service_mean_us.map-tiles: median 35.50 (static) vs 33.60 (managed)
  also tile_service_mean_us.media-thumbs: median 36.20 (static) vs 34.50 (managed)
  also reclaim_credited_bytes: median 0.00 (static) vs 0.00 (managed)
  also grants_after_reclaim: median 0.00 (static) vs 0.00 (managed)
  also min_free_bytes: median 6577664000 (static) vs 6573842432 (managed)

slow-leak (managed vs rules): time_critical_ns, lower is better. difference median 0.00 (min 0.00, max 0.00); 1/1 complete pairs.
  also min_free_bytes: median 4386471936 (rules) vs 1496985600 (managed)
  also peak_noncritical_private_bytes: median 2244751360 (rules) vs 5112954880 (managed)
  also cluster_on_time_percent: median 100.00 (rules) vs 100.00 (managed)
