//
// Created by jmbab on 05-11-2026.
//

/**
 * @file Lexer.ixx
 * @brief Module interface for the Fool lexical analyzer.
 */

module;

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

export module fool.lexer;

import fool.common;
import fool.diagnostics;

export namespace fool {

/**
 * @enum TokenKind
 * @brief Complete set of lexical tokens for the Fool programming language.
 */
enum class TokenKind : uint16_t {
    Eof,
    Invalid,

    // Identifiers & Literals
    Identifier,
    IntegerLiteral,
    FloatLiteral,
    StringLiteral,

    // Keywords
    KwImport,        ///< 'import'
    KwModule,        ///< 'module'
    KwPub,           ///< 'pub'
    KwPriv,          ///< 'priv' a struct member usable only in its file unit (struct members are public otherwise)
    KwMod,           ///< 'mod' a declaration or member usable in every file of its module
    KwPkg,           ///< 'pkg' a declaration or member usable in every module of its package
    KwMut,           ///< 'mut' a field that stays changeable through a const object (`mut lock: Mutex;`), C++'s `mutable`
    KwNamespace,     ///< 'namespace'
    KwClass,         ///< 'class'
    KwInterface,     ///< 'interface' a nominal set of functions a type promises by listing it in its header
    KwRuleset,       ///< 'ruleset' a compile-time condition on types, met structurally (like a C++ concept)
    KwBlueprint,     ///< 'blueprint'
    KwEnum,          ///< 'enum'
    KwFn,            ///< 'fn'
    KwAsync,         ///< 'async'
    KwAwait,         ///< 'await'
    KwThis,          ///< 'this' explicit receiver parameter
    KwVar,           ///< 'var'
    KwConst,         ///< 'const' Rust-like immutability
    KwConstx,        ///< 'constx' C++ constexpr / Rust const
    KwRef,           ///< 'ref'
    KwReturn,        ///< 'return'
    KwIf,            ///< 'if'
    KwElse,          ///< 'else'
    KwFor,           ///< 'for'
    KwIn,            ///< 'in'
    KwTrue,          ///< 'true'
    KwFalse,         ///< 'false'
    KwNull,          ///< 'null' (the empty optional)
    KwAs,            ///< 'as' explicit cast
    KwWhile,         ///< 'while'
    KwMatch,         ///< 'match'
    KwStruct,        ///< 'struct' plain data aggregate
    KwBreak,         ///< 'break'
    KwContinue,      ///< 'continue'
    KwTry,           ///< 'try'
    KwCatch,         ///< 'catch'

    // Directives & Punctuation
    Hash,            ///< '#' directive prefix
    HashImport,      ///< '#import' module import directive
    HashFriend,      ///< '#friend': removed (D5); lexed only to report it
    HashGrant,       ///< '#grant': removed (D5); lexed only to report it
    Question,        ///< '?' optional type suffix
    At,              ///< '@' compile-time attribute directive marker
    Dollar,          ///< '$' derive-style directive marker ($serialize)
    OpenParen,       ///< '('
    CloseParen,      ///< ')'
    OpenBrace,       ///< '{'
    CloseBrace,      ///< '}'
    OpenBracket,     ///< '['
    CloseBracket,    ///< ']'
    Semicolon,       ///< ';'
    Colon,           ///< ':'
    DoubleColon,     ///< '::'
    Comma,           ///< ','
    Dot,             ///< '.'
    DotDot,          ///< '..'
    Arrow,           ///< '->'
    FatArrow,        ///< '=>' (a `match` arm)
    Equal,           ///< '=' mutable assignment/declaration
    EqualEqual,      ///< '=='
    ExclaimEqual,    ///< '!='
    Less,            ///< '<'
    LessEqual,       ///< '<='
    Greater,         ///< '>'
    GreaterEqual,    ///< '>='
    Plus,            ///< '+'
    Minus,           ///< '-'
    Star,            ///< '*'
    Slash,           ///< '/'
    Ampersand,       ///< '&'
    AmpAmp,          ///< '&&'
    Pipe,            ///< '|'
    PipePipe,        ///< '||'
    Caret,           ///< '^'
    Percent,         ///< '%'
    Bang,            ///< '!' logical not / never type / error type
    LessLess,        ///< '<<' shift left
    GreaterGreater,  ///< '>>' shift right (made by the parser from two adjacent '>': a closing '>>' of generics stays two tokens)
    PlusPlus,        ///< '++' (prefix or postfix)
    MinusMinus,      ///< '--' (prefix or postfix)
    PlusEqual,       ///< '+='
    MinusEqual,      ///< '-='
    StarEqual,       ///< '*='
    SlashEqual,      ///< '/='
    PercentEqual,    ///< '%='
    AmpEqual,        ///< '&='
    PipeEqual,       ///< '|='
    CaretEqual,      ///< '^='
    LessLessEqual,   ///< '<<='
    GreaterGreaterEqual, ///< '>>=' (made by the parser from '>' and an adjacent '>=')

    KwImpl,          ///< 'impl' a block of the methods of one type

    CharLiteral,     ///< 'x' one Unicode scalar value, written as a character or an escape

    KwStatic,        ///< 'static' a member of a type that belongs to the type, not to an object

    KwCtor,          ///< 'ctor' a constructor: builds an object field by field
    KwDtor,          ///< 'dtor' the destructor: runs when the object goes out of scope

