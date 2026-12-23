#pragma once

// Bounds-checked, strict-aliasing-clean, zero-allocation big-endian & little-endian
// wire codec primitives for libwiiunet (ZERO <vector>, ZERO <string>, ZERO OS headers).

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string_view>

namespace wiiunet::wire {

inline bool checked_add_size(size_t a, size_t b, size_t& out) noexcept {
    if (a > (std::numeric_limits<size_t>::max)() - b) return false;
    out = a + b;
    return true;
}

// ------------------------------------------------------------ Little-endian helpers

inline uint16_t rd_u16_le(const uint8_t* p) noexcept {
    return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8));
}

inline uint32_t rd_u32_le(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

inline int32_t rd_i32_le(const uint8_t* p) noexcept {
    return static_cast<int32_t>(rd_u32_le(p));
}

inline uint64_t rd_u64_le(const uint8_t* p) noexcept {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= static_cast<uint64_t>(p[i]) << (8 * i);
    return v;
}

inline void write_u16_le(uint8_t* p, uint16_t v) noexcept {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

inline void write_u32_le(uint8_t* p, uint32_t v) noexcept {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

inline void write_i32_le(uint8_t* p, int32_t v) noexcept {
    write_u32_le(p, static_cast<uint32_t>(v));
}

inline void write_u64_le(uint8_t* p, uint64_t v) noexcept {
    for (int i = 0; i < 8; ++i) p[i] = static_cast<uint8_t>((v >> (8 * i)) & 0xFFu);
}

// ------------------------------------------------------------ Big-endian helpers

inline uint16_t rd_u16_be(const uint8_t* p) noexcept {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | static_cast<uint16_t>(p[1]));
}

inline uint32_t rd_u32_be(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

inline uint64_t rd_u64_be(const uint8_t* p) noexcept {
    return (static_cast<uint64_t>(rd_u32_be(p)) << 32) | static_cast<uint64_t>(rd_u32_be(p + 4));
}

inline void write_u16_be(uint8_t* p, uint16_t v) noexcept {
    p[0] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[1] = static_cast<uint8_t>(v & 0xFFu);
}

inline void write_u32_be(uint8_t* p, uint32_t v) noexcept {
    p[0] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[3] = static_cast<uint8_t>(v & 0xFFu);
}

inline void write_u64_be(uint8_t* p, uint64_t v) noexcept {
    write_u32_be(p, static_cast<uint32_t>(v >> 32));
    write_u32_be(p + 4, static_cast<uint32_t>(v & 0xFFFFFFFFu));
}

inline void write_fixed_str_exact(uint8_t* dst, size_t max_len, std::string_view s) noexcept {
    if (!dst || max_len == 0u) return;
    std::memset(dst, 0, max_len);
    const size_t copy = std::min(s.size(), max_len);
    if (copy > 0u) std::memcpy(dst, s.data(), copy);
}

inline std::string_view rd_fixed_str_view(const uint8_t* p, size_t n) noexcept {
    if (!p || n == 0u) return {};
    size_t len = 0u;
    while (len < n && p[len] != 0u) ++len;
    return std::string_view(reinterpret_cast<const char*>(p), len);
}

// Zero-UB, overflow-safe, strict-aliasing-clean binary cursor reader.
class WireReader {
public:
    WireReader(const uint8_t* data, size_t len) noexcept
        : data_(data), len_(data != nullptr ? len : 0u), pos_(0u) {}

    explicit WireReader(std::span<const uint8_t> sp) noexcept
        : data_(sp.data()), len_(sp.data() != nullptr ? sp.size() : 0u), pos_(0u) {}

    const uint8_t* data() const noexcept { return data_; }
    size_t size() const noexcept { return len_; }
    size_t pos() const noexcept { return pos_; }
    size_t remaining() const noexcept { return len_ - pos_; }
    bool eof() const noexcept { return pos_ == len_; }
    bool has(size_t n) const noexcept { return n <= (len_ - pos_); }

    bool skip(size_t n) noexcept {
        if (!has(n)) return false;
        pos_ += n;
        return true;
    }

    bool seek(size_t offset) noexcept {
        if (offset > len_) return false;
        pos_ = offset;
        return true;
    }

    bool read_u8(uint8_t& out) noexcept {
        if (!has(1u)) return false;
        out = data_[pos_++];
        return true;
    }

    bool read_u16_le(uint16_t& out) noexcept {
        if (!has(2u)) return false;
        out = rd_u16_le(data_ + pos_);
        pos_ += 2u;
        return true;
    }

    bool read_u32_le(uint32_t& out) noexcept {
        if (!has(4u)) return false;
        out = rd_u32_le(data_ + pos_);
        pos_ += 4u;
        return true;
    }

    bool read_i32_le(int32_t& out) noexcept {
        uint32_t raw = 0u;
        if (!read_u32_le(raw)) return false;
        out = static_cast<int32_t>(raw);
        return true;
    }

    bool read_u64_le(uint64_t& out) noexcept {
        if (!has(8u)) return false;
        out = rd_u64_le(data_ + pos_);
        pos_ += 8u;
        return true;
    }

    bool read_u16_be(uint16_t& out) noexcept {
        if (!has(2u)) return false;
        out = rd_u16_be(data_ + pos_);
        pos_ += 2u;
        return true;
    }

    bool read_i16_be(int16_t& out) noexcept {
        uint16_t raw = 0u;
        if (!read_u16_be(raw)) return false;
        out = static_cast<int16_t>(raw);
        return true;
    }

    bool read_u32_be(uint32_t& out) noexcept {
        if (!has(4u)) return false;
        out = rd_u32_be(data_ + pos_);
        pos_ += 4u;
        return true;
    }

    bool read_i32_be(int32_t& out) noexcept {
        uint32_t raw = 0u;
        if (!read_u32_be(raw)) return false;
        out = static_cast<int32_t>(raw);
        return true;
    }

    bool read_u64_be(uint64_t& out) noexcept {
        if (!has(8u)) return false;
        out = rd_u64_be(data_ + pos_);
        pos_ += 8u;
        return true;
    }

    bool read_bytes(uint8_t* dst, size_t n) noexcept {
        if (!has(n)) return false;
        if (n > 0u) {
            if (!dst) return false;
            std::memcpy(dst, data_ + pos_, n);
            pos_ += n;
        }
        return true;
    }

    bool read_span(size_t n, const uint8_t*& out_ptr) noexcept {
        if (!has(n)) return false;
        out_ptr = (n > 0u) ? (data_ + pos_) : nullptr;
        pos_ += n;
        return true;
    }

    bool read_fixed_str_view(size_t n, std::string_view& out) noexcept {
        if (!has(n)) return false;
        out = rd_fixed_str_view(data_ + pos_, n);
        pos_ += n;
        return true;
    }

    template <typename StringT>
    bool read_fixed_str(size_t n, StringT& out) {
        if (!has(n)) return false;
        const std::string_view sv = rd_fixed_str_view(data_ + pos_, n);
        out.assign(sv.data(), sv.size());
        pos_ += n;
        return true;
    }

    bool sub_reader(size_t n, WireReader& out) noexcept {
        if (!has(n)) return false;
        out = WireReader(n > 0u ? (data_ + pos_) : nullptr, n);
        pos_ += n;
        return true;
    }

private:
    const uint8_t* data_ = nullptr;
    size_t len_ = 0u;
    size_t pos_ = 0u;
};

// Zero-UB, overflow-safe fixed-capacity binary cursor writer (zero heap allocation).
class WireWriter {
public:
    WireWriter(uint8_t* dst, size_t cap) noexcept
        : dst_(dst), cap_(dst != nullptr ? cap : 0u), pos_(0u) {}

    explicit WireWriter(std::span<uint8_t> sp) noexcept
        : dst_(sp.data()), cap_(sp.data() != nullptr ? sp.size() : 0u), pos_(0u) {}

    uint8_t* data() const noexcept { return dst_; }
    size_t capacity() const noexcept { return cap_; }
    size_t pos() const noexcept { return pos_; }
    size_t remaining() const noexcept { return cap_ - pos_; }
    bool has(size_t n) const noexcept { return n <= (cap_ - pos_); }

    bool write_u8(uint8_t v) noexcept {
        if (!has(1u)) return false;
        dst_[pos_++] = v;
        return true;
    }

    bool write_u16_le(uint16_t v) noexcept {
        if (!has(2u)) return false;
        wire::write_u16_le(dst_ + pos_, v);
        pos_ += 2u;
        return true;
    }

    bool write_u32_le(uint32_t v) noexcept {
        if (!has(4u)) return false;
        wire::write_u32_le(dst_ + pos_, v);
        pos_ += 4u;
        return true;
    }

    bool write_i32_le(int32_t v) noexcept {
        return write_u32_le(static_cast<uint32_t>(v));
    }

    bool write_u64_le(uint64_t v) noexcept {
        if (!has(8u)) return false;
        wire::write_u64_le(dst_ + pos_, v);
        pos_ += 8u;
        return true;
    }

    bool write_u16_be(uint16_t v) noexcept {
        if (!has(2u)) return false;
        wire::write_u16_be(dst_ + pos_, v);
        pos_ += 2u;
        return true;
    }

    bool write_i16_be(int16_t v) noexcept {
        return write_u16_be(static_cast<uint16_t>(v));
    }

    bool write_u32_be(uint32_t v) noexcept {
        if (!has(4u)) return false;
        wire::write_u32_be(dst_ + pos_, v);
        pos_ += 4u;
        return true;
    }

    bool write_i32_be(int32_t v) noexcept {
        return write_u32_be(static_cast<uint32_t>(v));
    }

    bool patch_u8(size_t offset, uint8_t v) noexcept {
        if (offset >= pos_) return false;
        dst_[offset] = v;
        return true;
    }

    bool patch_u32_be(size_t offset, uint32_t v) noexcept {
        if (offset > pos_ || (pos_ - offset) < 4u) return false;
        wire::write_u32_be(dst_ + offset, v);
        return true;
    }

    bool patch_u32_le(size_t offset, uint32_t v) noexcept {
        if (offset > pos_ || (pos_ - offset) < 4u) return false;
        wire::write_u32_le(dst_ + offset, v);
        return true;
    }

    bool write_u64_be(uint64_t v) noexcept {
        if (!has(8u)) return false;
        wire::write_u64_be(dst_ + pos_, v);
        pos_ += 8u;
        return true;
    }

    bool write_bytes(const uint8_t* src, size_t n) noexcept {
        if (!has(n)) return false;
        if (n > 0u) {
            if (!src) return false;
            std::memcpy(dst_ + pos_, src, n);
            pos_ += n;
        }
        return true;
    }

    bool write_zeros(size_t n) noexcept {
        if (!has(n)) return false;
        if (n > 0u) {
            std::memset(dst_ + pos_, 0, n);
            pos_ += n;
        }
        return true;
    }

    bool write_fixed_str(std::string_view s, size_t n) noexcept {
        if (!has(n)) return false;
        if (n > 0u) {
            std::memset(dst_ + pos_, 0, n);
            const size_t copy = std::min(s.size(), n - 1u);
            if (copy > 0u) std::memcpy(dst_ + pos_, s.data(), copy);
            pos_ += n;
        }
        return true;
    }

    bool write_fixed_str_exact(std::string_view s, size_t n) noexcept {
        if (!has(n)) return false;
        if (n > 0u) {
            wire::write_fixed_str_exact(dst_ + pos_, n, s);
            pos_ += n;
        }
        return true;
    }

private:
    uint8_t* dst_ = nullptr;
    size_t cap_ = 0u;
    size_t pos_ = 0u;
};

} // namespace wiiunet::wire
