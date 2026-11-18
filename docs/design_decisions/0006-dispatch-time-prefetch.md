# 0006. Start peer-to-peer pulls at dispatch time

**Context.** The first implementation pulled peer blocks when a request started
executing. Under load, by then the destination worker had usually computed the
same prefix for an earlier request, so planned pulls almost never happened.

**Decision.** When the scheduler chooses a peer pull, the transfer starts
immediately on both workers' network links and overlaps with queueing. Pulled
blocks are inserted and pinned on arrival; a request that starts early waits
only for the remainder.

**Consequences.** Matches how production systems overlap data movement with
computation. Prefetched blocks may occupy HBM while the request waits; they are
pinned so they cannot be evicted before use and are released at completion.
