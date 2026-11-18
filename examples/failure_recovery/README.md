# Failure recovery (Demo 5)

The `worker_failure` configuration injects:

* worker-2 crashing at 60 s and recovering at 120 s, worker-3 crashing at 150 s;
* 1% tier write failures, 0.1% silent payload corruption, 2% P2P failures;
* 5% of index events lost, with reconciliation every 5 s.

The report shows re-dispatched requests, detected transfer and checksum
failures, stale-index hints and the final divergence between the index and the
caches. Every request still completes. The event journal (SQLite when
available) is then replayed to rebuild the index.
