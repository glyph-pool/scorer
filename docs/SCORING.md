# Scoring semantics

This document is the scoring contract for the shared library, the pool HTTP service, and
the miner FFI. It defines what is scored, the exact inputs, the nonce rules, the walk, and
the meaning of every output. It does not define deployment.

## Scope and boundary

The scorer re-scores a miner's proposed bpp9000 ant-colony child from its parent network.
It returns a rating (`score`, `shift`), a lower-is-better `ranking_key`, and the parent
network's rating on the same task frames (`parent_error`, `parent_shift`) for the depth
gate. It does not:

- submit solutions to the provider;
- compute or hold deposits, balances, or credits;
- decide provider verdicts, rewards, or eligibility;
- fetch task artifacts, identities, or epoch state from any network.

The provider's verdict is authoritative for credit. A scorer result that disagrees with
the provider is an operational signal, never a replacement for the provider.

## Pinned algorithm

The engine targets bpp9000 as implemented by `qubic/core` at commit
`c0ee814850bbd6f9ffb183ee4bd443ad77ecf16f` (release v1.316.0, 2026-12-09). The pinned
scoring files are vendored under `third_party/qubic_core/`:
`src/mining/score_bpp9000.h`, `src/mining/score_common.h`, `src/mining/rating.h`,
`src/mining/task_file.h`, `src/mining/trit_pack.h`, and `src/kangaroo_twelve.h`.

Pinned parameters:

| Parameter | Value |
| --- | --- |
| Algorithm id (`nonce[0]`) | 1 (`Bpp9000`) |
| Population (`populationThreshold`) | 1024 neurons |
| Neighbours per neuron | 3 |
| Full sequence length | 8928 |
| Window width (graded frame) | 8760 |
| Shift cap | 168 |
| Maximum changes per step (`L`) | 10 |
| Core mutation budget constant | 1000 (unreachable on the wire) |
| Provider `nonceRules.kMax` (live) | 255 |
| Input neurons | 18 |
| Output neurons | 1 |
| LUT entries per neuron | 27 |
| Advance threshold | 3504 |
| Solution threshold (live) | 4350 |
| Maximum ticks per replay | 100000 |
| Invalid rating sentinel | `0xFFFFFFFF` |

These values are compiled into an engine version. Changing any of them, or changing the
upstream commit, is a scoring version change: the service version and the algorithm
identity must change together, and the pool must not mix results from two builds. The
scorer rejects a task or ANN whose size does not match the pinned parameters.

### Targets are not a fixed 8,928 bytes

The live provider task-data for epoch 243 supplies `shiftLimit = 6` and a target string of
**8,766 bytes**: the 8,760 first-frame targets plus the 6 shift positions. The scorer
therefore takes `shift_limit` and `targets` as inputs and requires:

```text
targets.size() == 8760 + shift_limit
0 <= shift_limit <= 168
targets[i] in {0, 1, 2}
```

The walk grades `[shift, shift + 8760)` and may advance `shift` only while the frame error
is at most `advanceThreshold` and `shift < shift_limit`. The scorer never reads beyond the
supplied target bytes.

### K bound discrepancy

Core's compile-time `numberOfMutations` is 1000 and its canonical-ant check is
`nonce[2] <= 1000`. `nonce[2]` is one byte, so 1000 is unreachable and every byte value
passes. The provider context explicitly publishes `kMax = 255` for the live epoch. The
service enforces `nonce[2] <= max_mutations`, with `max_mutations = 255` at the live
boundary. This is stricter than core's vacuous check but does not reject any reachable
byte. If a provider publishes a smaller `kMax`, the pool must pass it in the task
descriptor and the scorer will enforce it. A provider bound above 255 is a configuration
error, not a compatibility mode.

## Inputs

A scoring request supplies:

1. **Task descriptor**: task id, task hash, epoch, mining seed (provider
   `spectrumDigest`), anchor tick digest, `shift_limit`, `max_mutations`, and
   `8760 + shift_limit` target bytes.
2. **Parent ANN** bytes in the canonical layout below, plus the parent shift in 0..168.
3. **Identity public key**, 32 bytes, whose seeds select the mutations. This is the
   provider assignment `publicKey`, not the mining seed.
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
explicitly in little-endian order and validate every range on decode. The scorer fails
closed on any length or range mismatch.

