| Guest RAM | plain | static | adaptive |
|---|---|---|---|
| 1024 MiB | PASS 2/2 | PASS 2/2 | PASS 2/2 |
| 768 MiB | PASS 2/2 | PASS 2/2 | PASS 2/2 |
| 640 MiB | FAIL 0/2 (tile_service_mean_us.media-thumbs, time_critical_ns) | FAIL 0/2 (tile_service_mean_us.media-thumbs, time_critical_ns) | PASS 2/2 |
| 512 MiB | not run | FAIL 0/2 (tile_service_mean_us.media-thumbs, time_critical_ns) | PASS 2/2 |
| 448 MiB | not run | FAIL 0/2 (tile_service_mean_us.media-thumbs, time_critical_ns) | FAIL 1/2 (tile_service_mean_us.map-tiles, tile_service_mean_us.media-thumbs) |

Lowest guest RAM at which every run met the contract:

- plain: 768 MiB
- static: 768 MiB
- adaptive: 512 MiB

RAM saving, adaptive vs static: 33.3% less guest RAM for the same contract.
