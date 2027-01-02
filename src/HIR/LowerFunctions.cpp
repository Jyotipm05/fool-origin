//
// AST -> HIR lowering (split out of Lower.cpp).
//

/**
 * @file LowerFunctions.cpp
 * @brief Lowerer: locals, node construction, conversions, functions, lambdas and global initializers.
 */

module;

#include <functional>
#include <charconv>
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

LocalId Lowerer::declare(SymbolID name, TypeId type, bool is_mutable, bool is_param) {
    Local local;
    local.m_name = name;
    local.m_type = type;
    local.m_mutable = is_mutable;
    local.m_is_param = is_param;
    m_fn->m_locals.push_back(local);
    const auto id = static_cast<LocalId>(m_fn->m_locals.size() - 1);
    m_scopes.back().emplace_back(name, id);
    return id;
}

std::optional<LocalId> Lowerer::find_local(SymbolID name) const {
    if (m_isolated) return std::nullopt;
    for (const auto& scope : m_scopes | std::views::reverse) {
        for (const auto& [local_name, id] : scope | std::views::reverse) {
            if (local_name == name) return id;
        }
    }
    return std::nullopt;
}

ExprPtr Lowerer::node(ExprKind kind, TypeId type, SourceSpan span) {
    auto expr = std::make_unique<Expr>();
    expr->m_kind = kind;
    expr->m_type = type;
    expr->m_span = span;
    return expr;
}

ExprPtr Lowerer::wrap_one(ExprKind kind, TypeId type, ExprPtr operand) {
    const SourceSpan span = operand->m_span;
    ExprPtr expr = node(kind, type, span);
    expr->m_operands.push_back(std::move(operand));
    return expr;
}

bool Lowerer::convertible(TypeId from, TypeId to) const {
    if (from == to) return true;
    const Type& f = ty(from);
    const Type& t = ty(to);
    if (f.m_kind == TypeKind::Never) return true;
    if (f.m_kind == TypeKind::Int && t.m_kind == TypeKind::Int) {
        if (f.m_bits == t.m_bits && f.m_signed == t.m_signed) return true;   // usize <-> u64 on this target
        if (t.m_bits <= f.m_bits) return false;
        return f.m_signed == t.m_signed || (!f.m_signed && t.m_signed);
    }
    if (f.m_kind == TypeKind::Float && t.m_kind == TypeKind::Float) return f.m_bits <= t.m_bits;
    if ((f.m_kind == TypeKind::Pointer || f.m_kind == TypeKind::Reference) &&
        (t.m_kind == TypeKind::Pointer || t.m_kind == TypeKind::Reference)) {
        return (f.m_inner == t.m_inner || const_cast<Lowerer*>(this)->derives_from(f.m_inner, t.m_inner)) && (t.m_const || !f.m_const);   // `&Dog` where `&Animal` is expected
    }
    if (t.m_kind == TypeKind::Optional && f.m_kind != TypeKind::Optional) return convertible(from, t.m_inner);
    if (f.m_kind == TypeKind::Optional && t.m_kind != TypeKind::Optional) return convertible(f.m_inner, to);
    return false;
}

void Lowerer::maybe_retype(const Expr& value, TypeId target) const {
    if (const auto counter = value.m_kind == ExprKind::Local ? m_counters.find(value.m_local) : m_counters.end(); counter != m_counters.end()) {
        const LocalId from = counter->second;
        if (m_defaulted.contains(from) && !m_retypes.contains(from) && ty(target).m_kind == TypeKind::Int && value.m_type != target) throw RetypeLocal{from, target};
        return;
    }
    if (value.m_kind != ExprKind::Local || !m_defaulted.contains(value.m_local) || m_retypes.contains(value.m_local)) return;
    const TypeKind from_kind = ty(value.m_type).m_kind;
    const TypeKind to_kind = ty(target).m_kind;
    const auto numeric = [](TypeKind kind) { return kind == TypeKind::Int || kind == TypeKind::Float; };
    if (numeric(from_kind) && numeric(to_kind) && value.m_type != target) throw RetypeLocal{value.m_local, target};
}

