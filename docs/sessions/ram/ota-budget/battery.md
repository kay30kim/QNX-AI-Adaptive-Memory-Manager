| Scenario | Round | Mode | Result | Checks |
|---|---|---|---|---|
| ota-budget | 1 | baseline | recorded (baseline) |  |
| ota-budget | 1 | managed | PASS | PASS ota_adaptive.bytes == 8388645.0: 8388645<br>PASS ota_adaptive.crc32 == 3953109707.0: 3953109707<br>PASS ota_adaptive.limit_bytes == 2097152.0: 2097152<br>PASS ota_adaptive.private_bytes <= 2097152.0: 1282048<br>PASS caps_by_source.rules >= 1.0: 1 |
| ota-budget | 2 | managed | PASS | PASS ota_adaptive.bytes == 8388645.0: 8388645<br>PASS ota_adaptive.crc32 == 3953109707.0: 3953109707<br>PASS ota_adaptive.limit_bytes == 2097152.0: 2097152<br>PASS ota_adaptive.private_bytes <= 2097152.0: 1282048<br>PASS caps_by_source.rules >= 1.0: 1 |
| ota-budget | 2 | baseline | recorded (baseline) |  |
| ota-budget | 3 | baseline | recorded (baseline) |  |
| ota-budget | 3 | managed | PASS | PASS ota_adaptive.bytes == 8388645.0: 8388645<br>PASS ota_adaptive.crc32 == 3953109707.0: 3953109707<br>PASS ota_adaptive.limit_bytes == 2097152.0: 2097152<br>PASS ota_adaptive.private_bytes <= 2097152.0: 1282048<br>PASS caps_by_source.rules >= 1.0: 1 |
| ota-budget | 4 | managed | PASS | PASS ota_adaptive.bytes == 8388645.0: 8388645<br>PASS ota_adaptive.crc32 == 3953109707.0: 3953109707<br>PASS ota_adaptive.limit_bytes == 2097152.0: 2097152<br>PASS ota_adaptive.private_bytes <= 2097152.0: 1282048<br>PASS caps_by_source.rules >= 1.0: 1 |
| ota-budget | 4 | baseline | recorded (baseline) |  |

ota-budget (managed vs baseline): ota_adaptive.private_bytes, lower is better. Factor median 6.98x (min 6.98x); difference median -7667712 (min -7667712, max -7667712); 4/4 complete pairs. PASS
