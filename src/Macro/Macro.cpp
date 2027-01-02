//
// Declarative macros (step B of docs/macros.md).
//

module;

#include <algorithm>
#include <cctype>
#include <cmath>
#include <format>
#include <iterator>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

module fool.macros;

namespace fool {

namespace {

constexpr int MAX_DEPTH = 64;
constexpr size_t MAX_TOKENS = 1'000'000;

bool opens(TokenKind k) { return k == TokenKind::OpenParen || k == TokenKind::OpenBracket || k == TokenKind::OpenBrace; }
bool closes(TokenKind k) { return k == TokenKind::CloseParen || k == TokenKind::CloseBracket || k == TokenKind::CloseBrace; }

std::string_view text_of_symbol(SymbolID id) { return StringInterner::get().resolve(id); }

/// The index of the token that closes the bracket at `open`, or `end` when there is none.
size_t matching(const std::vector<Token>& t, size_t open, size_t end) {
    int depth = 0;
    for (size_t i = open; i < end; ++i) {
        if (opens(t[i].m_kind)) ++depth;
        if (closes(t[i].m_kind) && --depth == 0) return i;
    }
    return end;
}

Token make_synthetic(TokenKind kind, std::string_view text, const SourceSpan& span) {
    auto& interner = StringInterner::get();
    const SymbolID id = interner.intern(text);
    const bool named = kind == TokenKind::Identifier;
    return Token{kind, named ? id : INVALID_SYMBOL_ID, interner.resolve(id), span};
}

/// The bytes a string literal token stands for.
std::string string_value(const Token& token) {
    std::string_view raw = token.m_raw_lexeme;
    if (raw.starts_with("u8")) raw.remove_prefix(2);
    if (raw.size() < 2) return {};
    raw = raw.substr(1, raw.size() - 2);
    std::string bytes;
    std::string error;
    if (!decode_string_body(raw, bytes, error)) return std::string(raw);
    return bytes;
}

std::string quote(std::string_view text) {
    std::string out = "\"";
    for (const char c : text) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default: out += c;
        }
    }
    out += '"';
    return out;
}

const char* kind_description(MacroKind kind) {
    switch (kind) {
        case MacroKind::Expr: return "expr";
        case MacroKind::Stmt: return "stmt";
        case MacroKind::Block: return "block";
        case MacroKind::Type: return "type";
        case MacroKind::Ident: return "ident";
        case MacroKind::Path: return "path";
        case MacroKind::Literal: return "literal";
        case MacroKind::Item: return "item";
        case MacroKind::Tokens: return "tokens";
        case MacroKind::Nested: return "nested";
    }
    return "tokens";
}

const char* result_description(MacroResult result) {
    switch (result) {
        case MacroResult::Expr: return "an expression";
        case MacroResult::Stmts: return "statements";
        case MacroResult::Items: return "declarations";
        case MacroResult::Members: return "members of a type";
        case MacroResult::Type: return "a type";
    }
    return "code";
}

const char* position_description(MacroPosition position) {
    switch (position) {
        case MacroPosition::Expr: return "an expression";
        case MacroPosition::Stmt: return "a statement";
        case MacroPosition::Item: return "a declaration";
        case MacroPosition::Member: return "a member of a type";
        case MacroPosition::Type: return "a type";
    }
    return "code";
}

bool result_fits(MacroResult result, MacroPosition position) {
    switch (position) {
        case MacroPosition::Expr: return result == MacroResult::Expr;
        case MacroPosition::Stmt: return result == MacroResult::Stmts || result == MacroResult::Expr;
        case MacroPosition::Item: return result == MacroResult::Items;
        case MacroPosition::Member: return result == MacroResult::Members;
        case MacroPosition::Type: return result == MacroResult::Type;
    }
    return true;
}

std::string signature(const MacroDef& def) {
    std::string out = "$" + std::string(text_of_symbol(def.m_name)) + "(";
    for (size_t i = 0; i < def.m_params.size(); ++i) {
        const MacroParam& param = def.m_params[i];
        if (i != 0) out += ", ";
        out += std::string(text_of_symbol(param.m_name)) + ": " + kind_description(param.m_kind);
        if (param.m_arity == MacroArity::Many) out += "...";
        if (param.m_arity == MacroArity::Optional) out += "?";
        if (param.m_has_default) out += " = " + spell_tokens(param.m_default);
    }
    return out + ")";
}

/// A `nested` argument read as a tree: a row of rows (`{ {1, 2}, {3, 4} }`) or of values (`{1, 2}`).
struct NestedNode {
    bool m_group{false};
    size_t m_open{0};                    ///< a row: the index of its `{` and `}` in the argument's tokens
    size_t m_close{0};
    std::vector<Token> m_leaf;           ///< a value (when !m_group)
    std::vector<NestedNode> m_children;  ///< the elements of a row (when m_group)
};

/// Reads tokens[open .. matching close] (already checked by `Parser::fits_fragment`).
NestedNode read_nested(const std::vector<Token>& t, size_t open, size_t close) {
    NestedNode node;
    node.m_group = true;
    node.m_open = open;
    node.m_close = close;
    size_t start = open + 1;
    int depth = 0;
    for (size_t i = open + 1; i <= close; ++i) {
        const TokenKind k = t[i].m_kind;
        if (i != close) {
            if (opens(k)) ++depth;
            if (closes(k)) --depth;
        }
        if (i != close && !(depth == 0 && k == TokenKind::Comma)) continue;
        if (start < i) {
            if (t[start].m_kind == TokenKind::OpenBrace) {
                node.m_children.push_back(read_nested(t, start, matching(t, start, i)));
            } else {
                NestedNode leaf;
                leaf.m_leaf.assign(t.begin() + static_cast<std::ptrdiff_t>(start), t.begin() + static_cast<std::ptrdiff_t>(i));
                node.m_children.push_back(std::move(leaf));
            }
        }
        start = i + 1;
    }
    return node;
}

/// The size of each level of a regular nesting, outermost first, or the reason it is not regular.
std::optional<std::string> nested_shape(const NestedNode& node, std::vector<size_t>& dims) {
    dims.clear();
    if (!node.m_group) return std::nullopt;
    dims.push_back(node.m_children.size());
    const bool rows = node.m_children.front().m_group;
    std::vector<size_t> first;
    for (size_t k = 0; k < node.m_children.size(); ++k) {
        const NestedNode& child = node.m_children[k];
        if (child.m_group != rows) return "the braces mix values and nested '{ }' at the same level (element " + std::to_string(k + 1) + ")";
        if (!rows) continue;
        std::vector<size_t> shape;
        if (auto problem = nested_shape(child, shape)) return problem;
        if (k == 0) {
            first = shape;
        } else if (shape != first) {
            auto spell = [](const std::vector<size_t>& s) {
                std::string text;
                for (size_t n : s) text += (text.empty() ? "" : "x") + std::to_string(n);
                return text;
            };
            return "the rows are not the same shape: element 1 is " + spell(first) + " but element " + std::to_string(k + 1) + " is " + spell(shape);
        }
    }
    if (rows) dims.insert(dims.end(), first.begin(), first.end());
    return std::nullopt;
}

void flatten_nested(const NestedNode& node, std::vector<const NestedNode*>& out) {
    if (!node.m_group) {
        out.push_back(&node);
        return;
    }
    for (const NestedNode& child : node.m_children) flatten_nested(child, out);
}

/// What a parameter (or a `$for` variable) stands for while a template is filled.
struct Bound {
    MacroKind m_kind{MacroKind::Tokens};
    MacroArity m_arity{MacroArity::One};
    bool m_present{false};
    std::vector<std::vector<Token>> m_values;
};

using Env = std::map<SymbolID, Bound>;

/// The text an argument contributes to `$ident`, `$str`, `$error` and `$note`.
bool is_directive(std::string_view name) { return name == "ident" || name == "str" || name == "error" || name == "note" || name == "name_of" || name == "len" || name == "dims" || name == "depth" || name == "flat" || name == "count"; }

