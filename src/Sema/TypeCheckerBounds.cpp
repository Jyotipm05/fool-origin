//
// Created for the P1 item "check generic bodies once against their bounds".
//

/**
 * @file TypeCheckerBounds.cpp
 * @brief Pass 2 (part 7): what a generic body may do with a value of a type parameter.
 *
 *     fn total<T: Scored>(a: T, b: T) -> i32 { return a.score() + b.score(); }   // `score` comes from the interface Scored
 *     fn size<C>(c: C) -> usize requires Sized<C> { return c.len(); }            // `len` comes from the ruleset Sized
 *     fn name<T>(x: T) -> i32 { return x.id(); }                                 // error: no bound of T provides `id`
 *
 * A generic body is checked once, where it is written: a method called on a value of a type parameter, a field read from
 * it and a function called through the parameter (`T::create()`) must each come from one of the parameter's bounds. The
 * bounds are the parameter's own (`T: Shape`), the `requires` clause of the function, and the `@if Ruleset<T>` branches the
 * code is in. An interface provides its functions; a ruleset provides the functions it declares (`fn len(this &const self) -> usize;`) and the
 * methods, functions and fields its requirements use (`c.len()`, `C::create()`, `field C::cap: usize;`), and those of the rulesets and interfaces it requires. `A || B`
 * provides what both sides provide. A bound that cannot be read (a name that is not an interface or a ruleset, an argument
 * that is not the parameter itself) leaves the parameter unchecked, so nothing is reported that an instance would accept.
 * Operators on such values are checked when the generic is instantiated, as before.
 */

module;

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <set>
#include <string>
#include <vector>

module fool.sema;

