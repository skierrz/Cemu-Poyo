#pragma once

// Pure C++20 integrity & hashing primitives for libwiiunet (ZERO OS / OpenSSL / BCrypt headers):
// - IEEE 802.3 CRC-32 (reflected polynomial 0xEDB88320)
// - XXH64 streaming & one-shot 64-bit hash (for CrossplayDigestV2 & manifest fingerprints)
// - FIPS 180-4 SHA-256 streaming & one-shot hash
// - RFC 2104 HMAC-SHA256 (for SM4R stateless relay tokens)

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace wiiunet {

// ---------------------------------------------------------------------------
// IEEE 802.3 CRC-32
// ---------------------------------------------------------------------------
inline uint32_t crc32(const uint8_t* data, size_t len, uint32_t seed = 0u) noexcept {
    static const std::array<uint32_t, 256> kTable = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256u; ++i) {
            uint32_t c = i;
            for (int b = 0; b < 8; ++b) {
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            }
            t[i] = c;
        }
        return t;
    }();
    uint32_t crc = ~seed;
    if (data) {
        for (size_t i = 0; i < len; ++i) {
            crc = kTable[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
        }
    }
    return ~crc;
}

// ---------------------------------------------------------------------------
// XXH64 (zero-allocation streaming & one-shot)
// ---------------------------------------------------------------------------
class Xxh64 {
public:
    static constexpr uint64_t kPrime1 = 11400714785074694791ull;
    static constexpr uint64_t kPrime2 = 14029467366897019727ull;
    static constexpr uint64_t kPrime3 = 1609587929392839161ull;
    static constexpr uint64_t kPrime4 = 9650029242287828579ull;
    static constexpr uint64_t kPrime5 = 2870177450012600261ull;

    explicit Xxh64(uint64_t seed = 0) noexcept
        : v1_(seed + kPrime1 + kPrime2), v2_(seed + kPrime2), v3_(seed), v4_(seed - kPrime1), seed_(seed) {}

    void update(const uint8_t* data, size_t len) noexcept {
        if (!data || len == 0u) return;
        total_ += len;
        if (buf_len_ + len < 32u) {
            std::memcpy(buf_ + buf_len_, data, len);
            buf_len_ += len;
            return;
        }
        const uint8_t* p = data;
        const uint8_t* const end = data + len;
        if (buf_len_ > 0u) {
            const size_t fill = 32u - buf_len_;
            std::memcpy(buf_ + buf_len_, p, fill);
            process_stripe(buf_);
            p += fill;
            buf_len_ = 0u;
        }
        while (p + 32 <= end) {
            process_stripe(p);
            p += 32;
        }
        if (p < end) {
            buf_len_ = static_cast<size_t>(end - p);
            std::memcpy(buf_, p, buf_len_);
        }
    }

    uint64_t digest() const noexcept {
        uint64_t h = 0;
        if (total_ >= 32u) {
            h = rotl64(v1_, 1) + rotl64(v2_, 7) + rotl64(v3_, 12) + rotl64(v4_, 18);
            h = merge_round(h, v1_);
            h = merge_round(h, v2_);
            h = merge_round(h, v3_);
            h = merge_round(h, v4_);
        } else {
            h = seed_ + kPrime5;
        }
        h += total_;
        const uint8_t* p = buf_;
        const uint8_t* const end = buf_ + buf_len_;
        while (p + 8 <= end) {
            h ^= round(0, rd64le(p));
            h = rotl64(h, 27) * kPrime1 + kPrime4;
            p += 8;
        }
        if (p + 4 <= end) {
            h ^= static_cast<uint64_t>(rd32le(p)) * kPrime1;
            h = rotl64(h, 23) * kPrime2 + kPrime3;
            p += 4;
        }
        while (p < end) {
            h ^= static_cast<uint64_t>(*p++) * kPrime5;
            h = rotl64(h, 11) * kPrime1;
        }
        h ^= h >> 33;
        h *= kPrime2;
        h ^= h >> 29;
        h *= kPrime3;
        h ^= h >> 32;
        return h;
    }

    static uint64_t oneshot(uint64_t seed, const void* data, size_t len) noexcept {
        Xxh64 h(seed);
        if (len > 0u && data != nullptr) {
            h.update(static_cast<const uint8_t*>(data), len);
        }
        return h.digest();
    }