The parent shift is a property of the parent solution and is not embedded in the ANN. It
must be in 0..168 and no greater than the task's `shift_limit`.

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
| `nonce[2]` | Mutation count `K`; exactly `0` for standalone, 0..`max_mutations` for ant |

The live provider publishes `modeMin = 2`, `modeMax = 2`, `lMin = 1`, `lMax = 10`,
`kMin = 0`, `kMax = 255`. All other nonce modes are rejected: start-state and LUT mutation
modes are not canonical for this engine version. A standalone walk starts from the
identity root with `K = 0`; an ant-colony walk starts from the supplied parent ANN with
the supplied parent shift and `K` in 0..`max_mutations`. `validate_nonce` implements
exactly this predicate.

A non-canonical nonce is never scored. It returns `invalid_nonce` and no rating. A
malformed nonce (wrong length) is a field error, not a scoring verdict.

## Task hash and fail-closed checks

`task_hash` is the SHA-256 of the canonical descriptor bytes as defined in
[INTERFACE.md](INTERFACE.md), with the `task_hash` field itself omitted. The scorer:

1. Decodes the task map and rejects duplicate or unknown keys at the service boundary.
2. Re-encodes the descriptor in deterministic MessagePack form with the hash field omitted
   and compares its SHA-256 to the supplied `task_hash` in constant time. Integer widths
   in the incoming bytes do not matter; the canonical re-encoding fixes them.
3. On mismatch, returns `task_hash_mismatch` and performs no pool derivation, no scoring,
   and no mutation.

Additional fail-closed checks, all before the walk starts:

- `targets` is exactly `8760 + shift_limit` bytes and every byte is 0..2.
- `parent.ann` is exactly 34,816 bytes and passes the canonical layout checks.
- `parent.shift` is in 0..168 and does not exceed `shift_limit`.
- `public_key` and `anchor_tick_digest` are exactly 32 bytes.
- The nonce passes the rules above.
- The derived random pool is available for `mining_seed`.
- `max_mutations` is 0..255.

Any failure produces an explicit status or error code and never a default score of zero.

## The walk

`K` steps explore, then the remaining steps exploit (core
`computeScoreFromCurrent` / `computeScoreFromParent`):

1. Apply the parent ANN and parent shift.
2. Replay from tick 0, emit while the control neuron is not UNKNOWN, and slide the frame
   while the window error is at most `advanceThreshold` and `shift < shift_limit`.
   The replay stops at the first frame that fails or at the limit. Reaching
   `maxNumberOfTicks` returns an invalid rating.
3. For each of 1,000 mutation steps, apply `L` wiring mutations from the child seeds, then
   replay/advance. Explore accepts a mutation only when its error is worse than or equal
   to the current error (anti-attractor) and records nothing. Exploit accepts a mutation
   when it is not worse than the current rating and records it when it is not worse than
   the best. A rejected mutation and its shift are rolled back.
4. The result is the best recorded rating and its network.

The scalar reference port and the vendored core AVX2/AVX-512 kernels implement the same
walk. Runtime dispatch selects AVX-512, then AVX2, then scalar. A completed walk must be
byte-identical on all three paths.

## Output

A completed walk returns:

| Field | Range | Direction | Meaning |
| --- | --- | --- | --- |
| `score` | 0..8760 | lower is better | Wrong outputs inside the graded frame (error count) |
| `shift` | 0..168 | higher is better | Rolling-frame position reached |
| `ranking_key` | uint32 | lower is better | `((0xFFFF - shift) << 16) | score` |
| `parent_error` | 0..8760 or `0xFFFFFFFF` | lower is better | Parent network's error on the child's task frames, before mutation; sentinel when the parent itself could not be rated within the tick limit |
| `parent_shift` | 0..168 | higher is better | Parent network's frame position on those frames |

Ranking is lexicographic: higher shift first, then lower score. `ranking_key` packs the
same order into one unsigned integer so the pool can compare deterministically without
branching on two fields. A timed-out or rejected walk has no ranking; it is never mapped
to a numeric `ranking_key`, because no valid `(score, shift)` pair produces zero.