ExprPtr Lowerer::coerce(ExprPtr value, TypeId to, SourceSpan span) {
    if (value->m_type == to) return value;
    if (value->m_kind == ExprKind::FuncRef && ty(to).m_kind == TypeKind::Optional) {
        // `(@extern("C") fn(...))?`: the named function as the C pointer, then wrapped
        const TypeId inner = ty(to).m_inner;
        if (ty(inner).m_kind == TypeKind::Function && ty(inner).m_const) return wrap_one(ExprKind::Wrap, to, coerce(std::move(value), inner, span));
    }
    if (value->m_kind == ExprKind::FuncRef && ty(to).m_kind == TypeKind::Function && ty(to).m_const) {
        // a named function as a C function pointer (`@extern("C") fn(...)`): its own address, with no environment
        Type plain = ty(to);
        plain.m_const = false;
        if (intern(std::move(plain)) != value->m_type) {
            fail("L0044", "cannot convert '" + m_module.m_types.text(value->m_type) + "' to '" + m_module.m_types.text(to) + "': the parameters or the result differ", span);
        }
        value->m_type = to;
        return value;
    }
    if (value->m_kind == ExprKind::AddrOf && !convertible(value->m_type, to)) {
        // `&opt` where a `&T` is wanted: the checker narrowed `opt` to a value, so this is the address of the value inside the
        // optional (the optional itself, not a copy, is what the callee changes)
        const Type& f = ty(value->m_type);
        const TypeId wanted = ty(to).m_kind == TypeKind::Optional ? ty(to).m_inner : to;   // `*T?` is a nullable pointer
        const Type& t = ty(wanted);
        const bool views = (f.m_kind == TypeKind::Pointer || f.m_kind == TypeKind::Reference) &&
                           (t.m_kind == TypeKind::Pointer || t.m_kind == TypeKind::Reference);
        if (views && ty(f.m_inner).m_kind == TypeKind::Optional) {
            const TypeId inner = ty(f.m_inner).m_inner;
            Type view = f;
            view.m_inner = inner;
            const TypeId view_type = intern(std::move(view));
            if (convertible(view_type, wanted)) {
                ExprPtr place = std::move(value->m_operands[0]);
                value->m_operands[0] = wrap_one(ExprKind::Unwrap, inner, std::move(place));
                value->m_type = view_type;
                return coerce(std::move(value), to, span);
            }
        }
    }
    if (!convertible(value->m_type, to)) {
        if (ExprPtr converted = convert_from(value, to, span)) return converted;
        maybe_retype(*value, to);
        fail("L0044", "cannot convert '" + m_module.m_types.text(value->m_type) + "' to '" + m_module.m_types.text(to) + "'", span);
    }
    const Type& f = ty(value->m_type);
    const Type& t = ty(to);
    if (t.m_kind == TypeKind::Optional && f.m_kind != TypeKind::Optional) {
        return wrap_one(ExprKind::Wrap, to, coerce(std::move(value), t.m_inner, span));
    }
    if (f.m_kind == TypeKind::Optional && t.m_kind != TypeKind::Optional) {
        // The checker only lets a `T?` stand for a `T` where flow analysis proved it holds a value.
        return coerce(wrap_one(ExprKind::Unwrap, f.m_inner, std::move(value)), to, span);
    }
    return wrap_one(ExprKind::Convert, to, std::move(value));
}

ExprPtr Lowerer::as_condition(ExprPtr value, SourceSpan span) {
    if (ty(value->m_type).m_kind == TypeKind::Reference && ty(ty(value->m_type).m_inner).m_kind == TypeKind::Optional) {
        const TypeId inner = ty(value->m_type).m_inner;   // `if (opt)` with `opt: &(T?)`: the optional it names
        value = wrap_one(ExprKind::Deref, inner, std::move(value));
    }
    if (ty(value->m_type).m_kind == TypeKind::Optional) {
        ExprPtr null = node(ExprKind::NullLit, value->m_type, span);
        ExprPtr test = node(ExprKind::Binary, bool_type(), span);
        test->m_op = TokenKind::ExclaimEqual;
        test->m_operands.push_back(std::move(value));
        test->m_operands.push_back(std::move(null));
        return test;
    }
    return coerce(std::move(value), bool_type(), span);
}