/// Fills the holes of one macro's template for one call.
class Substituter {
    // 1. Member variables
    const MacroDef& m_def;
    const MacroScope& m_scope;   ///< what the template itself may call
    DiagnosticEngine& m_diag;
    SourceSpan m_call;
    Env& m_env;
    std::string m_suffix;        ///< makes the names the template declares unique: this expansion, and this `$for` iteration
    std::set<SymbolID> m_locals; ///< names the template declares (`var tmp`): hygienic
    std::set<SymbolID> m_bound;  ///< names the template binds otherwise (parameters, fields, lambda and loop variables): never looked up at home
    SymbolID m_home{INVALID_SYMBOL_ID};   ///< the macro's file: where the other names it writes are looked up (Token::m_home)
    std::vector<Token>& m_out;
    size_t& m_budget;
    Arena& m_arena;
    const MacroEvaluator& m_evaluator;
    int m_errors{0};
    int m_iteration{0};

public:
    // 2. Constructors
    Substituter(const MacroDef& def, const MacroScope& scope, DiagnosticEngine& diag, const SourceSpan& call, Env& env, uint32_t id,
                std::vector<Token>& out, size_t& budget, Arena& arena, const MacroEvaluator& evaluator)
        : m_def(def), m_scope(scope), m_diag(diag), m_call(call), m_env(env), m_suffix(std::to_string(id)), m_out(out), m_budget(budget),
          m_arena(arena), m_evaluator(evaluator) {
        find_locals();
        find_bound();
        if (!def.m_file.empty()) m_home = StringInterner::get().intern(def.m_file);
    }

    // 3. Member functions
    [[nodiscard]] int errors() const { return m_errors; }

    void run() { emit(m_def.m_template, 0, m_def.m_template.size()); }

private:
    void error(const std::string& message) {
        ++m_errors;
        m_diag.error(m_call, "P0006", message + " (in the macro '" + std::string(text_of_symbol(m_def.m_name)) + "')");
    }

    /// `var name`, `const name`, `constx name` in the template: those names are fresh in every expansion (hygiene).
    void find_locals() {
        const std::vector<Token>& t = m_def.m_template;
        for (size_t i = 0; i + 1 < t.size(); ++i) {
            const bool pointer_qualifier = t[i].m_kind == TokenKind::KwConst && i > 0 &&
                                           (t[i - 1].m_kind == TokenKind::Ampersand || t[i - 1].m_kind == TokenKind::Star);   // `&const T`, `*const T`
            if ((t[i].m_kind == TokenKind::KwVar || t[i].m_kind == TokenKind::KwConst || t[i].m_kind == TokenKind::KwConstx) && !pointer_qualifier &&
                t[i + 1].m_kind == TokenKind::Identifier && (i == 0 || t[i - 1].m_kind != TokenKind::Dollar)) {
                m_locals.insert(t[i + 1].m_symbol_id);
            }
        }
    }

    /// The names a template binds without `var` / `const`: `x: T` (a parameter or a field), the parameters of `(a, b) => ...` and
    /// `(a: T) -> R { ... }`, `for (x in ...)`, and the items it declares (`fn name`, `class Name`). They mean what the template
    /// makes them mean, so they are not looked up at home.
    void find_bound() {
        const std::vector<Token>& t = m_def.m_template;
        for (size_t i = 0; i < t.size(); ++i) {
            if (t[i].m_kind != TokenKind::Identifier) continue;
            if (i + 1 < t.size() && t[i + 1].m_kind == TokenKind::Colon) m_bound.insert(t[i].m_symbol_id);
            if (i > 0) {
                switch (t[i - 1].m_kind) {
                    case TokenKind::KwFn: case TokenKind::KwClass: case TokenKind::KwStruct: case TokenKind::KwEnum:
                    case TokenKind::KwInterface: case TokenKind::KwNamespace: case TokenKind::KwConstx:
                        m_bound.insert(t[i].m_symbol_id);
                        break;
                    default: break;
                }
            }
            if (i >= 2 && t[i - 1].m_kind == TokenKind::OpenParen && t[i - 2].m_kind == TokenKind::KwFor) {
                for (size_t k = i; k < t.size() && t[k].m_kind != TokenKind::KwIn; ++k) {
                    if (t[k].m_kind == TokenKind::Identifier) m_bound.insert(t[k].m_symbol_id);
                }
            }
        }
        for (size_t i = 1; i < t.size(); ++i) {
            if ((t[i].m_kind != TokenKind::FatArrow && t[i].m_kind != TokenKind::Arrow) || t[i - 1].m_kind != TokenKind::CloseParen) continue;
            int depth = 0;
            for (size_t k = i - 1; k-- > 0;) {
                if (t[k].m_kind == TokenKind::CloseParen) ++depth;
                else if (t[k].m_kind == TokenKind::OpenParen && depth-- == 0) break;
                else if (depth == 0 && t[k].m_kind == TokenKind::Identifier &&
                         (t[k - 1].m_kind == TokenKind::OpenParen || t[k - 1].m_kind == TokenKind::Comma)) {
                    m_bound.insert(t[k].m_symbol_id);
                }
            }
        }
    }

    void push(Token token) {
        if (m_budget == 0) {
            if (m_errors == 0) error("the expansion is larger than " + std::to_string(MAX_TOKENS) + " tokens");
            ++m_errors;
            return;
        }
        --m_budget;
        m_out.push_back(std::move(token));
    }

    void push_plain(const Token& source, const std::vector<Token>& t, size_t index) {
        Token copy = source;
        copy.m_span = m_call;
        const bool field = index > 0 && t[index - 1].m_kind == TokenKind::Dot;
        if (copy.m_kind == TokenKind::Identifier && !field && m_locals.contains(copy.m_symbol_id)) {
            copy = make_synthetic(TokenKind::Identifier, std::string(text_of_symbol(copy.m_symbol_id)) + "$" + m_suffix, m_call);
        } else if (copy.m_kind == TokenKind::Identifier && !field && !m_bound.contains(copy.m_symbol_id)) {
            copy.m_home = m_home;   // looked up where the macro is written (SymbolTablePass0::bind_macro_names)
        }
        push(std::move(copy));
    }

    /// Emits the bound fragment; an expression of more than one token is parenthesized so that it keeps its meaning.
    void splice(SymbolID name, const Bound& bound) {
        const std::string spelled(text_of_symbol(name));
        if (bound.m_arity == MacroArity::Many) {
            error("'" + spelled + "' is a list: use it in a '$for' (for example '$for item in " + spelled + " { ... }')");
            return;
        }
        if (!bound.m_present || bound.m_values.empty()) {
            error("the argument '" + spelled + "' was not given: test it with '$if " + spelled + " { ... }' before using it");
            return;
        }
        const std::vector<Token>& value = bound.m_values.front();
        const bool wrap = bound.m_kind == MacroKind::Expr && value.size() > 1;
        if (wrap) push(make_synthetic(TokenKind::OpenParen, "(", m_call));
        for (const Token& token : value) push(token);
        if (wrap) push(make_synthetic(TokenKind::CloseParen, ")", m_call));
    }

    /// The name a declaration introduces: the first name after its keyword (`fn name`, `class Name`, `var name`, ...).
    std::optional<Token> declared_name(const Bound& bound) {
        if (bound.m_values.size() != 1 || bound.m_kind != MacroKind::Item) {
            error("'name_of' reads the name of a declaration: its parameter must be an 'item'");
            return std::nullopt;
        }
        const std::vector<Token>& item = bound.m_values.front();
        for (size_t k = 0; k + 1 < item.size(); ++k) {
            switch (item[k].m_kind) {
                case TokenKind::KwFn: case TokenKind::KwClass: case TokenKind::KwStruct: case TokenKind::KwEnum: case TokenKind::KwInterface:
                case TokenKind::KwBlueprint: case TokenKind::KwVar: case TokenKind::KwConst: case TokenKind::KwConstx: case TokenKind::KwNamespace:
                    if (item[k + 1].m_kind == TokenKind::Identifier) return item[k + 1];
                    break;
                default: break;
            }
        }
        error("'name_of' found no declared name in the declaration");
        return std::nullopt;
    }

