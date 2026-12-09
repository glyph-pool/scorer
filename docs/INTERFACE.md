# Scorer interface

The scorer is a stateless, CPU-bound re-scoring service. The pool calls it over HTTP on
port 4100; the TUI miner calls the same engine through the stdio sidecar described in
[SIDECAR.md](SIDECAR.md). Both paths use the request and result shapes defined here. The
scorer never talks to the provider, never holds funds, and never submits a solution.

## Version and media type

Every HTTP response carries:

```text
X-Scorer-Version: <major>.<minor>.<patch>+g<12-hex-git-sha>
```

`glyph-scorer --version` prints `glyph-scorer <major>.<minor>.<patch>+g<12-hex-git-sha>`
on one line to stdout and exits 0. The value after the executable name is the same build
identifier used in the header. It is not a protocol version. The protocol version is the
`schema` field and is currently `1`.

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
| `mining_seed` | bin(32) | yes | Epoch mining seed; the scorer derives the random pool from it |
| `anchor_tick_digest` | bin(32) | yes | Anchor tick digest used by the ant-colony mutation seeds |
| `targets` | bin(8928) | yes | One target trit per output, values 0..2, in sequence order |

`task_hash` is the SHA-256 of the deterministic MessagePack encoding (RFC 8949 section
4.2.1: shortest form, map keys sorted by encoded bytes) of the `task` map with the
`task_hash` key omitted. The pool computes it when it materializes the descriptor from the
provider task artifact; the miner computes the same value from the job it received. The
provider's published artifact hash is separate provenance, verified by the pool when it
fetches the artifact. The scorer recomputes the descriptor hash before doing any work.

The scorer derives the random pool from `mining_seed` itself. The pool is large and is
never sent over the wire. Only one pool per active seed is kept; while the first
derivation for a new seed is still running, a request that cannot wait is rejected with
503 rather than scored against an incomplete pool.

The pinned bpp9000 parameters are part of `algorithm` version `bpp9000`, not of the task
map: population 1024, three neighbours per neuron, sequence length 8928, window width
8760, shift cap 168, mutation budget 1000, 18 input neurons, 1 output neuron, LUT size 27.
See [SCORING.md](SCORING.md).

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
| `public_key` | bin(32) | yes | Identity public key whose seeds drive the walk |
| `nonce` | bin(32) | yes | Candidate nonce; rules in [SCORING.md](SCORING.md) |
| `deadline_ms` | uint32, 1..30000 | no | Remaining wall-clock budget for this request |

`parent.ann` uses the canonical ANN layout in [SCORING.md](SCORING.md); it is rejected if
its length, neighbour indices, start trits, or LUT trits are invalid. `parent.shift` is the
parent's achieved shift; the child walk starts there and may not move backwards.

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
| `error` | map | not `scored` | `code` (stable string) and `message` (human text) |

Status values:

| Status | HTTP | Meaning |
| --- | --- | --- |
| `scored` | 200 | Walk completed; `score`, `shift`, `ranking_key` are present |
| `invalid_nonce` | 200 | Nonce fails the canonical rules; nothing was scored |
| `task_hash_mismatch` | 200 | Recomputed descriptor hash differs; fail closed |
| `invalid_task` | 200 | Target length/trit range or descriptor fields are invalid |
| `invalid_ann` | 200 | ANN length/layout/range check failed |
| `invalid_parent_shift` | 200 | Parent shift is outside 0..168 |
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
items are invalid. A malformed envelope or more than 64 items is 400. Batch items share
the server's overall deadline; per-item `deadline_ms` still applies. If the service cannot
admit the whole batch, it returns 503 rather than accepting a partial batch.

## POST /v1/validate-nonce

Checks nonce canonicality without scoring and without any task input.

Request:

| Field | Type | Required | Meaning |
| --- | --- | --- | --- |
| `schema` | uint8 = 1 | yes | Protocol version |
| `request_id` | string | yes | Echoed |
| `nonce` | bin(32) | yes | Candidate nonce |
| `mode` | string | yes | `"standalone"` or `"ant"` |
| `max_mutations` | uint16 | required for `ant` | Task mutation budget, at most 1000 |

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

## GET /healthz

Liveness. Returns 200 with JSON when the process is running and its HTTP loop is serving:

```json
{"status":"ok","scorer_version":"0.1.0+g0123456789ab"}
```

It does not check task state or the random pool. Used by Docker and the tunnel.

## GET /readyz

Readiness. Returns 200 when the engine can accept scoring work:

```json
{"status":"ready","scorer_version":"0.1.0+g0123456789ab","algorithms":["bpp9000"],"workers":8}
```

Returns 503 with `{"status":"not_ready","reason":"<stable reason>"}` while the engine is
initializing, while the worker pool is saturated beyond the configured queue, or while a
required random pool is unavailable. Readiness never waits for provider or network access;
the scorer has none.

## GET /metrics

Prometheus text exposition (`text/plain; version=0.0.4`). At minimum the future service
exposes:

```text
scorer_requests_total{endpoint,status}
scorer_request_duration_seconds{endpoint}
scorer_batch_size
scorer_queue_depth
scorer_inflight_requests
scorer_errors_total{code}
scorer_random_pool_derivations_total
scorer_build_info{version,algorithm}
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
- Scoring is CPU-bound and interruption is cooperative at walk steps. A timed-out request
  releases its worker and scratch memory before the response is written.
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
- The pool is the only HTTP client. The sidecar is reached over the miner's own pipes, not
  a socket.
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
exactly 8928 bytes or contains a byte above 2; `parent.ann` is not exactly 34816 bytes or
fails the canonical layout checks; `parent.shift` exceeds 168; `public_key` or
`anchor_tick_digest` is not 32 bytes; the nonce fails the canonical rules; or a required
field is missing or the wrong MessagePack type. A request with extra unknown fields is
accepted.