ExprPtr Lowerer::to_value(ExprPtr value) {
    while (true) {
        const Type& type = ty(value->m_type);
        if (type.m_kind == TypeKind::Optional) {
            const TypeId inner = type.m_inner;
            value = wrap_one(ExprKind::Unwrap, inner, std::move(value));
        } else if (type.m_kind == TypeKind::Pointer || type.m_kind == TypeKind::Reference) {
            const TypeId inner = type.m_inner;
            value = wrap_one(ExprKind::Deref, inner, std::move(value));
        } else {
            return value;
        }
    }
}

void Lowerer::unify(ExprPtr& lhs, ExprPtr& rhs, bool equality, SourceSpan span) {
    if (lhs->m_type == rhs->m_type) return;
    const bool lhs_optional = ty(lhs->m_type).m_kind == TypeKind::Optional;
    const bool rhs_optional = ty(rhs->m_type).m_kind == TypeKind::Optional;
    if (equality && lhs_optional != rhs_optional) {
        // `a == 5` compares optionals: the plain side is wrapped.
        if (lhs_optional) rhs = coerce(std::move(rhs), lhs->m_type, span);
        else lhs = coerce(std::move(lhs), rhs->m_type, span);
        return;
    }
    if (convertible(rhs->m_type, lhs->m_type)) {
        rhs = coerce(std::move(rhs), lhs->m_type, span);
    } else if (convertible(lhs->m_type, rhs->m_type)) {
        lhs = coerce(std::move(lhs), rhs->m_type, span);
    } else {
        maybe_retype(*lhs, rhs->m_type);
        maybe_retype(*rhs, lhs->m_type);
        fail("L0045", "operands of type '" + m_module.m_types.text(lhs->m_type) + "' and '" + m_module.m_types.text(rhs->m_type) +
                 "' have no common type",
             span);
    }
}

void Lowerer::add_function(const FunctionDeclNode* decl, const ClassDeclNode* owner) {
    const bool generic = !decl->m_type_params.empty() || (owner != nullptr && !owner->m_type_params.empty());
    if (generic) add_template(decl, owner);
    else lower_function(decl, owner, nullptr);
}

void Lowerer::add_template(const FunctionDeclNode* decl, const ClassDeclNode* owner) {
    const SymbolID owner_name = decl->m_owner != INVALID_SYMBOL_ID ? decl->m_owner : (owner != nullptr ? owner->m_name : INVALID_SYMBOL_ID);
    std::string name;
    if (owner_name != INVALID_SYMBOL_ID) {
        name = name_of(owner_name);
        if (owner != nullptr && !owner->m_type_params.empty()) {
            name += "<";
            if (!decl->m_owner_args.empty()) {
                name += join(decl->m_owner_args, ", ", [](const GenericArg& generic) {
                    const TypeNode* arg = generic.m_type;
                    return arg != nullptr && !arg->m_path.empty() ? name_of(arg->m_path.back()) : std::string("?");
                });
            } else {
                name += join(owner->m_type_params, ", ", [](const GenericParam& param) { return name_of(param.m_name); });
            }
            name += ">";
        }
        name += "::";
    } else {
        name = decl->m_namespace == INVALID_SYMBOL_ID ? std::string() : name_of(decl->m_namespace) + "::";
    }
    name += name_of(decl->m_name);
    if (!decl->m_type_params.empty()) {
        name += "<";
        name += join(decl->m_type_params, ", ", [](const GenericParam& param) { return name_of(param.m_name); });
        name += ">";
    }
    Function fn;
    fn.m_name = std::move(name);
    fn.m_decl = decl;
    fn.m_is_template = true;
    fn.m_reason_span = decl->m_span;
    m_module.m_functions.push_back(std::move(fn));
}