    static uint64_t oneshot_4k(uint64_t seed, const uint8_t* data) noexcept {
        uint64_t v1 = seed + kPrime1 + kPrime2;
        uint64_t v2 = seed + kPrime2;
        uint64_t v3 = seed;
        uint64_t v4 = seed - kPrime1;
        for (size_t off = 0u; off < 4096u; off += 32u) {
            v1 = round(v1, rd64le(data + off + 0u));
            v2 = round(v2, rd64le(data + off + 8u));
            v3 = round(v3, rd64le(data + off + 16u));
            v4 = round(v4, rd64le(data + off + 24u));
        }
        uint64_t h = rotl64(v1, 1) + rotl64(v2, 7) + rotl64(v3, 12) + rotl64(v4, 18);
        h = merge_round(h, v1);
        h = merge_round(h, v2);
        h = merge_round(h, v3);
        h = merge_round(h, v4);
        h += 4096ull;
        h ^= h >> 33;
        h *= kPrime2;
        h ^= h >> 29;
        h *= kPrime3;
        h ^= h >> 32;
        return h;
    }

private:
    static inline uint64_t rotl64(uint64_t x, int r) noexcept { return (x << r) | (x >> (64 - r)); }
    static inline uint32_t rd32le(const uint8_t* p) noexcept {
        return uint32_t{p[0]} | (uint32_t{p[1]} << 8) | (uint32_t{p[2]} << 16) | (uint32_t{p[3]} << 24);
    }
    static inline uint64_t rd64le(const uint8_t* p) noexcept {
        return uint64_t{rd32le(p)} | (uint64_t{rd32le(p + 4)} << 32);
    }
    static inline uint64_t round(uint64_t acc, uint64_t input) noexcept {
        acc += input * kPrime2;
        acc = rotl64(acc, 31);
        return acc * kPrime1;
    }
    static inline uint64_t merge_round(uint64_t acc, uint64_t val) noexcept {
        acc ^= round(0, val);
        return acc * kPrime1 + kPrime4;
    }
    void process_stripe(const uint8_t* p) noexcept {
        v1_ = round(v1_, rd64le(p + 0));
        v2_ = round(v2_, rd64le(p + 8));
        v3_ = round(v3_, rd64le(p + 16));
        v4_ = round(v4_, rd64le(p + 24));
    }

    uint64_t v1_, v2_, v3_, v4_, seed_;
    uint64_t total_ = 0;
    uint8_t buf_[32]{};
    size_t buf_len_ = 0;
};

// ---------------------------------------------------------------------------
// Pure C++20 FIPS 180-4 SHA-256 & RFC 2104 HMAC-SHA256 (0 OS/external deps)
// ---------------------------------------------------------------------------
class Sha256 {
public:
    Sha256() noexcept { reset(); }

    void reset() noexcept {
        state_ = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                  0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
        total_bits_ = 0ull;
        buf_len_ = 0u;
    }

    void update(const void* data, size_t len) noexcept {
        if (!data || len == 0u) return;
        const auto* p = static_cast<const uint8_t*>(data);
        total_bits_ += static_cast<uint64_t>(len) * 8ull;
        if (buf_len_ > 0u) {
            const size_t fill = 64u - buf_len_;
            if (len < fill) {
                std::memcpy(buf_ + buf_len_, p, len);
                buf_len_ += len;
                return;
            }
            std::memcpy(buf_ + buf_len_, p, fill);
            compress(buf_);
            p += fill;
            len -= fill;
            buf_len_ = 0u;
        }
        while (len >= 64u) {
            compress(p);
            p += 64u;
            len -= 64u;
        }
        if (len > 0u) {
            std::memcpy(buf_, p, len);
            buf_len_ = len;
        }
    }