    /// The text of the arguments of `$ident(...)`, `$str(...)`, `$error(...)`: string literals as they are, names as their fragment.
    std::optional<std::string> directive_text(const std::vector<Token>& t, size_t open, size_t close, bool names_only) {
        std::string text;
        size_t i = open + 1;
        while (i < close) {
            size_t end = i;
            int depth = 0;
            while (end < close && !(depth == 0 && t[end].m_kind == TokenKind::Comma)) {
                if (opens(t[end].m_kind)) ++depth;
                if (closes(t[end].m_kind)) --depth;
                ++end;
            }
            if (end == i) {
                error("an empty argument");
                return std::nullopt;
            }
            const Token& head = t[i];
            if (end == i + 1 && head.m_kind == TokenKind::StringLiteral) {
                text += string_value(head);
            } else if (end == i + 1 && head.m_kind == TokenKind::Identifier && m_env.contains(head.m_symbol_id)) {
                const Bound& bound = m_env.at(head.m_symbol_id);
                if (bound.m_arity == MacroArity::Many && names_only) {
                    error("'" + std::string(text_of_symbol(head.m_symbol_id)) + "' is a list: use it in a '$for'");
                    return std::nullopt;
                }
                if (!bound.m_present && bound.m_arity != MacroArity::Many) {
                    error("the argument '" + std::string(text_of_symbol(head.m_symbol_id)) + "' was not given");
                    return std::nullopt;
                }
                bool again = false;
                for (const auto& value : bound.m_values) {
                    if (again) text += ", ";
                    again = true;
                    if (names_only) {
                        if (value.size() != 1 || (value[0].m_kind != TokenKind::Identifier && value[0].m_kind != TokenKind::IntegerLiteral &&
                                                  value[0].m_kind != TokenKind::StringLiteral)) {
                            error("'" + std::string(text_of_symbol(head.m_symbol_id)) + "' cannot be part of a name (a name, a number or a string)");
                            return std::nullopt;
                        }
                        text += value[0].m_kind == TokenKind::StringLiteral ? string_value(value[0]) : std::string(value[0].m_raw_lexeme);
                    } else {
                        text += spell_tokens(value);
                    }
                }
            } else if (end == i + 5 && head.m_kind == TokenKind::Dollar && t[i + 1].m_kind == TokenKind::Identifier &&
                       text_of_symbol(t[i + 1].m_symbol_id) == "name_of" && t[i + 2].m_kind == TokenKind::OpenParen &&
                       t[i + 3].m_kind == TokenKind::Identifier && m_env.contains(t[i + 3].m_symbol_id) && t[i + 4].m_kind == TokenKind::CloseParen) {
                const auto named = declared_name(m_env.at(t[i + 3].m_symbol_id));
                if (!named) return std::nullopt;
                text += std::string(named->m_raw_lexeme);
            } else if (end > i + 3 && head.m_kind == TokenKind::Dollar && t[i + 1].m_kind == TokenKind::OpenParen && matching(t, i + 1, end) + 1 == end) {
                // `$( constant expression )`: its value, as text (`$ident("slot_", $($n + 1))`)
                const auto value = evaluate_hole(t, i + 2, end - 1);
                if (!value) return std::nullopt;
                switch (value->m_kind) {
                    case MacroValue::Kind::Int: text += value->m_unsigned ? std::to_string(static_cast<uint64_t>(value->m_int)) : std::to_string(value->m_int); break;
                    case MacroValue::Kind::Bool: text += value->m_bool ? "true" : "false"; break;
                    case MacroValue::Kind::Float: {
                        std::format_to(std::back_inserter(text), "{:.17g}", value->m_float);
                        break;
                    }
                }
            } else {
                error("an argument here is a string literal, the name of a parameter, $name_of(parameter) or $( constant expression )");
                return std::nullopt;
            }
            i = end + 1;
        }
        return text;
    }

    /// `$name(...)` with a directive name; returns the index after the `)`.
    size_t directive(const std::vector<Token>& t, size_t i, size_t end) {
        const std::string name(text_of_symbol(t[i + 1].m_symbol_id));
        const size_t open = i + 2;
        const size_t close = matching(t, open, end);
        if (close >= end) {
            error("'$" + name + "(' is not closed");
            return end;
        }
        if (name == "dims" || name == "depth" || name == "flat" || name == "count") {
            if (close != open + 2 || t[open + 1].m_kind != TokenKind::Identifier || !m_env.contains(t[open + 1].m_symbol_id) ||
                m_env.at(t[open + 1].m_symbol_id).m_kind != MacroKind::Nested || m_env.at(t[open + 1].m_symbol_id).m_values.size() != 1) {
                error("'$" + name + "' takes one parameter of kind 'nested': '$" + name + "(init)'");
                return close + 1;
            }
            const std::vector<Token>& braces = m_env.at(t[open + 1].m_symbol_id).m_values.front();
            const NestedNode tree = read_nested(braces, 0, braces.size() - 1);
            std::vector<size_t> dims;
            if (const auto problem = nested_shape(tree, dims)) {
                error(*problem);
                return close + 1;
            }
            auto push_number = [&](size_t n) { push(make_synthetic(TokenKind::IntegerLiteral, std::to_string(n), m_call)); };
            if (name == "depth") {
                push_number(dims.size());
            } else if (name == "dims") {
                for (size_t k = 0; k < dims.size(); ++k) {
                    if (k != 0) push(make_synthetic(TokenKind::Comma, ",", m_call));
                    push_number(dims[k]);
                }
            } else {
                std::vector<const NestedNode*> leaves;
                flatten_nested(tree, leaves);
                if (name == "count") {
                    push_number(leaves.size());
                } else {
                    for (size_t k = 0; k < leaves.size(); ++k) {
                        if (k != 0) push(make_synthetic(TokenKind::Comma, ",", m_call));
                        const bool wrap = leaves[k]->m_leaf.size() > 1;
                        if (wrap) push(make_synthetic(TokenKind::OpenParen, "(", m_call));
                        for (const Token& token : leaves[k]->m_leaf) push(token);
                        if (wrap) push(make_synthetic(TokenKind::CloseParen, ")", m_call));
                    }
                }
            }
            return close + 1;
        }
        if (name == "len" || name == "name_of") {
            if (close != open + 2 || t[open + 1].m_kind != TokenKind::Identifier || !m_env.contains(t[open + 1].m_symbol_id)) {
                error("'$" + name + "' takes the name of one parameter: '$" + name + "(" + (name == "len" ? "list" : "target") + ")'");
                return close + 1;
            }
            const Bound& bound = m_env.at(t[open + 1].m_symbol_id);
            if (name == "len") {
                push(make_synthetic(TokenKind::IntegerLiteral, std::to_string(bound.m_values.size()), m_call));
                return close + 1;
            }
            if (const auto named = declared_name(bound)) {
                Token copy = *named;
                copy.m_span = m_call;
                push(std::move(copy));
            }
            return close + 1;
        }
        if (name == "ident") {
            const auto text = directive_text(t, open, close, true);
            if (!text) return close + 1;
            const bool word = !text->empty() && (std::isalpha(static_cast<unsigned char>((*text)[0])) || (*text)[0] == '_') &&
                              std::ranges::all_of(*text, [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; });
            if (!word) {
                error("'$ident' made '" + *text + "', which is not a name");
                return close + 1;
            }
            push(make_synthetic(TokenKind::Identifier, *text, m_call));
        } else if (name == "str") {
            const auto text = directive_text(t, open, close, false);
            if (text) push(make_synthetic(TokenKind::StringLiteral, quote(*text), m_call));
        } else {
            const auto text = directive_text(t, open, close, false);
            if (!text) return close + 1;
            if (name == "error") {
                ++m_errors;
                m_diag.error(m_call, "P0007", *text);
            } else {
                m_diag.note(m_call, *text);
            }
        }
        return close + 1;
    }

