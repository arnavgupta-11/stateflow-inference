# Burst traffic

Two-second bursts at 160 req/s every 12 seconds. Compare tail latency and
queue time across policies, and the `Peer tokens` column: during a burst the
adaptive policy routes requests away from busy prefix owners and pulls the
prefix over the network while the request waits in the queue.
