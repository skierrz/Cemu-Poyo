// SPDX-License-Identifier: MPL-2.0 OR GPL-3.0-or-later
#pragma once

// Dual-mode fuzz driver for Cemu-Poyo standalone ASan/UBSan fuzz targets.
//
// - When compiled with -DFOURGLORY_LIBFUZZER (e.g. Clang Linux/Windows
//   -fsanitize=fuzzer,address,undefined), libFuzzer supplies main() and invokes
//   LLVMFuzzerTestOneInput directly.
// - Otherwise (default standalone Windows/MSVC/MinGW/CI mode), this header
//   supplies main() which replays all seed files, boundary truncations, single-
//   byte/empty edge cases, and a fast deterministic 50,000-mutation seeded
//   havoc/splice fuzzer (<5s under ASan+UBSan).

#ifndef FOURGLORY_LIBFUZZER

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size);

namespace fourglory_fuzz {

inline constexpr size_t kMaxSeedFileBytes = 256u * 1024u;
inline constexpr size_t kMaxMutatedBytes = 16u * 1024u;
inline constexpr uint64_t kDefaultMutations = 50000ull;
inline constexpr uint64_t kDefaultSeed = 0x474C4F525946555Aull; // "GLORYFUZ"

struct XorShift64 {
    uint64_t state = kDefaultSeed;

    explicit XorShift64(uint64_t s) noexcept : state(s != 0ull ? s : kDefaultSeed) {}

    uint64_t next() noexcept {
        uint64_t x = state;
        x ^= x >> 12u;
        x ^= x << 25u;
        x ^= x >> 27u;
        state = x;
        return x * 0x2545F4914F6CDD1Dull;
    }

    size_t uniform(size_t n) noexcept {
        return (n <= 1u) ? 0u : static_cast<size_t>(next() % n);
    }

    uint8_t next_byte() noexcept {
        return static_cast<uint8_t>(next() & 0xFFu);
    }
};

inline bool read_seed_file(const std::filesystem::path& path, std::vector<uint8_t>& out) {
    out.clear();
    std::error_code ec;
    const uint64_t sz = std::filesystem::file_size(path, ec);
    if (ec || sz > kMaxSeedFileBytes) {
        return false;
    }
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) {
        return false;
    }
    out.resize(static_cast<size_t>(sz));
    if (sz > 0u) {
        f.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(sz));
        out.resize(static_cast<size_t>(f.gcount()));
    }
    return !f.bad();
}

