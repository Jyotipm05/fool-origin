//
// Created by jmbab on 05-11-2026.
//
/**
 * @file Lexer.cpp
 * @brief Implementation unit of the Fool lexical scanner.
 */

module;

#include <array>
#include <cctype>
#include <cstring>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

module fool.lexer;

namespace fool {

namespace {

// ASCII classes without the C library's locale lookup (a call per character in the MSVC runtime): bytes >= 0x80 are in none.
constexpr unsigned char IDENT_START = 1, IDENT_CHAR = 2, DIGIT = 4;
constexpr auto CHAR_CLASSES = [] {
    std::array<unsigned char, 256> table{};
    for (int c = 'a'; c <= 'z'; ++c) table[c] = IDENT_START | IDENT_CHAR;
    for (int c = 'A'; c <= 'Z'; ++c) table[c] = IDENT_START | IDENT_CHAR;
    for (int c = '0'; c <= '9'; ++c) table[c] = IDENT_CHAR | DIGIT;
    table['_'] = IDENT_START | IDENT_CHAR;
    return table;
}();
bool is_ident_start(char c) { return (CHAR_CLASSES[static_cast<unsigned char>(c)] & IDENT_START) != 0; }
bool is_ident_char(char c) { return (CHAR_CLASSES[static_cast<unsigned char>(c)] & IDENT_CHAR) != 0; }
bool is_digit(char c) { return (CHAR_CLASSES[static_cast<unsigned char>(c)] & DIGIT) != 0; }

} // namespace

const char* token_kind_to_str(TokenKind kind) {
    switch (kind) {
        case TokenKind::Eof: return "Eof";
        case TokenKind::Identifier: return "Identifier";
        case TokenKind::IntegerLiteral: return "IntegerLiteral";
        case TokenKind::FloatLiteral: return "FloatLiteral";
        case TokenKind::StringLiteral: return "StringLiteral";
        case TokenKind::KwImport: return "import";
        case TokenKind::KwModule: return "module";
        case TokenKind::KwPub: return "pub";
        case TokenKind::KwPriv: return "priv";
        case TokenKind::KwMod: return "mod";
        case TokenKind::KwPkg: return "pkg";
        case TokenKind::KwMut: return "mut";
        case TokenKind::KwNamespace: return "namespace";
        case TokenKind::KwClass: return "class";
        case TokenKind::KwInterface: return "interface";
        case TokenKind::KwRuleset: return "ruleset";
        case TokenKind::KwBlueprint: return "blueprint";
        case TokenKind::KwEnum: return "enum";
        case TokenKind::KwFn: return "fn";
        case TokenKind::KwAsync: return "async";
        case TokenKind::KwAwait: return "await";
        case TokenKind::KwThis: return "this";
        case TokenKind::KwVar: return "var";
        case TokenKind::KwConst: return "const";
        case TokenKind::KwConstx: return "constx";
        case TokenKind::KwRef: return "ref";
        case TokenKind::KwReturn: return "return";
        case TokenKind::KwIf: return "if";
        case TokenKind::KwElse: return "else";
        case TokenKind::KwFor: return "for";
        case TokenKind::KwIn: return "in";
        case TokenKind::KwTrue: return "true";
        case TokenKind::KwFalse: return "false";
        case TokenKind::KwNull: return "null";
        case TokenKind::KwAs: return "as";
        case TokenKind::KwWhile: return "while";
        case TokenKind::KwMatch: return "match";
        case TokenKind::KwStruct: return "struct";
        case TokenKind::KwBreak: return "break";
        case TokenKind::KwContinue: return "continue";
        case TokenKind::KwTry: return "try";
        case TokenKind::KwCatch: return "catch";
        case TokenKind::Hash: return "#";
        case TokenKind::HashImport: return "#import";
        case TokenKind::HashFriend: return "#friend";
        case TokenKind::HashGrant: return "#grant";
        case TokenKind::At: return "@";
        case TokenKind::Dollar: return "$";
        case TokenKind::Question: return "?";
        case TokenKind::OpenParen: return "(";
        case TokenKind::CloseParen: return ")";
        case TokenKind::OpenBrace: return "{";
        case TokenKind::CloseBrace: return "}";
        case TokenKind::OpenBracket: return "[";
        case TokenKind::CloseBracket: return "]";
        case TokenKind::Semicolon: return ";";
        case TokenKind::Colon: return ":";
        case TokenKind::DoubleColon: return "::";
        case TokenKind::Comma: return ",";
        case TokenKind::Dot: return ".";
        case TokenKind::DotDot: return "..";
        case TokenKind::DotDotDot: return "...";
        case TokenKind::DotDotEqual: return "..=";
        case TokenKind::Arrow: return "->";
        case TokenKind::FatArrow: return "=>";
        case TokenKind::Equal: return "=";
        case TokenKind::EqualEqual: return "==";
        case TokenKind::ExclaimEqual: return "!=";
        case TokenKind::Less: return "<";
        case TokenKind::LessEqual: return "<=";
        case TokenKind::Greater: return ">";
        case TokenKind::GreaterEqual: return ">=";
        case TokenKind::Plus: return "+";
        case TokenKind::Minus: return "-";
        case TokenKind::Star: return "*";
        case TokenKind::Slash: return "/";
        case TokenKind::Ampersand: return "&";
        case TokenKind::AmpAmp: return "&&";
        case TokenKind::Pipe: return "|";
        case TokenKind::PipePipe: return "||";
        case TokenKind::Caret: return "^";
        case TokenKind::Percent: return "%";
        case TokenKind::Bang: return "!";
        case TokenKind::Tilde: return "~";
        case TokenKind::LessLess: return "<<";
        case TokenKind::GreaterGreater: return ">>";
        case TokenKind::PlusPlus: return "++";
        case TokenKind::MinusMinus: return "--";
        case TokenKind::PlusEqual: return "+=";
        case TokenKind::MinusEqual: return "-=";
        case TokenKind::StarEqual: return "*=";
        case TokenKind::SlashEqual: return "/=";
        case TokenKind::PercentEqual: return "%=";
        case TokenKind::AmpEqual: return "&=";
        case TokenKind::PipeEqual: return "|=";
        case TokenKind::CaretEqual: return "^=";
        case TokenKind::LessLessEqual: return "<<=";
        case TokenKind::GreaterGreaterEqual: return ">>=";
        case TokenKind::KwImpl: return "impl";
        case TokenKind::CharLiteral: return "CharLiteral";
        case TokenKind::KwStatic: return "static";
        case TokenKind::KwCtor: return "ctor";
        case TokenKind::KwDtor: return "dtor";
        default: return "Invalid";
    }
}

Lexer::Lexer(std::string_view source, std::string_view filename, DiagnosticEngine& diag)
    : m_source(source), m_filename(filename), m_diag(diag) {
    // A UTF-8 byte order mark (Windows editors write one for "UTF-8 with BOM") is not part of the text. Offsets still count it, so
    // spans keep pointing at the right bytes; the first line still starts at column 1.
    if (m_source.starts_with("\xEF\xBB\xBF")) {
        m_cursor = 3;
        m_loc.m_offset = 3;
    }
}

char Lexer::peek(size_t ahead) const {
    if (m_cursor + ahead >= m_source.size()) return '\0';
    return m_source[m_cursor + ahead];
}

char Lexer::advance() {
    if (m_cursor >= m_source.size()) return '\0';
    char current = m_source[m_cursor++];
    m_loc.m_offset++;
    if (current == '\n') {
        m_loc.m_line++;
        m_loc.m_column = 1;
    } else {
        m_loc.m_column++;
    }
    return current;
}

bool Lexer::match(char expected) {
    if (peek() == expected) {
        advance();
        return true;
    }
    return false;
}

void Lexer::skip_whitespace_and_comments() {
    while (m_cursor < m_source.size()) {
        char c = peek();
        if (c == ' ' || c == '\t' || c == '\r') {
            ++m_cursor;   // not a line break: one column on
            ++m_loc.m_offset;
            ++m_loc.m_column;
        } else if (c == '\n') {
            advance();
        } else if (c == '/' && peek(1) == '/') {
            // to the line break (left for the loop) or the end; a comment holds no line break, so only the column moves
            const void* line_end = std::memchr(m_source.data() + m_cursor, '\n', m_source.size() - m_cursor);
            const size_t end = line_end == nullptr ? m_source.size() : static_cast<size_t>(static_cast<const char*>(line_end) - m_source.data());
            const size_t length = end - m_cursor;
            m_cursor = end;
            m_loc.m_offset += static_cast<uint32_t>(length);
            m_loc.m_column += static_cast<uint32_t>(length);
        } else if (c == '/' && peek(1) == '*') {
            skip_block_comment();
        } else {
            break;
        }
    }
}

void Lexer::skip_block_comment() {
    SourceLocation start = m_loc;
    advance(); // '/'
    advance(); // '*'
    int depth = 1; // block comments nest
    while (depth > 0) {
        if (m_cursor >= m_source.size()) {
            m_diag.error(SourceSpan{start, m_loc}, "P0001", "unterminated block comment");
            return;
        }
        if (peek() == '/' && peek(1) == '*') {
            advance(); advance();
            ++depth;
        } else if (peek() == '*' && peek(1) == '/') {
            advance(); advance();
            --depth;
        } else {
            advance();
        }
    }
}

Token Lexer::make_invalid(SourceLocation start, const char* message) {
    Token tok = make_token(TokenKind::Invalid, start);
    m_diag.error(tok.m_span, "P0002", std::string(message) + " '" + std::string(tok.m_raw_lexeme) + "'");
    return tok;
}

Token Lexer::make_token(TokenKind kind, SourceLocation start) {
    size_t length = m_loc.m_offset - start.m_offset;
    std::string_view lexeme = m_source.substr(start.m_offset, length);
    return Token{kind, INVALID_SYMBOL_ID, lexeme, SourceSpan{start, m_loc}};
}

TokenKind Lexer::classify_keyword(std::string_view text) {
    // every keyword is 2 to 9 lowercase letters: most identifiers are out at once
    if (text.size() < 2 || text.size() > 9 || text[0] < 'a' || text[0] > 'w') return TokenKind::Identifier;
    if (text == "import")    return TokenKind::KwImport;
    if (text == "module")    return TokenKind::KwModule;
    if (text == "pub")       return TokenKind::KwPub;
    if (text == "priv")      return TokenKind::KwPriv;
    if (text == "mod")       return TokenKind::KwMod;
    if (text == "pkg")       return TokenKind::KwPkg;
    if (text == "mut")       return TokenKind::KwMut;
    if (text == "namespace") return TokenKind::KwNamespace;
    if (text == "class")     return TokenKind::KwClass;
    if (text == "interface")   return TokenKind::KwInterface;
    if (text == "ruleset")     return TokenKind::KwRuleset;
    if (text == "blueprint") return TokenKind::KwBlueprint;
    if (text == "enum")      return TokenKind::KwEnum;
    if (text == "fn")        return TokenKind::KwFn;
    if (text == "async")     return TokenKind::KwAsync;
    if (text == "await")     return TokenKind::KwAwait;
    if (text == "this")      return TokenKind::KwThis;
    if (text == "var")       return TokenKind::KwVar;
    if (text == "const")     return TokenKind::KwConst;
    if (text == "constx")    return TokenKind::KwConstx;
    if (text == "ref")       return TokenKind::KwRef;
    if (text == "return")    return TokenKind::KwReturn;
    if (text == "if")        return TokenKind::KwIf;
    if (text == "else")      return TokenKind::KwElse;
    if (text == "for")       return TokenKind::KwFor;
    if (text == "in")        return TokenKind::KwIn;
    if (text == "true")      return TokenKind::KwTrue;
    if (text == "false")     return TokenKind::KwFalse;
    if (text == "null")      return TokenKind::KwNull;
    if (text == "as")        return TokenKind::KwAs;
    if (text == "while")     return TokenKind::KwWhile;
    if (text == "match")     return TokenKind::KwMatch;
    if (text == "struct")    return TokenKind::KwStruct;
    if (text == "break")     return TokenKind::KwBreak;
    if (text == "continue")  return TokenKind::KwContinue;
    if (text == "try")       return TokenKind::KwTry;
    if (text == "catch")     return TokenKind::KwCatch;
    if (text == "impl")      return TokenKind::KwImpl;
    if (text == "static")    return TokenKind::KwStatic;
    if (text == "ctor")      return TokenKind::KwCtor;
    if (text == "dtor")      return TokenKind::KwDtor;
    return TokenKind::Identifier;
}

Token Lexer::make_identifier_or_keyword(SourceLocation start) {
    // an identifier holds no line break: the cursor and the column move together
    size_t end = m_cursor;
    while (end < m_source.size() && is_ident_char(m_source[end])) ++end;
    const size_t run = end - m_cursor;
    m_cursor = end;
    m_loc.m_offset += static_cast<uint32_t>(run);
    m_loc.m_column += static_cast<uint32_t>(run);
    size_t length = m_loc.m_offset - start.m_offset;
    std::string_view lexeme = m_source.substr(start.m_offset, length);
    if (lexeme == "u8" && peek() == '"') {   // `u8"text"`: a string literal of valid UTF-8 (type Utf8View)
        advance();
        return make_string(start);
    }
    if ((lexeme == "r" || lexeme == "u8r") && (peek() == '"' || peek() == '#')) {   // `r"C:\dir"`, `r#"say "hi""#`: no escapes
        return make_raw_string(start, lexeme == "u8r");
    }
    TokenKind kind = classify_keyword(lexeme);
    SymbolID sym = StringInterner::get().intern(lexeme);
    return Token{kind, sym, lexeme, SourceSpan{start, m_loc}};
}

Token Lexer::make_directive(SourceLocation start) {
    while (is_ident_start(peek())) {
        advance();
    }
    size_t length = m_loc.m_offset - start.m_offset;
    std::string_view directive = m_source.substr(start.m_offset, length);
    if (directive == "#import") {
        return Token{TokenKind::HashImport, INVALID_SYMBOL_ID, directive, SourceSpan{start, m_loc}};
    }
    if (directive == "#friend") {
        return Token{TokenKind::HashFriend, INVALID_SYMBOL_ID, directive, SourceSpan{start, m_loc}};
    }
    if (directive == "#grant") {
        return Token{TokenKind::HashGrant, INVALID_SYMBOL_ID, directive, SourceSpan{start, m_loc}};
    }
    return Token{TokenKind::Hash, INVALID_SYMBOL_ID, directive, SourceSpan{start, m_loc}};
}

Token Lexer::make_number(SourceLocation start) {
    // Radix prefixes: 0x.. / 0b.. (the first digit was already consumed by next_token)
    if (m_source[start.m_offset] == '0' && (peek() == 'x' || peek() == 'X')) {
        advance();
        if (!std::isxdigit(static_cast<unsigned char>(peek()))) {
            return make_invalid(start, "hexadecimal literal has no digits:");
        }
        while (std::isxdigit(static_cast<unsigned char>(peek())) || (peek() == '_' && std::isxdigit(static_cast<unsigned char>(peek(1))))) advance();
        return make_token(TokenKind::IntegerLiteral, start);
    }
    if (m_source[start.m_offset] == '0' && (peek() == 'b' || peek() == 'B')) {
        advance();
        if (peek() != '0' && peek() != '1') {
            return make_invalid(start, "binary literal has no digits:");
        }
        while (peek() == '0' || peek() == '1' || (peek() == '_' && (peek(1) == '0' || peek(1) == '1'))) advance();
        return make_token(TokenKind::IntegerLiteral, start);
    }

    // `_` separates digits (`1_000_000`) only between two of them: `10_km` is the number 10 and the suffix `_km`
    const auto digits = [&] {
        while (is_digit(peek()) || (peek() == '_' && is_digit(peek(1)))) advance();
    };
    bool is_float = false;
    digits();
    if (peek() == '.' && is_digit(peek(1))) {
        is_float = true;
        advance(); // consume '.'
        digits();
    }
    // an exponent, as in C: `2e10`, `1.5e-3`, `6.02E+23` (a float literal; `e` and digits is never a suffix)
    if ((peek() == 'e' || peek() == 'E') && (is_digit(peek(1)) || ((peek(1) == '+' || peek(1) == '-') && is_digit(peek(2))))) {
        is_float = true;
        advance();   // 'e'
        if (peek() == '+' || peek() == '-') advance();
        digits();
    }
    return make_token(is_float ? TokenKind::FloatLiteral : TokenKind::IntegerLiteral, start);
}

Token Lexer::make_string(SourceLocation start) {
    while (peek() != '"' && peek() != '\0') {
        if (peek() == '\\') advance();
        advance();
    }
    if (peek() == '"') {
        advance();
        Token token = make_token(TokenKind::StringLiteral, start);
        // The escapes are checked here, and a `u8"..."` literal must be valid UTF-8 once they are decoded.
        const bool utf8 = token.m_raw_lexeme.starts_with("u8");
        const std::string_view body = token.m_raw_lexeme.substr(utf8 ? 3 : 1, token.m_raw_lexeme.size() - (utf8 ? 4 : 2));
        std::string bytes;
        std::string error;
        if (!decode_string_body(body, bytes, error)) {
            m_diag.error(token.m_span, "P0003", error);
        } else if (utf8 && !is_valid_utf8(bytes)) {
            m_diag.error(token.m_span, "P0003", "a u8 string literal must be valid UTF-8 (use \\u{...} for a character, not a lone \\x byte of a sequence that is cut)");
        }
        return token;
    }
    m_diag.error(SourceSpan{start, m_loc}, "P0003", "unterminated string literal");
    return make_token(TokenKind::Invalid, start);
}

/// `r"..."` / `r#"..."#` (any number of `#`, the same after the closing quote) and `u8r"..."`: the text as written, with no escapes,
/// over as many lines as it takes (a line end is `\n`, also in a file saved with `\r\n`). The token is spelled as the plain literal
/// of the same bytes (`"C:\\dir"`), so what reads string literals after the lexer reads this one too.
Token Lexer::make_raw_string(SourceLocation start, bool utf8) {
    size_t hashes = 0;
    while (peek() == '#') {
        advance();
        ++hashes;
    }
    if (peek() != '"') {
        m_diag.error(SourceSpan{start, m_loc}, "P0004", "a raw string is r\"...\" or r#\"...\"# (as many '#' after it as before)");
        Token token = make_token(TokenKind::StringLiteral, start);   // an empty string, so that one mistake is reported once
        token.m_raw_lexeme = utf8 ? "u8\"\"" : "\"\"";
        return token;
    }
    advance();
    std::string spelled = utf8 ? "u8\"" : "\"";
    std::string bytes;
    while (true) {
        if (m_cursor >= m_source.size()) {
            m_diag.error(SourceSpan{start, m_loc}, "P0004", "unterminated raw string literal: it ends with '\"'" +
                                                   (hashes == 0 ? std::string() : " and " + std::string(hashes, '#')));
            Token token = make_token(TokenKind::StringLiteral, start);
            token.m_raw_lexeme = utf8 ? "u8\"\"" : "\"\"";
            return token;
        }
        const char c = m_source[m_cursor];
        if (c == '"') {
            size_t closing = 0;
            while (closing < hashes && m_cursor + 1 + closing < m_source.size() && m_source[m_cursor + 1 + closing] == '#') ++closing;
            if (closing == hashes) {
                for (size_t i = 0; i <= hashes; ++i) advance();
                break;
            }
        }
        advance();
        if (c == '\r' && m_cursor < m_source.size() && m_source[m_cursor] == '\n') continue;   // `\r\n` is one line end, `\n`
        bytes += c;
        if (c == '\\' || c == '"') spelled += '\\';
        if (c == '\n') spelled += "\\n";
        else if (c == '\r') spelled += "\\r";
        else if (c == '\t') spelled += "\\t";
        else if (c == '\0') spelled += "\\0";
        else spelled += c;
    }
    spelled += '"';
    Token token = make_token(TokenKind::StringLiteral, start);
    token.m_raw_lexeme = StringInterner::get().resolve(StringInterner::get().intern(spelled));
    if (utf8 && !is_valid_utf8(bytes)) m_diag.error(token.m_span, "P0004", "a u8 string literal must be valid UTF-8");
    return token;
}

Token Lexer::make_char(SourceLocation start) {
    while (peek() != '\'' && peek() != '\0' && peek() != '\n') {
        if (peek() == '\\') advance();
        advance();
    }
    if (peek() != '\'') {
        m_diag.error(SourceSpan{start, m_loc}, "P0005", "unterminated character literal");
        return make_token(TokenKind::Invalid, start);
    }
    advance();
    Token token = make_token(TokenKind::CharLiteral, start);
    uint32_t scalar = 0;
    std::string error;
    if (!decode_char_body(token.m_raw_lexeme.substr(1, token.m_raw_lexeme.size() - 2), scalar, error)) m_diag.error(token.m_span, "P0005", error);
    return token;
}

Token Lexer::next_token() {
    skip_whitespace_and_comments();
    SourceLocation start = m_loc;
    if (m_cursor >= m_source.size()) {
        return Token{TokenKind::Eof, INVALID_SYMBOL_ID, "", SourceSpan{start, start}};
    }

    char c = advance();
    if (c == '#') return make_directive(start);
    if (is_ident_start(c)) return make_identifier_or_keyword(start);
    if (is_digit(c)) return make_number(start);

    switch (c) {
        case '@': return make_token(TokenKind::At, start);
        case '$': return make_token(TokenKind::Dollar, start);
        case '?': return make_token(TokenKind::Question, start);
        case '(': return make_token(TokenKind::OpenParen, start);
        case ')': return make_token(TokenKind::CloseParen, start);
        case '{': return make_token(TokenKind::OpenBrace, start);
        case '}': return make_token(TokenKind::CloseBrace, start);
        case '[': return make_token(TokenKind::OpenBracket, start);
        case ']': return make_token(TokenKind::CloseBracket, start);
        case ';': return make_token(TokenKind::Semicolon, start);
        case ',': return make_token(TokenKind::Comma, start);
        case '+':
            if (match('+')) return make_token(TokenKind::PlusPlus, start);
            return make_token(match('=') ? TokenKind::PlusEqual : TokenKind::Plus, start);
        case '*': return make_token(match('=') ? TokenKind::StarEqual : TokenKind::Star, start);
        case '/': return make_token(match('=') ? TokenKind::SlashEqual : TokenKind::Slash, start);
        case '%': return make_token(match('=') ? TokenKind::PercentEqual : TokenKind::Percent, start);
        case '^': return make_token(match('=') ? TokenKind::CaretEqual : TokenKind::Caret, start);
        case '&':
            if (match('&')) return make_token(TokenKind::AmpAmp, start);
            return make_token(match('=') ? TokenKind::AmpEqual : TokenKind::Ampersand, start);
        case '|':
            if (match('|')) return make_token(TokenKind::PipePipe, start);
            return make_token(match('=') ? TokenKind::PipeEqual : TokenKind::Pipe, start);
        case '"': return make_string(start);
        case '\'': return make_char(start);
        case ':': {
            if (match(':')) return make_token(TokenKind::DoubleColon, start);
            return make_token(TokenKind::Colon, start);
        }
        case '.':
            if (!match('.')) return make_token(TokenKind::Dot, start);
            if (match('.')) return make_token(TokenKind::DotDotDot, start);
            return make_token(match('=') ? TokenKind::DotDotEqual : TokenKind::DotDot, start);
        case '-':
            if (match('>')) return make_token(TokenKind::Arrow, start);
            if (match('-')) return make_token(TokenKind::MinusMinus, start);
            return make_token(match('=') ? TokenKind::MinusEqual : TokenKind::Minus, start);
        case '=':
            if (match('>')) return make_token(TokenKind::FatArrow, start);
            return make_token(match('=') ? TokenKind::EqualEqual : TokenKind::Equal, start);
        case '~': return make_token(TokenKind::Tilde, start);
        case '!': return make_token(match('=') ? TokenKind::ExclaimEqual : TokenKind::Bang, start);
        case '<':
            if (match('<')) return make_token(match('=') ? TokenKind::LessLessEqual : TokenKind::LessLess, start);
            return make_token(match('=') ? TokenKind::LessEqual : TokenKind::Less, start);
        case '>': return make_token(match('=') ? TokenKind::GreaterEqual : TokenKind::Greater, start);
        default: break;
    }
    return make_invalid(start, "unexpected character");
}

std::vector<Token> Lexer::tokenize_all() {
    std::vector<Token> tokens;
    tokens.reserve(m_source.size() / 4 + 16);   // about a token for every 4 to 6 bytes of source
    while (true) {
        Token tok = next_token();
        tokens.push_back(tok);
        if (tok.m_kind == TokenKind::Eof) break;
    }
    return tokens;
}

// ---------------------------------------------------------------------------------------------
// UTF-8 and the escapes of string and character literals
// ---------------------------------------------------------------------------------------------

void append_utf8(std::string& out, uint32_t scalar) {
    if (scalar < 0x80) {
        out += static_cast<char>(scalar);
    } else if (scalar < 0x800) {
        out += static_cast<char>(0xC0 | (scalar >> 6));
        out += static_cast<char>(0x80 | (scalar & 0x3F));
    } else if (scalar < 0x10000) {
        out += static_cast<char>(0xE0 | (scalar >> 12));
        out += static_cast<char>(0x80 | ((scalar >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (scalar & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (scalar >> 18));
        out += static_cast<char>(0x80 | ((scalar >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((scalar >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (scalar & 0x3F));
    }
}

namespace {

/// The length of the well-formed UTF-8 sequence at the start of `bytes`, or 0 when it is not well-formed.
size_t utf8_sequence_length(std::string_view bytes) {
    if (bytes.empty()) return 0;
    const auto at = [&](size_t i) { return static_cast<unsigned char>(bytes[i]); };
    const unsigned char lead = at(0);
    if (lead < 0x80) return 1;
    size_t length = 0;
    unsigned char low = 0x80;    // the range allowed for the second byte (excludes overlong forms and surrogates)
    unsigned char high = 0xBF;
    if (lead >= 0xC2 && lead <= 0xDF) {
        length = 2;
    } else if (lead >= 0xE0 && lead <= 0xEF) {
        length = 3;
        if (lead == 0xE0) low = 0xA0;
        if (lead == 0xED) high = 0x9F;
    } else if (lead >= 0xF0 && lead <= 0xF4) {
        length = 4;
        if (lead == 0xF0) low = 0x90;
        if (lead == 0xF4) high = 0x8F;
    } else {
        return 0;
    }
    if (bytes.size() < length) return 0;
    if (at(1) < low || at(1) > high) return 0;
    for (size_t i = 2; i < length; ++i) {
        if (at(i) < 0x80 || at(i) > 0xBF) return 0;
    }
    return length;
}

} // namespace

bool is_valid_utf8(std::string_view bytes) {
    while (!bytes.empty()) {
        const size_t length = utf8_sequence_length(bytes);
        if (length == 0) return false;
        bytes.remove_prefix(length);
    }
    return true;
}

uint32_t decode_utf8(std::string_view bytes, size_t& length) {
    length = utf8_sequence_length(bytes);
    if (length == 0) {
        length = 1;
        return 0xFFFD;
    }
    const auto at = [&](size_t i) { return static_cast<uint32_t>(static_cast<unsigned char>(bytes[i])); };
    switch (length) {
        case 1: return at(0);
        case 2: return ((at(0) & 0x1F) << 6) | (at(1) & 0x3F);
        case 3: return ((at(0) & 0x0F) << 12) | ((at(1) & 0x3F) << 6) | (at(2) & 0x3F);
        default: return ((at(0) & 0x07) << 18) | ((at(1) & 0x3F) << 12) | ((at(2) & 0x3F) << 6) | (at(3) & 0x3F);
    }
}

bool decode_string_body(std::string_view body, std::string& bytes, std::string& error) {
    const auto digit = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
    for (size_t i = 0; i < body.size(); ++i) {
        if (body[i] != '\\') {
            bytes += body[i];
            continue;
        }
        if (++i == body.size()) {
            error = "a literal that ends in a backslash";
            return false;
        }
        switch (body[i]) {
            case 'n': bytes += '\n'; break;
            case 'r': bytes += '\r'; break;
            case 't': bytes += '\t'; break;
            case '0': bytes += '\0'; break;
            case '\\': bytes += '\\'; break;
            case '"': bytes += '"'; break;
            case '\'': bytes += '\''; break;
            case 'x': {
                const int high = i + 1 < body.size() ? digit(body[i + 1]) : -1;
                const int low = i + 2 < body.size() ? digit(body[i + 2]) : -1;
                if (high < 0 || low < 0) {
                    error = "a bad \\x escape (two hex digits follow)";
                    return false;
                }
                bytes += static_cast<char>(high * 16 + low);
                i += 2;
                break;
            }
            case 'u': {
                if (i + 1 >= body.size() || body[i + 1] != '{') {
                    error = "a \\u escape is written \\u{...} with one to six hex digits";
                    return false;
                }
                size_t j = i + 2;
                uint32_t value = 0;
                size_t digits = 0;
                while (j < body.size() && digit(body[j]) >= 0 && digits < 7) {
                    value = value * 16 + static_cast<uint32_t>(digit(body[j]));
                    ++digits;
                    ++j;
                }
                if (j >= body.size() || body[j] != '}' || digits == 0 || digits > 6) {
                    error = "a \\u escape is written \\u{...} with one to six hex digits";
                    return false;
                }
                if (value > 0x10FFFF || (value >= 0xD800 && value <= 0xDFFF)) {
                    error = "\\u{" + std::string(body.substr(i + 2, digits)) + "} is not a Unicode scalar value (not above U+10FFFF, not a surrogate)";
                    return false;
                }
                append_utf8(bytes, value);
                i = j;
                break;
            }
            default:
                error = std::string("unknown escape '\\") + body[i] + "'";
                return false;
        }
    }
    return true;
}

bool decode_char_body(std::string_view body, uint32_t& scalar, std::string& error) {
    if (body.empty()) {
        error = "an empty character literal";
        return false;
    }
    std::string bytes;
    if (!decode_string_body(body, bytes, error)) return false;
    size_t length = 0;
    if (!is_valid_utf8(bytes)) {
        error = "a character literal must be one valid UTF-8 character";
        return false;
    }
    scalar = decode_utf8(bytes, length);
    if (length != bytes.size()) {
        error = "a character literal holds exactly one character (a string is written with double quotes)";
        return false;
    }
    return true;
}

} // namespace fool
