# Security Policy

## Threat model

KV caches are derived from model inputs and can reveal prompt content. StateFlow
therefore treats model state as sensitive data:

- Block identities are namespaced by tenant; cross-tenant reuse happens only
  when a request explicitly opts into a shared scope.
- Prompts and KV payloads are never written to logs, results or event journals;
  only hashes, sizes and timings are recorded.
- Filesystem-tier directories are created `0700` and block files `0600`, written
  atomically (temp file + rename).
- Every payload carries a CRC-32C checksum validated on read and after every
  write; corrupted copies are discarded, never served.
- Tenant deletion (`CacheManager::remove_tenant`) and TTL expiry are supported.

**A block hash is an identifier, not encryption.** It is a non-cryptographic
128-bit hash chosen for speed and determinism; do not treat it as a secret or
as an integrity guarantee against an adversary.

Not provided in v0.1 (future deployment requirements): encryption at rest or in
transit, authentication between components, and hardened multi-tenant isolation.
StateFlow loads no plugins and executes no external code.

## Supported versions

Only the latest release receives fixes.

## Reporting a vulnerability

Please do not open a public issue. Use GitHub's private vulnerability reporting
("Security" tab → "Report a vulnerability") on the repository. We aim to
acknowledge reports within 5 working days.
