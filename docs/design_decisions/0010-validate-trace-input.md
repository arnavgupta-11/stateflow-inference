# 0010. Treat traces and configurations as untrusted input

**Context.** A trace segment length of `-1` was cast to `uint32_t` and became
~4.3 billion tokens; huge lengths were accepted. One bad line made
`stateflow replay` run indefinitely. A config with `num_kv_heads: 0` crashed
`stateflow validate` with a division by zero.

**Decision.** Every number read from a trace is range-checked when parsed
(segment lengths up to 2^24 tokens, token ids within `uint32_t`,
non-negative `output_tokens`), with errors naming the file and line. The
simulator rejects any request needing more context than `model.max_context`.
Validation never divides by a value it has just reported as invalid.

**Consequences.** Malformed input fails fast with a plain message instead of
hanging or crashing. Traces longer than the model's context must raise
`model.max_context` explicitly.
