//
// Created by jmbab on 28-12-2026.
//

/**
 * @file Hash128.cpp
 * @brief The fast 128-bit hash of the BMI cache: the key of an entry and the checksum of its payload.
 *
 * Two 64-bit lanes read 32 bytes per step, each step one 64x64->128 multiplication folded to 64 bits per lane (the
 * wyhash mixing step). The length and both lanes are mixed again at the end. It finds accidental changes (a changed
 * file, a corrupted entry); it is not made to resist inputs chosen to collide, which a local cache does not need.
 * Words are read little-endian, so a key is the same on every host.
 */

module;

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

module fool.bmi;

namespace fool {

namespace {

constexpr uint64_t P0 = 0xa0761d6478bd642full;
constexpr uint64_t P1 = 0xe7037ed1a0b428dbull;
constexpr uint64_t P2 = 0x8ebc6af09c88c6e3ull;
constexpr uint64_t P3 = 0x589965cc75374cc3ull;

/// The 128-bit product of a and b, its halves folded together.
inline uint64_t mum(uint64_t a, uint64_t b) {
#if defined(__SIZEOF_INT128__)
    const unsigned __int128 r = static_cast<unsigned __int128>(a) * b;
    return static_cast<uint64_t>(r) ^ static_cast<uint64_t>(r >> 64);
#else
    const uint64_t al = a & 0xffffffffu, ah = a >> 32, bl = b & 0xffffffffu, bh = b >> 32;
    const uint64_t ll = al * bl, lh = al * bh, hl = ah * bl, hh = ah * bh;
    const uint64_t mid = (ll >> 32) + (lh & 0xffffffffu) + (hl & 0xffffffffu);
    const uint64_t lo = (ll & 0xffffffffu) | (mid << 32);
    const uint64_t hi = hh + (lh >> 32) + (hl >> 32) + (mid >> 32);
    return lo ^ hi;
#endif
}

inline uint64_t read64(const uint8_t* p) {
    uint64_t v;
    std::memcpy(&v, p, sizeof(v));
    if constexpr (std::endian::native == std::endian::big) v = std::byteswap(v);
    return v;
}

inline void write64(uint8_t* p, uint64_t v) {
    if constexpr (std::endian::native == std::endian::big) v = std::byteswap(v);
    std::memcpy(p, &v, sizeof(v));
}

} // namespace

void Hash128::stripe(const uint8_t* p) {
    m_a = mum(read64(p) ^ P0, read64(p + 8) ^ m_a);
    m_b = mum(read64(p + 16) ^ P1, read64(p + 24) ^ m_b);
}

void Hash128::update(const void* data, size_t size) {
    const auto* p = static_cast<const uint8_t*>(data);
    m_total += size;
    if (m_fill != 0) {   // finish the stripe a previous update began
        const size_t take = size < STRIPE - m_fill ? size : STRIPE - m_fill;
        std::memcpy(m_buffer + m_fill, p, take);
        m_fill += take;
        p += take;
        size -= take;
        if (m_fill < STRIPE) return;
        stripe(m_buffer);
        m_fill = 0;
    }
    for (; size >= STRIPE; p += STRIPE, size -= STRIPE) stripe(p);   // whole stripes straight from the input
    std::memcpy(m_buffer, p, size);
    m_fill = size;
}

CacheKey Hash128::finish() {
    // the rest, zero-padded (the length tells "ab" from "ab\0"), then both lanes and the length mixed into each half
    std::memset(m_buffer + m_fill, 0, STRIPE - m_fill);
    stripe(m_buffer);
    const uint64_t h0 = mum(m_a ^ P2, m_b ^ P3 ^ m_total);
    const uint64_t h1 = mum(m_b ^ P0 ^ std::rotl(m_total, 32), m_a ^ P1);
    CacheKey out;
    write64(out.data(), mum(h0 ^ P1, h1 ^ P2));
    write64(out.data() + 8, mum(h1 ^ P3, h0 ^ P0) ^ h0);
    return out;
}

CacheKey Hash128::hash(const void* data, size_t size) {
    Hash128 h;
    h.update(data, size);
    return h.finish();
}

} // namespace fool
