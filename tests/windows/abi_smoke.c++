// Windows ABI smoke test for glyph_scorer.dll.
//
// This program deliberately does NOT link against the import library. It
// resolves the DLL by path with the Win32 loader, exactly as the miner's
// bun:ffi path does, and then resolves every public export with
// GetProcAddress. That makes the test verify the shipped artifact, not the
// build tree:
//
//   * the DLL loads from an explicit path with a restricted dependency search
//     (its own directory plus System32) and contains every ABI export;
//   * the PE import table names only Windows DLLs (no cygwin1.dll, msys-*.dll,
//     or ELF .so names);
//   * version, ABI, capabilities, CPU feature mask and backend dispatch agree;
//   * the pinned epoch-243 provider vector scores to the core reference
//     triple through the explicit-context, task-bound and backend-explicit
//     entry points;
//   * a GPU request is rejected with GLYPH_SCORER_ERR_BACKEND_UNAVAILABLE and
//     never produces a score.
//
// Run it on a Windows x86-64 host:
//
//   glyph-scorer-windows-abi.exe C:\path\to\libglyph_scorer.dll
//
// The DLL path may also be supplied in GLYPH_SCORER_DLL. See
// docs/WINDOWS.md for the build and CI commands.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include <windows.h>
#include <shellapi.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "glyph/scorer/glyph_scorer.h"

// The public epoch-243 provider fixture shared with the native test suite.
// It contains task data and identity material only; no scoring code.
#include "../provider_fixture.hpp"

#ifndef LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR
#define LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR 0x00000100
#endif
#ifndef LOAD_LIBRARY_SEARCH_SYSTEM32
#define LOAD_LIBRARY_SEARCH_SYSTEM32 0x00000800
#endif

namespace {

int g_checks = 0;
int g_failures = 0;

void report(const char* file, int line, const std::string& message) {
    ++g_failures;
    std::printf("FAIL %s:%d: %s\n", file, line, message.c_str());
}

void check_true(bool condition, const char* label, const char* file, int line) {
    ++g_checks;
    if (!condition) report(file, line, label);
}

void check_i32(int32_t actual, int32_t expected, const char* label, const char* file,
               int line) {
    ++g_checks;
    if (actual != expected) {
        char buffer[256];
        std::snprintf(buffer, sizeof buffer, "%s: got %d, want %d", label,
                      static_cast<int>(actual), static_cast<int>(expected));
        report(file, line, buffer);
    }
}

void check_u32(std::uint32_t actual, std::uint32_t expected, const char* label,
               const char* file, int line) {
    ++g_checks;
    if (actual != expected) {
        char buffer[256];
        std::snprintf(buffer, sizeof buffer, "%s: got %llu, want %llu", label,
                      static_cast<unsigned long long>(actual),
                      static_cast<unsigned long long>(expected));
        report(file, line, buffer);
    }
}

void check_size(std::size_t actual, std::size_t expected, const char* label,
                const char* file, int line) {
    ++g_checks;
    if (actual != expected) {
        char buffer[256];
        std::snprintf(buffer, sizeof buffer, "%s: got %llu, want %llu", label,
                      static_cast<unsigned long long>(actual),
                      static_cast<unsigned long long>(expected));
        report(file, line, buffer);
    }
}

void check_str(const char* actual, const char* expected, const char* label,
               const char* file, int line) {
    ++g_checks;
    const bool equal = actual != nullptr && expected != nullptr &&
                       std::strcmp(actual, expected) == 0;
    if (!equal) {
        char buffer[512];
        std::snprintf(buffer, sizeof buffer, "%s: got \"%s\", want \"%s\"", label,
                      actual != nullptr ? actual : "<null>",
                      expected != nullptr ? expected : "<null>");
        report(file, line, buffer);
    }
}

void check_bytes(const std::uint8_t* actual, const std::uint8_t* expected,
                 std::size_t length, const char* label, const char* file, int line) {
    ++g_checks;
    if (std::memcmp(actual, expected, length) != 0) {
        std::string message = label;
        message += ": bytes differ\n  got:  ";
        char byte[4];
        for (std::size_t i = 0; i < length; ++i) {
            std::snprintf(byte, sizeof byte, "%02x", actual[i]);
            message += byte;
        }
        message += "\n  want: ";
        for (std::size_t i = 0; i < length; ++i) {
            std::snprintf(byte, sizeof byte, "%02x", expected[i]);
            message += byte;
        }
        report(file, line, message);
    }
}

#define CHECK_TRUE(expr) check_true((expr), #expr, __FILE__, __LINE__)
#define CHECK_I32(actual, expected, label) \
    check_i32((actual), (expected), (label), __FILE__, __LINE__)
#define CHECK_U32(actual, expected, label) \
    check_u32((actual), (expected), (label), __FILE__, __LINE__)
#define CHECK_SIZE(actual, expected, label) \
    check_size((actual), (expected), (label), __FILE__, __LINE__)
#define CHECK_STR(actual, expected, label) \
    check_str((actual), (expected), (label), __FILE__, __LINE__)
#define CHECK_BYTES(actual, expected, length, label) \
    check_bytes((actual), (expected), (length), (label), __FILE__, __LINE__)

std::string narrow(const wchar_t* text) {
    if (text == nullptr) return {};
    const int length =
        WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (length <= 0) return {};
    std::string out(static_cast<std::size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), length, nullptr, nullptr);
    if (!out.empty() && out.back() == '\0') out.pop_back();
    return out;
}

