//
// Created by jmbab on 05-11-2026.
//

/**
 * @file ParserDecl.cpp
 * @brief Parser: module headers, imports, attributes, declarations and statements.
 */

module;

#include <algorithm>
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

namespace {

std::string_view stable_text(std::string_view text) {
    auto& interner = StringInterner::get();
    return interner.resolve(interner.intern(text));
}

std::string describe(const Token& tok) {
    return std::string(tok.m_raw_lexeme.empty() ? token_kind_to_str(tok.m_kind) : tok.m_raw_lexeme);
}

/// True for identifiers and keywords: module path segments may spell keywords (e.g. std::async).
bool is_name_token(const Token& tok) {
    if (tok.m_raw_lexeme.empty()) return false;
    char c = tok.m_raw_lexeme.front();
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

bool is_operator_token(TokenKind k) {
    switch (k) {
        case TokenKind::EqualEqual:
        case TokenKind::ExclaimEqual:
        case TokenKind::Less:
        case TokenKind::LessEqual:
        case TokenKind::Greater:
        case TokenKind::GreaterEqual:
        case TokenKind::Plus:
        case TokenKind::Minus:
        case TokenKind::Star:
        case TokenKind::Slash:
        case TokenKind::Percent:
        case TokenKind::Ampersand:
        case TokenKind::Pipe:
        case TokenKind::Caret:
        case TokenKind::Bang:
        case TokenKind::Tilde:
        case TokenKind::LessLess:
        case TokenKind::PlusPlus:     // `fn operator++(this &self)`: `++it` and `it++` of a class
        case TokenKind::MinusMinus:
        case TokenKind::PlusEqual:
        case TokenKind::MinusEqual:
        case TokenKind::StarEqual:
        case TokenKind::SlashEqual:
        case TokenKind::PercentEqual:
        case TokenKind::AmpEqual:
        case TokenKind::PipeEqual:
        case TokenKind::CaretEqual:
        case TokenKind::LessLessEqual:
            return true;
        default:
            return false;
    }
}

bool starts_declaration(TokenKind k) {
    switch (k) {
        case TokenKind::KwFn:
        case TokenKind::KwAsync:
        case TokenKind::KwClass:
        case TokenKind::KwImpl:
        case TokenKind::KwStruct:
        case TokenKind::KwInterface:
        case TokenKind::KwRuleset:
        case TokenKind::KwBlueprint:
        case TokenKind::KwEnum:
        case TokenKind::KwModule:
        case TokenKind::KwVar:
        case TokenKind::KwConst:
        case TokenKind::KwConstx:
        case TokenKind::HashImport:
        case TokenKind::HashFriend:
        case TokenKind::HashGrant:
        case TokenKind::At:
        case TokenKind::Dollar:
        case TokenKind::Eof:
            return true;
        default:
            return false;
    }
}

} // namespace

// ---------------------------------------------------------------------------------------------
// Module level
// ---------------------------------------------------------------------------------------------

ModuleAST* Parser::parse_module() {
    auto* module_ast = m_arena.create<ModuleAST>();
    m_current_module = module_ast;
    module_ast->m_span.m_start = current().m_span.m_start;
    collect_import_aliases();

    while (!is_at_end()) {
        size_t before = m_cursor;
        if (check(TokenKind::KwModule)) {
            parse_module_header();
        } else if (check(TokenKind::Hash) && current().m_raw_lexeme == "#params") {
            parse_params_directive();
        } else if (check(TokenKind::Hash) && current().m_raw_lexeme == "#prefix") {
            parse_prefix_directive();
        } else if (check(TokenKind::KwImpl)) {
            parse_impl(module_ast);
        } else if (DeclNode* decl = parse_declaration()) {
            module_ast->m_declarations.push_back(decl);
        }
        if (m_cursor == before) advance(); // guarantee forward progress after an error
    }
    module_ast->m_span.m_end = current().m_span.m_end;
    return module_ast;
}

std::string Parser::parse_module_path() {
    std::string path;
    if (!is_name_token(current())) {
        error_here("Expected module name, found '" + describe(current()) + "'");
        return path;
    }
    path = std::string(advance().m_raw_lexeme);
    while ((check(TokenKind::Colon) || check(TokenKind::DoubleColon)) && is_name_token(peek())) {
        if (check(TokenKind::DoubleColon)) error_here("write module names with single ':' separators, e.g. 'std:core', not '::'");
        advance();
        path += ":";
        path += std::string(advance().m_raw_lexeme);
    }
    return path;
}

void Parser::parse_module_header() {
    // `module` lines are gone: a file's module is its path (`net/http.fl` is `net:http`). The line is read only to say what to
    // write instead, and is otherwise ignored.
    const Token keyword = current();
    advance(); // 'module'
    const std::string path = parse_module_path();
    std::string part;
    if (check(TokenKind::OpenBracket)) {
        const SymbolID id = parse_part_name("module " + path);
        if (id != INVALID_SYMBOL_ID) part = std::string(StringInterner::get().resolve(id));
    }
    std::vector<ModuleParam> params;
    if (match(TokenKind::Less)) {
        params = parse_param_list(TokenKind::Greater);
        consume(TokenKind::Greater, "Expected '>' to close module parameter list");
    }
    consume(TokenKind::Semicolon, "Expected ';' after module declaration");

    std::string message = "'module' lines are gone: a file's module is named by its path, so remove 'module " + path +
                          (part.empty() ? "" : "[" + part + "]") + (params.empty() ? "" : "<...>") + ";'";
    if (!part.empty()) message += "; a part is a file named '<module>." + part + ".fl' beside its module's files";
    if (!params.empty()) {
        message += "; write its parameters as '#params " +
                   join(params, ", ", [](const ModuleParam& param) { return std::string(StringInterner::get().resolve(param.m_name)) + " = ..."; }) +
                   ";' in the module's main file (its .fo, else its .fl)";
    }
    error(keyword.m_span, message);
}

std::vector<ModuleParam> Parser::parse_param_list(TokenKind close) {
    std::vector<ModuleParam> params;
    while (!check(close) && !is_at_end()) {
        Token pname = consume(TokenKind::Identifier, "Expected module parameter name");
        if (pname.m_kind == TokenKind::Invalid) break;
        ModuleParam param{pname.m_symbol_id, nullptr};
        if (match(TokenKind::Equal)) {
            param.m_default_value = close == TokenKind::Greater ? parse_angle_expression() : parse_expression();
            if (param.m_default_value == nullptr) break;
        }
        params.push_back(param);
        if (!match(TokenKind::Comma)) break;
    }
    return params;
}

void Parser::parse_prefix_directive() {
    const Token directive = advance();   // '#prefix'
    const Token name = advance();
    if (!is_name_token(name)) {
        error(name.m_span, "Expected the module's prefix after '#prefix', found '" + describe(name) + "'");
        synchronize_declaration();
        return;
    }
    consume(TokenKind::Semicolon, "Expected ';' after '#prefix " + std::string(name.m_raw_lexeme) + "'");
    if (m_current_module->m_prefix != INVALID_SYMBOL_ID) {
        error(directive.m_span, "a file has one '#prefix'");
        return;
    }
    m_current_module->m_prefix = StringInterner::get().intern(std::string(name.m_raw_lexeme));
    m_current_module->m_prefix_span = SourceSpan{directive.m_span.m_start, name.m_span.m_end};
}

void Parser::parse_params_directive(bool record) {
    const Token directive = advance();   // '#params'
    std::vector<ModuleParam> params = parse_param_list(TokenKind::Semicolon);
    consume(TokenKind::Semicolon, "Expected ';' after '#params'");
    if (!record) return;
    if (params.empty()) {
        error(directive.m_span, "'#params' names no parameter: write 'NAME = default', e.g. '#params FAST = 0;'");
        return;
    }
    if (m_seen_params) {
        error(directive.m_span, "a file has one '#params': write all its parameters there ('#params A = 0, B = 1;')");
        return;
    }
    m_seen_params = true;
    if (!m_current_module->m_parameters.empty()) {
        error(directive.m_span, "this file's 'module' line already gives template parameters: write them only in '#params'");
        return;
    }
    m_current_module->m_parameters = std::move(params);
    // Placement errors point here: the span of the module line, or of `#params` in a file that has none.
    if (m_current_module->m_module_name == INVALID_SYMBOL_ID) m_current_module->m_module_span = span_from(directive.m_span.m_start);
}

SymbolID Parser::parse_part_name(const std::string& before) {
    advance();   // '['
    if (check(TokenKind::CloseBracket)) {
        error_here("'" + before + "[]' names no part: write one name in the brackets, e.g. '" + before + "[parse]'");
        advance();
        return INVALID_SYMBOL_ID;
    }
    if (!is_name_token(current())) {
        error_here("Expected a part name after '" + before + "[', found '" + describe(current()) + "'");
        return INVALID_SYMBOL_ID;
    }
    const std::string name(advance().m_raw_lexeme);
    if (check(TokenKind::Colon) || check(TokenKind::DoubleColon)) {
        error_here("a part name is one name, not a path: '" + before + "[" + name + "]'");
        while (!check(TokenKind::CloseBracket) && !check(TokenKind::Semicolon) && !is_at_end()) advance();
    }
    consume(TokenKind::CloseBracket, "Expected ']' after the part name");
    return StringInterner::get().intern(name);
}

std::string Parser::parse_import_path(ImportDeclNode& imp) {
    std::string spelling;
    auto bad = [&](const std::string& message) {
        error_here(message);
        return std::string();
    };
    if (check(TokenKind::OpenBracket)) {
        // `[parse]`: a part of the importing file's own module
        const SymbolID part = parse_part_name("#import ");
        if (part == INVALID_SYMBOL_ID) return std::string();
        imp.m_root = ImportRoot::Part;
        imp.m_segments.push_back(part);
        return "[" + std::string(StringInterner::get().resolve(part)) + "]";
    }
    if (check(TokenKind::At)) {
        // `@std:` `@src:` `@lib:` `@sup:` (may repeat) `@pack:name:`
        while (check(TokenKind::At)) {
            advance();
            if (!is_name_token(current())) return bad("Expected an import root after '@' (std, src, lib, sup or pack)");
            const std::string root(advance().m_raw_lexeme);
            if (root == "std") imp.m_root = ImportRoot::Std;
            else if (root == "src") imp.m_root = ImportRoot::Src;
            else if (root == "lib") imp.m_root = ImportRoot::Lib;
            else if (root == "sup") imp.m_root = ImportRoot::Sup;
            else if (root == "pack") imp.m_root = ImportRoot::Pack;
            else return bad("unknown import root '@" + root + "' (expected @std, @src, @lib, @sup or @pack)");
            if (check(TokenKind::DoubleColon)) return bad("write import paths with single ':' separators, e.g. '@" + root + ":name'");
            if (!match(TokenKind::Colon)) return bad("Expected ':' after '@" + root + "'");
            spelling += "@" + root + ":";
            if (imp.m_root == ImportRoot::Sup) { ++imp.m_up; continue; }
            if (imp.m_root == ImportRoot::Pack) {
                if (!is_name_token(current())) return bad("Expected a package name after '@pack:'");
                imp.m_pack = StringInterner::get().intern(std::string(advance().m_raw_lexeme));
                spelling += std::string(StringInterner::get().resolve(imp.m_pack));
                if (!match(TokenKind::Colon)) return spelling; // the package's root
                spelling += ":";
            }
            break;
        }
    } else if (check(TokenKind::Colon)) {
        // `:c:users:me` a drive path
        advance();
        if (!is_name_token(current()) || current().m_raw_lexeme.size() != 1) return bad("Expected a drive letter in ':c:path'");
        imp.m_root = ImportRoot::Drive;
        imp.m_drive = StringInterner::get().intern(std::string(advance().m_raw_lexeme));
        if (!match(TokenKind::Colon)) return bad("Expected ':' after the drive letter");
        spelling += ":" + std::string(StringInterner::get().resolve(imp.m_drive)) + ":";
    }
    if (!is_name_token(current())) return bad("Expected a path after '#import', found '" + describe(current()) + "'");
    while (true) {
        const std::string segment(advance().m_raw_lexeme);
        imp.m_segments.push_back(StringInterner::get().intern(segment));
        spelling += segment;
        if (check(TokenKind::DoubleColon)) return bad("write import paths with single ':' separators, e.g. '@std:core', not '::'");
        if (check(TokenKind::Colon) && is_name_token(peek())) {
            advance();
            spelling += ":";
            continue;
        }
        break;
    }
    return spelling;
}

void Parser::collect_import_aliases() {
    // Types and `::` paths are written with the alias in this file, and every other part of the compiler knows them by the name
    // they were declared with: rename them here, where the syntax says that a name is a type or a path.
    for (size_t i = 0; i + 1 < m_tokens.size(); ++i) {
        if (m_tokens[i].m_kind != TokenKind::HashImport || m_tokens[i + 1].m_kind != TokenKind::OpenBrace) continue;
        std::vector<SymbolID> names;
        size_t at = i + 2;
        for (; at < m_tokens.size() && m_tokens[at].m_kind != TokenKind::CloseBrace; ++at) {
            if (m_tokens[at].m_kind == TokenKind::Comma) continue;
            names.push_back(StringInterner::get().intern(std::string(m_tokens[at].m_raw_lexeme)));
        }
        if (at + 2 >= m_tokens.size() || m_tokens[at + 1].m_kind != TokenKind::KwAs || m_tokens[at + 2].m_kind != TokenKind::OpenBrace) continue;
        size_t index = 0;
        for (at += 3; at < m_tokens.size() && m_tokens[at].m_kind != TokenKind::CloseBrace; ++at) {
            if (m_tokens[at].m_kind == TokenKind::Comma) continue;
            if (index < names.size()) {
                const SymbolID alias = StringInterner::get().intern(std::string(m_tokens[at].m_raw_lexeme));
                m_import_aliases[alias] = names[index];
                if (alias != names[index]) m_import_hidden[names[index]] = alias;
            }
            ++index;
        }
    }
}

SymbolID Parser::unaliased(SymbolID name, const SourceSpan& span) {
    if (m_import_aliases.empty()) return name;
    // `#import {Color} as {Colour}`: the file writes `Colour` (unless `Color` is also the alias of another name).
    if (const auto hidden = m_import_hidden.find(name); hidden != m_import_hidden.end() && !m_import_aliases.contains(name)) {
        error(span, "'" + std::string(StringInterner::get().resolve(name)) + "' is imported as '" +
                    std::string(StringInterner::get().resolve(hidden->second)) + "' in this file; write '" +
                    std::string(StringInterner::get().resolve(hidden->second)) + "'");
        return name;
    }
    const auto found = m_import_aliases.find(name);
    return found == m_import_aliases.end() ? name : found->second;
}

ImportDeclNode* Parser::parse_import() {
    advance(); // '#import'
    auto* import_decl = m_arena.create<ImportDeclNode>();
    if (check(TokenKind::Star) && peek().m_kind == TokenKind::Identifier && peek().m_raw_lexeme == "from") {
        // `* from path`: every `pub` name of the path, unqualified
        advance();
        advance();
        import_decl->m_star = true;
    } else if (match(TokenKind::OpenBrace)) {
        // `{a, b} from path`
        import_decl->m_selective = true;
        while (!check(TokenKind::CloseBrace) && !is_at_end()) {
            if (!is_name_token(current())) {
                error_here("Expected a name to import, found '" + describe(current()) + "'");
                break;
            }
            import_decl->m_names.push_back(StringInterner::get().intern(std::string(advance().m_raw_lexeme)));
            if (!match(TokenKind::Comma)) break;
        }
        consume(TokenKind::CloseBrace, "Expected '}' after the imported names");
        if (import_decl->m_names.empty()) error_here("'#import { }' names nothing to import");
        import_decl->m_aliases.assign(import_decl->m_names.size(), INVALID_SYMBOL_ID);
        if (match(TokenKind::KwAs)) {
            // `as {x, y}`: the first aliases rename the first names; names without an alias keep theirs
            if (consume(TokenKind::OpenBrace, "Expected '{' and the new names after 'as'").m_kind != TokenKind::Invalid) {
                size_t index = 0;
                while (!check(TokenKind::CloseBrace) && !is_at_end()) {
                    if (!is_name_token(current())) {
                        error_here("Expected a new name for an imported name, found '" + describe(current()) + "'");
                        break;
                    }
                    const Token alias = advance();
                    if (index >= import_decl->m_names.size()) {
                        error(alias.m_span, "'as {...}' has more names than '{...}' has imported names");
                    } else {
                        const SymbolID alias_id = StringInterner::get().intern(std::string(alias.m_raw_lexeme));
                        for (size_t other = 0; other < import_decl->m_names.size(); ++other) {
                            const SymbolID taken = import_decl->m_aliases[other] != INVALID_SYMBOL_ID ? import_decl->m_aliases[other] : import_decl->m_names[other];
                            if (other != index && taken == alias_id) error(alias.m_span, "'" + std::string(alias.m_raw_lexeme) + "' names two of the imports");
                        }
                        import_decl->m_aliases[index] = alias_id;
                    }
                    ++index;
                    if (!match(TokenKind::Comma)) break;
                }
                consume(TokenKind::CloseBrace, "Expected '}' after the new names");
                if (index == 0) error_here("'as { }' names nothing");
            }
        }
        if (check(TokenKind::Identifier) && current().m_raw_lexeme == "from") {
            advance();
        } else {
            error_here("Expected 'from' after the imported names");
        }
    }
    const std::string path = parse_import_path(*import_decl);
    if (path.empty()) {
        synchronize_declaration();
        return nullptr;
    }
    import_decl->m_module_path = StringInterner::get().intern(path);
    if (check(TokenKind::Dot) && import_decl->m_root != ImportRoot::Part) {
        // `#import net:http.parse;` names a part file: parts are imported only by their own module, as `#import [parse];`.
        error_here("'" + path + "." + std::string(peek(1).m_raw_lexeme) + "' names a part of the module '" + path +
                   "': only the module's own files import it, as '#import [" + std::string(peek(1).m_raw_lexeme) + "];'; import '" + path + "' instead");
        synchronize_declaration();
        return nullptr;
    }

    if (match(TokenKind::Less)) {
        while (!check(TokenKind::Greater) && !is_at_end()) {
            ImportArg arg;
            arg.m_span.m_start = current().m_span.m_start;
            Token name = consume(TokenKind::Identifier, "Expected template argument name");
            if (name.m_kind == TokenKind::Invalid) break;
            arg.m_name = name.m_symbol_id;
            consume(TokenKind::Equal, "Expected '=' after template argument name");
            arg.m_value = parse_angle_expression();
            arg.m_span.m_end = previous_end();
            if (arg.m_value == nullptr) break;
            import_decl->m_template_args.push_back(arg);
            if (!match(TokenKind::Comma)) break;
        }
        consume(TokenKind::Greater, "Expected '>' to close import template arguments");
    }
    if (match(TokenKind::KwAs)) {
        // `path as p`: the import is reached as `p::name` in this file
        const Token prefix = advance();
        if (!is_name_token(prefix)) {
            error(prefix.m_span, "Expected the prefix after 'as', found '" + describe(prefix) + "'");
        } else if (import_decl->m_selective || import_decl->m_star) {
            error(prefix.m_span, "'as " + std::string(prefix.m_raw_lexeme) + "' gives a prefix, but '{...} from' and '* from' bring names in without one");
        } else {
            import_decl->m_prefix = StringInterner::get().intern(std::string(prefix.m_raw_lexeme));
        }
    }
    consume(TokenKind::Semicolon, "Expected ';' after #import");
    return import_decl;
}

// ---------------------------------------------------------------------------------------------
// Macros: definitions are recorded, calls are skipped (the expansion in the module graph replaces their tokens)
// ---------------------------------------------------------------------------------------------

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
        error(SourceSpan{start, previous_end()}, "unclosed '$[': it needs a matching ']'");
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
        error_here("a macro call is written '$" + std::string(StringInterner::get().resolve(name.m_symbol_id)) + "(arguments)'");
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
        error(SourceSpan{start, previous_end()}, "unclosed macro call '$" + std::string(StringInterner::get().resolve(name.m_symbol_id)) + "(': it needs a matching ')'");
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
            if (all[k].m_severity == Severity::Error) m_current_module->m_macro_problems.emplace_back(all[k].m_span, all[k].m_message);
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
            error(kind.m_span, "unknown macro argument kind '" + std::string(StringInterner::get().resolve(kind.m_symbol_id)) +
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
            if (param.m_default.empty()) error(param.m_span, "Expected a default value after '='");
        }
        if (!def.m_params.empty() && def.m_params.back().m_arity == MacroArity::Many) {
            error(param.m_span, "a list parameter ('" + std::string(StringInterner::get().resolve(def.m_params.back().m_name)) +
                                "...') must be the last parameter");
        }
        for (const MacroParam& other : def.m_params) {
            if (other.m_name == param.m_name) error(param.m_span, "macro parameter '" + std::string(StringInterner::get().resolve(param.m_name)) + "' is declared twice");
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
    else error(result.m_span, "unknown macro result kind '" + std::string(result_text) + "' (expr, stmts, items, members or type)");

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
            error(for_token.m_span, "a macro 'for " + std::string(StringInterner::get().resolve(type_name.m_symbol_id)) +
                                    "' produces 'expr' and takes the braces as its last parameter: '(init: nested)' or '(ty: type, init: nested)'");
            def.m_brace_for = INVALID_SYMBOL_ID;
        }
    }
    if (!check(TokenKind::OpenBrace)) {
        error_here("Expected '{' to start the template of the macro");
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
        error(SourceSpan{start, previous_end()}, "the template of macro '" + std::string(StringInterner::get().resolve(def.m_name)) + "' is not closed: it needs a matching '}'");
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

AttributeNode Parser::parse_attribute() {
    SourceLocation start = current().m_span.m_start;
    const bool dollar = check(TokenKind::Dollar);
    advance(); // '@' or '$'
    const bool bracketed = dollar && match(TokenKind::OpenBracket);   // `$[serialize(...)]`
    AttributeNode attr;
    Token name = consume(TokenKind::Identifier, dollar ? "Expected directive name after '$'" : "Expected attribute name after '@'");
    attr.m_name = name.m_symbol_id;
    if (name.m_kind != TokenKind::Invalid) {
        const std::string_view text = StringInterner::get().resolve(name.m_symbol_id);
        if (dollar && text != "serialize") {
            error(name.m_span, "unknown directive '$" + std::string(text) + "' (the directive is $serialize; macros are called $name(...) and attached $[name(...)])");
        } else if (!dollar && text == "serialize") {
            error(name.m_span, "serialization is written '$serialize', not '@serialize'");
        }
    }

    if (match(TokenKind::OpenParen)) {
        while (!check(TokenKind::CloseParen) && !is_at_end()) {
            AttributeArg arg;
            if (check(TokenKind::Identifier) && peek().m_kind == TokenKind::Equal) {
                arg.m_key = advance().m_symbol_id;
                advance(); // '='
            }
            Token value = current();
            if (value.m_kind == TokenKind::StringLiteral) {
                std::string_view raw = value.m_raw_lexeme;
                if (raw.size() >= 2) raw = raw.substr(1, raw.size() - 2);
                arg.m_value = stable_text(raw);
                advance();
            } else if (value.m_kind == TokenKind::Identifier || value.m_kind == TokenKind::IntegerLiteral ||
                       value.m_kind == TokenKind::KwTrue || value.m_kind == TokenKind::KwFalse) {
                arg.m_value = stable_text(value.m_raw_lexeme);
                advance();
            } else {
                error_here("Expected attribute argument value, found '" + describe(value) + "'");
                break;
            }
            attr.m_args.push_back(arg);
            if (!match(TokenKind::Comma)) break;
        }
        consume(TokenKind::CloseParen, "Expected ')' after attribute arguments");
    }
    if (bracketed) consume(TokenKind::CloseBracket, "Expected ']' after the directive");
    attr.m_span = span_from(start);
    return attr;
}

void Parser::synchronize_declaration() {
    if (!is_at_end()) advance();
    while (!starts_declaration(current().m_kind)) advance();
}

DeclNode* Parser::parse_declaration() {
    SourceLocation start = current().m_span.m_start;
    std::vector<AttributeNode> attrs;

    while (check(TokenKind::At) || check(TokenKind::Dollar)) {
        if (at_macro_attribute()) {
            skip_macro_attribute(MacroPosition::Item);   // the declaration after it is parsed as usual; the expansion adds code beside it
            continue;
        }
        if (at_macro_call()) {
            skip_macro_call(MacroPosition::Item);
            match(TokenKind::Semicolon);
            return nullptr;
        }
        const Token& next = peek();
        if (next.m_kind == TokenKind::KwIf) {
            return parse_conditional_decl(std::move(attrs));
        }
        if (next.m_kind == TokenKind::KwElse || (next.m_kind == TokenKind::Identifier && next.m_raw_lexeme == "elif")) {
            error_here("'@" + std::string(next.m_raw_lexeme) + "' without a preceding '@if'");
            advance();
            advance();
            continue;
        }
        attrs.push_back(parse_attribute());
    }

    // Visibility of a top-level declaration: private to its file unit, or `mod` (its module), `pkg` (its package), `pub` (anyone).
    bool is_pub = false;
    bool is_pkg = false;
    bool is_mod = false;
    const size_t declaration_begin = m_cursor;
    if (check(TokenKind::KwPub) || check(TokenKind::KwPkg) || check(TokenKind::KwMod)) {
        const std::string keyword(advance().m_raw_lexeme);
        is_pub = keyword == "pub";
        is_pkg = keyword == "pkg";
        is_mod = keyword == "mod";
        if (check(TokenKind::KwPub) || check(TokenKind::KwPkg) || check(TokenKind::KwMod)) {
            error_here("a declaration has one of 'pub', 'pkg' and 'mod', not two");
            advance();
        }
        if (check(TokenKind::KwModule)) error_here("'" + keyword + "' cannot be applied to 'module'");
        if (!is_pub && check(TokenKind::HashImport)) {
            error_here("'" + keyword + "' cannot be applied to '" + describe(current()) + "'; write 'pub #import' to pass imported names on");
            is_pkg = is_mod = false;
        }
    }

    if (at_macro_definition()) {
        if (!attrs.empty()) error_here("a macro takes no attributes");
        parse_macro_definition(is_pub, declaration_begin, is_pkg, is_mod);
        return nullptr;
    }

    DeclNode* decl = nullptr;
    const auto at_literal_fn = [&](size_t at) {
        const Token& word = peek(at);
        return word.m_kind == TokenKind::Identifier && StringInterner::get().resolve(word.m_symbol_id) == "literal" && peek(at + 1).m_kind == TokenKind::KwFn;
    };
    if ((check_identifier("post") || check_identifier("pre")) && at_literal_fn(1)) {
        // `post literal fn ms(n: i64) -> Duration` (`250ms`), `pre literal fn re(text: StringView) -> Regex` (`re"[a-z]+"`):
        // `post`, `pre` and `literal` are keywords only in this order, right before `fn`
        const bool is_pre = check_identifier("pre");
        advance();
        advance();
        advance();
        if (FunctionDeclNode* fn = parse_function(false)) {
            mark_literal_function(fn, is_pre);
            decl = fn;
        }
    } else if (check_identifier("literal") && peek().m_kind == TokenKind::KwFn) {
        error_here("a literal fn says where its name goes: 'post literal fn' for a suffix ('250ms'), 'pre literal fn' for a prefix ('re\"...\"')");
        advance();
        advance();
        decl = parse_function(false);
    } else switch (current().m_kind) {
        case TokenKind::HashImport:
            decl = parse_import();
            break;
        case TokenKind::HashFriend:
        case TokenKind::HashGrant: {
            // Removed (D5): one error, and the directive is skipped to its ';' so nothing else is reported for it.
            error_here("'" + std::string(current().m_raw_lexeme) +
                       "' is removed: share members with `pkg` (visible in the package) or a `pkg interface`");
            while (!is_at_end() && !check(TokenKind::Semicolon)) advance();
            match(TokenKind::Semicolon);
            return nullptr;
        }
        case TokenKind::KwNamespace:
            advance();
            decl = parse_namespace(is_pub, is_pkg, is_mod);
            break;
        case TokenKind::KwFn:
            advance();
            decl = parse_function(false);
            break;
        case TokenKind::KwAsync:
            advance();
            if (match(TokenKind::KwFn)) {
                decl = parse_function(true);
            } else {
                error_here("Expected 'fn' after 'async'");
                synchronize_declaration();
            }
            break;
        case TokenKind::KwClass:
            advance();
            decl = parse_class(false);
            break;
        case TokenKind::KwStruct:
            advance();
            decl = parse_class(true);
            break;
        case TokenKind::KwInterface:
            advance();
            decl = parse_interface();
            break;
        case TokenKind::KwRuleset:
            advance();
            decl = parse_ruleset();
            break;
        case TokenKind::KwBlueprint:
            advance();
            decl = parse_blueprint();
            break;
        case TokenKind::KwEnum:
            advance();
            decl = parse_enum();
            break;
        case TokenKind::KwConstx:
            if (peek().m_kind == TokenKind::KwFn) {
                advance();
                advance();
                decl = parse_function(false);
                if (auto* fn = fast_cast<FunctionDeclNode*>(decl)) fn->m_is_constx = true;
                break;
            }
            decl = parse_var_decl();
            break;
        case TokenKind::KwVar:
        case TokenKind::KwConst:
            decl = parse_var_decl();
            break;
        case TokenKind::KwModule:
            parse_module_header();
            return nullptr;
        case TokenKind::KwImpl:
            error_here("an 'impl' block is written at the top level of a file, not inside a namespace or an '@if'");
            parse_impl(m_arena.create<ModuleAST>());   // read it anyway, so that the braces after it still match
            return nullptr;
        case TokenKind::Eof:
            if (!attrs.empty()) error_here("Attribute is not followed by a declaration");
            return nullptr;
        case TokenKind::Identifier:
            if (check_identifier("use") && peek().m_kind == TokenKind::Identifier) {
                decl = parse_use();
                break;
            }
            if (check_identifier("type") && peek().m_kind == TokenKind::Identifier) {
                decl = parse_type_alias();
                break;
            }
            if (peek().m_kind == TokenKind::Equal && looks_like_lambda(2)) {
                decl = parse_lambda_function_decl();
                break;
            }
            error_here("Unexpected '" + describe(current()) + "' at declaration level");
            synchronize_declaration();
            return nullptr;
        case TokenKind::Hash:
            if (current().m_raw_lexeme == "#params") {
                // The top level reads `#params` before this; here it follows `pub`, an attribute or an `@if`.
                if (is_pub || is_pkg || is_mod) {
                    error_here("'#params' takes no visibility: a module's parameters are set by its importers ('#import m<A = 1>;')");
                } else {
                    error_here("'#params' is written at the top level of a file, without '@if' or attributes");
                }
                parse_params_directive(false);
                return nullptr;
            }
            if (current().m_raw_lexeme == "#prefix") {
                error_here("'#prefix' is written at the top level of a file, without visibility, '@if' or attributes");
                synchronize_declaration();
                return nullptr;
            }
            error_here("Unexpected '" + describe(current()) + "' at declaration level");
            synchronize_declaration();
            return nullptr;
        default:
            error_here("Unexpected '" + describe(current()) + "' at declaration level");
            synchronize_declaration();
            return nullptr;
    }

    if (decl != nullptr) {
        decl->m_attributes = std::move(attrs);
        decl->m_module = m_current_section;
        decl->m_span = span_from(start);
        decl->m_is_pub = is_pub || m_namespace_pub;   // a member of a `pub namespace` is public
        decl->m_is_pkg = is_pkg || m_namespace_pkg;   // ... of a `pkg namespace` is visible in the package
        decl->m_is_mod = is_mod || m_namespace_mod;   // ... of a `mod namespace` is visible in the module
        decl->m_namespace = m_current_namespace;
    }
    return decl;
}

/// `type Name = T;`, `type Name<A, B> = T;` (after an optional `pub`); `type` is the current token.
TypeAliasDeclNode* Parser::parse_type_alias() {
    auto* node = m_arena.create<TypeAliasDeclNode>();
    advance();   // `type`
    node->m_name = consume(TokenKind::Identifier, "Expected the alias's name after 'type'").m_symbol_id;
    if (check(TokenKind::Less)) node->m_type_params = parse_generic_params();
    consume(TokenKind::Equal, "Expected '=' and a type: 'type Grid = Vec<Vec<f64>>;'");
    node->m_type = parse_type();
    consume(TokenKind::Semicolon, "Expected ';' after the aliased type");
    return node;
}

/// `use a::b;`, `use a::b as c;`, `use a::*;` (after an optional `pub`); `use` is the current token.
UseDeclNode* Parser::parse_use() {
    auto* node = m_arena.create<UseDeclNode>();
    advance();   // `use`
    node->m_path.push_back(consume(TokenKind::Identifier, "Expected a name after 'use'").m_symbol_id);
    while (match(TokenKind::DoubleColon)) {
        if (match(TokenKind::Star)) { node->m_star = true; break; }
        node->m_path.push_back(consume(TokenKind::Identifier, "Expected a name or '*' after '::'").m_symbol_id);
    }
    if (!node->m_star && node->m_path.size() < 2) error_here("'use' names a prefix and a name: 'use sh::volume;' or 'use sh::*;'");
    if (!node->m_star && match(TokenKind::KwAs)) node->m_alias = consume(TokenKind::Identifier, "Expected a name after 'as'").m_symbol_id;
    consume(TokenKind::Semicolon, "Expected ';' after 'use'");
    return node;
}

/// `namespace name { fn ...; constx ...; namespace inner { ... } }`; the keyword is already consumed. Members are
/// functions, constants and nested namespaces: they carry the qualified namespace and are public when this namespace
/// (or an enclosing one) is `pub`.
NamespaceDeclNode* Parser::parse_namespace(bool is_pub, bool is_pkg, bool is_mod) {
    auto* ns = m_arena.create<NamespaceDeclNode>();
    Token name = consume(TokenKind::Identifier, "Expected namespace name");
    ns->m_name = name.m_symbol_id;
    consume(TokenKind::OpenBrace, "Expected '{' after namespace name");

    const SymbolID outer_namespace = m_current_namespace;
    const bool outer_pub = m_namespace_pub;
    const bool outer_pkg = m_namespace_pkg;
    const bool outer_mod = m_namespace_mod;
    const std::string outer_text = outer_namespace == INVALID_SYMBOL_ID ? std::string() : std::string(StringInterner::get().resolve(outer_namespace)) + "::";
    m_current_namespace = StringInterner::get().intern(outer_text + std::string(StringInterner::get().resolve(ns->m_name)));
    m_namespace_pub = outer_pub || is_pub;
    m_namespace_pkg = outer_pkg || is_pkg;
    m_namespace_mod = outer_mod || is_mod;

    while (!check(TokenKind::CloseBrace) && !is_at_end()) {
        size_t before = m_cursor;
        if (DeclNode* inner = parse_declaration()) {
            const bool allowed = fast_cast<FunctionDeclNode*>(inner) != nullptr || fast_cast<VarDeclNode*>(inner) != nullptr ||
                                 fast_cast<NamespaceDeclNode*>(inner) != nullptr || fast_cast<ConditionalDeclBlock*>(inner) != nullptr;
            if (!allowed) {
                error(inner->m_span, "only functions, constants and nested namespaces can be declared inside a namespace (types cannot yet)");
            } else {
                ns->m_declarations.push_back(inner);
            }
        }
        if (m_cursor == before) advance();
    }
    consume(TokenKind::CloseBrace, "Expected '}' to close namespace");
    m_current_namespace = outer_namespace;
    m_namespace_pub = outer_pub;
    m_namespace_pkg = outer_pkg;
    m_namespace_mod = outer_mod;
    return ns;
}

/// `@if cond decl`  |  `@if cond { decls } [@elif cond { decls }]... [@else { decls }]`
DeclNode* Parser::parse_conditional_decl(std::vector<AttributeNode> attrs) {
    SourceLocation start = current().m_span.m_start;
    auto* block = m_arena.create<ConditionalDeclBlock>();
    block->m_attributes = std::move(attrs);

    advance(); // '@'
    advance(); // 'if'
    bool is_else = false;
    while (true) {
        ConditionalDeclBranch branch;
        if (!is_else) {
            bool saved = m_no_struct_literal;
            m_no_struct_literal = true;
            branch.m_condition = parse_expression();
            m_no_struct_literal = saved;
            if (branch.m_condition == nullptr) {
                synchronize_declaration();
                return nullptr;
            }
        }

        if (check(TokenKind::OpenBrace)) {
            advance();
            while (!check(TokenKind::CloseBrace) && !is_at_end()) {
                size_t before = m_cursor;
                if (DeclNode* inner = parse_declaration()) branch.m_declarations.push_back(inner);
                if (m_cursor == before) advance();
            }
            consume(TokenKind::CloseBrace, "Expected '}' to close conditional declaration block");
        } else if (DeclNode* inner = parse_declaration()) {
            branch.m_declarations.push_back(inner);
        }
        block->m_branches.push_back(std::move(branch));

        if (is_else) break;
        if (check(TokenKind::At) && peek().m_kind == TokenKind::Identifier && peek().m_raw_lexeme == "elif") {
            advance();
            advance();
        } else if (check(TokenKind::At) && peek().m_kind == TokenKind::KwElse) {
            advance();
            advance();
            is_else = true;
        } else {
            break;
        }
    }
    block->m_module = m_current_section;
    block->m_span = span_from(start);
    return block;
}

// ---------------------------------------------------------------------------------------------
// Functions, classes, interfaces, blueprints, enums, variables
// ---------------------------------------------------------------------------------------------

SymbolID Parser::parse_function_name_token() {
    if (!check(TokenKind::Identifier)) {
        error_here("Expected function name, found '" + describe(current()) + "'");
        return INVALID_SYMBOL_ID;
    }
    Token name = advance();
    if (name.m_raw_lexeme == "operator" && is_operator_token(current().m_kind)) {
        Token op = advance();
        std::string full = "operator" + std::string(op.m_raw_lexeme);
        return StringInterner::get().intern(full);
    }
    if (name.m_raw_lexeme == "operator" && check(TokenKind::OpenBracket) && peek().m_kind == TokenKind::CloseBracket) {
        advance();
        advance();
        return StringInterner::get().intern("operator[]");
    }
    // `operator>>` and `operator>>=`: written with adjacent '>' tokens, as in expressions.
    if (name.m_raw_lexeme == "operator" && check(TokenKind::Greater) && peek().m_span.m_start.m_offset == current().m_span.m_end.m_offset &&
        (peek().m_kind == TokenKind::Greater || peek().m_kind == TokenKind::GreaterEqual)) {
        advance();
        const bool assign = advance().m_kind == TokenKind::GreaterEqual;
        return StringInterner::get().intern(assign ? "operator>>=" : "operator>>");
    }
    return name.m_symbol_id;
}

void Parser::parse_parameters(FunctionDeclNode* fn) {
    if (check(TokenKind::KwThis)) {
        advance();
        ReceiverKind kind = ReceiverKind::ByValue;
        if (check(TokenKind::KwConst) && peek().m_kind == TokenKind::Ampersand) {
            error_here("'this const& self' is not a receiver: write 'this &const self' (a read-only borrow)");
            advance();
            advance();
            kind = ReceiverKind::ByConstRef;
        } else if (match(TokenKind::Ampersand)) {
            if (current().m_kind == TokenKind::Identifier && current().m_symbol_id == StringInterner::get().intern("auto") &&
                peek().m_kind == TokenKind::Identifier) {
                advance();   // `this &auto self`: `&self` for a mutable object, `&const self` for a const one
                kind = ReceiverKind::Deduced;
            } else {
                kind = match(TokenKind::KwConst) ? ReceiverKind::ByConstRef : ReceiverKind::ByMutRef;
            }
        }
        Token self_name = consume(TokenKind::Identifier, "Expected receiver name after 'this'");
        fn->m_receiver = ReceiverDecl{kind, self_name.m_symbol_id};
        if (!match(TokenKind::Comma)) return;
    }

    while (!check(TokenKind::CloseParen) && !is_at_end()) {
        if (check(TokenKind::DotDotDot)) {
            // `@extern fn printf(fmt: *const u8, ...)`: C's own variadic arguments (the checker allows them only there)
            const SourceSpan dots = current().m_span;
            advance();
            fn->m_c_variadic = true;
            if (!check(TokenKind::CloseParen)) error(dots, "'...' ends the parameter list");
            break;
        }
        ParameterDecl param;
        param.m_span.m_start = current().m_span.m_start;
        param.m_is_const = match(TokenKind::KwConst);   // `const p: *T`: the parameter itself (its address) cannot be reassigned
        Token name = consume(TokenKind::Identifier, "Expected parameter name");
        if (name.m_kind == TokenKind::Invalid) break;
        param.m_name = name.m_symbol_id;
        consume(TokenKind::Colon, "Expected ':' after parameter name");
        param.m_type = parse_type();
        if (param.m_type == nullptr) break;
        param.m_pack = match(TokenKind::DotDotDot);
        if (match(TokenKind::Equal)) {
            param.m_default_value = parse_expression();
            if (param.m_default_value == nullptr) break;
        }
        param.m_span.m_end = previous_end();
        fn->m_params.push_back(param);
        if (!match(TokenKind::Comma)) break;
    }
    check_pack_parameters(fn);
}

namespace {

/// Whether the type names `name` anywhere in it (`Ts`, `&const Ts`, `Box<Ts>`).
bool type_names(const TypeNode* type, SymbolID name) {
    if (type == nullptr) return false;
    if (type->m_kind == TypeNodeKind::Path && type->m_path.size() == 1 && type->m_path[0] == name) return true;
    for (const GenericArg& arg : type->m_generic_args) {
        if (type_names(arg.m_type, name)) return true;
    }
    for (const TypeNode* param : type->m_param_types) {
        if (type_names(param, name)) return true;
    }
    return type_names(type->m_inner, name);
}

}  // namespace

void Parser::check_pack_parameters(FunctionDeclNode* fn) {
    SymbolID pack = INVALID_SYMBOL_ID;
    for (const GenericParam& param : fn->m_type_params) {
        if (param.m_pack && pack == INVALID_SYMBOL_ID) pack = param.m_name;
    }
    bool has_pack_param = false;
    for (size_t i = 0; i < fn->m_params.size(); ++i) {
        const ParameterDecl& param = fn->m_params[i];
        const std::string name(StringInterner::get().resolve(param.m_name));
        if (!param.m_pack) {
            if (pack != INVALID_SYMBOL_ID && type_names(param.m_type, pack)) {
                error(param.m_span, "'" + name + "' names the type pack '" + std::string(StringInterner::get().resolve(pack)) + "', which only the pack parameter can: write '" + name + ": ..." + "...'");
            }
            continue;
        }
        has_pack_param = true;
        if (i + 1 != fn->m_params.size()) error(param.m_span, "the pack parameter '" + name + "' is always the last parameter");
        if (param.m_default_value != nullptr) error(param.m_span, "the pack parameter '" + name + "' has no default: it holds the values the call gives");
        if (fn->m_c_variadic) error(param.m_span, "a function has either a pack parameter or C's '...', not both");
        if (pack == INVALID_SYMBOL_ID || !type_names(param.m_type, pack)) {
            error(param.m_span, "'" + name + "' takes several values, so its type is a type pack: write '<Ts...>' and '" + name +
                                ": Ts...' (values of one type are passed as a 'Span<T>' or an 'InitList<T>')");
        }
    }
    if (pack != INVALID_SYMBOL_ID && !has_pack_param) {
        error(current().m_span, "the type pack '" + std::string(StringInterner::get().resolve(pack)) + "' needs a parameter that holds its values, e.g. 'args: " +
                          std::string(StringInterner::get().resolve(pack)) + "...' as the last parameter");
    }
}

/// `name = (params) -> R { body };` declares the function `name`, exactly like `fn name(params) -> R { body }`.
FunctionDeclNode* Parser::parse_lambda_function_decl() {
    Token name = advance();
    advance(); // '='
    LambdaExpr* lambda = parse_lambda();
    if (lambda == nullptr) {
        synchronize_declaration();
        return nullptr;
    }
    if (lambda->m_has_capture_list) error(lambda->m_span, "a function declaration cannot have a capture list; it can only use program-wide names");
    FunctionDeclNode* fn = lambda->m_function;
    fn->m_name = name.m_symbol_id;
    consume(TokenKind::Semicolon, "Expected ';' after the function definition");
    return fn;
}

namespace {
/// The suffixes a literal fn may not take: the names of the built-in number types (`10u8` stays free for them).
bool is_number_type_name(std::string_view name) {
    static constexpr std::string_view names[] = {"i8", "i16", "i32", "i64", "i128", "isize", "u8", "u16", "u32", "u64", "u128", "usize",
                                                  "f32", "f64", "f128"};
    for (const std::string_view type : names) {
        if (name == type) return true;
    }
    return false;
}
}

void Parser::mark_literal_function(FunctionDeclNode* fn, bool is_pre) {
    const std::string suffix(StringInterner::get().resolve(fn->m_name));
    if (is_pre) {
        // one `StringView` parameter: the text of the string after the prefix
        const TypeNode* type = fn->m_params.size() == 1 ? fn->m_params.front().m_type : nullptr;
        const bool text = type != nullptr && type->m_kind == TypeNodeKind::Path && type->m_path.size() == 1 && type->m_generic_args.empty() &&
                          StringInterner::get().resolve(type->m_path.front()) == "StringView";
        if (fn->m_owner != INVALID_SYMBOL_ID || fn->m_receiver.m_kind != ReceiverKind::None || !fn->m_type_params.empty()) {
            error(fn->m_span, "a literal fn is a plain function of a module: no receiver, owner or type parameters");
        }
        if (!text) error(fn->m_span, "a 'pre' literal fn takes one 'StringView' parameter (for '" + suffix + "\"...\"'); numbers take a 'post' literal fn");
        if (is_number_type_name(suffix)) error(fn->m_span, "'" + suffix + "' is the name of a number type and cannot be a literal prefix");
        if (suffix == "u8") error(fn->m_span, "'u8\"...\"' is the built-in UTF-8 string literal and cannot be a literal prefix");
        if (suffix == "r" || suffix == "u8r") error(fn->m_span, "'" + suffix + "\"...\"' is the built-in raw string literal and cannot be a literal prefix");
        if (fn->m_return_type == nullptr) error(fn->m_span, "a literal fn returns the value the literal stands for ('pre literal fn " + suffix + "(text: StringView) -> T')");
        fn->m_name = StringInterner::get().intern("literal pre " + suffix);
        return;
    }
    if (is_number_type_name(suffix)) {
        error(fn->m_span, "'" + suffix + "' is the name of a number type and cannot be a literal suffix");
    }
    if (fn->m_owner != INVALID_SYMBOL_ID || fn->m_receiver.m_kind != ReceiverKind::None || !fn->m_type_params.empty()) {
        error(fn->m_span, "a literal fn is a plain function of a module: no receiver, owner or type parameters");
    }
    // one parameter, `i64` (the integer form: `250ms`) or `f64` (the float form: `1.5s`)
    bool is_float = false;
    const TypeNode* type = fn->m_params.size() == 1 ? fn->m_params.front().m_type : nullptr;
    const std::string type_name = type != nullptr && type->m_kind == TypeNodeKind::Path && type->m_path.size() == 1 && type->m_generic_args.empty()
                                      ? std::string(StringInterner::get().resolve(type->m_path.front())) : std::string();
    if (type_name == "f64") {
        is_float = true;
    } else if (type_name != "i64") {
        error(fn->m_span, "a 'post' literal fn takes one parameter, 'i64' (for '250" + suffix + "') or 'f64' (for '1.5" + suffix + "'); strings take a 'pre' literal fn");
    }
    if (fn->m_return_type == nullptr) error(fn->m_span, "a literal fn returns the value the literal stands for ('post literal fn " + suffix + "(n: i64) -> T')");
    fn->m_name = StringInterner::get().intern("literal " + suffix + (is_float ? " f64" : ""));
}

FunctionDeclNode* Parser::parse_function(bool is_async) {
    SourceLocation start = current().m_span.m_start;
    auto* fn = m_arena.create<FunctionDeclNode>();
    fn->m_is_async = is_async;
    fn->m_module = m_current_section;

    fn->m_name = parse_function_name_token();
    if (fn->m_name == INVALID_SYMBOL_ID) {
        synchronize_declaration();
        return nullptr;
    }

    if (check(TokenKind::Less)) {
        // `fn Owner<T>::name` / `fn Owner<SIMD = true>::name` versus `fn name<T>(...)`
        size_t save = m_cursor;
        begin_speculation();
        std::vector<GenericArg> args = parse_generic_args();
        bool is_owner_form = end_speculation() && check(TokenKind::DoubleColon);
        if (is_owner_form) {
            fn->m_owner_args = std::move(args);
        } else {
            m_cursor = save;
            fn->m_type_params = parse_generic_params(true);
        }
    }

    if (match(TokenKind::DoubleColon)) {
        fn->m_owner = fn->m_name;
        fn->m_name = parse_function_name_token();
        if (fn->m_name == INVALID_SYMBOL_ID) {
            synchronize_declaration();
            return nullptr;
        }
        if (check(TokenKind::DoubleColon)) {
            error_here("Nested method paths are not supported; use 'fn Owner::name'");
        }
    }

    consume(TokenKind::OpenParen, "Expected '(' to start parameter list");
    parse_parameters(fn);
    consume(TokenKind::CloseParen, "Expected ')' after parameter list");
    if (fn->m_params.empty() && StringInterner::get().resolve(fn->m_name) == "operator*") {
        // `fn operator*(this &self) -> &T` (no operand besides the receiver) is the prefix `*it`, apart from the `a * b` of `operator*(other)`
        fn->m_name = StringInterner::get().intern("prefix operator*");
    }

    if (match(TokenKind::Arrow)) {
        // `-> &auto T` belongs to a method that has a deduced receiver (or one in an `impl` block, which inherits it)
        m_allow_auto = fn->m_receiver.m_kind == ReceiverKind::Deduced || (m_in_impl && fn->m_receiver.m_kind == ReceiverKind::None);
        fn->m_return_type = parse_type();
        m_allow_auto = false;
    }
    fn->m_where = parse_condition_clause();

    if (check(TokenKind::OpenBrace)) {
        fn->m_has_body = true;
        if (BlockStmt* body = parse_block()) fn->m_body = std::move(body->m_statements);
    } else if (match(TokenKind::Equal)) {
        parse_forwarding_body(fn);
    } else {
        consume(TokenKind::Semicolon, "Expected ';' after function declaration or a '{' function body");
    }
    fn->m_span = span_from(start);
    return fn;
}

/// `= target(args);` after a function's signature: a forwarding function. The body is one call of a named function whose
/// arguments are the function's parameters (in any order, repeated or not), literals, or `constx` constants (checked by Sema).
void Parser::parse_forwarding_body(FunctionDeclNode* fn) {
    const Token at = current();
    ExprNode* body = parse_expression();
    consume(TokenKind::Semicolon, "Expected ';' after a forwarding call");
    auto* call = fast_cast<CallExpr*>(body);
    if (call == nullptr || (fast_cast<IdentifierExpr*>(call->m_callee) == nullptr && fast_cast<PathExpr*>(call->m_callee) == nullptr)) {
        error(at.m_span, "a forwarding function's body is one call of a named function: 'fn area_hw(h: i32, w: i32) -> i32 = area(w, h);'");
        return;
    }
    for (const CallArg& arg : call->m_args) {
        const ExprNode* value = arg.m_expr;
        if (const auto* spread = fast_cast<const SpreadExpr*>(value)) value = spread->m_operand;   // `rest...`: the pack, passed on whole
        // `-5` and `-1.5` are literals; `-s` is an expression
        if (const auto* negated = fast_cast<const UnaryExpr*>(value); negated != nullptr && negated->m_op == TokenKind::Minus &&
                                                                         (fast_cast<const IntegerLiteralExpr*>(negated->m_operand) != nullptr ||
                                                                          fast_cast<const FloatLiteralExpr*>(negated->m_operand) != nullptr)) {
            value = negated->m_operand;
        }
        const bool plain = fast_cast<const IdentifierExpr*>(value) != nullptr || fast_cast<const IntegerLiteralExpr*>(value) != nullptr ||
                           fast_cast<const FloatLiteralExpr*>(value) != nullptr || fast_cast<const StringLiteralExpr*>(value) != nullptr ||
                           fast_cast<const BooleanLiteralExpr*>(value) != nullptr || fast_cast<const NullLiteralExpr*>(value) != nullptr;
        if (!plain || arg.m_label != INVALID_SYMBOL_ID) {
            error(arg.m_span, "an argument of a forwarding call is a parameter, a literal or a 'constx' constant");
            return;
        }
    }
    fn->m_has_body = true;
    fn->m_is_forward = true;
    if (fn->m_return_type == nullptr) fn->m_body.push_back(m_arena.create<ExprStmt>(call));
    else fn->m_body.push_back(m_arena.create<ReturnStmt>(call));
}

/// `ctor name(this &out self, params);` / `dtor(this &self);` in a class, `ctor name(params) { body }` / `dtor() { body }` in an `impl`.
/// A constructor is a static function whose result is the owner (`Owner<T>`); its body builds `self` field by field and the checker
/// proves that every field is set before `self` is used. A destructor is a method that the compiler calls when a value goes away.
FunctionDeclNode* Parser::parse_ctor_or_dtor(SymbolID owner, const std::vector<GenericArg>& owner_args, bool in_impl) {
    const Token keyword = advance();
    const bool is_ctor = keyword.m_kind == TokenKind::KwCtor;
    auto* fn = m_arena.create<FunctionDeclNode>();
    fn->m_module = m_current_section;
    fn->m_is_ctor = is_ctor;
    fn->m_is_dtor = !is_ctor;
    if (is_ctor && check(TokenKind::Tilde)) {
        // `ctor ~From<InitList<T>>(...)`: a constructor the language calls by itself. `~` keeps these names apart from ordinary ones
        advance();
        const Token special = consume(TokenKind::Identifier, "Expected the name of a special constructor after '~' (e.g. '~From')");
        const std::string word(special.m_raw_lexeme);
        fn->m_name = StringInterner::get().intern("~" + word);
        const TypeNode* source = nullptr;
        std::string spelled;   // the source type as written, without spaces: it names a conversion apart from the others
        if (match(TokenKind::Less)) {
            const size_t first = m_cursor;
            source = parse_type();
            for (size_t k = first; k < m_cursor; ++k) spelled += std::string(m_tokens[k].m_raw_lexeme);
            consume(TokenKind::Greater, "Expected '>' after the source type of '~" + word + "'");
        }
        if (word == "From") {
            if (source == nullptr) {
                error(special.m_span, "'~From' names its source type: 'ctor ~From<StringView>(...)', or 'ctor ~From<InitList<T>>(...)' for a list");
            } else if (source->m_kind != TypeNodeKind::Path || source->m_path.empty() || StringInterner::get().resolve(source->m_path.back()) != "InitList") {
                // a conversion `ctor ~From<T>(this &out self, value: T)`: each source type is its own constructor, `~From<T>`
                fn->m_name = StringInterner::get().intern("~From<" + spelled + ">");
            }
        } else if (word == "fields") {
            error(special.m_span, "'~fields' is written '@implicit ctor ~fields;' in the type's body");
        } else if (word == "copy" || word == "move" || word == "assign") {
            error(special.m_span, "'~" + word + "' is planned but not available yet");
        } else if (special.m_kind != TokenKind::Invalid) {
            error(special.m_span, "unknown special constructor '~" + word + "' (the known one is '~From<T>')");
        }
    } else if (is_ctor) {
        fn->m_name = parse_function_name_token();
        if (fn->m_name == INVALID_SYMBOL_ID) {
            synchronize_declaration();
            return nullptr;
        }
    } else {
        fn->m_name = StringInterner::get().intern("dtor");
        if (check(TokenKind::Identifier)) {
            error_here("a type has one destructor, so it has no name: write 'dtor(this &self)'");
            advance();
        }
    }

    consume(TokenKind::OpenParen, "Expected '(' to start parameter list");
    if (is_ctor && in_impl) {
        fn->m_ctor_self = StringInterner::get().intern("self");   // the receiver is the declaration's, as for every method of an 'impl'
        if (check(TokenKind::KwThis)) {
            error_here("inside an 'impl' a constructor writes no receiver: 'this &out self' is in its declaration");
            advance();   // read the receiver anyway: `this &out self`
            (void)match(TokenKind::Ampersand);
            if (current().m_kind == TokenKind::Identifier && current().m_symbol_id == StringInterner::get().intern("out") && peek().m_kind == TokenKind::Identifier) advance();
            (void)match(TokenKind::Identifier);
            (void)match(TokenKind::Comma);
        }
    } else if (is_ctor) {
        if (match(TokenKind::KwThis)) {
            if (match(TokenKind::Ampersand) && current().m_kind == TokenKind::Identifier &&
                current().m_symbol_id == StringInterner::get().intern("out") && peek().m_kind == TokenKind::Identifier) {
                advance();
            } else {
                error_here("the receiver of a constructor is 'this &out self': the object it builds, which starts uninitialized");
            }
            fn->m_ctor_self = consume(TokenKind::Identifier, "Expected the name of the object under construction").m_symbol_id;
            if (!match(TokenKind::Comma) && !check(TokenKind::CloseParen)) error_here("Expected ',' or ')' after 'this &out self'");
        } else {
            error_here("a constructor builds an object: write 'ctor " + std::string(StringInterner::get().resolve(fn->m_name)) + "(this &out self, ...)'");
            fn->m_ctor_self = StringInterner::get().intern("self");
        }
    }
    const size_t params_begin = m_cursor;
    parse_parameters(fn);
    consume(TokenKind::CloseParen, "Expected ')' after parameter list");
    if (const std::string name(StringInterner::get().resolve(fn->m_name)); name.starts_with("~From<")) {
        // a conversion takes one value, of its source type: `ctor ~From<i32>(this &out self, value: i32)`
        const std::string source = name.substr(6, name.size() - 7);
        std::string written;
        if (fn->m_params.size() == 1 && fn->m_params.front().m_type != nullptr) {
            const SourceSpan type_span = fn->m_params.front().m_type->m_span;
            for (size_t k = params_begin; k < m_cursor; ++k) {
                const SourceSpan at = m_tokens[k].m_span;
                if (at.m_start.m_offset >= type_span.m_start.m_offset && at.m_end.m_offset <= type_span.m_end.m_offset) written += std::string(m_tokens[k].m_raw_lexeme);
            }
        }
        if (written != source) {
            error(fn->m_params.empty() ? keyword.m_span : fn->m_params.front().m_span,
                  "'ctor ~From<" + source + ">' converts one value of type '" + source + "': write 'ctor ~From<" + source + ">(this &out self, value: " + source + ")'");
        }
    }

    if (!is_ctor) {
        if (!fn->m_params.empty()) error(fn->m_params.front().m_span, "a destructor takes no parameters besides its receiver");
        if (in_impl && fn->m_receiver.m_kind != ReceiverKind::None) {
            error_here("inside an 'impl' a destructor writes no receiver: 'this &self' is in its declaration");
        } else if (!in_impl && (fn->m_receiver.m_kind != ReceiverKind::ByMutRef)) {
            error_here("a destructor is written 'dtor(this &self)'");
        }
    }
    if (match(TokenKind::Arrow)) {
        error_here(is_ctor ? "a constructor has no result type: its result is the type itself" : "a destructor has no result");
        (void)parse_type();
    }
    if (is_ctor) {   // the result is `Owner<T>`
        auto* result = new_path_type();
        result->m_path = {owner};
        result->m_generic_args = owner_args;
        result->m_span = keyword.m_span;
        fn->m_return_type = result;
    }
    if (is_ctor) fn->m_where = parse_condition_clause();   // `ctor create(this &out self) requires Default<A>;`: exists only where it holds

    if (check(TokenKind::OpenBrace)) {
        fn->m_has_body = true;
        if (BlockStmt* body = parse_block()) fn->m_body = std::move(body->m_statements);
    } else {
        consume(TokenKind::Semicolon, "Expected ';' after the declaration or a '{' body");
    }
    fn->m_span = span_from(keyword.m_span.m_start);
    return fn;
}

/// `impl Owner<T> { fn name(params) -> R { body } ... }`: the definitions of methods that the class `Owner` declares, each exactly
/// like `fn Owner<T>::name(this ...) -> R { body }`. A method that writes no receiver takes the one of its declaration (which the
/// symbol table fills in), so `this &self` is written once, in the class. The functions join the module as ordinary definitions.
void Parser::parse_impl(ModuleAST* module_ast) {
    advance();   // 'impl'
    Token owner = consume(TokenKind::Identifier, "Expected the name of a type after 'impl'");
    std::vector<GenericArg> args;
    if (check(TokenKind::Less)) args = parse_generic_args();
    if (check(TokenKind::KwFor)) {
        // the old form: say what replaces it, and skip the block so that its functions are not reported one by one
        const std::string interface(StringInterner::get().resolve(owner.m_symbol_id));
        error_here("'impl Interface for Type' is not a part of Fool: list the interface after the type's name, 'class Dog: " + interface +
                   "', and declare its functions in the class");
        while (!is_at_end() && !check(TokenKind::OpenBrace) && !check(TokenKind::Semicolon)) advance();
        if (match(TokenKind::Semicolon) || is_at_end()) return;
        int depth = 0;
        do {
            if (check(TokenKind::OpenBrace)) ++depth;
            else if (check(TokenKind::CloseBrace)) --depth;
            advance();
        } while (depth > 0 && !is_at_end());
        return;
    }
    if (check(TokenKind::Semicolon)) {
        error_here("an 'impl' holds the bodies of a type's methods, so it has a block: 'impl " + std::string(StringInterner::get().resolve(owner.m_symbol_id)) + " { ... }'");
        advance();
        return;
    }
    consume(TokenKind::OpenBrace, "Expected '{' after the type of an 'impl'");
    while (!check(TokenKind::CloseBrace) && !is_at_end()) {
        size_t before = m_cursor;
        std::vector<AttributeNode> attrs;
        if (at_macro_call()) {
            skip_macro_call(MacroPosition::Member);
            match(TokenKind::Semicolon);
            continue;
        }
        while (check(TokenKind::At) || check(TokenKind::Dollar)) {
            if (at_macro_attribute()) skip_macro_attribute(MacroPosition::Member);
            else attrs.push_back(parse_attribute());
        }
        if (check(TokenKind::KwPub)) {
            error_here("visibility is declared in the class: remove 'pub' from a method of an 'impl'");
            advance();
        }
        const bool is_static_fn = match(TokenKind::KwStatic);   // `static fn make() -> Dog`: may be repeated here, the class decides
        const bool is_async = match(TokenKind::KwAsync);
        if (match(TokenKind::KwFn)) {
            const SourceLocation fn_start = current().m_span.m_start;
            m_in_impl = true;
            FunctionDeclNode* parsed = parse_function(is_async);
            m_in_impl = false;
            if (FunctionDeclNode* fn = parsed) {
                if (fn->m_owner != INVALID_SYMBOL_ID || !fn->m_owner_args.empty()) {
                    error(fn->m_span, "inside an 'impl' a method is written 'fn name(...)', without the type and '::'");
                } else if (!fn->m_has_body) {
                    error(fn->m_span, "a method of an 'impl' has a body; its declaration is in the class");
                }
                fn->m_owner = owner.m_symbol_id;
                fn->m_owner_args = args;
                if (is_static_fn && fn->m_receiver.m_kind != ReceiverKind::None) error(fn->m_span, "a 'static' function has no receiver: remove 'static' or the 'this' parameter");
                if (!is_static_fn && fn->m_receiver.m_kind == ReceiverKind::None) {
                    fn->m_receiver.m_kind = ReceiverKind::Inherited;
                }
                fn->m_attributes = std::move(attrs);
                fn->m_namespace = m_current_namespace;
                fn->m_span.m_start = fn_start;
                module_ast->m_declarations.push_back(fn);
            }
        } else if (check(TokenKind::KwCtor) || check(TokenKind::KwDtor)) {
            const SourceLocation member_start = current().m_span.m_start;
            m_in_impl = true;
            FunctionDeclNode* parsed = parse_ctor_or_dtor(owner.m_symbol_id, args, true);
            m_in_impl = false;
            if (FunctionDeclNode* fn = parsed) {
                if (!fn->m_has_body) error(fn->m_span, "a constructor or destructor of an 'impl' has a body; its declaration is in the class");
                fn->m_owner = owner.m_symbol_id;
                fn->m_owner_args = args;
                if (fn->m_receiver.m_kind == ReceiverKind::None && fn->m_is_dtor) fn->m_receiver.m_kind = ReceiverKind::Inherited;
                fn->m_attributes = std::move(attrs);
                fn->m_namespace = m_current_namespace;
                fn->m_span.m_start = member_start;
                module_ast->m_declarations.push_back(fn);
            }
        } else {
            error_here("Expected 'fn', 'ctor' or 'dtor' inside 'impl', found '" + describe(current()) + "'");
            synchronize_statement();
        }
        if (m_cursor == before) advance();
    }
    consume(TokenKind::CloseBrace, "Expected '}' to close 'impl'");
}

InterfaceDeclNode* Parser::parse_interface() {
    auto* interface = m_arena.create<InterfaceDeclNode>();
    Token name = consume(TokenKind::Identifier, "Expected interface name");
    interface->m_name = name.m_symbol_id;
    if (check(TokenKind::Less)) interface->m_type_params = parse_generic_params();

    consume(TokenKind::OpenBrace, "Expected '{' after interface name");
    while (!check(TokenKind::CloseBrace) && !is_at_end()) {
        size_t before = m_cursor;
        const bool is_static_fn = match(TokenKind::KwStatic);
        bool is_async = match(TokenKind::KwAsync);
        if (match(TokenKind::KwFn)) {
            if (FunctionDeclNode* fn = parse_function(is_async)) {
                if (is_static_fn && fn->m_receiver.m_kind != ReceiverKind::None) error(fn->m_span, "a 'static' function has no receiver: remove 'static' or the 'this' parameter");
                interface->m_methods.push_back(fn);
            }
        } else {
            error_here("Expected 'fn' inside interface, found '" + describe(current()) + "'");
            synchronize_statement();
        }
        if (m_cursor == before) advance();
    }
    consume(TokenKind::CloseBrace, "Expected '}' to close interface");
    return interface;
}

// ---------------------------------------------------------------------------------------------
// Rulesets and constraints
// ---------------------------------------------------------------------------------------------

/// `ruleset Name<T> { requires ...; field ...; }` or `ruleset Name<T> = <constraint>;`
RulesetDeclNode* Parser::parse_ruleset() {
    auto* ruleset = m_arena.create<RulesetDeclNode>();
    const SourceLocation start = current().m_span.m_start;
    Token name = consume(TokenKind::Identifier, "Expected ruleset name");
    ruleset->m_name = name.m_symbol_id;
    if (check(TokenKind::Less)) ruleset->m_type_params = parse_generic_params();
    else error_here("a ruleset is a condition on types: write its type parameters, e.g. 'ruleset Small<T> { ... }'");
    if (match(TokenKind::Equal)) {
        ruleset->m_alias = parse_constraint();
        consume(TokenKind::Semicolon, "Expected ';' after 'ruleset " + std::string(StringInterner::get().resolve(ruleset->m_name)) + "<...> = ...'");
        ruleset->m_span = span_from(start);
        return ruleset;
    }
    consume(TokenKind::OpenBrace, "Expected '{' or '=' after the ruleset's type parameters");
    while (!check(TokenKind::CloseBrace) && !is_at_end()) {
        const size_t before = m_cursor;
        const SourceLocation item_start = current().m_span.m_start;
        if (check_identifier("requires") && peek().m_kind == TokenKind::OpenParen && looks_like_requires_params()) {
            advance();   // 'requires'
            RequiresBlock block;
            consume(TokenKind::OpenParen, "Expected '(' after 'requires'");
            while (!check(TokenKind::CloseParen) && !is_at_end()) {
                ParameterDecl param;
                param.m_span.m_start = current().m_span.m_start;
                Token param_name = consume(TokenKind::Identifier, "Expected a name for a made-up value, e.g. 'requires (c: &const C)'");
                if (param_name.m_kind == TokenKind::Invalid) break;
                param.m_name = param_name.m_symbol_id;
                consume(TokenKind::Colon, "Expected ':' and a type after '" + std::string(param_name.m_raw_lexeme) + "'");
                param.m_type = parse_type();
                param.m_span.m_end = previous_end();
                if (param.m_type == nullptr) break;
                block.m_params.push_back(param);
                if (!match(TokenKind::Comma)) break;
            }
            consume(TokenKind::CloseParen, "Expected ')' after the values of 'requires'");
            consume(TokenKind::OpenBrace, "Expected '{' and the expressions that must compile");
            while (!check(TokenKind::CloseBrace) && !is_at_end()) {
                const size_t requirement_start = m_cursor;
                ExprRequirement requirement;
                const SourceLocation expr_start = current().m_span.m_start;
                requirement.m_expr = parse_expression();
                if (requirement.m_expr == nullptr) {
                    synchronize_statement();
                    if (m_cursor == requirement_start) advance();
                    continue;
                }
                if (match(TokenKind::Arrow)) requirement.m_result = parse_type();
                if (check_identifier("nothrow")) {
                    error_here("'nothrow' requirements are not supported yet: Fool does not track which functions can panic");
                    advance();
                }
                requirement.m_span = span_from(expr_start);
                consume(TokenKind::Semicolon, "Expected ';' after a requirement");
                block.m_requirements.push_back(requirement);
            }
            consume(TokenKind::CloseBrace, "Expected '}' to close the requirements");
            block.m_span = span_from(item_start);
            ruleset->m_blocks.push_back(std::move(block));
        } else if (check_identifier("requires")) {
            advance();
            if (ConstraintNode* constraint = parse_constraint()) ruleset->m_constraints.push_back(constraint);
            consume(TokenKind::Semicolon, "Expected ';' after a 'requires' condition");
        } else if (check_identifier("field")) {
            advance();
            FieldRequirement field;
            // `field C::capacity: usize;`: the owner type, then `::` and the field's name
            if (!check(TokenKind::Identifier)) {
                error_here("Expected 'field Type::name: FieldType;'");
                synchronize_statement();
            } else {
                auto* owner = new_path_type();
                { const Token owner_name = advance(); owner->m_path.push_back(unaliased(owner_name.m_symbol_id, owner_name.m_span)); }
                if (check(TokenKind::Less)) owner->m_generic_args = parse_generic_args();
                owner->m_span = span_from(item_start);
                field.m_owner = owner;
                consume(TokenKind::DoubleColon, "Expected '::' and the field's name, e.g. 'field C::len: usize;'");
                Token field_name = consume(TokenKind::Identifier, "Expected the field's name");
                field.m_field = field_name.m_symbol_id;
                consume(TokenKind::Colon, "Expected ':' and the field's type");
                field.m_type = parse_type();
                field.m_span = span_from(item_start);
                consume(TokenKind::Semicolon, "Expected ';' after a field requirement");
                if (field.m_type != nullptr && field.m_field != INVALID_SYMBOL_ID) ruleset->m_fields.push_back(field);
            }
        } else if (check_identifier("type") && peek().m_kind == TokenKind::Identifier) {
            error_here("associated types ('type C::Item;') are not supported yet: Fool types have no member types");
            synchronize_statement();
        } else if (check(TokenKind::KwFn) || check(TokenKind::KwStatic) || check(TokenKind::KwAsync)) {
            // `fn len(this &const self) -> usize;`: a member function the first type parameter has; `fn T::name(...)` names another one
            const bool is_static_fn = match(TokenKind::KwStatic);
            const bool is_async = match(TokenKind::KwAsync);
            if (consume(TokenKind::KwFn, "Expected 'fn' in a ruleset's function").m_kind == TokenKind::Invalid) {
                synchronize_statement();
            } else if (FunctionDeclNode* fn = parse_function(is_async)) {
                const auto spelled = [](SymbolID id) { return std::string(StringInterner::get().resolve(id)); };
                if (fn->m_has_body) error(fn->m_span, "a function in a ruleset is a requirement: it ends with ';' and has no body");
                if (is_static_fn && fn->m_receiver.m_kind != ReceiverKind::None) {
                    error(fn->m_span, "a 'static' function has no receiver: remove 'static' or the 'this' parameter");
                } else if (!is_static_fn && fn->m_receiver.m_kind == ReceiverKind::None) {
                    error(fn->m_span, "'" + spelled(fn->m_name) + "' has no receiver, so it is a static function: write 'static fn'");
                }
                if (fn->m_owner != INVALID_SYMBOL_ID && std::ranges::none_of(ruleset->m_type_params, [fn](const GenericParam& p) { return p.m_name == fn->m_owner; })) {
                    error(fn->m_span, "'" + spelled(fn->m_owner) + "' is not a type parameter of ruleset '" + spelled(ruleset->m_name) + "'");
                } else {
                    ruleset->m_methods.push_back(fn);
                }
            }
        } else {
            error_here("Expected 'requires', 'fn', 'field' or '}' in a ruleset, found '" + describe(current()) + "'");
            synchronize_statement();
        }
        if (m_cursor == before) advance();
    }
    consume(TokenKind::CloseBrace, "Expected '}' to close the ruleset");
    ruleset->m_span = span_from(start);
    return ruleset;
}

/// After `requires`: `(name: Type, ...)` (made-up values) rather than a parenthesized condition such as `(N > 0)`.
bool Parser::looks_like_requires_params() const {
    // `requires (` then `)` (no values) or an identifier followed by ':' (not '::')
    if (peek(2).m_kind == TokenKind::CloseParen) return true;
    return peek(2).m_kind == TokenKind::Identifier && peek(3).m_kind == TokenKind::Colon;
}

/// `requires <condition>` after a signature or a field: null when there is none.
ConstraintNode* Parser::parse_condition_clause() {
    if (check_identifier("where")) error_here("a condition is written with 'requires', not 'where'");
    else if (!check_identifier("requires")) return nullptr;
    advance();
    return parse_constraint();
}

ConstraintNode* Parser::parse_constraint() {
    ConstraintNode* lhs = parse_constraint_and();
    while (lhs != nullptr && check(TokenKind::PipePipe)) {
        const SourceLocation start = lhs->m_span.m_start;
        advance();
        auto* node = m_arena.create<ConstraintNode>(ConstraintKind::Or);
        node->m_lhs = lhs;
        node->m_rhs = parse_constraint_and();
        if (node->m_rhs == nullptr) return nullptr;
        node->m_span = span_from(start);
        lhs = node;
    }
    return lhs;
}

ConstraintNode* Parser::parse_constraint_and() {
    ConstraintNode* lhs = parse_constraint_unary();
    while (lhs != nullptr && check(TokenKind::AmpAmp)) {
        const SourceLocation start = lhs->m_span.m_start;
        advance();
        auto* node = m_arena.create<ConstraintNode>(ConstraintKind::And);
        node->m_lhs = lhs;
        node->m_rhs = parse_constraint_unary();
        if (node->m_rhs == nullptr) return nullptr;
        node->m_span = span_from(start);
        lhs = node;
    }
    return lhs;
}

ConstraintNode* Parser::parse_constraint_unary() {
    const NestingScope nesting(*this);
    if (m_too_deep) return nullptr;
    const SourceLocation start = current().m_span.m_start;
    if (match(TokenKind::Bang)) {
        auto* node = m_arena.create<ConstraintNode>(ConstraintKind::Not);
        node->m_lhs = parse_constraint_unary();
        if (node->m_lhs == nullptr) return nullptr;
        node->m_span = span_from(start);
        return node;
    }
    if (check(TokenKind::OpenParen)) {
        // `(Hashable<T> || Small<T>)` groups conditions; `(N > 0)` / `(@size_of<T>() <= 8)` is a constant expression
        const bool group = peek().m_kind == TokenKind::OpenParen || peek().m_kind == TokenKind::Bang ||
                           (peek().m_kind == TokenKind::Identifier &&
                            (peek(2).m_kind == TokenKind::Less || (peek(2).m_kind == TokenKind::Colon)));
        if (group) {
            advance();
            ConstraintNode* inner = parse_constraint();
            consume(TokenKind::CloseParen, "Expected ')' to close the condition");
            return inner;
        }
        auto* node = m_arena.create<ConstraintNode>(ConstraintKind::Expr);
        advance();   // '('
        const bool saved_angle = m_in_angle_list;
        const bool saved_no_struct = m_no_struct_literal;
        m_in_angle_list = false;
        m_no_struct_literal = false;
        node->m_expr = parse_expression();
        m_in_angle_list = saved_angle;
        m_no_struct_literal = saved_no_struct;
        consume(TokenKind::CloseParen, "Expected ')' after the condition");
        if (node->m_expr == nullptr) return nullptr;
        node->m_span = span_from(start);
        return node;
    }
    if (check(TokenKind::Identifier) && peek().m_kind == TokenKind::Colon) {
        // `T: Shape`, `T: Hashable` (a ruleset of one type)
        auto* node = m_arena.create<ConstraintNode>(ConstraintKind::Implements);
        node->m_type = parse_type();
        consume(TokenKind::Colon, "Expected ':'");
        Token name = consume(TokenKind::Identifier, "Expected an interface or a ruleset after ':'");
        node->m_name = unaliased(name.m_symbol_id, name.m_span);
        if (check(TokenKind::Less)) node->m_args = parse_generic_args();
        node->m_each = match(TokenKind::DotDotDot);   // `Ts: Shape...`: for every type of the pack
        node->m_span = span_from(start);
        return node;
    }
    if (check(TokenKind::Identifier)) {
        auto* node = m_arena.create<ConstraintNode>(ConstraintKind::Ruleset);
        { const Token ruleset = advance(); node->m_name = unaliased(ruleset.m_symbol_id, ruleset.m_span); }
        if (!check(TokenKind::Less)) {
            error_here("Expected '<' and the types the condition is about, e.g. '" +
                       std::string(StringInterner::get().resolve(node->m_name)) + "<T>' (or 'T: " +
                       std::string(StringInterner::get().resolve(node->m_name)) + "')");
            return nullptr;
        }
        node->m_args = parse_generic_args();
        node->m_each = match(TokenKind::DotDotDot);   // `Implements<Ts, Shape>...`: for every type of the pack
        node->m_span = span_from(start);
        return node;
    }
    error_here("Expected a condition on types, such as 'Hashable<T>', 'T: Shape', '(N > 0)' or '!Pointer<T>', found '" + describe(current()) + "'");
    return nullptr;
}

ClassDeclNode* Parser::parse_class(bool is_struct) {
    auto* cls = m_arena.create<ClassDeclNode>();
    cls->m_is_struct = is_struct;
    Token name = consume(TokenKind::Identifier, is_struct ? "Expected struct name" : "Expected class name");
    cls->m_name = name.m_symbol_id;
    if (check(TokenKind::Less)) cls->m_type_params = parse_generic_params();
    if (match(TokenKind::Colon)) {
        // `class Dog: Animal, Shape { ... }`: a base class and interfaces. The base is stored first, as the private field `super`
        cls->m_base = parse_type();
        if (cls->m_base != nullptr) {
            ParameterDecl super_field(StringInterner::get().intern("super"), cls->m_base);
            super_field.m_span = cls->m_base->m_span;
            cls->m_fields.push_back(super_field);
        }
        while (match(TokenKind::Comma)) {
            if (TypeNode* interface = parse_type()) cls->m_interfaces.push_back(interface);
        }
    }

    consume(TokenKind::OpenBrace, "Expected '{' after type name");
    while (!check(TokenKind::CloseBrace) && !is_at_end()) {
        size_t before = m_cursor;
        std::vector<AttributeNode> attrs;
        if (at_macro_call()) {
            skip_macro_call(MacroPosition::Member);
            match(TokenKind::Semicolon);
            continue;
        }
        while (check(TokenKind::At) || check(TokenKind::Dollar)) {
            if (at_macro_attribute()) skip_macro_attribute(MacroPosition::Member);
            else attrs.push_back(parse_attribute());
        }

        const SourceLocation member_start = current().m_span.m_start;
        // Visibility of a member: a class's members are private to the file unit unless written `pub`; a struct's are public unless
        // written `priv`. `mod` makes a member usable in every file of the module, `pkg` in every module of the package. The keyword
        // that restates the default is accepted and changes nothing.
        const bool wrote_pub = match(TokenKind::KwPub);
        const bool wrote_priv = !wrote_pub && match(TokenKind::KwPriv);
        const bool wrote_mod = !wrote_pub && !wrote_priv && match(TokenKind::KwMod);
        const bool wrote_pkg = !wrote_pub && !wrote_priv && !wrote_mod && match(TokenKind::KwPkg);
        if (check(TokenKind::KwPub) || check(TokenKind::KwPriv) || check(TokenKind::KwMod) || check(TokenKind::KwPkg)) {
            if (wrote_pub || wrote_priv || wrote_mod || wrote_pkg) {
                error_here("a member has one of 'pub', 'pkg', 'mod' and 'priv', not two");
                advance();
            }
        }
        while (check(TokenKind::At) && (wrote_pub || wrote_priv || wrote_mod || wrote_pkg)) attrs.push_back(parse_attribute());   // `mod @implicit ctor ~fields;`
        const bool is_pub = wrote_pub || (is_struct && !wrote_priv && !wrote_mod && !wrote_pkg);
        const bool is_mod = wrote_mod;
        const bool is_pkg = wrote_pkg;
        // `virtual` / `override` / `shadow` / `final` before `fn` (contextual words: a field may still be named `virtual`)
        bool wrote_virtual = false, wrote_override = false, wrote_shadow = false, wrote_final = false;
        const auto is_dispatch_word = [&]() {
            return (check_identifier("virtual") || check_identifier("override") || check_identifier("shadow") || check_identifier("final")) &&
                   peek().m_kind != TokenKind::Colon && peek().m_kind != TokenKind::OpenParen;
        };
        while (is_dispatch_word()) {
            const std::string word(StringInterner::get().resolve(current().m_symbol_id));
            bool& flag = word == "virtual" ? wrote_virtual : word == "override" ? wrote_override : word == "shadow" ? wrote_shadow : wrote_final;
            if (flag) error_here("'" + word + "' is written twice");
            flag = true;
            advance();
        }
        const bool wrote_dispatch = wrote_virtual || wrote_override || wrote_shadow || wrote_final;
        const bool is_static = match(TokenKind::KwStatic);
        bool is_async = check(TokenKind::KwAsync);
        if (is_async) advance();
        if (wrote_dispatch && (is_static || !check(TokenKind::KwFn))) {
            error_here("'virtual', 'override', 'shadow' and 'final' apply to a method: write them right before 'fn' of a method with a receiver");
        }
        if (is_static && (check(TokenKind::KwVar) || check(TokenKind::KwConst) || check(TokenKind::KwConstx))) {
            // `static var count: i64 = 0;` is a variable of the type: a module-level variable that is reached as `Class::count`.
            if (VarDeclNode* var = parse_var_decl()) {
                var->m_is_pub = is_pub;
                var->m_is_mod = is_mod;
                var->m_is_pkg = is_pkg;
                var->m_span = SourceSpan{member_start, previous_end()};
                const std::string outer = m_current_namespace == INVALID_SYMBOL_ID ? std::string() : std::string(StringInterner::get().resolve(m_current_namespace)) + "::";
                var->m_namespace = StringInterner::get().intern(outer + std::string(StringInterner::get().resolve(cls->m_name)));
                if (!cls->m_type_params.empty()) error(var->m_span, "a static variable of a generic type is not supported (it would need one per instantiation)");
                cls->m_statics.push_back(var);
            }
        } else if (check(TokenKind::KwCtor) && peek().m_kind == TokenKind::Tilde && peek(2).m_kind == TokenKind::Identifier &&
                   StringInterner::get().resolve(peek(2).m_symbol_id) == "fields") {
            // `@implicit ctor ~fields;`: braces may still fill the fields although the type has constructors
            const Token at = current();
            advance();
            advance();
            advance();
            consume(TokenKind::Semicolon, "Expected ';' after 'ctor ~fields' (it has no parameters and no body)");
            bool implicit = false;
            for (const AttributeNode& attr : attrs) {
                if (StringInterner::get().resolve(attr.m_name) == "implicit" && attr.m_args.empty()) implicit = true;
                else error(attr.m_span, "'ctor ~fields' takes only '@implicit'");
            }
            if (!implicit) error(at.m_span, "write '@implicit ctor ~fields;': braces fill the fields without a call");
            if (cls->m_fields_ctor) error(at.m_span, "'ctor ~fields' is written twice");
            cls->m_fields_ctor = true;
            cls->m_fields_pub = is_pub;
            cls->m_fields_mod = is_mod;
            cls->m_fields_pkg = is_pkg;
        } else if (check(TokenKind::KwCtor) || check(TokenKind::KwDtor)) {
            if (is_static) error_here("a constructor is not 'static': it already belongs to the type");
            std::vector<GenericArg> self_args;
            for (const GenericParam& param : cls->m_type_params) {
                auto* arg_type = new_path_type();
                arg_type->m_path = {param.m_name};
                self_args.push_back(GenericArg{INVALID_SYMBOL_ID, arg_type, nullptr});
            }
            if (FunctionDeclNode* fn = parse_ctor_or_dtor(cls->m_name, self_args, false)) {
                fn->m_attributes = std::move(attrs);
                fn->m_is_pub = is_pub;
                fn->m_is_mod = is_mod;
                fn->m_is_pkg = is_pkg;
                cls->m_methods.push_back(fn);
            }
        } else if (match(TokenKind::KwFn)) {
            if (FunctionDeclNode* fn = parse_function(is_async)) {
                fn->m_attributes = std::move(attrs);
                fn->m_is_pub = is_pub;
                fn->m_is_mod = is_mod;
                fn->m_is_pkg = is_pkg;
                fn->m_is_virtual = wrote_virtual;
                fn->m_is_override = wrote_override;
                fn->m_is_shadow = wrote_shadow;
                fn->m_is_final = wrote_final;
                // The receiver tells a method from a static function; `static` makes the second kind easy to see.
                if (is_static && fn->m_receiver.m_kind != ReceiverKind::None) {
                    error(fn->m_span, "a 'static fn' has no receiver: remove 'static' or the 'this' parameter of '" + std::string(StringInterner::get().resolve(fn->m_name)) + "'");
                } else if (!is_static && fn->m_receiver.m_kind == ReceiverKind::None) {
                    error(fn->m_span, "'" + std::string(StringInterner::get().resolve(fn->m_name)) + "' has no receiver, so it is a static function: write 'static fn'");
                }
                // `fn begin(this &self)` and `fn begin(this &const self)`: a const pair (C++'s `begin()` / `begin() const`). The call
                // picks one by the object's constness; inside, the `&const` one is named `begin const`.
                for (FunctionDeclNode* other : cls->m_methods) {
                    if (other->m_name != fn->m_name) continue;
                    const ReceiverKind mine = fn->m_receiver.m_kind;
                    const ReceiverKind theirs = other->m_receiver.m_kind;
                    const bool pair = (mine == ReceiverKind::ByConstRef && theirs == ReceiverKind::ByMutRef) ||
                                      (mine == ReceiverKind::ByMutRef && theirs == ReceiverKind::ByConstRef);
                    if (!pair) break;   // reported as a duplicate by the checker
                    if (fn->m_params.size() != other->m_params.size()) {
                        error(fn->m_span, "the two methods '" + std::string(StringInterner::get().resolve(fn->m_name)) +
                                              "' of a const pair take the same parameters; only the receiver differs ('this &self' / 'this &const self')");
                    }
                    FunctionDeclNode* const_one = mine == ReceiverKind::ByConstRef ? fn : other;
                    const_one->m_name = StringInterner::get().intern(std::string(StringInterner::get().resolve(const_one->m_name)) + " const");
                    break;
                }
                cls->m_methods.push_back(fn);
            }
        } else if (is_static) {
            error_here("Expected 'fn', 'var', 'const' or 'constx' after 'static', found '" + describe(current()) + "'");
            synchronize_statement();
        } else if ((check(TokenKind::Identifier) && peek().m_kind == TokenKind::Colon) || check(TokenKind::KwMut)) {
            ParameterDecl field;
            field.m_is_pub = is_pub;
            field.m_is_mod = is_mod;
            field.m_is_pkg = is_pkg;
            field.m_span.m_start = current().m_span.m_start;
            if (match(TokenKind::KwMut)) {
                // `mut lock: Mutex;`: changeable through a const object, like C++'s `mutable`
                field.m_is_mut = true;
                if (!check(TokenKind::Identifier) || peek().m_kind != TokenKind::Colon) {
                    error_here("Expected a field after 'mut' ('mut name: Type;'): only fields are 'mut', found '" + describe(current()) + "'");
                    synchronize_statement();
                    continue;
                }
            }
            field.m_name = advance().m_symbol_id;
            advance(); // ':'
            field.m_type = parse_type();
            field.m_where = parse_condition_clause();   // `cache: u64 requires Hashable<T>;`: only in the instances that meet it
            field.m_span.m_end = previous_end();
            consume(TokenKind::Semicolon, "Expected ';' after field declaration");
            if (field.m_type != nullptr) cls->m_fields.push_back(field);
        } else {
            error_here("Expected field or method in type body, found '" + describe(current()) + "'");
            synchronize_statement();
        }
        if (m_cursor == before) advance();
    }
    consume(TokenKind::CloseBrace, "Expected '}' to close type body");
    return cls;
}

BlueprintDeclNode* Parser::parse_blueprint() {
    auto* blueprint = m_arena.create<BlueprintDeclNode>();
    Token name = consume(TokenKind::Identifier, "Expected blueprint name");
    blueprint->m_name = name.m_symbol_id;
    if (check(TokenKind::Less)) blueprint->m_type_params = parse_generic_params();

    consume(TokenKind::OpenBrace, "Expected '{' after blueprint name");
    while (!check(TokenKind::CloseBrace) && !is_at_end()) {
        size_t before = m_cursor;
        bool is_async = match(TokenKind::KwAsync);
        if (match(TokenKind::KwFn)) {
            if (FunctionDeclNode* fn = parse_function(is_async)) blueprint->m_declarations.push_back(fn);
        } else {
            error_here("Expected 'fn' inside blueprint, found '" + describe(current()) + "'");
            synchronize_statement();
        }
        if (m_cursor == before) advance();
    }
    consume(TokenKind::CloseBrace, "Expected '}' to close blueprint");
    return blueprint;
}

EnumDeclNode* Parser::parse_enum() {
    auto* en = m_arena.create<EnumDeclNode>();
    Token name = consume(TokenKind::Identifier, "Expected enum name");
    en->m_name = name.m_symbol_id;
    if (check(TokenKind::Less)) en->m_type_params = parse_generic_params();
    if (match(TokenKind::Colon)) {   // `enum Mode: u8`: the integer type of the variant values
        en->m_underlying = parse_type();
        if (en->m_underlying == nullptr) return en;
    }

    if (!match(TokenKind::OpenBrace)) {
        error_here("Expected '{' after enum name, found '" + describe(current()) + "'");
        synchronize_declaration();
        return en;
    }
    while (!check(TokenKind::CloseBrace) && !is_at_end()) {
        EnumVariant variant;
        variant.m_span.m_start = current().m_span.m_start;
        Token vname = consume(TokenKind::Identifier, "Expected enum variant name");
        if (vname.m_kind == TokenKind::Invalid) break;
        variant.m_name = vname.m_symbol_id;
        if (match(TokenKind::OpenParen)) {
            while (!check(TokenKind::CloseParen) && !is_at_end()) {
                TypeNode* payload = parse_type();
                if (payload == nullptr) break;
                variant.m_payload.push_back(payload);
                if (!match(TokenKind::Comma)) break;
            }
            consume(TokenKind::CloseParen, "Expected ')' after variant payload types");
        }
        if (match(TokenKind::Equal)) {   // `Read = 2`
            variant.m_value = parse_expression();
            if (variant.m_value == nullptr) {   // reported; skip to the next variant
                while (!check(TokenKind::Comma) && !check(TokenKind::CloseBrace) && !is_at_end()) advance();
            }
        }
        variant.m_span.m_end = previous_end();
        en->m_variants.push_back(std::move(variant));
        if (!match(TokenKind::Comma)) break;
    }
    consume(TokenKind::CloseBrace, "Expected '}' to close enum");
    return en;
}

VarDeclNode* Parser::parse_var_decl() {
    Token keyword = advance();
    BindingKind kind = BindingKind::Mutable;
    if (keyword.m_kind == TokenKind::KwConst) kind = BindingKind::Immutable;
    if (keyword.m_kind == TokenKind::KwConstx) kind = BindingKind::Constx;

    auto* var = m_arena.create<VarDeclNode>();
    var->m_kind = kind;
    Token name = consume(TokenKind::Identifier, "Expected variable name");
    if (name.m_kind == TokenKind::Invalid) {
        synchronize_statement();
        return nullptr;
    }
    var->m_name = name.m_symbol_id;
    if (match(TokenKind::Colon)) var->m_type = parse_type();
    if (match(TokenKind::Equal)) {
        // (an array's braces are its elements, never a macro: `var a: [u8; 4] = { 1, 2, 3, 4 };`)
        if (var->m_type != nullptr && var->m_type->m_kind != TypeNodeKind::Array && check(TokenKind::OpenBrace) && m_current_module != nullptr) {
            // `var x: Type = { ... };` is written by a macro (`macro m(init: nested) -> expr for Type`); the expansion replaces the braces
            // before the file is parsed for good, so here they are skipped like a macro call
            const size_t begin = m_cursor;
            const SourceLocation start = current().m_span.m_start;
            int depth = 0;
            while (!is_at_end()) {
                const TokenKind k = current().m_kind;
                if (k == TokenKind::OpenParen || k == TokenKind::OpenBracket || k == TokenKind::OpenBrace) ++depth;
                if (k == TokenKind::CloseParen || k == TokenKind::CloseBracket || k == TokenKind::CloseBrace) --depth;
                advance();
                if (depth == 0) break;
            }
            m_current_module->m_macro_calls.push_back(MacroCallSite{INVALID_SYMBOL_ID, begin, m_cursor, MacroPosition::Expr, SourceSpan{start, previous_end()}});
            var->m_initializer = m_arena.create<IntegerLiteralExpr>(int64_t{0});
        } else {
            var->m_initializer = parse_expression();
        }
    }

    if (kind != BindingKind::Mutable && var->m_initializer == nullptr) {
        error(name.m_span, "'" + std::string(keyword.m_raw_lexeme) + "' binding '" +
              std::string(name.m_raw_lexeme) + "' requires an initializer");
    }
    if (var->m_type == nullptr && var->m_initializer == nullptr) {
        error(name.m_span, "variable '" + std::string(name.m_raw_lexeme) +
              "' needs a type annotation or an initializer");
    }
    consume(TokenKind::Semicolon, "Expected ';' after variable declaration");
    var->m_module = m_current_section;
    return var;
}

// ---------------------------------------------------------------------------------------------
// Statements
// ---------------------------------------------------------------------------------------------

void Parser::synchronize_statement() {
    while (!is_at_end()) {
        if (check(TokenKind::Semicolon)) {
            advance();
            return;
        }
        if (check(TokenKind::CloseBrace)) return;
        switch (current().m_kind) {
            case TokenKind::KwReturn:
            case TokenKind::KwVar:
            case TokenKind::KwConst:
            case TokenKind::KwConstx:
            case TokenKind::KwIf:
            case TokenKind::KwWhile:
            case TokenKind::KwMatch:
            case TokenKind::KwFor:
            case TokenKind::KwBreak:
            case TokenKind::KwContinue:
            case TokenKind::KwFn:
                return;
            default:
                advance();
        }
    }
}

BlockStmt* Parser::parse_block() {
    const NestingScope nesting(*this);
    if (m_too_deep) return nullptr;
    SourceLocation start = current().m_span.m_start;
    if (!check(TokenKind::OpenBrace)) {
        error_here("Expected '{', found '" + describe(current()) + "'");
        return nullptr;
    }
    advance();
    auto* block = m_arena.create<BlockStmt>();
    bool saved_no_struct = m_no_struct_literal;
    bool saved_angle = m_in_angle_list;
    m_no_struct_literal = false;
    m_in_angle_list = false;
    while (!check(TokenKind::CloseBrace) && !is_at_end()) {
        size_t before = m_cursor;
        if (StmtNode* stmt = parse_statement()) block->m_statements.push_back(stmt);
        for (StmtNode* extra : m_extra_statements) block->m_statements.push_back(extra);
        m_extra_statements.clear();
        if (m_cursor == before) advance();
    }
    m_no_struct_literal = saved_no_struct;
    m_in_angle_list = saved_angle;
    consume(TokenKind::CloseBrace, "Expected '}' to close block");
    block->m_span = span_from(start);
    return block;
}

bool Parser::at_init_clause() const {
    if (!check(TokenKind::OpenParen)) return false;
    const TokenKind next = peek().m_kind;
    return next == TokenKind::KwVar || next == TokenKind::KwConst || next == TokenKind::KwConstx;
}

bool Parser::parse_init_clause(DeclStmt*& init, ExprNode*& condition) {
    advance(); // '('
    const SourceLocation init_start = current().m_span.m_start;
    VarDeclNode* var = parse_var_decl();
    if (var == nullptr) return false;
    var->m_span = span_from(init_start);
    init = m_arena.create<DeclStmt>(var);
    init->m_span = var->m_span;
    const bool saved = m_no_struct_literal;
    m_no_struct_literal = true;
    condition = parse_expression();
    m_no_struct_literal = saved;
    if (condition == nullptr) return false;
    consume(TokenKind::CloseParen, "Expected ')' after the condition");
    return true;
}

BlockStmt* Parser::scope_of(StmtNode* first, StmtNode* second, SourceSpan span) {
    auto* block = m_arena.create<BlockStmt>();
    block->m_statements = {first, second};
    block->m_span = span;
    return block;
}

StmtNode* Parser::parse_if() {
    const NestingScope nesting(*this);   // `else if` chains recurse here
    if (m_too_deep) return nullptr;
    SourceLocation start = current().m_span.m_start;
    advance(); // 'if'
    auto* stmt = m_arena.create<IfStmt>();

    // `if (var x = f(); x > 2) { ... } else { ... }` is `{ var x = f(); if (x > 2) { ... } else { ... } }`: x is seen in every branch
    DeclStmt* init = nullptr;
    bool saved = m_no_struct_literal;
    if (at_init_clause()) {
        if (!parse_init_clause(init, stmt->m_condition)) stmt->m_condition = nullptr;
    } else {
        m_no_struct_literal = true;
        stmt->m_condition = parse_expression();
        m_no_struct_literal = saved;
    }
    if (stmt->m_condition == nullptr) {
        synchronize_statement();
        return nullptr;
    }

    stmt->m_then = parse_block();
    if (stmt->m_then == nullptr) return nullptr;

    if (match(TokenKind::KwElse)) {
        stmt->m_else = check(TokenKind::KwIf) ? parse_if() : parse_block();
    }
    stmt->m_span = span_from(start);
    return init != nullptr ? scope_of(init, stmt, stmt->m_span) : static_cast<StmtNode*>(stmt);
}

StmtNode* Parser::parse_while() {
    SourceLocation start = current().m_span.m_start;
    advance(); // 'while'
    auto* stmt = m_arena.create<WhileStmt>();

    if (at_init_clause()) {
        // `while (var x = next(); x != null) { body }`: the declaration runs before every test, as
        // `while (true) { var x = next(); if (x != null) { body } else { break; } }`; `continue` runs it again
        DeclStmt* init = nullptr;
        ExprNode* condition = nullptr;
        if (!parse_init_clause(init, condition)) {
            synchronize_statement();
            return nullptr;
        }
        BlockStmt* body = parse_block();
        if (body == nullptr) return nullptr;
        const SourceSpan span = span_from(start);
        auto* test = m_arena.create<IfStmt>();
        test->m_condition = condition;
        test->m_then = body;
        auto* leave = m_arena.create<BlockStmt>();
        auto* stop = m_arena.create<BreakStmt>();
        stop->m_span = span;
        leave->m_statements.push_back(stop);
        leave->m_span = span;
        test->m_else = leave;
        test->m_span = span;
        auto* always = m_arena.create<BooleanLiteralExpr>(true);
        always->m_span = span;
        stmt->m_condition = always;
        stmt->m_body = scope_of(init, test, span);
        stmt->m_span = span;
        return stmt;
    }
    bool saved = m_no_struct_literal;
    m_no_struct_literal = true;
    stmt->m_condition = parse_expression();
    m_no_struct_literal = saved;
    if (stmt->m_condition == nullptr) {
        synchronize_statement();
        return nullptr;
    }
    stmt->m_body = parse_block();
    if (stmt->m_body == nullptr) return nullptr;
    stmt->m_span = span_from(start);
    return stmt;
}

/// An optional `if condition` after a pattern.
bool Parser::parse_match_guard(MatchArm& arm) {
    if (!match(TokenKind::KwIf)) return true;
    const bool saved = m_no_struct_literal;
    m_no_struct_literal = true;
    arm.m_guard = parse_expression();
    m_no_struct_literal = saved;
    return arm.m_guard != nullptr;
}

bool Parser::parse_match_pattern(MatchArm& arm) {
    if (!parse_match_pattern_head(arm)) return false;
    return parse_match_guard(arm);
}

bool Parser::parse_match_pattern_head(MatchArm& arm) {
    const SourceLocation arm_start = current().m_span.m_start;
    const TokenKind first = current().m_kind;
    const bool is_wild = first == TokenKind::Identifier && current().m_raw_lexeme == "_" &&
                         (peek().m_kind == TokenKind::FatArrow || peek().m_kind == TokenKind::KwIf);
    if (is_wild) {
        advance();
        arm.m_wildcard = true;
        return true;
    }
    // a lone name: it takes the whole value (`n if n > 3 => ...`)
    if (first == TokenKind::Identifier && (peek().m_kind == TokenKind::FatArrow || peek().m_kind == TokenKind::KwIf) &&
        !(current().m_raw_lexeme.front() >= 'A' && current().m_raw_lexeme.front() <= 'Z')) {
        arm.m_binding = current().symbol_id();
        advance();
        return true;
    }
    // scalar values: `1`, `-1`, `'a'`, `true`, `"text"`, `1 | 2`, `10..=20`, `0..10`
    if (first == TokenKind::IntegerLiteral || first == TokenKind::CharLiteral || first == TokenKind::StringLiteral || first == TokenKind::KwTrue ||
        first == TokenKind::KwFalse || first == TokenKind::Minus || first == TokenKind::FloatLiteral) {
        while (true) {
            MatchAlternative alternative;
            alternative.m_low = parse_unary();
            if (alternative.m_low == nullptr) return false;
            if (match(TokenKind::DotDot)) {
                alternative.m_inclusive = match(TokenKind::Equal);
                alternative.m_high = parse_unary();
                if (alternative.m_high == nullptr) return false;
            }
            arm.m_alternatives.push_back(alternative);
            if (!match(TokenKind::Pipe)) break;
        }
        return true;
    }
    if (!parse_variant_pattern(arm)) return false;
    // `Mode::Read | Mode::Write`: several variants with one action
    while (match(TokenKind::Pipe)) {
        if (!check(TokenKind::Identifier) || peek().m_kind != TokenKind::DoubleColon) {
            error_here("Expected another variant after '|', e.g. 'Mode::Read | Mode::Write', found '" + describe(current()) + "'");
            return false;
        }
        auto* other = m_arena.create<MatchArm>();
        const SourceLocation other_start = current().m_span.m_start;
        if (!parse_variant_pattern(*other)) return false;
        other->m_span = span_from(other_start);
        arm.m_others.push_back(other);
    }
    return true;
}

bool Parser::parse_variant_pattern(MatchArm& arm) {
    const SourceLocation arm_start = current().m_span.m_start;
    while (true) {
        Token segment = consume(TokenKind::Identifier, "Expected a pattern: 'Shape::Circle', a literal value, a name or '_'");
        if (segment.m_kind != TokenKind::Identifier) return false;
        arm.m_path.push_back(arm.m_path.empty() ? unaliased(segment.symbol_id(), segment.m_span) : segment.symbol_id());
        if (!match(TokenKind::DoubleColon)) break;
    }
    if (arm.m_path.size() != 2) {
        error(span_from(arm_start), "A match pattern names a variant as 'Enum::Variant' (or is a literal value, a lowercase name that takes the value, or '_')");
    }
    if (match(TokenKind::OpenParen)) {
        arm.m_has_bindings = true;
        while (!check(TokenKind::CloseParen) && !is_at_end()) {
            MatchBinding binding;
            binding.m_span = current().m_span;
            const TokenKind head = current().m_kind;
            if ((head == TokenKind::Identifier && peek().m_kind == TokenKind::DoubleColon) || head == TokenKind::IntegerLiteral || head == TokenKind::CharLiteral ||
                head == TokenKind::StringLiteral || head == TokenKind::KwTrue || head == TokenKind::KwFalse || head == TokenKind::Minus || head == TokenKind::FloatLiteral) {
                // a pattern inside the pattern: `Shape::Circle(r)`, `0`, `1 | 2`, `'a'..='z'`
                binding.m_nested = m_arena.create<MatchArm>();
                binding.m_nested->m_span = current().m_span;
                if (!parse_match_pattern_head(*binding.m_nested)) return false;
                arm.m_bindings.push_back(binding);
                if (!match(TokenKind::Comma)) break;
                continue;
            }
            Token name = consume(TokenKind::Identifier, "Expected a name for the payload value (or '_')");
            if (name.m_kind != TokenKind::Identifier) return false;
            binding.m_name = name.symbol_id();
            binding.m_ignored = name.m_raw_lexeme == "_";
            arm.m_bindings.push_back(binding);
            if (!match(TokenKind::Comma)) break;
        }
        consume(TokenKind::CloseParen, "Expected ')' after the payload names");
    }
    return true;
}

ExprNode* Parser::parse_match_expression() {
    SourceLocation start = current().m_span.m_start;
    advance(); // 'match'
    auto* expr = m_arena.create<MatchExpr>();

    bool saved_no_struct = m_no_struct_literal;
    bool saved_angle = m_in_angle_list;
    m_no_struct_literal = true;
    m_in_angle_list = false;
    expr->m_subject = parse_expression();
    m_no_struct_literal = saved_no_struct;
    m_in_angle_list = saved_angle;
    if (expr->m_subject == nullptr) return nullptr;
    if (!check(TokenKind::OpenBrace)) {
        error_here("Expected '{' after the value of 'match', found '" + describe(current()) + "'");
        return nullptr;
    }
    advance();

    while (!check(TokenKind::CloseBrace) && !is_at_end()) {
        MatchArm arm;
        const SourceLocation arm_start = current().m_span.m_start;
        if (!parse_match_pattern(arm)) return nullptr;
        consume(TokenKind::FatArrow, "Expected '=>' after the match pattern");
        if (check(TokenKind::OpenBrace)) {
            error_here("An arm of a 'match' expression gives a value, not a block: write 'Shape::Empty => 0.0,'");
            (void)parse_block();   // skip the block so it does not cascade into more errors
            if (!match(TokenKind::Comma)) { if (check(TokenKind::CloseBrace)) break; }
            continue;
        }
        saved_no_struct = m_no_struct_literal;
        saved_angle = m_in_angle_list;
        m_no_struct_literal = false;
        m_in_angle_list = false;
        arm.m_value = parse_expression();
        m_no_struct_literal = saved_no_struct;
        m_in_angle_list = saved_angle;
        if (arm.m_value == nullptr) return nullptr;
        arm.m_span = span_from(arm_start);
        expr->m_arms.push_back(std::move(arm));
        if (match(TokenKind::Comma)) continue;   // arms are separated by commas; the last one may omit it
        if (check(TokenKind::CloseBrace)) break;
        // Report the missing comma and read on as if it were there, so one slip is one error.
        error_here("Expected ',' after the value of a match arm, found '" + describe(current()) + "'");
        if (is_at_end()) break;
    }
    consume(TokenKind::CloseBrace, "Expected '}' to close 'match'");
    if (expr->m_arms.empty()) error(span_from(start), "A 'match' needs at least one arm");
    expr->m_span = span_from(start);
    return expr;
}

StmtNode* Parser::parse_match() {
    SourceLocation start = current().m_span.m_start;
    advance(); // 'match'
    auto* stmt = m_arena.create<MatchStmt>();

    // `match (const r = parse(s); r) { ... }` is `{ const r = parse(s); match (r) { ... } }`
    DeclStmt* init = nullptr;
    bool saved = m_no_struct_literal;
    if (at_init_clause()) {
        if (!parse_init_clause(init, stmt->m_subject)) stmt->m_subject = nullptr;
    } else {
        m_no_struct_literal = true;
        stmt->m_subject = parse_expression();
        m_no_struct_literal = saved;
    }
    if (stmt->m_subject == nullptr) {
        synchronize_statement();
        return nullptr;
    }
    if (!check(TokenKind::OpenBrace)) {
        error_here("Expected '{' after the value of 'match', found '" + describe(current()) + "'");
        synchronize_statement();
        return nullptr;
    }
    advance();

    while (!check(TokenKind::CloseBrace) && !is_at_end()) {
        MatchArm arm;
        const SourceLocation arm_start = current().m_span.m_start;
        if (!parse_match_pattern(arm)) { synchronize_statement(); return nullptr; }
        consume(TokenKind::FatArrow, "Expected '=>' after the match pattern");
        arm.m_body = parse_block();
        if (arm.m_body == nullptr) { synchronize_statement(); return nullptr; }
        arm.m_span = span_from(arm_start);
        stmt->m_arms.push_back(std::move(arm));
        match(TokenKind::Comma);   // an optional comma between arms
    }
    consume(TokenKind::CloseBrace, "Expected '}' to close 'match'");
    if (stmt->m_arms.empty()) error(span_from(start), "A 'match' needs at least one arm");
    stmt->m_span = span_from(start);
    return init != nullptr ? scope_of(init, stmt, stmt->m_span) : static_cast<StmtNode*>(stmt);
}

/// `for (i in a..b)` and, with b included, `for (i in a..=b)`. Written as the loop over a counter it stands for:
///     { var __from = a; const __to = b; for (; __from < __to; ) { var i = __from; __from = __from + 1; ... } }
///     { var __from = a; const __to = b;
///       for (var __more = __from <= __to; __more; ) { var i = __from; if (__from == __to) { __more = false; } else { __from = __from + 1; } ... } }
/// The counter moves before the body runs, so `continue` needs no step, and it never moves past `b`: `0..=255` ends on a `u8`.
/// `a` and `b` are evaluated once, in that order. `i` is a copy: changing it does not change the walk.
/// The checker (`check_range_loop`) reads the two ends from the names in the first comparison.
StmtNode* Parser::parse_for_range(SourceLocation start, ForStmt* stmt, ExprNode* low, SymbolID name, SourceSpan name_span, bool read_only) {
    const auto failed = [&]() -> StmtNode* {
        m_for_in_failed = true;
        return nullptr;
    };
    advance(); // '..'
    const bool inclusive = match(TokenKind::Equal);
    ExprNode* high = parse_expression(get_precedence(TokenKind::DotDot));
    if (high == nullptr) {
        synchronize_statement();
        return failed();
    }
    const SourceSpan ends{low->m_span.m_start, high->m_span.m_end};
    consume(TokenKind::CloseParen, "Expected ')' after the range of the 'for' loop");
    BlockStmt* body = parse_block();
    if (body == nullptr) return failed();

    const SourceSpan span = span_from(start);
    auto& interner = StringInterner::get();
    const std::string number = std::to_string(start.m_offset);
    const SymbolID from = interner.intern("__from" + number);
    const SymbolID to = interner.intern("__to" + number);
    const SymbolID more = interner.intern("__more" + number);
    const auto identifier = [&](SymbolID id) {
        auto* node = m_arena.create<IdentifierExpr>(id);
        node->m_span = ends;
        return node;
    };
    const auto binary = [&](TokenKind op, ExprNode* lhs, ExprNode* rhs) {
        auto* node = m_arena.create<BinaryExpr>(op, lhs, rhs);
        node->m_span = ends;
        return node;
    };
    const auto run = [&](ExprNode* expr) {
        auto* node = m_arena.create<ExprStmt>(expr);
        node->m_span = ends;
        return node;
    };
    const auto declare = [&](SymbolID id, ExprNode* value, BindingKind kind, const SourceSpan& where) {
        auto* var = m_arena.create<VarDeclNode>(id, nullptr, value, kind);
        var->m_span = where;
        auto* decl = m_arena.create<DeclStmt>(var);
        decl->m_span = where;
        return decl;
    };
    auto* one = m_arena.create<IntegerLiteralExpr>(int64_t{1});
    one->m_span = ends;
    StmtNode* forward = run(binary(TokenKind::Equal, identifier(from), binary(TokenKind::Plus, identifier(from), one)));

    if (inclusive) {
        stmt->m_init = declare(more, binary(TokenKind::LessEqual, identifier(from), identifier(to)), BindingKind::Mutable, ends);
        stmt->m_condition = identifier(more);
        auto* no = m_arena.create<BooleanLiteralExpr>(false);
        no->m_span = ends;
        auto* at_end = m_arena.create<IfStmt>();
        at_end->m_span = ends;
        at_end->m_condition = binary(TokenKind::EqualEqual, identifier(from), identifier(to));
        at_end->m_then = m_arena.create<BlockStmt>();
        at_end->m_then->m_span = ends;
        at_end->m_then->m_statements.push_back(run(binary(TokenKind::Equal, identifier(more), no)));
        auto* otherwise = m_arena.create<BlockStmt>();
        otherwise->m_span = ends;
        otherwise->m_statements.push_back(forward);
        at_end->m_else = otherwise;
        forward = at_end;
    } else {
        stmt->m_condition = binary(TokenKind::Less, identifier(from), identifier(to));
    }
    StmtNode* counter = declare(name, identifier(from), read_only ? BindingKind::Immutable : BindingKind::Mutable, name_span);
    body->m_statements.insert(body->m_statements.begin(), {counter, forward});
    stmt->m_body = body;
    stmt->m_each = ForEachForm::Range;
    stmt->m_span = span;

    auto* whole = m_arena.create<BlockStmt>();
    whole->m_span = span;
    whole->m_statements.push_back(declare(from, low, BindingKind::Mutable, low->m_span));
    whole->m_statements.push_back(declare(to, high, BindingKind::Immutable, high->m_span));
    whole->m_statements.push_back(stmt);
    return whole;
}

/// `for (x in v)`, `for (const x in v)`, `for (&x in v)` / `for (x: &auto in v)`, `for (&const x in v)` / `for (x: &const auto in v)`.
/// Written as the loop over an iterator it stands for:
///     for (var __it = v.iter(); __it.hasNext(); ) { var x = *__it.next(); ... }
/// A value form copies the element out of the reference `next()` gives; a reference form keeps the reference, and `&const x` keeps
/// it read-only whatever the iterator gives. The loop records its form (`m_each`): the checker turns `iter()` into the read-only
/// `constIter()` for the forms that do not change the elements, when the collection has one, and rejects `&x` over a read-only
/// collection or iterator. Returns null when the header is not this form (nothing consumed).
StmtNode* Parser::parse_for_in(SourceLocation start, ForStmt* stmt) {
    const auto kind_at = [&](size_t i) { return i == 0 ? current().m_kind : peek(i).m_kind; };
    const SymbolID auto_symbol = StringInterner::get().intern("auto");
    const auto is_auto = [&](size_t i) { return kind_at(i) == TokenKind::Identifier && (i == 0 ? current() : peek(i)).m_symbol_id == auto_symbol; };
    bool by_value = false;
    bool read_only = false;   // `const x`, `&const x`, `x: &const auto`
    size_t name_at = 0;
    if (kind_at(0) == TokenKind::Identifier && kind_at(1) == TokenKind::KwIn) {
        by_value = true;
    } else if (kind_at(0) == TokenKind::KwConst && kind_at(1) == TokenKind::Identifier && kind_at(2) == TokenKind::KwIn) {
        by_value = true;
        read_only = true;
        name_at = 1;
    } else if (kind_at(0) == TokenKind::Ampersand && kind_at(1) == TokenKind::Identifier && kind_at(2) == TokenKind::KwIn) {
        name_at = 1;
    } else if (kind_at(0) == TokenKind::Ampersand && kind_at(1) == TokenKind::KwConst && kind_at(2) == TokenKind::Identifier && kind_at(3) == TokenKind::KwIn) {
        read_only = true;
        name_at = 2;
    } else if (kind_at(0) == TokenKind::Identifier && kind_at(1) == TokenKind::Colon && kind_at(2) == TokenKind::Ampersand && is_auto(3) && kind_at(4) == TokenKind::KwIn) {
        // `x: &auto in v`
    } else if (kind_at(0) == TokenKind::Identifier && kind_at(1) == TokenKind::Colon && kind_at(2) == TokenKind::Ampersand && kind_at(3) == TokenKind::KwConst &&
               is_auto(4) && kind_at(5) == TokenKind::KwIn) {
        read_only = true;   // `x: &const auto in v`
    } else {
        return nullptr;
    }
    const SymbolID name = (name_at == 0 ? current() : peek(name_at)).m_symbol_id;
    const SourceSpan name_span = (name_at == 0 ? current() : peek(name_at)).m_span;
    while (!check(TokenKind::KwIn)) advance();
    advance(); // 'in'
    ExprNode* iterable = parse_expression(get_precedence(TokenKind::DotDot));   // stops before '..'
    if (iterable == nullptr) {
        synchronize_statement();
        m_for_in_failed = true;
        return nullptr;
    }
    if (check(TokenKind::DotDot)) {
        if (!by_value) error(name_span, "a range has no elements to refer to: write 'for (i in a..b)' or 'for (const i in a..b)'");
        return parse_for_range(start, stmt, iterable, name, name_span, read_only);
    }
    consume(TokenKind::CloseParen, "Expected ')' after the collection of the 'for' loop");
    BlockStmt* body = parse_block();
    if (body == nullptr) {
        m_for_in_failed = true;
        return nullptr;
    }
    const SourceSpan span = span_from(start);
    auto& interner = StringInterner::get();
    const SymbolID cursor = interner.intern("__it" + std::to_string(start.m_offset));
    const auto identifier = [&](SymbolID id) {
        auto* node = m_arena.create<IdentifierExpr>(id);
        node->m_span = span;
        return node;
    };
    const auto call_method = [&](SymbolID object, std::string_view method) {
        auto* member = m_arena.create<MemberExpr>(identifier(object), interner.intern(std::string(method)));
        member->m_span = span;
        auto* call = m_arena.create<CallExpr>();
        call->m_callee = member;
        call->m_span = span;
        return call;
    };

    // var __it = v.iter();   (the checker may make it `v.constIter()`, see above)
    auto* member = m_arena.create<MemberExpr>(iterable, interner.intern("iter"));
    member->m_span = span;
    auto* start_call = m_arena.create<CallExpr>();
    start_call->m_callee = member;
    start_call->m_span = span;
    auto* cursor_var = m_arena.create<VarDeclNode>(cursor, nullptr, start_call, BindingKind::Mutable);
    cursor_var->m_span = span;
    auto* cursor_decl = m_arena.create<DeclStmt>(cursor_var);
    cursor_decl->m_span = span;
    stmt->m_init = cursor_decl;
    stmt->m_condition = call_method(cursor, "hasNext");
    stmt->m_each = by_value ? (read_only ? ForEachForm::ConstCopy : ForEachForm::Copy) : (read_only ? ForEachForm::ConstRef : ForEachForm::Ref);

    // var x = *__it.next();  (value forms)  or  var x = __it.next();  (reference forms)
    ExprNode* element = call_method(cursor, "next");
    if (by_value) {
        element = m_arena.create<UnaryExpr>(TokenKind::Star, element);
        element->m_span = span;
    }
    auto* element_var = m_arena.create<VarDeclNode>(name, nullptr, element, by_value && read_only ? BindingKind::Immutable : BindingKind::Mutable);
    element_var->m_read_only_view = !by_value && read_only;   // `&const x` over the mutable `iter()` still cannot change the element
    element_var->m_span = name_span;
    auto* element_decl = m_arena.create<DeclStmt>(element_var);
    element_decl->m_span = name_span;
    body->m_statements.insert(body->m_statements.begin(), element_decl);
    stmt->m_body = body;
    stmt->m_span = span;
    return stmt;
}

StmtNode* Parser::parse_for() {
    SourceLocation start = current().m_span.m_start;
    advance(); // 'for'
    auto* stmt = m_arena.create<ForStmt>();

    if (!check(TokenKind::OpenParen)) {
        error_here("Expected '(' after 'for', found '" + describe(current()) +
                   "': write 'for (var i: T = start; condition; step) { ... }' or 'for (x in collection) { ... }'");
        while (!is_at_end() && !check(TokenKind::OpenBrace) && !check(TokenKind::Semicolon) && !check(TokenKind::CloseBrace)) advance();
        if (check(TokenKind::OpenBrace)) (void)parse_block(); // skip the body so it does not cascade into more errors
        return nullptr;
    }
    advance(); // '('

    if (StmtNode* each = parse_for_in(start, stmt)) return each;
    if (m_for_in_failed) { m_for_in_failed = false; return nullptr; }

    // init: a declaration (which consumes its own ';'), an expression statement, or nothing
    if (check(TokenKind::Semicolon)) {
        advance();
    } else if (check(TokenKind::KwVar) || check(TokenKind::KwConst) || check(TokenKind::KwConstx)) {
        SourceLocation init_start = current().m_span.m_start;
        VarDeclNode* var = parse_var_decl();
        if (var == nullptr) return nullptr;
        var->m_span = span_from(init_start);
        auto* decl_stmt = m_arena.create<DeclStmt>(var);
        decl_stmt->m_span = var->m_span;
        stmt->m_init = decl_stmt;
    } else {
        SourceLocation init_start = current().m_span.m_start;
        ExprNode* init = parse_expression();
        if (init == nullptr) {
            synchronize_statement();
            return nullptr;
        }
        consume(TokenKind::Semicolon, "Expected ';' after the loop initializer");
        auto* init_stmt = m_arena.create<ExprStmt>(init);
        init_stmt->m_span = span_from(init_start);
        stmt->m_init = init_stmt;
    }

    // condition
    if (!check(TokenKind::Semicolon)) {
        stmt->m_condition = parse_expression();
        if (stmt->m_condition == nullptr) {
            synchronize_statement();
            return nullptr;
        }
    }
    consume(TokenKind::Semicolon, "Expected ';' after the loop condition");

    // step
    if (!check(TokenKind::CloseParen)) {
        stmt->m_step = parse_expression();
        if (stmt->m_step == nullptr) {
            synchronize_statement();
            return nullptr;
        }
    }
    consume(TokenKind::CloseParen, "Expected ')' after the loop step");

    stmt->m_body = parse_block();
    if (stmt->m_body == nullptr) return nullptr;
    stmt->m_span = span_from(start);
    return stmt;
}

/// Whether the expression asks for the size of a pack (`@len(args)`), somewhere in its operators.
bool Parser::mentions_pack_length(const ExprNode* expr) {
    if (const auto* intrinsic = fast_cast<const IntrinsicCallExpr*>(expr)) return intrinsic->m_type == nullptr && StringInterner::get().resolve(intrinsic->m_name) == "len";
    if (const auto* binary = fast_cast<const BinaryExpr*>(expr)) return mentions_pack_length(binary->m_lhs) || mentions_pack_length(binary->m_rhs);
    if (const auto* unary = fast_cast<const UnaryExpr*>(expr)) return mentions_pack_length(unary->m_operand);
    return false;
}

StmtNode* Parser::parse_pack_for_stmt() {
    SourceLocation start = current().m_span.m_start;
    advance(); // '@'
    advance(); // 'for'
    auto* stmt = m_arena.create<PackForStmt>();
    consume(TokenKind::OpenParen, "Expected '(' after '@for', e.g. '@for (x in args) { ... }'");
    const Token name = consume(TokenKind::Identifier, "Expected the name of each value after '@for ('");
    stmt->m_var = name.m_symbol_id;
    if (!check(TokenKind::KwIn)) {
        error_here("Expected 'in' and a pack after the name, e.g. '@for (x in args) { ... }'");
        synchronize_statement();
        return nullptr;
    }
    advance();
    const Token pack = consume(TokenKind::Identifier, "Expected the pack parameter to go through after 'in'");
    stmt->m_pack = pack.m_symbol_id;
    stmt->m_pack_span = pack.m_span;
    consume(TokenKind::CloseParen, "Expected ')' after the pack of '@for'");
    BlockStmt* body = parse_block();
    if (body == nullptr) return nullptr;
    stmt->m_statements = std::move(body->m_statements);
    stmt->m_span = span_from(start);
    return stmt;
}

/// Function-body form: `@if cond { ... } @elif cond { ... } @else { ... }`
StmtNode* Parser::parse_conditional_stmt() {
    SourceLocation start = current().m_span.m_start;
    advance(); // '@'
    advance(); // 'if'
    auto* stmt = m_arena.create<ConditionalStmt>();

    bool is_else = false;
    while (true) {
        ConditionalBranch branch;
        if (!is_else) {
            // `@if Hashable<T> { ... }` / `@if T: Shape { ... }`: a condition on types, decided for each instance of the generic
            if ((check(TokenKind::Identifier) && (peek().m_kind == TokenKind::Less || peek().m_kind == TokenKind::Colon)) ||
                (check(TokenKind::Bang) && peek().m_kind == TokenKind::Identifier && peek(2).m_kind == TokenKind::Less)) {
                const size_t save = m_cursor;
                begin_speculation();
                ConstraintNode* constraint = parse_constraint();
                const bool ok = end_speculation() && constraint != nullptr && check(TokenKind::OpenBrace);
                if (ok) branch.m_constraint = constraint;
                else m_cursor = save;
            }
        }
        if (!is_else && branch.m_constraint == nullptr) {
            bool saved = m_no_struct_literal;
            m_no_struct_literal = true;
            branch.m_condition = parse_expression();
            m_no_struct_literal = saved;
            if (branch.m_condition == nullptr) {
                synchronize_statement();
                return nullptr;
            }
            if (mentions_pack_length(branch.m_condition)) {
                // `@if (@len(rest) > 0)`: the size of a pack is known in each instance, so the branch is chosen there, like `@if Hashable<T>`
                auto* constraint = m_arena.create<ConstraintNode>(ConstraintKind::Expr);
                constraint->m_expr = branch.m_condition;
                constraint->m_span = branch.m_condition->m_span;
                branch.m_constraint = constraint;
                branch.m_condition = nullptr;
            }
        }
        BlockStmt* body = parse_block();
        if (body == nullptr) return nullptr;
        branch.m_body = std::move(body->m_statements);
        stmt->m_branches.push_back(std::move(branch));

        if (is_else) break;
        if (check(TokenKind::At) && peek().m_kind == TokenKind::Identifier && peek().m_raw_lexeme == "elif") {
            advance();
            advance();
        } else if (check(TokenKind::At) && peek().m_kind == TokenKind::KwElse) {
            advance();
            advance();
            is_else = true;
        } else {
            break;
        }
    }
    stmt->m_span = span_from(start);
    return stmt;
}

StmtNode* Parser::parse_binding(SourceLocation start) {
    // `var (q, r) = divmod(17, 5);` / `const { x, y: py, .. } = point;` become a hidden variable holding the value and one variable per
    // name, read from it: `var <take N> = divmod(17, 5); var q = <take N>.0; var r = <take N>.1;`. Parts that are not named stay in the
    // hidden variable and are dropped with it.
    const Token keyword = advance();
    if (keyword.m_kind == TokenKind::KwConstx) error(keyword.m_span, "a structured binding is 'var' or 'const', not 'constx'");
    const BindingKind kind = keyword.m_kind == TokenKind::KwVar ? BindingKind::Mutable : BindingKind::Immutable;
    const bool tuple = check(TokenKind::OpenParen);
    advance();
    struct Part {
        SymbolID m_from{INVALID_SYMBOL_ID};   // the field (struct) or the position (tuple), as a member name
        SymbolID m_name{INVALID_SYMBOL_ID};   // the variable
        SourceSpan m_span;
    };
    std::vector<Part> parts;
    size_t position = 0;
    bool rest = false;
    const TokenKind close = tuple ? TokenKind::CloseParen : TokenKind::CloseBrace;
    while (!check(close) && !is_at_end()) {
        if (!tuple && match(TokenKind::DotDot)) {
            rest = true;
            break;
        }
        const Token name = consume(TokenKind::Identifier, tuple ? "Expected a name or '_' in the tuple binding" : "Expected a field name or '..' in the struct binding");
        if (name.m_kind == TokenKind::Invalid) {
            synchronize_statement();
            return nullptr;
        }
        Part part;
        part.m_span = name.m_span;
        if (tuple) {
            part.m_from = StringInterner::get().intern(std::to_string(position++));
            if (StringInterner::get().resolve(name.m_symbol_id) != "_") part.m_name = name.m_symbol_id;
        } else {
            part.m_from = name.m_symbol_id;
            part.m_name = name.m_symbol_id;
            if (match(TokenKind::Colon)) {   // `width: w` binds the field `width` to `w`
                const Token renamed = consume(TokenKind::Identifier, "Expected the variable's name after ':'");
                part.m_name = renamed.m_symbol_id;
            }
        }
        if (part.m_name != INVALID_SYMBOL_ID) {
            for (const Part& earlier : parts) {
                if (earlier.m_name == part.m_name) error(part.m_span, "'" + std::string(StringInterner::get().resolve(part.m_name)) + "' is bound twice");
            }
        }
        parts.push_back(part);
        if (!match(TokenKind::Comma)) break;
    }
    consume(close, tuple ? "Expected ')' to close the tuple binding" : "Expected '}' to close the struct binding");
    auto* hidden = m_arena.create<VarDeclNode>();
    hidden->m_name = StringInterner::get().intern("<take " + std::to_string(m_take_count++) + ">");
    hidden->m_kind = BindingKind::Mutable;
    if (tuple) hidden->m_take_arity = static_cast<int>(position);
    hidden->m_take_rest = rest;
    if (!tuple) {
        for (const Part& part : parts) hidden->m_take_fields.push_back(part.m_from);
        if (parts.empty() && !rest) error(span_from(start), "a struct binding names at least one field ('var { x } = p;')");
    }
    if (match(TokenKind::Colon)) hidden->m_type = parse_type();
    consume(TokenKind::Equal, "Expected '=' and a value after the binding");
    hidden->m_initializer = parse_expression();
    consume(TokenKind::Semicolon, "Expected ';' after the binding");
    hidden->m_span = span_from(start);
    if (hidden->m_initializer == nullptr) return nullptr;
    for (const Part& part : parts) {
        if (part.m_name == INVALID_SYMBOL_ID) continue;   // `_`
        auto* from = m_arena.create<IdentifierExpr>(hidden->m_name);
        from->m_span = part.m_span;
        auto* read = m_arena.create<MemberExpr>(from, part.m_from);
        read->m_span = part.m_span;
        auto* var = m_arena.create<VarDeclNode>();
        var->m_name = part.m_name;
        var->m_kind = kind;
        var->m_initializer = read;
        var->m_span = part.m_span;
        auto* stmt = m_arena.create<DeclStmt>(var);
        stmt->m_span = part.m_span;
        m_extra_statements.push_back(stmt);
    }
    auto* stmt = m_arena.create<DeclStmt>(hidden);
    stmt->m_span = hidden->m_span;
    return stmt;
}

StmtNode* Parser::parse_statement() {
    const NestingScope nesting(*this);
    if (m_too_deep) return nullptr;
    SourceLocation start = current().m_span.m_start;
    switch (current().m_kind) {
        case TokenKind::KwReturn: {
            advance();
            auto* ret = m_arena.create<ReturnStmt>();
            if (!check(TokenKind::Semicolon)) {
                ret->m_value = parse_expression();
                if (ret->m_value == nullptr) {
                    synchronize_statement();
                    return nullptr;
                }
            }
            consume(TokenKind::Semicolon, "Expected ';' after return statement");
            ret->m_span = span_from(start);
            return ret;
        }
        case TokenKind::KwVar:
        case TokenKind::KwConst:
        case TokenKind::KwConstx: {
            if (peek().m_kind == TokenKind::OpenParen || peek().m_kind == TokenKind::OpenBrace) return parse_binding(start);
            VarDeclNode* var = parse_var_decl();
            if (var == nullptr) return nullptr;
            var->m_span = span_from(start);
            auto* decl_stmt = m_arena.create<DeclStmt>(var);
            decl_stmt->m_span = var->m_span;
            return decl_stmt;
        }
        case TokenKind::KwIf:
            return parse_if();
        case TokenKind::KwWhile:
            return parse_while();
        case TokenKind::KwMatch:
            return parse_match();
        case TokenKind::KwFor:
            return parse_for();
        case TokenKind::KwBreak:
        case TokenKind::KwContinue: {
            bool is_break = (advance().m_kind == TokenKind::KwBreak);
            consume(TokenKind::Semicolon, "Expected ';' after loop control statement");
            StmtNode* stmt = is_break ? static_cast<StmtNode*>(m_arena.create<BreakStmt>())
                                      : static_cast<StmtNode*>(m_arena.create<ContinueStmt>());
            stmt->m_span = span_from(start);
            return stmt;
        }
        case TokenKind::OpenBrace:
            return parse_block();
        case TokenKind::Dollar:
            if (at_macro_call()) {
                skip_macro_call(MacroPosition::Stmt);
                match(TokenKind::Semicolon);
                return m_arena.create<BlockStmt>();   // a placeholder: the expansion replaces the tokens and the file is parsed again
            }
            break;
        case TokenKind::At: {
            const Token& next = peek();
            if (next.m_kind == TokenKind::KwIf) return parse_conditional_stmt();
            if (next.m_kind == TokenKind::KwFor) return parse_pack_for_stmt();
            if (next.m_kind == TokenKind::KwElse ||
                (next.m_kind == TokenKind::Identifier && next.m_raw_lexeme == "elif")) {
                error_here("'@" + std::string(next.m_raw_lexeme) + "' without a preceding '@if'");
                synchronize_statement();
                return nullptr;
            }
            if (next.m_kind == TokenKind::Identifier &&
                (peek(2).m_kind == TokenKind::KwVar || peek(2).m_kind == TokenKind::KwConst || peek(2).m_kind == TokenKind::KwConstx)) {
                // `@unsafe_narrowed var x: T? = ...`: an attribute of a local variable
                AttributeNode attr = parse_attribute();
                if (peek().m_kind == TokenKind::OpenParen || peek().m_kind == TokenKind::OpenBrace) {
                    error_here("an attribute cannot be given to a destructuring declaration");
                    return parse_binding(start);
                }
                VarDeclNode* var = parse_var_decl();
                if (var == nullptr) return nullptr;
                var->m_attributes.push_back(std::move(attr));
                var->m_span = span_from(start);
                auto* decl_stmt = m_arena.create<DeclStmt>(var);
                decl_stmt->m_span = var->m_span;
                return decl_stmt;
            }
            break; // intrinsic call used as an expression statement
        }
        default:
            break;
    }

    ExprNode* expr = parse_expression();
    if (expr == nullptr) {
        synchronize_statement();
        return nullptr;
    }
    // A call that ends in a block (`task(capture=[a]) { ... }`) needs no ';'.
    const auto* block_call = fast_cast<const CallExpr*>(expr);
    const auto* last_arg = block_call != nullptr && !block_call->m_args.empty()
                               ? fast_cast<const LambdaExpr*>(block_call->m_args.back().m_expr) : nullptr;
    if (last_arg != nullptr && last_arg->m_is_trailing) {
        match(TokenKind::Semicolon);
    } else {
        consume(TokenKind::Semicolon, "Expected ';' after expression");
    }
    auto* stmt = m_arena.create<ExprStmt>(expr);
    stmt->m_span = span_from(start);
    return stmt;
}

} // namespace fool
