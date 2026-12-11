#include "glyph/scorer/random_pool.hpp"

#include <bit>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <new>
#include <thread>

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

#include "glyph/scorer/keccak.hpp"

namespace glyph::scorer {
namespace {

static_assert(std::endian::native == std::endian::little,
              "the bpp9000 pool and random2 are defined on a little-endian host");

inline std::uint64_t load_u64(const std::uint8_t* p) noexcept {
    std::uint64_t v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline void store_u64(std::uint8_t* p, std::uint64_t v) noexcept {
    std::memcpy(p, &v, sizeof(v));
}

}  // namespace

RandomPool::RandomPool(const std::uint8_t seed[32]) {
    std::memcpy(seed_.data(), seed, seed_.size());
    std::uint8_t* bytes = new std::uint8_t[kBytes];
    bytes_ = std::shared_ptr<const std::uint8_t[]>(bytes);

    std::uint64_t state[25] = {};
    std::memcpy(state, seed, 32);
    constexpr std::size_t kBlocks = kBytes / 200;
    static_assert(kBytes % 200 == 0);
    for (std::size_t block = 0; block < kBlocks; ++block) {
        keccak_p1600_12(state);
        std::memcpy(bytes + block * 200, state, 200);
    }
}

RandomPool::RandomPool(const std::uint8_t seed[32],
                       std::shared_ptr<const std::uint8_t[]> bytes)
    : seed_(), bytes_(std::move(bytes)) {
    std::memcpy(seed_.data(), seed, seed_.size());
}

namespace {

std::string seed_hex(const std::uint8_t seed[32]) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(64, '0');
    for (std::size_t i = 0; i < 32; ++i) {
        out[i * 2] = kHex[seed[i] >> 4];
        out[i * 2 + 1] = kHex[seed[i] & 0x0f];
    }
    return out;
}

bool write_pool_file(const std::filesystem::path& path, const std::uint8_t* bytes) {
    const auto temporary = path.string() + "." +
                           std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
                           ".tmp";
    std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
    if (!file) return false;
    file.write(reinterpret_cast<const char*>(bytes), static_cast<std::streamsize>(RandomPool::kBytes));
    file.flush();
    if (!file) {
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        return false;
    }
    file.close();
    std::error_code error;
    std::filesystem::rename(temporary, path, error);
    return !error;
}

std::shared_ptr<const std::uint8_t[]> map_pool_file(const std::filesystem::path& path) {
#if !defined(_WIN32)
    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) return {};
    void* mapping = ::mmap(nullptr, RandomPool::kBytes, PROT_READ, MAP_PRIVATE, fd, 0);
    ::close(fd);
    if (mapping == MAP_FAILED) return {};
    return std::shared_ptr<const std::uint8_t[]>(
        static_cast<const std::uint8_t*>(mapping),
        [](const std::uint8_t* pointer) {
            ::munmap(const_cast<std::uint8_t*>(pointer), RandomPool::kBytes);
        });
#else
    (void)path;
    return {};
#endif
}

std::shared_ptr<const RandomPool> derive_cached(const std::uint8_t seed[32]) {
    const char* configured = std::getenv("GLYPH_SCORER_POOL_CACHE");
    if (configured == nullptr || *configured == '\0') {
        return std::shared_ptr<const RandomPool>(new RandomPool(seed));
    }
    std::filesystem::path directory(configured);
    std::error_code error;
    std::filesystem::create_directories(directory, error);
    const auto path = directory / (seed_hex(seed) + ".pool");
    if (std::filesystem::file_size(path, error) == RandomPool::kBytes && !error) {
        if (auto mapped = map_pool_file(path)) {
            return std::shared_ptr<const RandomPool>(new RandomPool(seed, std::move(mapped)));
        }
    }

    const auto lock = path.string() + ".lock";
    const bool owner = std::filesystem::create_directory(lock, error) && !error;
    if (!owner) {
        // Wait for the owning process to finish; never build seven 512 MiB
        // pools concurrently on a two-core host.
        for (int attempt = 0; attempt < 1200; ++attempt) {
            if (std::filesystem::file_size(path, error) == RandomPool::kBytes && !error) {
                if (auto mapped = map_pool_file(path)) {
                    return std::shared_ptr<const RandomPool>(
                        new RandomPool(seed, std::move(mapped)));
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }

    auto derived = std::shared_ptr<const RandomPool>(new RandomPool(seed));
    if (owner) {
        if (!write_pool_file(path, derived->bytes())) {
            // A cache miss is not fatal; several workers may derive after a
            // short stall, but correctness is unaffected.
        }
        std::filesystem::remove(lock, error);
    }
    return derived;
}

}  // namespace

std::shared_ptr<const RandomPool> RandomPool::derive(const std::uint8_t seed[32]) {
    return derive_cached(seed);
}

void random2(const std::uint8_t seed[32], const RandomPool& pool, std::uint8_t* out,
             std::size_t output_size) noexcept {
    // Core's random2 requires a multiple of 64. The root material, mutation
    // seed array, and control material all satisfy this.
    if (output_size % 64 != 0) return;

    std::uint32_t x[8];
    std::memcpy(x, seed, sizeof(x));
    const std::size_t segments = output_size / 64;
    const std::uint8_t* pool_bytes = pool.bytes();
    for (std::size_t j = 0; j < segments; ++j) {
        for (unsigned i = 0; i < 8; ++i) {
            const std::uint32_t base = (x[i] >> 3) >> 3;
            const unsigned m = x[i] & 63;
            const std::uint64_t u0 = load_u64(pool_bytes + static_cast<std::size_t>(base) * 8);
            const std::uint64_t u1 =
                load_u64(pool_bytes + (static_cast<std::size_t>(base) + 1) * 8);
            std::uint64_t value;
            if (m == 0) {
                value = u0;
            } else {
                value = (u0 >> m) | (u1 << (64 - m));
            }
            store_u64(out + j * 64 + i * 8, value);
            x[i] = x[i] * 1664525U + 1013904223U;
        }
    }
}

}  // namespace glyph::scorer
