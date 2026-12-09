# Performance plan

This is a design and measurement plan, not a report. The scaffold contains no scoring
code and no benchmark numbers. No throughput or latency figures should be quoted until
they are measured with the pinned task artifact and the pinned engine commit.

## Goals and non-goals

The scorer is on the share-acceptance path: one score per submitted share, with batches
when the pool flushes several shares at once. The goals are predictable single-request
latency on the pool's CPU budget, linear batch throughput with worker count, and no
per-request allocation large enough to matter relative to the walk.

Non-goals: beating the upstream engine by an arbitrary margin, changing the result for
speed, or adding an approximation mode. A faster build must be bit-identical to the
scalar reference. If an optimization cannot be proven identical, it does not ship.

## Instruction-set targets

- **Baseline:** portable C++20 scalar/SSE2 code path, built for the generic x86-64 target.
  This is the reference for correctness and the fallback for older CPUs.
- **AVX2:** `-mavx2` (plus BMI2 where used) in dedicated translation units or via target
  attributes/function multiversioning. Runtime dispatch checks CPUID leaf 7 and OSXSAVE
  before calling it.
- **AVX-512:** `-mavx512f -mavx512bw -mavx512vl` where the implementation requires them,
  also isolated behind runtime dispatch. XCR0 must be checked with XGETBV; a CPU that
  advertises AVX-512 but has the state disabled by firmware or the kernel must fall back.
- Release artifacts do not use `-march=native` or `-mcpu=native`. Host-specific builds are
  allowed only for local benchmarking, never for the Docker image or published binaries.
- Dispatch happens once per process (or once per worker) and is logged at startup. The
  selected path is exposed as a metric label, not as a scoring input.
- Each accelerated path is tested against the scalar path on the shared conformance
  fixtures. Sanitizer builds are still expected to pass, which requires the vector code to
  respect alignment and aliasing rules.

The upstream engine already has AVX2 and AVX-512 scoring paths alongside a reference; the
scaffold mirrors that three-tier structure rather than inventing a new one.

## Batch scoring

`POST /v1/score-batch` and the sidecar `score_batch` accept up to 64 independent items.

- Decode the batch envelope once and validate each item independently. A bad item yields a
  per-item error result; it never aborts the batch.
- Group items by `mining_seed` and `task_hash` so the random pool and decoded task targets
  are shared. The pool derivation is large; doing it once per batch is mandatory.
- Group by algorithm version and by selected ISA path. The dispatcher should not bounce
  between paths inside one batch.
- Feed worker threads from a bounded queue. Workers claim whole items, not sub-steps, so a
  share's walk is not split across threads. Within one walk the engine is single-threaded.
- Preserve input order in the response even when workers complete out of order. Ordering is
  a contract; do not expose completion order as an optimization.
- Keep batch memory bounded: validate count and total body size before allocating result
  storage.

## Zero-copy and arena goals

- Decode MessagePack into a per-request arena with a single up-front capacity check. No
  `std::string` copies for binary fields; use `std::span<const std::byte>` over the decoded
  buffer and keep the buffer alive for the request's lifetime.
- The ANN, targets, nonce, public key, and anchor digest are views, not copies. If a field
  must be repacked into the canonical internal form, do it once at the boundary and record
  the cost in the benchmark.
- Per-worker scratch for the engine is allocated once at startup and reused. The scoring
  path performs no heap allocation after warmup. Any allocation in the walk is a bug.
- Align hot arrays to 64 bytes for AVX-512. Keep structure-of-arrays layouts when the
  engine is vectorized; avoid arrays of structs with mixed trit and index fields.
- The random pool is the dominant memory object (approximately 512 MiB per seed by
  construction). Cache one pool for the active seed, plus at most a small configurable
  number of standby pools. Evict by LRU, and never hold an unbounded seed map.
- Optional huge pages for the pool and worker scratch are an operator tuning knob, not a
  requirement; the service must run with transparent huge pages disabled.
- Request decoding, hashing, and engine scratch have separate budgets. Do not hide a copy
  in a helper named `view`.

