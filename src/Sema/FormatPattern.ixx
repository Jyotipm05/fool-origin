/**
 * @file FormatPattern.ixx
 * @brief A literal format pattern read while compiling: checked by the type checker, turned into a plan by the lowering.
 *
 * `FormatPattern` of `@std:core` is made from a string literal. The type checker reads the literal here, as `formatInto` reads a
 * pattern at run time (stdlib/core/format.fl: `scanPattern`, `FormatSpec::parse`), and reports what that would stop the program
 * for. The lowering then hands the pattern over already read: a *plan*, a string of steps that `formatInto` follows without
 * searching for braces or parsing specs again.
 *
 * A plan is bytes: `T` offset length (u32 little-endian each): copy those bytes of the pattern; `P`: a value with the plain spec;
 * `H` fill align flags kind width places (bytes, bytes, `+` 1 / `#` 2 / `0` 4, byte, u32, i32): a value with that spec.
 */
module;

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

export module fool.sema:format_pattern;

import fool.lexer;

export namespace fool {

/// One `{}` or `{:spec}`: the fields of `FormatSpec`, as `FormatSpec::parse` sets them.
struct FormatHole {
    std::string m_written;          ///< what is between the braces (`:>8.2`, or empty), for messages
    bool m_plain{true};             ///< `{}`
    char m_fill{' '};
    char m_align{0};
    bool m_plus{false};
    bool m_prefix{false};
    bool m_zero{false};
    uint32_t m_width{0};
    int32_t m_places{-1};
    char m_kind{0};
};

/// A pattern read: its bytes, then text runs (`m_hole` false: `m_offset`, `m_length` in `m_bytes`) and values in order.
struct FormatPatternParse {
    struct Piece {
        bool m_hole{false};
        uint32_t m_offset{0};
        uint32_t m_length{0};
        FormatHole m_spec;
    };

    std::string m_bytes;
    std::vector<Piece> m_pieces;
    size_t m_holes{0};
    std::string m_error;            ///< empty when the pattern is well-formed
    bool m_unreadable{false};       ///< not a literal this reads (a `u8` literal, a bad escape): left to run time
};

namespace format_pattern_detail {
    inline bool is_align(const char c) { return c == '<' || c == '>' || c == '^'; }
    inline bool is_digit(const char c) { return c >= '0' && c <= '9'; }

    /// `FormatSpec::parse`: `[[fill]align][+][#][0][width][.precision][kind]`, with its limits (digits past 100000 are not added).
    inline bool parse_spec(const std::string_view text, FormatHole& out) {
        const size_t n = text.size();
        size_t i = 0;
        if (n >= 2 && is_align(text[1]) && static_cast<unsigned char>(text[0]) < 0x80) {
            out.m_fill = text[0];
            out.m_align = text[1];
            i = 2;
        } else if (n >= 1 && is_align(text[0])) {
            out.m_align = text[0];
            i = 1;
        }
        if (i < n && text[i] == '+') { out.m_plus = true; ++i; }
        if (i < n && text[i] == '#') { out.m_prefix = true; ++i; }
        if (i < n && text[i] == '0') { out.m_zero = true; ++i; }
        while (i < n && is_digit(text[i])) {
            if (out.m_width < 100000) out.m_width = out.m_width * 10 + static_cast<uint32_t>(text[i] - '0');
            ++i;
        }
        if (i < n && text[i] == '.') {
            const size_t start = ++i;
            int32_t digits = 0;
            while (i < n && is_digit(text[i])) {
                if (digits < 100000) digits = digits * 10 + (text[i] - '0');
                ++i;
            }
            if (i == start) return false;
            out.m_places = digits;
        }
        if (i < n && std::string_view("xXboeE?").find(text[i]) != std::string_view::npos) out.m_kind = text[i++];
        return i == n;
    }