std::string Lowerer::canonical_name(const FunctionDeclNode* decl, const ClassDeclNode* owner) {
    const SymbolID owner_name = decl->m_owner != INVALID_SYMBOL_ID ? decl->m_owner : (owner != nullptr ? owner->m_name : INVALID_SYMBOL_ID);
    if (owner_name != INVALID_SYMBOL_ID) return name_of(owner_name) + "::" + name_of(decl->m_name);
    if (decl->m_namespace != INVALID_SYMBOL_ID) return name_of(decl->m_namespace) + "::" + name_of(decl->m_name);
    return name_of(decl->m_name);
}

namespace {
/// `@inline` on one declaration: 1 a hint, 2 `always`, 3 `never`, 0 none
uint8_t inline_kind(const FunctionDeclNode* fn) {
    for (const AttributeNode& attribute : fn->m_attributes) {
        if (StringInterner::get().resolve(attribute.m_name) != "inline") continue;
        if (attribute.m_args.empty()) return 1;
        return attribute.m_args.front().m_value == "never" ? 3 : 2;
    }
    return 0;
}
} // namespace

/// The `@noalias` parameters of `decl` and their extents (the parser checked where it is written; a declaration's reach the definition).
void Lowerer::record_noalias(const FunctionDeclNode* decl) {
    if (m_fn->m_param_count < decl->m_params.size()) return;
    const size_t first = m_fn->m_param_count - decl->m_params.size();   // 1 when a receiver comes first
    if (first > 0 && decl->m_receiver.m_noalias) m_fn->m_noalias.push_back({0, SIZE_MAX, 1});
    for (size_t i = 0; i < decl->m_params.size(); ++i) {
        const ParameterDecl& param = decl->m_params[i];
        if (!param.m_noalias) continue;
        const TypeKind view = ty(m_fn->m_locals[first + i].m_type).m_kind;
        if (view != TypeKind::Pointer && view != TypeKind::Reference) fail("L0109", "'@noalias' goes on a pointer or reference parameter", param.m_span);
        NoAliasParam entry{first + i, SIZE_MAX, 1};
        if (param.m_noalias_count != INVALID_SYMBOL_ID) {
            const std::string_view text = StringInterner::get().resolve(param.m_noalias_count);
            const auto named = std::ranges::find(decl->m_params, param.m_noalias_count, &ParameterDecl::m_name);
            if (named != decl->m_params.end()) {
                entry.m_count_param = first + static_cast<size_t>(named - decl->m_params.begin());
                const Type& counted = ty(m_fn->m_locals[entry.m_count_param].m_type);
                if (counted.m_kind != TypeKind::Int || counted.m_bits > 64) fail("L0109", "the count of '@noalias' is an integer of at most 64 bits", param.m_span);
            } else std::from_chars(text.data(), text.data() + text.size(), entry.m_count);
        }
        m_fn->m_noalias.push_back(entry);
    }
}

void Lowerer::lower_function(const FunctionDeclNode* decl, const ClassDeclNode* owner, const Instantiation* instantiation) {
    Function fn;
    const SymbolID owner_name = decl->m_owner != INVALID_SYMBOL_ID ? decl->m_owner : (owner != nullptr ? owner->m_name : INVALID_SYMBOL_ID);
    fn.m_name = instantiation != nullptr ? instantiation->m_name : canonical_name(decl, owner);
    fn.m_decl = decl;
    // `@inline` is written on the declaration in the class (`.fo`); the body (`.fl`) is a separate node
    fn.m_inline = inline_kind(decl);
    if (fn.m_inline == 0 && owner != nullptr) {
        for (const FunctionDeclNode* declared : owner->m_methods) {
            if (declared != decl && declared->m_name == decl->m_name && declared->m_params.size() == decl->m_params.size()) fn.m_inline = inline_kind(declared);
        }
    }
    fn.m_is_instance = instantiation != nullptr;
    // An async fn lowered for another module's caller (or a generic one) is a private copy: its frame layout comes from this module's
    // lowering, so its builder, poll and drop must never mix with another object's copy, as linkonce_odr per symbol could do.
    fn.m_is_private_copy = instantiation != nullptr && decl->m_is_async;
    fn.m_reason_span = decl->m_span;
    m_module.m_functions.push_back(std::move(fn));
    m_fn = &m_module.m_functions.back();
    {
        const ContextScope context(*this, instantiation != nullptr ? decl : nullptr);   // an instance of another module's generic
        m_retypes.clear();
        lower_attempts(instantiation != nullptr ? instantiation->m_bindings : Bindings{},
                       [&] {
                           lower_body(decl, owner, owner_name, instantiation);
                           m_fn->m_noalias.clear();   // an attempt may run again
                           record_noalias(decl);
                       });
        if (m_fn->m_lowered) run_drops();
    }
    m_fn = nullptr;
    // The lambdas written in the function (and in those lambdas) are functions of their own, lowered now.
    for (size_t i = 0; i < m_pending.size(); ++i) lower_pending_lambda(m_pending[i]);
    m_pending.clear();
}