    Tilde,           ///< '~' bitwise complement
    DotDotDot,       ///< '...' a type pack (`Ts...`), passing a pack on (`args...`), the C variadic part of an `@extern`
    DotDotEqual,     ///< '..=' a range that includes its end (`a..=b`, `1..=9` in a pattern)
};

/// Appends the UTF-8 bytes of a Unicode scalar value (0..0x10FFFF, not a surrogate; the caller checked).
void append_utf8(std::string& out, uint32_t scalar);

/// Whether the bytes are well-formed UTF-8: no overlong forms, no surrogates, nothing above U+10FFFF, no cut sequence.
[[nodiscard]] bool is_valid_utf8(std::string_view bytes);

/// Decodes the scalar value at the start of `bytes` (valid UTF-8 assumed): its value, and `length` its bytes.
[[nodiscard]] uint32_t decode_utf8(std::string_view bytes, size_t& length);

/// The bytes the body of a string literal (the text between its quotes) stands for. The escapes are `\n \r \t \0 \\ \" \'`,
/// `\xHH` (one byte) and `\u{H...}` (one to six hex digits: a Unicode scalar value, written as UTF-8). Returns false and sets
/// `error` when an escape is not one of these.
[[nodiscard]] bool decode_string_body(std::string_view body, std::string& bytes, std::string& error);

/// The Unicode scalar value that the body of a character literal stands for: exactly one character or one escape. Returns false
/// and sets `error` otherwise.
[[nodiscard]] bool decode_char_body(std::string_view body, uint32_t& scalar, std::string& error);

/// True for '=' and the compound assignments ('+=', '<<=', ...).
[[nodiscard]] constexpr bool is_assignment_token(TokenKind kind) {
    switch (kind) {
        case TokenKind::Equal: case TokenKind::PlusEqual: case TokenKind::MinusEqual: case TokenKind::StarEqual:
        case TokenKind::SlashEqual: case TokenKind::PercentEqual: case TokenKind::AmpEqual: case TokenKind::PipeEqual:
        case TokenKind::CaretEqual: case TokenKind::LessLessEqual: case TokenKind::GreaterGreaterEqual:
            return true;
        default:
            return false;
    }
}

/// The operator a compound assignment applies (`+=` -> '+'); Invalid for the others.
[[nodiscard]] constexpr TokenKind compound_operator(TokenKind kind) {
    switch (kind) {
        case TokenKind::PlusEqual: return TokenKind::Plus;
        case TokenKind::MinusEqual: return TokenKind::Minus;
        case TokenKind::StarEqual: return TokenKind::Star;
        case TokenKind::SlashEqual: return TokenKind::Slash;
        case TokenKind::PercentEqual: return TokenKind::Percent;
        case TokenKind::AmpEqual: return TokenKind::Ampersand;
        case TokenKind::PipeEqual: return TokenKind::Pipe;
        case TokenKind::CaretEqual: return TokenKind::Caret;
        case TokenKind::LessLessEqual: return TokenKind::LessLess;
        case TokenKind::GreaterGreaterEqual: return TokenKind::GreaterGreater;
        default: return TokenKind::Invalid;
    }
}

/**
 * @struct Token
 * @brief Represents a scanned token, carrying an interned symbol handle and source coordinates.
 */
struct Token {
    // 1. Member variables FIRST on top with 'm_' prefix
    TokenKind m_kind{TokenKind::Invalid};
    SymbolID m_symbol_id{INVALID_SYMBOL_ID};
    std::string_view m_raw_lexeme;
    SourceSpan m_span;
    SymbolID m_home{INVALID_SYMBOL_ID};   ///< a name a macro template wrote: the file of the macro, whose module the name is looked up in

    // 2. Constructors in the MIDDLE
    Token() = default;
    Token(TokenKind kind, SymbolID symbol_id, std::string_view raw_lexeme, SourceSpan span)
        : m_kind(kind), m_symbol_id(symbol_id), m_raw_lexeme(raw_lexeme), m_span(span) {}

    // 3. Member functions LAST at the bottom
    [[nodiscard]] TokenKind kind() const { return m_kind; }
    [[nodiscard]] SymbolID symbol_id() const { return m_symbol_id; }
    [[nodiscard]] std::string_view raw_lexeme() const { return m_raw_lexeme; }
    [[nodiscard]] const SourceSpan& span() const { return m_span; }
    [[nodiscard]] bool is(TokenKind k) const { return m_kind == k; }
    [[nodiscard]] bool is_not(TokenKind k) const { return m_kind != k; }
};

const char* token_kind_to_str(TokenKind kind);

/**
 * @class Lexer
 * @brief High-speed zero-copy lexical scanner operating over contiguous UTF-8 character views.
 */
class Lexer {
    // 1. Member variables FIRST on top with 'm_' prefix
    std::string_view m_source;
    std::string_view m_filename;
    size_t m_cursor{0};
    SourceLocation m_loc{1, 1, 0};
    DiagnosticEngine& m_diag;

public:
    // 2. Constructors and Destructors in the MIDDLE
    Lexer(std::string_view source, std::string_view filename, DiagnosticEngine& diag);
    ~Lexer() = default;

    // 3. Member functions LAST at the bottom
    Token next_token();
    std::vector<Token> tokenize_all();

private:
    char peek(size_t ahead = 0) const;
    char advance();
    bool match(char expected);
    void skip_whitespace_and_comments();
    void skip_block_comment();

    Token make_token(TokenKind kind, SourceLocation start);
    Token make_identifier_or_keyword(SourceLocation start);
    Token make_directive(SourceLocation start);
    Token make_number(SourceLocation start);
    Token make_string(SourceLocation start);
    Token make_raw_string(SourceLocation start, bool utf8);
    Token make_char(SourceLocation start);
    Token make_invalid(SourceLocation start, const char* message);

    static TokenKind classify_keyword(std::string_view text);
};

} // namespace fool