    /// `$for item in list { body }`
    size_t for_loop(const std::vector<Token>& t, size_t i, size_t end) {
        // `$for item in list { ... }`, `$for item in nested_param { ... }` (its rows or values), `$for x in $flat(nested_param) { ... }`
        // and `$for n in $dims(nested_param) { ... }`
        const bool directive_source = i + 9 < end && t[i + 4].m_kind == TokenKind::Dollar && t[i + 5].m_kind == TokenKind::Identifier &&
                                      t[i + 6].m_kind == TokenKind::OpenParen && t[i + 7].m_kind == TokenKind::Identifier &&
                                      t[i + 8].m_kind == TokenKind::CloseParen;
        const size_t body = directive_source ? i + 9 : i + 5;
        if (i + 5 >= end || t[i + 2].m_kind != TokenKind::Identifier || t[i + 3].m_kind != TokenKind::KwIn ||
            !(directive_source || t[i + 4].m_kind == TokenKind::Identifier) || body >= end || t[body].m_kind != TokenKind::OpenBrace) {
            error("a loop is written '$for item in list { ... }'");
            return end;
        }
        const size_t close = matching(t, body, end);
        if (close >= end) {
            error("the body of '$for' is not closed");
            return end;
        }
        const SymbolID variable = t[i + 2].m_symbol_id;
        const SymbolID list = directive_source ? t[i + 7].m_symbol_id : t[i + 4].m_symbol_id;
        const auto found = m_env.find(list);
        const std::string source_name = directive_source ? std::string(text_of_symbol(t[i + 5].m_symbol_id)) : std::string();

        struct Element {
            MacroKind m_kind;
            std::vector<Token> m_tokens;
        };
        std::vector<Element> elements;
        const bool nested = found != m_env.end() && found->second.m_kind == MacroKind::Nested && found->second.m_values.size() == 1 &&
                            found->second.m_arity != MacroArity::Many;
        if (directive_source) {
            const std::string word = source_name;
            if (!nested || (word != "flat" && word != "dims")) {
                error("'$for ... in $" + word + "(x)' needs '$flat' or '$dims' of a parameter of kind 'nested'");
                return close + 1;
            }
            const std::vector<Token>& braces = found->second.m_values.front();
            const NestedNode tree = read_nested(braces, 0, braces.size() - 1);
            std::vector<size_t> dims;
            if (const auto problem = nested_shape(tree, dims)) {
                error(*problem);
                return close + 1;
            }
            if (word == "dims") {
                for (size_t n : dims) elements.push_back({MacroKind::Literal, {make_synthetic(TokenKind::IntegerLiteral, std::to_string(n), m_call)}});
            } else {
                std::vector<const NestedNode*> leaves;
                flatten_nested(tree, leaves);
                for (const NestedNode* leaf : leaves) elements.push_back({MacroKind::Expr, leaf->m_leaf});
            }
        } else if (nested) {
            const std::vector<Token>& braces = found->second.m_values.front();
            const NestedNode tree = read_nested(braces, 0, braces.size() - 1);
            for (const NestedNode& child : tree.m_children) {
                if (child.m_group) {
                    elements.push_back({MacroKind::Nested, std::vector<Token>(braces.begin() + static_cast<std::ptrdiff_t>(child.m_open),
                                                                              braces.begin() + static_cast<std::ptrdiff_t>(child.m_close) + 1)});
                } else {
                    elements.push_back({MacroKind::Expr, child.m_leaf});
                }
            }
        } else if (found != m_env.end() && found->second.m_arity == MacroArity::Many) {
            for (const std::vector<Token>& value : found->second.m_values) elements.push_back({found->second.m_kind, value});
        } else {
            error("'" + std::string(text_of_symbol(list)) + "' is not a list parameter (declare it as 'name: kind...' or 'name: nested')");
            return close + 1;
        }
        const std::optional<Bound> shadowed = m_env.contains(variable) ? std::optional<Bound>(m_env.at(variable)) : std::nullopt;
        const std::string outer_suffix = m_suffix;
        for (Element& element : elements) {
            Bound bound;
            bound.m_kind = element.m_kind;
            bound.m_present = true;
            bound.m_values = {std::move(element.m_tokens)};
            m_env[variable] = std::move(bound);
            m_suffix = outer_suffix + "_" + std::to_string(++m_iteration);
            emit(t, body + 1, close);
        }
        m_suffix = outer_suffix;
        if (shadowed) m_env[variable] = *shadowed;
        else m_env.erase(variable);
        return close + 1;
    }

    /// `$if [!]name { ... } [$else { ... } | $else $if ...]`
    /// The value of `$( tokens[begin, close) )`: the holes in it are filled first, then it is read as an expression and run by the evaluator.
    std::optional<MacroValue> evaluate_hole(const std::vector<Token>& t, size_t begin, size_t close) {
        if (!m_evaluator) {
            error("'$( ... )' is not available here (it runs constant expressions, and no evaluator is connected)");
            return std::nullopt;
        }
        std::vector<Token> inner;
        inner.swap(m_out);
        emit(t, begin, close);
        inner.swap(m_out);   // `inner` now holds what the holes produced, `m_out` is what it was
        std::string problem;
        const ExprNode* expression = Parser::parse_expression_fragment(std::move(inner), m_arena, problem);
        if (expression == nullptr) {
            error("the text inside '$( ... )' " + problem);
            return std::nullopt;
        }
        std::optional<MacroValue> value = m_evaluator(m_def.m_file, expression, problem);
        if (!value) error("'$( ... )' could not be evaluated: " + problem);
        return value;
    }

    size_t if_chain(const std::vector<Token>& t, size_t i, size_t end) {
        for (;;) {
            size_t open = i + 2;
            while (open < end && t[open].m_kind != TokenKind::OpenBrace) ++open;
            if (open >= end) {
                error("a condition is written '$if name { ... }'");
                return end;
            }
            bool negate = false;
            size_t at = i + 2;
            if (at + 1 < open && t[at].m_kind == TokenKind::Dollar && t[at + 1].m_kind == TokenKind::OpenParen && matching(t, at + 1, end) + 1 == open) {
                // `$if $( condition ) { ... }`: a constant expression that gives a bool
                const auto value = evaluate_hole(t, at + 2, open - 1);
                const size_t close_of_body = matching(t, open, end);
                if (close_of_body >= end) {
                    error("the body of '$if' is not closed");
                    return end;
                }
                bool condition = false;
                if (value) {
                    if (value->m_kind != MacroValue::Kind::Bool) {
                        error("the condition of '$if $( ... )' must be a bool");
                    } else {
                        condition = value->m_bool;
                    }
                }
                const size_t after_body = close_of_body + 1;
                const bool else_follows = after_body + 1 < end && t[after_body].m_kind == TokenKind::Dollar && t[after_body + 1].m_kind == TokenKind::KwElse;
                if (condition) {
                    emit(t, open + 1, close_of_body);
                    return else_follows ? skip_else(t, after_body, end) : after_body;
                }
                if (!else_follows) return after_body;
                if (after_body + 2 < end && t[after_body + 2].m_kind == TokenKind::OpenBrace) {
                    const size_t else_close = matching(t, after_body + 2, end);
                    if (else_close >= end) {
                        error("the body of '$else' is not closed");
                        return end;
                    }
                    emit(t, after_body + 3, else_close);
                    return else_close + 1;
                }
                if (after_body + 3 < end && t[after_body + 2].m_kind == TokenKind::Dollar && t[after_body + 3].m_kind == TokenKind::KwIf) {
                    i = after_body + 2;
                    continue;
                }
                error("'$else' is followed by '{ ... }' or '$if'");
                return after_body + 2;
            }
            if (at < open && t[at].m_kind == TokenKind::Bang) { negate = true; ++at; }
            if (open - at != 1 || t[at].m_kind != TokenKind::Identifier) {
                error("a '$if' tests one parameter: '$if name { ... }' or '$if !name { ... }'");
                return matching(t, open, end) + 1;
            }
            const auto found = m_env.find(t[at].m_symbol_id);
            if (found == m_env.end()) {
                error("'" + std::string(text_of_symbol(t[at].m_symbol_id)) + "' is not a parameter of the macro");
                return matching(t, open, end) + 1;
            }
            const Bound& bound = found->second;
            bool value = bound.m_present;
            if (bound.m_arity == MacroArity::Many) value = !bound.m_values.empty();
            if (negate) value = !value;

            const size_t close = matching(t, open, end);
            if (close >= end) {
                error("the body of '$if' is not closed");
                return end;
            }
            const size_t after = close + 1;
            const bool has_else = after + 1 < end && t[after].m_kind == TokenKind::Dollar && t[after + 1].m_kind == TokenKind::KwElse;
            if (value) {
                emit(t, open + 1, close);
                return has_else ? skip_else(t, after, end) : after;
            }
            if (!has_else) return after;
            if (after + 2 < end && t[after + 2].m_kind == TokenKind::OpenBrace) {
                const size_t else_close = matching(t, after + 2, end);
                if (else_close >= end) {
                    error("the body of '$else' is not closed");
                    return end;
                }
                emit(t, after + 3, else_close);
                return else_close + 1;
            }
            if (after + 3 < end && t[after + 2].m_kind == TokenKind::Dollar && t[after + 3].m_kind == TokenKind::KwIf) {
                i = after + 2;
                continue;
            }
            error("'$else' is followed by '{ ... }' or '$if'");
            return after + 2;
        }
    }

