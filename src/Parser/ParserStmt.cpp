/**
 * @file ParserStmt.cpp
 * @brief Parser: statements (variables, blocks, if / while / for / match, bindings), split out of ParserDecl.cpp.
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

std::string describe(const Token& tok) {
    return std::string(tok.m_raw_lexeme.empty() ? token_kind_to_str(tok.m_kind) : tok.m_raw_lexeme);
}

} // namespace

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
            // `const f: fn(i32) -> i32 = (x) => x + 1;`: untyped parameters take the declared types
            if (auto* lambda = fast_cast<LambdaExpr*>(var->m_initializer); lambda != nullptr && var->m_type != nullptr) lambda->m_declared_type = var->m_type;
        }
    }

    if (kind != BindingKind::Mutable && var->m_initializer == nullptr) {
        error(name.m_span, "P0061", "'" + std::string(keyword.m_raw_lexeme) + "' binding '" +
              std::string(name.m_raw_lexeme) + "' requires an initializer");
    }
    if (var->m_type == nullptr && var->m_initializer == nullptr) {
        error(name.m_span, "P0061", "variable '" + std::string(name.m_raw_lexeme) +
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
        error_here("P0062", "Expected '{', found '" + describe(current()) + "'");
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
    const bool saved_guard = m_in_match_guard;
    m_no_struct_literal = true;
    m_in_match_guard = true;   // `n if (ready) => ...`: the `=>` is the arm's
    arm.m_guard = parse_expression();
    m_no_struct_literal = saved;
    m_in_match_guard = saved_guard;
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
            if (check(TokenKind::DotDot) || check(TokenKind::DotDotEqual)) {
                alternative.m_inclusive = advance().m_kind == TokenKind::DotDotEqual;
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
            error_here("P0063", "Expected another variant after '|', e.g. 'Mode::Read | Mode::Write', found '" + describe(current()) + "'");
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
        error(span_from(arm_start), "P0064", "A match pattern names a variant as 'Enum::Variant' (or is a literal value, a lowercase name that takes the value, or '_')");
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
        error_here("P0065", "Expected '{' after the value of 'match', found '" + describe(current()) + "'");
        return nullptr;
    }
    advance();

    while (!check(TokenKind::CloseBrace) && !is_at_end()) {
        MatchArm arm;
        const SourceLocation arm_start = current().m_span.m_start;
        if (!parse_match_pattern(arm)) return nullptr;
        consume(TokenKind::FatArrow, "Expected '=>' after the match pattern");
        if (check(TokenKind::OpenBrace)) {
            error_here("P0065", "An arm of a 'match' expression gives a value, not a block: write 'Shape::Empty => 0.0,'");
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
        error_here("P0065", "Expected ',' after the value of a match arm, found '" + describe(current()) + "'");
        if (is_at_end()) break;
    }
    consume(TokenKind::CloseBrace, "Expected '}' to close 'match'");
    if (expr->m_arms.empty()) error(span_from(start), "P0065", "A 'match' needs at least one arm");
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
        error_here("P0066", "Expected '{' after the value of 'match', found '" + describe(current()) + "'");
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
    if (stmt->m_arms.empty()) error(span_from(start), "P0066", "A 'match' needs at least one arm");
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
    const bool inclusive = advance().m_kind == TokenKind::DotDotEqual;   // '..' or '..='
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

/// `for (x in v)`, `for (const x in v)`, `for (&x in v)` / `for (x: &auto in v)`, `for (&const x in v)` / `for (x: &const auto in v)`,
/// and the tuple forms `for ((a, b) in v)` / `for (const (a, b) in v)`, which take each element apart as `var (a, b) = ...;` does.
/// Written as the loop over an iterator it stands for:
///     for (var __it = v.iter(); __it.hasNext(); ) { var x = *__it.next(); ... }
/// A value form copies the element out of the reference `next()` gives; a reference form keeps the reference, and `&const x` keeps
/// it read-only whatever the iterator gives. The loop records its form (`m_each`): the checker turns `iter()` into the read-only
/// `constIter()` for the forms that do not change the elements, when the collection has one, and rejects `&x` over a read-only
/// collection or iterator. Returns null when the header is not this form (nothing consumed).
/// The loop over a sequence (a view, or any value with `next() -> T?` and no `iter()`) is prepared too, for the checker to pick:
///     for (var __it = v; ; ) { var __n = __it.next(); if (__n == null) { break; } var x = __n; ... }
StmtNode* Parser::parse_for_in(SourceLocation start, ForStmt* stmt) {
    const auto kind_at = [&](size_t i) { return i == 0 ? current().m_kind : peek(i).m_kind; };
    const SymbolID auto_symbol = StringInterner::get().intern("auto");
    const auto is_auto = [&](size_t i) { return kind_at(i) == TokenKind::Identifier && (i == 0 ? current() : peek(i)).m_symbol_id == auto_symbol; };
    // `(a, b, _)` starting at token i: the index just past ')', or 0 when it is not a list of names
    const auto names_end = [&](size_t i) -> size_t {
        if (kind_at(i) != TokenKind::OpenParen) return 0;
        ++i;
        while (true) {
            if (kind_at(i) != TokenKind::Identifier) return 0;
            ++i;
            if (kind_at(i) == TokenKind::CloseParen) return i + 1;
            if (kind_at(i) != TokenKind::Comma) return 0;
            ++i;
        }
    };
    bool by_value = false;
    bool read_only = false;   // `const x`, `&const x`, `x: &const auto`
    bool tuple = false;       // `(a, b)`: the element is taken apart
    size_t name_at = 0;
    if (kind_at(0) == TokenKind::Identifier && kind_at(1) == TokenKind::KwIn) {
        by_value = true;
    } else if (kind_at(0) == TokenKind::KwConst && kind_at(1) == TokenKind::Identifier && kind_at(2) == TokenKind::KwIn) {
        by_value = true;
        read_only = true;
        name_at = 1;
    } else if (const size_t end = names_end(0); end != 0 && kind_at(end) == TokenKind::KwIn) {
        by_value = true;
        tuple = true;
    } else if (const size_t end_const = kind_at(0) == TokenKind::KwConst ? names_end(1) : 0; end_const != 0 && kind_at(end_const) == TokenKind::KwIn) {
        by_value = true;
        read_only = true;
        tuple = true;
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
    auto& interner = StringInterner::get();
    SymbolID name = INVALID_SYMBOL_ID;
    SourceSpan name_span = (name_at == 0 ? current() : peek(name_at)).m_span;
    std::vector<std::pair<SymbolID, SourceSpan>> parts;   // the tuple form: the names, `_` as INVALID_SYMBOL_ID
    if (tuple) {
        for (size_t i = 0; i < name_at; ++i) advance();   // `const`
        const SourceLocation names_start = current().m_span.m_start;
        advance();   // '('
        while (check(TokenKind::Identifier)) {
            const Token part = advance();
            const SymbolID id = interner.resolve(part.m_symbol_id) == "_" ? INVALID_SYMBOL_ID : part.m_symbol_id;
            for (const auto& earlier : parts) {
                if (id != INVALID_SYMBOL_ID && earlier.first == id) error(part.m_span, "P0067", "'" + std::string(interner.resolve(id)) + "' is bound twice");
            }
            parts.emplace_back(id, part.m_span);
            if (!match(TokenKind::Comma)) break;
        }
        advance();   // ')'
        name_span = span_from(names_start);
        name = interner.intern("<take " + std::to_string(m_take_count++) + ">");
    } else {
        name = (name_at == 0 ? current() : peek(name_at)).m_symbol_id;
    }
    while (!check(TokenKind::KwIn)) advance();
    advance(); // 'in'
    ExprNode* iterable = parse_expression(get_precedence(TokenKind::DotDot));   // stops before '..'
    if (iterable == nullptr) {
        synchronize_statement();
        m_for_in_failed = true;
        return nullptr;
    }
    if (check(TokenKind::DotDot) || check(TokenKind::DotDotEqual)) {
        if (!by_value) error(name_span, "P0067", "a range has no elements to refer to: write 'for (i in a..b)' or 'for (const i in a..b)'");
        if (tuple) error(name_span, "P0067", "a range gives integers, which cannot be taken apart: write 'for (i in a..b)'");
        return parse_for_range(start, stmt, iterable, name, name_span, read_only);
    }
    consume(TokenKind::CloseParen, "Expected ')' after the collection of the 'for' loop");
    BlockStmt* body = parse_block();
    if (body == nullptr) {
        m_for_in_failed = true;
        return nullptr;
    }
    const SourceSpan span = span_from(start);
    const std::string number = std::to_string(start.m_offset);
    const SymbolID cursor = interner.intern("__it" + number);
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
    const auto declare = [&](SymbolID id, ExprNode* value) {
        auto* var = m_arena.create<VarDeclNode>(id, nullptr, value, BindingKind::Mutable);
        var->m_span = span;
        auto* decl = m_arena.create<DeclStmt>(var);
        decl->m_span = span;
        return decl;
    };

    // var __it = v.iter();   (the checker may make it `v.constIter()`, see above)
    auto* member = m_arena.create<MemberExpr>(iterable, interner.intern("iter"));
    member->m_span = span;
    auto* start_call = m_arena.create<CallExpr>();
    start_call->m_callee = member;
    start_call->m_span = span;
    stmt->m_init = declare(cursor, start_call);
    stmt->m_condition = call_method(cursor, "hasNext");
    stmt->m_each = by_value ? (read_only ? ForEachForm::ConstCopy : ForEachForm::Copy) : (read_only ? ForEachForm::ConstRef : ForEachForm::Ref);

    // the loop over a sequence, in case the checker finds one: `var __it = v;`, `var __n = __it.next();`, `if (__n == null) { break; }`
    const SymbolID item = interner.intern("__n" + number);
    stmt->m_seq_init = declare(cursor, iterable);
    stmt->m_seq_next = declare(item, call_method(cursor, "next"));
    auto* stop = m_arena.create<IfStmt>();
    stop->m_span = span;
    auto* none = m_arena.create<NullLiteralExpr>();
    none->m_span = span;
    auto* is_none = m_arena.create<BinaryExpr>(TokenKind::EqualEqual, identifier(item), none);
    is_none->m_span = span;
    stop->m_condition = is_none;
    stop->m_then = m_arena.create<BlockStmt>();
    stop->m_then->m_span = span;
    auto* leave = m_arena.create<BreakStmt>();
    leave->m_span = span;
    stop->m_then->m_statements.push_back(leave);
    stmt->m_seq_stop = stop;
    stmt->m_seq_element = identifier(item);

    // var x = *__it.next();  (value forms)  or  var x = __it.next();  (reference forms)
    ExprNode* element = call_method(cursor, "next");
    if (by_value) {
        element = m_arena.create<UnaryExpr>(TokenKind::Star, element);
        element->m_span = span;
    }
    auto* element_var = m_arena.create<VarDeclNode>(name, nullptr, element, by_value && read_only && !tuple ? BindingKind::Immutable : BindingKind::Mutable);
    element_var->m_read_only_view = !by_value && read_only;   // `&const x` over the mutable `iter()` still cannot change the element
    element_var->m_span = name_span;
    auto* element_decl = m_arena.create<DeclStmt>(element_var);
    element_decl->m_span = name_span;
    std::vector<StmtNode*> head{element_decl};
    if (tuple) {
        // `(a, b)`: the element goes to a hidden variable, and each name reads its part (`var a = <take N>.0;`), as `var (a, b) = ...;`
        element_var->m_take_arity = static_cast<int>(parts.size());
        for (size_t i = 0; i < parts.size(); ++i) {
            if (parts[i].first == INVALID_SYMBOL_ID) continue;   // `_`
            auto* from = m_arena.create<IdentifierExpr>(name);
            from->m_span = parts[i].second;
            auto* read = m_arena.create<MemberExpr>(from, interner.intern(std::to_string(i)));
            read->m_span = parts[i].second;
            auto* var = m_arena.create<VarDeclNode>(parts[i].first, nullptr, read, read_only ? BindingKind::Immutable : BindingKind::Mutable);
            var->m_span = parts[i].second;
            auto* decl = m_arena.create<DeclStmt>(var);
            decl->m_span = parts[i].second;
            head.push_back(decl);
        }
    }
    body->m_statements.insert(body->m_statements.begin(), head.begin(), head.end());
    stmt->m_body = body;
    stmt->m_span = span;
    return stmt;
}

StmtNode* Parser::parse_for() {
    SourceLocation start = current().m_span.m_start;
    advance(); // 'for'
    auto* stmt = m_arena.create<ForStmt>();

    if (!check(TokenKind::OpenParen)) {
        error_here("P0068", "Expected '(' after 'for', found '" + describe(current()) +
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
        error_here("P0069", "Expected 'in' and a pack after the name, e.g. '@for (x in args) { ... }'");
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
    if (keyword.m_kind == TokenKind::KwConstx) error(keyword.m_span, "P0070", "a structured binding is 'var' or 'const', not 'constx'");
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
                if (earlier.m_name == part.m_name) error(part.m_span, "P0070", "'" + std::string(StringInterner::get().resolve(part.m_name)) + "' is bound twice");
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
        if (parts.empty() && !rest) error(span_from(start), "P0070", "a struct binding names at least one field ('var { x } = p;')");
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
                if (auto* lambda = fast_cast<LambdaExpr*>(ret->m_value)) lambda->m_is_returned = true;   // its types follow the result's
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
                error_here("P0071", "'@" + std::string(next.m_raw_lexeme) + "' without a preceding '@if'");
                synchronize_statement();
                return nullptr;
            }
            if (next.m_kind == TokenKind::Identifier &&
                (peek(2).m_kind == TokenKind::KwVar || peek(2).m_kind == TokenKind::KwConst || peek(2).m_kind == TokenKind::KwConstx)) {
                // `@unsafe_narrowed var x: T? = ...`: an attribute of a local variable
                AttributeNode attr = parse_attribute();
                if (peek().m_kind == TokenKind::OpenParen || peek().m_kind == TokenKind::OpenBrace) {
                    error_here("P0071", "an attribute cannot be given to a destructuring declaration");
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
