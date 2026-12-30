/**
 * @file Version.cpp
 * @brief Implementation of package version parsing, comparison, and requirement matching.
 */

module;

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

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

/// `>=` the first `count` parts and `<` the version with part `bump` raised by one (parts after it zero).
void add_bounded(VersionReq& out, const uint64_t (&parts)[3], size_t bump) {
    const Version low{parts[0], parts[1], parts[2]};
    Version high{bump == 0 ? parts[0] + 1 : parts[0], bump == 1 ? parts[1] + 1 : (bump > 1 ? parts[1] : 0),
                 bump == 2 ? parts[2] + 1 : 0};
    out.m_all.push_back({VersionComparator::Op::Ge, low});
    out.m_all.push_back({VersionComparator::Op::Lt, high});
}

bool parse_requirement_part(std::string_view text, VersionReq& out, std::string& error) {
    using Op = VersionComparator::Op;
    struct Prefix { const char* text; Op op; };
    static constexpr Prefix kOperators[] = {{">=", Op::Ge}, {"<=", Op::Le}, {">", Op::Gt}, {"<", Op::Lt}, {"=", Op::Eq}};
    uint64_t parts[3];
    bool wildcard = false;
    for (const Prefix& prefix : kOperators) {
        if (!text.starts_with(prefix.text)) continue;
        const std::string_view rest = trim_version(text.substr(std::char_traits<char>::length(prefix.text)));
        if (read_version_parts(rest, parts, false, wildcard) == 0) {
            error = "'" + std::string(rest) + "' is not a version (expected MAJOR.MINOR.PATCH)";
            return false;
        }
        out.m_all.push_back({prefix.op, Version{parts[0], parts[1], parts[2]}});
        return true;
    }
    if (text.starts_with('^') || text.starts_with('~')) {
        const bool caret = text.front() == '^';
        const std::string_view rest = trim_version(text.substr(1));
        const size_t count = read_version_parts(rest, parts, false, wildcard);
        if (count == 0) {
            error = "'" + std::string(rest) + "' is not a version (expected MAJOR.MINOR.PATCH)";
            return false;
        }
        if (!caret) {
            add_bounded(out, parts, count == 1 ? 0 : 1);
        } else if (parts[0] > 0 || count == 1) {
            add_bounded(out, parts, 0);
        } else if (parts[1] > 0 || count == 2) {
            add_bounded(out, parts, 1);
        } else {
            add_bounded(out, parts, 2);
        }
        return true;
    }
    const size_t count = read_version_parts(text, parts, true, wildcard);
    if (count == 0 && !wildcard) {
        error = "'" + std::string(text) + "' is not a version requirement (expected for example 1.4, ^1.4.2, ~1.4, >=1.2, <2 or *)";
        return false;
    }
    if (count == 0) return true;                       // `*`
    if (count == 3) {
        out.m_all.push_back({Op::Eq, Version{parts[0], parts[1], parts[2]}});
        return true;
    }
    add_bounded(out, parts, count - 1);                // `1` = 1.x, `1.4` = 1.4.x
    return true;
}

} // namespace

std::string Version::to_string() const {
    return std::to_string(m_major) + "." + std::to_string(m_minor) + "." + std::to_string(m_patch);
}

std::optional<Version> parse_version(std::string_view text) {
    uint64_t parts[3];
    bool wildcard = false;
    if (read_version_parts(trim_version(text), parts, false, wildcard) == 0) return std::nullopt;
    return Version{parts[0], parts[1], parts[2]};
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
    return std::ranges::all_of(m_all, [&](const VersionComparator& comparator) { return comparator.matches(version); });
}

bool parse_requirement(std::string_view text, VersionReq& out, std::string& error) {
    out = VersionReq{};
    text = trim_version(text);
    if (text.empty() || text == "*") return true;
    if (text.find("||") != std::string_view::npos) {
        error = "alternatives ('||') in a version requirement are not supported";
        return false;
    }
    while (true) {
        const size_t comma = text.find(',');
        const std::string_view part = trim_version(text.substr(0, comma));
        if (part.empty()) {
            error = "empty part in the version requirement";
            return false;
        }
        if (!parse_requirement_part(part, out, error)) return false;
        if (comma == std::string_view::npos) return true;
        text.remove_prefix(comma + 1);
    }
}

bool version_matches(std::string_view requirement, std::string_view actual) {
    VersionReq parsed;
    std::string error;
    if (!parse_requirement(requirement, parsed, error)) return false;
    if (parsed.any()) return true;
    const std::optional<Version> version = parse_version(actual);
    return version.has_value() && parsed.matches(*version);
}

} // namespace fool
