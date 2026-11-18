# Cache identity

Reusing KV state is only correct when the state was produced by the *same
model configuration* from the *same tokens* in the *same causal context*.
StateFlow encodes all three in a block's identity.

## Model fingerprint

`ModelFingerprint::digest()` hashes every field that changes the KV tensors or
their interpretation:

model id, revision / weights hash, tokenizer, chat template (prompt rendering),
layer count, attention heads, KV heads, head dimension, attention type,
position encoding and RoPE theta, max context, KV dtype, KV layout, and the
adapter/LoRA id.

Changing any of them changes the digest (tested field by field in
`tests/unit/test_fingerprint_block.cpp`), so incompatible KV state can never
collide with compatible state.

## Chained block hashes

A prompt is split into full blocks of `block_tokens` tokens. Block *i*'s hash is

```text
H_i = Hash128( model_digest, namespace, H_{i-1}, token_ids[i*B : (i+1)*B], content_refs_in_block )
```

with `H_{-1}` empty. Consequences:

* Identical token blocks in different positions or after different prefixes
  get different hashes, so a block is only reusable with its entire causal
  prefix. The prefix index therefore looks for the longest *contiguous* chain
  from block 0.
* Only full blocks are cached; a trailing partial block is always recomputed.
* Identity is exact token identity. There is no character-to-token
  approximation anywhere.

## Namespaces and tenants

`namespace` is `tenant:<id>` by default, so two tenants sending the same prompt
produce different hashes and never share state. A request may opt into a shared
scope (`"share_scope": "public"` in a trace, `cross_tenant_sharing` in the
generator), producing `shared:<scope>` identities that can be reused across
tenants. Research question 13 in the technical report quantifies the cost of
isolation.

## Multimodal inputs

`ContentRef{position, content_id}` attaches a content identifier (for example
an image digest) to a token position. It is mixed into the hash of the block
containing that position and, through chaining, into every later block. Two
prompts whose placeholder tokens are identical but whose images differ never
match.

## Validation beyond the hash

A hash match is necessary but not sufficient:

* the cache manager and index also compare the stored model digest with the
  requested one;
* every payload has a CRC-32C checksum verified on read and after every write.

## A hash is an identifier, not encryption

`Hasher128` is a fast, deterministic, non-cryptographic 128-bit hash
(two SplitMix-style lanes). The collision probability for honest inputs is
negligible, but it is **not** collision resistant against an adversary and it
hides nothing: anyone with the tokens can recompute it. See `SECURITY.md`.