std::wstring absolute_path(const std::wstring& path) {
    const DWORD required = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
    if (required == 0) return path;
    std::wstring out(required, L'\0');
    const DWORD written = GetFullPathNameW(path.c_str(), required, out.data(), nullptr);
    if (written == 0 || written >= required) return path;
    out.resize(written);
    return out;
}

void print_win32_error(const char* what, DWORD code) {
    wchar_t* buffer = nullptr;
    const DWORD length = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
            FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, code, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<LPWSTR>(&buffer), 0, nullptr);
    std::string message = length != 0 && buffer != nullptr ? narrow(buffer) : "";
    if (buffer != nullptr) LocalFree(buffer);
    while (!message.empty() &&
           (message.back() == '\n' || message.back() == '\r' || message.back() == ' ')) {
        message.pop_back();
    }
    std::printf("%s failed (Win32 error %lu): %s\n", what,
                static_cast<unsigned long>(code),
                message.empty() ? "<no system message>" : message.c_str());
}

std::string lower_ascii(std::string text) {
    for (char& c : text) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return text;
}

struct ImportTable {
    std::vector<std::string> dlls;
    std::string error;
};

// Reads the loaded image's regular and delay-load import directories. This
// inspects the PE that the loader actually mapped, so it cannot disagree with
// the DLL that runs.
ImportTable read_import_table(HMODULE module) {
    ImportTable table;
    const auto* base = reinterpret_cast<const std::uint8_t*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
        table.error = "missing MZ header";
        return table;
    }
    const LONG e_lfanew = dos->e_lfanew;
    if (e_lfanew <= 0 || e_lfanew > 0x01000000) {
        table.error = "invalid e_lfanew";
        return table;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) {
        table.error = "missing PE signature";
        return table;
    }
    if (nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        table.error = "not a PE32+ (x86-64) image";
        return table;
    }

    const auto add_name = [&](std::uintptr_t rva) -> bool {
        const char* text = reinterpret_cast<const char*>(base + rva);
        std::size_t length = 0;
        while (length < 260 && text[length] != '\0') ++length;
        if (length == 0 || length == 260) {
            table.error = "invalid imported DLL name";
            return false;
        }
        std::string name(text, length);
        for (const std::string& existing : table.dlls) {
            if (existing == name) return true;
        }
        table.dlls.push_back(std::move(name));
        return true;
    };

    const IMAGE_DATA_DIRECTORY* const directories = nt->OptionalHeader.DataDirectory;
    const IMAGE_DATA_DIRECTORY& imports = directories[IMAGE_DIRECTORY_ENTRY_IMPORT];
    // An image with no import directory has no external dependency, which
    // trivially satisfies the POSIX check; only inspect it when present.
    if (imports.VirtualAddress != 0 && imports.Size != 0) {
        const auto* descriptor = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(
            base + imports.VirtualAddress);
        for (std::size_t i = 0; descriptor[i].Name != 0; ++i) {
            if (i >= 512) {
                table.error = "too many import descriptors";
                return table;
            }
            if (!add_name(descriptor[i].Name)) return table;
        }
    }

    const IMAGE_DATA_DIRECTORY& delayed =
        directories[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT];
    if (delayed.VirtualAddress != 0 &&
        delayed.Size >= sizeof(IMAGE_DELAYLOAD_DESCRIPTOR)) {
        const auto* loaded = reinterpret_cast<const IMAGE_DELAYLOAD_DESCRIPTOR*>(
            base + delayed.VirtualAddress);
        for (std::size_t i = 0; loaded[i].DllNameRVA != 0; ++i) {
            if (i >= 512) {
                table.error = "too many delay-load descriptors";
                return table;
            }
            std::uintptr_t name_rva = loaded[i].DllNameRVA;
            if ((loaded[i].Attributes.AllAttributes & 1U) == 0) {
                const auto image_base =
                    static_cast<std::uintptr_t>(nt->OptionalHeader.ImageBase);
                if (name_rva < image_base) {
                    table.error = "invalid delay-load DLL name VA";
                    return table;
                }
                name_rva -= image_base;
            }
            if (!add_name(name_rva)) return table;
        }
    }
    return table;
}

bool is_posix_only_import(const std::string& name) {
    const std::string lower = lower_ascii(name);
    if (lower.ends_with(".so")) return true;
    if (lower == "cygwin1.dll" || lower.starts_with("cygwin")) return true;
    if (lower == "msys-2.0.dll" || lower == "msys-1.0.dll") return true;
    if (lower.starts_with("msys-")) return true;
    return false;
}

