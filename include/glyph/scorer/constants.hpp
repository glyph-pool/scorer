#pragma once

// Pinned bpp9000 algorithm parameters.
//
// These values are a scoring version. Changing any of them requires a new engine
// version, a new protocol build identifier, and a pool-side migration. The source of
// truth is qubic/core at commit c0ee814850bbd6f9ffb183ee4bd443ad77ecf16f
// (v1.316.0), src/public_settings.h and src/mining/score_bpp9000.h.
//
// The live provider context (epoch 243) reports the same values:
//   populationThreshold 1024, threshold 4350, advanceThreshold 3504,
//   nonceRules {algoByte:1, modeMin:2, modeMax:2, lMin:1, lMax:10, kMax:255}.
// The provider's kMax is 255 because the nonce carries K in one byte; core's
// numberOfMutations is 1000, which is therefore an unreachable upper bound on the
// wire. The service enforces the provider's kMax at the boundary.

#include <cstddef>
#include <cstdint>

namespace glyph::scorer {

inline constexpr std::uint64_t kInputNeurons = 18;
inline constexpr std::uint64_t kOutputNeurons = 1;
inline constexpr std::uint64_t kSequenceLength = 8928;  // 24 * 365 + 24 * 7
inline constexpr std::uint64_t kWindowWidth = 8760;     // 24 * 365 (graded frame)
inline constexpr std::uint64_t kShiftCap = 168;         // 24 * 7
inline constexpr std::uint64_t kNeighborsPerNeuron = 3;
inline constexpr std::uint64_t kPopulation = 1024;
inline constexpr std::uint64_t kLutSize = 27;
inline constexpr std::uint64_t kMaxChangesPerStep = 10;
inline constexpr std::uint64_t kNumberOfMutations = 1000;
inline constexpr std::uint32_t kAdvanceThreshold = 3504;
inline constexpr std::uint32_t kSolutionThreshold = 4350;
inline constexpr std::uint64_t kMaxNumberOfTicks = 100000;

inline constexpr std::size_t kAnnBytes =
    static_cast<std::size_t>(kPopulation * kNeighborsPerNeuron * 2 +
                             kPopulation + kPopulation * kLutSize);  // 34816
inline constexpr std::size_t kMinTargets = static_cast<std::size_t>(kWindowWidth);
inline constexpr std::size_t kMaxTargets =
    static_cast<std::size_t>(kWindowWidth + kShiftCap);  // 8928
inline constexpr std::size_t kTargetsMaxBytes = kMaxTargets;

inline constexpr std::uint32_t kAlgorithmBpp9000 = 1;
inline constexpr std::uint32_t kModeWiring = 2;
inline constexpr std::uint32_t kProviderMaxMutations = 255;

inline constexpr std::uint32_t kInvalidScore = 0xFFFFFFFFU;

inline constexpr std::size_t kPublicKeyBytes = 32;
inline constexpr std::size_t kNonceBytes = 32;
inline constexpr std::size_t kDigestBytes = 32;
inline constexpr std::size_t kTaskHashBytes = 32;
inline constexpr std::size_t kMaxTaskIdBytes = 128;
inline constexpr std::size_t kMaxRequestIdBytes = 64;

// The random pool is the concatenation of 200-byte Keccak states over
// ((2^32 + 64) / 8) bytes, padded up to a multiple of 200. It is identical to
// core's POOL_VEC_PADDING_SIZE. random2 addresses 64-bit lanes in this pool.
inline constexpr std::size_t kRandomPoolBytes =
    static_cast<std::size_t>(((((1ULL << 32) + 64) >> 3) + 199) / 200 * 200);

inline constexpr std::uint32_t kProtocolSchema = 1;

}  // namespace glyph::scorer
