//
// Created by jmbab on 05-11-2026.
//

/**
 * @file Parser.cpp
 * @brief Parser core: token cursor, Pratt expression parser, types and generic argument lists.
 */

module;

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

module fool.parser;

namespace fool {

namespace {

/// Interns a lexeme and returns a view that outlives the source buffer.
std::string_view stable_text(std::string_view text) {
    auto& interner = StringInterner::get();
    return interner.resolve(interner.intern(text));
}

std::string strip_underscores(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (char c : text) {
        if (c != '_') out.push_back(c);
    }
    return out;
}

} // namespace

// ---------------------------------------------------------------------------------------------
// Token cursor
// ---------------------------------------------------------------------------------------------

Parser::Parser(std::vector<Token> tokens, Arena& arena, DiagnosticEngine& diag)
    : m_tokens(std::move(tokens)), m_arena(arena), m_diag(diag) {
    if (m_tokens.empty() || m_tokens.back().m_kind != TokenKind::Eof) {
        m_tokens.emplace_back(TokenKind::Eof, INVALID_SYMBOL_ID, std::string_view{}, SourceSpan{});
    }
}

SourceLocation Parser::previous_end() const {
    if (m_cursor == 0) return current().m_span.m_start;
    return m_tokens[m_cursor - 1].m_span.m_end;
}

bool Parser::check_identifier(std::string_view text) const {
    return current().m_kind == TokenKind::Identifier && current().m_raw_lexeme == text;
}

void Parser::error(const SourceSpan& span, std::string_view code, std::string message) {
    if (m_too_deep) return;   // the parse was abandoned at the end of the file: what the open constructs say next is noise
    if (m_speculation_depth > 0) {
        m_speculation_failed = true;
        return;
    }
    m_last_error_at = span.m_start.m_offset;
    m_diag.error(span, code, std::move(message));
}

void Parser::error_here(std::string_view code, std::string message) { error(current().m_span, code, std::move(message)); }

SourceSpan Parser::span_from(SourceLocation start) const { return SourceSpan{start, previous_end()}; }

void Parser::begin_speculation() {
    ++m_speculation_depth;
    m_speculation_failed = false;
}

bool Parser::end_speculation() {
    bool ok = !m_speculation_failed;
    --m_speculation_depth;
    m_speculation_failed = false;
    return ok;
}

void Parser::too_deep() {
    if (!m_too_deep) {
        // Reported even while speculating: the real parse would reach the same place, and by then the file is abandoned.
        m_diag.error(current().m_span, "P0012", "the code here is nested more than " + std::to_string(MAX_NESTING) +
                                           " levels deep (brackets, blocks, or a chain like 'a + b + ...' or 'x.f().g()...'): split it into smaller pieces");
        m_too_deep = true;
    }
    m_cursor = m_tokens.size() - 1;   // the Eof token: every loop and every open construct ends
}

bool Parser::fits_nesting(int extra) {
    if (m_too_deep) return false;
    if (m_nesting + extra <= MAX_NESTING) return true;
    too_deep();
    return false;
}

Token Parser::consume(TokenKind k, std::string_view err_msg) {
    if (check(k)) return advance();
    const size_t errors = m_diag.error_count();
    // an error already reported at this token (`f(x ?: y)`: the `:` was not an expression) means the `;` is not what is missing
    const bool first_here = m_last_error_at != current().m_span.m_start.m_offset;
    error_here("P0013", std::string(err_msg) + ", found '" + std::string(current().m_raw_lexeme.empty()
              ? token_kind_to_str(current().m_kind) : current().m_raw_lexeme) + "'");
    // a missing `;` goes right after what came before it (other tokens may belong elsewhere: `f(a b)` is not `f(a) b)`)
    if (k == TokenKind::Semicolon && first_here && m_cursor > 0 && m_diag.error_count() > errors) m_diag.fix("insert ';'", {FixEdit::insert(previous_end(), ";")});
    return Token{TokenKind::Invalid, INVALID_SYMBOL_ID, std::string_view{}, current().m_span};
}

// ---------------------------------------------------------------------------------------------
// Expressions
// ---------------------------------------------------------------------------------------------

/// Binding power of binary operators; -1 for tokens that are not binary operators here.
int Parser::get_precedence(TokenKind k) {
    switch (k) {
        case TokenKind::Equal:         // assignments (right associative)
        case TokenKind::PlusEqual:
        case TokenKind::MinusEqual:
        case TokenKind::StarEqual:
        case TokenKind::SlashEqual:
        case TokenKind::PercentEqual:
        case TokenKind::AmpEqual:
        case TokenKind::PipeEqual:
        case TokenKind::CaretEqual:
        case TokenKind::LessLessEqual:
        case TokenKind::GreaterGreaterEqual: return 1;
        case TokenKind::DotDot:
        case TokenKind::DotDotEqual:   return 2;  // range
        case TokenKind::Question:      return 2;  // `c ? a : b` (handled specially: two sides)
        case TokenKind::PipePipe:      return 3;
        case TokenKind::AmpAmp:        return 4;
        case TokenKind::EqualEqual:
        case TokenKind::ExclaimEqual:
        case TokenKind::Less:
        case TokenKind::LessEqual:
        case TokenKind::Greater:
        case TokenKind::GreaterEqual:
        case TokenKind::Tilde:         return 5;
        case TokenKind::Pipe:          return 6;
        case TokenKind::Caret:         return 7;
        case TokenKind::Ampersand:     return 8;
        case TokenKind::LessLess:
        case TokenKind::GreaterGreater: return 9;
        case TokenKind::Plus:
        case TokenKind::Minus:         return 10;
        case TokenKind::Star:
        case TokenKind::Slash:
        case TokenKind::Percent:       return 20;
        case TokenKind::KwAs:          return 25; // handled specially: right-hand side is a type
        default:                       return -1;
    }
}

ExprNode* Parser::parse_expression(int min_precedence) {
    const NestingScope nesting(*this);
    if (m_too_deep) return nullptr;
    // The loop below builds `a + b + c` without recursing, but the tree it makes is as deep as the chain is long, and every later
    // pass recurses down it: each operator counts as a level, on top of the tallest expression already parsed inside this one.
    const int outer_height = m_subtree_height;
    m_subtree_height = 0;
    int chain = 0;
    struct HeightScope {
        int& m_height;
        const int& m_chain;
        int m_outer;
        ~HeightScope() { m_height = std::max(m_outer, m_height + m_chain + 1); }
    } height{m_subtree_height, chain, outer_height};

    SourceLocation start = current().m_span.m_start;
    ExprNode* lhs = parse_unary();
    if (lhs == nullptr) return nullptr;

    while (true) {
        if (!fits_nesting(m_subtree_height + chain + 1)) return lhs;
        TokenKind op = current().m_kind;
        if (op == TokenKind::Greater && m_in_angle_list) break; // '>' closes a generic list
        // '>>' and '>>=' are two adjacent tokens ('>' and '>' or '>='): the lexer keeps them apart so that `Vec<Vec<T>>` closes twice.
        size_t extra_tokens = 0;
        if (op == TokenKind::Greater && peek().m_span.m_start.m_offset == current().m_span.m_end.m_offset) {
            if (peek().m_kind == TokenKind::Greater) { op = TokenKind::GreaterGreater; extra_tokens = 1; }
            else if (peek().m_kind == TokenKind::GreaterEqual) { op = TokenKind::GreaterGreaterEqual; extra_tokens = 1; }
        }
        int prec = get_precedence(op);
        if (prec < 0 || prec <= min_precedence) break;
        advance();
        while (extra_tokens-- > 0) advance();

        if (op == TokenKind::Question) {
            // `c ? a : b`: the sides are parsed above assignments; a `?:` as a side needs parentheses, so a chain is never misread
            const auto ungrouped_choice = [](const ExprNode* side) {
                const auto* pick = fast_cast<const IntrinsicCallExpr*>(side);
                return pick != nullptr && !pick->m_grouped && pick->m_type == nullptr && StringInterner::get().resolve(pick->m_name) == "?:";
            };
            ExprNode* yes = parse_expression(prec - 1);
            if (yes == nullptr) return lhs;
            consume(TokenKind::Colon, "Expected ':' after the first value of 'condition ? value : other'");
            ExprNode* no = parse_expression(prec - 1);
            if (no == nullptr) return lhs;
            for (const ExprNode* side : {yes, no}) {
                if (ungrouped_choice(side)) {
                    error(side->m_span, "P0024", "a '?:' inside another '?:' needs parentheses, so it reads one way: 'a ? b : (c ? d : e)', or write a 'match' or an 'if' chain");
                }
            }
            auto* pick = m_arena.create<IntrinsicCallExpr>();
            pick->m_name = StringInterner::get().intern("?:");
            pick->m_args = {lhs, yes, no};
            pick->m_span = span_from(start);
            lhs = pick;
            ++chain;
            continue;
        }

        if (op == TokenKind::KwAs) {
            // `x as? u8` is a `u8?` (null when the value does not convert exactly), `x as! u8` stops the program then
            CastKind kind = CastKind::Unchecked;
            if (match(TokenKind::Question)) kind = CastKind::Try;
            else if (match(TokenKind::Bang)) kind = CastKind::Must;
            // `p as *Atomic<u32>`: generic arguments only when a '>' closes them right before what cannot go on a comparison
            // chain (`)`, `,`, `;`, `]`, `}`, a block's `{`, `==`, `!=`); otherwise `x as i32 < y` keeps its comparison
            TypeNode* target = nullptr;
            {
                const size_t save = m_cursor;
                begin_speculation();
                TypeNode* generic = parse_type(/*allow_generic_args=*/true);
                const bool ok = end_speculation() && generic != nullptr &&
                                (check(TokenKind::CloseParen) || check(TokenKind::Comma) || check(TokenKind::Semicolon) ||
                                 check(TokenKind::CloseBracket) || check(TokenKind::CloseBrace) || check(TokenKind::OpenBrace) ||
                                 check(TokenKind::EqualEqual) || check(TokenKind::ExclaimEqual));
                if (ok) target = generic;
                else m_cursor = save;
            }
            if (target == nullptr) target = parse_type(/*allow_generic_args=*/false);
            auto* cast = m_arena.create<CastExpr>(lhs, target, kind);
            cast->m_span = span_from(start);
            lhs = cast;
            ++chain;
            continue;
        }

        if (op == TokenKind::DotDot || op == TokenKind::DotDotEqual) {
            // `a..b` is `range(a, b)` and `a..=b` is `rangeInclusive(a, b)`, the views of @std:range (a `for (i in a..b)` loop
            // and a `match` pattern read the two ends themselves and never get here)
            ExprNode* high = parse_expression(prec);
            if (high == nullptr) return lhs;
            auto* name = m_arena.create<IdentifierExpr>(StringInterner::get().intern(op == TokenKind::DotDot ? "range" : "rangeInclusive"));
            name->m_span = span_from(start);
            auto* call = m_arena.create<CallExpr>();
            call->m_callee = name;
            call->m_range_literal = true;
            CallArg low_arg(INVALID_SYMBOL_ID, lhs);
            low_arg.m_span = lhs->m_span;
            CallArg high_arg(INVALID_SYMBOL_ID, high);
            high_arg.m_span = high->m_span;
            call->m_args.push_back(low_arg);
            call->m_args.push_back(high_arg);
            call->m_span = span_from(start);
            lhs = call;
            ++chain;
            continue;
        }
        bool right_assoc = is_assignment_token(op);
        ExprNode* rhs = parse_expression(right_assoc ? prec - 1 : prec);
        if (rhs == nullptr) return lhs;
        auto* bin = m_arena.create<BinaryExpr>(op, lhs, rhs);
        bin->m_span = span_from(start);
        lhs = bin;
        ++chain;
    }
    return lhs;
}

/// `&field_count(T)`, `&type_name(x)` and `&is_serializable(T)`: reflection is written with '&', not '@'.
static bool is_reflection_intrinsic(std::string_view name) {
    return name == "field_count" || name == "type_name" || name == "is_serializable";
}

ExprNode* Parser::parse_unary() {
    SourceLocation start = current().m_span.m_start;
    TokenKind k = current().m_kind;
    // `&field_count(...)`, `&type_name(...)`, `&is_serializable(...)`: reflection, not address-of.
    if (k == TokenKind::Ampersand && peek().m_kind == TokenKind::Identifier && peek(2).m_kind == TokenKind::OpenParen &&
        is_reflection_intrinsic(StringInterner::get().resolve(peek().m_symbol_id))) {
        ExprNode* call = parse_intrinsic_call();
        return call == nullptr ? nullptr : parse_postfix(call);
    }
    if (k == TokenKind::KwTry) {
        // `try expr`: the value of a `Result` when it holds one, else the error is returned from the function
        advance();
        const NestingScope nesting(*this);
        if (m_too_deep) return nullptr;
        ExprNode* operand = parse_unary();
        if (operand == nullptr) return nullptr;
        ++m_subtree_height;
        auto* call = m_arena.create<IntrinsicCallExpr>();
        call->m_name = StringInterner::get().intern("try");
        call->m_args.push_back(operand);
        call->m_span = span_from(start);
        return call;
    }
    if (k == TokenKind::Bang || k == TokenKind::Tilde || k == TokenKind::Minus || k == TokenKind::Ampersand ||
        k == TokenKind::Star || k == TokenKind::KwAwait || k == TokenKind::PlusPlus || k == TokenKind::MinusMinus) {
        advance();
        const NestingScope nesting(*this);   // `- - - x` recurses here, not through parse_expression
        if (m_too_deep) return nullptr;
        ExprNode* operand = parse_unary();
        if (operand == nullptr) return nullptr;
        ++m_subtree_height;
        auto* un = m_arena.create<UnaryExpr>(k, operand);
        un->m_span = span_from(start);
        return un;
    }
    ExprNode* primary = parse_primary();
    if (primary == nullptr) return nullptr;
    return parse_postfix(primary);
}

void Parser::parse_call_arguments(CallExpr* call) {
    bool saved_no_struct = m_no_struct_literal;
    bool saved_angle = m_in_angle_list;
    const bool saved_guard = m_in_match_guard;   // `n if v.any((x) => x > n) => ...`: an argument may be a lambda
    m_no_struct_literal = false;
    m_in_angle_list = false;
    m_in_match_guard = false;
    std::vector<CaptureName> captures;
    bool has_capture = false;
    while (!check(TokenKind::CloseParen) && !is_at_end()) {
        // `capture=[a, b]` is not an argument: it lists what the block that follows the call may use.
        if (check_identifier("capture") && (peek().m_kind == TokenKind::Equal || peek().m_kind == TokenKind::Colon) &&
            peek(2).m_kind == TokenKind::OpenBracket) {
            if (has_capture) error_here("P0014", "a call can have only one 'capture=[...]' list");
            advance();
            advance();
            has_capture = true;
            parse_capture_list(captures);
            if (!match(TokenKind::Comma)) break;
            continue;
        }
        CallArg arg;
        arg.m_span.m_start = current().m_span.m_start;
        // `name: value` and `name = value` both label an argument. Inside an argument list the second form is
        // never an assignment expression (parenthesize one to pass its value).
        if (check(TokenKind::Identifier) && (peek().m_kind == TokenKind::Colon || peek().m_kind == TokenKind::Equal)) {
            arg.m_label = current().m_symbol_id;
            advance();
            advance();
        }
        arg.m_expr = parse_expression();
        if (arg.m_expr == nullptr) break;
        if (check(TokenKind::DotDotDot)) {
            // `f(a, args...)`: the values of the pack `args`, passed on one by one
            const SourceLocation spread_start = arg.m_expr->m_span.m_start;
            advance();
            auto* spread = m_arena.create<SpreadExpr>(arg.m_expr);
            spread->m_span = span_from(spread_start);
            if (arg.m_label != INVALID_SYMBOL_ID) error(spread->m_span, "P0014", "the values of a pack take no label: write '" + std::string(StringInterner::get().resolve(arg.m_label)) + "' only on a single value");
            if (check(TokenKind::Comma) && peek().m_kind != TokenKind::CloseParen) error(spread->m_span, "P0014", "a pack passed on ('args...') is always the last argument");
            arg.m_expr = spread;
        }
        arg.m_span.m_end = previous_end();
        call->m_args.push_back(arg);
        if (!match(TokenKind::Comma)) break;
    }
    m_no_struct_literal = saved_no_struct;
    m_in_angle_list = saved_angle;
    m_in_match_guard = saved_guard;
    m_pending_captures = std::move(captures);
    m_pending_has_capture = has_capture;
}

bool Parser::looks_like_lambda(size_t paren_offset) const {
    if (peek(paren_offset).m_kind != TokenKind::OpenParen) return false;
    const Token& first = peek(paren_offset + 1);
    if (first.m_kind == TokenKind::CloseParen) {
        const TokenKind after = peek(paren_offset + 2).m_kind;
        return after == TokenKind::Arrow || after == TokenKind::OpenBrace || (after == TokenKind::FatArrow && !m_in_match_guard);
    }
    if (first.m_kind == TokenKind::Identifier && peek(paren_offset + 2).m_kind == TokenKind::Colon) return true;
    // `(x) => ...`, `(a, *b) -> R { ... }`, `(x) capture=[n] => ...`: names, each may be `*name`, then what only a lambda has after
    // the `)` (`(a, b)` alone is a tuple, `(*p)` a dereference); a typed parameter after untyped ones settles it too
    for (size_t at = paren_offset + 1;; ++at) {
        if (peek(at).m_kind == TokenKind::Star) ++at;
        if (peek(at).m_kind != TokenKind::Identifier) return false;
        const TokenKind next = peek(++at).m_kind;
        if (next == TokenKind::Colon) return true;
        if (next == TokenKind::CloseParen) {
            const Token& after = peek(at + 1);
            if (after.m_kind == TokenKind::FatArrow) return !m_in_match_guard;
            return after.m_kind == TokenKind::Arrow ||
                   (after.m_kind == TokenKind::Identifier && after.m_raw_lexeme == "capture" && peek(at + 2).m_kind == TokenKind::Equal);
        }
        if (next != TokenKind::Comma) return false;
    }
}

void Parser::parse_capture_list(std::vector<CaptureName>& out) {
    consume(TokenKind::OpenBracket, "Expected '[' to start the capture list");
    while (!check(TokenKind::CloseBracket) && !is_at_end()) {
        Token name = consume(TokenKind::Identifier, "Expected a variable name in the capture list");
        if (name.m_kind == TokenKind::Invalid) break;
        out.push_back(CaptureName{name.m_symbol_id, name.m_span});
        if (!match(TokenKind::Comma)) break;
    }
    consume(TokenKind::CloseBracket, "Expected ']' to close the capture list");
}

FunctionDeclNode* Parser::make_lambda_function(SourceLocation start) {
    auto* fn = m_arena.create<FunctionDeclNode>();
    fn->m_name = StringInterner::get().intern("<lambda>");
    fn->m_module = m_current_section;
    fn->m_has_body = true;
    fn->m_span.m_start = start;
    return fn;
}

TypeNode* Parser::inferred_type(std::string_view what, SourceSpan span) {
    auto* type = m_arena.create<TypeNode>(TypeNodeKind::Path);
    type->m_path.push_back(StringInterner::get().intern("<infer " + std::string(what) + ">"));
    type->m_span = span;
    return type;
}

void Parser::parse_lambda_parameters(FunctionDeclNode* fn, std::vector<StmtNode*>& reads) {
    if (check(TokenKind::KwThis)) {   // reported by parse_lambda
        parse_parameters(fn);
        return;
    }
    while (!check(TokenKind::CloseParen) && !is_at_end()) {
        ParameterDecl param;
        param.m_span.m_start = current().m_span.m_start;
        param.m_is_const = match(TokenKind::KwConst);
        const bool read = match(TokenKind::Star);
        Token name = consume(TokenKind::Identifier, "Expected parameter name");
        if (name.m_kind == TokenKind::Invalid) break;
        param.m_name = name.m_symbol_id;
        if (match(TokenKind::Colon)) {
            param.m_type = parse_type();
            if (param.m_type == nullptr) break;
            param.m_pack = match(TokenKind::DotDotDot);
            if (match(TokenKind::Equal)) {
                param.m_default_value = parse_expression();
                if (param.m_default_value == nullptr) break;
            }
        } else {
            param.m_type = inferred_type(std::to_string(fn->m_params.size()), name.m_span);
            if (check(TokenKind::Equal)) {
                error_here("P0015", "a parameter with a default value writes its type: '(" + std::string(name.m_raw_lexeme) + ": T = value)'");
                advance();
                if (parse_expression() == nullptr) break;
            }
        }
        if (read) {
            // `(*x) => x + 1`: the parameter is the reference, hidden as `*x`; `x` is the value read through it, a copy
            const SymbolID hidden = StringInterner::get().intern("*" + std::string(name.m_raw_lexeme));
            auto* reference = m_arena.create<IdentifierExpr>(hidden);
            reference->m_span = name.m_span;
            auto* value = m_arena.create<UnaryExpr>(TokenKind::Star, reference);
            value->m_span = name.m_span;
            auto* copy = m_arena.create<VarDeclNode>(name.m_symbol_id, nullptr, value, BindingKind::Immutable);
            copy->m_span = name.m_span;
            auto* statement = m_arena.create<DeclStmt>(copy);
            statement->m_span = name.m_span;
            reads.push_back(statement);
            param.m_name = hidden;
        }
        param.m_span.m_end = previous_end();
        fn->m_params.push_back(param);
        if (!match(TokenKind::Comma)) break;
    }
    check_pack_parameters(fn);
}

/// `(x: i32, y: i32 = 0) -> i32 capture=[data] { body }`, `(x) => x + 1`, `(*x) => x > 0`; the cursor is on '('.
LambdaExpr* Parser::parse_lambda() {
    SourceLocation start = current().m_span.m_start;
    FunctionDeclNode* fn = make_lambda_function(start);
    auto* lambda = m_arena.create<LambdaExpr>();
    lambda->m_function = fn;

    consume(TokenKind::OpenParen, "Expected '(' to start the parameter list");
    std::vector<StmtNode*> reads;
    parse_lambda_parameters(fn, reads);
    consume(TokenKind::CloseParen, "Expected ')' after parameter list");
    if (fn->m_receiver.m_kind != ReceiverKind::None) error(fn->m_span, "P0015", "a lambda has no 'this' receiver");
    if (match(TokenKind::Arrow)) fn->m_return_type = parse_type();
    if (check_identifier("capture") && peek().m_kind == TokenKind::Equal && peek(2).m_kind == TokenKind::OpenBracket) {
        advance();
        advance();
        lambda->m_has_capture_list = true;
        parse_capture_list(lambda->m_captures);
    }
    // A parameter without a type, or `=>`, and no `-> R`: the result type is inferred too (from where the lambda goes, else from
    // the value of `=> expr`); a lambda with typed parameters and a block keeps `void` for an unwritten result.
    const bool untyped = std::ranges::any_of(fn->m_params, [](const ParameterDecl& param) { return is_inferred_type(param.m_type); });
    const bool arrow = match(TokenKind::FatArrow);
    if (fn->m_return_type == nullptr && (untyped || arrow)) fn->m_return_type = inferred_type("result", span_from(start));
    if (arrow && !check(TokenKind::OpenBrace)) {
        // `(x) => expr` is `(x) => { return expr; }`
        const SourceLocation value_start = current().m_span.m_start;
        ExprNode* value = parse_expression();
        if (value == nullptr) return nullptr;
        auto* ret = m_arena.create<ReturnStmt>(value);
        ret->m_span = span_from(value_start);
        if (auto* inner = fast_cast<LambdaExpr*>(value)) inner->m_is_returned = true;
        fn->m_body = std::move(reads);
        fn->m_body.push_back(ret);
    } else if (BlockStmt* body = parse_block()) {
        if (reads.empty()) {
            fn->m_body = std::move(body->m_statements);
        } else {
            fn->m_body = std::move(reads);
            fn->m_body.insert(fn->m_body.end(), body->m_statements.begin(), body->m_statements.end());
        }
    } else {
        return nullptr;
    }
    fn->m_span = span_from(start);
    lambda->m_span = fn->m_span;
    return lambda;
}

ExprNode* Parser::parse_postfix(ExprNode* base) {
    SourceLocation start = base->m_span.m_start;
    // `x.f().g()[i]...` is a chain like `a + b + ...`: each link is a level of the tree (see parse_expression). `turns` counts the
    // turns of the loop; the last one finds no link and returns, so the chain has one link less.
    int turns = 0;
    struct HeightScope {
        int& m_height;
        const int& m_turns;
        ~HeightScope() { m_height += std::max(0, m_turns - 1); }
    } height{m_subtree_height, turns};
    while (true) {
        if (!fits_nesting(m_subtree_height + turns)) return base;
        ++turns;
        if (check(TokenKind::Dot)) {
            advance();
            if (check(TokenKind::KwDtor)) {   // `value.dtor()`: the one call that is never written
                error_here("P0016", "a destructor is not called: the value is dropped when it goes out of scope");
                advance();
                if (match(TokenKind::OpenParen)) consume(TokenKind::CloseParen, "Expected ')'");
                continue;
            }
            if (check(TokenKind::IntegerLiteral) || check(TokenKind::FloatLiteral)) {
                // `t.0`: an element of a tuple; `t.0.1` reaches the lexer as `t` `.` `0.1`, so a float is two steps
                const Token index = advance();
                const std::string text(index.m_raw_lexeme);
                const size_t dot = text.find('.');
                for (const std::string& step : dot == std::string::npos ? std::vector<std::string>{text} : std::vector<std::string>{text.substr(0, dot), text.substr(dot + 1)}) {
                    if (step.empty() || step.find_first_not_of("0123456789") != std::string::npos || (step.size() > 1 && step[0] == '0')) {
                        error(index.m_span, "P0016", "a tuple element is named by its position: '.0', '.1', ...");
                        return base;
                    }
                    auto* mem = m_arena.create<MemberExpr>(base, StringInterner::get().intern(step));
                    mem->m_span = span_from(start);
                    base = mem;
                }
                continue;
            }
            Token member = consume(TokenKind::Identifier, "Expected member name after '.'");
            if (member.m_kind == TokenKind::Invalid) return base;
            auto* mem = m_arena.create<MemberExpr>(base, member.m_symbol_id);
            // `r.collect<Vec<i32>>()`: a '<' opens type arguments only when the matching '>' is followed by the call's '('
            if (check(TokenKind::Less)) {
                const size_t save = m_cursor;
                begin_speculation();
                std::vector<GenericArg> args = parse_generic_args();
                if (end_speculation() && check(TokenKind::OpenParen)) mem->m_generic_args = std::move(args);
                else m_cursor = save;
            }
            mem->m_span = span_from(start);
            base = mem;
        } else if (check(TokenKind::OpenParen)) {
            advance();
            auto* call = m_arena.create<CallExpr>();
            call->m_callee = base;
            parse_call_arguments(call);
            consume(TokenKind::CloseParen, "Expected ')' after call arguments");
            call->m_span = span_from(start);
            std::vector<CaptureName> captures = std::move(m_pending_captures);
            const bool has_capture = m_pending_has_capture;
            m_pending_captures.clear();
            m_pending_has_capture = false;
            if (check(TokenKind::OpenBrace) && !m_no_struct_literal) {
                // `task(capture=[a, b]) { ... }`: the block is a lambda passed as the last argument.
                SourceLocation block_start = current().m_span.m_start;
                if (BlockStmt* block = parse_block()) {
                    FunctionDeclNode* fn = make_lambda_function(block_start);
                    fn->m_body = std::move(block->m_statements);
                    fn->m_span = block->m_span;
                    auto* lambda = m_arena.create<LambdaExpr>();
                    lambda->m_function = fn;
                    lambda->m_captures = std::move(captures);
                    lambda->m_has_capture_list = has_capture;
                    lambda->m_is_trailing = true;
                    lambda->m_span = block->m_span;
                    CallArg arg;
                    arg.m_expr = lambda;
                    arg.m_span = lambda->m_span;
                    call->m_args.push_back(arg);
                    call->m_span = span_from(start);
                }
            } else if (has_capture) {
                error(call->m_span, "P0016", "'capture=[...]' needs a block after the call: name(capture=[...]) { ... }");
            }
            base = call;
        } else if (check(TokenKind::OpenBracket)) {
            advance();
            bool saved_no_struct = m_no_struct_literal;
            bool saved_angle = m_in_angle_list;
            m_no_struct_literal = false;
            m_in_angle_list = false;
            ExprNode* index = parse_expression();
            m_no_struct_literal = saved_no_struct;
            m_in_angle_list = saved_angle;
            consume(TokenKind::CloseBracket, "Expected ']' after index expression");
            if (index == nullptr) return base;
            auto* idx = m_arena.create<IndexExpr>(base, index);
            idx->m_span = span_from(start);
            base = idx;
        } else if (check(TokenKind::Bang)) {
            // `opt!`: the value of an optional; the program stops when it is null
            advance();
            auto* must = m_arena.create<IntrinsicCallExpr>();
            must->m_name = StringInterner::get().intern("!");
            must->m_args.push_back(base);
            must->m_span = span_from(start);
            base = must;
        } else if (check(TokenKind::PlusPlus) || check(TokenKind::MinusMinus)) {
            // `x++` / `x--`: changes x, and its value is the one x had before
            auto* step = m_arena.create<UnaryExpr>(advance().m_kind, base);
            step->m_postfix = true;
            step->m_span = span_from(start);
            base = step;
        } else {
            return base;
        }
    }
}

ExprNode* Parser::parse_number() {
    Token tok = advance();
    std::string text = strip_underscores(tok.m_raw_lexeme);
    SourceLocation start = tok.m_span.m_start;

    if (tok.m_kind == TokenKind::FloatLiteral) {
        auto* lit = m_arena.create<FloatLiteralExpr>(std::strtod(text.c_str(), nullptr));
        lit->m_span = span_from(start);
        return literal_suffix_call(lit, tok);
    }

    int base = 10;
    std::string digits = text;
    if (text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
        base = 16;
        digits = text.substr(2);
    } else if (text.size() > 2 && text[0] == '0' && (text[1] == 'b' || text[1] == 'B')) {
        base = 2;
        digits = text.substr(2);
    }
    Wide128 value;
    if (!Wide128::parse(digits, static_cast<unsigned>(base), value)) {
        error(tok.m_span, "P0017", "integer literal '" + std::string(tok.m_raw_lexeme) + "' is out of range (the widest type, u128, holds up to 2^128 - 1)");
        value = {};
    }
    auto* lit = m_arena.create<IntegerLiteralExpr>(static_cast<int64_t>(value.m_low));
    lit->m_high = value.m_high;
    lit->m_span = span_from(start);
    return literal_suffix_call(lit, tok);
}

ExprNode* Parser::literal_suffix_call(ExprNode* literal, const Token& number) {
    // A suffix is a name written right after the digits, with no space: `250ms`, `1.5s`.
    if (!check(TokenKind::Identifier) || current().m_span.m_start.m_offset != number.m_span.m_end.m_offset) return literal;
    const Token suffix = advance();
    const std::string name(StringInterner::get().resolve(suffix.m_symbol_id));
    const std::string_view digits = number.m_raw_lexeme;
    if (digits.size() > 1 && digits[0] == '0' && (digits[1] == 'x' || digits[1] == 'X' || digits[1] == 'b' || digits[1] == 'B')) {
        error(SourceSpan{number.m_span.m_start, suffix.m_span.m_end}, "P0018", "a literal suffix follows a decimal literal ('" + name + "' after '" + std::string(digits) + "')");
        return literal;
    }
    if (name == "i8" || name == "i16" || name == "i32" || name == "i64" || name == "i128" || name == "isize" || name == "u8" || name == "u16" ||
        name == "u32" || name == "u64" || name == "u128" || name == "usize" || name == "f32" || name == "f64" || name == "f128") {
        const size_t errors = m_diag.error_count();
        error(SourceSpan{number.m_span.m_start, suffix.m_span.m_end}, "P0018", "number literals take no type suffix: write '" + std::string(digits) + " as " + name + "', or give the variable a type");
        if (m_diag.error_count() > errors) {
            const std::string cast = std::string(digits) + " as " + name;
            const bool member = check(TokenKind::Dot);   // `7u8.max()`: `(7 as u8).max()`
            m_diag.fix("write '" + cast + "'", {FixEdit::replace(SourceSpan{number.m_span.m_start, suffix.m_span.m_end}, std::string(digits) + name,
                                                                 member ? "(" + cast + ")" : cast)});
        }
        return literal;
    }
    const bool is_float = number.m_kind == TokenKind::FloatLiteral;
    auto* callee = m_arena.create<IdentifierExpr>(StringInterner::get().intern("literal " + name + (is_float ? " f64" : "")));
    callee->m_span = suffix.m_span;
    auto* call = m_arena.create<CallExpr>();
    call->m_callee = callee;
    CallArg arg;
    arg.m_expr = literal;
    arg.m_span = literal->m_span;
    call->m_args.push_back(arg);
    call->m_span = SourceSpan{number.m_span.m_start, suffix.m_span.m_end};
    return call;
}

bool Parser::looks_like_struct_body() const {
    if (!check(TokenKind::OpenBrace)) return false;
    if (peek().m_kind == TokenKind::CloseBrace) return true;
    if (peek().m_kind == TokenKind::Dot && peek(2).m_kind == TokenKind::Identifier && peek(3).m_kind == TokenKind::Equal) return true;
    return peek().m_kind == TokenKind::Identifier && peek(2).m_kind == TokenKind::Colon;   // the old `{ a: 1 }`: reported
}

ExprNode* Parser::parse_intrinsic_call() {
    SourceLocation start = current().m_span.m_start;
    const bool reflection = check(TokenKind::Ampersand);
    advance(); // '@' or '&'
    Token name = consume(TokenKind::Identifier, "Expected intrinsic name after '@'");
    if (name.m_kind == TokenKind::Invalid) return nullptr;
    if (!reflection && is_reflection_intrinsic(StringInterner::get().resolve(name.m_symbol_id))) {
        error(name.m_span, "P0019", "reflection is written with '&': use '&" +
              std::string(StringInterner::get().resolve(name.m_symbol_id)) + "(...)'");
    }

    // Named casts: @static_cast<T>(expr), @dynamic_cast<T>(expr), @reinterpret_cast<T>(expr), @bit_cast<T>(expr).
    const std::string_view intrinsic_name = StringInterner::get().resolve(name.m_symbol_id);
    CastKind cast_kind = CastKind::Unchecked;
    if (intrinsic_name == "static_cast") cast_kind = CastKind::Static;
    else if (intrinsic_name == "dynamic_cast") cast_kind = CastKind::Dynamic;
    else if (intrinsic_name == "reinterpret_cast") cast_kind = CastKind::Reinterpret;
    else if (intrinsic_name == "bit_cast") cast_kind = CastKind::Bit;
    if (cast_kind != CastKind::Unchecked) return parse_named_cast(start, intrinsic_name, cast_kind);

    auto* call = m_arena.create<IntrinsicCallExpr>();
    call->m_name = name.m_symbol_id;
    if (!reflection && intrinsic_name == "slice") {
        // `@slice<Base>(derived)`: the base part of a derived value
        if (!check(TokenKind::Less)) {
            error_here("P0019", "Expected '<' and a base class after '@slice', e.g. @slice<Animal>(dog)");
            return nullptr;
        }
        advance();   // '<'
        const bool saved_angle_list = m_in_angle_list;
        m_in_angle_list = true;
        call->m_type = parse_type();
        m_in_angle_list = saved_angle_list;
        if (call->m_type == nullptr) return nullptr;
        consume(TokenKind::Greater, "Expected '>' after the type of '@slice'");
        consume(TokenKind::OpenParen, "Expected '(' after '@slice<...>'");
        const bool saved_no_struct = m_no_struct_literal;
        m_no_struct_literal = false;
        if (ExprNode* arg = parse_expression()) call->m_args.push_back(arg);
        m_no_struct_literal = saved_no_struct;
        consume(TokenKind::CloseParen, "Expected ')' after the argument of '@slice'");
        call->m_span = span_from(start);
        return call;
    }
    if (!reflection && (intrinsic_name == "size_of" || intrinsic_name == "align_of" || intrinsic_name == "needs_drop" || intrinsic_name == "declval")) {
        // `@size_of<T>()` and `@align_of<T>()`: the type is written like the target of a cast.
        const std::string spelling = "@" + std::string(intrinsic_name);
        if (!check(TokenKind::Less)) {
            error_here("P0019", "Expected '<' and a type after '" + spelling + "', e.g. " + spelling + "<T>()");
            // Recover by skipping the parenthesized part so that no follow-up errors cascade.
            if (match(TokenKind::OpenParen)) {
                while (!check(TokenKind::CloseParen) && !is_at_end() && parse_expression() != nullptr) {
                    if (!match(TokenKind::Comma)) break;
                }
                consume(TokenKind::CloseParen, "Expected ')' after the arguments of '" + spelling + "'");
            }
            call->m_span = span_from(start);
            return call;
        }
        advance();   // '<'
        const bool saved_angle_list = m_in_angle_list;
        m_in_angle_list = true;
        call->m_type = parse_type();
        m_in_angle_list = saved_angle_list;
        if (call->m_type == nullptr) return nullptr;
        consume(TokenKind::Greater, "Expected '>' after the type of '" + spelling + "'");
        consume(TokenKind::OpenParen, "Expected '(' after '" + spelling + "<...>'");
        if (!check(TokenKind::CloseParen)) {
            error_here("P0019", "'" + spelling + "' takes no arguments");
            while (!check(TokenKind::CloseParen) && !is_at_end() && parse_expression() != nullptr) {
                if (!match(TokenKind::Comma)) break;
            }
        }
        consume(TokenKind::CloseParen, "Expected ')' after '" + spelling + "<...>('");
        call->m_span = span_from(start);
        return call;
    }
    if (!reflection && intrinsic_name == "list") return parse_list_literal(start);
    consume(TokenKind::OpenParen, "Expected '(' after intrinsic name");
    bool saved_no_struct = m_no_struct_literal;
    bool saved_angle = m_in_angle_list;
    m_no_struct_literal = false;
    m_in_angle_list = false;
    while (!check(TokenKind::CloseParen) && !is_at_end()) {
        ExprNode* arg = parse_expression();
        if (arg == nullptr) break;
        call->m_args.push_back(arg);
        if (!match(TokenKind::Comma)) break;
    }
    m_no_struct_literal = saved_no_struct;
    m_in_angle_list = saved_angle;
    consume(TokenKind::CloseParen, "Expected ')' after intrinsic arguments");
    call->m_span = span_from(start);
    return call;
}

/// Parses the rest of a named cast after `@name`: `<Type>(expr)`.
/// `@list(3, 1, 4)`: an array of the values, `[T; N]`, N their count and T the type of the first value that is not a bare literal
/// (`@list(1, x)` with `x: i64` is a `[i64; 2]`), or of the first value when all are literals (`[i32; 3]` here). It is the braces
/// `{ 3, 1, 4 }` with the type `[@type_of(v); 3]` written before them; the value the type is read from is parsed a second time,
/// so the type has a node of its own (it is never evaluated).
ExprNode* Parser::parse_list_literal(SourceLocation start) {
    consume(TokenKind::OpenParen, "Expected '(' after '@list'");
    const bool saved_no_struct = m_no_struct_literal;
    const bool saved_angle = m_in_angle_list;
    m_no_struct_literal = false;
    m_in_angle_list = false;
    std::vector<ExprNode*> values;
    size_t type_from_cursor = 0;   // where the value the type is read from starts
    bool found = false;
    const auto bare_literal = [](const ExprNode* value) {
        if (const auto* negated = fast_cast<const UnaryExpr*>(value); negated != nullptr && negated->m_op == TokenKind::Minus) value = negated->m_operand;
        return fast_cast<const IntegerLiteralExpr*>(value) != nullptr || fast_cast<const FloatLiteralExpr*>(value) != nullptr;
    };
    while (!check(TokenKind::CloseParen) && !is_at_end()) {
        const size_t at = m_cursor;
        ExprNode* value = parse_expression();
        if (value == nullptr) break;
        if (!found && !bare_literal(value)) {
            found = true;
            type_from_cursor = at;
        }
        values.push_back(value);
        if (!match(TokenKind::Comma)) break;
    }
    m_no_struct_literal = saved_no_struct;
    m_in_angle_list = saved_angle;
    consume(TokenKind::CloseParen, "Expected ')' after the values of '@list'");
    if (values.empty()) {
        error(span_from(start), "P0020", "'@list' needs at least one value: its type comes from them ('@list(1, 2, 3)'); an empty array has no length 0");
        auto* placeholder = m_arena.create<IntegerLiteralExpr>(int64_t{0});   // the error is reported: the declaration stays whole
        placeholder->m_span = span_from(start);
        return placeholder;
    }
    // the element type: `@type_of(<the value again>)`; when every value is a literal, the first one (a literal has no effects)
    ExprNode* again = nullptr;
    if (found) {
        const size_t after = m_cursor;
        m_cursor = type_from_cursor;
        again = parse_expression();
        m_cursor = after;
    }
    auto* element = m_arena.create<TypeNode>(TypeNodeKind::TypeOf);
    element->m_span = span_from(start);
    element->m_expr = again != nullptr ? again : values.front();
    auto* length = m_arena.create<IntegerLiteralExpr>(static_cast<int64_t>(values.size()));
    length->m_span = span_from(start);
    auto* array = m_arena.create<TypeNode>(TypeNodeKind::Array);
    array->m_span = span_from(start);
    array->m_inner = element;
    array->m_expr = length;
    array->m_array_length = values.size();
    auto* literal = m_arena.create<StructLiteralExpr>();
    literal->m_type = array;
    literal->m_values = std::move(values);
    literal->m_span = span_from(start);
    return literal;
}

ExprNode* Parser::parse_named_cast(SourceLocation start, std::string_view name, CastKind kind) {
    const std::string spelling = "@" + std::string(name);
    if (!check(TokenKind::Less)) {
        error_here("P0021", "Expected '<' and a target type after '" + spelling + "', e.g. " + spelling + "<T>(value)");
        // Recover by parsing the parenthesized operand so that no follow-up errors cascade.
        if (!match(TokenKind::OpenParen)) return nullptr;
        ExprNode* operand = parse_expression();
        consume(TokenKind::CloseParen, "Expected ')' after the operand of '" + spelling + "'");
        return operand;
    }
    advance(); // '<'
    bool saved_angle = m_in_angle_list;
    bool saved_no_struct = m_no_struct_literal;
    m_in_angle_list = true;
    TypeNode* target = parse_type();
    m_in_angle_list = saved_angle;
    if (target == nullptr) return nullptr;
    consume(TokenKind::Greater, "Expected '>' after the target type of '" + spelling + "'");

    consume(TokenKind::OpenParen, "Expected '(' before the operand of '" + spelling + "'");
    m_no_struct_literal = false;
    m_in_angle_list = false;
    ExprNode* operand = parse_expression();
    m_no_struct_literal = saved_no_struct;
    m_in_angle_list = saved_angle;
    if (operand == nullptr) return nullptr;
    if (check(TokenKind::Comma)) {
        error_here("P0021", "'" + spelling + "' takes exactly one operand");
        while (match(TokenKind::Comma)) {
            if (parse_expression() == nullptr) break;
        }
    }
    consume(TokenKind::CloseParen, "Expected ')' after the operand of '" + spelling + "'");

    auto* cast = m_arena.create<CastExpr>(operand, target, kind);
    cast->m_span = span_from(start);
    return cast;
}

ExprNode* Parser::parse_path_expression() {
    SourceLocation start = current().m_span.m_start;
    const SymbolID home = current().m_home;   // a name a macro template wrote
    std::vector<SymbolID> segments;
    std::vector<GenericArg> generic_args;
    segments.push_back(advance().m_symbol_id);

    // `Atomic<u32>::new(...)` / `Mutex<T> { ... }` / `zero<i32>()` / `kit::Stack<i32>::of(...)`: a '<' after a segment only
    // opens generic arguments when the matching '>' is followed by '::', a struct body or a call's '('; otherwise it is the
    // less-than operator. One segment of a path carries them.
    uint32_t generic_at = 0;
    auto try_generic_args = [&] {
        if (!generic_args.empty() || !check(TokenKind::Less)) return;
        size_t save = m_cursor;
        begin_speculation();
        std::vector<GenericArg> args = parse_generic_args();
        bool ok = end_speculation();
        ok = ok && (check(TokenKind::DoubleColon) || check(TokenKind::OpenParen) ||
                    (!m_no_struct_literal && check(TokenKind::OpenBrace)));
        if (ok) {
            generic_args = std::move(args);
            generic_at = static_cast<uint32_t>(segments.size() - 1);
        } else {
            m_cursor = save;
        }
    };
    try_generic_args();

    while (check(TokenKind::DoubleColon) && peek().m_kind == TokenKind::Identifier) {
        advance();
        segments.push_back(advance().m_symbol_id);
        try_generic_args();
    }

    if (!m_no_struct_literal && check(TokenKind::OpenBrace)) {
        if (!generic_args.empty() && generic_at + 1 != segments.size()) {
            error_here("P0022", "the type arguments of a struct literal follow the type's name: '" + std::string(StringInterner::get().resolve(segments.back())) + "<...> { ... }'");
        }
        segments.front() = unaliased(segments.front(), span_from(start));

        return parse_braces(start, std::move(segments), std::move(generic_args), generic_at, home);
    }

    if (segments.size() == 1 && generic_args.empty()) {
        auto* id = m_arena.create<IdentifierExpr>(segments.front());
        id->m_span = span_from(start);
        id->m_home = home;
        if (home != INVALID_SYMBOL_ID && m_current_module != nullptr) m_current_module->m_home_names.push_back(id);
        return id;
    }
    auto* path = m_arena.create<PathExpr>();
    segments.front() = unaliased(segments.front(), span_from(start));   // `Alias::create()`, `Alias::Variant`
    path->m_segments = std::move(segments);
    path->m_generic_args = std::move(generic_args);
    path->m_generic_at = generic_at;
    path->m_span = span_from(start);
    path->m_home = home;
    if (m_current_module != nullptr && path->m_segments.size() >= 2) m_current_module->m_expr_paths.push_back(path);
    return path;
}

/// `Type { .a = 1 }`, `Type { 1, 2 }`, or with no type (`segments` empty) `{ ... }`, whose type is the type of the place it goes to.
StructLiteralExpr* Parser::parse_braces(SourceLocation start, std::vector<SymbolID> segments, std::vector<GenericArg> generic_args, uint32_t generic_at,
                                        SymbolID home) {
    // `Type { a, b }` is the call `Type::~From(a, b)` of the type's list constructor, or the type's fields in order when it has none
    // (the checker decides). The argument is an intrinsic no program can write (named '{}'), which gathers the values into an `InitList`.
    const bool names_fields = looks_like_struct_body() && peek().m_kind != TokenKind::CloseBrace;
    const auto list_call = [&](std::vector<ExprNode*> values) {
        auto* items = m_arena.create<IntrinsicCallExpr>();
        items->m_name = StringInterner::get().intern("{}");
        items->m_args = std::move(values);
        items->m_span = span_from(start);
        auto* path = m_arena.create<PathExpr>();
        path->m_segments = segments;
        path->m_segments.push_back(StringInterner::get().intern("~From"));
        path->m_generic_args = generic_args;
        path->m_generic_at = generic_at;
        path->m_span = items->m_span;
        path->m_home = home;
        if (m_current_module != nullptr) m_current_module->m_expr_paths.push_back(path);
        auto* call = m_arena.create<CallExpr>();
        call->m_callee = path;
        CallArg arg;
        arg.m_expr = items;
        arg.m_span = items->m_span;
        call->m_args.push_back(arg);
        call->m_span = items->m_span;
        return call;
    };
    auto* lit = m_arena.create<StructLiteralExpr>();
    if (!segments.empty()) {
        TypeNode* type = new_path_type();
        type->m_path = segments;
        type->m_generic_args = generic_args;
        type->m_span = span_from(start);
        type->m_home = home;
        lit->m_type = type;
    }
    advance(); // '{'
    bool saved_angle = m_in_angle_list;
    m_in_angle_list = false;
    bool told_old = false;   // the old `{ a: 1 }` form: said once per pair of braces
    const auto old_field = [&] { return check(TokenKind::Identifier) && peek().m_kind == TokenKind::Colon; };
    const auto tell_old = [&] {
        if (!told_old) error_here("P0023", "a field is named '." + std::string(current().m_raw_lexeme) + " = value' in braces");
        told_old = true;
    };
    if (!names_fields) {
        std::vector<ExprNode*> values;
        while (!check(TokenKind::CloseBrace) && !is_at_end()) {
            if (old_field()) {
                tell_old();
                advance();
                advance();
            } else if (check(TokenKind::Dot) && peek().m_kind == TokenKind::Identifier) {
                error_here("P0023", "'{ }' holds either values (in order) or '.field = value' pairs, not both");
                advance();
                advance();
                (void)match(TokenKind::Equal);
            }
            ExprNode* value = parse_expression();   // inner braces without a type are of the list's element type
            if (value == nullptr) break;
            values.push_back(value);
            if (!match(TokenKind::Comma)) break;
        }
        m_in_angle_list = saved_angle;
        consume(TokenKind::CloseBrace, "Expected ',' or '}' after a value in braces");
        lit->m_values = values;
        lit->m_list = list_call(std::move(values));
        lit->m_span = span_from(start);
        return lit;
    }
    while (!check(TokenKind::CloseBrace) && !is_at_end()) {
        FieldInit field;
        field.m_span.m_start = current().m_span.m_start;
        if (old_field()) {
            tell_old();
            advance();
            advance();
            if (parse_expression() == nullptr) break;
            if (!match(TokenKind::Comma)) break;
            continue;
        }
        if (!check(TokenKind::Dot) || peek().m_kind != TokenKind::Identifier) {
            error_here("P0023", "'{ }' holds either values (in order) or '.field = value' pairs, not both");
            while (!is_at_end() && !check(TokenKind::CloseBrace) && !check(TokenKind::Semicolon)) advance();
            break;
        }
        advance(); // '.'
        Token name = advance();
        field.m_name = name.m_symbol_id;
        consume(TokenKind::Equal, "Expected '=' after '." + std::string(name.m_raw_lexeme) + "'");
        field.m_value = parse_expression();
        field.m_span.m_end = previous_end();
        if (field.m_value == nullptr) break;
        lit->m_fields.push_back(field);
        if (!match(TokenKind::Comma)) break;
    }
    m_in_angle_list = saved_angle;
    consume(TokenKind::CloseBrace, "Expected '}' after the fields in braces");
    lit->m_span = span_from(start);
    return lit;
}

ExprNode* Parser::parse_primary() {
    SourceLocation start = current().m_span.m_start;
    if (at_macro_call()) {
        skip_macro_call(MacroPosition::Expr);
        auto* placeholder = m_arena.create<IntegerLiteralExpr>(int64_t{0});   // the expansion replaces the tokens and the file is parsed again
        placeholder->m_span = span_from(start);
        return placeholder;
    }
    if (check(TokenKind::OpenBrace) && !m_no_struct_literal) return parse_braces(start, {}, {}, 0);   // `{ ... }` of the place's type
    switch (current().m_kind) {
        case TokenKind::IntegerLiteral:
        case TokenKind::FloatLiteral:
            return parse_number();
        case TokenKind::CharLiteral: {
            Token tok = advance();
            uint32_t scalar = 0;
            std::string problem;
            if (!decode_char_body(tok.m_raw_lexeme.substr(1, tok.m_raw_lexeme.size() - 2), scalar, problem)) scalar = 0;   // the lexer reported it
            auto* lit = m_arena.create<IntegerLiteralExpr>(static_cast<int64_t>(scalar));
            lit->m_is_char = true;
            lit->m_span = span_from(start);
            return lit;
        }
        case TokenKind::StringLiteral: {
            Token tok = advance();
            auto* lit = m_arena.create<StringLiteralExpr>(stable_text(tok.m_raw_lexeme));
            lit->m_span = span_from(start);
            return lit;
        }
        case TokenKind::KwTrue:
        case TokenKind::KwFalse: {
            bool value = (advance().m_kind == TokenKind::KwTrue);
            auto* lit = m_arena.create<BooleanLiteralExpr>(value);
            lit->m_span = span_from(start);
            return lit;
        }
        case TokenKind::KwNull: {
            advance();
            auto* lit = m_arena.create<NullLiteralExpr>();
            lit->m_span = span_from(start);
            return lit;
        }
        case TokenKind::Identifier:
            if (peek().m_kind == TokenKind::StringLiteral && peek().m_span.m_start.m_offset == current().m_span.m_end.m_offset) {
                // `re"[a-z]+"`: a prefix right before a string, with no space, calls the `pre literal fn` of that name
                const Token prefix = advance();
                const Token text = advance();
                auto* lit = m_arena.create<StringLiteralExpr>(stable_text(text.m_raw_lexeme));
                lit->m_span = text.m_span;
                auto* callee = m_arena.create<IdentifierExpr>(StringInterner::get().intern("literal pre " + std::string(StringInterner::get().resolve(prefix.m_symbol_id))));
                callee->m_span = prefix.m_span;
                auto* call = m_arena.create<CallExpr>();
                call->m_callee = callee;
                CallArg arg;
                arg.m_expr = lit;
                arg.m_span = lit->m_span;
                call->m_args.push_back(arg);
                call->m_span = span_from(start);
                return call;
            }
            return parse_path_expression();
        case TokenKind::At:
            return parse_intrinsic_call();
        case TokenKind::KwMatch:
            return parse_match_expression();
        case TokenKind::OpenParen: {
            if (looks_like_lambda(0)) return parse_lambda();
            advance();
            bool saved_no_struct = m_no_struct_literal;
            bool saved_angle = m_in_angle_list;
            m_no_struct_literal = false;
            m_in_angle_list = false;
            if (check(TokenKind::CloseParen)) {
                error_here("P0024", "the empty tuple '()' is not supported yet");
                advance();
                m_no_struct_literal = saved_no_struct;
                m_in_angle_list = saved_angle;
                auto* placeholder = m_arena.create<IntegerLiteralExpr>(int64_t{0});   // so nothing else is reported for it
                placeholder->m_span = span_from(start);
                return placeholder;
            }
            ExprNode* inner = parse_expression();
            if (check(TokenKind::Comma)) {
                // `(a, b)`, `(a,)`: a tuple, held as the intrinsic `@tuple(a, b)` (its elements are its arguments)
                auto* tuple = m_arena.create<IntrinsicCallExpr>();
                tuple->m_name = StringInterner::get().intern("tuple");
                tuple->m_args.push_back(inner);
                while (match(TokenKind::Comma) && !check(TokenKind::CloseParen)) tuple->m_args.push_back(parse_expression());
                m_no_struct_literal = saved_no_struct;
                m_in_angle_list = saved_angle;
                consume(TokenKind::CloseParen, "Expected ')' to close the tuple");
                tuple->m_span = span_from(start);
                return tuple;
            }
            m_no_struct_literal = saved_no_struct;
            m_in_angle_list = saved_angle;
            consume(TokenKind::CloseParen, "Expected ')' to close parenthesized expression");
            if (auto* pick = fast_cast<IntrinsicCallExpr*>(inner)) pick->m_grouped = true;
            return inner;
        }
        default:
            error_here("P0024", "Expected expression, found '" + std::string(current().m_raw_lexeme.empty()
                       ? token_kind_to_str(current().m_kind) : current().m_raw_lexeme) + "'");
            return nullptr;
    }
}

// ---------------------------------------------------------------------------------------------
// Types and generics
// ---------------------------------------------------------------------------------------------

/// After the `!` of `T!E`: does a type follow, or does `T!` stand alone (`-> i32! {`, `Vec<i32!>`, `-> i32! requires Small<T>`)?
bool Parser::starts_error_type() const {
    switch (current().m_kind) {
        case TokenKind::Identifier: return !check_identifier("requires") && !check_identifier("where");
        case TokenKind::Star:
        case TokenKind::Ampersand:
        case TokenKind::KwFn:
        case TokenKind::At:
        case TokenKind::Dollar: return true;
        default: return false;
    }
}

/// A type followed by any number of `?` suffixes. The suffix applies to the whole type to its left, so
/// `*Entity?` is an optional pointer; the inner type of a pointer or reference is parsed without it.
TypeNode* Parser::parse_type(bool allow_generic_args) {
    SourceLocation start = current().m_span.m_start;
    TypeNode* type = parse_type_without_optional(allow_generic_args);
    if (type != nullptr && check(TokenKind::Bang)) {
        // `T!E`: a value of type T or an error of type E, written for `Result<T, E>`
        advance();
        TypeNode* error = nullptr;
        if (starts_error_type()) {
            error = parse_type_without_optional(allow_generic_args);
            if (error == nullptr) return nullptr;
        } else {
            // `T!`: any error at all, the standard library's `Error`
            error = new_path_type();
            error->m_path.push_back(StringInterner::get().intern("Error"));
            error->m_span = span_from(start);
        }
        auto* result = new_path_type();
        result->m_path.push_back(StringInterner::get().intern("Result"));
        GenericArg ok_arg;
        ok_arg.m_type = type;
        GenericArg error_arg;
        error_arg.m_type = error;
        result->m_generic_args = {ok_arg, error_arg};
        result->m_span = span_from(start);
        type = result;
    }
    while (type != nullptr && check(TokenKind::Question)) {
        advance();
        if (type->m_kind == TypeNodeKind::Optional) {
            error_here("P0025", "an optional type cannot be made optional again");
            continue;
        }
        auto* optional = m_arena.create<TypeNode>(TypeNodeKind::Optional);
        optional->m_inner = type;
        optional->m_span = span_from(start);
        type = optional;
    }
    return type;
}

TypeNode* Parser::parse_type_without_optional(bool allow_generic_args) {
    const NestingScope nesting(*this);   // `***T`, `Vec<Vec<T>>`, `fn(fn(T))`: every type inside a type passes here
    if (m_too_deep) return nullptr;
    SourceLocation start = current().m_span.m_start;

    if (at_macro_call()) {
        skip_macro_call(MacroPosition::Type);
        auto* placeholder = m_arena.create<TypeNode>(TypeNodeKind::Never);   // replaced by the expansion
        placeholder->m_span = span_from(start);
        return placeholder;
    }

    if (match(TokenKind::Bang)) {
        auto* never = m_arena.create<TypeNode>(TypeNodeKind::Never);
        never->m_span = span_from(start);
        return never;
    }

    if (check(TokenKind::KwFn)) {
        // `fn(i32, bool) -> i32`: the type of a function or lambda value.
        advance();
        auto* fn_type = m_arena.create<TypeNode>(TypeNodeKind::Function);
        consume(TokenKind::OpenParen, "Expected '(' after 'fn' in a function type");
        while (!check(TokenKind::CloseParen) && !is_at_end()) {
            TypeNode* param = parse_type(allow_generic_args);
            if (param == nullptr) return nullptr;
            fn_type->m_param_types.push_back(param);
            if (!match(TokenKind::Comma)) break;
        }
        consume(TokenKind::CloseParen, "Expected ')' to close the parameter types of a function type");
        if (match(TokenKind::Arrow)) {
            fn_type->m_inner = parse_type(allow_generic_args);
            if (fn_type->m_inner == nullptr) return nullptr;
        }
        fn_type->m_span = span_from(start);
        return fn_type;
    }

    if (check(TokenKind::KwConst) && (peek().m_kind == TokenKind::Star || peek().m_kind == TokenKind::Ampersand)) {
        // `const* T` / `const& T` was the old spelling: `const` now follows the `*` or `&` it makes read-only.
        const bool pointer = peek().m_kind == TokenKind::Star;
        error_here("P0026", std::string("'const") + (pointer ? "*" : "&") + "' is not a type: write '" + (pointer ? "*" : "&") + "const T' (the pointee is read-only)");
        advance();
        advance();
        parse_type_without_optional(allow_generic_args);
        return nullptr;
    }
    if (check(TokenKind::Star) || check(TokenKind::Ampersand)) {
        TypeNodeKind kind = check(TokenKind::Star) ? TypeNodeKind::Pointer : TypeNodeKind::Reference;
        advance();
        auto* view = m_arena.create<TypeNode>(kind);
        if (kind == TypeNodeKind::Reference && current().m_kind == TokenKind::Identifier &&
            current().m_symbol_id == StringInterner::get().intern("auto") &&
            (peek().m_kind == TokenKind::Identifier || peek().m_kind == TokenKind::Star || peek().m_kind == TokenKind::Ampersand)) {
            if (!m_allow_auto) {
                error_here("P0026", "'&auto' is only for the result of a method with a 'this &auto self' receiver (it is '&const' for a const object, '&' for a mutable one)");
            }
            advance();
            m_allow_auto = false;   // only the outermost reference of the result
            view->m_is_const = true;   // seen from inside the method, the result is read-only
            view->m_is_auto = true;
        } else {
            view->m_is_const = match(TokenKind::KwConst);
        }   // `*const T` / `&const T`: nothing reachable through the view can be modified
        view->m_inner = parse_type_without_optional(allow_generic_args);
        view->m_span = span_from(start);
        return view->m_inner ? view : nullptr;
    }

    if (check(TokenKind::OpenParen)) return parse_tuple_type(false, allow_generic_args, start);
    if (check(TokenKind::At) && peek().m_kind == TokenKind::Identifier && peek(2).m_kind == TokenKind::OpenParen &&
        StringInterner::get().resolve(peek().m_symbol_id) == "c") {
        advance();
        advance();
        return parse_tuple_type(true, allow_generic_args, start);   // `@c(i32, f64)`: the tuple in C order
    }
    if (check(TokenKind::At) && peek().m_kind == TokenKind::Identifier && peek(2).m_kind == TokenKind::OpenParen &&
        StringInterner::get().resolve(peek().m_symbol_id) == "extern") {
        // `@extern("C") fn(*u8) -> u32`: a C function pointer (one address, no environment), for callbacks and pointers C hands out
        advance();   // '@'
        advance();   // 'extern'
        advance();   // '('
        if (!check(TokenKind::StringLiteral) || current().m_raw_lexeme != "\"C\"") {
            error_here("P0026", "a function pointer type names its ABI as '@extern(\"C\") fn(...)': only \"C\" is supported");
        }
        if (check(TokenKind::StringLiteral)) advance();   // reported above when it is not "C": parsing goes on as if it were
        consume(TokenKind::CloseParen, "Expected ')' after '@extern(\"C\"'");
        if (!check(TokenKind::KwFn)) {
            error_here("P0026", "Expected 'fn(...)' after '@extern(\"C\")' in a type: '@extern(\"C\") fn(*u8) -> u32'");
            return nullptr;
        }
        TypeNode* fn_type = parse_type_without_optional(allow_generic_args);
        if (fn_type == nullptr) return nullptr;
        fn_type->m_is_const = true;   // on a Function type: the C ABI (see TypeNode::m_is_const)
        fn_type->m_span = span_from(start);
        return fn_type;
    }
    if (check(TokenKind::At) && peek().m_kind == TokenKind::Identifier) {
        if (TypeNode* computed = parse_computed_type(allow_generic_args)) return computed;
        return nullptr;
    }

    if (check(TokenKind::OpenBracket)) {
        // `[T; N]`: N elements of T in a row; N is a constant expression, worked out where the type is written
        advance();
        auto* array = m_arena.create<TypeNode>(TypeNodeKind::Array);
        array->m_inner = parse_type(allow_generic_args);
        if (array->m_inner == nullptr) return nullptr;
        consume(TokenKind::Semicolon, "Expected ';' and the length after the element type of an array, e.g. [u8; 16]");
        const bool saved_angle = m_in_angle_list;
        const bool saved_no_struct = m_no_struct_literal;
        m_in_angle_list = false;
        m_no_struct_literal = false;
        array->m_expr = parse_expression();
        m_in_angle_list = saved_angle;
        m_no_struct_literal = saved_no_struct;
        if (array->m_expr == nullptr) return nullptr;
        consume(TokenKind::CloseBracket, "Expected ']' to close the array type");
        array->m_span = span_from(start);
        if (m_current_module != nullptr) m_current_module->m_type_paths.push_back(array);   // its length is worked out with the paths
        return array;
    }
    if (!check(TokenKind::Identifier)) {
        error_here("P0026", "Expected type, found '" + std::string(current().m_raw_lexeme.empty()
                   ? token_kind_to_str(current().m_kind) : current().m_raw_lexeme) + "'");
        return nullptr;
    }

    if (peek().m_kind == TokenKind::Less && (current().m_raw_lexeme == "Simd" || current().m_raw_lexeme == "Mask")) {
        // `Simd<T, N>` and `Mask<N>` (a `Simd<bool, N>`): built in, an array type whose operators work lane by lane
        const bool mask = advance().m_raw_lexeme == "Mask";
        advance();   // '<'
        auto* array = m_arena.create<TypeNode>(TypeNodeKind::Array);
        array->m_is_simd = true;
        if (mask) {
            auto* lane = new_path_type();
            lane->m_path.push_back(StringInterner::get().intern("bool"));
            lane->m_span = span_from(start);
            array->m_inner = lane;
        } else {
            array->m_inner = parse_type(allow_generic_args);
            if (array->m_inner == nullptr) return nullptr;
            consume(TokenKind::Comma, "Expected ',' and the number of lanes, e.g. Simd<u32, 4>");
        }
        array->m_expr = parse_angle_expression();
        if (array->m_expr == nullptr) return nullptr;
        consume(TokenKind::Greater, mask ? "Expected '>' to close 'Mask<N>'" : "Expected '>' to close 'Simd<T, N>'");
        array->m_span = span_from(start);
        if (m_current_module != nullptr) m_current_module->m_type_paths.push_back(array);
        return array;
    }
    auto* path = new_path_type();
    path->m_home = current().m_home;   // a type a macro template wrote
    {
        const Token& name = advance();
        path->m_path.push_back(unaliased(name.m_symbol_id, name.m_span));
    }
    while (check(TokenKind::DoubleColon) && peek().m_kind == TokenKind::Identifier) {
        advance();
        path->m_path.push_back(advance().m_symbol_id);
    }
    if (allow_generic_args && check(TokenKind::Less)) {
        path->m_generic_args = parse_generic_args();
    }
    if (path->m_path.size() == 1 && path->m_generic_args.empty() && check(TokenKind::OpenBracket)) {
        // `Ts[0]`: one type of a type pack (the checker makes sure `Ts` is one); an array type is `[T; N]`
        advance();
        const bool saved_angle = m_in_angle_list;
        const bool saved_no_struct = m_no_struct_literal;
        m_in_angle_list = false;
        m_no_struct_literal = false;
        path->m_expr = parse_expression();
        m_in_angle_list = saved_angle;
        m_no_struct_literal = saved_no_struct;
        if (path->m_expr == nullptr) return nullptr;
        consume(TokenKind::CloseBracket, "Expected ']' after the index of a type pack, e.g. Ts[0]");
    }
    path->m_span = span_from(start);
    return path;
}

/// A type computed at compile time, after '@': `@type_of(expr)`, `@ref_type_of(expr)`, or a type function such as
/// `@remove_ref<T>`, `@remove_const<T>`, `@pointee<T>`, `@result_of<F, A, B>` and `@if_type<(cond), A, B>`.
TypeNode* Parser::parse_tuple_type(bool c_layout, bool allow_generic_args, SourceLocation start) {
    // `(i32, f64)`, `(i32,)`; `(T)` alone is `T` in parentheses
    consume(TokenKind::OpenParen, "Expected '('");
    if (check(TokenKind::CloseParen)) {
        error_here("P0027", "the empty tuple '()' is not supported yet");
        advance();
        return nullptr;
    }
    auto* tuple = m_arena.create<TypeNode>(TypeNodeKind::Tuple);
    tuple->m_is_const = c_layout;
    bool trailing_comma = false;
    while (!check(TokenKind::CloseParen) && !is_at_end()) {
        TypeNode* element = parse_type(allow_generic_args);
        if (element == nullptr) return nullptr;
        tuple->m_param_types.push_back(element);
        trailing_comma = match(TokenKind::Comma);
        if (!trailing_comma) break;
    }
    consume(TokenKind::CloseParen, "Expected ')' to close the tuple type");
    if (tuple->m_param_types.size() == 1 && !trailing_comma) {
        if (c_layout) error(span_from(start), "P0027", "a one-element tuple type is written with a comma: '@c(T,)'");
        else return tuple->m_param_types.front();   // `(T)`: parentheses only
    }
    tuple->m_span = span_from(start);
    return tuple;
}

TypeNode* Parser::parse_computed_type(bool allow_generic_args) {
    const SourceLocation start = current().m_span.m_start;
    const std::string name(peek().m_raw_lexeme);
    const std::string spelling = "@" + name;
    if (name == "type_of" || name == "ref_type_of") {
        advance();   // '@'
        advance();   // the name
        auto* type = m_arena.create<TypeNode>(TypeNodeKind::TypeOf);
        type->m_keep_ref = name == "ref_type_of";
        consume(TokenKind::OpenParen, "Expected '(' and an expression after '" + spelling + "', e.g. " + spelling + "(x)");
        const bool saved_angle = m_in_angle_list;
        const bool saved_no_struct = m_no_struct_literal;
        m_in_angle_list = false;
        m_no_struct_literal = false;
        type->m_expr = parse_expression();
        m_in_angle_list = saved_angle;
        m_no_struct_literal = saved_no_struct;
        if (type->m_expr == nullptr) return nullptr;
        consume(TokenKind::CloseParen, "Expected ')' after the expression of '" + spelling + "'");
        type->m_span = span_from(start);
        return type;
    }
    static constexpr std::string_view type_functions[] = {"remove_ref", "remove_const", "pointee", "result_of", "if_type"};
    if (std::ranges::find(type_functions, name) == std::end(type_functions)) {
        error_here("P0028", "Expected type, found '" + spelling + "' (types computed with '@' are @type_of, @ref_type_of, @remove_ref, "
                   "@remove_const, @pointee, @result_of and @if_type)");
        return nullptr;
    }
    advance();   // '@'
    auto* type = m_arena.create<TypeNode>(TypeNodeKind::Intrinsic);
    type->m_path.push_back(advance().m_symbol_id);
    if (!check(TokenKind::Less)) {
        error_here("P0028", "Expected '<' after '" + spelling + "', e.g. " + spelling + (name == "if_type" ? "<(cond), A, B>" : name == "result_of" ? "<F, A>" : "<T>"));
        return nullptr;
    }
    if (name == "if_type") {
        // The condition comes first, in parentheses so that `>` and `,` inside it are read as operators.
        advance();   // '<'
        GenericArg condition;
        if (!check(TokenKind::OpenParen)) {
            // Reported, then read anyway so that the rest of the declaration parses.
            error_here("P0028", "Expected '(' around the condition of '@if_type', e.g. @if_type<(N > 0), A, B>");
        }
        condition.m_value = parse_angle_expression();
        if (condition.m_value == nullptr) return nullptr;
        type->m_generic_args.push_back(condition);
        while (match(TokenKind::Comma)) {
            GenericArg arg;
            arg.m_type = parse_type();
            if (arg.m_type == nullptr) return nullptr;
            type->m_generic_args.push_back(arg);
        }
        consume(TokenKind::Greater, "Expected '>' to close '@if_type<...>'");
    } else {
        type->m_generic_args = parse_generic_args();
    }
    const size_t wanted = name == "if_type" ? 3 : name == "result_of" ? 0 : 1;
    if (wanted != 0 && type->m_generic_args.size() != wanted) {
        error(span_from(start), "P0028", "'" + spelling + "' takes " + std::to_string(wanted) + (wanted == 1 ? " type" : " arguments") + ", not " +
              std::to_string(type->m_generic_args.size()));
    } else if (wanted == 0 && type->m_generic_args.empty()) {
        error(span_from(start), "P0028", "'@result_of' needs the function type, then the argument types: @result_of<F, A, B>");
    }
    for (const GenericArg& arg : type->m_generic_args) {
        if (arg.m_name != INVALID_SYMBOL_ID) error(span_from(start), "P0028", "'" + spelling + "' takes types, not named constants");
    }
    (void)allow_generic_args;
    type->m_span = span_from(start);
    return type;
}

/// Expression inside '<...>'. A bare '>' terminates it instead of acting as the greater-than operator.
ExprNode* Parser::parse_angle_expression() {
    bool saved_angle = m_in_angle_list;
    bool saved_no_struct = m_no_struct_literal;
    m_in_angle_list = true;
    m_no_struct_literal = true;
    ExprNode* value = parse_expression();
    m_in_angle_list = saved_angle;
    m_no_struct_literal = saved_no_struct;
    return value;
}

std::vector<GenericArg> Parser::parse_generic_args() {
    std::vector<GenericArg> args;
    consume(TokenKind::Less, "Expected '<'");
    while (!check(TokenKind::Greater) && !is_at_end()) {
        GenericArg arg;
        if (check(TokenKind::Identifier) && peek().m_kind == TokenKind::Equal) {
            arg.m_name = advance().m_symbol_id;
            advance(); // '='
            arg.m_value = parse_angle_expression();
            if (arg.m_value == nullptr) break;
        } else {
            arg.m_type = parse_type();
            if (arg.m_type == nullptr) break;
        }
        args.push_back(arg);
        if (!match(TokenKind::Comma)) break;
    }
    consume(TokenKind::Greater, "Expected '>' to close generic argument list");
    return args;
}

std::vector<GenericParam> Parser::parse_generic_params(bool packs) {
    std::vector<GenericParam> params;
    bool seen_pack = false;
    consume(TokenKind::Less, "Expected '<'");
    while (!check(TokenKind::Greater) && !is_at_end()) {
        GenericParam param;
        Token name = consume(TokenKind::Identifier, "Expected generic parameter name");
        if (name.m_kind == TokenKind::Invalid) break;
        param.m_name = name.m_symbol_id;
        param.m_pack = match(TokenKind::DotDotDot);
        if (!param.m_pack && match(TokenKind::Colon)) {
            param.m_constraint = parse_type();
            if (param.m_constraint == nullptr) break;
            param.m_pack = match(TokenKind::DotDotDot);   // `Ts: Format...`: every type of the pack meets the bound
        }
        if (param.m_pack) {
            if (!packs) error(name.m_span, "P0029", "only a function has a type pack ('" + std::string(name.m_raw_lexeme) + "...'): types that hold packs wait for a Tuple type");
            else if (seen_pack) error(name.m_span, "P0029", "a function has at most one type pack");
            seen_pack = true;
        } else if (seen_pack) {
            error(name.m_span, "P0029", "the type pack is always the last type parameter");
        }
        if (param.m_pack && check(TokenKind::Equal)) error_here("P0029", "a type pack has no default: it holds the types of the values the call gives");
        if (match(TokenKind::Equal)) {
            // `A = Global` names a type (the parameter is a type parameter); a literal or an expression is a constant's default
            if (check(TokenKind::Identifier) || check(TokenKind::Star) || check(TokenKind::Ampersand) || check(TokenKind::At)) {
                param.m_default_type = parse_type();
                if (param.m_default_type == nullptr) break;
            } else {
                param.m_default = parse_angle_expression();
                if (param.m_default == nullptr) break;
            }
        }
        params.push_back(param);
        if (!match(TokenKind::Comma)) break;
    }
    consume(TokenKind::Greater, "Expected '>' to close generic parameter list");
    return params;
}

} // namespace fool
