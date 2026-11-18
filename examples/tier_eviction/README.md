# Tiered KV-cache movement (Demo 1)

Multi-turn conversations keep extending their history, so the working set grows
past a deliberately small HBM tier (256 MiB = 32 blocks per worker). Blocks are
demoted HBM -> host -> SSD as pressure builds and promoted back when a
conversation continues. The script prints per-tier usage (`cache-stats`),
inspects one block that ended on the SSD tier, and writes a full report.

The SSD tier is real: each block is a file (`0600`, atomic rename) under a
temporary directory, checksummed on every move.
