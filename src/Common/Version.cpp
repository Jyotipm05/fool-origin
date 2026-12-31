/**
 * @file Version.cpp
 * @brief Implementation of package version parsing, comparison, and requirement matching.
 */

module;

#include <algorithm>
#include <cctype>
#include <compare>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

module fool.version;

namespace fool {

namespace {

std::string_view trim_version(std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) text.remove_suffix(1);
    return text;
}

/// Reads the dot-separated numbers of a version; `allow_wildcard` stops at a final `*` part. Returns the number of parts read
/// (1 to 3), or 0 when the text is not a version.
size_t read_version_parts(std::string_view text, uint64_t (&parts)[3], bool allow_wildcard, bool& wildcard) {
    wildcard = false;
    parts[0] = parts[1] = parts[2] = 0;
    size_t count = 0;
    while (true) {
        const size_t dot = text.find('.');
        const std::string_view part = text.substr(0, dot);
        if (allow_wildcard && part == "*" && dot == std::string_view::npos) {
            wildcard = true;
            return count;
        }
        if (count == 3 || part.empty() || part.size() > 18 || (part.size() > 1 && part.front() == '0')) return 0;
        uint64_t value = 0;
        for (const char c : part) {
            if (c < '0' || c > '9') return 0;
            value = value * 10 + static_cast<uint64_t>(c - '0');
        }
        parts[count++] = value;
        if (dot == std::string_view::npos) return count;
        text.remove_prefix(dot + 1);
    }
}

bool is_digits(std::string_view text) {
    return !text.empty() && std::ranges::all_of(text, [](char c) { return c >= '0' && c <= '9'; });
}

/// Splits `1.4.2-rc.1+build.5` into the numbers, the pre-release identifiers and the build metadata. False (with `error`)
/// when the suffix is malformed; a text without `-` or `+` is all `core`.
bool split_suffix(std::string_view text, std::string_view& core, std::vector<std::string>& pre, std::string& build, std::string& error) {
    pre.clear();
    build.clear();
    const size_t plus = text.find('+');
    if (plus != std::string_view::npos) {
        build = std::string(text.substr(plus + 1));
        text = text.substr(0, plus);
        if (build.empty() || !std::ranges::all_of(build, [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '.'; }) ||
            build.front() == '.' || build.back() == '.' || build.find("..") != std::string::npos) {
            error = "'+" + build + "' is not build metadata (letters, digits and '-', in parts separated by '.')";
            return false;
        }
    }
    const size_t dash = text.find('-');
    core = text.substr(0, dash);
    if (dash == std::string_view::npos) return true;
    std::string_view rest = text.substr(dash + 1);
    while (true) {
        const size_t dot = rest.find('.');
        const std::string_view part = rest.substr(0, dot);
        const bool ok = !part.empty() && std::ranges::all_of(part, [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '-'; }) &&
                        !(is_digits(part) && part.size() > 1 && part.front() == '0');
        if (!ok) {
            error = "'-" + std::string(text.substr(dash + 1)) + "' is not a pre-release (letters, digits and '-', in parts separated by '.'; numbers without leading zeros)";
            return false;
        }
        pre.emplace_back(part);
        if (dot == std::string_view::npos) return true;
        rest.remove_prefix(dot + 1);
    }
}

/// Reads a full version with its suffixes for a comparison; `count` gets how many numbers were written (a suffix needs 3).
bool read_full_version(std::string_view text, Version& out, size_t& count, std::string& error) {
    std::string_view core;
    if (!split_suffix(text, core, out.m_pre, out.m_build, error)) return false;
    uint64_t parts[3];
    bool wildcard = false;
    count = read_version_parts(core, parts, false, wildcard);
    if (count == 0) {
        error = "'" + std::string(text) + "' is not a version (expected MAJOR.MINOR.PATCH)";
        return false;
    }
    if ((out.is_prerelease() || !out.m_build.empty()) && count != 3) {
        error = "'" + std::string(text) + "': a pre-release or build part follows all three numbers (MAJOR.MINOR.PATCH-pre)";
        return false;
    }
    out.m_major = parts[0];
    out.m_minor = parts[1];
    out.m_patch = parts[2];
    return true;
}

/// `>=` the version and `<` the version with number `bump` raised by one (numbers after it zero, no pre-release).
void add_bounded(std::vector<VersionComparator>& out, const Version& low, size_t bump) {
    Version high{bump == 0 ? low.m_major + 1 : low.m_major, bump == 1 ? low.m_minor + 1 : (bump > 1 ? low.m_minor : 0),
                 bump == 2 ? low.m_patch + 1 : 0, {}, {}};
    out.push_back({VersionComparator::Op::Ge, low});
    out.push_back({VersionComparator::Op::Lt, std::move(high)});
}

/// One comparison or shorthand of an alternative; false with `error`. A `*` adds nothing and sets `any`.
bool parse_requirement_part(std::string_view text, std::vector<VersionComparator>& out, bool& any, std::string& error) {
    using Op = VersionComparator::Op;
    struct Prefix { const char* text; Op op; };
    static constexpr Prefix kOperators[] = {{">=", Op::Ge}, {"<=", Op::Le}, {">", Op::Gt}, {"<", Op::Lt}, {"=", Op::Eq}};
    Version version;
    size_t count = 0;
    for (const Prefix& prefix : kOperators) {
        if (!text.starts_with(prefix.text)) continue;
        if (!read_full_version(trim_version(text.substr(std::char_traits<char>::length(prefix.text))), version, count, error)) return false;
        out.push_back({prefix.op, std::move(version)});
        return true;
    }
    if (text.starts_with('^') || text.starts_with('~')) {
        const bool caret = text.front() == '^';
        if (!read_full_version(trim_version(text.substr(1)), version, count, error)) return false;
        const uint64_t major = version.m_major;
        const uint64_t minor = version.m_minor;
        if (!caret) {
            add_bounded(out, version, count == 1 ? 0 : 1);
        } else if (major > 0 || count == 1) {
            add_bounded(out, version, 0);
        } else if (minor > 0 || count == 2) {
            add_bounded(out, version, 1);
        } else {
            add_bounded(out, version, 2);
        }
        return true;
    }
    uint64_t parts[3];
    bool wildcard = false;
    if (text.find_first_of("-+") == std::string_view::npos) {
        count = read_version_parts(text, parts, true, wildcard);
        if (count == 0 && wildcard) {   // `*`
            any = true;
            return true;
        }
        if (count != 0 && count < 3) {   // `1` = 1.x, `1.4` = 1.4.x
            add_bounded(out, Version{parts[0], parts[1], parts[2], {}, {}}, count - 1);
            return true;
        }
    }
    if (!read_full_version(text, version, count, error) || count != 3) {
        error = "'" + std::string(text) + "' is not a version requirement (expected for example 1.4, ^1.4.2, ~1.4, >=1.2, <2, ^1.0.0-rc.1, ^1 || ^2 or *)";
        return false;
    }
    out.push_back({Op::Eq, std::move(version)});
    return true;
}

/// Pre-release identifiers: numbers compare as numbers and before words, words by their characters.
std::strong_ordering compare_identifier(const std::string& a, const std::string& b) {
    const bool a_number = is_digits(a);
    const bool b_number = is_digits(b);
    if (a_number && b_number) {
        if (a.size() != b.size()) return a.size() <=> b.size();   // no leading zeros, so longer is larger
        return a.compare(b) <=> 0;
    }
    if (a_number != b_number) return a_number ? std::strong_ordering::less : std::strong_ordering::greater;
    return a.compare(b) <=> 0;
}

} // namespace

