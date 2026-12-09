# Scoring semantics

This document is the single scoring contract for the pool HTTP service and the miner
stdio sidecar. It defines what is scored, the exact byte layout of the inputs, the nonce
rules, and the meaning of the output. It does not define an implementation.

## Scope and boundary

The scorer re-scores a miner's proposed bpp9000 ant-colony child from its parent network.
It returns a score, a shift, and a lower-is-better ranking key. It does not:

- submit solutions to the provider;
- compute or hold deposits, balances, or credits;
- decide provider verdicts, rewards, or eligibility;
- fetch task artifacts, identities, or epoch state from any network.

The pool calls the scorer after receiving a share and before acknowledging credit. The
provider's verdict is authoritative for credit. A scorer result that disagrees with the
provider is an operational signal, never a replacement for the provider.

## Pinned algorithm

The engine targets bpp9000 as implemented by `qubic/core` at commit
`c0ee814850bbd6f9ffb183ee4bd443ad77ecf16f` (release v1.316.0, 2026-12-09). Relevant
upstream files are `src/mining/score_bpp9000.h`, `src/mining/score_common.h`,
`src/mining/rating.h`, and `src/mining/task_file.h`.

Pinned parameters:

| Parameter | Value |
| --- | --- |
| Algorithm id (`nonce[0]`) | 1 (`Bpp9000`) |
| Population (`populationThreshold`) | 1024 neurons |
| Neighbours per neuron | 3 |
| Sequence length (targets) | 8928 |
| Window width (graded frame) | 8760 |
| Shift cap | 168 |
| Maximum changes per step (`L`) | 10 |
| Mutation budget (`K` maximum) | 1000 |
| Input neurons | 18 |
| Output neurons | 1 |
| LUT entries per neuron | 27 |
| Invalid rating sentinel | `0xFFFFFFFF` |

These values are compiled into an engine version. Changing any of them, or changing the
upstream commit, is a scoring version change: the service version and the algorithm
identity must change together, and the pool must not mix results from two builds. The
scorer rejects a task or ANN whose size does not match the pinned parameters rather than
attempting a compatibility mode.

## Inputs

A scoring request supplies:

1. **Task descriptor** as defined in [INTERFACE.md](INTERFACE.md): task id, task hash,
   epoch, mining seed, anchor tick digest, and 8928 target trits.
2. **Parent ANN** bytes in the canonical layout below, plus the parent shift in 0..168.
3. **Identity public key**, 32 bytes, whose seeds select the mutations.
4. **Nonce**, 32 bytes, canonical rules below.

The scorer derives the random pool from `mining_seed` locally. The pool is approximately
512 MiB by construction and is never part of a request. The anchor tick digest and the
identity public key are used together with the nonce to derive the mutation seeds; the
parent ANN supplies the starting network.

## Canonical ANN layout

An ANN is a fixed-size byte string, not a C++ object dump. It is exactly 34,816 bytes for
the pinned population of 1024:

| Offset | Length | Content |
| --- | --- | --- |
| 0 | 6,144 | `neighbor[1024][3]`, unsigned 16-bit little-endian, row-major |
| 6,144 | 1,024 | `initialNeuronValues[1024]`, one byte per neuron, values 0..2 |
| 7,168 | 27,648 | `lut[1024][27]`, one byte per entry, values 0..2 |

Wiring order is `offset = (neuron * 3 + slot) * 2`; slot `k` is the neuron's `k`-th
neighbour. Every neighbour index must be less than 1024. Start values and LUT entries must
be trits 0, 1, or 2; any other byte invalidates the ANN.

For neuron `n` and its three neighbour trits in slot order `(t0, t1, t2)`, the LUT entry is
selected by the base-3 index `t0 + 3 * t1 + 9 * t2`: slot 0 is the least significant
trit. The 27 entries for a neuron are contiguous and in that index order.

**Canonical layout warning.** Do not serialize a compiled `ANN` struct with
`memcpy`/`reinterpret_cast`, and do not send the engine's internal `StoredAnn` compact
form (bit-packed indices and base-3 trits). `StoredAnn` is an internal storage
optimization with version-specific padding; it is never a wire format. Encode each field
explicitly in little-endian order and validate every range on decode. A future change to
the population changes every offset and the total length; the service version must change
with it. The scorer fails closed on any length or range mismatch.

The parent shift is a property of the parent solution and is not embedded in the ANN. It
must be in 0..168 and no greater than the child's allowed frame limit.

## Nonce rules

A bpp9000 nonce is 32 bytes. Only the first three bytes are constrained; bytes 3..31 are
free entropy. They are hashed into the mutation seeds, but they have no canonicality
rule and may be any value.

