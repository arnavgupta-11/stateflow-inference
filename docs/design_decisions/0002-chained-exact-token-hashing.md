# 0002. Chained 128-bit hashes over exact token ids

**Context.** Prefix reuse is only correct for an identical causal prefix under a
compatible model. Character-based approximations are wrong across tokenizers.

**Decision.** `H_i = Hash(model_digest, namespace, H_{i-1}, tokens_i, content_refs_i)`
over full blocks of exact token ids; 128-bit non-cryptographic hash; model
digest covers every compatibility field; namespace isolates tenants.

**Consequences.** Longest-prefix matching reduces to walking a chain. Partial
trailing blocks are never cached. Cross-tenant sharing requires explicit
opt-in. The hash is an identifier, not a security boundary (documented).