    inline void put_u32(std::string& out, const uint32_t value) {
        for (int shift = 0; shift < 32; shift += 8) out += static_cast<char>((value >> shift) & 0xFF);
    }
}

/// Reads a string literal as written (quotes included) the way `formatInto` reads its pattern at run time.
inline FormatPatternParse parse_format_pattern(const std::string_view literal) {
    using namespace format_pattern_detail;
    FormatPatternParse out;
    if (literal.size() < 2 || literal.front() != '"' || literal.back() != '"') {
        out.m_unreadable = true;
        return out;
    }
    std::string error;
    if (!decode_string_body(literal.substr(1, literal.size() - 2), out.m_bytes, error)) {
        out.m_unreadable = true;
        return out;
    }
    const std::string_view text = out.m_bytes;
    const size_t n = text.size();
    size_t run = 0;
    const auto add_run = [&](const size_t from, const size_t to) {
        if (to > from) out.m_pieces.push_back({false, static_cast<uint32_t>(from), static_cast<uint32_t>(to - from), {}});
    };
    for (size_t i = 0; i < n; ++i) {
        const char c = text[i];
        if (c != '{' && c != '}') continue;
        if (i + 1 < n && text[i + 1] == c) {   // `{{` or `}}`: one brace, the first of the two
            add_run(run, i + 1);
            run = i + 2;
            ++i;
            continue;
        }
        if (c == '}') {
            out.m_error = "a '}' without its '{' (write '}}' for a brace)";
            return out;
        }
        const size_t close = text.find('}', i + 1);
        if (close == std::string_view::npos) {
            out.m_error = "a '{' without its '}' (write '{{' for a brace)";
            return out;
        }
        const std::string_view inside = text.substr(i + 1, close - i - 1);
        if (!inside.empty() && inside.front() != ':') {
            out.m_error = "a placeholder is '{}' or '{:spec}', found '{" + std::string(inside) + "}'";
            return out;
        }
        FormatPatternParse::Piece hole;
        hole.m_hole = true;
        hole.m_spec.m_written = std::string(inside);
        hole.m_spec.m_plain = inside.empty();
        if (!inside.empty() && !parse_spec(inside.substr(1), hole.m_spec)) {
            out.m_error = "'{" + std::string(inside) + "}' is not a valid spec";
            return out;
        }
        add_run(run, i);
        out.m_pieces.push_back(std::move(hole));
        ++out.m_holes;
        run = close + 1;
        i = close;
    }
    add_run(run, n);
    return out;
}

/// The plan of a well-formed pattern (see the file comment).
inline std::string encode_format_plan(const FormatPatternParse& parse) {
    using namespace format_pattern_detail;
    std::string plan;
    for (const FormatPatternParse::Piece& piece : parse.m_pieces) {
        if (!piece.m_hole) {
            plan += 'T';
            put_u32(plan, piece.m_offset);
            put_u32(plan, piece.m_length);
        } else if (piece.m_spec.m_plain) {
            plan += 'P';
        } else {
            const FormatHole& s = piece.m_spec;
            plan += 'H';
            plan += s.m_fill;
            plan += s.m_align;
            plan += static_cast<char>((s.m_plus ? 1 : 0) | (s.m_prefix ? 2 : 0) | (s.m_zero ? 4 : 0));
            plan += s.m_kind;
            put_u32(plan, s.m_width);
            put_u32(plan, static_cast<uint32_t>(s.m_places));
        }
    }
    return plan;
}

/// Bytes as a string literal of Fool (quotes included): printable ASCII as it is, the rest as `\xNN`.
inline std::string quote_bytes(const std::string_view bytes) {
    static constexpr char HEX[] = "0123456789abcdef";
    std::string out = "\"";
    for (const char c : bytes) {
        const auto u = static_cast<unsigned char>(c);
        if (u >= 0x20 && u < 0x7F && c != '"' && c != '\\') {
            out += c;
        } else {
            out += "\\x";
            out += HEX[u >> 4];
            out += HEX[u & 0xF];
        }
    }
    out += '"';
    return out;
}

} // namespace fool