// All public C ABI entry points, resolved by name. The types come from the
// public header (decltype is unevaluated) so a prototype change breaks this
// translation unit instead of drifting silently.
struct Api {
    decltype(&glyph_scorer_abi_version) abi_version = nullptr;
    decltype(&glyph_scorer_version) version = nullptr;
    decltype(&glyph_scorer_cpu_backend) cpu_backend = nullptr;
    decltype(&glyph_scorer_cpu_feature_mask) cpu_feature_mask = nullptr;
    decltype(&glyph_scorer_capabilities) capabilities = nullptr;
    decltype(&glyph_scorer_select_backend) select_backend = nullptr;
    decltype(&glyph_scorer_strerror) strerror = nullptr;
    decltype(&glyph_scorer_is_good_score) is_good_score = nullptr;
    decltype(&glyph_scorer_clears_floor) clears_floor = nullptr;
    decltype(&glyph_scorer_improves_parent) improves_parent = nullptr;
    decltype(&glyph_scorer_init) init = nullptr;
    decltype(&glyph_scorer_shutdown) shutdown = nullptr;
    decltype(&glyph_scorer_context_create) context_create = nullptr;
    decltype(&glyph_scorer_context_destroy) context_destroy = nullptr;
    decltype(&glyph_score) score = nullptr;
    decltype(&glyph_score_context) score_context = nullptr;
    decltype(&glyph_score_backend) score_backend = nullptr;
    decltype(&glyph_score_with_parent) score_with_parent = nullptr;
    decltype(&glyph_score_task) score_task = nullptr;
    decltype(&glyph_score_task_with_parent) score_task_with_parent = nullptr;
    decltype(&glyph_task_hash) task_hash = nullptr;
    decltype(&glyph_scorer_derive_root) derive_root = nullptr;
    decltype(&glyph_scorer_validate_ann) validate_ann = nullptr;
    decltype(&glyph_scorer_validate_nonce) validate_nonce = nullptr;
};

template <typename Function>
void resolve_export(HMODULE module, const char* name, Function& slot,
                    std::vector<std::string>& missing) {
    static_assert(sizeof(Function) == sizeof(FARPROC),
                  "function pointers must match FARPROC size");
    const FARPROC proc = GetProcAddress(module, name);
    if (proc == nullptr) {
        missing.emplace_back(name);
        return;
    }
    std::memcpy(&slot, &proc, sizeof slot);
}

bool resolve_api(HMODULE module, Api& api) {
    std::vector<std::string> missing;
    resolve_export(module, "glyph_scorer_abi_version", api.abi_version, missing);
    resolve_export(module, "glyph_scorer_version", api.version, missing);
    resolve_export(module, "glyph_scorer_cpu_backend", api.cpu_backend, missing);
    resolve_export(module, "glyph_scorer_cpu_feature_mask", api.cpu_feature_mask,
                   missing);
    resolve_export(module, "glyph_scorer_capabilities", api.capabilities, missing);
    resolve_export(module, "glyph_scorer_select_backend", api.select_backend, missing);
    resolve_export(module, "glyph_scorer_strerror", api.strerror, missing);
    resolve_export(module, "glyph_scorer_is_good_score", api.is_good_score, missing);
    resolve_export(module, "glyph_scorer_clears_floor", api.clears_floor, missing);
    resolve_export(module, "glyph_scorer_improves_parent", api.improves_parent, missing);
    resolve_export(module, "glyph_scorer_init", api.init, missing);
    resolve_export(module, "glyph_scorer_shutdown", api.shutdown, missing);
    resolve_export(module, "glyph_scorer_context_create", api.context_create, missing);
    resolve_export(module, "glyph_scorer_context_destroy", api.context_destroy, missing);
    resolve_export(module, "glyph_score", api.score, missing);
    resolve_export(module, "glyph_score_context", api.score_context, missing);
    resolve_export(module, "glyph_score_backend", api.score_backend, missing);
    resolve_export(module, "glyph_score_with_parent", api.score_with_parent, missing);
    resolve_export(module, "glyph_score_task", api.score_task, missing);
    resolve_export(module, "glyph_score_task_with_parent", api.score_task_with_parent,
                   missing);
    resolve_export(module, "glyph_task_hash", api.task_hash, missing);
    resolve_export(module, "glyph_scorer_derive_root", api.derive_root, missing);
    resolve_export(module, "glyph_scorer_validate_ann", api.validate_ann, missing);
    resolve_export(module, "glyph_scorer_validate_nonce", api.validate_nonce, missing);

    if (missing.empty()) return true;
    for (const std::string& name : missing) {
        std::printf("FAIL missing export: %s\n", name.c_str());
    }
    ++g_failures;
    return false;
}

std::string error_text(const char* error) {
    return error != nullptr ? std::string(error) : std::string("<null>");
}

