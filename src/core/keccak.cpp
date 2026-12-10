#include "glyph/scorer/keccak.hpp"

#include <array>
#include <cstring>

namespace glyph::scorer {
namespace {

constexpr std::uint64_t kRoundConstants[24] = {
    0x0000000000000001ULL, 0x0000000000008082ULL, 0x800000000000808aULL,
    0x8000000080008000ULL, 0x000000000000808bULL, 0x0000000080000001ULL,
    0x8000000080008081ULL, 0x8000000000008009ULL, 0x000000000000008aULL,
    0x0000000000000088ULL, 0x0000000080008009ULL, 0x000000008000000aULL,
    0x000000008000808bULL, 0x800000000000008bULL, 0x8000000000008089ULL,
    0x8000000000008003ULL, 0x8000000000008002ULL, 0x8000000000000080ULL,
    0x000000000000800aULL, 0x800000008000000aULL, 0x8000000080008081ULL,
    0x8000000000008080ULL, 0x0000000080000001ULL, 0x8000000080008008ULL};

constexpr std::size_t kRate = 168;       // TurboSHAKE128 rate
constexpr std::size_t kChunk = 8192;     // KangarooTwelve chunk size
constexpr std::size_t kCapacity = 32;    // 256-bit capacity / chaining value

inline std::uint64_t rotl64(std::uint64_t x, unsigned n) noexcept {
    return n == 0 ? x : ((x << n) | (x >> (64 - n)));
}

[[maybe_unused]] inline std::uint64_t load_le64(const std::uint8_t* p) noexcept {
    return static_cast<std::uint64_t>(p[0]) | (static_cast<std::uint64_t>(p[1]) << 8) |
           (static_cast<std::uint64_t>(p[2]) << 16) |
           (static_cast<std::uint64_t>(p[3]) << 24) |
           (static_cast<std::uint64_t>(p[4]) << 32) |
           (static_cast<std::uint64_t>(p[5]) << 40) |
           (static_cast<std::uint64_t>(p[6]) << 48) |
           (static_cast<std::uint64_t>(p[7]) << 56);
}

inline void store_le64(std::uint8_t* p, std::uint64_t v) noexcept {
    p[0] = static_cast<std::uint8_t>(v);
    p[1] = static_cast<std::uint8_t>(v >> 8);
    p[2] = static_cast<std::uint8_t>(v >> 16);
    p[3] = static_cast<std::uint8_t>(v >> 24);
    p[4] = static_cast<std::uint8_t>(v >> 32);
    p[5] = static_cast<std::uint8_t>(v >> 40);
    p[6] = static_cast<std::uint8_t>(v >> 48);
    p[7] = static_cast<std::uint8_t>(v >> 56);
}

// Byte-oriented sponge with the same offset semantics as core's
// KangarooTwelve_F. A byte position is the index of the next byte to absorb.
struct Sponge {
    std::uint64_t state[25] = {};
    std::size_t pos = 0;

    void permute() noexcept { keccak_p1600_12(state); }

    void xor_at_pos(std::uint8_t byte) noexcept {
        state[pos >> 3] ^= static_cast<std::uint64_t>(byte) << (8 * (pos & 7));
    }

    void advance_pos() noexcept {
        if (++pos == kRate) {
            permute();
            pos = 0;
        }
    }

    void absorb_byte(std::uint8_t byte) noexcept {
        xor_at_pos(byte);
        advance_pos();
    }

    void absorb(const std::uint8_t* data, std::size_t len) noexcept {
        for (std::size_t i = 0; i < len; ++i) absorb_byte(data[i]);
    }

    void pad80() noexcept {
        // The rate-1 byte is always lane 20, bit 56.
        state[20] ^= 0x80ULL << 56;
        permute();
        pos = 0;
    }

