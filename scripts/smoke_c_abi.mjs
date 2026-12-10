// Load a release scorer library through Bun FFI and verify the stable C ABI.
//
// Required environment:
//   GLYPH_SCORER_LIB             path to the packaged library
//   EXPECTED_VERSION             exact glyph-scorer <version>+g<sha> string
//   EXPECTED_ABI                 GLYPH_SCORER_ABI_VERSION from the header
//   EXPECTED_CPU_CAPABILITY      GLYPH_SCORER_BACKEND_CPU from the header
//
// Works for the Linux .so and the Windows .dll; the release workflow runs it on
// each native platform so the exported ABI is exercised, not only inspected.
import { dlopen } from "bun:ffi";

const path = process.env.GLYPH_SCORER_LIB;
if (path === undefined || path === "") throw new Error("GLYPH_SCORER_LIB is required");

const lib = dlopen(path, {
  glyph_scorer_version: { args: [], returns: "cstring" },
  glyph_scorer_abi_version: { args: [], returns: "u32" },
  glyph_scorer_cpu_backend: { args: [], returns: "cstring" },
  glyph_scorer_capabilities: { args: [], returns: "u32" },
});
const abi = lib.symbols.glyph_scorer_abi_version();
const backend = lib.symbols.glyph_scorer_cpu_backend();
const version = lib.symbols.glyph_scorer_version();
const capabilities = lib.symbols.glyph_scorer_capabilities();
lib.close();

const expectedAbi = Number(process.env.EXPECTED_ABI);
const expectedCapabilities = Number(process.env.EXPECTED_CPU_CAPABILITY);
if (abi !== expectedAbi) throw new Error(`expected ABI ${expectedAbi}, got ${abi}`);
if (version !== process.env.EXPECTED_VERSION) {
  throw new Error(`expected version '${process.env.EXPECTED_VERSION}', got '${version}'`);
}
if (!["avx512", "avx2", "scalar"].includes(backend)) {
  throw new Error(`unknown CPU backend: ${backend}`);
}
if (capabilities !== expectedCapabilities) {
  throw new Error(`CPU-only build must report capabilities=${expectedCapabilities}, got ${capabilities}`);
}
console.log({ version, abi, backend, capabilities });
