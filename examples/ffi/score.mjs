// Bun FFI smoke test for libglyph_scorer.
//
// Run after a release build:
//   bun examples/ffi/score.mjs
// or point at a specific library:
//   GLYPH_SCORER_LIB=./build/release/libglyph_scorer.so bun examples/ffi/score.mjs
//
// The fixture is public provider epoch-243 task data. The expected triple was
// produced by the pinned qubic/core scalar reference for the same inputs.

import { dlopen, ptr, read } from "bun:ffi";
import { readFileSync } from "node:fs";
import { dirname, resolve } from "node:path";
import { fileURLToPath } from "node:url";

const here = dirname(fileURLToPath(import.meta.url));
const platform = process.platform;
const defaultLib = resolve(
  here,
  "..",
  "..",
  "build",
  platform === "darwin" ? "release/libglyph_scorer.dylib" : "release/libglyph_scorer.so",
);
const libPath = process.env.GLYPH_SCORER_LIB ?? defaultLib;

const fixture = JSON.parse(readFileSync(resolve(here, "fixture.json"), "utf8"));
const hex = (value) => Buffer.from(value, "hex");

const seed = hex(fixture.mining_seed);
const anchor = hex(fixture.anchor_digest);
const publicKey = hex(fixture.public_key);
const targets = hex(fixture.targets);
const rootAnn = hex(fixture.root_ann);
const nonce = hex(fixture.nonce);

const lib = dlopen(libPath, {
  glyph_scorer_version: { args: [], returns: "cstring" },
  glyph_scorer_abi_version: { args: [], returns: "u32" },
  glyph_scorer_cpu_backend: { args: [], returns: "cstring" },
  glyph_scorer_capabilities: { args: [], returns: "u32" },
  glyph_scorer_select_backend: { args: ["u32", "ptr", "ptr", "usize"], returns: "i32" },
  glyph_scorer_init: { args: ["ptr", "usize", "ptr", "usize"], returns: "i32" },
  glyph_scorer_shutdown: { args: [], returns: "void" },
  glyph_scorer_validate_nonce: {
    args: ["ptr", "usize", "u32", "u32", "ptr", "ptr", "ptr", "usize"],
    returns: "i32",
  },
  glyph_task_hash: {
    args: [
      "ptr", "usize", "u32",
      "ptr", "ptr", "u32", "u32",
      "ptr", "usize", "ptr", "ptr", "usize",
    ],
    returns: "i32",
  },
  glyph_score_with_parent: {
    args: [
      "ptr", "usize", "u32",
      "ptr", "usize", "u32",
      "ptr", "ptr", "ptr", "u32",
      "ptr", "ptr", "ptr", "ptr", "ptr", "ptr", "usize",
    ],
    returns: "i32",
  },
  glyph_scorer_is_good_score: { args: ["u32", "u32"], returns: "i32" },
  glyph_scorer_improves_parent: {
    args: ["u32", "u32", "u32", "u32"],
    returns: "i32",
  },
});

const { symbols } = lib;
const error = Buffer.alloc(512);
const outScore = new Uint32Array(1);
const outShift = new Uint32Array(1);
const outRanking = new Uint32Array(1);
const outParentError = new Uint32Array(1);
const outParentShift = new Uint32Array(1);
const outHash = new Uint8Array(32);
const taskId = Buffer.from(fixture.task_id, "utf8");

function check(condition, message) {
  if (!condition) {
    console.error(`FAIL: ${message}`);
    process.exit(1);
  }
}

console.log("library:", libPath);
console.log("version:", symbols.glyph_scorer_version());
console.log("cpu backend:", symbols.glyph_scorer_cpu_backend());
console.log("capabilities:", symbols.glyph_scorer_capabilities());
check(symbols.glyph_scorer_abi_version() === 2, "ABI version must be 2");

// Device selection is explicit. This CPU-only build must refuse GPU requests.
const selected = new Uint32Array(1);
let rc = 0;
rc = symbols.glyph_scorer_select_backend(1, ptr(selected), ptr(error), error.length);
check(rc === 0 && selected[0] === 1, `CPU select failed: ${error.toString()}`);
rc = symbols.glyph_scorer_select_backend(2, ptr(selected), ptr(error), error.length);
check(rc !== 0, "GPU select must fail in a CPU-only build");

// Nonce validation: standalone nonce[2] must be zero; ant accepts the fixture.
const changes = new Uint32Array(1);
const budget = new Uint32Array(1);
rc = symbols.glyph_scorer_validate_nonce(
  ptr(nonce), nonce.length, 1, fixture.max_mutations,
  ptr(changes), ptr(budget), ptr(error), error.length,
);
check(rc === 0, `validate_nonce failed: ${error.toString()}`);
check(changes[0] === 1 && budget[0] === 0, "decoded L/K mismatch");

// Canonical task hash.
rc = symbols.glyph_task_hash(
  ptr(taskId), taskId.length, fixture.epoch,
  ptr(seed), ptr(anchor), fixture.shift_limit, fixture.max_mutations,
  ptr(targets), targets.length, ptr(outHash), ptr(error), error.length,
);
check(rc === 0, `glyph_task_hash failed: ${error.toString()}`);
console.log("task hash:", Buffer.from(outHash).toString("hex"));

// Derive the epoch pool and install the process-global context.
rc = symbols.glyph_scorer_init(ptr(seed), seed.length, ptr(error), error.length);
check(rc === 0, `glyph_scorer_init failed: ${error.toString()}`);

// Exact ABI primitive: score the child from its parent ANN.
rc = symbols.glyph_score_with_parent(
  ptr(targets), targets.length, fixture.shift_limit,
  ptr(rootAnn), rootAnn.length, fixture.parent_shift,
  ptr(publicKey), ptr(nonce), ptr(anchor), fixture.threshold,
  ptr(outScore), ptr(outShift), ptr(outRanking), ptr(outParentError),
  ptr(outParentShift), ptr(error), error.length,
);
check(rc === 0, `glyph_score_with_parent failed: ${error.toString()}`);

const score = outScore[0];
const shift = outShift[0];
const ranking = outRanking[0];
const parentError = outParentError[0];
const parentShift = outParentShift[0];
console.log("score:", score, "shift:", shift, "ranking_key:", ranking >>> 0);
console.log("parent_error:", parentError, "parent_shift:", parentShift);
console.log("score <= threshold:", symbols.glyph_scorer_is_good_score(score, fixture.threshold));
console.log("improves parent:", symbols.glyph_scorer_improves_parent(score, shift, parentError, parentShift));

check(score === fixture.expected.score, "score mismatch against core reference");
check(shift === fixture.expected.shift, "shift mismatch against core reference");
check((ranking >>> 0) === fixture.expected.ranking_key, "ranking key mismatch");
check(parentError === fixture.expected.parent_error, "parent error mismatch");
check(parentShift === fixture.expected.parent_shift, "parent shift mismatch");
check(symbols.glyph_scorer_improves_parent(score, shift, parentError, parentShift) === 1,
  "child must improve on the parent on the same data");

symbols.glyph_scorer_shutdown();
lib.close();
console.log("OK");
