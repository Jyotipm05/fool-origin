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

/// A package version: `MAJOR.MINOR.PATCH`, missing parts 0, then an optional pre-release (`-beta.2`) and build metadata
/// (`+git.9fceb02`), as SemVer 2.0 has them.
struct Version {
    // 1. Member variables FIRST
    uint64_t m_major{0};
    uint64_t m_minor{0};
    uint64_t m_patch{0};
    std::vector<std::string> m_pre;   ///< `-beta.2`: {"beta", "2"}; empty for a release
    std::string m_build;              ///< `+git.9fceb02`: kept and shown, never compared

    // 2. Member functions
    [[nodiscard]] bool is_prerelease() const { return !m_pre.empty(); }
    /// The same `MAJOR.MINOR.PATCH`, whatever follows.
    [[nodiscard]] bool same_release(const Version& other) const {
        return m_major == other.m_major && m_minor == other.m_minor && m_patch == other.m_patch;
    }
    [[nodiscard]] std::string to_string() const;
    /// SemVer precedence: a pre-release comes before its release; identifiers compare numerically when both are numbers,
    /// numbers before words, words by their characters; more identifiers win a tie (`alpha < alpha.1 < beta < rc.1 < (release)`).
    /// Build metadata is ignored, so `1.0.0+a == 1.0.0+b`.
    friend std::strong_ordering operator<=>(const Version& a, const Version& b);
    friend bool operator==(const Version& a, const Version& b) { return (a <=> b) == 0; }
};

/// Reads `1`, `1.4`, `1.4.2`, `1.4.2-rc.1`, `1.4.2+build.5` (plain numbers, no leading zeros; a pre-release or build part
/// needs all three numbers); nothing on anything else.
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

/// A dependency's version requirement: alternatives (`^1.4 || ^2.0`), each a list of comparisons that must all hold.
/// A pre-release version meets an alternative only when one of its comparisons names a pre-release of the same
/// `MAJOR.MINOR.PATCH` (`^1.0.0-beta` accepts `1.0.0-beta.3`; `^1.0` accepts no pre-release), as Cargo and npm do.
struct VersionReq {
    // 1. Member variables FIRST
    std::vector<std::vector<VersionComparator>> m_alternatives;
    bool m_any{true};   ///< `*`, empty, or an alternative that is `*`

    // 2. Member functions
    [[nodiscard]] bool any() const { return m_any; }
    [[nodiscard]] bool matches(const Version& version) const;
};

/// Reads a requirement (`*`, `1.4`, `1.*`, `=1.4.2`, `^1.4`, `~1.4.2`, `>=1.2, <2`, `^1.0.0-rc.1`, `^1.4 || ^2`); false with
/// `error` set when it cannot.
bool parse_requirement(std::string_view text, VersionReq& out, std::string& error);

/// Whether the version `actual` satisfies `requirement` (see parse_requirement): empty or `*` accepts anything, a plain
/// number is a prefix (`1` matches `1.4.2`, `1.4` does not match `1.5.0`). A requirement or version that cannot be read
/// matches nothing (except an empty requirement).
bool version_matches(std::string_view requirement, std::string_view actual);

} // namespace fool