void Lowerer::lower_global_initializers(const std::vector<const VarDeclNode*>& own) {
    std::vector<const VarDeclNode*> runtime;
    for (const VarDeclNode* decl : own) {
        const GlobalInfo* info = m_module.find_global(global_key(decl));
        if (info != nullptr && info->m_runtime_init && info->m_problem.empty() && decl->m_initializer != nullptr) runtime.push_back(decl);
    }
    if (runtime.empty()) return;
    Function fn;
    fn.m_name = GLOBAL_INIT_FUNCTION;
    fn.m_reason_span = runtime.front()->m_span;
    m_module.m_functions.push_back(std::move(fn));
    m_fn = &m_module.m_functions.back();
    m_retypes.clear();
    m_pack.reset();
    lower_attempts(Bindings{}, [&] {
        m_fn->m_return = void_type();
        push_scope();
        for (const VarDeclNode* decl : runtime) {
            const GlobalInfo* info = m_module.find_global(global_key(decl));
            ExprPtr place = node(ExprKind::Global, info->m_type, decl->m_span);
            place->m_name = info->m_name;
            ExprPtr value = lower_expr(decl->m_initializer, info->m_type);
            ExprPtr assign = node(ExprKind::Assign, void_type(), decl->m_span);
            assign->m_operands.push_back(std::move(place));
            assign->m_operands.push_back(std::move(value));
            Stmt statement = make_stmt(StmtKind::Expr, decl->m_span);
            statement.m_expr = std::move(assign);
            m_fn->m_body.push_back(std::move(statement));
        }
        pop_scope();
    });
    if (m_fn->m_lowered) run_drops();
    m_fn = nullptr;
    for (size_t i = 0; i < m_pending.size(); ++i) lower_pending_lambda(m_pending[i]);
    m_pending.clear();
}

void Lowerer::run_drops() {
    try {
        m_drops.run(*m_fn);
    } catch (const NotLowerable& reason) {
        m_fn->m_lowered = false;
        m_fn->m_reason = reason.m_reason;
        m_fn->m_reason_code = reason.m_code;
        m_fn->m_reason_span = reason.m_span;
        m_fn->m_body.clear();
        m_fn->m_locals.clear();
        m_fn->m_param_count = 0;
    }
}

void Lowerer::lower_pending_lambda(const PendingLambda& pending) {
    if (pending.m_loop != nullptr) {
        lower_push_body(pending);
        return;
    }
    Function fn;
    fn.m_name = pending.m_name;
    fn.m_decl = pending.m_outer;
    fn.m_is_lambda = true;
    fn.m_reason_span = pending.m_lambda->m_span;
    m_module.m_functions.push_back(std::move(fn));
    m_fn = &m_module.m_functions.back();
    const TypeCheckerPass2* saved_checker = m_checker;
    const SymbolTablePass0* saved_pass0 = m_pass0;
    m_checker = pending.m_checker;
    m_pass0 = pending.m_pass0;
    m_retypes.clear();
    m_pack.reset();   // a lambda does not see the pack of the function it is written in
    lower_attempts(pending.m_subst, [&] {
        const FunctionDeclNode* decl = pending.m_lambda->m_function;
        {
            const SignatureScope signature(*this, decl);
            m_fn->m_return = lower_type(decl->m_return_type);
        }
        push_scope();
        for (const ParameterDecl& param : decl->m_params) {
            const SignatureScope signature(*this, decl);
            const TypeId type = lower_type(param.m_type);
            declare(param.m_name, type, true, true);
        }
        m_fn->m_param_count = m_fn->m_locals.size();
        for (size_t i = 0; i < pending.m_captures.size(); ++i) {
            const PendingLambda::Capture& capture = pending.m_captures[i];
            const LocalId id = declare(capture.m_name, capture.m_type, capture.m_mutable, false);
            m_fn->m_locals[id].m_capture = static_cast<int>(i);
        }
        lower_statements(decl->m_body, m_fn->m_body);
        pop_scope();
    });
    if (m_fn->m_lowered) run_drops();
    m_checker = saved_checker;
    m_pass0 = saved_pass0;
    m_fn = nullptr;
}