    /// The index after the `$else` branch (and its chain) that starts at `from`.
    size_t skip_else(const std::vector<Token>& t, size_t from, size_t end) {
        size_t at = from + 2;
        if (at < end && t[at].m_kind == TokenKind::OpenBrace) return std::min(matching(t, at, end) + 1, end);
        if (at + 1 < end && t[at].m_kind == TokenKind::Dollar && t[at + 1].m_kind == TokenKind::KwIf) {
            size_t open = at + 2;
            while (open < end && t[open].m_kind != TokenKind::OpenBrace) ++open;
            if (open >= end) return end;
            const size_t after = std::min(matching(t, open, end) + 1, end);
            if (after + 1 < end && t[after].m_kind == TokenKind::Dollar && t[after + 1].m_kind == TokenKind::KwElse) return skip_else(t, after, end);
            return after;
        }
        return end;
    }

    void emit(const std::vector<Token>& t, size_t begin, size_t end) {
        size_t i = begin;
        while (i < end) {
            const Token& token = t[i];
            if (token.m_kind != TokenKind::Dollar || i + 1 >= end) {
                push_plain(token, t, i);
                ++i;
                continue;
            }
            const Token& next = t[i + 1];
            if (next.m_kind == TokenKind::KwFor) {
                i = for_loop(t, i, end);
            } else if (next.m_kind == TokenKind::KwIf) {
                i = if_chain(t, i, end);
            } else if (next.m_kind == TokenKind::KwElse) {
                error("'$else' without a '$if'");
                i += 2;
            } else if (next.m_kind == TokenKind::OpenParen) {
                const size_t close = matching(t, i + 1, end);
                if (close >= end) {
                    error("'$(' is not closed");
                    i = end;
                    continue;
                }
                if (const auto value = evaluate_hole(t, i + 2, close)) {
                    const bool wrap = value->is_negative();
                    if (wrap) push(make_synthetic(TokenKind::OpenParen, "(", m_call));
                    switch (value->m_kind) {
                        case MacroValue::Kind::Int: {
                            if (value->is_negative()) push(make_synthetic(TokenKind::Minus, "-", m_call));
                            // the magnitude of INT64_MIN does not fit a signed integer: unsigned negation
                            push(make_synthetic(TokenKind::IntegerLiteral, std::to_string(value->is_negative() ? 0 - static_cast<uint64_t>(value->m_int) : static_cast<uint64_t>(value->m_int)), m_call));
                            break;
                        }
                        case MacroValue::Kind::Float: {
                            std::string text = std::format("{:.17g}", std::fabs(value->m_float));
                            if (text.find_first_of(".eEni") == std::string::npos) text += ".0";   // keep it a float literal
                            if (value->m_float < 0) push(make_synthetic(TokenKind::Minus, "-", m_call));
                            push(make_synthetic(TokenKind::FloatLiteral, text, m_call));
                            break;
                        }
                        case MacroValue::Kind::Bool:
                            push(make_synthetic(value->m_bool ? TokenKind::KwTrue : TokenKind::KwFalse, value->m_bool ? "true" : "false", m_call));
                            break;
                    }
                    if (wrap) push(make_synthetic(TokenKind::CloseParen, ")", m_call));
                }
                i = close + 1;
            } else if (next.m_kind == TokenKind::Identifier) {
                const std::string_view name = text_of_symbol(next.m_symbol_id);
                const bool call = i + 2 < end && t[i + 2].m_kind == TokenKind::OpenParen;
                const auto bound = m_env.find(next.m_symbol_id);
                const bool splat = bound != m_env.end() && bound->second.m_arity == MacroArity::Many && i + 2 < end && t[i + 2].m_kind == TokenKind::DotDotDot;
                if (call && is_directive(name)) {
                    i = directive(t, i, end);
                } else if (splat) {
                    // `$rest...`: the elements of a list, separated by commas (to pass the list on to another macro, which is how a macro recurses)
                    bool again = false;
                    for (const std::vector<Token>& value : bound->second.m_values) {
                        if (again) push(make_synthetic(TokenKind::Comma, ",", m_call));
                        again = true;
                        const bool wrap = bound->second.m_kind == MacroKind::Expr && value.size() > 1;
                        if (wrap) push(make_synthetic(TokenKind::OpenParen, "(", m_call));
                        for (const Token& token : value) push(token);
                        if (wrap) push(make_synthetic(TokenKind::CloseParen, ")", m_call));
                    }
                    i += 3;
                } else if (bound != m_env.end()) {
                    splice(next.m_symbol_id, bound->second);
                    i += 2;
                } else if (call && (m_scope.contains(next.m_symbol_id) || name == "serialize")) {
                    push_plain(token, t, i);   // a call of another macro: expanded when the output is scanned again
                    ++i;
                } else if (name == "serialize") {
                    push_plain(token, t, i);
                    ++i;
                } else {
                    error("'$" + std::string(name) + "' is not a parameter of the macro" + (call ? " and not a macro that it can call" : ""));
                    i += 2;
                }
            } else {
                error("a '$' in a template is followed by a parameter, '$for', '$if', or '$ident(...)'");
                ++i;
            }
        }
    }
};

/// One argument of a call, before it is bound.
struct Argument {
    std::optional<SymbolID> m_name;
    std::vector<Token> m_tokens;
    SourceSpan m_span;
};

} // namespace

// ---------------------------------------------------------------------------------------------
// Spelling tokens
// ---------------------------------------------------------------------------------------------

namespace {

bool tight_before(const Token& previous, const Token& t) {
    switch (t.m_kind) {
        case TokenKind::CloseParen: case TokenKind::CloseBracket: case TokenKind::Comma: case TokenKind::Dot: case TokenKind::Semicolon:
        case TokenKind::Question: case TokenKind::DoubleColon: case TokenKind::Colon:
            return true;
        case TokenKind::OpenParen: case TokenKind::OpenBracket:
            return previous.m_kind == TokenKind::Identifier || previous.m_kind == TokenKind::CloseParen || previous.m_kind == TokenKind::CloseBracket ||
                   previous.m_kind == TokenKind::Greater;
        default: return false;
    }
}

bool tight_after(const Token& t) {
    switch (t.m_kind) {
        case TokenKind::OpenParen: case TokenKind::OpenBracket: case TokenKind::Dot: case TokenKind::Bang: case TokenKind::DoubleColon:
        case TokenKind::At: case TokenKind::Dollar:
            return true;
        default: return false;
    }
}

} // namespace

std::string spell_tokens(const std::vector<Token>& tokens) {
    std::string out;
    for (size_t i = 0; i < tokens.size(); ++i) {
        if (i != 0 && !tight_before(tokens[i - 1], tokens[i]) && !tight_after(tokens[i - 1])) out += ' ';
        out += std::string(tokens[i].m_raw_lexeme);
    }
    return out;
}

std::string render_tokens(const std::vector<Token>& tokens) {
    std::string out;
    int indent = 0;
    bool line_start = true;
    const Token* previous = nullptr;
    for (const Token& token : tokens) {
        if (token.m_kind == TokenKind::Eof) break;
        if (token.m_kind == TokenKind::CloseBrace) {
            indent = std::max(0, indent - 1);
            if (!line_start) out += '\n';
            line_start = true;
            previous = nullptr;
        }
        if (line_start) out.append(static_cast<size_t>(indent) * 4, ' ');
        else if (previous != nullptr && !tight_before(*previous, token) && !tight_after(*previous)) out += ' ';
        out += std::string(token.m_raw_lexeme);
        line_start = false;
        previous = &token;
        if (token.m_kind == TokenKind::OpenBrace) ++indent;
        if (token.m_kind == TokenKind::Semicolon || token.m_kind == TokenKind::OpenBrace || token.m_kind == TokenKind::CloseBrace) {
            out += '\n';
            line_start = true;
            previous = nullptr;
        }
    }
    if (!line_start) out += '\n';
    return out;
}

