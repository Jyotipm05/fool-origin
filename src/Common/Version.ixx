/**
 * @file Version.ixx
 * @brief Package version parsing, comparison, and requirement matching (shared by manifests and compile-time `@if`).
 */

module;

#include <compare>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

export module fool.version;

export namespace fool {

/// A package version: `MAJOR.MINOR.PATCH`, missing parts 0.
struct Version {
    // 1. Member variables FIRST
    uint64_t m_major{0};
    uint64_t m_minor{0};
    uint64_t m_patch{0};

    // 2. Member functions
    [[nodiscard]] std::string to_string() const;
    friend auto operator<=>(const Version&, const Version&) = default;
};

/// Reads `1`, `1.4` or `1.4.2` (plain numbers, no leading zeros); nothing on anything else.
std::optional<Version> parse_version(std::string_view text);

/// One comparison of a requirement (`>=1.4.0`).
struct VersionComparator {
    enum class Op : uint8_t { Eq, Gt, Ge, Lt, Le };

    // 1. Member variables FIRST
    Op m_op{Op::Eq};
    Version m_version;

    // 2. Member functions
    [[nodiscard]] bool matches(const Version& version) const;
};

/// A dependency's version requirement, as the comparisons that must all hold; none accepts any version.
struct VersionReq {
    // 1. Member variables FIRST
    std::vector<VersionComparator> m_all;

    // 2. Member functions
    [[nodiscard]] bool any() const { return m_all.empty(); }
    [[nodiscard]] bool matches(const Version& version) const;
};

/// Reads a requirement (`*`, `1.4`, `1.*`, `=1.4.2`, `^1.4`, `~1.4.2`, `>=1.2, <2`); false with `error` set when it cannot.
bool parse_requirement(std::string_view text, VersionReq& out, std::string& error);

/// Whether the version `actual` satisfies `requirement` (see parse_requirement): empty or `*` accepts anything, a plain
/// number is a prefix (`1` matches `1.4.2`, `1.4` does not match `1.5.0`). A requirement or version that cannot be read
/// matches nothing (except an empty requirement).
bool version_matches(std::string_view requirement, std::string_view actual);

} // namespace fool