std::vector<std::uint8_t> fixture_targets() {
    std::vector<std::uint8_t> targets;
    targets.reserve(glyph::scorer::fixtures::kProviderTargets.size());
    for (const char c : glyph::scorer::fixtures::kProviderTargets) {
        targets.push_back(static_cast<std::uint8_t>(c == '1' ? 1 : 0));
    }
    return targets;
}

bool version_string_is_well_formed(const char* version) {
    constexpr std::string_view kPrefix = "glyph-scorer ";
    if (version == nullptr) return false;
    const std::string_view text(version);
    if (!text.starts_with(kPrefix)) return false;
    const std::size_t plus = text.find("+g", kPrefix.size());
    if (plus == std::string_view::npos) return false;
    const std::string_view semver = text.substr(kPrefix.size(), plus - kPrefix.size());
    if (semver.empty()) return false;
    std::size_t digits = 0;
    for (const char c : semver) {
        if (c >= '0' && c <= '9') {
            ++digits;
        } else if (c != '.' && c != '-') {
            return false;
        }
    }
    if (digits == 0) return false;
    const std::string_view sha = text.substr(plus + 2);
    if (sha.size() != 12) return false;
    for (const char c : sha) {
        const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                         (c >= 'A' && c <= 'F');
        if (!hex) return false;
    }
    return true;
}

std::uint32_t bit_for_backend(const char* backend) {
    if (std::strcmp(backend, "avx512") == 0) return 4;
    if (std::strcmp(backend, "avx2") == 0) return 2;
    if (std::strcmp(backend, "scalar") == 0) return 1;
    return 0;
}

void check_backend_report(const Api& api) {
    const char* backend = api.cpu_backend();
    CHECK_TRUE(backend != nullptr);
    if (backend == nullptr) return;
    const std::uint32_t selected_bit = bit_for_backend(backend);
    CHECK_TRUE(selected_bit != 0);

    const std::uint32_t mask = api.cpu_feature_mask();
    std::printf("cpu backend: %s\n", backend);
    std::printf("cpu feature mask: 0x%llx\n",
                static_cast<unsigned long long>(mask));
    CHECK_TRUE((mask & 1U) != 0);
    CHECK_TRUE((mask & ~7U) == 0);
    CHECK_TRUE((mask & selected_bit) != 0);

    const char* forced = std::getenv("GLYPH_SCORER_FORCE_BACKEND");
    if (forced != nullptr) {
        const std::uint32_t forced_bit = bit_for_backend(forced);
        if (forced_bit != 0) {
            if ((mask & forced_bit) != 0) {
                CHECK_STR(backend, forced, "forced backend must be selected");
            } else {
                // core_bridge falls back to scalar when the forced path is not
                // available on this CPU.
                CHECK_STR(backend, "scalar", "unavailable forced backend falls back");
            }
        }
    } else {
        // Automatic dispatch must select the best compiled path the CPU has.
        const char* expected = (mask & 4U) != 0   ? "avx512"
                               : (mask & 2U) != 0 ? "avx2"
                                                  : "scalar";
        CHECK_STR(backend, expected, "automatic dispatch selects best path");
    }
}

void check_device_selection(const Api& api) {
    char error[512] = {};
    std::uint32_t selected = 0xffffffffU;

    CHECK_I32(api.select_backend(GLYPH_SCORER_BACKEND_CPU, &selected, error,
                                 sizeof error),
              GLYPH_SCORER_OK, "select CPU");
    CHECK_U32(selected, GLYPH_SCORER_BACKEND_CPU, "selected CPU mask");
    CHECK_TRUE(error[0] == '\0');

    selected = 0xffffffffU;
    error[0] = '\0';
    CHECK_I32(api.select_backend(GLYPH_SCORER_BACKEND_GPU, &selected, error,
                                 sizeof error),
              GLYPH_SCORER_ERR_BACKEND_UNAVAILABLE, "select GPU is unavailable");
    CHECK_U32(selected, 0U, "GPU rejection must not select a backend");
    CHECK_TRUE(error[0] != '\0');

    selected = 0xffffffffU;
    error[0] = '\0';
    CHECK_I32(api.select_backend(GLYPH_SCORER_BACKEND_CPU | GLYPH_SCORER_BACKEND_GPU,
                                 &selected, error, sizeof error),
              GLYPH_SCORER_ERR_BACKEND_UNAVAILABLE, "select CPU|GPU is unavailable");
    CHECK_U32(selected, 0U, "CPU|GPU rejection must not select a backend");

    selected = 0xffffffffU;
    CHECK_I32(api.select_backend(0, &selected, error, sizeof error),
              GLYPH_SCORER_ERR_ARGUMENT, "empty backend mask is invalid");
    CHECK_I32(api.select_backend(GLYPH_SCORER_BACKEND_CPU, nullptr, error,
                                 sizeof error),
              GLYPH_SCORER_ERR_ARGUMENT, "null out_selected is invalid");

    std::printf("capabilities: 0x%llx\n",
                static_cast<unsigned long long>(api.capabilities()));
}