/// `var name: Type = {` ... : the index of the `=`, when `tokens[at]` starts such a declaration (var, const or constx).
static std::optional<size_t> brace_init_at(const std::vector<Token>& t, size_t at, size_t end) {
    if (at + 3 >= end || (t[at].m_kind != TokenKind::KwVar && t[at].m_kind != TokenKind::KwConst && t[at].m_kind != TokenKind::KwConstx) ||
        t[at + 1].m_kind != TokenKind::Identifier || t[at + 2].m_kind != TokenKind::Colon) {
        return std::nullopt;
    }
    int angle = 0;
    for (size_t j = at + 3; j + 1 < end; ++j) {
        const TokenKind k = t[j].m_kind;
        if (k == TokenKind::Less) ++angle;
        else if (k == TokenKind::Greater) --angle;
        else if (k == TokenKind::Semicolon || k == TokenKind::OpenBrace) return std::nullopt;
        else if (k == TokenKind::Equal && angle <= 0) return t[j + 1].m_kind == TokenKind::OpenBrace ? std::optional<size_t>{j} : std::nullopt;
    }
    return std::nullopt;
}

bool uses_brace_init(const std::vector<Token>& tokens) {
    for (size_t i = 0; i < tokens.size(); ++i) {
        if (brace_init_at(tokens, i, tokens.size())) return true;
    }
    return false;
}

bool mentions_macros(std::string_view source) {
    if (source.find("macro") != std::string_view::npos) return true;
    for (size_t at = source.find('='); at != std::string_view::npos; at = source.find('=', at + 1)) {
        size_t next = at + 1;
        while (next < source.size() && std::isspace(static_cast<unsigned char>(source[next]))) ++next;
        if (next < source.size() && source[next] == '{') return true;   // maybe `var x: Type = { ... };` (a false alarm costs a second parse)
    }
    for (size_t at = source.find('$'); at != std::string_view::npos; at = source.find('$', at + 1)) {
        size_t end = at + 1;
        while (end < source.size() && (std::isalnum(static_cast<unsigned char>(source[end])) || source[end] == '_')) ++end;
        if (end > at + 1 && source.substr(at + 1, end - at - 1) != "serialize") return true;
    }
    return false;
}

ModuleAST* parse_with_local_macros(std::string_view source, const std::string& path, Arena& arena, DiagnosticEngine& diag, std::string* expanded,
                                   const std::function<MacroEvaluator(const ModuleAST&)>& evaluator_for) {
    if (!mentions_macros(source)) return nullptr;
    Lexer lexer(source, path, diag);
    std::vector<Token> tokens = lexer.tokenize_all();
    for (Token& token : tokens) {
        auto& interner = StringInterner::get();
        token.m_raw_lexeme = interner.resolve(interner.intern(token.m_raw_lexeme));
    }
    DiagnosticEngine scratch;
    scratch.set_echo(false);
    Parser first(tokens, arena, scratch);
    ModuleAST* ast = first.parse_module();
    if (ast->m_macros.empty() && ast->m_macro_calls.empty() && !uses_brace_init(tokens)) {
        Parser plain(tokens, arena, diag);
        return plain.parse_module();
    }
    for (MacroDef& def : ast->m_macros) def.m_file = path;
    MacroScope scope;
    for (const MacroDef& def : ast->m_macros) scope.emplace(def.m_name, &def);
    MacroExpander expander(arena, diag, [&](const std::string&) { return &scope; }, evaluator_for ? evaluator_for(*ast) : MacroEvaluator{});
    const size_t errors_before = diag.error_count();
    const std::vector<Token> result = expander.expand_file(*ast, tokens, scope);
    if (expanded != nullptr) *expanded = render_tokens(result);
    DiagnosticEngine silent;   // a call that failed is reported once, at the call: the code around it is not parsed for more errors
    silent.set_echo(false);
    Parser parser(result, arena, diag.error_count() != errors_before ? silent : diag);
    ModuleAST* final_ast = parser.parse_module();
    final_ast->m_macros = ast->m_macros;
    return final_ast;
}

// ---------------------------------------------------------------------------------------------
// Expansion
// ---------------------------------------------------------------------------------------------

MacroExpander::MacroExpander(Arena& arena, DiagnosticEngine& diag, std::function<const MacroScope*(const std::string&)> scope_of, MacroEvaluator evaluator)
    : m_arena(arena), m_diag(diag), m_scope_of(std::move(scope_of)), m_evaluator(std::move(evaluator)) {}

std::vector<Token> MacroExpander::expand_file(const ModuleAST& first, const std::vector<Token>& tokens, const MacroScope& scope) {
    std::map<size_t, const MacroCallSite*> sites;
    for (const MacroCallSite& site : first.m_macro_calls) sites[site.m_begin] = &site;
    std::map<size_t, size_t> removed;
    for (const MacroDef& def : first.m_macros) removed[def.m_begin] = def.m_end;
    for (const auto& [span, message, code] : first.m_macro_problems) m_diag.error(span, code, message);
    std::vector<Token> out;
    m_budget = MAX_TOKENS;
    expand_range(tokens, 0, tokens.size(), scope, 0, &sites, &removed, out);
    return out;
}

void MacroExpander::expand_range(const std::vector<Token>& tokens, size_t begin, size_t end, const MacroScope& scope, int depth,
                                 const std::map<size_t, const MacroCallSite*>* sites, const std::map<size_t, size_t>* removed,
                                 std::vector<Token>& out) {
    size_t i = begin;
    while (i < end) {
        if (removed != nullptr) {
            const auto cut = removed->find(i);
            if (cut != removed->end()) {
                i = cut->second;
                continue;
            }
        }
        const Token& token = tokens[i];
        if (token.m_kind == TokenKind::Dollar && i + 2 < end && tokens[i + 1].m_kind == TokenKind::OpenBracket &&
            tokens[i + 2].m_kind == TokenKind::Identifier && text_of_symbol(tokens[i + 2].m_symbol_id) != "serialize") {
            i = expand_attribute(tokens, i, end, scope, depth, sites, removed, out);
            continue;
        }
        if (const auto equal = brace_init_at(tokens, i, end)) {
            i = expand_brace_init(tokens, i, *equal, end, scope, depth, true, out);
            continue;
        }
        const bool call = token.m_kind == TokenKind::Dollar && i + 2 < end && tokens[i + 1].m_kind == TokenKind::Identifier &&
                          tokens[i + 2].m_kind == TokenKind::OpenParen && text_of_symbol(tokens[i + 1].m_symbol_id) != "serialize";
        if (!call) {
            out.push_back(token);
            ++i;
            continue;
        }
        const size_t close = matching(tokens, i + 2, end);
        if (close >= end) {
            m_diag.error(SourceSpan{token.m_span.m_start, tokens[end - 1].m_span.m_end},"P0008", 
                         "unclosed macro call '$" + std::string(text_of_symbol(tokens[i + 1].m_symbol_id)) + "(': it needs a matching ')'");
            return;
        }
        const MacroCallSite* site = nullptr;
        if (sites != nullptr) {
            const auto found = sites->find(i);
            if (found != sites->end()) site = found->second;
        }
        i = expand_call(tokens, i + 1, i + 3, close, close + 1, SourceSpan{token.m_span.m_start, tokens[close].m_span.m_end}, scope, depth, site, nullptr, out);
    }
}

