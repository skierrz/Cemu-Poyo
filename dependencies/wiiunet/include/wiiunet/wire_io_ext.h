#pragma once

// Vector & std::string convenience helpers built on top of zero-alloc wiiunet/wire_io.h
// (used by wiiunet::transport and higher layers; never included by wiiunet::rollback_core).

#include "wiiunet/wire_io.h"

#include <string>
#include <vector>

namespace wiiunet::wire {

inline void put_u16_le(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(static_cast<uint8_t>(v & 0xFFu));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
}

inline void put_u32_le(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back(static_cast<uint8_t>(v & 0xFFu));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    b.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    b.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}

inline void put_u64_le(std::vector<uint8_t>& b, uint64_t v) {
    for (int i = 0; i < 8; ++i) b.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFFu));
}

inline void put_u16_be(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    b.push_back(static_cast<uint8_t>(v & 0xFFu));
}

inline void put_u32_be(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
    b.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    b.push_back(static_cast<uint8_t>(v & 0xFFu));
}

inline void put_u64_be(std::vector<uint8_t>& b, uint64_t v) {
    put_u32_be(b, static_cast<uint32_t>(v >> 32));
    put_u32_be(b, static_cast<uint32_t>(v & 0xFFFFFFFFu));
}

inline void put_bytes(std::vector<uint8_t>& b, const uint8_t* p, size_t n) {
    if (p && n > 0u) b.insert(b.end(), p, p + n);
}

inline void put_fixed_str(std::vector<uint8_t>& b, std::string_view s, size_t n) {
    if (n == 0u) return;
    const size_t start = b.size();
    b.resize(start + n, 0u);
    const size_t copy = std::min(s.size(), n - 1u);
    if (copy > 0u) std::memcpy(b.data() + start, s.data(), copy);
}

inline void put_fixed_str_exact(std::vector<uint8_t>& b, std::string_view s, size_t n) {
    if (n == 0u) return;
    const size_t start = b.size();
    b.resize(start + n, 0u);
    const size_t copy = std::min(s.size(), n);
    if (copy > 0u) std::memcpy(b.data() + start, s.data(), copy);
}

template <size_t N>
inline void put_fixed_str_exact_n(std::vector<uint8_t>& b, std::string_view s) {
    static_assert(N > 0, "exact fixed-width wire string must have non-zero width");
    put_fixed_str_exact(b, s, N);
}

inline std::string rd_fixed_str(const uint8_t* p, size_t n) {
    const std::string_view sv = rd_fixed_str_view(p, n);
    return std::string(sv.data(), sv.size());
}

} // namespace wiiunet::wire
