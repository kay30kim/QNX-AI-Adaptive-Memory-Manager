| Scenario | Round | Mode | Result | Checks |
|---|---|---|---|---|
| ota-footprint | 1 | managed | PASS | PASS ota_ram.bytes == 8388645.0: 8388645<br>PASS ota_ram.crc32 == 3953109707.0: 3953109707<br>PASS ota_ram.private_factor >= 4.0: 10.871 |
| ota-budget | 1 | baseline | recorded (baseline) |  |
| ota-budget | 1 | managed | PASS | PASS ota_adaptive.bytes == 8388645.0: 8388645<br>PASS ota_adaptive.crc32 == 3953109707.0: 3953109707<br>PASS ota_adaptive.limit_bytes == 2097152.0: 2097152<br>PASS ota_adaptive.private_bytes <= 2097152.0: 1282048<br>PASS caps_by_source.rules >= 1.0: 1 |
| cockpit | 1 | baseline | recorded (baseline) |  |
| cockpit | 1 | managed | PASS | PASS caps_by_process.media-indexer >= 1.0: 1<br>PASS peak_reported_held.ota-update >= 16777216.0: 524288000<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS time_critical_ns == 0.0: 0<br>PASS min_free_bytes >= 67108864.0: 248233984 |
| slow-leak | 1 | rules | recorded (rules) |  |
| slow-leak | 1 | managed | PASS | PASS caps_by_process.hmi-app >= 1.0: 2<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS failed_allocations.camera-pipeline == 0.0: 0<br>PASS time_critical_ns == 0.0: 0<br>PASS caps_by_source.solver >= 1.0: 2 |
| bursty-apps | 1 | managed | PASS | PASS peak_reported_held.voice-assistant >= 100663296.0: 125829120<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS caps_by_class.normal == 0.0: 0<br>PASS failed_allocations.voice-assistant == 0.0: 0 |
| ota-under-load | 1 | managed | PASS | PASS peak_reported_held.map-updater >= 268435456.0: 314572800<br>PASS peak_reported_held.ota-update >= 16777216.0: 123731968<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS failed_allocations.camera-pipeline == 0.0: 0<br>PASS time_critical_ns == 0.0: 0 |
| slow-growth | 1 | managed | PASS | PASS peak_reported_held.telemetry-logger >= 104857600.0: 123731968<br>PASS caps_by_process.telemetry-logger == 0.0: 0<br>PASS failed_allocations.telemetry-logger == 0.0: 0<br>PASS cluster_frames_lost_to_memory == 0.0: 0 |
| shm-gap | 1 | managed | PASS | PASS peak_reported_held.ipc-broker >= 268435456.0: 606076928<br>PASS failed_allocations.ipc-broker >= 1.0: 289<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS min_free_bytes >= 33554432.0: 265142272<br>PASS peak_private.ipc-broker <= 16777216.0: 585728 |
| fallback-drill | 1 | managed | PASS | PASS control_fallbacks >= 2.0: 2<br>PASS control_recoveries >= 1.0: 2<br>PASS lease_fallbacks >= 2.0: 2<br>PASS memgov_restarts >= 1.0: 1<br>PASS cluster_frames_lost_to_memory == 0.0: 0 |
| ram-contract | 1 | plain | PASS | PASS tile_services == 2.0: 2<br>PASS tile_services_incomplete == 0.0: 0<br>PASS tile_service_mean_us.map-tiles <= 500.0: 95.700<br>PASS tile_service_mean_us.media-thumbs <= 500.0: 85.200<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS cluster_prealloc_failed == 0.0: 0<br>PASS time_critical_ns == 0.0: 0<br>PASS terminations == 0.0: 0<br>PASS reclaim_over_credit == 0.0: 0 |
| ram-contract | 1 | static | PASS | PASS tile_services == 2.0: 2<br>PASS tile_services_incomplete == 0.0: 0<br>PASS tile_service_mean_us.map-tiles <= 500.0: 82.400<br>PASS tile_service_mean_us.media-thumbs <= 500.0: 95.700<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS cluster_prealloc_failed == 0.0: 0<br>PASS time_critical_ns == 0.0: 0<br>PASS terminations == 0.0: 0<br>PASS reclaim_over_credit == 0.0: 0 |
| ram-contract | 1 | adaptive | PASS | PASS tile_services == 2.0: 2<br>PASS tile_services_incomplete == 0.0: 0<br>PASS tile_service_mean_us.map-tiles <= 500.0: 91.900<br>PASS tile_service_mean_us.media-thumbs <= 500.0: 85.200<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS cluster_prealloc_failed == 0.0: 0<br>PASS time_critical_ns == 0.0: 0<br>PASS terminations == 0.0: 0<br>PASS reclaim_over_credit == 0.0: 0 |

OTA round 1: whole 8949760 B / streamed 823296 B = 10.87x private RAM, 90.80% saved.

cockpit (managed vs baseline): cluster_on_time_percent, higher is better. Factor median 2.00x (min 2.00x); difference median 43.36 (min 43.36, max 43.36); 1/1 complete pairs.
  also peak_noncritical_private_bytes: median 873746432 (baseline) vs 623673344 (managed)
  also peak_used_bytes: median 1072988160 (baseline) vs 825044992 (managed)
  also time_critical_ns: median 31498127359 (baseline) vs 0.00 (managed)

ota-budget (managed vs baseline): ota_adaptive.private_bytes, lower is better. Factor median 6.98x (min 6.98x); difference median -7667712 (min -7667712, max -7667712); 1/1 complete pairs. PASS
  also ota_adaptive.service_ns: median 40968728 (baseline) vs 39686808 (managed)
  also ota_adaptive.buffer_bytes: median 8388645 (baseline) vs 720896 (managed)

ram-contract (managed vs plain): peak_used_bytes, lower is better. Factor median 1.00x (min 1.00x); difference median 12288 (min 12288, max 12288); 1/1 complete pairs.
  also tile_service_mean_us.map-tiles: median 95.70 (plain) vs 91.90 (managed)
  also tile_service_mean_us.media-thumbs: median 85.20 (plain) vs 85.20 (managed)
  also reclaim_credited_bytes: median 0.00 (plain) vs 0.00 (managed)
  also grants_after_reclaim: median 0.00 (plain) vs 0.00 (managed)
  also min_free_bytes: median 457650176 (plain) vs 457637888 (managed)

ram-contract (managed vs static): peak_used_bytes, lower is better. Factor median 1.00x (min 1.00x); difference median -24576 (min -24576, max -24576); 1/1 complete pairs.
  also tile_service_mean_us.map-tiles: median 82.40 (static) vs 91.90 (managed)
  also tile_service_mean_us.media-thumbs: median 95.70 (static) vs 85.20 (managed)
  also reclaim_credited_bytes: median 0.00 (static) vs 0.00 (managed)
  also grants_after_reclaim: median 0.00 (static) vs 0.00 (managed)
  also min_free_bytes: median 457613312 (static) vs 457637888 (managed)

slow-leak (managed vs rules): time_critical_ns, lower is better. difference median -14001226826 (min -14001226826, max -14001226826); 1/1 complete pairs.
  also min_free_bytes: median 127393792 (rules) vs 174075904 (managed)
  also peak_noncritical_private_bytes: median 693997568 (rules) vs 647770112 (managed)
  also cluster_on_time_percent: median 83.62 (rules) vs 83.99 (managed)
