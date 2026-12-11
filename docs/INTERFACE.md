# Scorer interface

The scorer is a stateless, CPU-bound re-scoring service. The pool calls it over HTTP on
port 4100; the TUI miner loads the same engine as a shared library through the C ABI in
[FFI.md](FFI.md). Both paths use the request and result semantics defined here. The pool path is
HTTP only; it never loads the native library.
The scorer never talks to the provider, never holds funds, and never submits a solution.

## Version and media type

Every HTTP response carries:

```text
X-Scorer-Version: <major>.<minor>.<patch>+g<12-hex-git-sha>
```

`glyph-scorer --version` prints `glyph-scorer <major>.<minor>.<patch>+g<12-hex-git-sha>`
on one line to stdout and exits 0. The value after the executable name is the same build
identifier used in the header. It is not a protocol version. The protocol version is the
`schema` field and is currently `1`. The C ABI version is separate and is currently `2`.

Request and response bodies on scoring endpoints are one MessagePack map per HTTP request,
with:

```text
Content-Type: application/x-msgpack
Accept: application/x-msgpack
```

Health and metrics endpoints use JSON or Prometheus text as noted below. MessagePack maps
use string keys exactly as spelled in this document; integers are unsigned unless marked
otherwise; byte strings are MessagePack `bin`, not base64 or hex; absent optional fields
and explicit `nil` are equivalent. Unknown fields at the request top level and in nested
`parent` maps are ignored. Unknown keys inside the hash-sensitive `task` map are rejected;
the canonical descriptor is exactly the field set below. Unknown `schema` values are
rejected.

The service is deterministic: identical requests produce identical results regardless of
arrival order, batching, or worker count. `request_id` is an idempotency label only; the
scorer does not cache results by it.

## Task descriptor

The `task` map is the canonical unit of scoring input:

| Field | Type | Required | Meaning |
| --- | --- | --- | --- |
| `task_id` | string, 1..128 bytes | yes | Provider task identifier, echoed in the result |
| `task_hash` | bin(32) | yes | SHA-256 binding this descriptor (see below) |
| `epoch` | uint32 | yes | Qubic epoch the task belongs to |
| `mining_seed` | bin(32) | yes | Provider `spectrumDigest`; the scorer derives the random pool from it |
| `anchor_tick_digest` | bin(32) | yes | Anchor tick digest used by the ant-colony mutation seeds |
| `shift_limit` | uint32, 0..168 | yes | Frames the child may advance; provider task-data `shiftLimit` |
| `max_mutations` | uint32, 0..255 | yes | Provider `nonceRules.kMax` |
| `targets` | bin(8760 + shift_limit) | yes | One target trit per output, values 0..2 |

For the live provider epoch 243, `shift_limit` is `6`, so `targets` is exactly **8,766
bytes**. It is not a fixed 8,928-byte sequence and the full 8,928-byte tail is not
required. Targets must contain the first frame plus the shift window; the walk never reads
beyond them.

`task_hash` is the SHA-256 of the deterministic MessagePack encoding (RFC 8949 canonical:
shortest form, map keys sorted by encoded bytes) of the `task` map with the `task_hash`
key omitted. The canonical field set is exactly `anchor_tick_digest`, `epoch`,
`max_mutations`, `mining_seed`, `shift_limit`, `targets`, `task_id`. The pool computes
the hash when it materializes the descriptor from the provider task artifact; the miner
computes the same value from the job it received. The scorer recomputes it before doing
any work. The provider's published artifact hash is separate provenance, verified by the
pool when it fetches the artifact.

The scorer derives the random pool from `mining_seed` (the provider spectrum digest). The
pool is large and is never sent over the wire. Only one pool per active seed is kept;
while the first derivation for a new seed is still running, a request that cannot wait is
rejected with 503 rather than scored against an incomplete pool.

The pinned bpp9000 parameters are part of `algorithm` version `bpp9000`, not of the task
map: population 1024, three neighbours per neuron, frame width 8760, shift cap 168,
mutation constant 1000 (provider kMax 255), 18 input neurons, 1 output neuron, LUT size
27, advance threshold 3504, solution threshold 4350. See [SCORING.md](SCORING.md).

## POST /v1/score

Scores one child solution from its parent ANN.

Request:

| Field | Type | Required | Meaning |
| --- | --- | --- | --- |
| `schema` | uint8 = 1 | yes | Protocol version |
| `request_id` | string, 1..64 bytes | yes | Client label, echoed verbatim |
| `algorithm` | string = `"bpp9000"` | yes | Must match the pinned engine |
| `task` | map | yes | Task descriptor above |
| `parent` | map | yes | `ann`: bin(34816), `shift`: uint32 in 0..168 |
| `public_key` | bin(32) | yes | Provider assignment `publicKey`; drives the walk |
| `nonce` | bin(32) | yes | Candidate nonce; rules in [SCORING.md](SCORING.md) |
| `deadline_ms` | uint32, 1..30000 | no | Remaining wall-clock budget for this request |

`parent.ann` uses the canonical ANN layout in [SCORING.md](SCORING.md); it is rejected if
its length, neighbour indices, start trits, or LUT trits are invalid. `parent.shift` is the
parent's achieved shift; the child walk starts there and may not move backwards or beyond
`task.shift_limit`.

Response:

| Field | Type | Present when | Meaning |
| --- | --- | --- | --- |
| `schema` | uint8 = 1 | always | Protocol version |
| `request_id` | string | always | Copy of the request label |
| `task_id` | string | always | Copy of the task identifier |
| `status` | string | always | See status values below |
| `score` | uint32 | `scored` | Wrong outputs in the graded frame; lower is better |
| `shift` | uint32 | `scored` | Rolling-frame position reached; higher is better |
| `ranking_key` | uint32 | `scored` | Packed lower-is-better key for pool ranking |
| `parent_error` | uint32 | `scored` | Parent network's error on the child's task frames, or `0xFFFFFFFF` when the parent could not be rated |
| `parent_shift` | uint32 | `scored` | Parent network's frame position on those frames |
| `error` | map | not `scored` | `code` (stable string) and `message` (human text) |

`parent_error`/`parent_shift` are the core `getAntParentRating()` values: the parent
network is replayed on the child's task bytes and stopped by the same advance rule before
any mutation. The pool's depth gate compares the child against this pair on the same data.
They are absent (and must not be treated as scores) when the status is not `scored`.
`parent_error = 0xFFFFFFFF` means the parent could not be rated within the tick limit; the
pool must reject that depth candidate rather than treating it as 0/0.

Status values:

| Status | HTTP | Meaning |
| --- | --- | --- |
| `scored` | 200 | Walk completed; `score`, `shift`, `ranking_key`, `parent_error`, `parent_shift` present |
| `invalid_nonce` | 200 | Nonce fails the canonical rules; nothing was scored |
| `task_hash_mismatch` | 200 | Recomputed descriptor hash differs; fail closed |
| `invalid_task` | 200 | Target length/trit range or descriptor fields are invalid |
| `invalid_ann` | 200 | ANN length/layout/range check failed |
| `invalid_parent_shift` | 200 | Parent shift is outside 0..168 or exceeds `shift_limit` |
| `invalid_request` | 400 | Missing/wrong-type/duplicate envelope field, or unknown task key |
| `walk_timeout` | 200 | The fixed tick replay limit was reached; no ranking |
| `deadline_exceeded` | 504 | The walk exceeded `deadline_ms` or the server budget |
| `internal` | 500 | Unexpected engine failure; retry is allowed |

Validation verdicts are well-formed responses, not transport errors: a client that gets
200 must read `status`. Envelope and framing failures use 400, oversized bodies 413,
wrong media type 415, queue exhaustion 503 with `Retry-After`, and a not-yet-ready engine
503. A 5xx response may carry a MessagePack error map with only `schema`, `status`, and
`error`.

`score` is the frame error count, range 0..8760. `shift` is range 0..168. Higher shift wins
first; equal shift is settled by lower score. `ranking_key` is
`((0xFFFF - shift) << 16) | score`, so lower is better and a single unsigned comparison is
sufficient. The provider's verdict remains authoritative for credit; the scorer only
reproduces the ranking inputs.

Acceptance is **not** inverted: `score` and `parent_error` are error counts, and a
candidate is good when `score <= threshold` (the provider threshold, 4350 live). The
depth gate also requires `shift <= shift_limit`, `clearsFloor` (shift > 0 or score <=
threshold), and strict improvement over `parent_error`/`parent_shift` on the same data.

## POST /v1/score-batch

Scores up to 64 independent requests with one round trip.

Request:

| Field | Type | Required | Meaning |
| --- | --- | --- | --- |
| `schema` | uint8 = 1 | yes | Protocol version |
| `request_id` | string | no | Envelope label, not a per-item label |
| `requests` | array of score requests | yes | 1..64 items, each shaped as `/v1/score` |

