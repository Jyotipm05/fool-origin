//
// Created by jmbab on 17-11-2026.
//

/**
 * @file TypeCheckerOptional.cpp
 * @brief Pass 2 (part 4): optional types `T?` and `null`, and the flow analysis that narrows an optional
 *        variable to a plain `T` where the program has checked it.
 *
 * A variable of type `T?` may only be used as a `T` where the compiler can see that it holds a value:
 *
 *     Entity? a = find();
 *     if (a) { a.update(); }                  // narrowed in the `then` branch
 *     if (a == null) { return; }
 *     a.update();                             // narrowed for the rest of the block (early exit)
 *     while (a != null && a.alive) { ... }    // `&&` narrows its right operand, loops narrow their body
 *
 * Narrowing is per local variable and per scope; an assignment, or taking its address, forgets it.
 * Parameters are locals too. Fields, globals and call results are never narrowed: bind them to a local first.
 */

module;

#include <cstddef>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

module fool.sema;

namespace fool {

namespace {

std::string name_of(SymbolID id) { return std::string(StringInterner::get().resolve(id)); }

const IdentifierExpr* as_identifier(const ExprNode* expr) { return fast_cast<const IdentifierExpr*>(expr); }
bool is_null_literal(const ExprNode* expr) { return fast_cast<const NullLiteralExpr*>(expr) != nullptr; }

} // namespace

// ---------------------------------------------------------------------------------------------
// Narrowing bookkeeping
// ---------------------------------------------------------------------------------------------

void TypeCheckerPass2::collect_narrowing(const ExprNode* condition, bool when_true, std::vector<SymbolID>& out) {
    if (condition == nullptr) return;
    if (const auto* id = as_identifier(condition)) {
        // `if (a)` holds a value when true; nothing is known about `a` when it is false.
        const SymbolBinding* binding = lookup(id->m_identifier);
        if (when_true && binding != nullptr && binding->m_static_type.is_optional()) out.push_back(id->m_identifier);
        return;
    }
    if (const auto* unary = fast_cast<const UnaryExpr*>(condition)) {
        if (unary->m_op == TokenKind::Bang) collect_narrowing(unary->m_operand, !when_true, out);
        return;
    }
    const auto* binary = fast_cast<const BinaryExpr*>(condition);
    if (binary == nullptr) return;
    switch (binary->m_op) {
        case TokenKind::AmpAmp:
            if (when_true) {
                collect_narrowing(binary->m_lhs, true, out);
                collect_narrowing(binary->m_rhs, true, out);
            }
            return;
        case TokenKind::PipePipe:
            if (!when_true) {
                collect_narrowing(binary->m_lhs, false, out);
                collect_narrowing(binary->m_rhs, false, out);
            }
            return;
        case TokenKind::EqualEqual:
        case TokenKind::ExclaimEqual: {
            const ExprNode* subject = is_null_literal(binary->m_rhs) ? binary->m_lhs : is_null_literal(binary->m_lhs) ? binary->m_rhs : nullptr;
            const auto* id = as_identifier(subject);
            if (id == nullptr) return;
            const bool holds_value = (binary->m_op == TokenKind::ExclaimEqual) == when_true; // `a != null` true, `a == null` false
            const SymbolBinding* binding = lookup(id->m_identifier);
            // compared with null, so an optional also when its type is not known here (the result of a generic's method)
            if (holds_value && binding != nullptr && (binding->m_static_type.is_optional() || !binding->m_static_type.known())) out.push_back(id->m_identifier);
            return;
        }
        default: return;
    }
}

void TypeCheckerPass2::narrow(const std::vector<SymbolID>& names) {
    for (const SymbolID name : names) {
        SymbolBinding* binding = lookup(name);
        if (binding == nullptr || binding->m_narrowed) continue;
        binding->m_narrowed = true;
        m_narrow_log.push_back(name);
    }
}

void TypeCheckerPass2::unnarrow_to(size_t log_size) {
    while (m_narrow_log.size() > log_size) {
        if (SymbolBinding* binding = lookup(m_narrow_log.back())) binding->m_narrowed = false;
        m_narrow_log.pop_back();
    }
}

void TypeCheckerPass2::kill_narrowing(SymbolID name) {
    if (SymbolBinding* binding = lookup(name)) binding->m_narrowed = false;
}

std::string TypeCheckerPass2::escape_hint(const ExprNode* expr) {
    const auto* id = as_identifier(expr);
    const SymbolBinding* binding = id != nullptr ? lookup(id->m_identifier) : nullptr;
    if (binding == nullptr || !binding->m_escaped || binding->m_narrowed || !binding->m_static_type.is_optional()) return {};
    return " ('" + name_of(id->m_identifier) + "' escaped: its address was taken or a lambda captures it, so a call, an await or a write "
           "through a pointer may have set it back to null; check it again after that, or declare it '@unsafe_narrowed')";
}

void TypeCheckerPass2::forget_escaped_narrowing() {
    if (!m_any_escaped) return;   // the usual case: nothing of this function escaped, every call keeps its narrowings
    for (const SymbolID name : m_narrow_log) {   // every narrowing in force went through narrow()
        SymbolBinding* binding = lookup(name);
        if (binding != nullptr && binding->m_narrowed && binding->m_escaped && !binding->m_unsafe_narrowed) binding->m_narrowed = false;
    }
}

// A loop body may run any number of times, so a variable it assigns (or whose address it takes) is not known to
// hold a value at the top of the body even if it did before the loop. Walk the body and forget those.
void TypeCheckerPass2::kill_assigned_in(const ExprNode* expr) {
    if (expr == nullptr) return;
    if (const auto* binary = fast_cast<const BinaryExpr*>(expr)) {
        if (is_assignment_token(binary->m_op)) {
            if (const auto* id = as_identifier(binary->m_lhs)) kill_narrowing(id->m_identifier);
        }
        kill_assigned_in(binary->m_lhs);
        kill_assigned_in(binary->m_rhs);
    } else if (const auto* unary = fast_cast<const UnaryExpr*>(expr)) {
        if (unary->m_op == TokenKind::Ampersand) {
            if (const auto* id = as_identifier(unary->m_operand)) kill_narrowing(id->m_identifier);
        }
        kill_assigned_in(unary->m_operand);
    } else if (const auto* cast = fast_cast<const CastExpr*>(expr)) {
        kill_assigned_in(cast->m_operand);
    } else if (const auto* member = fast_cast<const MemberExpr*>(expr)) {
        kill_assigned_in(member->m_object);
    } else if (const auto* index = fast_cast<const IndexExpr*>(expr)) {
        kill_assigned_in(index->m_base);
        kill_assigned_in(index->m_index);
    } else if (const auto* call = fast_cast<const CallExpr*>(expr)) {
        kill_assigned_in(call->m_callee);
        for (const CallArg& arg : call->m_args) kill_assigned_in(arg.m_expr);
    } else if (const auto* intrinsic = fast_cast<const IntrinsicCallExpr*>(expr)) {
        for (const ExprNode* arg : intrinsic->m_args) kill_assigned_in(arg);
    } else if (const auto* literal = fast_cast<const StructLiteralExpr*>(expr)) {
        for (const FieldInit& field : literal->m_fields) kill_assigned_in(field.m_value);
        for (const ExprNode* value : literal->m_values) kill_assigned_in(value);
    } else if (const auto* match = fast_cast<const MatchExpr*>(expr)) {
        kill_assigned_in(match->m_subject);
        for (const MatchArm& arm : match->m_arms) kill_assigned_in(arm.m_value);
    }
}

void TypeCheckerPass2::kill_assigned_in(const StmtNode* stmt) {
    if (stmt == nullptr) return;
    if (const auto* ret = fast_cast<const ReturnStmt*>(stmt)) {
        kill_assigned_in(ret->m_value);
    } else if (const auto* expr_stmt = fast_cast<const ExprStmt*>(stmt)) {
        kill_assigned_in(expr_stmt->m_expr);
    } else if (const auto* decl_stmt = fast_cast<const DeclStmt*>(stmt)) {
        if (const auto* var = fast_cast<const VarDeclNode*>(decl_stmt->m_decl)) kill_assigned_in(var->m_initializer);
    } else if (const auto* block = fast_cast<const BlockStmt*>(stmt)) {
        for (const StmtNode* inner : block->m_statements) kill_assigned_in(inner);
    } else if (const auto* if_stmt = fast_cast<const IfStmt*>(stmt)) {
        kill_assigned_in(if_stmt->m_condition);
        kill_assigned_in(if_stmt->m_then);
        kill_assigned_in(if_stmt->m_else);
    } else if (const auto* match = fast_cast<const MatchStmt*>(stmt)) {
        kill_assigned_in(match->m_subject);
        for (const MatchArm& arm : match->m_arms) kill_assigned_in(arm.m_body);
    } else if (const auto* while_stmt = fast_cast<const WhileStmt*>(stmt)) {
        kill_assigned_in(while_stmt->m_condition);
        kill_assigned_in(while_stmt->m_body);
    } else if (const auto* for_stmt = fast_cast<const ForStmt*>(stmt)) {
        kill_assigned_in(for_stmt->m_init);
        kill_assigned_in(for_stmt->m_condition);
        kill_assigned_in(for_stmt->m_step);
        kill_assigned_in(for_stmt->m_body);
    } else if (const auto* conditional = fast_cast<const ConditionalStmt*>(stmt)) {
        for (const ConditionalBranch& branch : conditional->m_branches) {
            for (const StmtNode* inner : branch.m_body) kill_assigned_in(inner);
        }
    }
}

bool TypeCheckerPass2::stmt_always_exits(const StmtNode* stmt) const {
    if (stmt == nullptr) return false;
    if (fast_cast<const BreakStmt*>(stmt) != nullptr || fast_cast<const ContinueStmt*>(stmt) != nullptr) return true;
    if (stmt_always_returns(stmt)) return true;
    if (const auto* block = fast_cast<const BlockStmt*>(stmt)) {
        for (const StmtNode* inner : block->m_statements) {
            if (stmt_always_exits(inner)) return true;
        }
        return false;
    }
    if (const auto* if_stmt = fast_cast<const IfStmt*>(stmt)) {
        return if_stmt->m_else != nullptr && stmt_always_exits(if_stmt->m_then) && stmt_always_exits(if_stmt->m_else);
    }
    if (const auto* match = fast_cast<const MatchStmt*>(stmt)) {
        if (match->m_arms.empty()) return false;
        for (const MatchArm& arm : match->m_arms) {
            if (!stmt_always_exits(arm.m_body)) return false;
        }
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------------------------
// Use of an optional value
// ---------------------------------------------------------------------------------------------

void TypeCheckerPass2::require_non_null(const ExprNode* object, SourceSpan span) {
    if (object == nullptr) return;
    const StaticType type = infer_type(object);
    if (!type.is_optional()) return;
    if (const auto* id = as_identifier(object)) {
        m_diag.error(span, "T0075", "'" + name_of(id->m_identifier) + "' may be null: check it first with 'if (" + name_of(id->m_identifier) + ")'" + escape_hint(object));
    } else {
        m_diag.error(span, "T0075", "a value of type '" + describe(type) + "' may be null: store it in a variable and check it first with 'if (...)'");
    }
}

// ---------------------------------------------------------------------------------------------
// `c ? a : b` and `opt!`
// ---------------------------------------------------------------------------------------------

std::pair<StaticType, StaticType> TypeCheckerPass2::choice_sides(const IntrinsicCallExpr* pick, bool check) {
    std::pair<StaticType, StaticType> sides;
    for (const bool first : {true, false}) {
        // the first side runs where the condition is true, the second where it is false: `p != null ? p.size() : 0`
        std::vector<SymbolID> holds_value;
        collect_narrowing(pick->m_args[0], first, holds_value);
        const size_t mark = m_narrow_log.size();
        narrow(holds_value);
        const ExprNode* side = pick->m_args[first ? 1 : 2];
        if (check) check_expression(side);
        (first ? sides.first : sides.second) = infer_type(side);
        unnarrow_to(mark);
    }
    return sides;
}

StaticType TypeCheckerPass2::merge_choice(const StaticType& yes, const StaticType& no) {
    using Kind = StaticType::Kind;
    if (!yes.known() || !no.known()) return {};
    const bool yes_null = yes.m_kind == Kind::Null;
    const bool no_null = no.m_kind == Kind::Null;
    if (yes_null && no_null) return yes;
    if (yes_null || no_null) {
        const StaticType& value = yes_null ? no : yes;   // `c ? x : null` is an optional
        if (value.is_optional()) return value;
        StaticType optional;
        optional.m_kind = Kind::Optional;
        optional.m_pointee = std::make_shared<StaticType>(value);
        return optional;
    }
    if (yes.is_optional() != no.is_optional()) return yes.is_optional() ? yes : no;
    if (yes.m_literal != no.m_literal) return yes.m_literal ? no : yes;   // a typed side decides the type of a literal one
    if (yes.m_literal) return no.m_kind == Kind::Float ? no : yes;         // `c ? 1 : 2.5` is a float
    return yes;
}

void TypeCheckerPass2::check_choice(const IntrinsicCallExpr* pick) {
    using Kind = StaticType::Kind;
    const ExprNode* condition = pick->m_args[0];
    check_expression(condition);
    if (const StaticType test = infer_type(condition); test.known() && test.m_kind != Kind::Bool && !test.is_optional()) {
        m_diag.error(condition->m_span, "T0051", "the condition of '?:' is a 'bool' or an optional, found '" + describe(test) + "'" +
                                                 (test.m_kind == Kind::Int ? ": compare it, e.g. 'n != 0 ? a : b'" : ""));
    }
    const auto [yes, no] = choice_sides(pick, true);
    StaticType merged = merge_choice(yes, no);
    if (merged.m_kind == Kind::Void) {
        m_diag.error(pick->m_span, "T0051", "'?:' chooses a value, and its sides give none: write an 'if' statement");
    } else if (merged.known()) {
        for (const auto& [side, type] : {std::pair{pick->m_args[1], yes}, std::pair{pick->m_args[2], no}}) {
            if (!type.known() || type.m_kind == Kind::Null) continue;
            if (const std::string reason = conversion_error(merged, type); !reason.empty()) {
                m_diag.error(side->m_span, "T0051", "the two sides of '?:' give different types: " + reason);
                merged = {};   // reported once: where the value goes says nothing more
                break;
            }
        }
    }
    m_expr_types[pick] = merged;   // assign: an earlier query may have read the sides before they were checked
}

void TypeCheckerPass2::check_must_unwrap(const IntrinsicCallExpr* must) {
    const ExprNode* operand = must->m_args.front();
    check_expression(operand);
    const StaticType type = infer_type(operand);
    if (!type.known() || type.is_optional()) return;
    if (const auto* id = as_identifier(operand)) {
        // an optional the flow has already checked: `!` is allowed and costs nothing
        if (const SymbolBinding* binding = lookup(id->m_identifier); binding != nullptr && binding->m_static_type.is_optional()) return;
    }
    m_diag.error(must->m_span, "T0051", "'!' takes the value out of an optional, and '" + describe(type) + "' is not one");
}

void TypeCheckerPass2::check_contract(const IntrinsicCallExpr* contract) {
    const ExprNode* condition = contract->m_args.front();
    check_expression(condition);
    const StaticType type = infer_type(condition);
    if (!type.known() || type.m_kind == StaticType::Kind::Bool) return;
    const auto* message = fast_cast<const StringLiteralExpr*>(contract->m_args.back());
    const bool post = message != nullptr && message->m_value.starts_with("\"@post");
    m_diag.error(contract->m_span, "T0079", std::string("the condition of '") + (post ? "@post" : "@pre") + "' is a 'bool', found '" + describe(type) + "'");
}

} // namespace fool