std::string Version::to_string() const {
    std::string out = std::to_string(m_major) + "." + std::to_string(m_minor) + "." + std::to_string(m_patch);
    for (size_t i = 0; i < m_pre.size(); ++i) out += (i == 0 ? "-" : ".") + m_pre[i];
    if (!m_build.empty()) out += "+" + m_build;
    return out;
}

std::strong_ordering operator<=>(const Version& a, const Version& b) {
    if (const auto c = a.m_major <=> b.m_major; c != 0) return c;
    if (const auto c = a.m_minor <=> b.m_minor; c != 0) return c;
    if (const auto c = a.m_patch <=> b.m_patch; c != 0) return c;
    if (a.m_pre.empty() != b.m_pre.empty()) return a.m_pre.empty() ? std::strong_ordering::greater : std::strong_ordering::less;   // 1.0.0-rc < 1.0.0
    if (a.m_pre.empty()) return std::strong_ordering::equal;
    const size_t common = std::min(a.m_pre.size(), b.m_pre.size());
    for (size_t i = 0; i < common; ++i) {
        if (const auto c = compare_identifier(a.m_pre[i], b.m_pre[i]); c != 0) return c;
    }
    return a.m_pre.size() <=> b.m_pre.size();
}

std::optional<Version> parse_version(std::string_view text) {
    Version version;
    size_t count = 0;
    std::string error;
    if (!read_full_version(trim_version(text), version, count, error)) return std::nullopt;
    return version;
}