// Derives the root ANN and scores the pinned provider vector through an
// explicit context. The context is destroyed before the active context is
// created so only one 512 MiB pool is resident at a time.
bool score_fixed_vector_via_context(
    const Api& api, const std::vector<std::uint8_t>& targets,
    std::array<std::uint8_t, GLYPH_SCORER_ANN_BYTES>& root,
    const std::array<std::uint8_t, 32>& nonce) {
    char error[512] = {};
    glyph_scorer_context* context = nullptr;
    const int32_t created = api.context_create(
        glyph::scorer::fixtures::kProviderSpectrumDigest.data(),
        glyph::scorer::fixtures::kProviderSpectrumDigest.size(), &context, error,
        sizeof error);
    CHECK_I32(created, GLYPH_SCORER_OK, "context_create");
    CHECK_TRUE(context != nullptr);
    if (created != GLYPH_SCORER_OK || context == nullptr) {
        std::printf("context_create error: %s\n", error_text(error).c_str());
        return false;
    }

    CHECK_I32(api.derive_root(context,
                              glyph::scorer::fixtures::kProviderPublicKey.data(),
                              root.data(), root.size(), error, sizeof error),
              GLYPH_SCORER_OK, "derive_root");
    CHECK_I32(api.validate_ann(root.data(), root.size(), error, sizeof error),
              GLYPH_SCORER_OK, "derived root ANN is canonical");

    std::uint32_t score = 0xdeadbeefU;
    std::uint32_t shift = 0xdeadbeefU;
    std::uint32_t ranking = 0xdeadbeefU;
    const int32_t scored = api.score_context(
        context, targets.data(), targets.size(), 6, root.data(), root.size(), 0,
        glyph::scorer::fixtures::kProviderPublicKey.data(), nonce.data(),
        glyph::scorer::fixtures::kProviderAnchorDigest.data(),
        GLYPH_SCORER_SOLUTION_THRESHOLD, &score, &shift, &ranking, error,
        sizeof error);
    CHECK_I32(scored, GLYPH_SCORER_OK, "score_context");
    if (scored == GLYPH_SCORER_OK) {
        CHECK_U32(score, glyph::scorer::fixtures::kProviderScore, "context score");
        CHECK_U32(shift, glyph::scorer::fixtures::kProviderShift, "context shift");
        CHECK_U32(ranking, glyph::scorer::fixtures::kProviderRankingKey,
                  "context ranking key");
    } else {
        std::printf("score_context error: %s\n", error_text(error).c_str());
    }

    api.context_destroy(context);
    return scored == GLYPH_SCORER_OK;
}

