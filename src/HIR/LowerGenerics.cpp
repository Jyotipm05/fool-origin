//
// AST -> HIR lowering (split out of Lower.cpp).
//

/**
 * @file LowerGenerics.cpp
 * @brief Lowerer: generic instantiation, bounds and rulesets, classes and their layout.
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

std::vector<TypeId> Lowerer::lower_type_arguments(const DeclNode* owner, const std::vector<GenericParam>& params, const std::vector<GenericArg>& written, const std::string& text, SourceSpan span) {
    const bool defaults_cover = written.size() <= params.size() &&
                                std::ranges::all_of(params | std::views::drop(written.size()), [](const GenericParam& p) { return p.m_default_type != nullptr; });
    if (written.size() > params.size() || !defaults_cover) {
        const size_t required = static_cast<size_t>(std::ranges::count_if(params, [](const GenericParam& p) { return p.m_default_type == nullptr; }));
        fail("generic type '" + text + "' takes " + (required == params.size() ? std::to_string(required) : std::to_string(required) + " to " + std::to_string(params.size())) +
                 " type argument(s)", span);
    }
    std::vector<TypeId> args;
    for (const GenericArg& arg : written) {
        if (arg.m_type == nullptr || arg.m_name != INVALID_SYMBOL_ID) fail("constant generic arguments of '" + text + "' (not lowerable yet)", span);
        args.push_back(lower_type(arg.m_type));
    }
    for (size_t k = args.size(); k < params.size(); ++k) {
        const ContextScope context(*this, owner);
        Bindings earlier;
        for (size_t j = 0; j < k; ++j) earlier[params[j].m_name] = args[j];
        const SubstScope scope(*this, std::move(earlier));
        args.push_back(lower_type(params[k].m_default_type));
    }
    return args;
}

SymbolID Lowerer::impl_owner_name(TypeId type) const {
    const Type& shape = ty(type);
    if (shape.m_kind != TypeKind::Named) return StringInterner::get().intern(m_module.m_types.text(type));
    if (const ClassInstance* instance = m_module.find_instance(shape.m_name)) return instance->m_decl->m_name;
    return shape.m_name;
}

bool Lowerer::implements(TypeId type, SymbolID interface) const {
    const Type& shape = ty(type);
    if (shape.m_kind == TypeKind::Reference || shape.m_kind == TypeKind::Pointer) return implements(shape.m_inner, interface);
    const SymbolID owner = impl_owner_name(type);
    for (const ModuleContext& context : m_contexts) {
        for (const ImplDeclNode* impl : context.m_pass0->impls()) {
            if (impl->m_interface == interface && impl->m_owner == owner) return true;
        }
    }
    if (shape.m_kind == TypeKind::Named) return false;
    const std::string rule = name_of(interface);
    return rule == "Equatable" || rule == "Comparable" || rule == "Numeric" || rule == "Droppable";   // what the language gives its scalars
}

void Lowerer::require_bounds(const std::vector<GenericParam>& params, const std::vector<TypeId>& args, const std::string& what, SourceSpan span) {
    for (size_t k = 0; k < params.size() && k < args.size(); ++k) {
        const TypeNode* bound = params[k].m_constraint;
        if (bound == nullptr || bound->m_kind != TypeNodeKind::Path || bound->m_path.empty()) continue;
        if (const RulesetDeclNode* ruleset = m_pass0->find_ruleset(bound->m_path.back())) {
            // `K: Key`: the type argument (then the bound's own arguments) must meet the ruleset
            std::vector<TypeId> ruleset_args{args[k]};
            {
                Bindings earlier;
                for (size_t j = 0; j < params.size() && j < args.size(); ++j) earlier[params[j].m_name] = args[j];
                const SubstScope scope(*this, std::move(earlier));
                for (const GenericArg& arg : bound->m_generic_args) {
                    if (arg.m_type != nullptr) ruleset_args.push_back(lower_type(arg.m_type));
                }
            }
            std::string why;
            if (!satisfies_ruleset(ruleset, ruleset_args, why)) {
                fail("type '" + m_module.m_types.text(args[k]) + "' does not meet ruleset '" + type_to_string(bound) + "', which '" +
                         name_of(params[k].m_name) + "' of " + what + " requires: " + why, span);
            }
            continue;
        }
        const SymbolID interface = bound->m_path.back();
        if (m_pass0->find_interface(interface) == nullptr) continue;
        if (!implements(args[k], interface)) {
            fail("type '" + m_module.m_types.text(args[k]) + "' does not implement interface '" + name_of(interface) + "', which '" + name_of(params[k].m_name) +
                     "' of " + what + " requires (write 'impl " + name_of(interface) + " for " + m_module.m_types.text(args[k]) + " { ... }')",
                 span);
        }
    }
}

std::string Lowerer::constraint_text(const ConstraintNode* c) {
    if (c == nullptr) return "";
    auto args = [](const std::vector<GenericArg>& list) {
        std::string out = "<";
        for (size_t k = 0; k < list.size(); ++k) {
            out += (k == 0 ? "" : ", ") + (list[k].m_type != nullptr ? type_to_string(list[k].m_type) : expression_to_string(list[k].m_value));
        }
        return out + ">";
    };
    switch (c->m_kind) {
        case ConstraintKind::Ruleset: return name_of(c->m_name) + args(c->m_args);
        case ConstraintKind::Implements: return type_to_string(c->m_type) + ": " + name_of(c->m_name) + (c->m_args.empty() ? "" : args(c->m_args));
        case ConstraintKind::Expr: return "(" + expression_to_string(c->m_expr) + ")";
        case ConstraintKind::And: return constraint_text(c->m_lhs) + " && " + constraint_text(c->m_rhs);
        case ConstraintKind::Or: return constraint_text(c->m_lhs) + " || " + constraint_text(c->m_rhs);
        case ConstraintKind::Not: return "!" + constraint_text(c->m_lhs);
    }
    return "";
}

bool Lowerer::satisfies_named(SymbolID name, const std::vector<TypeId>& types, std::string& why, SourceSpan span) {
    if (const RulesetDeclNode* ruleset = m_pass0->find_ruleset(name)) return satisfies_ruleset(ruleset, types, why);
    if (m_pass0->find_interface(name) != nullptr) {
        if (types.empty()) {
            why = "interface '" + name_of(name) + "' needs the type that implements it";
            return false;
        }
        if (implements(types.front(), name)) return true;
        why = "type '" + m_module.m_types.text(types.front()) + "' does not implement interface '" + name_of(name) + "'";
        return false;
    }
    fail("'" + name_of(name) + "' is neither a ruleset nor an interface", span);
}

bool Lowerer::satisfies(const ConstraintNode* c, std::string& why) {
    if (c == nullptr) return true;
    auto lower_args = [this](const std::vector<GenericArg>& list, SourceSpan span) {
        std::vector<TypeId> out;
        for (const GenericArg& arg : list) {
            if (arg.m_type == nullptr) fail("a condition on types takes types, not named constants", span);
            out.push_back(lower_type(arg.m_type));
        }
        return out;
    };
    switch (c->m_kind) {
        case ConstraintKind::Ruleset: {
            std::string inner;
            if (satisfies_named(c->m_name, lower_args(c->m_args, c->m_span), inner, c->m_span)) return true;
            why = "'" + constraint_text(c) + "' is not met: " + inner;
            return false;
        }
        case ConstraintKind::Implements: {
            std::vector<TypeId> types{lower_type(c->m_type)};
            for (const TypeId extra : lower_args(c->m_args, c->m_span)) types.push_back(extra);
            std::string inner;
            if (satisfies_named(c->m_name, types, inner, c->m_span)) return true;
            why = "'" + constraint_text(c) + "' is not met: " + inner;
            return false;
        }
        case ConstraintKind::Expr: {
            std::optional<int64_t> value;
            unevaluated({}, [&] {
                const ExprPtr condition = lower_expr(c->m_expr, bool_type());
                value = fold_constant(*condition);
            });
            if (!value.has_value()) fail("the condition '" + constraint_text(c) + "' is not a constant known at compile time ('@size_of' cannot be part of it yet)", c->m_span);
            if (*value != 0) return true;
            why = "'" + constraint_text(c) + "' is false";
            return false;
        }
        case ConstraintKind::And: return satisfies(c->m_lhs, why) && satisfies(c->m_rhs, why);
        case ConstraintKind::Or: {
            std::string left;
            std::string right;
            if (satisfies(c->m_lhs, left) || satisfies(c->m_rhs, right)) return true;
            why = "neither holds: " + left + "; " + right;
            return false;
        }
        case ConstraintKind::Not: {
            std::string ignored;
            if (!satisfies(c->m_lhs, ignored)) return true;
            why = "'" + constraint_text(c->m_lhs) + "' holds, and the condition asks for it not to";
            return false;
        }
    }
    return true;
}

bool Lowerer::satisfies_ruleset(const RulesetDeclNode* ruleset, const std::vector<TypeId>& args, std::string& why) {
    const auto key = std::make_pair(ruleset, args);
    if (const auto known = m_ruleset_results.find(key); known != m_ruleset_results.end()) {
        why = known->second;
        return why.empty();
    }
    if (m_ruleset_checking.contains(key)) return true;   // a ruleset that requires itself: met unless something else fails
    if (args.size() != ruleset->m_type_params.size()) {
        why = "ruleset '" + name_of(ruleset->m_name) + "' is about " + std::to_string(ruleset->m_type_params.size()) + " type(s), " +
              std::to_string(args.size()) + " given";
        return false;
    }
    m_ruleset_checking.insert(key);
    std::string reason;
    try {
        Bindings bindings;
        for (size_t k = 0; k < args.size(); ++k) bindings[ruleset->m_type_params[k].m_name] = args[k];
        const ContextScope context(*this, ruleset);
        const SubstScope scope(*this, std::move(bindings));
        check_ruleset_requirements(ruleset, reason);
    } catch (...) {
        m_ruleset_checking.erase(key);
        throw;
    }
    m_ruleset_checking.erase(key);
    m_ruleset_results[key] = reason;
    why = reason;
    return reason.empty();
}

void Lowerer::check_ruleset_requirements(const RulesetDeclNode* ruleset, std::string& reason) {
    if (ruleset->m_alias != nullptr && !satisfies(ruleset->m_alias, reason)) return;
    for (const ConstraintNode* constraint : ruleset->m_constraints) {
        if (!satisfies(constraint, reason)) return;
    }
    for (const FieldRequirement& field : ruleset->m_fields) {
        const TypeId owner = lower_type(field.m_owner);
        const TypeId wanted = lower_type(field.m_type);
        const Type& shape = ty(owner);
        const ClassInfo* info = shape.m_kind == TypeKind::Named ? m_module.find_class(shape) : nullptr;
        const std::string where = "field '" + type_to_string(field.m_owner) + "::" + name_of(field.m_field) + "'";
        if (info == nullptr) {
            reason = where + ": '" + m_module.m_types.text(owner) + "' is not a class or struct";
            return;
        }
        const auto found = std::ranges::find_if(info->m_fields, [&field](const ClassFieldInfo& f) { return f.m_name == field.m_field; });
        if (found == info->m_fields.end()) {
            reason = where + ": '" + m_module.m_types.text(owner) + "' has no field '" + name_of(field.m_field) + "'";
            return;
        }
        if (found->m_type != wanted) {
            reason = where + ": it is '" + m_module.m_types.text(found->m_type) + "', not '" + m_module.m_types.text(wanted) + "'";
            return;
        }
    }
    for (const RequiresBlock& block : ruleset->m_blocks) {
        std::vector<std::pair<SymbolID, TypeId>> values;
        for (const ParameterDecl& param : block.m_params) values.emplace_back(param.m_name, lower_type(param.m_type));
        for (const ExprRequirement& requirement : block.m_requirements) {
            const std::string text = "'" + expression_to_string(requirement.m_expr) + "'";
            TypeId result = NO_TYPE;
            try {
                unevaluated(values, [&] { result = lower_expr(requirement.m_expr, NO_TYPE)->m_type; });
            } catch (const NotLowerable& problem) {
                reason = text + " does not compile: " + problem.m_reason;
                return;
            }
            if (requirement.m_result == nullptr) continue;
            const TypeNode* wanted = requirement.m_result;
            // `-> Iterator` / `-> Hashable<u64>`: the result's type must meet it; `-> usize`: must be that type
            if (wanted->m_kind == TypeNodeKind::Path && wanted->m_path.size() == 1 &&
                (m_pass0->find_ruleset(wanted->m_path[0]) != nullptr || m_pass0->find_interface(wanted->m_path[0]) != nullptr)) {
                std::vector<TypeId> types{ty(result).m_kind == TypeKind::Reference ? ty(result).m_inner : result};
                for (const GenericArg& arg : wanted->m_generic_args) {
                    if (arg.m_type != nullptr) types.push_back(lower_type(arg.m_type));
                }
                std::string inner;
                if (!satisfies_named(wanted->m_path[0], types, inner, requirement.m_span)) {
                    reason = text + " gives '" + m_module.m_types.text(result) + "', which does not meet '" + type_to_string(wanted) + "': " + inner;
                    return;
                }
                continue;
            }
            const TypeId expected = lower_type(wanted);
            const TypeId bare = ty(result).m_kind == TypeKind::Reference ? ty(result).m_inner : result;
            if (result != expected && bare != expected) {
                reason = text + " gives '" + m_module.m_types.text(result) + "', not '" + m_module.m_types.text(expected) + "'";
                return;
            }
        }
    }
}

TypeId Lowerer::instance_of(const ClassDeclNode* cls, const std::vector<TypeId>& args) {
    {
        const ContextScope context(*this, cls);
        require_bounds(cls->m_type_params, args, "'" + name_of(cls->m_name) + "'", cls->m_span);
    }
    const SymbolID name = instance_name(cls->m_name, args);
    if (m_module.find_instance(name) == nullptr) {
        ClassInstance instance;
        instance.m_name = name;
        instance.m_decl = cls;
        instance.m_args = args;
        m_module.m_instances.push_back(std::move(instance));
    }
    register_class(cls, name, args);
    return named(name, cls->m_module);
}

void Lowerer::register_class(const ClassDeclNode* cls, SymbolID name, const std::vector<TypeId>& args) {
    if (m_module.find_class(name, cls->m_module) != nullptr || m_registering_classes.contains(name)) return;
    m_registering_classes.insert(name);   // a field may point to the class itself
    const ContextScope context(*this, cls);   // the field types are spelled in the module that declares the class
    ClassInfo info;
    info.m_name = name;
    info.m_decl = cls;
    info.m_args = args;
    info.m_is_struct = cls->m_is_struct;
    try {
        Bindings bindings;
        for (const auto& [param, arg] : std::views::zip(cls->m_type_params, args)) bindings[param.m_name] = arg;
        const SubstScope scope(*this, std::move(bindings));   // the field types name the class's own type parameters
        for (const ParameterDecl& field : cls->m_fields) {
            std::string why;
            const bool present = field.m_where == nullptr || satisfies(field.m_where, why);
            info.m_fields.push_back(ClassFieldInfo{field.m_name, present ? lower_type(field.m_type) : absent_type()});
        }
    } catch (const NotLowerable& problem) {
        info.m_problem = problem.m_reason;
    } catch (...) {
        m_registering_classes.erase(name);
        throw;
    }
    m_registering_classes.erase(name);
    m_module.m_classes.push_back(std::move(info));
}

std::optional<ClassView> Lowerer::lookup_class(TypeId value_type) const {
    const Type& type = ty(value_type);
    if (type.m_kind != TypeKind::Named) return std::nullopt;
    ClassView result;
    if (const ClassInstance* instance = m_module.find_instance(type.m_name)) {
        result.m_decl = instance->m_decl;
        result.m_args = instance->m_args;
        for (const auto& [param, arg] : std::views::zip(instance->m_decl->m_type_params, instance->m_args)) result.m_bindings[param.m_name] = arg;
        return result;
    }
    if (const ClassDeclNode* cls = m_pass0->find_class(type.m_name, type.m_module); cls != nullptr && cls->m_type_params.empty()) {
        result.m_decl = cls;
        return result;
    }
    // A class of another module (the instance of a generic from a library lowered with the library's names): already recorded.
    if (const ClassInfo* info = m_module.find_class(type); info != nullptr && info->m_decl != nullptr && info->m_decl->m_type_params.empty()) {
        result.m_decl = info->m_decl;
        return result;
    }
    return std::nullopt;
}

ClassView Lowerer::class_view(TypeId value_type, SourceSpan span) const {
    if (const auto result = lookup_class(value_type)) return *result;
    const Type& type = ty(value_type);
    if (type.m_kind != TypeKind::Named) fail("member access on a value of type '" + m_module.m_types.text(value_type) + "'", span);
    fail("'" + name_of(type.m_name) + "' is not a class or struct (enum members are not lowerable yet)", span);
}

TypeId Lowerer::value_type(TypeId id) const {
    while (true) {
        const Type& type = ty(id);
        if (type.m_kind != TypeKind::Optional && type.m_kind != TypeKind::Pointer && type.m_kind != TypeKind::Reference) return id;
        id = type.m_inner;
    }
}

bool Lowerer::mentions_unbound(const TypeNode* node, const std::unordered_set<SymbolID>& generics, const Bindings& bindings) {
    if (node == nullptr || generics.empty()) return false;
    switch (node->m_kind) {
        case TypeNodeKind::Path:
            if (node->m_path.size() == 1 && node->m_generic_args.empty() && generics.contains(node->m_path[0])) return !bindings.contains(node->m_path[0]);
            for (const GenericArg& arg : node->m_generic_args) {
                if (mentions_unbound(arg.m_type, generics, bindings)) return true;
            }
            return false;
        case TypeNodeKind::Pointer:
        case TypeNodeKind::Reference:
        case TypeNodeKind::Optional: return mentions_unbound(node->m_inner, generics, bindings);
        case TypeNodeKind::Function:
            for (const TypeNode* param : node->m_param_types) {
                if (mentions_unbound(param, generics, bindings)) return true;
            }
            return mentions_unbound(node->m_inner, generics, bindings);
        case TypeNodeKind::Never: return false;
        case TypeNodeKind::TypeOf:   // the expression may use anything: known once every type argument is
            return std::ranges::any_of(generics, [&bindings](SymbolID name) { return !bindings.contains(name); });
        case TypeNodeKind::Intrinsic:
            for (const GenericArg& arg : node->m_generic_args) {
                if (mentions_unbound(arg.m_type, generics, bindings)) return true;
                if (arg.m_value != nullptr && std::ranges::any_of(generics, [&bindings](SymbolID name) { return !bindings.contains(name); })) return true;
            }
            return false;
    }
    return false;
}

void Lowerer::infer(const TypeNode* pattern, TypeId actual, Bindings& bound, const std::unordered_set<SymbolID>& generics) const {
    if (pattern == nullptr) return;
    const Type& type = ty(actual);   // nothing below interns, so the reference stays valid
    switch (pattern->m_kind) {
        case TypeNodeKind::Path:
            if (pattern->m_path.size() == 1 && pattern->m_generic_args.empty() && generics.contains(pattern->m_path[0])) {
                bound.try_emplace(pattern->m_path[0], actual);
            } else if (!pattern->m_generic_args.empty() && type.m_kind == TypeKind::Named) {
                const ClassInstance* instance = m_module.find_instance(type.m_name);
                if (instance == nullptr || instance->m_decl->m_name != pattern->m_path.back() ||
                    instance->m_args.size() != pattern->m_generic_args.size()) {
                    return;
                }
                for (const auto& [generic, arg] : std::views::zip(pattern->m_generic_args, instance->m_args)) infer(generic.m_type, arg, bound, generics);
            }
            return;
        case TypeNodeKind::Pointer:
        case TypeNodeKind::Reference:
            if (type.m_kind == TypeKind::Pointer || type.m_kind == TypeKind::Reference) infer(pattern->m_inner, type.m_inner, bound, generics);
            return;
        case TypeNodeKind::Optional: infer(pattern->m_inner, type.m_kind == TypeKind::Optional ? type.m_inner : actual, bound, generics); return;
        case TypeNodeKind::TypeOf:
        case TypeNodeKind::Intrinsic: return;   // nothing to read type arguments from: they come from the other arguments
        case TypeNodeKind::Function:
            if (type.m_kind != TypeKind::Function || type.m_params.size() != pattern->m_param_types.size()) return;
            for (const auto& [param_pattern, param] : std::views::zip(pattern->m_param_types, type.m_params)) infer(param_pattern, param, bound, generics);
            infer(pattern->m_inner, type.m_inner, bound, generics);
            return;
        case TypeNodeKind::Never: return;
    }
}

const ClassDeclNode* Lowerer::owner_of(const FunctionDeclNode* fn) const {
    if (fn->m_owner != INVALID_SYMBOL_ID) return m_pass0->find_class(fn->m_owner);
    const auto declared = m_method_owner.find(fn);
    return declared != m_method_owner.end() ? declared->second : nullptr;
}

const FunctionDeclNode* Lowerer::find_definition(const FunctionDeclNode* declaration) const {
    if (declaration->m_has_body) return declaration;
    const ClassDeclNode* declared_owner = owner_of(declaration);
    const SymbolID owner_name = declared_owner != nullptr ? declared_owner->m_name : declaration->m_owner;
    const auto home = m_home.find(declaration);
    const SymbolTablePass0& table = home != m_home.end() ? *home->second.m_pass0 : *m_pass0;   // the definition is in the declaring module
    for (const DeclNode* decl : table.active_declarations()) {
        const auto* fn = dynamic_cast<const FunctionDeclNode*>(decl);
        if (fn != nullptr && fn->m_has_body && fn->m_name == declaration->m_name && fn->m_params.size() == declaration->m_params.size() &&
            fn->m_owner == owner_name && fn->m_namespace == declaration->m_namespace) {
            return fn;
        }
    }
    return nullptr;
}

void Lowerer::request_instance(const FunctionDeclNode* decl, const ClassDeclNode* owner, Bindings bindings, TypeId self, std::string name, SourceSpan span) {
    for (const Instantiation& known : m_queue) {
        if (known.m_decl == decl && known.m_name == name) return;
    }
    if (m_queue.size() >= 1024) fail("more than 1024 instantiations (recursive generic instantiation?)", span);
    Instantiation instantiation;
    instantiation.m_decl = decl;
    instantiation.m_owner = owner;
    instantiation.m_bindings = std::move(bindings);
    instantiation.m_self = self;
    instantiation.m_name = std::move(name);
    m_queue.push_back(std::move(instantiation));
}

} // namespace fool::hir::lower_detail