| Byte | Rule |
| --- | --- |
| `nonce[0]` | Exactly `1` (bpp9000 algorithm id) |
| `nonce[1]` low nibble | `L`, changes per step, 1..10 |
| `nonce[1]` bits 4..5 | Mode, exactly `2` (wiring mode) |
| `nonce[1]` bits 6..7 | Exactly `0` |
| `nonce[2]` | Mutation count `K`; exactly `0` for standalone, 0..1000 for ant |

All other nonce modes are rejected: start-state and LUT mutation modes are not canonical
for this engine version. A standalone walk starts from the identity root with `K = 0`; an
ant-colony walk starts from the supplied parent ANN with the supplied parent shift and
`K` in 0..1000. `validate-nonce` implements exactly this predicate.

A non-canonical nonce is never scored. It returns `invalid_nonce` and no rating. A
malformed nonce (wrong length) is a field error, not a scoring verdict.

## Task hash and fail-closed checks

`task_hash` is the SHA-256 of the canonical descriptor bytes as defined in
[INTERFACE.md](INTERFACE.md), with the `task_hash` field itself omitted. The scorer:

1. Decodes the task map and rejects duplicate or unknown keys at the service boundary.
2. Re-encodes the descriptor in deterministic MessagePack form with the hash field omitted
   and compares its SHA-256 to the supplied `task_hash` in constant time. Integer widths in
   the incoming bytes do not matter; the canonical re-encoding fixes them.
3. On mismatch, returns `task_hash_mismatch` and performs no pool derivation, no scoring,
   and no mutation.

The check is fail closed: there is no "best effort" path, no logging of a score, and no
partial result. This prevents the pool and miner from accidentally scoring a different
target set than the one the share was built against, including a stale epoch or a
truncated artifact. The pool remains responsible for mapping the provider's published
task hash to this descriptor when it constructs the request.

Additional fail-closed checks, all before the walk starts:

- `targets` is exactly 8928 bytes and every byte is 0..2.
- `parent.ann` is exactly 34,816 bytes and passes the canonical layout checks.
- `parent.shift` is in 0..168 and does not exceed the engine's shift cap.
- `public_key` and `anchor_tick_digest` are exactly 32 bytes.
- The nonce passes the rules above.
- The derived random pool is available for `mining_seed`.

Any failure produces an explicit status or error code and never a default score of zero.

## Output

A completed walk returns three fields:

| Field | Range | Direction | Meaning |
| --- | --- | --- | --- |
| `score` | 0..8760 | lower is better | Wrong outputs inside the graded frame |
| `shift` | 0..168 | higher is better | Rolling-frame position reached |
| `ranking_key` | uint32 | lower is better | `((0xFFFF - shift) << 16) | score` |

Ranking is lexicographic: higher shift first, then lower score. `ranking_key` packs the
same order into one unsigned integer so the pool can compare deterministically without
branching on two fields. A timed-out or rejected walk has no ranking; it is never mapped
to a numeric `ranking_key`, because no valid `(score, shift)` pair produces zero.

`score` is an error count, not a quality or reward value. The pool must not interpret it as
a percentage, a hash rate, or a token amount. The upstream sentinel `0xFFFFFFFF` is
internal and must never appear on the wire; a walk that cannot produce a valid rating is
reported as a status, not as a numeric score.

## Determinism

For identical task descriptor bytes, parent ANN bytes, parent shift, public key, nonce, and
mining seed, the engine must produce identical `score`, `shift`, and `ranking_key` on every
build with the same pinned algorithm version. Consequences:

- No floating point, no randomized mutation order, no address-dependent hashing, and no
  unordered-container iteration in the scoring path.
- No dependence on wall-clock time, locale, environment variables, thread count, request
  order, or batch composition. Timeouts may abort a walk, but they never change a walk
  that completes.
- AVX2 and AVX-512 implementations must match the scalar reference bit for bit. A
  discrepancy is a correctness bug in the accelerated path, not an acceptable tolerance.
- Batch results are in request order and independent of other items in the batch.

## License notice

The algorithm definition and future reference/ported code derive from `qubic/core`, which
is not licensed under Apache-2.0. At the pinned commit its `LICENSE.md` grants a
source-available license subject to restrictions, including a prohibition on military use,
and its `LICENSE-MIT.md` covers the `uint128` files under MIT. The Glyph Pool scorer's own
scaffolding is Apache-2.0 (see [../LICENSE](../LICENSE)); that license does not relicense
any `qubic/core` code. Any future vendoring or porting must preserve the upstream notices
and comply with those terms. See [../THIRD_PARTY.md](../THIRD_PARTY.md).

No `qubic/core` code is present in this scaffold.
