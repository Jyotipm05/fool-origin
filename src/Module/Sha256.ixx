/**
 * @file Sha256.ixx
 * @brief Module fool.sha256: standalone streaming SHA-256 (FIPS 180-4) and hex formatting.
 * @details Separated from fool.bmi so fool_pkg (manifests, resolver, lock checksums) has no frontend dependencies.
 */

module;

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

export module fool.sha256;

export namespace fool {

/// 256-bit digest.
using Digest = std::array<uint8_t, 32>;

/**
 * @class Sha256
 * @brief Streaming SHA-256 (FIPS 180-4). No external dependencies.
 */
class Sha256 {
    // 1. Member variables FIRST
    uint32_t m_state[8];
    uint8_t m_block[64];
    uint64_t m_total{0};
    size_t m_fill{0};

public:
    // 2. Constructors and Destructors in the MIDDLE
    Sha256();
    ~Sha256() = default;

    // 3. Member functions LAST
    void update(const void* data, size_t size);
    void update(std::string_view text) { update(text.data(), text.size()); }
    /// Finalizes and returns the digest. The object must not be updated afterwards.
    [[nodiscard]] Digest finish();

    [[nodiscard]] static Digest hash(const void* data, size_t size);
    [[nodiscard]] static Digest hash(std::string_view text) { return hash(text.data(), text.size()); }

private:
    void process_block(const uint8_t* block);
};

/// Lower-case hexadecimal rendering of a digest or key (two characters per byte).
[[nodiscard]] std::string to_hex(std::span<const uint8_t> digest);

} // namespace fool