void check_fixed_vector_active(const Api& api,
                               const std::vector<std::uint8_t>& targets,
                               const std::array<std::uint8_t, GLYPH_SCORER_ANN_BYTES>& root,
                               const std::array<std::uint8_t, 32>& nonce) {
    char error[512] = {};
    const std::uint8_t* const expected_hash =
        glyph::scorer::fixtures::kProviderTaskHash.data();
    std::array<std::uint8_t, 32> compiled_hash{};
    const int32_t hashed = api.task_hash(
        "epoch-243", 9, 243, glyph::scorer::fixtures::kProviderSpectrumDigest.data(),
        glyph::scorer::fixtures::kProviderAnchorDigest.data(), 6, 255, targets.data(),
        targets.size(), compiled_hash.data(), error, sizeof error);
    CHECK_I32(hashed, GLYPH_SCORER_OK, "task_hash");
    if (hashed == GLYPH_SCORER_OK) {
        CHECK_BYTES(compiled_hash.data(), expected_hash, 32, "task hash");
    }

    std::uint32_t changes = 0;
    std::uint32_t budget = 0;
    CHECK_I32(api.validate_nonce(nonce.data(), nonce.size(), 1, 255, &changes, &budget,
                                 error, sizeof error),
              GLYPH_SCORER_OK, "validate_nonce");
    CHECK_U32(changes, 1U, "nonce changes per step");
    CHECK_U32(budget, 0U, "nonce mutation budget");

    std::uint32_t score = 0xdeadbeefU;
    std::uint32_t shift = 0xdeadbeefU;
    std::uint32_t ranking = 0xdeadbeefU;
    std::uint32_t parent_error = 0xdeadbeefU;
    std::uint32_t parent_shift = 0xdeadbeefU;

    error[0] = '\0';
    const int32_t initialized = api.init(
        glyph::scorer::fixtures::kProviderSpectrumDigest.data(),
        glyph::scorer::fixtures::kProviderSpectrumDigest.size(), error, sizeof error);
    CHECK_I32(initialized, GLYPH_SCORER_OK, "glyph_scorer_init");
    if (initialized != GLYPH_SCORER_OK) {
        std::printf("glyph_scorer_init error: %s\n",
                    error_text(error).c_str());
    }

    const int32_t task_scored = api.score_task_with_parent(
        "epoch-243", 9, 243, expected_hash, targets.data(), targets.size(), 6, 255,
        root.data(), root.size(), 0, glyph::scorer::fixtures::kProviderPublicKey.data(),
        nonce.data(), glyph::scorer::fixtures::kProviderAnchorDigest.data(),
        GLYPH_SCORER_SOLUTION_THRESHOLD, &score, &shift, &ranking, &parent_error,
        &parent_shift, error, sizeof error);
    CHECK_I32(task_scored, GLYPH_SCORER_OK, "score_task_with_parent");
    if (task_scored == GLYPH_SCORER_OK) {
        CHECK_U32(score, glyph::scorer::fixtures::kProviderScore, "task score");
        CHECK_U32(shift, glyph::scorer::fixtures::kProviderShift, "task shift");
        CHECK_U32(ranking, glyph::scorer::fixtures::kProviderRankingKey,
                  "task ranking key");
        // examples/ffi/fixture.json pins the parent rating from the same core
        // reference; provider_fixture.hpp does not carry these two values.
        CHECK_U32(parent_error, 5884U, "task parent_error");
        CHECK_U32(parent_shift, 0U, "task parent_shift");
        CHECK_I32(api.is_good_score(score, GLYPH_SCORER_SOLUTION_THRESHOLD), 0,
                  "5690 is above the 4350 provider threshold");
        CHECK_I32(api.improves_parent(score, shift, parent_error, parent_shift), 1,
                  "child must improve on the parent");
        std::printf(
            "fixed vector: score=%u shift=%u ranking_key=0x%08x "
            "parent_error=%u parent_shift=%u\n",
            static_cast<unsigned>(score), static_cast<unsigned>(shift),
            static_cast<unsigned>(ranking), static_cast<unsigned>(parent_error),
            static_cast<unsigned>(parent_shift));
    } else {
        std::printf("score_task_with_parent error: %s\n",
                    error_text(error).c_str());
    }

    // The exact integration primitive the miner uses: score the child from its
    // parent ANN and return the parent rating on the same frames.
    score = 0xdeadbeefU;
    shift = 0xdeadbeefU;
    ranking = 0xdeadbeefU;
    parent_error = 0xdeadbeefU;
    parent_shift = 0xdeadbeefU;
    const int32_t walk_scored = api.score_with_parent(
        targets.data(), targets.size(), 6, root.data(), root.size(), 0,
        glyph::scorer::fixtures::kProviderPublicKey.data(), nonce.data(),
        glyph::scorer::fixtures::kProviderAnchorDigest.data(),
        GLYPH_SCORER_SOLUTION_THRESHOLD, &score, &shift, &ranking, &parent_error,
        &parent_shift, error, sizeof error);
    CHECK_I32(walk_scored, GLYPH_SCORER_OK, "score_with_parent");
    if (walk_scored == GLYPH_SCORER_OK) {
        CHECK_U32(score, glyph::scorer::fixtures::kProviderScore,
                  "walk score");
        CHECK_U32(shift, glyph::scorer::fixtures::kProviderShift,
                  "walk shift");
        CHECK_U32(ranking, glyph::scorer::fixtures::kProviderRankingKey,
                  "walk ranking key");
        CHECK_U32(parent_error, 5884U, "walk parent_error");
        CHECK_U32(parent_shift, 0U, "walk parent_shift");
    } else {
        std::printf("score_with_parent error: %s\n",
                    error_text(error).c_str());
    }

    // Fail closed on a mismatched expected hash: never walk, never write a score.
    std::array<std::uint8_t, 32> wrong_hash{};
    std::memcpy(wrong_hash.data(), expected_hash, wrong_hash.size());
    wrong_hash[0] ^= 0x01U;
    score = 0xdeadbeefU;
    shift = 0xdeadbeefU;
    ranking = 0xdeadbeefU;
    parent_error = 0xdeadbeefU;
    parent_shift = 0xdeadbeefU;
    const int32_t mismatch = api.score_task_with_parent(
        "epoch-243", 9, 243, wrong_hash.data(), targets.data(), targets.size(), 6, 255,
        root.data(), root.size(), 0, glyph::scorer::fixtures::kProviderPublicKey.data(),
        nonce.data(), glyph::scorer::fixtures::kProviderAnchorDigest.data(),
        GLYPH_SCORER_SOLUTION_THRESHOLD, &score, &shift, &ranking, &parent_error,
        &parent_shift, error, sizeof error);
    CHECK_I32(mismatch, GLYPH_SCORER_ERR_TASK_HASH, "wrong task hash is rejected");
    CHECK_U32(score, 0U, "rejected hash must not write a score");
    CHECK_U32(shift, 0U, "rejected hash must not write a shift");
    CHECK_U32(ranking, 0U, "rejected hash must not write a ranking key");
    CHECK_U32(parent_error, 0U, "rejected hash must not write a parent error");
    CHECK_U32(parent_shift, 0U, "rejected hash must not write a parent shift");

    // Backend-explicit CPU scoring uses the same active context and must match.
    score = 0xdeadbeefU;
    shift = 0xdeadbeefU;
    ranking = 0xdeadbeefU;
    const int32_t cpu_scored = api.score_backend(
        GLYPH_SCORER_BACKEND_CPU, targets.data(), targets.size(), 6, root.data(),
        root.size(), 0, glyph::scorer::fixtures::kProviderPublicKey.data(), nonce.data(),
        glyph::scorer::fixtures::kProviderAnchorDigest.data(),
        GLYPH_SCORER_SOLUTION_THRESHOLD, &score, &shift, &ranking, error,
        sizeof error);
    CHECK_I32(cpu_scored, GLYPH_SCORER_OK, "score_backend(CPU)");
    if (cpu_scored == GLYPH_SCORER_OK) {
        CHECK_U32(score, glyph::scorer::fixtures::kProviderScore, "CPU backend score");
        CHECK_U32(shift, glyph::scorer::fixtures::kProviderShift, "CPU backend shift");
        CHECK_U32(ranking, glyph::scorer::fixtures::kProviderRankingKey,
                  "CPU backend ranking key");
    } else {
        std::printf("score_backend(CPU) error: %s\n",
                    error_text(error).c_str());
    }

    // An unavailable GPU request is a hard error: no silent substitution and no
    // partially written result.
    score = 0xdeadbeefU;
    shift = 0xdeadbeefU;
    ranking = 0xdeadbeefU;
    error[0] = '\0';
    const int32_t gpu_scored = api.score_backend(
        GLYPH_SCORER_BACKEND_GPU, targets.data(), targets.size(), 6, root.data(),
        root.size(), 0, glyph::scorer::fixtures::kProviderPublicKey.data(), nonce.data(),
        glyph::scorer::fixtures::kProviderAnchorDigest.data(),
        GLYPH_SCORER_SOLUTION_THRESHOLD, &score, &shift, &ranking, error,
        sizeof error);
    CHECK_I32(gpu_scored, GLYPH_SCORER_ERR_BACKEND_UNAVAILABLE,
              "score_backend(GPU) is rejected");
    CHECK_U32(score, 0U, "GPU rejection must not write a score");
    CHECK_U32(shift, 0U, "GPU rejection must not write a shift");
    CHECK_U32(ranking, 0U, "GPU rejection must not write a ranking key");
    CHECK_TRUE(error[0] != '\0');

    const char* text = api.strerror(GLYPH_SCORER_ERR_BACKEND_UNAVAILABLE);
    CHECK_TRUE(text != nullptr && std::strstr(text, "unavailable") != nullptr);

    // Acceptance helpers are part of the ABI surface; check their boundaries.
    CHECK_I32(api.is_good_score(GLYPH_SCORER_SOLUTION_THRESHOLD,
                                GLYPH_SCORER_SOLUTION_THRESHOLD),
              1, "score equal to threshold is good");
    CHECK_I32(api.is_good_score(GLYPH_SCORER_SOLUTION_THRESHOLD + 1,
                                GLYPH_SCORER_SOLUTION_THRESHOLD),
              0, "score above threshold is not good");
    CHECK_I32(api.clears_floor(GLYPH_SCORER_SOLUTION_THRESHOLD + 1, 0,
                               GLYPH_SCORER_SOLUTION_THRESHOLD),
              0, "frame 0 above threshold does not clear the floor");
    CHECK_I32(api.clears_floor(GLYPH_SCORER_SOLUTION_THRESHOLD + 1, 1,
                               GLYPH_SCORER_SOLUTION_THRESHOLD),
              1, "any advanced frame clears the floor");
    CHECK_I32(api.clears_floor(0, 0, GLYPH_SCORER_SOLUTION_THRESHOLD), 1,
              "error-free frame 0 clears the floor");
    CHECK_I32(api.improves_parent(5690, 0, 5884, 0), 1, "5690/0 beats 5884/0");
    CHECK_I32(api.improves_parent(5884, 0, 5884, 0), 0, "equal ratings do not improve");

    api.shutdown();
}

}  // namespace