void Lowerer::lower_push_body(const PendingLambda& pending) {
    // The body of `for (x in view)` as the function `forEachWhile` calls (Lowerer::lower_push_for): `(__n: T) -> bool`, the loop's
    // own statements after the pull steps (`var x = __n;` first), then `return true` to ask for the next value.
    Function fn;
    fn.m_name = pending.m_name;
    fn.m_decl = pending.m_outer;
    fn.m_is_lambda = true;
    fn.m_reason_span = pending.m_loop->m_span;
    m_module.m_functions.push_back(std::move(fn));
    m_fn = &m_module.m_functions.back();
    const TypeCheckerPass2* saved_checker = m_checker;
    const SymbolTablePass0* saved_pass0 = m_pass0;
    m_checker = pending.m_checker;
    m_pass0 = pending.m_pass0;
    m_retypes.clear();
    m_pack.reset();
    lower_attempts(pending.m_subst, [&] {
        m_fn->m_return = bool_type();
        push_scope();
        declare(pending.m_element_name, pending.m_element, true, true);
        m_fn->m_param_count = m_fn->m_locals.size();
        PushLoop push;
        push.m_fn = m_fn;
        for (size_t i = 0; i < pending.m_captures.size(); ++i) {
            const PendingLambda::Capture& capture = pending.m_captures[i];
            const LocalId id = declare(capture.m_name, capture.m_type, capture.m_mutable, false);
            m_fn->m_locals[id].m_capture = static_cast<int>(i);
            if (capture.m_name == pending.m_flag_name) push.m_flag = id;
            if (capture.m_name == pending.m_result_name) push.m_result = id;
        }
        m_push = push;
        const auto& body = pending.m_loop->m_body->m_statements;
        push_scope();
        for (size_t i = 2; i < body.size(); ++i) lower_statement(body[i], m_fn->m_body);
        pop_scope();
        Stmt more = make_stmt(StmtKind::Return, pending.m_loop->m_span);
        more.m_expr = bool_value(true, pending.m_loop->m_span);
        m_fn->m_body.push_back(std::move(more));
        pop_scope();
        m_push.reset();
    });
    m_push.reset();
    if (m_fn->m_lowered) run_drops();
    m_checker = saved_checker;
    m_pass0 = saved_pass0;
    m_fn = nullptr;
}