    void finish(uint8_t out[32]) noexcept {
        buf_[buf_len_++] = 0x80u;
        if (buf_len_ > 56u) {
            std::memset(buf_ + buf_len_, 0, 64u - buf_len_);
            compress(buf_);
            buf_len_ = 0u;
        }
        std::memset(buf_ + buf_len_, 0, 56u - buf_len_);
        for (int i = 0; i < 8; ++i) {
            buf_[56 + i] = static_cast<uint8_t>(total_bits_ >> (56 - i * 8));
        }
        compress(buf_);
        for (size_t i = 0; i < 8u; ++i) {
            out[i * 4u + 0u] = static_cast<uint8_t>(state_[i] >> 24);
            out[i * 4u + 1u] = static_cast<uint8_t>(state_[i] >> 16);
            out[i * 4u + 2u] = static_cast<uint8_t>(state_[i] >> 8);
            out[i * 4u + 3u] = static_cast<uint8_t>(state_[i]);
        }
    }

private:
    static inline uint32_t rotr32(uint32_t x, unsigned r) noexcept { return (x >> r) | (x << (32u - r)); }

    void compress(const uint8_t block[64]) noexcept {
        static constexpr std::array<uint32_t, 64> kK = {
            0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
            0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
            0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
            0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
            0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
            0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
            0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
            0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
        };
        uint32_t w[64]{};
        for (size_t i = 0; i < 16u; ++i) {
            w[i] = (uint32_t{block[i * 4u + 0u]} << 24) | (uint32_t{block[i * 4u + 1u]} << 16) |
                   (uint32_t{block[i * 4u + 2u]} << 8) | uint32_t{block[i * 4u + 3u]};
        }
        for (size_t i = 16u; i < 64u; ++i) {
            const uint32_t s0 = rotr32(w[i - 15u], 7u) ^ rotr32(w[i - 15u], 18u) ^ (w[i - 15u] >> 3);
            const uint32_t s1 = rotr32(w[i - 2u], 17u) ^ rotr32(w[i - 2u], 19u) ^ (w[i - 2u] >> 10);
            w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
        }
        uint32_t a = state_[0], b = state_[1], c = state_[2], d = state_[3];
        uint32_t e = state_[4], f = state_[5], g = state_[6], h = state_[7];
        for (size_t i = 0; i < 64u; ++i) {
            const uint32_t S1 = rotr32(e, 6u) ^ rotr32(e, 11u) ^ rotr32(e, 25u);
            const uint32_t ch = (e & f) ^ ((~e) & g);
            const uint32_t temp1 = h + S1 + ch + kK[i] + w[i];
            const uint32_t S0 = rotr32(a, 2u) ^ rotr32(a, 13u) ^ rotr32(a, 22u);
            const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t temp2 = S0 + maj;
            h = g; g = f; f = e; e = d + temp1;
            d = c; c = b; b = a; a = temp1 + temp2;
        }
        state_[0] += a; state_[1] += b; state_[2] += c; state_[3] += d;
        state_[4] += e; state_[5] += f; state_[6] += g; state_[7] += h;
    }

    std::array<uint32_t, 8> state_{};
    uint64_t total_bits_ = 0ull;
    uint8_t buf_[64]{};
    size_t buf_len_ = 0u;
};

inline void sha256(const void* data, size_t len, uint8_t out[32]) noexcept {
    Sha256 ctx;
    ctx.update(data, len);
    ctx.finish(out);
}

inline void hmac_sha256(const uint8_t* key, size_t key_len,
                        const uint8_t* msg, size_t msg_len,
                        uint8_t out[32]) noexcept {
    uint8_t kblock[64]{};
    if (key && key_len > 64u) {
        sha256(key, key_len, kblock);
    } else if (key && key_len > 0u) {
        std::memcpy(kblock, key, key_len);
    }
    uint8_t ipad[64]{};
    uint8_t opad[64]{};
    for (size_t i = 0; i < 64u; ++i) {
        ipad[i] = static_cast<uint8_t>(kblock[i] ^ 0x36u);
        opad[i] = static_cast<uint8_t>(kblock[i] ^ 0x5cu);
    }
    uint8_t inner[32]{};
    Sha256 h_in;
    h_in.update(ipad, sizeof(ipad));
    if (msg && msg_len > 0u) h_in.update(msg, msg_len);
    h_in.finish(inner);

    Sha256 h_out;
    h_out.update(opad, sizeof(opad));
    h_out.update(inner, sizeof(inner));
    h_out.finish(out);
}

} // namespace wiiunet
