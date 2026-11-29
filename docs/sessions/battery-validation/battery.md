| Scenario | Round | Mode | Result | Checks |
|---|---|---|---|---|
| ota-footprint | 1 | managed | PASS | PASS ota_ram.bytes == 8388645.0: 8388645<br>PASS ota_ram.crc32 == 3953109707.0: 3953109707<br>PASS ota_ram.private_factor >= 4.0: 10.871 |
| ota-budget | 1 | baseline | recorded (baseline) |  |
| ota-budget | 1 | managed | PASS | PASS ota_adaptive.bytes == 8388645.0: 8388645<br>PASS ota_adaptive.crc32 == 3953109707.0: 3953109707<br>PASS ota_adaptive.limit_bytes == 2097152.0: 2097152<br>PASS ota_adaptive.private_bytes <= 2097152.0: 1282048<br>PASS caps_by_source.rules >= 1.0: 1 |
| cockpit | 1 | baseline | recorded (baseline) |  |
| cockpit | 1 | managed | PASS | PASS caps_by_process.media-indexer >= 1.0: 1<br>PASS peak_reported_held.ota-update >= 16777216.0: 511705088<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS time_critical_ns == 0.0: 0<br>PASS min_free_bytes >= 67108864.0: 252502016 |
| slow-leak | 1 | rules | recorded (rules) |  |
| slow-leak | 1 | managed | PASS | PASS caps_by_process.hmi-app >= 1.0: 3<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS failed_allocations.camera-pipeline == 0.0: 0<br>PASS time_critical_ns == 0.0: 0<br>PASS caps_by_source.solver >= 1.0: 3 |
| bursty-apps | 1 | managed | PASS | PASS peak_reported_held.voice-assistant >= 100663296.0: 125829120<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS caps_by_class.normal == 0.0: 0<br>PASS failed_allocations.voice-assistant == 0.0: 0 |
| ota-under-load | 1 | managed | PASS | PASS peak_reported_held.map-updater >= 268435456.0: 314572800<br>PASS peak_reported_held.ota-update >= 16777216.0: 115343360<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS failed_allocations.camera-pipeline == 0.0: 0<br>PASS time_critical_ns == 0.0: 0 |
| slow-growth | 1 | managed | PASS | PASS peak_reported_held.telemetry-logger >= 104857600.0: 123731968<br>PASS caps_by_process.telemetry-logger == 0.0: 0<br>PASS failed_allocations.telemetry-logger == 0.0: 0<br>PASS cluster_frames_lost_to_memory == 0.0: 0 |
| shm-gap | 1 | managed | PASS | PASS peak_reported_held.ipc-broker >= 268435456.0: 597688320<br>PASS failed_allocations.ipc-broker >= 1.0: 295<br>PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS min_free_bytes >= 33554432.0: 264351744<br>PASS peak_private.ipc-broker <= 16777216.0: 585728 |
| fallback-drill | 1 | managed | PASS | PASS control_fallbacks >= 2.0: 2<br>PASS control_recoveries >= 1.0: 2<br>PASS lease_fallbacks >= 2.0: 2<br>PASS memgov_restarts >= 1.0: 1<br>PASS cluster_frames_lost_to_memory == 0.0: 0 |

OTA round 1: whole 8949760 B / streamed 823296 B = 10.87x private RAM, 90.80% saved.

cockpit (managed vs baseline): cluster_on_time_percent, higher is better. Factor median 2.01x (min 2.01x); difference median 48.48 (min 48.48, max 48.48); 1/1 complete pairs.
  also peak_noncritical_private_bytes: median 867442688 (baseline) vs 617369600 (managed)
  also peak_used_bytes: median 1072807936 (baseline) vs 820776960 (managed)
  also time_critical_ns: median 30990754129 (baseline) vs 0.00 (managed)

ota-budget (managed vs baseline): ota_adaptive.private_bytes, lower is better. Factor median 6.98x (min 6.98x); difference median -7667712 (min -7667712, max -7667712); 1/1 complete pairs. PASS
  also ota_adaptive.service_ns: median 26079769 (baseline) vs 18047283 (managed)
  also ota_adaptive.buffer_bytes: median 8388645 (baseline) vs 720896 (managed)

slow-leak (managed vs rules): time_critical_ns, lower is better. Factor median -x (min -x); difference median -15500280111 (min -15500280111, max -15500280111); 1/1 complete pairs.
  also min_free_bytes: median 127815680 (rules) vs 174514176 (managed)
  also peak_noncritical_private_bytes: median 687693824 (rules) vs 641466368 (managed)
  also cluster_on_time_percent: median 96.22 (rules) vs 91.80 (managed)