## Worker threads

- Default worker count is derived from the process's available CPU affinity
  (`std::thread::hardware_concurrency()` intersected with the cgroup quota where
  detectable), leaving one CPU for the HTTP loop and OS. The value is configurable via
  `GLYPH_SCORER_WORKERS`.
- The HTTP loop never performs a walk. It decodes, validates the envelope, admits to the
  queue, and writes the response. Workers own all engine state.
- Admission uses a bounded queue. Saturation returns 503 with `Retry-After`; latency does
  not grow without bound behind a backlog.
- One walk must not require a global lock. Shared read-only state (task targets, random
  pool, dispatch tables) is immutable after construction; per-worker state is thread-local.
- Use condition variables or a fixed-capacity ring, not a busy-spin queue, when work is
  bursty. Idle workers should sleep.
- Shutdown stops admission, lets accepted items finish or hit their deadline, then joins
  workers. No detached threads.

## CPU pinning and deployment

- Compose should let the operator pin the scorer with `cpuset`/`taskset` or Docker
  `--cpuset-cpus`. Pinning is a deployment concern, not a code path.
- Prefer physical cores over SMT siblings for walk-heavy workloads; benchmark both and
  choose per deployment. Do not hardcode a core count or a topology assumption.
- Keep the scorer on the same host or a low-latency link as the pool; it is a synchronous
  dependency for share acknowledgement.
- Do not co-locate the scorer with PostgreSQL or Redis on a CPU-starved host. The pool's
  database latency must not be coupled to scoring saturation.
- The container should request CPU, not just limit it, so the scheduler does not throttle a
  full batch. Memory limits must account for the random pool first.

## Memory limits

- One random pool is approximately 512 MiB. With the default one-pool cache, budget for
  that pool plus per-worker scratch, decoded request buffers, and the process baseline.
- `GLYPH_SCORER_POOL_CACHE_ENTRIES` bounds the number of pools; increasing it multiplies
  the dominant memory cost. The service must refuse a configuration whose worst-case pool
  cache exceeds the configured memory budget rather than being killed by the OOM killer.
- Batch memory is bounded by maximum body size and batch count. A batch of 64 requests
  must fit the admission budget; otherwise it is rejected before allocation.
- Benchmarks must report peak RSS alongside latency so the pool operator can size the
  container from measurements, not from this document.
- Enable a cgroup memory limit in deployment and treat an OOM kill as a configuration
  error to investigate, not a transient to retry forever.

## Benchmark plan

Benchmarks live in `bench/` and are built only with `-DGLYPH_SCORER_BUILD_BENCH=ON`
(`cmake --preset bench`). They are not part of the service image.

Inputs:

- The pinned task artifact and a fixed set of parent ANNs/nonces from conformance
  fixtures, checked into the repo only if their license permits; otherwise generated
  deterministically from documented seeds.
- The same inputs across scalar, AVX2, and AVX-512 builds, verified bit-identical before
  timing.
- A warmup phase that derives the random pool and touches all scratch, followed by enough
  repetitions for a stable distribution. Report the repetition count and dispersion, not
  just a mean.

Measure:

1. Single-walk latency at the parent shift and at shift 0, including successful and
   rejected walks.
2. Batch throughput and p50/p95/p99 latency at batch sizes 1, 8, 16, 32, and 64.
3. Boundary costs: MessagePack decode, task-hash recompute, ANN validation, and random-pool
   derivation, reported separately so a regression is attributable.
4. Scaling from 1 to N workers on a fixed core set, including the point where memory
   bandwidth or SMT contention flattens throughput.
5. Peak RSS per pool-cache setting and per worker.

Report for every run: CPU model, microcode where available, core/thread counts, kernel,
compiler and version, full optimization flags, selected ISA path, task artifact hash,
engine commit, and cgroup CPU/memory limits. Keep raw results out of the repository unless
they are small and reproducible; link to the CI artifact or benchmark log instead.

No number from a local machine is a service-level guarantee. The pool's capacity plan must
be based on measurements on its own host class with its own batch mix.
