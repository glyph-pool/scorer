#include "glyph/scorer/random_pool.hpp"

#include <bit>
#include <cerrno>
#include <cstring>
#include <new>
#include <string>
#include <cstdio>

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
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

#if !defined(_WIN32)
bool make_directories(const std::string& path) {
    std::string current;
    for (std::size_t i = 0; i <= path.size(); ++i) {
        if (i == path.size() || path[i] == '/') {
            if (!current.empty()) {
                if (::mkdir(current.c_str(), 0700) != 0 && errno != EEXIST) return false;
            }
        }
        if (i < path.size()) current.push_back(path[i]);
    }
    return true;
}

bool cached_size_ok(const std::string& path) {
    struct stat info {};
    return ::stat(path.c_str(), &info) == 0 &&
           static_cast<std::uint64_t>(info.st_size) == RandomPool::kBytes;
}

bool write_pool_file(const std::string& path, const std::uint8_t* bytes) {
    const std::string temporary = path + "." + std::to_string(::getpid()) + ".tmp";
    const int fd = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return false;
    std::size_t offset = 0;
    while (offset < RandomPool::kBytes) {
        const ssize_t written =
            ::write(fd, bytes + offset, RandomPool::kBytes - offset);
        if (written <= 0) {
            ::close(fd);
            ::unlink(temporary.c_str());
            return false;
        }
        offset += static_cast<std::size_t>(written);
    }
    ::fsync(fd);
    ::close(fd);
    if (::rename(temporary.c_str(), path.c_str()) != 0) {
        ::unlink(temporary.c_str());
        return false;
    }
    return true;
}

std::shared_ptr<const std::uint8_t[]> map_pool_file(const std::string& path) {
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
}
#endif

std::shared_ptr<const RandomPool> derive_cached(const std::uint8_t seed[32]) {
#if defined(_WIN32)
    return std::shared_ptr<const RandomPool>(new RandomPool(seed));
#else
    const char* configured = std::getenv("GLYPH_SCORER_POOL_CACHE");
    if (configured == nullptr || *configured == '\0') {
        return std::shared_ptr<const RandomPool>(new RandomPool(seed));
    }
    const std::string directory(configured);
    if (!make_directories(directory)) {
        return std::shared_ptr<const RandomPool>(new RandomPool(seed));
    }
    const std::string path = directory + "/" + seed_hex(seed) + ".pool";
    if (cached_size_ok(path)) {
        if (auto mapped = map_pool_file(path)) {
            return std::shared_ptr<const RandomPool>(new RandomPool(seed, std::move(mapped)));
        }
    }

    const std::string lock = path + ".lock";
    const bool owner = ::mkdir(lock.c_str(), 0700) == 0;
    if (!owner) {
        // Wait for the owning process to finish; never build seven 512 MiB
        // pools concurrently on a two-core host.
        for (int attempt = 0; attempt < 1200; ++attempt) {
            if (cached_size_ok(path)) {
                if (auto mapped = map_pool_file(path)) {
                    return std::shared_ptr<const RandomPool>(
                        new RandomPool(seed, std::move(mapped)));
                }
            }
            ::usleep(100'000);
        }
    }

    auto derived = std::shared_ptr<const RandomPool>(new RandomPool(seed));
    if (owner) {
        (void)write_pool_file(path, derived->bytes());
        ::rmdir(lock.c_str());
    }
    return derived;
#endif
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