    void copy_state(std::uint8_t* out, std::size_t len) const noexcept {
        const std::size_t lanes = len / 8;
        for (std::size_t i = 0; i < lanes; ++i) store_le64(out + 8 * i, state[i]);
        for (std::size_t i = lanes * 8; i < len; ++i) {
            out[i] = static_cast<std::uint8_t>(state[lanes] >> (8 * (i - lanes * 8)));
        }
    }
};

void squeeze(std::uint64_t state[25], std::uint8_t* output, std::size_t output_len) noexcept {
    std::size_t produced = 0;
    while (produced < output_len) {
        const std::size_t take = (output_len - produced < kRate) ? output_len - produced : kRate;
        const std::size_t lanes = take / 8;
        for (std::size_t i = 0; i < lanes; ++i) store_le64(output + produced + 8 * i, state[i]);
        for (std::size_t i = lanes * 8; i < take; ++i) {
            output[produced + i] =
                static_cast<std::uint8_t>(state[lanes] >> (8 * (i - lanes * 8)));
        }
        produced += take;
        if (produced < output_len) keccak_p1600_12(state);
    }
}

}  // namespace

void keccak_p1600_12(std::uint64_t state[25]) noexcept {
    static constexpr unsigned kRho[25] = {
        0,  1,  62, 28, 27, 36, 44, 6,  55, 20, 3,  10, 43,
        25, 39, 41, 45, 15, 21, 8,  18, 2,  61, 56, 14};
    static constexpr unsigned kPi[25] = {
        0, 10, 20, 5,  15, 16, 1,  11, 21, 6,  7,  17, 2,
        12, 22, 23, 8,  18, 3,  13, 14, 24, 9,  19, 4};

    for (unsigned round = 12; round < 24; ++round) {
        std::uint64_t c[5];
        for (unsigned x = 0; x < 5; ++x) {
            c[x] = state[x] ^ state[x + 5] ^ state[x + 10] ^ state[x + 15] ^ state[x + 20];
        }
        std::uint64_t d[5];
        for (unsigned x = 0; x < 5; ++x) {
            d[x] = c[(x + 4) % 5] ^ rotl64(c[(x + 1) % 5], 1);
        }
        for (unsigned x = 0; x < 5; ++x) {
            for (unsigned y = 0; y < 5; ++y) {
                state[x + 5 * y] ^= d[x];
            }
        }

        std::uint64_t b[25];
        for (unsigned i = 0; i < 25; ++i) {
            b[kPi[i]] = rotl64(state[i], kRho[i]);
        }

        for (unsigned y = 0; y < 5; ++y) {
            for (unsigned x = 0; x < 5; ++x) {
                state[x + 5 * y] =
                    b[x + 5 * y] ^
                    ((~b[(x + 1) % 5 + 5 * y]) & b[(x + 2) % 5 + 5 * y]);
            }
        }

        state[0] ^= kRoundConstants[round];
    }
}

void turbo_shake128(const std::uint8_t* input, std::size_t input_len,
                    std::uint8_t domain, std::uint8_t* output,
                    std::size_t output_len) noexcept {
    Sponge sponge;
    sponge.absorb(input, input_len);
    sponge.xor_at_pos(domain);
    sponge.advance_pos();
    sponge.pad80();
    squeeze(sponge.state, output, output_len);
}

void kangaroo_twelve(const std::uint8_t* input, std::size_t input_len,
                     std::uint8_t* output, std::size_t output_len) noexcept {
    Sponge final_sponge;
    Sponge queue;

    // Core's input-splitting expression, including the one-byte zero inserted
    // for right_encode(0) with an empty customization string.
    const std::size_t first_len = input_len < kChunk ? input_len : kChunk;
    final_sponge.absorb(input, first_len);
    const std::uint8_t* cursor = input + first_len;
    std::size_t remaining = input_len - first_len;

    std::size_t block_number = 0;
    std::size_t queue_absorbed_len = 0;

    if (first_len == kChunk && remaining > 0) {
        block_number = 1;
        queue_absorbed_len = 0;
        final_sponge.xor_at_pos(0x03);
        final_sponge.advance_pos();
        if (final_sponge.pos != 0) {
            final_sponge.pos = (final_sponge.pos + 7) & ~static_cast<std::size_t>(7);
        }

        while (remaining > 0) {
            const std::size_t len = remaining < kChunk ? remaining : kChunk;
            queue = Sponge{};
            queue.absorb(cursor, len);
            cursor += len;
            remaining -= len;
            if (len == kChunk) {
                ++block_number;
                queue.xor_at_pos(0x0B);
                queue.pad80();
                std::uint8_t cv[kCapacity];
                queue.copy_state(cv, kCapacity);
                final_sponge.absorb(cv, kCapacity);
            } else {
                queue_absorbed_len = len;
            }
        }

        if (queue_absorbed_len) {
            queue.advance_pos();
            if (++queue_absorbed_len == kChunk) {
                ++block_number;
                queue_absorbed_len = 0;
                queue.xor_at_pos(0x0B);
                queue.pad80();
                std::uint8_t cv[kCapacity];
                queue.copy_state(cv, kCapacity);
                final_sponge.absorb(cv, kCapacity);
            }
        } else {
            queue = Sponge{};
            queue.pos = 1;
            queue_absorbed_len = 1;
        }
    } else if (first_len == kChunk) {
        block_number = 1;
        final_sponge.xor_at_pos(0x03);
        final_sponge.advance_pos();
        if (final_sponge.pos != 0) {
            final_sponge.pos = (final_sponge.pos + 7) & ~static_cast<std::size_t>(7);
        }
        queue = Sponge{};
        queue.pos = 1;
        queue_absorbed_len = 1;
    } else {
        block_number = 0;
        final_sponge.advance_pos();
        if (final_sponge.pos == 0) {
            final_sponge.state[0] ^= 0x07;
        } else {
            final_sponge.xor_at_pos(0x07);
        }
    }

    if (block_number) {
        if (queue_absorbed_len) {
            ++block_number;
            queue.xor_at_pos(0x0B);
            queue.pad80();
            std::uint8_t cv[kCapacity];
            queue.copy_state(cv, kCapacity);
            final_sponge.absorb(cv, kCapacity);
        }

        const std::size_t value = block_number - 1;
        std::uint8_t encbuf[11];
        unsigned enc_len = 0;
        for (std::uint64_t v = value; v; v >>= 8) ++enc_len;
        if (enc_len == 0) enc_len = 1;
        for (unsigned i = 1; i <= enc_len; ++i) {
            encbuf[i - 1] = static_cast<std::uint8_t>(value >> (8 * (enc_len - i)));
        }
        encbuf[enc_len] = static_cast<std::uint8_t>(enc_len);
        encbuf[enc_len + 1] = 0xFF;
        encbuf[enc_len + 2] = 0xFF;
        final_sponge.absorb(encbuf, enc_len + 3);
        final_sponge.xor_at_pos(0x06);
    }

    final_sponge.pad80();
    squeeze(final_sponge.state, output, output_len);
}

}  // namespace glyph::scorer