size_t MacroExpander::expand_brace_init(const std::vector<Token>& tokens, size_t begin, size_t equal, size_t end, const MacroScope& scope, int depth,
                                        bool report, std::vector<Token>& out) {
    // `var name: Type = { ... }`: the macro written `for Type` turns the braces into an expression
    const size_t open = equal + 1;
    const size_t close = matching(tokens, open, end);
    const size_t type_begin = begin + 3;
    SymbolID head = INVALID_SYMBOL_ID;
    for (size_t k = type_begin; k < equal && tokens[k].m_kind == TokenKind::Identifier; k += 2) {
        head = tokens[k].m_symbol_id;
        if (k + 1 >= equal || tokens[k + 1].m_kind != TokenKind::DoubleColon) break;
    }
    const MacroDef* hook = nullptr;
    for (const auto& [name, def] : scope) {
        if (head != INVALID_SYMBOL_ID && def->m_brace_for == head) hook = def;
    }
    out.insert(out.end(), tokens.begin() + static_cast<std::ptrdiff_t>(begin), tokens.begin() + static_cast<std::ptrdiff_t>(equal) + 1);
    if (close >= end) return equal + 1;   // not closed: the parser says so
    const SourceSpan span{tokens[open].m_span.m_start, tokens[close].m_span.m_end};
    size_t type_end = equal;
    if (type_end > type_begin && tokens[type_end - 1].m_kind == TokenKind::Question) --type_end;   // `Type?` starts out with a `Type`
    // (`Simd<T, N>` and `Mask<N>` are arrays: their braces stay the elements, as in `[T; N]`)
    const bool lanes = head != INVALID_SYMBOL_ID && (text_of_symbol(head) == "Simd" || text_of_symbol(head) == "Mask");
    if (lanes) {
        out.insert(out.end(), tokens.begin() + static_cast<std::ptrdiff_t>(open), tokens.begin() + static_cast<std::ptrdiff_t>(close) + 1);
        return close + 1;
    }
    if (hook == nullptr && report && head != INVALID_SYMBOL_ID) {
        // no macro: `var name: Type = { ... }` is `var name: Type = Type { ... }`, a list or named fields
        out.insert(out.end(), tokens.begin() + static_cast<std::ptrdiff_t>(type_begin), tokens.begin() + static_cast<std::ptrdiff_t>(type_end));
        out.insert(out.end(), tokens.begin() + static_cast<std::ptrdiff_t>(open), tokens.begin() + static_cast<std::ptrdiff_t>(close) + 1);
        return close + 1;
    }
    if (hook == nullptr) {
        if (report && m_reported.insert({span.m_start.m_line, span.m_start.m_column}).second) {
            m_diag.error(span, "P0009", "no macro turns braces into " + (head == INVALID_SYMBOL_ID ? std::string("this type") : "a '" + std::string(text_of_symbol(head)) + "'") +
                               ": declare 'macro name(init: nested) -> expr for " + (head == INVALID_SYMBOL_ID ? std::string("Type") : std::string(text_of_symbol(head))) +
                               " { ... }' in this module or in a module it imports");
        }
        out.insert(out.end(), tokens.begin() + static_cast<std::ptrdiff_t>(open), tokens.begin() + static_cast<std::ptrdiff_t>(close) + 1);
        return close + 1;
    }
    std::vector<Token> call;
    call.push_back(make_synthetic(TokenKind::Identifier, text_of_symbol(hook->m_name), span));
    call.back().m_symbol_id = hook->m_name;
    if (hook->m_params.size() == 2) {
        call.insert(call.end(), tokens.begin() + static_cast<std::ptrdiff_t>(type_begin), tokens.begin() + static_cast<std::ptrdiff_t>(equal));
        call.push_back(make_synthetic(TokenKind::Comma, ",", span));
    }
    call.insert(call.end(), tokens.begin() + static_cast<std::ptrdiff_t>(open), tokens.begin() + static_cast<std::ptrdiff_t>(close) + 1);
    expand_call(call, 0, 1, call.size(), call.size(), span, scope, depth, nullptr, nullptr, out);
    return close + 1;
}

/// Where the declaration that starts at `from` ends: after its `;`, or after its body's `}` (a `var` has no body: its `{` is a literal).
static size_t declaration_end(const std::vector<Token>& t, size_t from, size_t end) {
    size_t i = from;
    while (i + 1 < end && t[i].m_kind == TokenKind::Dollar && t[i + 1].m_kind == TokenKind::OpenBracket) i = std::min(matching(t, i + 1, end) + 1, end);
    bool value_decl = false;
    for (size_t k = i; k < end; ++k) {
        if (t[k].m_kind == TokenKind::KwPub || t[k].m_kind == TokenKind::KwPriv || t[k].m_kind == TokenKind::KwMod || t[k].m_kind == TokenKind::KwStatic) continue;
        value_decl = t[k].m_kind == TokenKind::KwVar || t[k].m_kind == TokenKind::KwConst || t[k].m_kind == TokenKind::KwConstx;
        break;
    }
    int depth = 0;
    for (; i < end; ++i) {
        const TokenKind k = t[i].m_kind;
        if (opens(k)) ++depth;
        if (closes(k)) --depth;
        if (depth < 0) return i;
        if (depth == 0 && k == TokenKind::Semicolon) return i + 1;
        if (depth == 0 && k == TokenKind::CloseBrace && !value_decl) return i + 1;
    }
    return end;
}

size_t MacroExpander::expand_attribute(const std::vector<Token>& tokens, size_t begin, size_t end, const MacroScope& scope, int depth,
                                       const std::map<size_t, const MacroCallSite*>* sites, const std::map<size_t, size_t>* removed,
                                       std::vector<Token>& out) {
    // Attributes `$[name(args)]` or `$[name]` (one or several in a row), then the declaration they are attached to.
    struct Attribute {
        size_t m_begin;
        size_t m_name;
        size_t m_args_begin;
        size_t m_args_end;
        SourceSpan m_span;
    };
    std::vector<Attribute> attributes;
    size_t at = begin;
    while (at + 2 < end && tokens[at].m_kind == TokenKind::Dollar && tokens[at + 1].m_kind == TokenKind::OpenBracket &&
           tokens[at + 2].m_kind == TokenKind::Identifier && text_of_symbol(tokens[at + 2].m_symbol_id) != "serialize") {
        const size_t bracket = matching(tokens, at + 1, end);
        if (bracket >= end) {
            m_diag.error(SourceSpan{tokens[at].m_span.m_start, tokens[end - 1].m_span.m_end}, "P0010", "unclosed '$[': it needs a matching ']'");
            return end;
        }
        const SourceSpan span{tokens[at].m_span.m_start, tokens[bracket].m_span.m_end};
        Attribute attribute{at, at + 2, bracket, bracket, span};
        if (at + 3 < bracket && tokens[at + 3].m_kind == TokenKind::OpenParen && matching(tokens, at + 3, bracket + 1) + 1 == bracket) {
            attribute.m_args_begin = at + 4;
            attribute.m_args_end = bracket - 1;
        } else if (at + 3 != bracket) {
            m_diag.error(span, "P0010", "an attribute is written '$[name(arguments)]' or '$[name]'");
            return declaration_end(tokens, bracket + 1, end);
        }
        attributes.push_back(attribute);
        at = bracket + 1;
    }
    const size_t target_end = declaration_end(tokens, at, end);
    if (at >= target_end) {
        m_diag.error(attributes.back().m_span, "P0010", "'$[" + std::string(text_of_symbol(tokens[attributes.back().m_name].m_symbol_id)) +
                                               "]' must be followed by the declaration it is attached to");
        return target_end;
    }

    // The declaration comes first, with its own macros expanded; every attribute gets that declaration (not the others' additions).
    std::vector<Token> target;
    expand_range(tokens, at, target_end, scope, depth + 1, sites, removed, target);
    out.insert(out.end(), target.begin(), target.end());
    for (const Attribute& attribute : attributes) {
        const MacroCallSite* site = nullptr;
        if (sites != nullptr) {
            const auto found = sites->find(attribute.m_begin);
            if (found != sites->end()) site = found->second;
        }
        expand_call(tokens, attribute.m_name, attribute.m_args_begin, attribute.m_args_end, target_end, attribute.m_span, scope, depth, site, &target, out);
    }
    return target_end;
}

