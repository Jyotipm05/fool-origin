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
import :lowerer;

namespace fool::hir::lower_detail {

std::vector<TypeId> Lowerer::lower_type_arguments(const DeclNode* owner, const std::vector<GenericParam>& params, const std::vector<GenericArg>& written, const std::string& text, SourceSpan span) {
    const bool defaults_cover = written.size() <= params.size() &&
                                std::ranges::all_of(params | std::views::drop(written.size()), [](const GenericParam& p) { return p.m_default_type != nullptr; });
    if (written.size() > params.size() || !defaults_cover) {
        const size_t required = static_cast<size_t>(std::ranges::count_if(params, [](const GenericParam& p) { return p.m_default_type == nullptr; }));
        fail("L0047", "generic type '" + text + "' takes " + (required == params.size() ? std::to_string(required) : std::to_string(required) + " to " + std::to_string(params.size())) +
                 " type argument(s)", span);
    }
    std::vector<TypeId> args;
    for (const GenericArg& arg : written) {
        if (arg.m_type == nullptr || arg.m_name != INVALID_SYMBOL_ID) fail("L0047", "constant generic arguments of '" + text + "' (not lowerable yet)", span);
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

bool Lowerer::implements(TypeId type, const InterfaceDeclNode* interface, const std::vector<TypeId>& args) {
    const Type shape = ty(type);   // a copy: lowering the arguments of an interface may add types
    if (shape.m_kind == TypeKind::Reference || shape.m_kind == TypeKind::Pointer) return implements(shape.m_inner, interface, args);
    if (shape.m_kind == TypeKind::Frame) {
        // an async fn's frame is a `Future<output>` (`Future<()>` when it gives nothing)
        if (name_of(interface->m_name) != "Future") return false;
        const TypeId output = ty(shape.m_inner).m_kind == TypeKind::Void ? unit_type() : shape.m_inner;
        return args.empty() || args.front() == output;
    }
    if (shape.m_kind != TypeKind::Named) {
        const std::string rule = name_of(interface->m_name);
        return rule == "Equatable" || rule == "Comparable" || rule == "Numeric" || rule == "Droppable";   // what the language gives its scalars
    }
    const std::optional<ClassView> view = lookup_class(type);
    if (!view.has_value()) return false;
    const ClassDeclNode* cls = view->m_decl;
    Bindings bindings = view->m_bindings;
    for (int depth = 0; cls != nullptr && depth < 64; ++depth) {   // what the base class promises, the derived class keeps
        const ContextScope context(*this, cls);
        const SubstScope scope(*this, bindings);
        for (const TypeNode* entry : cls->m_interfaces) {
            if (m_pass0->header_interface(entry) != interface) continue;
            bool same = true;
            for (size_t k = 0; k < args.size() && k < entry->m_generic_args.size(); ++k) {
                same = same && entry->m_generic_args[k].m_type != nullptr && lower_type(entry->m_generic_args[k].m_type) == args[k];
            }
            if (same) return true;
        }
        cls = m_pass0->base_class(cls);
        bindings.clear();   // a base class is not generic
    }
    return false;
}

std::optional<bool> Lowerer::builtin_ruleset(std::string_view name, const std::vector<TypeId>& types) const {
    if (name == "Implements" || builtin_ruleset_arity(name) == 0 || types.size() != builtin_ruleset_arity(name)) return std::nullopt;
    const Type& type = ty(types.front());
    const std::string text = m_module.m_types.text(types.front());
    const bool character = type.m_kind == TypeKind::Int && text.starts_with("char");
    if (name == "IsSame") return types[0] == types[1];
    if (name == "IsInteger") return type.m_kind == TypeKind::Int && !character;
    if (name == "IsChar") return character;
    if (name == "IsFloat") return type.m_kind == TypeKind::Float;
    if (name == "IsBool") return type.m_kind == TypeKind::Bool;
    return type.m_kind == TypeKind::Pointer;
}

void Lowerer::require_bounds(const std::vector<GenericParam>& params, const std::vector<TypeId>& args, const std::string& what, SourceSpan span) {
    for (const TypeId arg : args) {
        // generic code moves its values freely (`Vec` grows by moving its elements), which a @pinned value must never be
        const ClassInfo* cls = ty(arg).m_kind == TypeKind::Named ? m_module.find_class(ty(arg)) : nullptr;
        if (cls == nullptr || cls->m_decl == nullptr) continue;
        for (const AttributeNode& attribute : cls->m_decl->m_attributes) {
            if (name_of(attribute.m_name) == "pinned") {
                fail("L0048", "'" + m_module.m_types.text(arg) + "' is @pinned, so it cannot be a type argument of " + what +
                     ": generic code may move its values; use a pointer to it", span);
            }
        }
    }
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
                fail("L0048", "type '" + m_module.m_types.text(args[k]) + "' does not meet ruleset '" + type_to_string(bound) + "', which " +
                         param_role(params[k].m_name) + " of " + what + " requires: " + why, span);
            }
            continue;
        }
        const InterfaceDeclNode* interface = m_pass0->header_interface(bound);
        if (interface == nullptr) {
            if (const std::optional<bool> met = builtin_ruleset(name_of(bound->m_path.back()), {args[k]}); met.has_value() && !*met) {
                fail("L0048", "type '" + m_module.m_types.text(args[k]) + "' does not meet ruleset '" + type_to_string(bound) + "', which " + param_role(params[k].m_name) + " of " +
                         what + " requires", span);
            }
            continue;
        }
        std::vector<TypeId> interface_args;
        {
            Bindings earlier;
            for (size_t j = 0; j < params.size() && j < args.size(); ++j) earlier[params[j].m_name] = args[j];
            const SubstScope scope(*this, std::move(earlier));
            for (const GenericArg& arg : bound->m_generic_args) {
                if (arg.m_type != nullptr) interface_args.push_back(lower_type(arg.m_type));
            }
        }
        if (!implements(args[k], interface, interface_args)) {
            fail("L0048", "type '" + m_module.m_types.text(args[k]) + "' does not implement interface '" + type_to_string(bound) + "', which " + param_role(params[k].m_name) +
                     " of " + what + " requires" + interface_advice(args[k], type_to_string(bound)),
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
    if (const InterfaceDeclNode* interface = m_pass0->find_interface(name)) {   // `T: Shape`, `T: Convert<i32>`
        if (types.empty()) fail("L0049", "interface '" + name_of(name) + "' needs the type that implements it", span);
        if (implements(types.front(), interface, std::vector<TypeId>(types.begin() + 1, types.end()))) return true;
        why = "type '" + m_module.m_types.text(types.front()) + "' does not implement interface '" + name_of(name) + "'";
        return false;
    }
    if (const std::optional<bool> met = builtin_ruleset(name_of(name), types); met.has_value()) {
        if (*met) return true;
        if (types.size() == 2) why = "'" + m_module.m_types.text(types[0]) + "' and '" + m_module.m_types.text(types[1]) + "' are different types";
        else why = "it is '" + m_module.m_types.text(types.front()) + "'";
        return false;
    }
    fail("L0049", "'" + name_of(name) + "' is not a ruleset", span);
}

bool Lowerer::satisfies(const ConstraintNode* c, std::string& why) {
    if (c == nullptr || !c->m_each) return satisfies_one(c, why);
    // `Implements<Ts, Shape>...` / `Ts: Shape...`: the condition for each type of the pack it is about (its first type)
    const TypeNode* subject = c->m_kind == ConstraintKind::Implements ? c->m_type : (c->m_args.empty() ? nullptr : c->m_args.front().m_type);
    if (subject == nullptr || subject->m_kind != TypeNodeKind::Path || subject->m_path.size() != 1) fail("L0050", "'" + constraint_text(c) + "...' is not about a type pack", c->m_span);
    const SymbolID pack = subject->m_path[0];
    const size_t count = pack_size(pack);
    for (size_t k = 0; k < count; ++k) {
        Bindings one = m_subst;
        one[pack] = m_subst.at(pack_element(pack, k));
        const SubstScope scope(*this, std::move(one));
        std::string inner;
        if (!satisfies_one(c, inner)) {
            why = "for value " + std::to_string(k + 1) + " of the pack '" + name_of(pack) + "': " + inner;
            return false;
        }
    }
    return true;
}

bool Lowerer::satisfies_one(const ConstraintNode* c, std::string& why) {
    if (c == nullptr) return true;
    auto lower_args = [this](const std::vector<GenericArg>& list, SourceSpan span) {
        std::vector<TypeId> out;
        for (const GenericArg& arg : list) {
            if (arg.m_type == nullptr) fail("L0051", "a condition on types takes types, not named constants", span);
            out.push_back(lower_type(arg.m_type));
        }
        return out;
    };
    switch (c->m_kind) {
        case ConstraintKind::Ruleset: {
            std::string inner;
            if (m_pass0->find_ruleset(c->m_name) == nullptr) {
                if (m_pass0->find_interface(c->m_name) != nullptr) {
                    fail("L0051", "'" + name_of(c->m_name) + "' is an interface, not a ruleset: write 'Implements<" +
                             (c->m_args.empty() || c->m_args.front().m_type == nullptr ? std::string("T") : type_to_string(c->m_args.front().m_type)) + ", " + name_of(c->m_name) + ">'", c->m_span);
                }
                if (name_of(c->m_name) == "Implements") {
                    if (c->m_args.size() != 2 || c->m_args[0].m_type == nullptr || c->m_args[1].m_type == nullptr) fail("L0051", "'Implements' takes a type and an interface", c->m_span);
                    const TypeNode* wanted = c->m_args[1].m_type;
                    const InterfaceDeclNode* interface = m_pass0->header_interface(wanted);
                    if (interface == nullptr) fail("L0051", "'" + type_to_string(wanted) + "' is not an interface", c->m_span);
                    const TypeId subject = lower_type(c->m_args[0].m_type);
                    if (implements(subject, interface, lower_args(wanted->m_generic_args, c->m_span))) return true;
                    why = "type '" + m_module.m_types.text(subject) + "' does not implement interface '" + type_to_string(wanted) + "'";
                    return false;
                }
            }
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
            if (!value.has_value()) fail("L0051", "the condition '" + constraint_text(c) + "' is not a constant known at compile time ('@size_of' cannot be part of it yet)", c->m_span);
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
    {
        const OnExit undo{[&] { m_ruleset_checking.erase(key); }};   // also when lowering fails
        Bindings bindings;
        for (size_t k = 0; k < args.size(); ++k) bindings[ruleset->m_type_params[k].m_name] = args[k];
        const ContextScope context(*this, ruleset);
        const SubstScope scope(*this, std::move(bindings));
        check_ruleset_requirements(ruleset, reason);
    }
    m_ruleset_results[key] = reason;
    why = reason;
    return reason.empty();
}

std::string Lowerer::interface_advice(TypeId type, const std::string& interface) const {
    const std::optional<ClassView> view = lookup_class(type);
    if (!view.has_value()) return " (only a class or struct can list an interface)";
    return " (list it after the type's name: '" + std::string(view->m_decl->m_is_struct ? "struct " : "class ") + name_of(view->m_decl->m_name) + ": " + interface + "')";
}

std::string Lowerer::signature_text(const FunctionDeclNode* fn, const std::vector<TypeId>& types) {
    std::string out;
    switch (fn->m_receiver.m_kind) {
        case ReceiverKind::None: break;
        case ReceiverKind::ByValue: out = "this self"; break;
        case ReceiverKind::ByConstRef: out = "this &const self"; break;
        case ReceiverKind::Deduced: out = "this &auto self"; break;
        default: out = "this &self"; break;
    }
    for (size_t k = 0; k + 1 < types.size(); ++k) out += (out.empty() ? "" : ", ") + m_module.m_types.text(types[k]);
    return "(" + out + ") -> " + m_module.m_types.text(types.back());
}

bool Lowerer::has_function(const RulesetDeclNode* ruleset, const FunctionDeclNode* wanted, std::string& reason) {
    const SymbolID self = StringInterner::get().intern("Self");
    const SymbolID param = wanted->m_owner != INVALID_SYMBOL_ID ? wanted->m_owner : ruleset->m_type_params.front().m_name;
    const TypeId written = m_subst.at(param);
    // a method is called through a pointer or a reference too; a static function is the type's own
    const TypeId subject = wanted->m_receiver.m_kind == ReceiverKind::None ? written : value_type(written);
    const std::string type_text = m_module.m_types.text(written);
    const std::string where = "function '" + name_of(wanted->m_name) + "'";
    const std::optional<ClassView> view = lookup_class(subject);
    if (!view.has_value() && ty(subject).m_kind == TypeKind::Array && wanted->m_receiver.m_kind != ReceiverKind::None && wanted->m_params.empty() &&
        wanted->m_type_params.empty()) {
        // an array's own `len()`, `data()` and `asSpan()`: a `Contiguous` container like any other
        if (const TypeId given = member_result(subject, wanted->m_name); given != NO_TYPE) {
            TypeId asked = NO_TYPE;
            {
                Bindings with_self = m_subst;
                with_self[self] = subject;
                const SubstScope scope(*this, std::move(with_self));
                const SignatureScope signature(*this, wanted, subject);
                asked = lower_type(wanted->m_return_type);
            }
            if (asked == given) return true;
            reason = where + ": '" + type_text + "' has it with the result '" + m_module.m_types.text(given) + "', not '" + m_module.m_types.text(asked) + "'";
            return false;
        }
    }
    if (!view.has_value()) {
        reason = where + ": '" + type_text + "' is not a class or struct, so it has no member functions";
        return false;
    }
    const FunctionDeclNode* given = nullptr;
    const ClassDeclNode* holder = view->m_decl;
    // the parameter types a function of the ruleset asks for, to tell the overloads of its name apart
    const auto parameters = [this](const FunctionDeclNode* fn, const DeclNode* context, Bindings bindings) {
        std::optional<ContextScope> scope_of;   // the ruleset's function is read where the requirement is (as below)
        if (context != nullptr) scope_of.emplace(*this, context);
        const SubstScope scope(*this, std::move(bindings));
        std::vector<TypeId> types;
        for (const ParameterDecl& p : fn->m_params) types.push_back(lower_type(p.m_type));
        return types;
    };
    // A class and its bases are one set: the nearest function of the name with the asked parameter types, else (for the message
    // below) the nearest of the name.
    std::vector<TypeId> asked_parameters;
    const FunctionDeclNode* nearest = nullptr;
    const ClassDeclNode* nearest_holder = nullptr;
    for (int depth = 0; holder != nullptr && given == nullptr && depth < 64; ++depth) {
        std::vector<const FunctionDeclNode*> alike;   // `put`, or its overloads `put(i32)`, `put(f64)`
        for (const FunctionDeclNode* method : holder->m_methods) {
            if (method->m_is_ctor || method->m_is_dtor) continue;
            if (method->m_name == wanted->m_name || overload_base(method->m_name) == overload_base(wanted->m_name)) alike.push_back(method);
        }
        const ClassDeclNode* base = nullptr;
        {
            const ContextScope context(*this, holder);
            base = m_pass0->base_class(holder);
        }
        if (!alike.empty() && nearest == nullptr) {
            nearest = alike.front();
            nearest_holder = holder;
        }
        if (alike.size() == 1 && (base == nullptr || !wanted->m_type_params.empty())) {
            given = alike.front();   // nothing else to choose from
        } else if (!alike.empty() && wanted->m_type_params.empty()) {
            if (asked_parameters.empty() && !wanted->m_params.empty()) {
                Bindings asked = m_subst;
                asked[self] = subject;
                asked_parameters = parameters(wanted, nullptr, std::move(asked));
            }
            Bindings have = holder == view->m_decl ? view->m_bindings : Bindings{};
            have[self] = holder == view->m_decl ? subject : named(holder->m_name, holder->m_module);
            for (const FunctionDeclNode* method : alike) {
                if (given == nullptr && method->m_type_params.empty() && method->m_params.size() == wanted->m_params.size() &&
                    parameters(method, holder, have) == asked_parameters) {
                    given = method;
                }
            }
        }
        if (given == nullptr) holder = base;
    }
    if (given == nullptr && nearest != nullptr) {
        given = nearest;
        holder = nearest_holder;
    }
    if (given == nullptr) {
        reason = where + ": '" + type_text + "' has no function of that name";
        return false;
    }
    if (!given->m_is_pub && !given->m_is_pkg && !given->m_is_mod) {
        reason = where + ": '" + type_text + "' keeps it private (declare it 'pub')";
        return false;
    }
    if (given->m_type_params.size() != wanted->m_type_params.size()) {
        reason = where + ": '" + type_text + "' has it with " + std::to_string(given->m_type_params.size()) + " type parameter(s), not " + std::to_string(wanted->m_type_params.size());
        return false;
    }
    // The type parameters of the function itself correspond by position: both signatures are read with the same made-up types.
    Bindings asked = m_subst;
    Bindings have = holder == view->m_decl ? view->m_bindings : Bindings{};
    asked[self] = subject;
    have[self] = holder == view->m_decl ? subject : named(holder->m_name, holder->m_module);
    for (size_t k = 0; k < wanted->m_type_params.size(); ++k) {
        const std::string asks = type_to_string(wanted->m_type_params[k].m_constraint);
        const std::string gives = type_to_string(given->m_type_params[k].m_constraint);
        if (wanted->m_type_params[k].m_constraint != nullptr ? asks != gives : given->m_type_params[k].m_constraint != nullptr) {
            reason = where + ": the bound of its type parameter '" + name_of(given->m_type_params[k].m_name) + "' differs from the ruleset's";
            return false;
        }
        const TypeId stand_in = named(wanted->m_type_params[k].m_name, INVALID_SYMBOL_ID);
        asked[wanted->m_type_params[k].m_name] = stand_in;
        have[given->m_type_params[k].m_name] = stand_in;
    }
    const auto signature = [this](const FunctionDeclNode* fn, TypeId receiver) {
        const SignatureScope scope(*this, fn, receiver);
        std::vector<TypeId> types;
        for (const ParameterDecl& p : fn->m_params) types.push_back(lower_type(p.m_type));
        types.push_back(lower_type(fn->m_return_type));
        return types;
    };
    std::vector<TypeId> asked_types;
    std::vector<TypeId> given_types;
    {
        const SubstScope scope(*this, std::move(asked));
        asked_types = signature(wanted, subject);
    }
    {
        const ContextScope context(*this, holder);
        const SubstScope scope(*this, std::move(have));
        given_types = signature(given, subject);
        if (given->m_where != nullptr) {   // `pub fn heavy(...) requires Big<T>;`: the type has it only where that holds
            std::string why;
            if (!satisfies(given->m_where, why)) {
                reason = where + ": '" + type_text + "' has it only when its condition holds: " + why;
                return false;
            }
        }
    }
    if (given->m_receiver.m_kind == wanted->m_receiver.m_kind && asked_types == given_types) return true;
    reason = where + ": '" + type_text + "' has it as '" + signature_text(given, given_types) + "', not '" + signature_text(wanted, asked_types) + "'";
    return false;
}

void Lowerer::check_ruleset_requirements(const RulesetDeclNode* ruleset, std::string& reason) {
    if (ruleset->m_alias != nullptr && !satisfies(ruleset->m_alias, reason)) return;
    for (const ConstraintNode* constraint : ruleset->m_constraints) {
        if (!satisfies(constraint, reason)) return;
    }
    for (const FunctionDeclNode* wanted : ruleset->m_methods) {
        if (!has_function(ruleset, wanted, reason)) return;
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
    const OnExit undo{[&] { m_registering_classes.erase(name); }};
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
    }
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
    if (type.m_kind != TypeKind::Named) fail("L0052", "member access on a value of type '" + m_module.m_types.text(value_type) + "'", span);
    fail("L0052", "'" + name_of(type.m_name) + "' is not a class or struct (enum members are not lowerable yet)", span);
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
        case TypeNodeKind::Array:
        case TypeNodeKind::Optional: return mentions_unbound(node->m_inner, generics, bindings);
        case TypeNodeKind::Function:
            for (const TypeNode* param : node->m_param_types) {
                if (mentions_unbound(param, generics, bindings)) return true;
            }
            return mentions_unbound(node->m_inner, generics, bindings);
        case TypeNodeKind::Tuple:
            return std::ranges::any_of(node->m_param_types, [&](const TypeNode* element) { return mentions_unbound(element, generics, bindings); });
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
        case TypeNodeKind::Array:
            if (type.m_kind == TypeKind::Array) infer(pattern->m_inner, type.m_inner, bound, generics);
            return;
        case TypeNodeKind::TypeOf:
        case TypeNodeKind::Intrinsic: return;   // nothing to read type arguments from: they come from the other arguments
        case TypeNodeKind::Function:
            if (type.m_kind != TypeKind::Function || type.m_params.size() != pattern->m_param_types.size()) return;
            for (const auto& [param_pattern, param] : std::views::zip(pattern->m_param_types, type.m_params)) infer(param_pattern, param, bound, generics);
            infer(pattern->m_inner, type.m_inner, bound, generics);
            return;
        case TypeNodeKind::Tuple:
            if (type.m_kind != TypeKind::Tuple || type.m_params.size() != pattern->m_param_types.size()) return;
            for (const auto& [element_pattern, element] : std::views::zip(pattern->m_param_types, type.m_params)) infer(element_pattern, element, bound, generics);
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
        const auto* fn = fast_cast<const FunctionDeclNode*>(decl);
        if (fn != nullptr && fn->m_has_body && fn->m_name == declaration->m_name && fn->m_params.size() == declaration->m_params.size() &&
            fn->m_owner == owner_name && fn->m_namespace == declaration->m_namespace) {
            return fn;
        }
    }
    return nullptr;
}

SymbolID Lowerer::pack_element(SymbolID pack, size_t index) {
    return StringInterner::get().intern(name_of(pack) + "#" + std::to_string(index));
}

std::optional<std::pair<std::string, size_t>> Lowerer::pack_element_of(SymbolID name) {
    const std::string text = name_of(name);
    const size_t hash = text.rfind('#');
    if (hash == std::string::npos || hash + 1 >= text.size()) return std::nullopt;
    size_t index = 0;
    for (size_t k = hash + 1; k < text.size(); ++k) {
        if (text[k] < '0' || text[k] > '9') return std::nullopt;
        index = index * 10 + static_cast<size_t>(text[k] - '0');
    }
    return std::pair{text.substr(0, hash), index};
}

const GenericParam* Lowerer::type_pack_of(const FunctionDeclNode* fn) {
    if (fn == nullptr) return nullptr;
    for (const GenericParam& param : fn->m_type_params) {
        if (param.m_pack) return &param;
    }
    return nullptr;
}

const TypeNode* Lowerer::pack_element_type(const TypeNode* type, SymbolID pack, size_t index) {
    if (type == nullptr) return nullptr;
    const auto key = std::make_tuple(type, pack, index);
    if (const auto known = m_pack_types.find(key); known != m_pack_types.end()) return known->second.get();
    auto copy = std::make_unique<TypeNode>(type->m_kind);
    copy->m_span = type->m_span;
    copy->m_is_const = type->m_is_const;
    copy->m_is_auto = type->m_is_auto;
    copy->m_path = type->m_path;
    copy->m_generic_args = type->m_generic_args;
    copy->m_param_types = type->m_param_types;
    copy->m_expr = type->m_expr;
    copy->m_keep_ref = type->m_keep_ref;
    copy->m_decl_module = type->m_decl_module;
    if (type->m_kind == TypeNodeKind::Path && type->m_path.size() == 1 && type->m_path[0] == pack && type->m_generic_args.empty()) {
        copy->m_path[0] = pack_element(pack, index);
        copy->m_decl_module = INVALID_SYMBOL_ID;
    }
    for (GenericArg& arg : copy->m_generic_args) arg.m_type = const_cast<TypeNode*>(pack_element_type(arg.m_type, pack, index));
    for (TypeNode*& param : copy->m_param_types) param = const_cast<TypeNode*>(pack_element_type(param, pack, index));
    copy->m_inner = const_cast<TypeNode*>(pack_element_type(type->m_inner, pack, index));
    const TypeNode* made = copy.get();
    m_pack_types.emplace(key, std::move(copy));
    return made;
}

size_t Lowerer::pack_size(SymbolID pack) const {
    size_t count = 0;
    while (count <= MAX_PACK_SIZE && m_subst.contains(pack_element(pack, count))) ++count;
    return count;
}

size_t Lowerer::pack_index(const ExprNode* index, std::string_view written, size_t size) {
    std::optional<uint64_t> value;
    if (const auto* literal = fast_cast<const IntegerLiteralExpr*>(index); literal != nullptr && literal->m_high == 0 && literal->m_value >= 0) {
        value = static_cast<uint64_t>(literal->m_value);   // `args[0]`
    } else {
        value = m_checker->pack_index(index);   // `args[N - 1]`: worked out when the body was checked
    }
    const std::string name(written);
    if (!value.has_value()) fail("L0101", "the index of '" + name + "[...]' is not a known constant", index->m_span);
    if (*value >= size) {
        fail("L0101", "'" + name + "[" + std::to_string(*value) + "]' is past the end of the pack: in this instance it holds " + std::to_string(size) + " value(s)" +
                      (size == 0 ? std::string(" (guard the use with '@if (@len(") + name + ") > " + std::to_string(*value) + ")')" : " (indexes 0 to " + std::to_string(size - 1) + ")"),
             index->m_span);
    }
    return static_cast<size_t>(*value);
}

std::vector<GenericParam> Lowerer::expanded_type_params(const FunctionDeclNode* fn, size_t count) {
    std::vector<GenericParam> out;
    for (const GenericParam& param : fn->m_type_params) {
        if (!param.m_pack) {
            out.push_back(param);
            continue;
        }
        for (size_t k = 0; k < count; ++k) {
            GenericParam element = param;
            element.m_name = pack_element(param.m_name, k);
            element.m_pack = false;
            out.push_back(element);
        }
    }
    return out;
}

std::string Lowerer::param_role(SymbolID name) {
    if (const auto element = pack_element_of(name)) return "the pack '" + element->first + "' (its value " + std::to_string(element->second + 1) + ")";
    return "'" + name_of(name) + "'";
}

const ResolvedCall* Lowerer::bind_expanded(const CallExpr* call, const FunctionDeclNode* callee, const ExprNode* receiver, const std::string& display) {
    // The arguments, with `args...` written out as the values of this instance's pack (`args#0`, `args#1`, ...)
    struct Argument {
        const ExprNode* m_value;
        SymbolID m_label;
        size_t m_source;
    };
    std::vector<Argument> arguments;
    for (size_t k = 0; k < call->m_args.size(); ++k) {
        const CallArg& arg = call->m_args[k];
        const auto* spread = fast_cast<const SpreadExpr*>(arg.m_expr);
        if (spread == nullptr) {
            arguments.push_back({arg.m_expr, arg.m_label, k});
            continue;
        }
        const auto* id = fast_cast<const IdentifierExpr*>(spread->m_operand);
        if (id == nullptr || !m_pack.has_value() || id->m_identifier != m_pack->m_values) fail("L0053", "'...' passes on the pack parameter of the function it is written in", spread->m_span);
        for (size_t e = 0; e < m_pack->m_size; ++e) {
            auto value = std::make_unique<IdentifierExpr>(pack_element(m_pack->m_values, e));
            value->m_span = spread->m_span;
            arguments.push_back({value.get(), INVALID_SYMBOL_ID, k});
            m_synthetic.push_back(std::move(value));
        }
    }
    const auto& params = callee->m_params;
    const bool has_pack = !params.empty() && params.back().m_pack;
    const size_t fixed = has_pack ? params.size() - 1 : params.size();
    std::vector<const Argument*> source_of(fixed, nullptr);
    std::vector<const Argument*> pack_values;
    size_t next_positional = 0;
    for (const Argument& arg : arguments) {
        size_t index = params.size();
        if (arg.m_label == INVALID_SYMBOL_ID) {
            if (next_positional < fixed) {
                index = next_positional++;
            } else if (has_pack) {
                pack_values.push_back(&arg);
                continue;
            }
        } else {
            for (size_t i = 0; i < fixed; ++i) {
                if (params[i].m_name == arg.m_label) index = i;
            }
        }
        if (index >= fixed) fail("L0053", "call of '" + display + "' has more arguments than it takes (" + std::to_string(arguments.size()) + " with the pack written out)", call->m_span);
        if (source_of[index] != nullptr) fail("L0053", "call of '" + display + "' has two values for parameter '" + name_of(params[index].m_name) + "'", call->m_span);
        source_of[index] = &arg;
    }
    ResolvedCall& resolved = m_late_calls.emplace_back();
    resolved.m_call = call;
    resolved.m_callee = callee;
    resolved.m_display = display;
    resolved.m_receiver = receiver;
    for (size_t i = 0; i < fixed; ++i) {
        ResolvedArgument slot;
        if (source_of[i] != nullptr) {
            slot.m_source_index = source_of[i]->m_source;
            slot.m_value = source_of[i]->m_value;
        } else if (params[i].m_default_value != nullptr) {
            slot.m_is_default = true;
            slot.m_value = params[i].m_default_value;
        } else {
            fail("L0053", "call of '" + display + "' is missing the argument for parameter '" + name_of(params[i].m_name) + "'" +
                     (m_pack.has_value() ? " (the pack passed on holds " + std::to_string(m_pack->m_size) + " value(s))" : std::string()), call->m_span);
        }
        resolved.m_slots.push_back(slot);
    }
    for (const Argument* value : pack_values) {
        ResolvedArgument slot;
        slot.m_source_index = value->m_source;
        slot.m_value = value->m_value;
        resolved.m_slots.push_back(slot);
    }
    return &resolved;
}

void Lowerer::request_instance(const FunctionDeclNode* decl, const ClassDeclNode* owner, Bindings bindings, TypeId self, std::string name, SourceSpan span) {
    for (const Instantiation& known : m_queue) {
        if (known.m_decl == decl && known.m_name == name) return;
    }
    if (m_queue.size() >= 1024) fail("L0054", "more than 1024 instantiations (recursive generic instantiation?)", span);
    Instantiation instantiation;
    instantiation.m_decl = decl;
    instantiation.m_owner = owner;
    instantiation.m_bindings = std::move(bindings);
    instantiation.m_self = self;
    instantiation.m_name = std::move(name);
    m_queue.push_back(std::move(instantiation));
}

} // namespace fool::hir::lower_detail

namespace fool::hir::lower_detail {

TypeId Lowerer::member_result(TypeId subject, SymbolID name) {
    const Type& shape = ty(subject);
    if (shape.m_kind == TypeKind::Array) {
        const std::string_view method = StringInterner::get().resolve(name);   // the interner's text lives on; name_of's copy would not
        if (method == "len") return prim("usize");
        if (method == "data") return view(TypeKind::Pointer, false, shape.m_inner);
        if (method == "asSpan") {
            const ClassDeclNode* span = m_pass0->find_class(StringInterner::get().intern("Span"));
            return span != nullptr ? instance_of(span, {shape.m_inner}) : NO_TYPE;
        }
        return NO_TYPE;
    }
    const std::optional<ClassView> found = lookup_class(subject);
    if (!found.has_value()) return NO_TYPE;
    for (const FunctionDeclNode* method : found->m_decl->m_methods) {
        if (method->m_name != name || method->m_is_ctor || method->m_is_dtor || !method->m_type_params.empty() || method->m_return_type == nullptr) continue;
        Bindings own = found->m_bindings;
        own[StringInterner::get().intern("Self")] = subject;
        const ContextScope context(*this, found->m_decl);
        const SubstScope scope(*this, std::move(own));
        const SignatureScope signature(*this, method, subject);
        return lower_type(method->m_return_type);
    }
    return NO_TYPE;
}

void Lowerer::infer_from_condition(const ConstraintNode* where, Bindings& bound, const std::unordered_set<SymbolID>& generics) {
    if (where == nullptr) return;
    if (where->m_kind == ConstraintKind::And) {
        infer_from_condition(where->m_lhs, bound, generics);
        infer_from_condition(where->m_rhs, bound, generics);
        return;
    }
    if (where->m_kind != ConstraintKind::Ruleset || where->m_args.size() < 2) return;
    const RulesetDeclNode* ruleset = m_pass0->find_ruleset(where->m_name);
    if (ruleset == nullptr || ruleset->m_type_params.size() != where->m_args.size()) return;
    // the subject (the first argument) is known, and some later argument is a type parameter still to find
    const auto single = [](const GenericArg& arg) {
        const TypeNode* t = arg.m_type;
        return t != nullptr && t->m_kind == TypeNodeKind::Path && t->m_path.size() == 1 && t->m_generic_args.empty() ? t->m_path[0] : INVALID_SYMBOL_ID;
    };
    const SymbolID subject_name = single(where->m_args[0]);
    const auto subject = bound.find(subject_name);
    if (subject_name == INVALID_SYMBOL_ID || subject == bound.end()) return;
    bool wanted = false;
    for (size_t k = 1; k < where->m_args.size(); ++k) {
        const SymbolID name = single(where->m_args[k]);
        wanted = wanted || (name != INVALID_SYMBOL_ID && generics.contains(name) && !bound.contains(name));
    }
    if (!wanted) return;
    const TypeId type = value_type(subject->second);
    Bindings found;
    found[ruleset->m_type_params[0].m_name] = type;
    std::unordered_set<SymbolID> unknown;
    for (size_t k = 1; k < ruleset->m_type_params.size(); ++k) unknown.insert(ruleset->m_type_params[k].m_name);
    for (const FunctionDeclNode* fn : ruleset->m_methods) {
        if (fn->m_receiver.m_kind == ReceiverKind::None || !fn->m_params.empty() || !fn->m_type_params.empty() || fn->m_return_type == nullptr) continue;
        const TypeId given = member_result(type, fn->m_name);
        if (given == NO_TYPE) continue;
        const ContextScope context(*this, ruleset);
        infer(fn->m_return_type, given, found, unknown);
    }
    for (size_t k = 1; k < where->m_args.size(); ++k) {
        const SymbolID name = single(where->m_args[k]);
        const auto value = found.find(ruleset->m_type_params[k].m_name);
        if (name != INVALID_SYMBOL_ID && generics.contains(name) && !bound.contains(name) && value != found.end()) bound[name] = value->second;
    }
}

void Lowerer::infer_from_bounds(const std::vector<GenericParam>& params, Bindings& bound, const std::unordered_set<SymbolID>& generics) {
    for (const GenericParam& param : params) {
        const TypeNode* constraint = param.m_constraint;
        const auto actual = bound.find(param.m_name);
        if (constraint == nullptr || actual == bound.end() || constraint->m_kind != TypeNodeKind::Path || constraint->m_path.empty() ||
            constraint->m_generic_args.empty()) {
            continue;
        }
        const SymbolID interface = constraint->m_path.back();
        const Type type = m_module.m_types.get(actual->second);
        if (type.m_kind == TypeKind::Frame) {
            // an async fn's frame is a `Future<output>`, `Future<()>` when it gives nothing (so `Poll<T>::Ready` still has a value to bind)
            if (name_of(interface) == "Future" && constraint->m_generic_args.size() == 1) {
                const TypeId output = m_module.m_types.get(type.m_inner).m_kind == TypeKind::Void ? unit_type() : type.m_inner;
                infer(constraint->m_generic_args[0].m_type, output, bound, generics);
            }
            continue;
        }
        const ClassInfo* info = type.m_kind == TypeKind::Named ? m_module.find_class(type) : nullptr;
        if (info == nullptr || info->m_decl == nullptr) continue;
        Bindings class_bindings;   // an instance (`Join2<A, B>`): its own arguments, for the interface's spelling
        for (size_t k = 0; k < info->m_decl->m_type_params.size() && k < info->m_args.size(); ++k) class_bindings[info->m_decl->m_type_params[k].m_name] = info->m_args[k];
        for (const TypeNode* promised : info->m_decl->m_interfaces) {
            if (promised == nullptr || promised->m_kind != TypeNodeKind::Path || promised->m_path.empty() || promised->m_path.back() != interface ||
                promised->m_generic_args.size() != constraint->m_generic_args.size()) {
                continue;
            }
            for (size_t k = 0; k < promised->m_generic_args.size(); ++k) {
                if (promised->m_generic_args[k].m_type == nullptr || constraint->m_generic_args[k].m_type == nullptr) continue;
                TypeId argument = NO_TYPE;
                {
                    const ContextScope context(*this, info->m_decl);   // the class's own spelling of the interface's arguments
                    const SubstScope scope(*this, class_bindings);
                    argument = lower_type(promised->m_generic_args[k].m_type);
                }
                infer(constraint->m_generic_args[k].m_type, argument, bound, generics);
            }
            break;
        }
    }
}

} // namespace fool::hir::lower_detail
