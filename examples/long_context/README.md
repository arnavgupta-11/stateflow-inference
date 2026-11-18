# Transfer versus recomputation (Demo 4)

Restoring a cached prefix from a slow tier is only worthwhile if it is cheaper
than recomputing it. The script prints the analytic crossover from
`stateflow crossover` and then simulates 4,096-token prefixes stored on an SSD
tier of varying bandwidth (one worker, light load), comparing no caching,
caching but always recomputing (`never_restore`), always restoring
(`always_restore`), and the adaptive policy, which restores only when it pays
off. See Q3 in
`docs/technical_report.md` for the full sweep.