size_t MacroExpander::expand_call(const std::vector<Token>& tokens, size_t name_at, size_t args_begin, size_t args_end, size_t next, const SourceSpan& call_span,
                                  const MacroScope& scope, int depth, const MacroCallSite* site, const std::vector<Token>* target, std::vector<Token>& out) {
    const Token& name_token = tokens[name_at];
    const std::string name(text_of_symbol(name_token.m_symbol_id));
    const std::string spelled = (target != nullptr ? "$[" : "$") + name + (target != nullptr ? "]" : "");
    auto keep_target = [] {};   // (an attribute's declaration is already in `out`: a failed attribute leaves it alone)

    const auto found = scope.find(name_token.m_symbol_id);
    if (found == scope.end()) {
        if (m_reported.insert({call_span.m_start.m_line, call_span.m_start.m_column}).second) {
            m_diag.error(call_span, "P0011", "unknown macro '" + spelled + "' (it is declared with 'macro " + name +
                                    "(...) -> ...' in this file, `mod` in this module, `pkg` in a module of this package that this file imports, or `pub` in any module it imports)");
        }
        if (target == nullptr) out.insert(out.end(), tokens.begin() + static_cast<std::ptrdiff_t>(name_at - 1), tokens.begin() + static_cast<std::ptrdiff_t>(next));
        return next;
    }
    const MacroDef& def = *found->second;

    if (depth >= MAX_DEPTH) {
        m_diag.error(call_span, "P0011", "macro expansion is nested " + std::to_string(MAX_DEPTH) + " deep: '" + spelled + "' keeps calling itself or a macro that calls it");
        keep_target();
        return next;
    }
    if (target != nullptr) {
        if (def.m_params.empty() || def.m_params.front().m_kind != MacroKind::Item || def.m_params.front().m_arity != MacroArity::One) {
            m_diag.error(call_span, "P0011", "'$[" + name + "]' is attached to a declaration, so the first parameter of the macro is that declaration: '" + name +
                                    "(target: item, ...)'; the macro is " + signature(def));
            keep_target();
            return next;
        }
        if (def.m_result != MacroResult::Items && def.m_result != MacroResult::Members) {
            m_diag.error(call_span, "P0011", "an attribute adds declarations beside the one it is attached to: '" + name + "' must produce 'items' or 'members', not " +
                                    result_description(def.m_result));
            keep_target();
            return next;
        }
    }
    if (site != nullptr && !result_fits(def.m_result, site->m_position)) {
        m_diag.error(call_span, "P0011", "the macro '" + spelled + "' produces " + result_description(def.m_result) + ", but it is called where " +
                                position_description(site->m_position) + " is expected");
        keep_target();
        return next;
    }

    // Calls inside the arguments are the caller's: expand them first, in the caller's scope.
    std::vector<Token> args;
    expand_range(tokens, args_begin, args_end, scope, depth + 1, nullptr, nullptr, args);
    const size_t first_param = target != nullptr ? 1 : 0;

    // Split the arguments (`name = value` names a parameter).
    const size_t errors_before = m_diag.error_count();
    std::vector<Argument> given;
    {
        size_t pos = 0;
        size_t positional = first_param;
        while (pos < args.size()) {
            Argument arg;
            size_t start = pos;
            const MacroParam* target = nullptr;
            if (args[pos].m_kind == TokenKind::Identifier && pos + 1 < args.size() && args[pos + 1].m_kind == TokenKind::Equal) {
                for (const MacroParam& param : def.m_params) {
                    if (param.m_name == args[pos].m_symbol_id) target = &param;
                }
                if (target != nullptr) {
                    arg.m_name = target->m_name;
                    start = pos + 2;
                }
            }
            if (target == nullptr) {
                if (positional < def.m_params.size()) target = &def.m_params[positional];
                else if (!def.m_params.empty() && def.m_params.back().m_arity == MacroArity::Many) target = &def.m_params.back();
                ++positional;
            }
            const bool angles = target != nullptr && (target->m_kind == MacroKind::Type || target->m_kind == MacroKind::Path);
            size_t stop = start;
            int nesting = 0;
            int angle = 0;
            while (stop < args.size()) {
                const TokenKind k = args[stop].m_kind;
                if (nesting == 0 && angle <= 0 && k == TokenKind::Comma) break;
                if (opens(k)) ++nesting;
                if (closes(k)) --nesting;
                if (angles && k == TokenKind::Less) ++angle;
                if (angles && k == TokenKind::Greater) --angle;
                ++stop;
            }
            arg.m_tokens.assign(args.begin() + static_cast<std::ptrdiff_t>(start), args.begin() + static_cast<std::ptrdiff_t>(stop));
            arg.m_span = call_span;
            if (arg.m_tokens.empty()) {
                m_diag.error(call_span, "P0011", "an argument of '" + spelled + "' is empty; the macro is " + signature(def));
                return next;
            }
            given.push_back(std::move(arg));
            pos = stop + 1;
        }
    }

    // Bind the arguments to the parameters.
    Env env;
    std::set<SymbolID> filled;
    size_t positional = first_param;
    bool bad = false;
    if (target != nullptr) {
        Bound& bound = env[def.m_params.front().m_name];
        bound.m_kind = MacroKind::Item;
        bound.m_arity = MacroArity::One;
        bound.m_present = true;
        bound.m_values.push_back(*target);
        filled.insert(def.m_params.front().m_name);
    }
    for (Argument& arg : given) {
        const MacroParam* param = nullptr;
        if (arg.m_name) {
            for (const MacroParam& p : def.m_params) {
                if (p.m_name == *arg.m_name) param = &p;
            }
            if (param->m_arity == MacroArity::Many) {
                m_diag.error(call_span, "P0011", "the list '" + std::string(text_of_symbol(param->m_name)) + "' of '" + spelled + "' takes positional arguments");
                bad = true;
                continue;
            }
            if (filled.contains(param->m_name)) {
                m_diag.error(call_span, "P0011", "'" + std::string(text_of_symbol(param->m_name)) + "' is given twice in the call of '" + spelled + "'");
                bad = true;
                continue;
            }
        } else {
            while (positional < def.m_params.size() && def.m_params[positional].m_arity != MacroArity::Many && filled.contains(def.m_params[positional].m_name)) ++positional;
            if (positional >= def.m_params.size()) {
                if (def.m_params.empty() || def.m_params.back().m_arity != MacroArity::Many) {
                    m_diag.error(call_span, "P0011", "too many arguments for '" + spelled + "'; the macro is " + signature(def));
                    bad = true;
                    break;
                }
                param = &def.m_params.back();
            } else {
                param = &def.m_params[positional];
                if (param->m_arity != MacroArity::Many) ++positional;
            }
        }
        Bound& bound = env[param->m_name];
        bound.m_kind = param->m_kind;
        bound.m_arity = param->m_arity;
        bound.m_present = true;
        bound.m_values.push_back(std::move(arg.m_tokens));
        filled.insert(param->m_name);
    }
    for (const MacroParam& param : def.m_params) {
        Bound& bound = env[param.m_name];
        bound.m_kind = param.m_kind;
        bound.m_arity = param.m_arity;
        if (filled.contains(param.m_name)) continue;
        if (param.m_has_default) {
            bound.m_present = true;
            bound.m_values.push_back(param.m_default);
        } else if (param.m_arity == MacroArity::One) {
            if (!bad) m_diag.error(call_span, "P0011", "'" + spelled + "' needs the argument '" + std::string(text_of_symbol(param.m_name)) + "'; the macro is " + signature(def));
            bad = true;
        }
    }
    if (bad) return next;

    // Each argument is exactly one fragment of its kind.
    for (const MacroParam& param : def.m_params) {
        const Bound& bound = env.at(param.m_name);
        for (const std::vector<Token>& value : bound.m_values) {
            std::string problem;
            if (!Parser::fits_fragment(value, param.m_kind, m_arena, problem)) {
                m_diag.error(value.empty() ? call_span : SourceSpan{value.front().m_span.m_start, value.back().m_span.m_end},"P0011", 
                             "the argument '" + std::string(text_of_symbol(param.m_name)) + "' of '" + spelled + "' " + problem + " (" + signature(def) + ")");
                bad = true;
            }
        }
    }
    if (bad || m_diag.error_count() != errors_before) return next;

    // Fill the template.
    const MacroScope* definer = m_scope_of(def.m_file);
    const MacroScope& inner_scope = definer != nullptr ? *definer : scope;
    std::vector<Token> produced;
    Substituter substituter(def, inner_scope, m_diag, call_span, env, ++m_expansions, produced, m_budget, m_arena, m_evaluator);
    substituter.run();
    if (substituter.errors() != 0) return next;

    // What the macro produced may call macros of its own: expand again, in the scope of the macro's file.
    std::vector<Token> expanded;
    expand_range(produced, 0, produced.size(), inner_scope, depth + 1, nullptr, nullptr, expanded);

    const bool wrap = def.m_result == MacroResult::Expr && expanded.size() > 1;
    if (wrap) out.push_back(make_synthetic(TokenKind::OpenParen, "(", call_span));
    out.insert(out.end(), expanded.begin(), expanded.end());
    if (wrap) out.push_back(make_synthetic(TokenKind::CloseParen, ")", call_span));

    // `$swap(a, b);` as a statement: the `;` belongs to the call, which already produced whole statements.
    if (def.m_result != MacroResult::Expr && def.m_result != MacroResult::Type && next < tokens.size() && tokens[next].m_kind == TokenKind::Semicolon &&
        target == nullptr && (site == nullptr || (site->m_position != MacroPosition::Expr && site->m_position != MacroPosition::Type))) {
        ++next;
    }
    return next;
}

} // namespace fool