namespace fool {

namespace {

/// `T`, `&T`, `&const T`, `*T` or `T?` names the type parameter `param`.
bool names_parameter(const TypeNode* type, SymbolID param) {
    while (type != nullptr && (type->m_kind == TypeNodeKind::Reference || type->m_kind == TypeNodeKind::Pointer || type->m_kind == TypeNodeKind::Optional)) {
        type = type->m_inner;
    }
    return type != nullptr && type->m_kind == TypeNodeKind::Path && type->m_path.size() == 1 && type->m_path[0] == param && type->m_generic_args.empty();
}

constexpr int MAX_BOUND_DEPTH = 16;

}  // namespace

TypeCheckerPass2::BoundUses TypeCheckerPass2::provided_by_bounds(SymbolID param) const {
    BoundUses out;
    // The parameter as the owner spells it when the method spells it otherwise (`fn Box<U>::get`: U is the owner's T).
    SymbolID owner_name = param;
    const GenericParam* own = nullptr;
    if (m_current_fn != nullptr) {
        for (const GenericParam& candidate : m_current_fn->m_type_params) {
            if (candidate.m_name == param) own = &candidate;
        }
        for (size_t i = 0; i < m_current_fn->m_owner_args.size() && own == nullptr; ++i) {
            const TypeNode* arg = m_current_fn->m_owner_args[i].m_type;
            if (names_parameter(arg, param) && arg->m_kind == TypeNodeKind::Path && m_current_owner != nullptr && i < m_current_owner->m_type_params.size()) {
                own = &m_current_owner->m_type_params[i];
                owner_name = own->m_name;
            }
        }
    }
    if (own == nullptr && m_current_owner != nullptr) {
        for (const GenericParam& candidate : m_current_owner->m_type_params) {
            if (candidate.m_name == param) own = &candidate;
        }
    }
    if (own != nullptr && own->m_constraint != nullptr) {
        const TypeNode* bound = own->m_constraint;
        if (bound->m_kind != TypeNodeKind::Path || bound->m_path.empty()) {
            out.m_open = true;
        } else {
            add_bound(bound->m_path.back(), out, 0);
        }
    }
    // The function's `requires`, and that of its declaration in the class (`pub fn heavy(...) requires Big<T>;` defined outside it)
    std::vector<const ConstraintNode*> clauses;
    if (m_current_fn != nullptr && m_current_fn->m_where != nullptr) clauses.push_back(m_current_fn->m_where);
    if (m_current_fn != nullptr && m_current_owner != nullptr) {
        for (const FunctionDeclNode* declared : m_current_owner->m_methods) {
            if (declared != m_current_fn && declared->m_name == m_current_fn->m_name && declared->m_where != nullptr) clauses.push_back(declared->m_where);
        }
    }
    for (const ConstraintNode* clause : clauses) {
        add_constraint(clause, param, out, 0);
        if (owner_name != param) add_constraint(clause, owner_name, out, 0);
    }
    for (const ConstraintNode* assumed : m_type_assumptions) add_constraint(assumed, param, out, 0);
    return out;
}

void TypeCheckerPass2::add_constraint(const ConstraintNode* constraint, SymbolID param, BoundUses& out, int depth) const {
    if (constraint == nullptr) return;
    if (depth > MAX_BOUND_DEPTH) {
        out.m_open = true;
        return;
    }
    switch (constraint->m_kind) {
        case ConstraintKind::Ruleset:
            if (const std::string_view rule = StringInterner::get().resolve(constraint->m_name);
                builtin_ruleset_arity(rule) != 0 && m_pass0.find_ruleset(constraint->m_name) == nullptr) {
                const bool about = std::ranges::any_of(constraint->m_args, [&](const GenericArg& arg) { return arg.m_type != nullptr && names_parameter(arg.m_type, param); });
                if (!about) return;
                if (rule == "IsSame") {
                    out.m_open = true;   // the parameter is a known type here: it has whatever that type has
                } else if (rule == "Implements" && constraint->m_args.size() == 2 && constraint->m_args[0].m_type->m_kind == TypeNodeKind::Path) {
                    if (const InterfaceDeclNode* interface = m_pass0.header_interface(constraint->m_args[1].m_type)) add_interface(interface, out);
                    else out.m_open = true;
                }
                return;   // `IsInteger<T>` and the like name a kind of type, which provides no functions
            }
            // `Sized<C>`: only the first argument is the type the ruleset is about
            if (!constraint->m_args.empty() && names_parameter(constraint->m_args.front().m_type, param)) {
                if (constraint->m_args.front().m_type->m_kind != TypeNodeKind::Path) out.m_open = true;
                else add_bound(constraint->m_name, out, depth + 1);
            } else {
                for (const GenericArg& arg : constraint->m_args) {
                    if (arg.m_type != nullptr && names_parameter(arg.m_type, param)) out.m_open = true;   // `Convertible<A, T>`: not read
                }
            }
            return;
        case ConstraintKind::Implements:
            if (names_parameter(constraint->m_type, param)) {
                if (constraint->m_type->m_kind != TypeNodeKind::Path) out.m_open = true;
                else add_bound(constraint->m_name, out, depth + 1);
            }
            return;
        case ConstraintKind::And:
            add_constraint(constraint->m_lhs, param, out, depth + 1);
            add_constraint(constraint->m_rhs, param, out, depth + 1);
            return;
        case ConstraintKind::Or: {
            BoundUses left;
            BoundUses right;
            add_constraint(constraint->m_lhs, param, left, depth + 1);
            add_constraint(constraint->m_rhs, param, right, depth + 1);
            if (left.m_open && right.m_open) {
                out.m_open = true;
                return;
            }
            // what either side provides for sure: an open side provides whatever the other side needs
            const BoundUses& a = left.m_open ? right : left;
            const BoundUses& b = left.m_open ? left : right;
            auto keep = [&](const std::set<SymbolID>& mine, const std::set<SymbolID>& theirs, std::set<SymbolID>& into) {
                for (SymbolID name : mine) {
                    if (b.m_open || theirs.contains(name)) into.insert(name);
                }
            };
            keep(a.m_methods, b.m_methods, out.m_methods);
            keep(a.m_statics, b.m_statics, out.m_statics);
            keep(a.m_fields, b.m_fields, out.m_fields);
            return;
        }
        case ConstraintKind::Not:
        case ConstraintKind::Expr:
            return;
    }
}

void TypeCheckerPass2::add_interface(const InterfaceDeclNode* interface, BoundUses& out) const {
    for (const FunctionDeclNode* fn : interface->m_methods) {
        (fn->m_receiver.m_kind == ReceiverKind::None ? out.m_statics : out.m_methods).insert(fn->m_name);
    }
}

void TypeCheckerPass2::add_bound(SymbolID name, BoundUses& out, int depth) const {
    if (depth > MAX_BOUND_DEPTH) {
        out.m_open = true;
        return;
    }
    if (const InterfaceDeclNode* interface = m_pass0.find_interface(name)) {
        add_interface(interface, out);
        return;
    }
    const RulesetDeclNode* ruleset = m_pass0.find_ruleset(name);
    if (ruleset == nullptr && builtin_ruleset_arity(StringInterner::get().resolve(name)) == 1) return;   // `T: IsInteger`: no functions
    if (ruleset == nullptr || ruleset->m_type_params.empty()) {
        out.m_open = true;   // not something whose requirements can be read here
        return;
    }
    const SymbolID subject = ruleset->m_type_params.front().m_name;
    if (ruleset->m_alias != nullptr) add_constraint(ruleset->m_alias, subject, out, depth + 1);
    for (const ConstraintNode* required : ruleset->m_constraints) add_constraint(required, subject, out, depth + 1);
    for (const FunctionDeclNode* fn : ruleset->m_methods) {
        if (fn->m_owner != INVALID_SYMBOL_ID && fn->m_owner != subject) continue;
        (fn->m_receiver.m_kind == ReceiverKind::None ? out.m_statics : out.m_methods).insert(fn->m_name);
    }
    for (const FieldRequirement& field : ruleset->m_fields) {
        if (names_parameter(field.m_owner, subject)) out.m_fields.insert(field.m_field);
    }
    for (const RequiresBlock& block : ruleset->m_blocks) {
        std::set<SymbolID> values;   // the block's made-up values of the subject type: `requires (c: &const C)`
        for (const ParameterDecl& value : block.m_params) {
            if (names_parameter(value.m_type, subject)) values.insert(value.m_name);
        }
        for (const ExprRequirement& requirement : block.m_requirements) collect_requirement_uses(requirement.m_expr, subject, values, out);
    }
}

void TypeCheckerPass2::collect_requirement_uses(const ExprNode* expr, SymbolID subject, const std::set<SymbolID>& values, BoundUses& out) const {
    if (expr == nullptr) return;
    auto is_value = [&](const ExprNode* object) {
        const auto* id = dynamic_cast<const IdentifierExpr*>(object);
        return id != nullptr && values.contains(id->m_identifier);
    };
    if (const auto* call = dynamic_cast<const CallExpr*>(expr)) {
        if (const auto* member = dynamic_cast<const MemberExpr*>(call->m_callee); member != nullptr && is_value(member->m_object)) {
            out.m_methods.insert(member->m_member);
        } else if (const auto* path = dynamic_cast<const PathExpr*>(call->m_callee); path != nullptr && path->m_segments.size() == 2 && path->m_segments[0] == subject) {
            out.m_statics.insert(path->m_segments[1]);
        } else {
            collect_requirement_uses(call->m_callee, subject, values, out);
        }
        for (const CallArg& arg : call->m_args) collect_requirement_uses(arg.m_expr, subject, values, out);
    } else if (const auto* member = dynamic_cast<const MemberExpr*>(expr)) {
        if (is_value(member->m_object)) out.m_fields.insert(member->m_member);
        else collect_requirement_uses(member->m_object, subject, values, out);
    } else if (const auto* binary = dynamic_cast<const BinaryExpr*>(expr)) {
        collect_requirement_uses(binary->m_lhs, subject, values, out);
        collect_requirement_uses(binary->m_rhs, subject, values, out);
    } else if (const auto* unary = dynamic_cast<const UnaryExpr*>(expr)) {
        collect_requirement_uses(unary->m_operand, subject, values, out);
    }
}

SymbolID TypeCheckerPass2::generic_parameter_of(const ExprNode* expr) {
    if (m_unevaluated > 0) return INVALID_SYMBOL_ID;   // a ruleset requirement or `@type_of`: judged when instantiated
    if (const auto* id = dynamic_cast<const IdentifierExpr*>(expr)) {
        const SymbolBinding* binding = lookup(id->m_identifier);
        if (binding == nullptr || binding->m_type_name == INVALID_SYMBOL_ID || !is_generic_parameter(binding->m_type_name)) return INVALID_SYMBOL_ID;
        return binding->m_type_name;
    }
    if (const auto* member = dynamic_cast<const MemberExpr*>(expr)) {
        // `self.item` in a method of the generic class: a field whose type is one of the class's parameters
        const ClassDeclNode* cls = receiver_class(member->m_object);
        if (cls == nullptr || cls != m_current_owner) return INVALID_SYMBOL_ID;
        for (const ParameterDecl& field : cls->m_fields) {
            if (field.m_name != member->m_member || field.m_type == nullptr) continue;
            const TypeNode* type = field.m_type;
            while (type != nullptr && (type->m_kind == TypeNodeKind::Reference || type->m_kind == TypeNodeKind::Pointer || type->m_kind == TypeNodeKind::Optional)) type = type->m_inner;
            if (type == nullptr || type->m_kind != TypeNodeKind::Path || type->m_path.size() != 1 || !type->m_generic_args.empty()) return INVALID_SYMBOL_ID;
            // the owner's spelling; a method that spells its owner's parameters otherwise is mapped back in provided_by_bounds
            for (size_t i = 0; i < cls->m_type_params.size(); ++i) {
                if (cls->m_type_params[i].m_name != type->m_path[0]) continue;
                if (m_current_fn != nullptr && i < m_current_fn->m_owner_args.size()) {
                    const TypeNode* spelled = m_current_fn->m_owner_args[i].m_type;
                    if (spelled != nullptr && spelled->m_kind == TypeNodeKind::Path && spelled->m_path.size() == 1) return spelled->m_path[0];
                }
                return type->m_path[0];
            }
        }
    }
    return INVALID_SYMBOL_ID;
}

void TypeCheckerPass2::check_bound_use(SymbolID param, SymbolID name, BoundUse use, SourceSpan span) {
    const BoundUses provided = provided_by_bounds(param);
    if (provided.m_open) return;
    const std::set<SymbolID>& names = use == BoundUse::Method ? provided.m_methods : use == BoundUse::Field ? provided.m_fields : provided.m_statics;
    if (names.contains(name)) return;
    const std::string type(StringInterner::get().resolve(param));
    const std::string member(StringInterner::get().resolve(name));
    switch (use) {
        case BoundUse::Method:
            m_diag.error(span, "no bound of '" + type + "' provides the method '" + member + "': give '" + type +
                               "' a bound that has it (an interface, or a ruleset that requires it), such as '" + type + ": Shape'");
            break;
        case BoundUse::Field:
            m_diag.error(span, "no bound of '" + type + "' provides the field '" + member + "': require it in a ruleset ('field " + type +
                               "::" + member + ": ...;') and bound '" + type + "' by it");
            break;
        case BoundUse::Static:
            m_diag.error(span, "no bound of '" + type + "' provides the function '" + type + "::" + member +
                               "': give '" + type + "' a bound that has it (an interface, or a ruleset that requires it)");
            break;
    }
}

}  // namespace fool
