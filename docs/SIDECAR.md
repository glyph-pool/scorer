# stdio sidecar mode

The TUI miner uses the same scoring engine as the pool without running a network service.
The miner spawns one child process per miner instance and speaks framed MessagePack over
its standard streams. The sidecar is CPU-only: it has no network access, no task download,
and no credentials.

## Spawn contract

The miner locates the `glyph-scorer` executable (same release bundle or an explicit path in
miner configuration) and starts:

```text
glyph-scorer score --stdio
```

- `stdin`: miner to scorer, binary frames.
- `stdout`: scorer to miner, binary frames only. The sidecar never writes text, banners,
  progress, or prompts here.
- `stderr`: human-readable or structured logs only. The miner forwards or captures it; it
  must never be parsed as protocol.
- One sidecar instance per miner process. Multiple miners may each spawn their own; the
  sidecar has no shared state and no lock file.
- The miner sets a startup deadline (recommended default 10 seconds) for the first
  `welcome` frame. A child that does not answer is killed and respawned with backoff.
- The working directory and environment are not part of the contract. The sidecar reads no
  secrets and must not require environment variables to score.

`glyph-scorer --version` prints `glyph-scorer <semver>+g<12-hex-git-sha>` on one stdout
line and exits 0. `glyph-scorer --help` lists `serve`, `score`, and `healthcheck` modes.
Exit codes: 0 on clean shutdown, 1 on runtime failure, 2 on protocol or configuration
error (for example an unsupported handshake version).

## Framing

One frame is:

```text
+-------------------------------+-------------------------------+
| payload length: uint32 LE     | payload: one MessagePack map  |
+-------------------------------+-------------------------------+
```

- Length counts payload bytes only, not the prefix.
- Payload is exactly one MessagePack map. No newline delimiter, no concatenation, no
  checksum, no compression.
- Maximum frame size is 8 MiB. A larger frame is a protocol error: the sidecar emits an
  `error` frame with `code: "frame_too_large"` and exits 2.
- A truncated frame or a stream that ends mid-frame is a protocol error. The miner treats
  the child as crashed.
- The sidecar buffers a full frame before decoding. It never interleaves partial writes
  between frames; a response frame is written atomically under its own writer lock.
- MessagePack conventions match [INTERFACE.md](INTERFACE.md): string keys, `bin` for
  bytes, unsigned integers, unknown fields ignored.

## Handshake

The first frame from the miner must be `hello`. The sidecar does not accept scoring
requests before it has sent `welcome`.

Hello:

```text
{
  "schema": 1,
  "type": "hello",
  "protocol_version": 1,
  "client": {"name": "glyph-miner", "version": "<miner semver>"},
  "capabilities": ["score", "score_batch", "validate_nonce"]
}
```

Welcome:

```text
{
  "schema": 1,
  "type": "welcome",
  "protocol_version": 1,
  "scorer_version": "<semver>+g<12-hex-git-sha>",
  "algorithms": ["bpp9000"],
  "max_frame_bytes": 8388608,
  "capabilities": ["score", "score_batch", "validate_nonce"]
}
```

Negotiation rules:

- `protocol_version` must be `1`. If the miner asks for a different version, the sidecar
  replies with an `error` frame (`code: "unsupported_protocol_version"`) and exits 2.
- The miner may ignore capabilities it does not use. Unknown capabilities are not an error.
- A second `hello` after `welcome` is a protocol error.
- If the first frame is not `hello`, the sidecar replies with
  `code: "handshake_required"` and exits 2.

## Request and response envelope

After the handshake every miner request has `schema`, `type`, and `request_id`; every
scorer reply echoes that `request_id` and carries either `result` or `error`. Handshake
frames (`hello`, `welcome`) have `schema` and `type` but no `request_id`. If a frame is too
malformed to yield an id, the error reply uses an empty string. `request_id` is a
miner-generated string, unique among outstanding requests, echoed verbatim.

Supported request types:

| `type` | Body | Reply `result` |
| --- | --- | --- |
| `score` | All fields of the HTTP `/v1/score` request except `schema` and `request_id` | Score result exactly as `/v1/score` |
| `score_batch` | `requests`: 1..64 score requests | `results`: array in input order |
| `validate_nonce` | All fields of the HTTP `/v1/validate-nonce` request except `schema` and `request_id` | Nonce verdict exactly as `/v1/validate-nonce` |
| `shutdown` | No body | `{"bye": true}` followed by exit 0 |

The scoring fields are the ones in [INTERFACE.md](INTERFACE.md), including the `task` map,
`parent` map, `public_key`, `nonce`, and optional `deadline_ms`. The sidecar applies the
same validation, canonical nonce rules, ANN layout, task hash check, and deterministic
ranking.

A success reply:

```text
{
  "schema": 1,
  "type": "result",
  "request_id": "01J...",
  "result": { ... same shape as the HTTP response body ... }
}
```

A failure reply:

```text
{
  "schema": 1,
  "type": "error",
  "request_id": "01J...",
  "error": {"code": "malformed_request", "message": "missing parent.ann"}
}
```

Per-request scoring verdicts (`invalid_nonce`, `task_hash_mismatch`, `invalid_ann`, ...) are
returned inside `result` with the same status field as HTTP. The `error` envelope is only
for malformed frames, unsupported `type`, missing fields, or protocol violations. A
malformed frame does not kill the process unless it breaks framing; the sidecar replies
with `error` and continues.

The sidecar processes requests sequentially in arrival order. Responses are written in the
same order. The miner may pipeline, but must match replies by `request_id` because a
malformed frame can produce an error reply for an earlier id.

## Shutdown

Graceful paths, all exit 0:

1. Miner sends `{"schema":1,"type":"shutdown","request_id":"..."}`. The sidecar replies
   with a `bye` result, flushes stdout, and exits. No further frames are read.
2. Miner closes stdin (EOF). The sidecar finishes the request in flight, flushes, and
   exits.
3. Miner sends SIGTERM or SIGINT. The sidecar stops reading, finishes the request in
   flight if it can do so within its deadline, flushes, and exits. A second signal exits
   immediately with code 1.

The sidecar never writes to stdout while shutting down except for the optional `bye` frame.

## Crash handling

- The miner treats unexpected child exit, EOF, a truncated frame, or a malformed frame that
  prevents resynchronization as a crash.
- All outstanding and queued `request_id`s fail with a local `sidecar_crashed` error. The
  miner does not retry a score automatically unless its own policy says to; scoring is
  deterministic and safe to retry with the same nonce and parent.
- The miner respawns with exponential backoff and jitter, capped by miner configuration,
  and repeats the handshake. It does not respawn after exit code 2 (protocol/config error)
  without operator action.
- The sidecar must not be restarted mid-frame; there is no resume state inside a frame.
- A score request carries `deadline_ms`; the sidecar abandons the walk at the deadline and
  returns `deadline_exceeded` rather than blocking the UI indefinitely.

## Logging and privacy

All diagnostics go to stderr. The sidecar does not log nonces, public keys, ANN bytes, or
task targets at normal level; debug logs, if enabled, are opt-in and local. Nothing is sent
off the machine. Log records must not be written to stdout under any circumstance, and the
miner must not treat stderr as a protocol channel.
