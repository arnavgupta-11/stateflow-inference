# StateFlow tier benchmark (measured)

Real operations on this machine: host-memory buffers and filesystem files. Simulated tiers are excluded because their costs are configured, not measured.

| Tier | Payload | Ops | Put p50 (us) | Put p99 (us) | Get p50 (us) | Get p99 (us) | Write MB/s | Read MB/s |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| host | 4.0 KiB | 128 | 1.55 | 4.55 | 0.18 | 0.55 | 2178.6 | 9274.2 |
| disk | 4.0 KiB | 128 | 14.33 | 56.04 | 3.27 | 25.68 | 244.3 | 926.0 |
| host | 64.0 KiB | 128 | 33.09 | 71.53 | 5.50 | 33.17 | 1805.6 | 9234.9 |
| disk | 64.0 KiB | 128 | 31.22 | 99.27 | 11.43 | 44.10 | 1818.9 | 4710.1 |
| host | 1.0 MiB | 128 | 493.09 | 823.34 | 104.10 | 287.75 | 2053.4 | 8574.2 |
| disk | 1.0 MiB | 128 | 296.07 | 6487.98 | 171.63 | 331.43 | 512.4 | 5487.3 |
| host | 8.0 MiB | 32 | 3940.59 | 5884.06 | 1143.74 | 4922.50 | 2701.6 | 6198.2 |
| disk | 8.0 MiB | 32 | 5791.43 | 33610.75 | 1612.87 | 5544.42 | 765.6 | 4572.1 |

Async transfer engine (4 threads): demoted 512 blocks of 64.0 KiB host -> disk in 354.0 ms (1446 blocks/s), coalesced duplicates: 512.