int main() {
    std::printf("glyph-scorer Windows ABI smoke test\n");

    // Read the command line as UTF-16 so a non-ASCII install path is not
    // mangled by the ANSI argv conversion.
    std::wstring dll_path;
    int wide_argc = 0;
    LPWSTR* wide_argv = CommandLineToArgvW(GetCommandLineW(), &wide_argc);
    if (wide_argv != nullptr) {
        if (wide_argc >= 2 && wide_argv[1] != nullptr) dll_path = wide_argv[1];
        LocalFree(wide_argv);
    }
    if (dll_path.empty()) {
        wchar_t buffer[32768];
        const DWORD length =
            GetEnvironmentVariableW(L"GLYPH_SCORER_DLL", buffer, 32768);
        if (length > 0 && length < 32768) dll_path.assign(buffer, length);
    }
    if (dll_path.empty()) {
        std::printf(
            "usage: glyph-scorer-windows-abi <path-to-libglyph_scorer.dll>\n"
            "   or: set GLYPH_SCORER_DLL=<path-to-libglyph_scorer.dll>\n");
        return 2;
    }
    dll_path = absolute_path(dll_path);
    std::printf("module: %s\n", narrow(dll_path.c_str()).c_str());

    // Restricted search: the DLL's own directory and System32 only. PATH and
    // the current directory are intentionally excluded so a stray POSIX shim or
    // a developer-tool DLL cannot satisfy a dependency by accident.
    HMODULE module = LoadLibraryExW(
        dll_path.c_str(), nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (module == nullptr) {
        print_win32_error("LoadLibraryExW", GetLastError());
        std::printf(
            "hint: place any MinGW runtime DLLs imported by the scorer "
            "(for example libstdc++-6.dll and libgcc_s_seh-1.dll) next to it, "
            "or link the DLL statically.\n");
        return 1;
    }

    wchar_t loaded_name[32768];
    if (GetModuleFileNameW(module, loaded_name, 32768) != 0) {
        std::printf("loaded: %s\n", narrow(loaded_name).c_str());
    }

    bool ok = true;

    const ImportTable imports = read_import_table(module);
    if (!imports.error.empty()) {
        ++g_failures;
        std::printf("FAIL PE import table: %s\n", imports.error.c_str());
        ok = false;
    }
    std::printf("imports:");
    if (imports.dlls.empty()) std::printf(" <none>");
    std::vector<std::string> import_violations;
    for (const std::string& name : imports.dlls) {
        std::printf(" %s", name.c_str());
        const std::string lower = lower_ascii(name);
        if (is_posix_only_import(name)) {
            import_violations.push_back("POSIX-only dependency: " + name);
        }
        if (!lower.ends_with(".dll")) {
            import_violations.push_back("import is not a Windows DLL: " + name);
        }
        if (lower == "libstdc++-6.dll" || lower == "libgcc_s_seh-1.dll" ||
            lower == "libwinpthread-1.dll") {
            std::printf(" (MinGW runtime; must ship beside the scorer)");
        }
    }
    std::printf("\n");
    for (const std::string& violation : import_violations) {
        ++g_failures;
        std::printf("FAIL %s\n", violation.c_str());
        ok = false;
    }

    Api api;
    if (!resolve_api(module, api)) {
        FreeLibrary(module);
        std::printf("FAIL (missing exports)\n");
        return 1;
    }

    // ABI identity.
    const std::uint32_t abi = api.abi_version();
    std::printf("abi: %u\n", static_cast<unsigned>(abi));
    CHECK_U32(abi, GLYPH_SCORER_ABI_VERSION, "ABI version");

    const char* version = api.version();
    std::printf("version: %s\n", version != nullptr ? version : "<null>");
    CHECK_TRUE(version != nullptr);
    CHECK_TRUE(version_string_is_well_formed(version));

    // Device capabilities: CPU only in this release.
    const std::uint32_t capabilities = api.capabilities();
    CHECK_U32(capabilities, GLYPH_SCORER_BACKEND_CPU, "capabilities are CPU-only");

    check_backend_report(api);
    check_device_selection(api);

    // Scoring before init must fail closed instead of touching a null context.
    char error[512] = {};
    std::uint32_t score = 0xdeadbeefU;
    std::uint32_t shift = 0xdeadbeefU;
    std::uint32_t ranking = 0xdeadbeefU;
    CHECK_I32(api.score_backend(GLYPH_SCORER_BACKEND_CPU, nullptr, 0, 0, nullptr, 0, 0,
                                nullptr, nullptr, nullptr, 0, &score, &shift, &ranking,
                                error, sizeof error),
              GLYPH_SCORER_ERR_NO_CONTEXT, "scoring without a context is rejected");

    const std::vector<std::uint8_t> targets = fixture_targets();
    CHECK_SIZE(targets.size(), static_cast<std::size_t>(GLYPH_SCORER_WINDOW_WIDTH) + 6,
               "fixture targets length");

    std::array<std::uint8_t, 32> nonce{};
    nonce[0] = 1;
    nonce[1] = 0x21;

    std::array<std::uint8_t, GLYPH_SCORER_ANN_BYTES> root{};
    const DWORD start = GetTickCount();
    const bool root_ready = score_fixed_vector_via_context(api, targets, root, nonce);
    if (!root_ready) {
        ok = false;
    } else {
        check_fixed_vector_active(api, targets, root, nonce);
    }
    const DWORD elapsed = GetTickCount() - start;
    std::printf("scoring wall time: %lu ms\n", static_cast<unsigned long>(elapsed));

    FreeLibrary(module);

    std::printf("%s: %d checks, %d failures\n", g_failures == 0 ? "PASS" : "FAIL",
                g_checks, g_failures);
    return g_failures == 0 && ok ? 0 : 1;
}