`score` and `parent_error` are error counts, not quality or reward values. The pool must
not interpret them as percentages, hash rates, or token amounts. `score` never carries the
upstream sentinel on the wire; an unratable child is reported as a status. `parent_error`
uses `0xFFFFFFFF` only to mean "parent could not be rated within the tick limit"; a depth
gate must reject that parent (the `improves_parent` helper returns 0).

### Acceptance and depth gate

The provider threshold is a **maximum allowed error count**. For a child rating
`(score, shift)` and threshold `T`:

```text
isGoodScore      = score <= T
clearsFloor      = (shift > 0) || (score <= T)
improvesParent   = child.isBetterThan(parent_on_child_data)
```

where `isBetterThan` is core's lexicographic test: higher `shift` wins; equal `shift` is
settled by lower `error`. A `parent_error` of `0xFFFFFFFF` is never a valid comparison
and must reject the depth candidate. `parent_error`/`parent_shift` are the parent's rating on the
**same task frames**, not a recorded score from another task. A depth job must enforce:

- `child.shift <= shift_limit`;
- `clearsFloor(child, T)`;
- `child.isBetterThan(parent_on_child_data)` strictly (the helper
  `glyph_scorer_improves_parent` implements this).

The helpers `glyph_scorer_is_good_score`, `glyph_scorer_clears_floor`, and
`glyph_scorer_improves_parent` expose these predicates over the C ABI.

## Determinism

For identical task descriptor bytes, parent ANN bytes, parent shift, public key, nonce,
and mining seed, the engine must produce identical `score`, `shift`, `ranking_key`,
`parent_error`, and `parent_shift` on every build with the same pinned algorithm version.
Consequences:

- No floating point, no randomized mutation order, no address-dependent hashing, and no
  unordered-container iteration in the scoring path.
- No dependence on wall-clock time, locale, environment variables, thread count, request
  order, or batch composition. A deadline may abort a walk, but it never changes a walk
  that completes.
- Scalar, AVX2, and AVX-512 implementations must match bit for bit. A discrepancy is a
  correctness bug in the accelerated path, not an acceptable tolerance.
- The core AVX-512 kernel is selected only when the CPU exposes F/CD/BW/VL/DQ, VBMI, and
  GFNI. Otherwise AVX2 is selected, then the scalar reference. The selected path is
  reported by `glyph_scorer_cpu_backend()` and health/ready/metrics.
- Batch results are in request order and independent of other items in the batch.

The vendored core walk has no cooperative interruption inside a replay. The service
checks the deadline before and after the core call; a completed walk is never altered by a
deadline. If a deployment needs mid-walk interruption, only the scalar path provides it
today; the core path's measured walk is sub-second on AVX-512.

### Craft search determinism

The nonce search behind `craft_nonce` (qscore's `craft`) is deterministic in its inputs:
public key, anchor digest, parent ANN, salt, `L`, `K`, the spec, the 40-bit counter
window, and the try budget. The counter window is the one thing the reference scorer
randomises per call so repeated calls return fresh hits; `CraftRequest::counter_start`
pins it. With `counter_start` set and `threads == 1`, the hits (counter and `K`), their
order, and the reported `tries` are a pure function of those inputs; the fixed vectors in
`tests/test_craft.cpp` are qscore's own output for pinned windows. With several threads
the same counter sequence is scanned but hits race, so their composition and `tries` can
vary between runs. A deadline aborts cooperatively (`deadline_hit`, `deadline_exceeded`)
and never changes a search that completes within budget.

Build and run the vectors with:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DGLYPH_SCORER_BUILD_TESTS=ON
cmake --build build -j
./build/glyph-scorer-tests
```

## License notice

The scoring algorithm and vendored kernels derive from `qubic/core`, which is not licensed
under Apache-2.0. At the pinned commit its `LICENSE.md` grants a source-available license
subject to restrictions, including a prohibition on military use, and its `LICENSE-MIT.md`
covers the `uint128` files under MIT. The Glyph Pool scorer's own scaffolding is
Apache-2.0 (see [../LICENSE](../LICENSE)); that license does not relicense any
`qubic/core` code. The upstream notices are preserved in
[third_party/qubic_core/LICENSE.md](../third_party/qubic_core/LICENSE.md) and summarized
in [../THIRD_PARTY.md](../THIRD_PARTY.md).
