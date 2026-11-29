| Scenario | Round | Mode | Result | Checks |
|---|---|---|---|---|
| ota-footprint | 1 | managed | PASS | PASS ota_ram.bytes == 8388645.0: 8388645<br>PASS ota_ram.crc32 == 3953109707.0: 3953109707<br>PASS ota_ram.private_factor >= 4.0: 10.871 |
| ota-footprint | 2 | managed | PASS | PASS ota_ram.bytes == 8388645.0: 8388645<br>PASS ota_ram.crc32 == 3953109707.0: 3953109707<br>PASS ota_ram.private_factor >= 4.0: 10.871 |
| ota-footprint | 3 | managed | PASS | PASS ota_ram.bytes == 8388645.0: 8388645<br>PASS ota_ram.crc32 == 3953109707.0: 3953109707<br>PASS ota_ram.private_factor >= 4.0: 10.871 |
| ota-footprint | 4 | managed | PASS | PASS ota_ram.bytes == 8388645.0: 8388645<br>PASS ota_ram.crc32 == 3953109707.0: 3953109707<br>PASS ota_ram.private_factor >= 4.0: 10.871 |

OTA round 1: whole 8949760 B / streamed 823296 B = 10.87x private RAM, 90.80% saved.

OTA round 2: whole 8949760 B / streamed 823296 B = 10.87x private RAM, 90.80% saved.

OTA round 3: whole 8949760 B / streamed 823296 B = 10.87x private RAM, 90.80% saved.

OTA round 4: whole 8949760 B / streamed 823296 B = 10.87x private RAM, 90.80% saved.