bool VersionComparator::matches(const Version& version) const {
    switch (m_op) {
        case Op::Eq: return version == m_version;
        case Op::Gt: return version > m_version;
        case Op::Ge: return version >= m_version;
        case Op::Lt: return version < m_version;
        case Op::Le: return version <= m_version;
    }
    return false;
}

bool VersionReq::matches(const Version& version) const {
    if (m_any) return !version.is_prerelease();   // `*` takes releases only
    return std::ranges::any_of(m_alternatives, [&](const std::vector<VersionComparator>& all) {
        if (!std::ranges::all_of(all, [&](const VersionComparator& comparator) { return comparator.matches(version); })) return false;
        return !version.is_prerelease() || std::ranges::any_of(all, [&](const VersionComparator& comparator) {
            return comparator.m_version.is_prerelease() && comparator.m_version.same_release(version);
        });
    });
}

bool parse_requirement(std::string_view text, VersionReq& out, std::string& error) {
    out = VersionReq{};
    text = trim_version(text);
    if (text.empty() || text == "*") return true;
    out.m_any = false;
    while (true) {   // the alternatives, separated by `||`
        const size_t bar = text.find("||");
        std::string_view alternative = trim_version(text.substr(0, bar));
        if (alternative.empty()) {
            error = "empty alternative in the version requirement (write `^1.4 || ^2.0`)";
            return false;
        }
        std::vector<VersionComparator> all;
        bool any = false;
        while (true) {
            const size_t comma = alternative.find(',');
            const std::string_view part = trim_version(alternative.substr(0, comma));
            if (part.empty()) {
                error = "empty part in the version requirement";
                return false;
            }
            if (!parse_requirement_part(part, all, any, error)) return false;
            if (comma == std::string_view::npos) break;
            alternative.remove_prefix(comma + 1);
        }
        if (any && all.empty()) out.m_any = true;   // `* || ...`
        out.m_alternatives.push_back(std::move(all));
        if (bar == std::string_view::npos) break;
        text.remove_prefix(bar + 2);
    }
    if (out.m_any) out.m_alternatives.clear();
    return true;
}

bool version_matches(std::string_view requirement, std::string_view actual) {
    VersionReq parsed;
    std::string error;
    if (!parse_requirement(requirement, parsed, error)) return false;
    const std::optional<Version> version = parse_version(actual);
    if (parsed.any()) return !version.has_value() || !version->is_prerelease();   // `*` takes releases (and what cannot be read)
    return version.has_value() && parsed.matches(*version);
}

} // namespace fool