Each item is self-contained and must carry its own `request_id`, unique within the batch.
Items may share task descriptor bytes; the scorer derives or reuses the random pool by
`mining_seed` and may deduplicate task hashing internally, but this is not observable in
the result.

Response:

| Field | Type | Meaning |
| --- | --- | --- |
| `schema` | uint8 = 1 | Protocol version |
| `results` | array | One result per input, in input order; each is the `/v1/score` response body |

The envelope returns 200 when it was parsed and the batch was accepted, even if individual
items are invalid. A malformed item yields a per-item `invalid_request` result; it never
aborts the batch. A malformed envelope, duplicate item `request_id`, or more than 64 items
is 400. Batch items share the server's overall deadline; per-item `deadline_ms` still
applies. If the service cannot admit the whole batch, it returns 503 rather than accepting
a partial batch.

## POST /v1/validate-nonce

Checks nonce canonicality without scoring and without any task input.

Request:

| Field | Type | Required | Meaning |
| --- | --- | --- | --- |
| `schema` | uint8 = 1 | yes | Protocol version |
| `request_id` | string, 1..64 bytes | yes | Echoed |
| `nonce` | bin(32) | yes | Candidate nonce |
| `mode` | string | yes | `"standalone"` or `"ant"` |
| `max_mutations` | uint16 | required for `ant` | Provider `nonceRules.kMax`, at most 255 |

Response:

| Field | Type | Meaning |
| --- | --- | --- |
| `schema` | uint8 = 1 | Protocol version |
| `request_id` | string | Echoed |
| `valid` | bool | Whether the nonce is canonical for `mode` |
| `algorithm` | string | `"bpp9000"` |
| `changes_per_step` | uint8 | Decoded L, present when `valid` |
| `mutation_budget` | uint8 | Decoded K, present when `valid` and `mode` is `ant` |
| `reason` | string | Stable rejection reason when `valid` is false |

This endpoint is a pure predicate; it never derives a random pool and never touches task
state. It is safe to call before a solution is built.

## Neuron operation endpoints

These read-only (except `craft`) endpoints expose the engine primitives the pool's
decoupling planner, crafter, and root-cutter need. They share one MessagePack envelope and
do not touch `/v1/score`, whose request and result semantics are unchanged. Every request
is one MessagePack map with `Content-Type: application/x-msgpack`; every response is one
map with `status` and, on failure, an `error` map of `code` and `message`.

Common request fields:

| Field | Type | Required | Meaning |
| --- | --- | --- | --- |
| `schema` | uint = 1 | yes | Protocol version |
| `request_id` | string, 1..64 bytes | yes | Client label, echoed verbatim |
| `mining_seed` | bin(32) | yes | Selects the random-pool context, as in `/v1/score` |
| `deadline_ms` | uint32, 1..30000 | no | Remaining wall-clock budget |

Field-level validation failures are well-formed 200 responses with a stable `status`
equal to the error code (`invalid_ann`, `invalid_task`, `invalid_nonce`,
`invalid_parent_shift`, `invalid_move`, `coupled`, `too_many_candidates`, `walk_timeout`).
Envelope failures are 400 `invalid_request`; a context that is still deriving is 503
`not_ready` with `Retry-After: 1`; a deadline is 504 `deadline_exceeded`.

### POST /v1/ann-shape

Structure of a canonical ANN under the seed's context.

| Request field | Type | Required | Meaning |
| --- | --- | --- | --- |
| `ann` | bin(34816) | yes | Canonical ANN |