void Lowerer::lower_body(const FunctionDeclNode* decl, const ClassDeclNode* owner, SymbolID owner_name, const Instantiation* instantiation) {
    if (instantiation == nullptr) {
        if (!decl->m_type_params.empty()) fail("L0046", "generic function lowered without type arguments", decl->m_span);
        if (owner != nullptr && !owner->m_type_params.empty()) fail("L0046", "method of a generic type lowered without type arguments", decl->m_span);
    }
    const TypeId signature_self = instantiation != nullptr ? instantiation->m_self : NO_TYPE;
    {
        const SignatureScope signature(*this, decl, signature_self);
        m_fn->m_return = lower_type(decl->m_return_type);
    }
    push_scope();
    if (decl->m_receiver.m_kind != ReceiverKind::None) {
        TypeId self_type = instantiation != nullptr ? instantiation->m_self : NO_TYPE;
        if (self_type == NO_TYPE) {
            if (owner_name == INVALID_SYMBOL_ID) fail("L0046", "method without an owner type", decl->m_span);
            self_type = named_in_scope(owner_name, owner);
        }
        switch (decl->m_receiver.m_kind) {
            case ReceiverKind::ByValue: declare(decl->m_receiver.m_self_name, self_type, true, true); break;
            case ReceiverKind::ByConstRef:
            case ReceiverKind::Deduced:   // read-only inside: one body serves mutable and const objects
                declare(decl->m_receiver.m_self_name, view(TypeKind::Reference, true, self_type), true, true);
                break;
            default: declare(decl->m_receiver.m_self_name, view(TypeKind::Reference, false, self_type), true, true); break;
        }
    }
    m_pack.reset();
    for (const ParameterDecl& param : decl->m_params) {
        const SignatureScope signature(*this, decl, signature_self);
        if (const GenericParam* types = type_pack_of(decl); param.m_pack && types != nullptr) {
            // `args: Ts...` is one parameter per value of the pack: `args#0: Ts#0`, `args#1: Ts#1`, ...
            PackInfo pack;
            pack.m_values = param.m_name;
            pack.m_types = types->m_name;
            pack.m_size = pack_size(types->m_name);
            for (size_t k = 0; k < pack.m_size; ++k) declare(pack_element(param.m_name, k), lower_type(pack_element_type(param.m_type, types->m_name, k)), true, true);
            m_pack = pack;
            continue;
        }
        const TypeId type = lower_type(param.m_type);
        declare(param.m_name, type, true, true);
    }
    m_fn->m_param_count = m_fn->m_locals.size();
    if (decl->m_is_async) {
        // the frame's own variables: what this poll was given, and where it stopped
        m_fn->m_async = true;
        m_fn->m_unit = unit_type();
        m_fn->m_bool = simple(TypeKind::Bool);
        m_fn->m_poll = poll_type(m_fn->m_return, decl->m_span);
        const EnumDeclNode* poll = m_pass0->find_enum(StringInterner::get().intern("Poll"));
        for (size_t v = 0; v < poll->m_variants.size(); ++v) {
            if (name_of(poll->m_variants[v].m_name) == "Ready") m_fn->m_ready = v;
            if (name_of(poll->m_variants[v].m_name) == "Pending") m_fn->m_pending = v;
        }
        const TypeId context = named_in_scope(StringInterner::get().intern("Context"));
        m_fn->m_cx = declare(StringInterner::get().intern("<cx>"), view(TypeKind::Reference, false, context), false, false);
        m_fn->m_state = declare(StringInterner::get().intern("<state>"), prim("u32"), true, false);
    }
    if (decl->m_is_ctor) {
        // A constructor fills the object `self` field by field (the checker proved that every field is set) and hands it back.
        TypeId self_type = instantiation != nullptr ? instantiation->m_self : NO_TYPE;
        if (self_type == NO_TYPE) {
            if (owner_name == INVALID_SYMBOL_ID) fail("L0046", "constructor without an owner type", decl->m_span);
            self_type = named_in_scope(owner_name, owner);
        }
        Stmt let = make_stmt(StmtKind::Let, decl->m_span);
        let.m_local = declare(decl->m_ctor_self, self_type, true, false);
        m_ctor_self = let.m_local;
        m_fn->m_ctor_self = let.m_local;
        m_ctor_fn = m_fn;
        m_fn->m_body.push_back(std::move(let));
    }
    lower_statements(decl->m_body, m_fn->m_body);
    if (decl->m_is_ctor && (m_fn->m_body.empty() || m_fn->m_body.back().m_kind != StmtKind::Return)) {
        m_fn->m_body.push_back(return_self(decl->m_span));
    }
    m_ctor_self = NO_LOCAL;
    m_ctor_fn = nullptr;
    pop_scope();
}

Stmt Lowerer::return_self(SourceSpan span) {
    Stmt ret = make_stmt(StmtKind::Return, span);
    ret.m_expr = node(ExprKind::Local, m_fn->m_locals[m_ctor_self].m_type, span);
    ret.m_expr->m_local = m_ctor_self;
    return ret;
}

} // namespace fool::hir::lower_detail
