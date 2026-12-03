| Scenario | Mode | Result | Checks |
|---|---|---|---|
| cockpit | baseline | recorded (baseline) |  |
| cockpit | managed | PASS | PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS time_critical_ns == 0.0: 0<br>PASS min_free_bytes >= 67108864.0: 248336384 |
| slow-leak | rules | recorded (rules) |  |
| slow-leak | managed | PASS | PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS failed_allocations.camera-pipeline == 0.0: 0<br>PASS time_critical_ns == 0.0: 0<br>PASS caps_by_source.solver >= 1.0: 2 |
| bursty-apps | managed | PASS | PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS caps_by_class.normal == 0.0: 0<br>PASS failed_allocations.voice-assistant == 0.0: 0 |
| ota-under-load | managed | PASS | PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS failed_allocations.camera-pipeline == 0.0: 0<br>PASS time_critical_ns == 0.0: 0 |
| slow-growth | managed | PASS | PASS caps_by_process.telemetry-logger == 0.0: 0<br>PASS failed_allocations.telemetry-logger == 0.0: 0<br>PASS cluster_frames_lost_to_memory == 0.0: 0 |
| shm-gap | managed | PASS | PASS cluster_frames_lost_to_memory == 0.0: 0<br>PASS min_free_bytes >= 33554432.0: 264134656<br>PASS peak_private.ipc-broker <= 16777216.0: 585728 |
| fallback-drill | managed | PASS | PASS control_fallbacks >= 2.0: 2<br>PASS control_recoveries >= 1.0: 2<br>PASS lease_fallbacks >= 2.0: 2<br>PASS memgov_restarts >= 1.0: 1<br>PASS cluster_frames_lost_to_memory == 0.0: 0 |