Response (`status` = `shaped`): `control` and `output` (uint32 neuron indices), `core`
(control's backward-closure size), `cone` (output closure outside the core), `readers`
(core links that read the output), `coupled` (bool, output inside the control closure),
`free` (uint32, `1024 - core - cone`).

### POST /v1/probe and POST /v1/cprobe

Exact single-rewire ratings, and readout-only ratings for decoupled networks.

| Request field | Type | Required | Meaning |
| --- | --- | --- | --- |
| `shift_limit` | uint32, 0..168 | yes | Task shift limit |
| `targets` | bin(8760 + shift_limit) | yes | Target trits, values 0..2 |
| `parent` | map | yes | `ann`: bin(34816), `shift`: uint32 in 0..168 and <= `shift_limit` |
| `moves` | array of `{slot,target}` | one of | Neighbor slot 0..3071 and source neuron 0..1023; 1..64 items for `probe`, 1..4096 for `cprobe` |
| `slots` | array of uint32 | one of | Enumerate every target for each slot (max 4096 candidates) |
| `cone` | bool | one of | Evaluate every single rewire of the output's readout cone |

Exactly one of `moves`, `slots`, or `cone` must be present. `probe` walks every candidate with the
exact CPU reference engine and caps at 64 candidates, because each candidate is a full
replay. `cprobe` replays only the readout cone against a cached control trajectory (exact
for slots outside the control closure) and caps at 4096 candidates; a candidate on a
control-closure neuron is not simulated and reports `error = 0xFFFFFFFF`, so callers fall
back to `probe` for it. Both caps apply to `moves` items and to the candidates expanded by
`cone: true`.

Response (`status` = `probed`): `results`, an array of `{slot, target, error, shift}` in
request order. The readout cone is enumerated with `cone: true`; when the output is
coupled, `cprobe` returns `coupled`.

### POST /v1/moves

Applies an explicit rewire list and rates the child at the parent shift.

| Request field | Type | Required | Meaning |
| --- | --- | --- | --- |
| `shift_limit` | uint32, 0..168 | yes | Task shift limit |
| `targets` | bin(8760 + shift_limit) | yes | Target trits |
| `parent` | map | yes | `ann` and `shift` as above |
| `moves` | array of `{slot,target}` | yes | 1..1024 rewires |

Response (`status` = `rated`): `error`, `shift`, `ranking_key`, and `ann` (bin(34816),
the rewired child). A walk that cannot be rated returns `walk_timeout`.

### POST /v1/derive-root

| Request field | Type | Required | Meaning |
| --- | --- | --- | --- |
| `public_key` | bin(32) | yes | Identity public key |

Response (`status` = `derived`): `ann` (bin(34816)), `control`, `output`. This is the same
root `glyph_scorer_derive_root` returns for a context handle.

### POST /v1/changes

Decodes the wiring changes a canonical ant nonce proposes.

| Request field | Type | Required | Meaning |
| --- | --- | --- | --- |
| `public_key` | bin(32) | yes | Walk public key |
| `nonce` | bin(32) | yes | Canonical ant nonce; `L` is its low nibble |
| `anchor_tick_digest` | bin(32) | yes | Mutation-seed anchor |
| `max_mutations` | uint32, 0..255 | no | Nonce budget bound, default 255 |
| `steps` | uint32, 1..1000 | yes | Mutation steps to decode |

Response (`status` = `decoded`): `changes_per_step` (`L`), `steps`, and `changes`, an
array of `{step, index, slot, target}` in walk order (`steps * L` entries).

### POST /v1/craft

Searches nonces whose walk hash stream carries the wiring changes named by `spec`.
The walk itself is core's; this only matches the stream, as qscore's `craft` does.

| Request field | Type | Required | Meaning |
| --- | --- | --- | --- |
| `public_key` | bin(32) | yes | Walk public key |
| `anchor_tick_digest` | bin(32) | yes | Mutation-seed anchor |
| `ann` | bin(34816) | yes | Parent ANN (resolves each slot's current source) |
| `shift` | uint32, 0..168 | no | Accepted and ignored; craft does not rate |
| `l` | uint32, 1..10 | yes | Changes per step |
| `k` | uint32, 0..255 | yes | Mutation budget |
| `spec` | string, 1..1024 bytes | yes | `at:S:s:t,s:t`, `cut:S:s,s`, or `seq:W:Kmax:s:t,s:t` (`seq` requires `l` = 1) |
| `salt` | uint64 | no | Counter salt, default 0 |
| `want` | uint32, 1..256 | yes | Hits requested |
| `max_tries` | uint64 | no | Try budget; 0 or absent means unlimited |
| `threads` | uint32, 0..256 | no | Search threads; 0 means the server default |

Response (`status` = `crafted`): `hits`, an array of `{counter, k}` in discovery order, and
`tries`, the nonces tried. A run that hits its deadline returns 504
`deadline_exceeded` with the partial `hits` and `tries`. An unparsable `spec` is 400
`invalid_request`.

### C ABI additions

The same operations are exported from the shared library: `glyph_scorer_ann_shape`
(existing), `glyph_scorer_probe` (existing), `glyph_scorer_cprobe`, `glyph_scorer_moves`,
`glyph_scorer_changes`, `glyph_scorer_derive_root` and `glyph_scorer_derive_root_active`,
and `glyph_scorer_craft`. They use the active context from `glyph_scorer_init`; the
context-free inputs and error codes are documented in the header. `glyph_scorer_cprobe`
returns `GLYPH_SCORER_ERR_COUPLED` when the output is inside the control closure.

## GET /healthz

Liveness. Returns 200 with JSON when the process is running and its HTTP loop is serving:

```json
{"status":"ok","scorer_version":"0.1.0+g0123456789ab","backend":"avx512"}
```

`backend` is the selected walk ISA: `scalar`, `avx2`, or `avx512`. It does not check task
state or the random pool. Used by Docker and the tunnel.

## GET /readyz

Readiness. Returns 200 when the engine can accept scoring work:

```json
{"status":"ready","scorer_version":"0.1.0+g0123456789ab","backend":"avx512","algorithms":["bpp9000"],"workers":8}
```

Returns 503 with `{"status":"not_ready","reason":"<stable reason>"}` while the engine is
initializing, while the worker pool is saturated beyond the configured queue, or while a
required random pool is unavailable. Readiness never waits for provider or network access;
the scorer has none.

## GET /metrics

Prometheus text exposition (`text/plain; version=0.0.4`). At minimum:

```text
scorer_requests_total{endpoint,status}
scorer_request_duration_seconds{endpoint}
scorer_batch_size
scorer_queue_depth
scorer_inflight_requests
scorer_errors_total{code}
scorer_random_pool_derivations_total
scorer_build_info{version,algorithm,backend}
```

No label carries a task id, identity, nonce, or any other unbounded value. Metrics are
diagnostic only; they are never an input to scoring or credit.

## Backpressure, limits, and timeouts

- Maximum request body is 8 MiB. Larger bodies are rejected with 413 before decoding.
- Maximum batch is 64 items. Deeper batches are rejected with 400.
- The admission queue is bounded. When it is full the service returns 503 with
  `Retry-After: 1`; it never buffers without bound and never drops a request silently.
- The server enforces a per-request deadline. `deadline_ms` is a remaining budget supplied
  by the caller and is clamped to the server maximum; when it expires the walk is abandoned
  and the response is `deadline_exceeded` (504 for a single request, a result entry for a
  batch).
- A timed-out rollout is rejected and rolled back; it does not abort the whole walk. Only
  a real deadline aborts early. A walk with no valid rating returns `walk_timeout`.
- The scalar path interrupts cooperatively at walk steps. The vendored core AVX2/AVX-512
  walk has no mid-walk hook; the service checks the deadline before and after the call.
  A completed core walk is never altered by a deadline, and a measured AVX-512 walk is
  sub-second.
- Scoring does not read the clock, the filesystem, environment-dependent locale, or
  floating-point state. Timeouts are the only time-dependent behavior and never change a
  completed result.
- Shutdown drains accepted requests until their deadlines; in-flight clients may see 503
  on new connections while the process exits.

## Deployment and trust

The scorer has no authentication, no authorization, and no TLS. It is an internal,
single-tenant service for the pool:

- Bind it to a private interface or a dedicated Docker network. Do not publish port 4100
  on a public address and do not add a public tunnel/WAF route for `/v1/*`.
- The pool is the only HTTP client. The miner uses the C ABI, not a socket.
- The scorer holds no provider credentials, no database credentials, no Qubic keys, and no
  user sessions. A compromise must not yield any of those.
- Health and metrics endpoints are equally unauthenticated; expose them only to the
  internal monitoring path.
- If a reverse proxy is placed in front for local policy, it must preserve the MessagePack
  body byte-for-byte and must not retry non-idempotent scoring requests with a changed
  body.

## Field validation summary

The scorer rejects, without scoring, any request where: `schema` is not 1; `algorithm` is
not `bpp9000`; the task hash does not match the canonical descriptor hash; `targets` is not
exactly `8760 + shift_limit` bytes or contains a byte above 2; `parent.ann` is not exactly
34816 bytes or fails the canonical layout checks; `parent.shift` exceeds 168 or
`shift_limit`; `public_key` or `anchor_tick_digest` is not 32 bytes; `max_mutations` is
above 255; the nonce fails the canonical rules; or a required field is missing or the wrong
MessagePack type. A request with extra unknown fields is accepted, except inside the
hash-sensitive `task` map.

## GPU boundary

This protocol is CPU-only today. The C ABI reserves a GPU device bit and a
backend-explicit entry point; a CPU-only build returns
`GLYPH_SCORER_ERR_BACKEND_UNAVAILABLE` for GPU requests and never substitutes a fake
result. A future GPU backend must return the same MessagePack result shape and byte-exact
`score`, `shift`, `ranking_key`, `parent_error`, and `parent_shift`. See [GPU.md](GPU.md).
