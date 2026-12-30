/**
 * @file ParserMacro.cpp
 * @brief Parser: macro attributes, macro calls, macro definitions and fragment parsing (split out of ParserDecl.cpp).
 */

module;

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

module fool.parser;

namespace fool {

bool Parser::at_macro_call() const {
    if (!check(TokenKind::Dollar) || peek().m_kind != TokenKind::Identifier || peek(2).m_kind != TokenKind::OpenParen) return false;
    return StringInterner::get().resolve(peek().m_symbol_id) != "serialize";
}

bool Parser::at_macro_attribute() const {
    if (!check(TokenKind::Dollar) || peek().m_kind != TokenKind::OpenBracket || peek(2).m_kind != TokenKind::Identifier) return false;
    return StringInterner::get().resolve(peek(2).m_symbol_id) != "serialize";
}

void Parser::skip_macro_attribute(MacroPosition position) {
    const size_t begin = m_cursor;
    const SourceLocation start = current().m_span.m_start;
    advance(); // '$'
    const SymbolID name = peek().m_symbol_id;
    int depth = 0;
    while (!is_at_end()) {
        const TokenKind kind = current().m_kind;
        if (kind == TokenKind::OpenParen || kind == TokenKind::OpenBracket || kind == TokenKind::OpenBrace) ++depth;
        if (kind == TokenKind::CloseParen || kind == TokenKind::CloseBracket || kind == TokenKind::CloseBrace) --depth;
        advance();
        if (depth == 0) break;
    }
    if (depth != 0) {
        error(SourceSpan{start, previous_end()}, "P0038", "unclosed '$[': it needs a matching ']'");
        return;
    }
    if (m_current_module != nullptr) {
        m_current_module->m_macro_calls.push_back(MacroCallSite{name, begin, m_cursor, position, SourceSpan{start, previous_end()}});
    }
}

bool Parser::at_macro_definition() const {
    return check_identifier("macro") && peek().m_kind == TokenKind::Identifier && peek(2).m_kind == TokenKind::OpenParen;
}

void Parser::skip_macro_call(MacroPosition position) {
    const size_t begin = m_cursor;
    const SourceLocation start = current().m_span.m_start;
    advance(); // '$'
    const Token name = advance();
    if (!check(TokenKind::OpenParen)) {
        error_here("P0039", "a macro call is written '$" + std::string(StringInterner::get().resolve(name.m_symbol_id)) + "(arguments)'");
        return;
    }
    int depth = 0;
    while (!is_at_end()) {
        const TokenKind kind = current().m_kind;
        if (kind == TokenKind::OpenParen || kind == TokenKind::OpenBracket || kind == TokenKind::OpenBrace) ++depth;
        if (kind == TokenKind::CloseParen || kind == TokenKind::CloseBracket || kind == TokenKind::CloseBrace) --depth;
        advance();
        if (depth == 0) break;
    }
    if (depth != 0) {
        error(SourceSpan{start, previous_end()}, "P0039", "unclosed macro call '$" + std::string(StringInterner::get().resolve(name.m_symbol_id)) + "(': it needs a matching ')'");
        return;
    }
    if (m_current_module != nullptr) {
        m_current_module->m_macro_calls.push_back(MacroCallSite{name.m_symbol_id, begin, m_cursor, position, SourceSpan{start, previous_end()}});
    }
}

void Parser::parse_macro_definition(bool is_pub, size_t begin, bool is_pkg, bool is_mod) {
    const SourceLocation start = m_tokens[begin].m_span.m_start;
    advance(); // 'macro'
    // The first parse of a file is silent, and the definitions are gone from the second: keep what is wrong with them for the expansion to report.
    struct ProblemKeeper {
        std::function<void()> m_keep;
        ~ProblemKeeper() { m_keep(); }
    };
    const size_t diagnostics_before = m_diag.diagnostics().size();
    const ProblemKeeper keeper{[&] {
        if (m_current_module == nullptr) return;
        const auto& all = m_diag.diagnostics();
        for (size_t k = diagnostics_before; k < all.size(); ++k) {
            if (all[k].m_severity == Severity::Error) m_current_module->m_macro_problems.emplace_back(all[k].m_span, all[k].m_message, all[k].m_code);
        }
    }};
    MacroDef def;
    def.m_is_pub = is_pub;
    def.m_is_pkg = is_pkg;
    def.m_is_mod = is_mod;
    def.m_begin = begin;
    def.m_name = advance().m_symbol_id;
    advance(); // '('

    auto kind_named = [](std::string_view text) -> std::optional<MacroKind> {
        if (text == "expr") return MacroKind::Expr;
        if (text == "stmt") return MacroKind::Stmt;
        if (text == "block") return MacroKind::Block;
        if (text == "type") return MacroKind::Type;
        if (text == "ident") return MacroKind::Ident;
        if (text == "path") return MacroKind::Path;
        if (text == "literal") return MacroKind::Literal;
        if (text == "item") return MacroKind::Item;
        if (text == "tokens") return MacroKind::Tokens;
        if (text == "nested") return MacroKind::Nested;
        return std::nullopt;
    };

    bool broken = false;
    while (!check(TokenKind::CloseParen) && !is_at_end()) {
        MacroParam param;
        const Token name = consume(TokenKind::Identifier, "Expected a macro parameter name");
        if (name.m_kind == TokenKind::Invalid) { broken = true; break; }
        param.m_name = name.m_symbol_id;
        param.m_span = name.m_span;
        if (consume(TokenKind::Colon, "Expected ':' and the kind of the argument after a macro parameter name").m_kind == TokenKind::Invalid) { broken = true; break; }
        const Token kind = consume(TokenKind::Identifier, "Expected the kind of the argument (expr, stmt, block, type, ident, path, literal, item, tokens or nested)");
        if (kind.m_kind == TokenKind::Invalid) { broken = true; break; }
        if (const auto known = kind_named(StringInterner::get().resolve(kind.m_symbol_id))) {
            param.m_kind = *known;
        } else {
            error(kind.m_span, "P0040", "unknown macro argument kind '" + std::string(StringInterner::get().resolve(kind.m_symbol_id)) +
                               "' (expr, stmt, block, type, ident, path, literal, item, tokens or nested)");
        }
        if (match(TokenKind::DotDotDot)) {
            param.m_arity = MacroArity::Many;
        } else if (match(TokenKind::Question)) {
            param.m_arity = MacroArity::Optional;
        }
        if (match(TokenKind::Equal)) {
            param.m_has_default = true;
            int depth = 0;
            while (!is_at_end()) {
                const TokenKind k = current().m_kind;
                if (depth == 0 && (k == TokenKind::Comma || k == TokenKind::CloseParen)) break;
                if (k == TokenKind::OpenParen || k == TokenKind::OpenBracket || k == TokenKind::OpenBrace) ++depth;
                if (k == TokenKind::CloseParen || k == TokenKind::CloseBracket || k == TokenKind::CloseBrace) --depth;
                param.m_default.push_back(advance());
            }
            if (param.m_default.empty()) error(param.m_span, "P0040", "Expected a default value after '='");
        }
        if (!def.m_params.empty() && def.m_params.back().m_arity == MacroArity::Many) {
            error(param.m_span, "P0040", "a list parameter ('" + std::string(StringInterner::get().resolve(def.m_params.back().m_name)) +
                                "...') must be the last parameter");
        }
        for (const MacroParam& other : def.m_params) {
            if (other.m_name == param.m_name) error(param.m_span, "P0040", "macro parameter '" + std::string(StringInterner::get().resolve(param.m_name)) + "' is declared twice");
        }
        def.m_params.push_back(std::move(param));
        if (!match(TokenKind::Comma)) break;
    }
    if (broken || consume(TokenKind::CloseParen, "Expected ')' after the macro parameters").m_kind == TokenKind::Invalid) {
        synchronize_declaration();
        return;
    }

    if (consume(TokenKind::Arrow, "Expected '->' and the result kind (expr, stmts, items, members or type) of the macro").m_kind == TokenKind::Invalid) {
        synchronize_declaration();
        return;
    }
    const Token result = consume(TokenKind::Identifier, "Expected the result kind of the macro (expr, stmts, items, members or type)");
    if (result.m_kind == TokenKind::Invalid) {
        synchronize_declaration();
        return;
    }
    const std::string_view result_text = StringInterner::get().resolve(result.m_symbol_id);
    if (result_text == "expr") def.m_result = MacroResult::Expr;
    else if (result_text == "stmts") def.m_result = MacroResult::Stmts;
    else if (result_text == "items") def.m_result = MacroResult::Items;
    else if (result_text == "members") def.m_result = MacroResult::Members;
    else if (result_text == "type") def.m_result = MacroResult::Type;
    else error(result.m_span, "P0040", "unknown macro result kind '" + std::string(result_text) + "' (expr, stmts, items, members or type)");

    if (check(TokenKind::KwFor)) {
        // `-> expr for Tensor`: the macro that turns `var x: Tensor = { ... };` into an expression
        const Token for_token = advance();
        const Token type_name = consume(TokenKind::Identifier, "Expected the name of the type after 'for'");
        if (type_name.m_kind == TokenKind::Invalid) {
            synchronize_declaration();
            return;
        }
        def.m_brace_for = type_name.m_symbol_id;
        const auto& params = def.m_params;
        const bool shape_ok = def.m_result == MacroResult::Expr && !params.empty() && params.size() <= 2 &&
                              params.back().m_kind == MacroKind::Nested && params.back().m_arity == MacroArity::One &&
                              (params.size() == 1 || (params.front().m_kind == MacroKind::Type && params.front().m_arity == MacroArity::One));
        if (!shape_ok) {
            error(for_token.m_span, "P0040", "a macro 'for " + std::string(StringInterner::get().resolve(type_name.m_symbol_id)) +
                                    "' produces 'expr' and takes the braces as its last parameter: '(init: nested)' or '(ty: type, init: nested)'");
            def.m_brace_for = INVALID_SYMBOL_ID;
        }
    }
    if (!check(TokenKind::OpenBrace)) {
        error_here("P0040", "Expected '{' to start the template of the macro");
        synchronize_declaration();
        return;
    }
    advance(); // '{'
    int depth = 1;
    while (!is_at_end()) {
        const TokenKind k = current().m_kind;
        if (k == TokenKind::OpenBrace) ++depth;
        if (k == TokenKind::CloseBrace && --depth == 0) break;
        def.m_template.push_back(advance());
    }
    if (depth != 0) {
        error(SourceSpan{start, previous_end()}, "P0040", "the template of macro '" + std::string(StringInterner::get().resolve(def.m_name)) + "' is not closed: it needs a matching '}'");
        return;
    }
    advance(); // '}'
    def.m_end = m_cursor;
    def.m_span = SourceSpan{start, previous_end()};
    if (m_current_module != nullptr) m_current_module->m_macros.push_back(std::move(def));
}

bool Parser::fits_fragment(std::vector<Token> tokens, MacroKind kind, Arena& arena, std::string& problem) {
    const SourceLocation end = tokens.empty() ? SourceLocation{} : tokens.back().m_span.m_end;
    tokens.push_back(Token{TokenKind::Eof, INVALID_SYMBOL_ID, "", SourceSpan{end, end}});
    const size_t count = tokens.size() - 1;
    auto is_name = [](const Token& t) { return t.m_kind == TokenKind::Identifier; };
    switch (kind) {
        case MacroKind::Tokens: return true;
        case MacroKind::Nested: {
            // `{ a, b }` where each element is an expression or another `{ ... }`, to any depth
            std::function<bool(size_t, size_t)> group = [&](size_t open, size_t close_at) -> bool {
                // tokens[open] is `{`, tokens[close_at] its `}`
                size_t start = open + 1;
                if (start == close_at) {
                    problem = "has an empty '{ }' (every row needs at least one value)";
                    return false;
                }
                int depth = 0;
                for (size_t i = start; i <= close_at; ++i) {
                    const TokenKind k = tokens[i].m_kind;
                    const bool last = i == close_at;
                    if (!last) {
                        if (k == TokenKind::OpenParen || k == TokenKind::OpenBracket || k == TokenKind::OpenBrace) ++depth;
                        if (k == TokenKind::CloseParen || k == TokenKind::CloseBracket || k == TokenKind::CloseBrace) --depth;
                    }
                    if (!last && !(depth == 0 && k == TokenKind::Comma)) continue;
                    if (i == start) {
                        problem = "has an empty element (a stray ',')";
                        return false;
                    }
                    if (tokens[start].m_kind == TokenKind::OpenBrace) {
                        // a nested row must span the whole element
                        int d = 0;
                        size_t row_close = start;
                        for (; row_close < i; ++row_close) {
                            const TokenKind c = tokens[row_close].m_kind;
                            if (c == TokenKind::OpenParen || c == TokenKind::OpenBracket || c == TokenKind::OpenBrace) ++d;
                            if (c == TokenKind::CloseParen || c == TokenKind::CloseBracket || c == TokenKind::CloseBrace) { if (--d == 0) break; }
                        }
                        if (row_close + 1 != i) {
                            problem = "has something after a nested '{ ... }' that is not a ',' ";
                            return false;
                        }
                        if (!group(start, row_close)) return false;
                    } else {
                        std::vector<Token> leaf(tokens.begin() + static_cast<std::ptrdiff_t>(start), tokens.begin() + static_cast<std::ptrdiff_t>(i));
                        std::string leaf_problem;
                        if (!fits_fragment(std::move(leaf), MacroKind::Expr, arena, leaf_problem)) {
                            problem = "has a value that is not an expression";
                            return false;
                        }
                    }
                    start = i + 1;
                    if (start == close_at) return true;   // a trailing comma
                }
                return true;
            };
            if (count < 2 || tokens[0].m_kind != TokenKind::OpenBrace || tokens[count - 1].m_kind != TokenKind::CloseBrace) {
                problem = "is not a '{ ... }' (braces nested to any depth, with an expression at each innermost place)";
                return false;
            }
            int d = 0;
            for (size_t i = 0; i + 1 < count; ++i) {   // the first '{' must be closed by the last '}'
                const TokenKind c = tokens[i].m_kind;
                if (c == TokenKind::OpenParen || c == TokenKind::OpenBracket || c == TokenKind::OpenBrace) ++d;
                if (c == TokenKind::CloseParen || c == TokenKind::CloseBracket || c == TokenKind::CloseBrace) --d;
                if (d == 0) {
                    problem = "is not one '{ ... }'";
                    return false;
                }
            }
            return group(0, count - 1);
        }
        case MacroKind::Ident:
            if (count == 1 && is_name(tokens[0])) return true;
            problem = "is not a single name";
            return false;
        case MacroKind::Literal: {
            size_t at = 0;
            if (count == 2 && tokens[0].m_kind == TokenKind::Minus) at = 1;
            const TokenKind k = tokens[at].m_kind;
            const bool literal = k == TokenKind::IntegerLiteral || k == TokenKind::FloatLiteral || k == TokenKind::StringLiteral ||
                                 k == TokenKind::CharLiteral || k == TokenKind::KwTrue || k == TokenKind::KwFalse;
            if (literal && count == at + 1 && (at == 0 || k == TokenKind::IntegerLiteral || k == TokenKind::FloatLiteral)) return true;
            problem = "is not a literal (a number, string, character, true or false)";
            return false;
        }
        case MacroKind::Path: {
            size_t i = 0;
            bool ok = count > 0 && is_name(tokens[0]);
            while (ok && i + 1 < count) {
                const TokenKind sep = tokens[i + 1].m_kind;
                ok = (sep == TokenKind::Colon || sep == TokenKind::DoubleColon) && i + 2 < count && is_name(tokens[i + 2]);
                i += 2;
            }
            if (ok && i + 1 == count) return true;
            problem = "is not a path (names joined by ':' or '::')";
            return false;
        }
        default: break;
    }

    DiagnosticEngine scratch;
    scratch.set_echo(false);
    Parser parser(std::move(tokens), arena, scratch);
    parser.m_current_module = arena.create<ModuleAST>();
    bool parsed = false;
    switch (kind) {
        case MacroKind::Expr: parsed = parser.parse_expression() != nullptr; problem = "is not an expression"; break;
        case MacroKind::Type: parsed = parser.parse_type() != nullptr; problem = "is not a type"; break;
        case MacroKind::Block:
            parsed = parser.check(TokenKind::OpenBrace) && parser.parse_block() != nullptr;
            problem = "is not a block ('{ ... }')";
            break;
        case MacroKind::Stmt: parsed = parser.parse_statement() != nullptr; problem = "is not a statement (one statement, with its ';')"; break;
        case MacroKind::Item: parsed = parser.parse_declaration() != nullptr; problem = "is not a declaration"; break;
        default: break;
    }
    return parsed && !scratch.has_errors() && parser.is_at_end();
}

ExprNode* Parser::parse_expression_fragment(std::vector<Token> tokens, Arena& arena, std::string& problem) {
    if (tokens.empty()) {
        problem = "is empty";
        return nullptr;
    }
    const SourceLocation end = tokens.back().m_span.m_end;
    tokens.push_back(Token{TokenKind::Eof, INVALID_SYMBOL_ID, "", SourceSpan{end, end}});
    DiagnosticEngine scratch;
    scratch.set_echo(false);
    Parser parser(std::move(tokens), arena, scratch);
    parser.m_current_module = arena.create<ModuleAST>();
    ExprNode* expression = parser.parse_expression();
    if (expression == nullptr || scratch.has_errors() || !parser.is_at_end()) {
        problem = "is not an expression";
        return nullptr;
    }
    return expression;
}

} // namespace fool