inline void collect_seed_paths(const std::filesystem::path& p, std::vector<std::filesystem::path>& out) {
    std::error_code ec;
    if (std::filesystem::is_regular_file(p, ec)) {
        out.push_back(p);
        return;
    }
    if (!std::filesystem::is_directory(p, ec)) {
        return;
    }
    for (const auto& entry : std::filesystem::recursive_directory_iterator(p, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;
        const std::string name = entry.path().filename().string();
        if (name == ".gitkeep" || name == "README.md") continue;
        out.push_back(entry.path());
    }
}

inline void mutate_buffer(std::vector<uint8_t>& buf,
                          const std::vector<std::vector<uint8_t>>& corpus,
                          XorShift64& rng) {
    static constexpr uint8_t kInteresting8[] = {
        0x00u, 0x01u, 0x02u, 0x04u, 0x07u, 0x08u, 0x0Fu, 0x10u,
        0x1Fu, 0x20u, 0x3Fu, 0x40u, 0x7Eu, 0x7Fu, 0x80u, 0xFEu, 0xFFu
    };
    static constexpr uint32_t kInteresting32[] = {
        0u, 1u, 0x7Fu, 0x80u, 0xFFu, 0x7FFFu, 0x8000u, 0xFFFFu,
        0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFEu, 0xFFFFFFFFu
    };
    static constexpr std::string_view kProtocolTokens[] = {
        "S4NT", "SM4R", "SM4M", "S4MS", "S4CP", "S4SS", "S4RM",
        "S4RR", "S4RQ", "S4RN", "S4M2", "S4AB", "S4MT", "S4SP",
        "S4T2", "S4PG", "S4SK", "SM4REPB",
        "{\"version\":1,\"id\":\"1\",\"kind\":\"queue\",\"code\":\"unranked\"}",
        "[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]",
        "{\"format\":1,\"game\":\"smash4\",\"stocks\":2,\"time\":6}",
        "\"1e309\"", "2147483648", "-2147483649", "HTTP/1.1 200 OK\r\nLOCATION: http://127.0.0.1:80/igd.xml\r\n\r\n"
    };

    const size_t ops = 1u + rng.uniform(4u);
    for (size_t op = 0u; op < ops; ++op) {
        const size_t kind = rng.uniform(12u);
        if (buf.empty()) {
            const size_t len = 1u + rng.uniform(64u);
            buf.resize(len);
            for (size_t i = 0u; i < len; ++i) {
                buf[i] = rng.next_byte();
            }
            continue;
        }
        switch (kind) {
        case 0u: { // Single bit flip
            const size_t idx = rng.uniform(buf.size());
            buf[idx] ^= static_cast<uint8_t>(1u << rng.uniform(8u));
            break;
        }
        case 1u: { // Byte flip / random byte
            const size_t idx = rng.uniform(buf.size());
            buf[idx] = rng.next_byte();
            break;
        }
        case 2u: { // Interesting 8-bit value
            const size_t idx = rng.uniform(buf.size());
            buf[idx] = kInteresting8[rng.uniform(sizeof(kInteresting8))];
            break;
        }
        case 3u: { // Interesting 32-bit value (LE or BE)
            if (buf.size() >= 4u) {
                const size_t idx = rng.uniform(buf.size() - 3u);
                const uint32_t v = kInteresting32[rng.uniform(sizeof(kInteresting32) / sizeof(uint32_t))];
                if ((rng.next() & 1u) != 0u) {
                    buf[idx + 0u] = static_cast<uint8_t>(v & 0xFFu);
                    buf[idx + 1u] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
                    buf[idx + 2u] = static_cast<uint8_t>((v >> 16u) & 0xFFu);
                    buf[idx + 3u] = static_cast<uint8_t>((v >> 24u) & 0xFFu);
                } else {
                    buf[idx + 0u] = static_cast<uint8_t>((v >> 24u) & 0xFFu);
                    buf[idx + 1u] = static_cast<uint8_t>((v >> 16u) & 0xFFu);
                    buf[idx + 2u] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
                    buf[idx + 3u] = static_cast<uint8_t>(v & 0xFFu);
                }
            }
            break;
        }
        case 4u: { // Arithmetic byte delta
            const size_t idx = rng.uniform(buf.size());
            const int delta = static_cast<int>(rng.uniform(33u)) - 16;
            buf[idx] = static_cast<uint8_t>(static_cast<int>(buf[idx]) + delta);
            break;
        }
        case 5u: { // Truncate
            if (buf.size() > 1u) {
                buf.resize(1u + rng.uniform(buf.size() - 1u));
            }
            break;
        }
        case 6u: { // Extend with random or repeated bytes
            if (buf.size() < kMaxMutatedBytes) {
                const size_t add = std::min<size_t>(1u + rng.uniform(96u), kMaxMutatedBytes - buf.size());
                const bool repeat = (rng.next() & 1u) != 0u;
                const uint8_t fill = rng.next_byte();
                const size_t old_sz = buf.size();
                buf.resize(old_sz + add);
                for (size_t i = 0u; i < add; ++i) {
                    buf[old_sz + i] = repeat ? fill : rng.next_byte();
                }
            }
            break;
        }
        case 7u: { // Delete slice
            if (buf.size() > 2u) {
                const size_t pos = rng.uniform(buf.size() - 1u);
                const size_t del = 1u + rng.uniform(std::min<size_t>(32u, buf.size() - pos));
                buf.erase(buf.begin() + static_cast<std::ptrdiff_t>(pos),
                          buf.begin() + static_cast<std::ptrdiff_t>(pos + del));
            }
            break;
        }
        case 8u: { // Duplicate slice
            if (buf.size() < kMaxMutatedBytes) {
                const size_t pos = rng.uniform(buf.size());
                const size_t len = 1u + rng.uniform(std::min<size_t>(32u, buf.size() - pos));
                const size_t capped = std::min<size_t>(len, kMaxMutatedBytes - buf.size());
                const size_t dst = rng.uniform(buf.size() + 1u);
                std::vector<uint8_t> chunk(buf.begin() + static_cast<std::ptrdiff_t>(pos),
                                           buf.begin() + static_cast<std::ptrdiff_t>(pos + capped));
                buf.insert(buf.begin() + static_cast<std::ptrdiff_t>(dst), chunk.begin(), chunk.end());
            }
            break;
        }
        case 9u: { // Cross-over splice with another corpus entry
            if (!corpus.empty()) {
                const auto& other = corpus[rng.uniform(corpus.size())];
                if (!other.empty()) {
                    const size_t cut_a = rng.uniform(buf.size() + 1u);
                    const size_t cut_b = rng.uniform(other.size());
                    const size_t take = std::min<size_t>(other.size() - cut_b,
                                                         kMaxMutatedBytes > cut_a ? (kMaxMutatedBytes - cut_a) : 0u);
                    buf.resize(cut_a);
                    buf.insert(buf.end(),
                               other.begin() + static_cast<std::ptrdiff_t>(cut_b),
                               other.begin() + static_cast<std::ptrdiff_t>(cut_b + take));
                }
            }
            break;
        }
        case 10u: { // Overwrite/prefix with protocol magic or structural token
            const std::string_view tok = kProtocolTokens[rng.uniform(sizeof(kProtocolTokens) / sizeof(std::string_view))];
            if ((rng.next() & 1u) != 0u || buf.size() < tok.size()) {
                std::vector<uint8_t> next_buf;
                next_buf.reserve(std::min<size_t>(kMaxMutatedBytes, tok.size() + buf.size()));
                next_buf.insert(next_buf.end(), tok.begin(), tok.end());
                const size_t rem = (kMaxMutatedBytes > next_buf.size()) ? (kMaxMutatedBytes - next_buf.size()) : 0u;
                const size_t keep = std::min<size_t>(buf.size(), rem);
                next_buf.insert(next_buf.end(), buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(keep));
                buf.swap(next_buf);
            } else {
                const size_t pos = rng.uniform(buf.size() - tok.size() + 1u);
                std::memcpy(buf.data() + pos, tok.data(), tok.size());
            }
            break;
        }
        case 11u:
        default: { // Random overwrite block
            const size_t pos = rng.uniform(buf.size());
            const size_t len = 1u + rng.uniform(std::min<size_t>(24u, buf.size() - pos));
            for (size_t i = 0u; i < len; ++i) {
                buf[pos + i] = rng.next_byte();
            }
            break;
        }
        }
    }
}

inline int run_standalone(int argc, char** argv, std::vector<std::vector<uint8_t>> builtin_seeds) {
    uint64_t mutation_budget = kDefaultMutations;
    uint64_t rng_seed = kDefaultSeed;
    std::vector<std::filesystem::path> seed_paths;

    for (int i = 1; i < argc; ++i) {
        if (argv[i] == nullptr) continue;
        const std::string_view arg(argv[i]);
        if (arg.rfind("--mutations=", 0u) == 0u) {
            mutation_budget = std::strtoull(std::string(arg.substr(12u)).c_str(), nullptr, 10);
            continue;
        }
        if (arg.rfind("--seed=", 0u) == 0u) {
            rng_seed = std::strtoull(std::string(arg.substr(7u)).c_str(), nullptr, 10);
            continue;
        }
        if (!arg.empty() && arg[0] == '-') {
            continue;
        }
        collect_seed_paths(std::filesystem::path(arg), seed_paths);
    }
    std::sort(seed_paths.begin(), seed_paths.end());

    std::vector<std::vector<uint8_t>> corpus = std::move(builtin_seeds);
    uint64_t disk_seed_count = 0ull;
    for (const auto& path : seed_paths) {
        std::vector<uint8_t> data;
        if (!read_seed_file(path, data)) {
            std::fprintf(stderr, "FAIL: unreadable seed file: %s\n", path.string().c_str());
            return 1;
        }
        corpus.push_back(std::move(data));
        ++disk_seed_count;
    }

    const auto t0 = std::chrono::steady_clock::now();
    uint64_t total_execs = 0ull;

    // 1. Always exercise empty input and all 256 single-byte selector inputs.
    const uint8_t empty_sentinel = 0u;
    LLVMFuzzerTestOneInput(&empty_sentinel, 0u);
    ++total_execs;
    for (uint32_t b = 0u; b < 256u; ++b) {
        const uint8_t v = static_cast<uint8_t>(b);
        LLVMFuzzerTestOneInput(&v, 1u);
        ++total_execs;
    }

    // 2. Replay all built-in + disk seeds and deterministic truncation/bit-flip edges.
    std::vector<uint8_t> scratch;
    for (const auto& seed : corpus) {
        LLVMFuzzerTestOneInput(seed.data(), seed.size());
        ++total_execs;
        if (seed.size() > 1u) {
            LLVMFuzzerTestOneInput(seed.data(), seed.size() - 1u);
            LLVMFuzzerTestOneInput(seed.data(), seed.size() / 2u);
            total_execs += 2ull;
            if (seed.size() > 8u) {
                LLVMFuzzerTestOneInput(seed.data(), 4u);
                LLVMFuzzerTestOneInput(seed.data(), 8u);
                total_execs += 2ull;
            }
        }
        if (!seed.empty()) {
            scratch = seed;
            const size_t offsets[4] = {
                0u,
                seed.size() / 3u,
                (seed.size() * 2u) / 3u,
                seed.size() - 1u,
            };
            for (size_t off : offsets) {
                scratch[off] ^= 0xFFu;
                LLVMFuzzerTestOneInput(scratch.data(), scratch.size());
                scratch[off] = seed[off];
                ++total_execs;
            }
        }
    }

    // 3. Deterministic seeded mutation campaign (default 50,000 mutations).
    XorShift64 rng(rng_seed);
    std::vector<uint8_t> work;
    work.reserve(1024u);
    for (uint64_t m = 0ull; m < mutation_budget; ++m) {
        if (!corpus.empty() && (rng.next() % 10u) != 0u) {
            work = corpus[rng.uniform(corpus.size())];
        } else {
            const size_t len = 1u + rng.uniform(256u);
            work.resize(len);
            for (size_t i = 0u; i < len; ++i) {
                work[i] = rng.next_byte();
            }
        }
        mutate_buffer(work, corpus, rng);
        LLVMFuzzerTestOneInput(work.data(), work.size());
        ++total_execs;
    }

    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    const char* prog = (argc > 0 && argv[0] != nullptr) ? argv[0] : "fuzz_target";
    std::printf("PASS: %s disk_seeds=%llu total_seeds=%zu mutations=%llu total_execs=%llu elapsed_ms=%lld\n",
                prog,
                static_cast<unsigned long long>(disk_seed_count),
                corpus.size(),
                static_cast<unsigned long long>(mutation_budget),
                static_cast<unsigned long long>(total_execs),
                static_cast<long long>(elapsed_ms));
    return 0;
}

} // namespace fourglory_fuzz

#endif // FOURGLORY_LIBFUZZER
