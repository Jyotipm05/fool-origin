//
// AST -> HIR lowering (split out of Lower.cpp).
//

/**
 * @file LowerStatements.cpp
 * @brief Lowerer: statements (blocks, `if`, loops, `match`, `return`, declarations).
 */

module;

#include <functional>
#include <cstdint>
#include <algorithm>
#include <deque>
#include <map>
#include <set>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

module fool.hir;

import fool.common;
import fool.lexer;
import fool.ast;
import fool.sema;
import :lowerer;   // the Lowerer is not exported: import its partition rather than rely on the primary interface

namespace fool::hir::lower_detail {

void Lowerer::lower_statements(const std::vector<StmtNode*>& stmts, std::vector<Stmt>& out) {
    for (const StmtNode* stmt : stmts) lower_statement(stmt, out);
}

void Lowerer::lower_scoped(const BlockStmt* block, std::vector<Stmt>& out) {
    if (block == nullptr) return;
    push_scope();
    lower_statements(block->m_statements, out);
    pop_scope();
}

Stmt Lowerer::make_stmt(StmtKind kind, SourceSpan span) {
    Stmt stmt;
    stmt.m_kind = kind;
    stmt.m_span = span;
    return stmt;
}

void Lowerer::lower_statement(const StmtNode* stmt, std::vector<Stmt>& out) {
    const bool plain = dynamic_cast<const ReturnStmt*>(stmt) != nullptr || dynamic_cast<const ExprStmt*>(stmt) != nullptr || dynamic_cast<const DeclStmt*>(stmt) != nullptr;
    const PreludeScope prelude(*this, plain ? &out : nullptr);
    if (const auto* ret = dynamic_cast<const ReturnStmt*>(stmt)) {
        if (m_ctor_self != NO_LOCAL && m_ctor_fn == m_fn) {   // `return;` in a constructor hands back the finished object
            out.push_back(return_self(stmt->m_span));
            return;
        }
        Stmt s = make_stmt(StmtKind::Return, stmt->m_span);
        if (ret->m_value != nullptr) {
            if (ty(m_fn->m_return).m_kind == TypeKind::Never) fail("'return' in a function that never returns", stmt->m_span);
            s.m_expr = coerce(lower_expr(ret->m_value, m_fn->m_return), m_fn->m_return, ret->m_value->m_span);
        }
        out.push_back(std::move(s));
    } else if (const auto* expr_stmt = dynamic_cast<const ExprStmt*>(stmt)) {
        lower_expression_statement(expr_stmt, out);
    } else if (const auto* decl_stmt = dynamic_cast<const DeclStmt*>(stmt)) {
        const auto* var = dynamic_cast<const VarDeclNode*>(decl_stmt->m_decl);
        if (var == nullptr) fail("declarations other than variables inside a function", stmt->m_span);
        Stmt s = make_stmt(StmtKind::Let, stmt->m_span);
        TypeId type = NO_TYPE;
        if (var->m_type != nullptr) {
            type = lower_type(var->m_type);
            if (var->m_initializer != nullptr) s.m_expr = coerce(lower_expr(var->m_initializer, type), type, var->m_initializer->m_span);
        } else {
            if (var->m_initializer == nullptr) fail("variable '" + name_of(var->m_name) + "' has neither a type nor an initializer", stmt->m_span);
            out.push_back(lower_inferred_let(var->m_name, var->m_initializer, var->m_kind == BindingKind::Mutable, stmt->m_span));
            return;
        }
        require_storable(type, stmt->m_span);
        s.m_local = declare(var->m_name, type, var->m_kind == BindingKind::Mutable, false);
        out.push_back(std::move(s));
    } else if (const auto* block = dynamic_cast<const BlockStmt*>(stmt)) {
        Stmt s = make_stmt(StmtKind::Block, stmt->m_span);
        lower_scoped(block, s.m_body);
        out.push_back(std::move(s));
    } else if (const auto* if_stmt = dynamic_cast<const IfStmt*>(stmt)) {
        out.push_back(lower_if(if_stmt));
    } else if (const auto* match_stmt = dynamic_cast<const MatchStmt*>(stmt)) {
        out.push_back(lower_match(match_stmt));
    } else if (const auto* while_stmt = dynamic_cast<const WhileStmt*>(stmt)) {
        Stmt s = make_stmt(StmtKind::While, stmt->m_span);
        s.m_expr = as_condition(lower_expr(while_stmt->m_condition, bool_type()), while_stmt->m_condition->m_span);
        lower_scoped(while_stmt->m_body, s.m_body);
        out.push_back(std::move(s));
    } else if (const auto* for_stmt = dynamic_cast<const ForStmt*>(stmt)) {
        lower_for(for_stmt, out);
    } else if (dynamic_cast<const BreakStmt*>(stmt) != nullptr) {
        out.push_back(make_stmt(StmtKind::Break, stmt->m_span));
    } else if (dynamic_cast<const ContinueStmt*>(stmt) != nullptr) {
        out.push_back(make_stmt(StmtKind::Continue, stmt->m_span));
    } else if (const auto* conditional = dynamic_cast<const ConditionalStmt*>(stmt)) {
        const bool on_types = std::ranges::any_of(conditional->m_branches, [](const ConditionalBranch& b) { return b.m_constraint != nullptr; });
        const ConditionalBranch* chosen = nullptr;
        if (on_types) {
            // `@if Hashable<T> { ... } @else { ... }`: decided for this instance (an `@elif` among them is folded here too)
            for (const ConditionalBranch& branch : conditional->m_branches) {
                std::string ignored;
                if (branch.m_constraint != nullptr) {
                    if (satisfies(branch.m_constraint, ignored)) { chosen = &branch; break; }
                } else if (branch.m_condition == nullptr) {
                    chosen = &branch;   // @else
                    break;
                } else {
                    std::optional<int64_t> value;
                    unevaluated({}, [&] { value = fold_constant(*lower_expr(branch.m_condition, bool_type())); });
                    if (!value.has_value()) fail("the condition of '@elif' is not a constant known at compile time", branch.m_condition->m_span);
                    if (*value != 0) {
                        chosen = &branch;
                        break;
                    }
                }
            }
        } else {
            chosen = m_checker->active_branch(conditional);
        }
        if (const ConditionalBranch* branch = chosen) {
            Stmt s = make_stmt(StmtKind::Block, stmt->m_span);
            push_scope();
            lower_statements(branch->m_body, s.m_body);
            pop_scope();
            out.push_back(std::move(s));
        }
    } else {
        fail("unsupported statement", stmt->m_span);
    }
}

Stmt Lowerer::lower_inferred_let(SymbolID name, const ExprNode* init, bool is_mutable, SourceSpan span) {
    Stmt s = make_stmt(StmtKind::Let, span);
    const auto next_id = static_cast<LocalId>(m_fn->m_locals.size());
    const bool literal = is_untyped(init) && dynamic_cast<const NullLiteralExpr*>(init) == nullptr;
    TypeId type = NO_TYPE;
    if (const auto retyped = m_retypes.find(next_id); literal && retyped != m_retypes.end()) {
        type = retyped->second;
        s.m_expr = coerce(lower_expr(init, type), type, span);
    } else {
        s.m_expr = lower_expr(init, NO_TYPE);
        type = s.m_expr->m_type;
    }
    require_storable(type, span);
    s.m_local = declare(name, type, is_mutable, false);
    if (literal) m_defaulted.insert(s.m_local);
    return s;
}

void Lowerer::require_storable(TypeId type, SourceSpan span) {
    const TypeKind kind = ty(type).m_kind;
    if (kind == TypeKind::Void || kind == TypeKind::Never) fail("a variable cannot hold a value of type '" + m_module.m_types.text(type) + "'", span);
}

void Lowerer::lower_for(const ForStmt* for_stmt, std::vector<Stmt>& out) {
    push_scope();
    Stmt loop = make_stmt(StmtKind::For, for_stmt->m_span);
    Stmt scope = make_stmt(StmtKind::Block, for_stmt->m_span);
    if (for_stmt->m_init != nullptr) lower_statement(for_stmt->m_init, scope.m_body);
    if (for_stmt->m_condition != nullptr) {
        loop.m_expr = as_condition(lower_expr(for_stmt->m_condition, bool_type()), for_stmt->m_condition->m_span);
    }
    lower_scoped(for_stmt->m_body, loop.m_body);
    if (for_stmt->m_step != nullptr) loop.m_step = lower_expr(for_stmt->m_step, NO_TYPE);
    pop_scope();
    if (for_stmt->m_init == nullptr) {
        out.push_back(std::move(loop));
    } else {
        scope.m_body.push_back(std::move(loop));
        out.push_back(std::move(scope));
    }
}

MatchCase Lowerer::lower_match_pattern(const MatchArm& arm, const EnumInfo& info) {
    MatchCase lowered;
    lowered.m_span = arm.m_span;
    push_scope();
    if (arm.m_wildcard) {
        lowered.m_wildcard = true;
        return lowered;
    }
    bool known = false;
    for (size_t i = 0; i < info.m_variants.size(); ++i) {
        if (info.m_variants[i].m_name == arm.m_path.back()) { lowered.m_variant = i; known = true; }
    }
    if (!known) fail("variant '" + name_of(arm.m_path.back()) + "' of '" + name_of(info.m_name) + "'", arm.m_span);
    const EnumVariantInfo& variant = info.m_variants[lowered.m_variant];
    if (arm.m_has_bindings && arm.m_bindings.size() == variant.m_payload.size()) {
        for (size_t i = 0; i < arm.m_bindings.size(); ++i) {
            lowered.m_bindings.push_back(arm.m_bindings[i].m_ignored ? NO_LOCAL
                                                                     : declare(arm.m_bindings[i].m_name, variant.m_payload[i], false, false));
        }
    }
    return lowered;
}

std::optional<Lowerer::ResultShape> Lowerer::result_shape(TypeId type) {
    const Type& named = ty(type);
    const EnumInfo* info = named.m_kind == TypeKind::Named ? m_module.find_enum(named.m_name) : nullptr;
    if (info == nullptr || info->m_variants.size() != 2) return std::nullopt;
    ResultShape shape;
    bool ok = false;
    bool err = false;
    for (size_t i = 0; i < 2; ++i) {
        const EnumVariantInfo& variant = info->m_variants[i];
        if (variant.m_payload.size() != 1) return std::nullopt;
        if (name_of(variant.m_name) == "Ok") {
            shape.m_ok = i;
            shape.m_ok_type = variant.m_payload[0];
            ok = true;
        } else if (name_of(variant.m_name) == "Err") {
            shape.m_err = i;
            shape.m_err_type = variant.m_payload[0];
            err = true;
        }
    }
    if (!ok || !err) return std::nullopt;
    return shape;
}

ExprPtr Lowerer::local_read(LocalId local, SourceSpan span) {
    ExprPtr out = node(ExprKind::Local, m_fn->m_locals[local].m_type, span);
    out->m_local = local;
    return out;
}

ExprPtr Lowerer::lower_try(const IntrinsicCallExpr* intrinsic) {
    const SourceSpan span = intrinsic->m_span;
    if (intrinsic->m_args.size() != 1) fail("'try' takes the value to unwrap: try f(x)", span);
    if (m_prelude == nullptr) {
        fail("'try' can only be used in a statement that is an expression, a declaration or a return, and not in a condition, a loop head, a match arm or the "
             "right side of '&&' / '||' (there it would not run exactly once): write 'var r = try f();' first", span);
    }
    std::vector<Stmt>& out = *m_prelude;
    ExprPtr inner = to_value(lower_expr(intrinsic->m_args[0], NO_TYPE));
    const std::optional<ResultShape> source = result_shape(inner->m_type);
    if (!source.has_value()) fail("'try' needs a value of type Result<T, E> (written T!E), found '" + m_module.m_types.text(inner->m_type) + "'", span);
    const std::optional<ResultShape> target = result_shape(m_fn->m_return);
    if (!target.has_value()) {
        fail("'try' returns the error to the caller, so the function must return a Result<T, E> (written T!E), not '" + m_module.m_types.text(m_fn->m_return) + "'", span);
    }
    const ResultShape from = *source;
    const ResultShape to = *target;
    const size_t number = m_try_count++;
    const TypeId result_type = inner->m_type;
    const LocalId holder = declare(StringInterner::get().intern("__try" + std::to_string(number)), result_type, false, false);
    {
        Stmt let = make_stmt(StmtKind::Let, span);
        let.m_local = holder;
        let.m_expr = std::move(inner);
        out.push_back(std::move(let));
    }
    const LocalId value = declare(StringInterner::get().intern("__try" + std::to_string(number) + "_value"), from.m_ok_type, true, false);
    {
        Stmt let = make_stmt(StmtKind::Let, span);
        let.m_local = value;
        out.push_back(std::move(let));
    }
    Stmt match = make_stmt(StmtKind::Match, span);
    match.m_expr = local_read(holder, span);
    {   // Ok(v) => value = v
        MatchCase arm;
        arm.m_span = span;
        arm.m_variant = from.m_ok;
        push_scope();
        const LocalId payload = declare(StringInterner::get().intern("__try" + std::to_string(number) + "_ok"), from.m_ok_type, false, false);
        arm.m_bindings.push_back(payload);
        Stmt assign = make_stmt(StmtKind::Expr, span);
        assign.m_expr = node(ExprKind::Assign, void_type(), span);
        assign.m_expr->m_operands.push_back(local_read(value, span));
        assign.m_expr->m_operands.push_back(local_read(payload, span));
        arm.m_body.push_back(std::move(assign));
        pop_scope();
        match.m_arms.push_back(std::move(arm));
    }
    {   // Err(e) => return Err(e converted)
        MatchCase arm;
        arm.m_span = span;
        arm.m_variant = from.m_err;
        push_scope();
        const SymbolID error_name = StringInterner::get().intern("__try" + std::to_string(number) + "_err");
        const LocalId payload = declare(error_name, from.m_err_type, false, false);
        arm.m_bindings.push_back(payload);
        ExprPtr error = local_read(payload, span);
        if (from.m_err_type != to.m_err_type) error = convert_error(std::move(error), error_name, to.m_err_type, span);
        ExprPtr failure = node(ExprKind::EnumLit, m_fn->m_return, span);
        failure->m_index = to.m_err;
        failure->m_text = name_of(ty(m_fn->m_return).m_name) + "::Err";
        failure->m_operands.push_back(std::move(error));
        Stmt ret = make_stmt(StmtKind::Return, span);
        ret.m_expr = std::move(failure);
        arm.m_body.push_back(std::move(ret));
        pop_scope();
        match.m_arms.push_back(std::move(arm));
    }
    out.push_back(std::move(match));
    return local_read(value, span);
}

ExprPtr Lowerer::convert_error(ExprPtr error, SymbolID name, TypeId target, SourceSpan span) {
    const SymbolID from = StringInterner::get().intern("from");
    const FunctionDeclNode* function = bound_function(target, from);
    if (function == nullptr || function->m_receiver.m_kind != ReceiverKind::None || function->m_params.size() != 1) {
        fail("'try' cannot turn an error of type '" + m_module.m_types.text(error->m_type) + "' into the function's '" + m_module.m_types.text(target) +
                 "': write 'impl From<" + m_module.m_types.text(error->m_type) + "> for " + m_module.m_types.text(target) + " { static fn from(error: " +
                 m_module.m_types.text(error->m_type) + ") -> " + m_module.m_types.text(target) + " { ... } }'",
             span);
    }
    const SymbolID alias = StringInterner::get().intern("__target" + std::to_string(m_try_count));
    auto path = std::make_unique<PathExpr>();
    path->m_segments = {alias, from};
    path->m_span = span;
    auto argument = std::make_unique<IdentifierExpr>(name);
    argument->m_span = span;
    auto call = std::make_unique<CallExpr>();
    call->m_callee = path.get();
    call->m_args.emplace_back(INVALID_SYMBOL_ID, argument.get());
    call->m_span = span;
    const CallExpr* call_ptr = call.get();
    m_synthetic.push_back(std::move(path));
    m_synthetic.push_back(std::move(argument));
    m_synthetic.push_back(std::move(call));
    m_subst[alias] = target;
    ExprPtr converted = lower_call(call_ptr, target);
    m_subst.erase(alias);
    if (converted->m_type != target) {
        fail("'" + m_module.m_types.text(target) + "::from' returns '" + m_module.m_types.text(converted->m_type) + "', not '" + m_module.m_types.text(target) + "'", span);
    }
    return converted;
}

bool Lowerer::needs_sequential_match(const std::vector<MatchArm>& arms) {
    return std::ranges::any_of(arms, [](const MatchArm& arm) { return !arm.m_alternatives.empty() || arm.m_binding != INVALID_SYMBOL_ID || arm.m_guard != nullptr ||
                                                std::ranges::any_of(arm.m_bindings, [](const MatchBinding& b) { return b.m_nested != nullptr; }); });
}

ExprPtr Lowerer::bool_value(bool value, SourceSpan span) {
    ExprPtr out = node(ExprKind::BoolLit, bool_type(), span);
    out->m_int = value ? 1 : 0;
    return out;
}

ExprPtr Lowerer::binary_of(TokenKind op, ExprPtr lhs, ExprPtr rhs, SourceSpan span) {
    ExprPtr out = node(ExprKind::Binary, bool_type(), span);
    out->m_op = op;
    out->m_operands.push_back(std::move(lhs));
    out->m_operands.push_back(std::move(rhs));
    return out;
}

LocalId Lowerer::lower_sequential_match(const ExprNode* subject_node, const std::vector<MatchArm>& arms, SourceSpan span, bool as_value, TypeId expected, std::vector<Stmt>& out) {
    ExprPtr subject = to_value(lower_expr(subject_node, NO_TYPE));
    const PreludeScope no_try(*this, nullptr);   // only some arms run: no `try` in a guard or an arm's value
    const TypeId subject_type = subject->m_type;
    const std::string tag = "__match" + std::to_string(m_try_count++);
    auto& interner = StringInterner::get();
    const LocalId held = declare(interner.intern(tag), subject_type, false, false);
    {
        Stmt let = make_stmt(StmtKind::Let, span);
        let.m_local = held;
        let.m_expr = std::move(subject);
        out.push_back(std::move(let));
    }
    const LocalId done = declare(interner.intern(tag + "_done"), bool_type(), true, false);
    {
        Stmt let = make_stmt(StmtKind::Let, span);
        let.m_local = done;
        let.m_expr = bool_value(false, span);
        out.push_back(std::move(let));
    }
    TypeId result_type = expected;
    LocalId result = NO_LOCAL;
    if (as_value) {
        result = declare(interner.intern(tag + "_value"), result_type, true, false);
        Stmt let = make_stmt(StmtKind::Let, span);
        let.m_local = result;
        out.push_back(std::move(let));
    }
    const Type& subject_shape = ty(subject_type);
    const EnumInfo* enum_info = subject_shape.m_kind == TypeKind::Named ? m_module.find_enum(subject_shape.m_name) : nullptr;
    const EnumInfo enum_copy = enum_info != nullptr ? *enum_info : EnumInfo{};   // a copy: lowering an arm may register more enums

    // `done = true;` then the arm's statements (or its value), all behind the guard when there is one
    const auto arm_run = [&](const MatchArm& arm, std::vector<Stmt>& body) {
        std::vector<Stmt> run;
        Stmt flag = make_stmt(StmtKind::Expr, arm.m_span);
        flag.m_expr = node(ExprKind::Assign, void_type(), arm.m_span);
        flag.m_expr->m_operands.push_back(local_read(done, arm.m_span));
        flag.m_expr->m_operands.push_back(bool_value(true, arm.m_span));
        run.push_back(std::move(flag));
        if (!as_value) {
            lower_scoped(arm.m_body, run);
        } else {
            ExprPtr value = lower_expr(arm.m_value, result_type);
            if (result_type == NO_TYPE) {
                result_type = value->m_type;
                m_fn->m_locals[result].m_type = result_type;
            }
            Stmt store = make_stmt(StmtKind::Expr, arm.m_span);
            store.m_expr = node(ExprKind::Assign, void_type(), arm.m_span);
            store.m_expr->m_operands.push_back(local_read(result, arm.m_span));
            store.m_expr->m_operands.push_back(coerce(std::move(value), result_type, arm.m_value->m_span));
            run.push_back(std::move(store));
        }
        if (arm.m_guard != nullptr) {
            Stmt guarded = make_stmt(StmtKind::If, arm.m_span);
            guarded.m_expr = as_condition(lower_expr(arm.m_guard, bool_type()), arm.m_guard->m_span);
            guarded.m_body = std::move(run);
            body.push_back(std::move(guarded));
        } else {
            for (Stmt& s : run) body.push_back(std::move(s));
        }
    };
    const auto not_done = [&](SourceSpan at) {
        ExprPtr flag = node(ExprKind::Unary, bool_type(), at);
        flag->m_op = TokenKind::Bang;
        flag->m_operands.push_back(local_read(done, at));
        return flag;
    };

    // `value == 1 || value >= 10 && value <= 20` for the values of a scalar pattern (null when it names none); `name` is the local's name
    const auto scalar_test = [&](const MatchArm& pattern, LocalId value, TypeId value_type, const std::string& name) -> ExprPtr {
        ExprPtr test;
        for (const MatchAlternative& alternative : pattern.m_alternatives) {
            ExprPtr one;
            const auto* text = dynamic_cast<const StringLiteralExpr*>(alternative.m_low);
            if (text != nullptr) {
                // `held.equals("text")`, written as the call it is
                auto receiver = std::make_unique<IdentifierExpr>(interner.intern(name));
                receiver->m_span = alternative.m_low->m_span;
                auto member = std::make_unique<MemberExpr>(receiver.get(), interner.intern("equals"));
                member->m_span = alternative.m_low->m_span;
                auto call = std::make_unique<CallExpr>();
                call->m_callee = member.get();
                call->m_args.emplace_back(INVALID_SYMBOL_ID, alternative.m_low);
                call->m_span = alternative.m_low->m_span;
                const CallExpr* call_ptr = call.get();
                m_synthetic.push_back(std::move(receiver));
                m_synthetic.push_back(std::move(member));
                m_synthetic.push_back(std::move(call));
                one = as_condition(lower_call(call_ptr, bool_type()), alternative.m_low->m_span);
            } else if (alternative.m_high == nullptr) {
                one = binary_of(TokenKind::EqualEqual, local_read(value, pattern.m_span), lower_expr(alternative.m_low, value_type), alternative.m_low->m_span);
            } else {
                ExprPtr low = binary_of(TokenKind::GreaterEqual, local_read(value, pattern.m_span), lower_expr(alternative.m_low, value_type), alternative.m_low->m_span);
                ExprPtr high = binary_of(alternative.m_inclusive ? TokenKind::LessEqual : TokenKind::Less, local_read(value, pattern.m_span),
                                         lower_expr(alternative.m_high, value_type), alternative.m_high->m_span);
                one = binary_of(TokenKind::AmpAmp, std::move(low), std::move(high), alternative.m_low->m_span);
            }
            test = test == nullptr ? std::move(one) : binary_of(TokenKind::PipePipe, std::move(test), std::move(one), pattern.m_span);
        }
        return test;
    };

    // The pattern `pattern` tested against the local `value` (an enum: a one-arm match that binds the payload, the patterns inside it
    // tested in turn; numbers and the like: an `if`); `inner` adds the statements that run when everything matched, with the names in scope.
    std::function<void(const MatchArm&, LocalId, TypeId, const std::string&, const std::function<void(std::vector<Stmt>&)>&, std::vector<Stmt>&)> match_pattern;
    match_pattern = [&](const MatchArm& pattern, LocalId value, TypeId value_type, const std::string& name,
                        const std::function<void(std::vector<Stmt>&)>& inner, std::vector<Stmt>& into) {
        if (m_drops.kind_of(value_type) != DropKind::None) {
            fail("a guard (`if`) or a pattern inside a pattern on an enum that owns a value needing a drop is not supported yet: the arm would own the payload "
                 "before the test has decided; test the condition inside the arm instead", pattern.m_span);
        }
        if (pattern.m_path.empty()) {
            Stmt gate = make_stmt(StmtKind::If, pattern.m_span);
            gate.m_expr = scalar_test(pattern, value, value_type, name);
            if (gate.m_expr == nullptr) { inner(into); return; }
            inner(gate.m_body);
            into.push_back(std::move(gate));
            return;
        }
        const Type& shape = ty(value_type);
        const EnumInfo* found = shape.m_kind == TypeKind::Named ? m_module.find_enum(shape.m_name) : nullptr;
        if (found == nullptr) fail("a match on '" + m_module.m_types.text(value_type) + "' (only enum values, numbers, characters, booleans and strings can be matched)", pattern.m_span);
        const EnumInfo info = *found;
        MatchCase lowered;
        lowered.m_span = pattern.m_span;
        push_scope();
        bool known = false;
        for (size_t i = 0; i < info.m_variants.size(); ++i) {
            if (info.m_variants[i].m_name == pattern.m_path.back()) { lowered.m_variant = i; known = true; }
        }
        if (!known) fail("variant '" + name_of(pattern.m_path.back()) + "' of '" + name_of(info.m_name) + "'", pattern.m_span);
        const EnumVariantInfo& variant = info.m_variants[lowered.m_variant];
        struct Inside { LocalId m_local; const MatchArm* m_pattern; TypeId m_type; std::string m_name; };
        std::vector<Inside> inside;
        if (pattern.m_has_bindings && pattern.m_bindings.size() == variant.m_payload.size()) {
            for (size_t i = 0; i < pattern.m_bindings.size(); ++i) {
                const MatchBinding& binding = pattern.m_bindings[i];
                if (binding.m_nested != nullptr) {
                    const std::string hidden = "__inner" + std::to_string(m_try_count++);
                    const LocalId temp = declare(interner.intern(hidden), variant.m_payload[i], false, false);
                    lowered.m_bindings.push_back(temp);
                    inside.push_back({temp, binding.m_nested, variant.m_payload[i], hidden});
                } else {
                    lowered.m_bindings.push_back(binding.m_ignored ? NO_LOCAL : declare(binding.m_name, variant.m_payload[i], false, false));
                }
            }
        }
        const std::function<void(size_t, std::vector<Stmt>&)> step = [&](size_t k, std::vector<Stmt>& body) {
            if (k == inside.size()) { inner(body); return; }
            match_pattern(*inside[k].m_pattern, inside[k].m_local, inside[k].m_type, inside[k].m_name,
                          [&](std::vector<Stmt>& deeper) { step(k + 1, deeper); }, body);
        };
        step(0, lowered.m_body);
        pop_scope();
        Stmt one = make_stmt(StmtKind::Match, pattern.m_span);
        one.m_expr = local_read(value, pattern.m_span);
        one.m_arms.push_back(std::move(lowered));
        MatchCase rest;
        rest.m_wildcard = true;
        rest.m_span = pattern.m_span;
        one.m_arms.push_back(std::move(rest));
        into.push_back(std::move(one));
    };

    for (const MatchArm& arm : arms) {
        const bool by_value = arm.m_wildcard || arm.m_binding != INVALID_SYMBOL_ID || !arm.m_alternatives.empty();
        Stmt gate = make_stmt(StmtKind::If, arm.m_span);
        if (!by_value) {
            // an enum arm with a guard or a pattern inside it
            if (enum_info == nullptr) fail("a match on '" + m_module.m_types.text(subject_type) + "' (only enum values, numbers, characters, booleans and strings can be matched)", subject_node->m_span);
            gate.m_expr = not_done(arm.m_span);
            match_pattern(arm, held, subject_type, tag, [&](std::vector<Stmt>& body) { arm_run(arm, body); }, gate.m_body);
            out.push_back(std::move(gate));
            continue;
        }
        push_scope();
        ExprPtr test = scalar_test(arm, held, subject_type, tag);
        if (arm.m_binding != INVALID_SYMBOL_ID) {
            const LocalId name = declare(arm.m_binding, subject_type, false, false);
            Stmt let = make_stmt(StmtKind::Let, arm.m_span);
            let.m_local = name;
            let.m_expr = local_read(held, arm.m_span);
            gate.m_body.push_back(std::move(let));
        }
        arm_run(arm, gate.m_body);
        pop_scope();
        gate.m_expr = test == nullptr ? not_done(arm.m_span) : binary_of(TokenKind::AmpAmp, not_done(arm.m_span), std::move(test), arm.m_span);
        out.push_back(std::move(gate));
    }
    return result;
}

ExprPtr Lowerer::lower_match_expr(const MatchExpr* match, TypeId expected) {
    if (needs_sequential_match(match->m_arms)) {
        if (m_prelude == nullptr) {
            fail("a 'match' on values or with guards can only be used in a statement that is an expression, a declaration or a return, and not in a condition, "
                 "a loop head, a match arm or the right side of '&&' / '||': write 'var r = match ...;' first", match->m_span);
        }
        std::vector<Stmt>& out = *m_prelude;
        const LocalId result = lower_sequential_match(match->m_subject, match->m_arms, match->m_span, true, expected, out);
        return local_read(result, match->m_span);
    }
    ExprPtr subject = lower_expr(match->m_subject, NO_TYPE);
    const Type& subject_type = ty(subject->m_type);
    const EnumInfo* found = subject_type.m_kind == TypeKind::Named ? m_module.find_enum(subject_type.m_name) : nullptr;
    if (found == nullptr) fail("a match on '" + m_module.m_types.text(subject->m_type) + "' (only non-generic enum values can be matched)", match->m_subject->m_span);
    const EnumInfo info = *found;   // a copy: lowering an arm may register more enums
    TypeId result = expected;
    if (m_prelude != nullptr && m_drops.kind_of(subject->m_type) != DropKind::None) {
        // An enum that owns a value needing a drop is taken apart by a match statement (its arms own the payloads and drop them),
        // so the value form is written as one: each arm stores its value into a local that the match then stands for.
        std::vector<Stmt>& out = *m_prelude;
        const LocalId slot = declare(StringInterner::get().intern("__match" + std::to_string(m_try_count++) + "_value"), result, true, false);
        {
            Stmt let = make_stmt(StmtKind::Let, match->m_span);
            let.m_local = slot;
            out.push_back(std::move(let));
        }
        Stmt taken = make_stmt(StmtKind::Match, match->m_span);
        taken.m_expr = std::move(subject);
        const PreludeScope no_try_inside(*this, nullptr);
        for (const MatchArm& arm : match->m_arms) {
            MatchCase lowered = lower_match_pattern(arm, info);
            ExprPtr value = lower_expr(arm.m_value, result);
            if (result == NO_TYPE) {
                result = value->m_type;
                m_fn->m_locals[slot].m_type = result;
            }
            Stmt store = make_stmt(StmtKind::Expr, arm.m_span);
            store.m_expr = node(ExprKind::Assign, void_type(), arm.m_span);
            store.m_expr->m_operands.push_back(local_read(slot, arm.m_span));
            store.m_expr->m_operands.push_back(coerce(std::move(value), result, arm.m_value->m_span));
            lowered.m_body.push_back(std::move(store));
            pop_scope();
            taken.m_arms.push_back(std::move(lowered));
        }
        out.push_back(std::move(taken));
        return local_read(slot, match->m_span);
    }
    std::vector<MatchCase> arms;
    const PreludeScope no_try(*this, nullptr);   // only one arm runs: no `try` inside
    for (const MatchArm& arm : match->m_arms) {
        MatchCase lowered = lower_match_pattern(arm, info);
        ExprPtr value = lower_expr(arm.m_value, result);
        if (result == NO_TYPE) result = value->m_type;
        lowered.m_value = coerce(std::move(value), result, arm.m_value->m_span);
        pop_scope();
        arms.push_back(std::move(lowered));
    }
    ExprPtr out = node(ExprKind::Match, result, match->m_span);
    out->m_operands.push_back(std::move(subject));
    out->m_arms = std::move(arms);
    return out;
}

Stmt Lowerer::lower_match(const MatchStmt* match_stmt) {
    if (needs_sequential_match(match_stmt->m_arms)) {
        Stmt block = make_stmt(StmtKind::Block, match_stmt->m_span);
        push_scope();
        (void)lower_sequential_match(match_stmt->m_subject, match_stmt->m_arms, match_stmt->m_span, false, NO_TYPE, block.m_body);
        pop_scope();
        return block;
    }
    Stmt s = make_stmt(StmtKind::Match, match_stmt->m_span);
    s.m_expr = lower_expr(match_stmt->m_subject, NO_TYPE);
    const Type& subject = ty(s.m_expr->m_type);
    const EnumInfo* found = subject.m_kind == TypeKind::Named ? m_module.find_enum(subject.m_name) : nullptr;
    if (found == nullptr) fail("a match on '" + m_module.m_types.text(s.m_expr->m_type) + "' (only non-generic enum values can be matched)", match_stmt->m_subject->m_span);
    const EnumInfo info = *found;   // a copy: lowering an arm may register more enums
    for (const MatchArm& arm : match_stmt->m_arms) {
        MatchCase lowered = lower_match_pattern(arm, info);   // opens the scope of the payload names
        lower_scoped(arm.m_body, lowered.m_body);
        pop_scope();
        s.m_arms.push_back(std::move(lowered));
    }
    return s;
}

Stmt Lowerer::lower_if(const IfStmt* if_stmt) {
    Stmt s = make_stmt(StmtKind::If, if_stmt->m_span);
    s.m_expr = as_condition(lower_expr(if_stmt->m_condition, bool_type()), if_stmt->m_condition->m_span);
    lower_scoped(if_stmt->m_then, s.m_body);
    if (const auto* chained = dynamic_cast<const IfStmt*>(if_stmt->m_else)) {
        s.m_else.push_back(lower_if(chained));
    } else if (const auto* block = dynamic_cast<const BlockStmt*>(if_stmt->m_else)) {
        lower_scoped(block, s.m_else);
    }
    return s;
}

void Lowerer::lower_expression_statement(const ExprStmt* expr_stmt, std::vector<Stmt>& out) {
    Stmt s = make_stmt(StmtKind::Expr, expr_stmt->m_span);
    s.m_expr = lower_expr(expr_stmt->m_expr, NO_TYPE);
    out.push_back(std::move(s));
}

} // namespace fool::hir::lower_detail
