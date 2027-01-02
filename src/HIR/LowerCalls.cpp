//
// AST -> HIR lowering (split out of LowerExpressions.cpp).
//

/**
 * @file LowerCalls.cpp
 * @brief Lowerer: calls, late overload binding, conversions, literals, tuples and await.
 */

module;

#include <algorithm>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <ranges>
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

namespace {
/// `@extern("llvm", ...)`: a function the backend emits itself (an atomic operation), never one that is linked.
bool is_intrinsic_extern(const FunctionDeclNode* fn) {
    for (const AttributeNode& attribute : fn->m_attributes) {
        if (StringInterner::get().resolve(attribute.m_name) == "intrinsic") return true;   // `@intrinsic("llvm.sqrt")`
        if (StringInterner::get().resolve(attribute.m_name) != "extern") continue;
        for (const AttributeArg& arg : attribute.m_args) {
            if (arg.m_key == INVALID_SYMBOL_ID) return arg.m_value == "llvm";
        }
    }
    return false;
}
} // namespace

const FunctionDeclNode* Lowerer::bound_function(TypeId type, SymbolID name) {
    if (const std::optional<ClassView> holder = lookup_class(type); holder.has_value()) {
        const ContextScope context(*this, holder->m_decl);
        return m_pass0->find_method_inherited(holder->m_decl, name);   // its own, or one of its base class
    }
    return nullptr;
}

const FunctionDeclNode* Lowerer::choose_late(const std::vector<FunctionDeclNode*>& set, const CallExpr* call, const ClassView* holder) {
    // what each argument's type is known to be here, without lowering it: a local, what a local points to, a literal's own type
    const std::function<TypeId(const ExprNode*)> known = [&](const ExprNode* expr) -> TypeId {
        if (const auto* id = fast_cast<const IdentifierExpr*>(expr)) {
            const auto local = find_local(id->m_identifier);
            return local ? m_fn->m_locals[*local].m_type : NO_TYPE;
        }
        if (const auto* unary = fast_cast<const UnaryExpr*>(expr); unary != nullptr && unary->m_op == TokenKind::Star) {
            const TypeId inner = known(unary->m_operand);
            return inner != NO_TYPE && (ty(inner).m_kind == TypeKind::Reference || ty(inner).m_kind == TypeKind::Pointer) ? ty(inner).m_inner : NO_TYPE;
        }
        if (const auto* unary = fast_cast<const UnaryExpr*>(expr); unary != nullptr && unary->m_op == TokenKind::Ampersand) {
            const TypeId inner = known(unary->m_operand);   // `&b`: a view of what `b` is
            return inner != NO_TYPE ? view(TypeKind::Reference, false, value_type(inner)) : NO_TYPE;
        }
        if (fast_cast<const IntegerLiteralExpr*>(expr) != nullptr) return prim("i32");
        if (fast_cast<const FloatLiteralExpr*>(expr) != nullptr) return prim("f64");
        if (fast_cast<const BooleanLiteralExpr*>(expr) != nullptr) return prim("bool");
        return NO_TYPE;
    };
    std::vector<TypeId> given;   // NO_TYPE: not known here, so any parameter takes it
    given.reserve(call->m_args.size());
    for (const CallArg& arg : call->m_args) given.push_back(known(arg.m_expr));
    // as the checker grades: 0 exact (a `&T` parameter taking a `T` operand too), 1 fits (an integer literal to another integer,
    // a float literal to another float, a type not known here), 2 an integer literal to a float, -1 does not take it
    const auto grade = [&](TypeId param, size_t k) {
        const TypeId arg = given[k];
        if (arg == NO_TYPE || param == arg) return arg == NO_TYPE ? 1 : 0;
        const Type& wanted = ty(param);
        if (wanted.m_kind == TypeKind::Reference && value_type(arg) == wanted.m_inner) return 0;   // `&const T` takes a `T` or a view of one
        if (ty(arg).m_kind == TypeKind::Reference && ty(arg).m_inner == param) return 0;   // a local that holds a view, read
        const ExprNode* expr = call->m_args[k].m_expr;
        if (fast_cast<const IntegerLiteralExpr*>(expr) != nullptr) return wanted.m_kind == TypeKind::Int ? 1 : wanted.m_kind == TypeKind::Float ? 2 : -1;
        if (fast_cast<const FloatLiteralExpr*>(expr) != nullptr) return wanted.m_kind == TypeKind::Float ? 1 : -1;
        return -1;
    };
    struct Graded {
        const FunctionDeclNode* m_fn;
        std::vector<int> m_grades;
    };
    std::vector<Graded> viable;
    for (const FunctionDeclNode* fn : set) {
        if (fn->m_params.size() < given.size()) continue;
        bool fits = true;
        for (size_t k = fn->m_params.size(); k-- > given.size();) fits = fits && fn->m_params[k].m_default_value != nullptr;
        Graded graded{fn, std::vector<int>(given.size(), 1)};
        std::vector<TypeId> params;
        if (fits && fn->m_type_params.empty()) {   // a generic overload takes any argument (and loses to a plain one that fits as well)
            const ContextScope context(*this, holder != nullptr ? static_cast<const DeclNode*>(holder->m_decl) : fn);
            const SubstScope scope(*this, holder != nullptr ? holder->m_bindings : m_subst);
            for (size_t k = 0; k < given.size(); ++k) params.push_back(lower_type(fn->m_params[k].m_type));
        }
        for (size_t k = 0; k < given.size() && fits; ++k) {
            if (call->m_args[k].m_label != INVALID_SYMBOL_ID) fits = call->m_args[k].m_label == fn->m_params[k].m_name;
            if (fits && !params.empty()) graded.m_grades[k] = grade(params[k], k);
            fits = fits && graded.m_grades[k] >= 0;
        }
        if (fits) viable.push_back(std::move(graded));
    }
    const auto better = [](const Graded& a, const Graded& b) {
        bool strictly = false;
        for (size_t i = 0; i < a.m_grades.size(); ++i) {
            if (a.m_grades[i] > b.m_grades[i]) return false;
            strictly = strictly || a.m_grades[i] < b.m_grades[i];
        }
        return strictly || (!b.m_fn->m_type_params.empty() && a.m_fn->m_type_params.empty());
    };
    for (const Graded& a : viable) {
        if (std::ranges::all_of(viable, [&](const Graded& b) { return &a == &b || better(a, b); })) return a.m_fn;
    }
    std::string types;
    for (const TypeId type : given) types += (types.empty() ? "" : ", ") + (type == NO_TYPE ? std::string("?") : m_module.m_types.text(type));
    fail("L0100", "no single overload of '" + name_of(overload_base(set.front()->m_name)) + "' takes (" + types + ") in this instance: " +
                  (viable.empty() ? "none takes these types" : "more than one fits as well") + " (convert the argument with 'as T')", call->m_span);
}

const ResolvedCall* Lowerer::bind_late(const CallExpr* call, const FunctionDeclNode* method, const ExprNode* receiver) {
    const auto& params = method->m_params;
    const bool spread = !call->m_args.empty() && fast_cast<const SpreadExpr*>(call->m_args.back().m_expr) != nullptr;
    if (spread || (!params.empty() && params.back().m_pack)) return bind_expanded(call, method, receiver, name_of(method->m_name));
    std::vector<size_t> source_of(params.size(), ResolvedArgument::NO_SOURCE);
    size_t next_positional = 0;
    const std::string display = name_of(method->m_name);
    for (size_t k = 0; k < call->m_args.size(); ++k) {
        const CallArg& arg = call->m_args[k];
        size_t index = params.size();
        if (arg.m_label == INVALID_SYMBOL_ID) {
            if (next_positional < params.size()) index = next_positional++;
        } else {
            for (size_t i = 0; i < params.size(); ++i) {
                if (params[i].m_name == arg.m_label) index = i;
            }
        }
        if (index == params.size()) fail("L0033", "call of '" + display + "' has an argument that matches no parameter", arg.m_span);
        if (source_of[index] != ResolvedArgument::NO_SOURCE) fail("L0033", "call of '" + display + "' has two values for parameter '" + name_of(params[index].m_name) + "'", arg.m_span);
        source_of[index] = k;
    }
    ResolvedCall& resolved = m_late_calls.emplace_back();
    resolved.m_call = call;
    resolved.m_callee = method;
    resolved.m_display = display;
    resolved.m_receiver = receiver;
    for (size_t i = 0; i < params.size(); ++i) {
        ResolvedArgument slot;
        if (source_of[i] != ResolvedArgument::NO_SOURCE) {
            slot.m_source_index = source_of[i];
            slot.m_value = call->m_args[source_of[i]].m_expr;
        } else if (params[i].m_default_value != nullptr) {
            slot.m_is_default = true;
            slot.m_value = params[i].m_default_value;
        } else {
            fail("L0033", "call of '" + display + "' is missing the argument for parameter '" + name_of(params[i].m_name) + "'", call->m_span);
        }
        resolved.m_slots.push_back(slot);
    }
    return &resolved;
}

ExprPtr Lowerer::lower_call(const CallExpr* call, TypeId expected) {
    // a constructor call the lowering made itself (a conversion, a list in braces without a type): its owner type is known
    const auto forced = m_call_owner.find(call);
    const bool forced_owner = forced != m_call_owner.end();
    if (!forced_owner) {
        if (ExprPtr array_call = lower_array_method(call)) return array_call;
    }
    if (const auto* path = fast_cast<const PathExpr*>(call->m_callee); path != nullptr && !forced_owner) {
        size_t index = 0;
        if (const EnumDeclNode* en = variant_path(path, index)) return lower_enum_value(en, index, call->m_args, call->m_span, path, expected);
    }
    const ResolvedCall* resolved = forced_owner ? bind_late(call, forced->second.m_ctor, nullptr) : m_checker->find_resolved_call(call);
    ExprPtr early_receiver;
    Steps early_steps;
    TypeId late_owner = NO_TYPE;   // `C::default()` with `C = Vec<i32>`: the type whose static function is called
    if (resolved == nullptr) {
        // `A::default()` where `A` is a type parameter here: a function of the type argument without a receiver.
        if (const auto* path = fast_cast<const PathExpr*>(call->m_callee); path != nullptr && path->m_segments.size() == 2 && path->m_generic_args.empty()) {
            if (const auto bound = m_subst.find(path->m_segments[0]); bound != m_subst.end()) {
                const FunctionDeclNode* function = bound_function(bound->second, path->m_segments[1]);
                if (function == nullptr) {
                    // `C::create(n)` of an overloaded constructor or static function: the instance's argument types choose
                    if (const std::optional<ClassView> holder = lookup_class(bound->second); holder.has_value()) {
                        if (const std::vector<FunctionDeclNode*> set = m_pass0->method_overloads(holder->m_decl, path->m_segments[1]); !set.empty()) {
                            function = choose_late(set, call, &*holder);
                        }
                    }
                }
                if (function == nullptr) fail("L0034", "type '" + m_module.m_types.text(bound->second) + "' has no function '" + name_of(path->m_segments[1]) + "' (required through '" + name_of(path->m_segments[0]) + "')", call->m_span);
                if (function->m_is_ctor) {
                    // `C::create()` with `C = Vec<i32>`: a constructor of the type argument (a synthetic call per instance)
                    std::vector<ExprNode*> arguments;
                    arguments.reserve(call->m_args.size());
                    for (const CallArg& arg : call->m_args) arguments.push_back(arg.m_expr);
                    return construct_with(function, bound->second, arguments, call->m_span);
                }
                if (function->m_receiver.m_kind != ReceiverKind::None) fail("L0034", "'" + name_of(path->m_segments[1]) + "' of '" + m_module.m_types.text(bound->second) + "' needs a receiver: call it on a value", call->m_span);
                late_owner = bound->second;
                resolved = bind_late(call, function, nullptr);
            }
        }
    }
    if (resolved == nullptr) {
        // `value.method(...)` on a value whose type is a type parameter here: bound now that the type argument is known.
        if (const auto* member = fast_cast<const MemberExpr*>(call->m_callee); member != nullptr &&
            (!m_subst.empty() || fast_cast<const IdentifierExpr*>(member->m_object) != nullptr || fast_cast<const CallExpr*>(member->m_object) != nullptr ||
             fast_cast<const IndexExpr*>(member->m_object) != nullptr || fast_cast<const UnaryExpr*>(member->m_object) != nullptr ||
             m_prelowered.contains(member->m_object))) {   /* `(*it).key()` too */
            /* also a variable, a call or an index whose type the checker could not name (`s` bound by `var s = it.next()`, `e.key().len()`, `map[k].len()`) */
            ExprPtr object = lower_operand(member->m_object, NO_TYPE, early_steps);
            if (const TypeId frame = value_type(object->m_type); ty(frame).m_kind == TypeKind::Frame && name_of(member->m_member) == "poll") {
                // `f.poll(cx)` on an async fn's frame (generic code such as `blockOn` polling its `F`): the frame's own poll
                if (call->m_args.size() != 1) fail("L0034", "'poll' of a future takes one argument, the '&Context'", call->m_span);
                if (!early_steps.empty()) fail("L0034", "polling a frame that is computed in the call itself (keep it in a variable first)", call->m_span);
                if (const Type& held = ty(object->m_type); held.m_kind != TypeKind::Reference && held.m_kind != TypeKind::Pointer) {
                    object = wrap_one(ExprKind::AddrOf, view(TypeKind::Reference, false, frame), std::move(object));
                }
                const auto decl = m_frames.find(frame);
                ExprPtr poll = node(ExprKind::Call, poll_type(ty(frame).m_inner, call->m_span), call->m_span);
                poll->m_callee = decl != m_frames.end() ? decl->second : nullptr;
                poll->m_text = name_of(ty(frame).m_name);
                poll->m_op = TokenKind::KwAwait;
                poll->m_operands.push_back(std::move(object));
                poll->m_operands.push_back(lower_expr(call->m_args[0].m_expr, NO_TYPE));   // the `&Context` itself, not what it refers to
                return poll;
            }
            if (ty(value_type(object->m_type)).m_kind == TypeKind::Array && early_steps.empty() && call->m_args.empty()) {
                // `c.asSpan()` where `C` is an array here (`sort<[i32; 4], i32>`): the array's own `len`, `data`, `asSpan`, ...
                const std::string name = name_of(member->m_member);
                if (name == "len" || name == "data" || name == "asSpan" || name == "iter" || name == "constIter" || name == "walk" || name == "walkConst") {
                    const Type& held = ty(object->m_type);
                    const bool constant = (held.m_kind == TypeKind::Reference || held.m_kind == TypeKind::Pointer) && held.m_const;
                    return array_builtin(std::move(object), name, constant, call);
                }
            }
            // an overloaded method (or a class and its bases as one set): the instance's argument types choose
            const FunctionDeclNode* method = nullptr;
            if (const std::optional<ClassView> holder = lookup_class(value_type(object->m_type)); holder.has_value()) {
                if (const std::vector<FunctionDeclNode*> set = m_pass0->method_overloads(holder->m_decl, member->m_member); !set.empty()) {
                    method = choose_late(set, call, &*holder);
                }
            }
            if (method == nullptr) method = bound_function(value_type(object->m_type), member->m_member);
            if (method != nullptr && method->m_receiver.m_kind == ReceiverKind::ByMutRef) {
                // a const pair: `begin const` when the object cannot change (a `&const` / `*const` view, a `const` local)
                const auto const_view = [&](TypeId type) {
                    const Type& view = ty(type);
                    return (view.m_kind == TypeKind::Reference || view.m_kind == TypeKind::Pointer) && view.m_const;
                };
                const bool through_const = const_view(object->m_type) ||
                                           (object->m_kind == ExprKind::Deref && !object->m_operands.empty() && const_view(object->m_operands.front()->m_type));   // `(*s)` of `s: &const S`
                const bool const_local = object->m_kind == ExprKind::Local && !m_fn->m_locals[object->m_local].m_mutable;
                if (through_const || const_local) {
                    const SymbolID paired = StringInterner::get().intern(name_of(method->m_name) + " const");
                    if (const FunctionDeclNode* other = bound_function(value_type(object->m_type), paired)) method = other;
                }
            }
            if (method != nullptr && method->m_receiver.m_kind != ReceiverKind::None && !method->m_is_ctor && !method->m_is_dtor) {
                resolved = bind_late(call, method, member->m_object);
                early_receiver = std::move(object);
            } else if (method == nullptr && m_type_of_depth > 0) {
                // in a requirement or `@type_of`: say what is missing (a field holding a function is still tried below)
                const TypeId type = value_type(object->m_type);
                bool field = false;
                if (ty(type).m_kind == TypeKind::Named) {
                    const ClassView cls = class_view(type, member->m_span);
                    for (const ParameterDecl& candidate : cls.m_decl->m_fields) field = field || candidate.m_name == member->m_member;
                }
                if (!field) fail("L0034", "'" + m_module.m_types.text(type) + "' has no method '" + name_of(member->m_member) + "'", call->m_span);
            }
        }
    }
    if (resolved == nullptr && m_type_of_depth > 0) {
        // `@type_of(valueOf(@declval<S>().next()))` in the signature of another module's generic: no checker of this module saw
        // the call, so a generic function named here is bound now, its type arguments taken from the arguments
        if (const auto* id = fast_cast<const IdentifierExpr*>(call->m_callee); id != nullptr && !find_local(id->m_identifier)) {
            const FunctionDeclNode* function = m_pass0->find_function_from(current_namespace(), id->m_identifier);
            if (function != nullptr && !function->m_type_params.empty()) resolved = bind_late(call, function, nullptr);
        }
    }
    if (resolved == nullptr) {
        // an overloaded name the checker could not choose for (its arguments' types come from the instance)
        if (const auto* id = fast_cast<const IdentifierExpr*>(call->m_callee); id != nullptr && !find_local(id->m_identifier)) {
            if (const std::vector<FunctionDeclNode*> set = m_pass0->overloads_from(current_namespace(), id->m_identifier); !set.empty()) {
                resolved = bind_late(call, choose_late(set, call), nullptr);
            }
        }
    }
    if (resolved == nullptr) return lower_value_call(call, nullptr);
    if (name_of(resolved->m_callee->m_name) == "<lambda>") return lower_value_call(call, resolved);   // a variable that holds a lambda
    if (resolved->m_spread) resolved = bind_expanded(call, resolved->m_callee, resolved->m_receiver, resolved->m_display);   // `f(a, rest...)`: bound now that the pack is known
    const FunctionDeclNode* declaration = resolved->m_callee;
    const ReceiverKind kind = declaration->m_receiver.m_kind;

    std::vector<Steps> steps((resolved->m_receiver != nullptr ? 1 : 0) + resolved->m_slots.size());   // the receiver, then the arguments
    const size_t first_argument = steps.size() - resolved->m_slots.size();

    // The receiver is lowered first: its type also tells which instance of a generic owner is meant.
    ExprPtr receiver;
    if (resolved->m_receiver != nullptr) {
        if (kind == ReceiverKind::None) fail("L0016", "method call of '" + resolved->m_display + "', which has no receiver", call->m_span);
        if (early_receiver != nullptr) steps[0] = std::move(early_steps);
        receiver = early_receiver != nullptr ? std::move(early_receiver) : lower_operand(resolved->m_receiver, NO_TYPE, steps[0]);
        if (const auto* member = fast_cast<const MemberExpr*>(call->m_callee); member != nullptr && member->m_object == resolved->m_receiver) {
            require_no_pointer(receiver->m_type, member);
        }
        if (ty(receiver->m_type).m_kind == TypeKind::Reference && ty(ty(receiver->m_type).m_inner).m_kind == TypeKind::Optional) {
            const TypeId optional = ty(receiver->m_type).m_inner;   // `opt.f()` with `opt: &(T?)`: the value in the optional it names
            receiver = wrap_one(ExprKind::Deref, optional, std::move(receiver));
        }
        if (ty(receiver->m_type).m_kind == TypeKind::Optional) {
            const TypeId inner = ty(receiver->m_type).m_inner;
            receiver = wrap_one(ExprKind::Unwrap, inner, std::move(receiver));
        }
        // a method of the base class called on a derived object: it works on the base subobject
        if (const ClassDeclNode* declared_in = owner_of(declaration); declared_in != nullptr) {
            if (const auto holder = lookup_class(value_type(receiver->m_type)); holder.has_value() && holder->m_decl != declared_in && holder->m_decl->m_base != nullptr) {
                receiver = upcast_to(to_value(std::move(receiver)), declared_in, call->m_span);
            }
        }
    } else if (kind != ReceiverKind::None) {
        fail("L0016", "call of method '" + resolved->m_display + "' without a receiver", call->m_span);
    }

    const ClassDeclNode* owner = owner_of(declaration);
    std::optional<ClassView> receiver_class;
    if (receiver != nullptr && (owner == nullptr || !owner->m_type_params.empty())) {
        receiver_class = lookup_class(value_type(receiver->m_type));
        if (owner == nullptr && receiver_class.has_value()) owner = receiver_class->m_decl;
    }
    const bool generic_owner = owner != nullptr && !owner->m_type_params.empty();
    // `@extern("llvm") fn atomic_load<T>(...)`: a generic intrinsic has no body to instantiate; the backend emits it per call
    const bool generic_intrinsic = !declaration->m_type_params.empty() && !declaration->m_has_body && is_intrinsic_extern(declaration);
    const bool generic_fn = !declaration->m_type_params.empty() && !generic_intrinsic;

    // Generic callees are instantiated from their definition (its spelling of the type parameters is the one its body uses).
    const FunctionDeclNode* callee = declaration;
    // An async fn of another module is lowered here too, as an instance: its frame sits inside its caller's, so its layout must be
    // known in this module (the same symbol in every module that uses it, as a generic's instance).
    const auto home = m_home.find(declaration);
    const bool foreign_async = declaration->m_is_async && !generic_owner && !generic_fn && home != m_home.end() && home->second.m_pass0 != m_own.m_pass0;
    if (generic_owner || generic_fn || foreign_async) {
        callee = find_definition(declaration);
        if (callee == nullptr) fail("L0016", "definition of generic '" + resolved->m_display + "' has no definition in the module that declares it", call->m_span);
    }
    else if (!declaration->m_has_body) {
        // A method declared in its class body is defined outside it: the call names the definition, the function that is lowered.
        if (const FunctionDeclNode* definition = find_definition(declaration)) callee = definition;
    }

    // Type arguments the callee's signature may mention; bound from the receiver, written arguments and the call's arguments.
    Bindings bindings;
    std::unordered_set<SymbolID> generics;
    std::vector<SymbolID> owner_params;   // the owner's parameters as the callee spells them, in order
    if (generic_owner) {
        if (!callee->m_owner_args.empty()) {
            for (const GenericArg& arg : callee->m_owner_args) {
                if (arg.m_type == nullptr || arg.m_type->m_kind != TypeNodeKind::Path || arg.m_type->m_path.size() != 1 || !arg.m_type->m_generic_args.empty()) {
                    fail("L0016", "method of a generic type whose owner arguments are not plain type parameters", call->m_span);
                }
                owner_params.push_back(arg.m_type->m_path[0]);
            }
        } else {
            for (const GenericParam& param : owner->m_type_params) owner_params.push_back(param.m_name);
        }
        if (owner_params.size() != owner->m_type_params.size()) fail("L0016", "owner arguments of '" + resolved->m_display + "' do not match the type's parameters", call->m_span);
        for (const SymbolID name : owner_params) generics.insert(name);
        const auto* path = fast_cast<const PathExpr*>(call->m_callee);
        if (receiver_class.has_value() && receiver_class->m_decl == owner && receiver_class->m_args.size() == owner_params.size()) {
            for (const auto& [name, arg] : std::views::zip(owner_params, receiver_class->m_args)) bindings[name] = arg;
        } else if (const std::optional<ClassView> made = forced_owner ? lookup_class(forced->second.m_type)
                                                        : late_owner != NO_TYPE ? lookup_class(late_owner) : std::nullopt;
                   made.has_value() && made->m_decl == owner && made->m_args.size() == owner_params.size()) {
            for (const auto& [name, arg] : std::views::zip(owner_params, made->m_args)) bindings[name] = arg;
        } else if (path != nullptr && !path->m_generic_args.empty() && path->m_generic_at == 0) {
            const std::vector<TypeId> written = lower_type_arguments(owner, owner->m_type_params, path->m_generic_args, name_of(owner->m_name), call->m_span);
            for (const auto& [name, arg] : std::views::zip(owner_params, written)) bindings[name] = arg;
        }
    } else if (generic_fn) {
        // `zero<i32>()`, `kit::twice<i32>()`: the type arguments of the function itself, written at the call
        if (const auto* path = fast_cast<const PathExpr*>(call->m_callee); path != nullptr && !path->m_generic_args.empty() &&
                                                                              path->m_generic_at + 1 == path->m_segments.size()) {
            if (type_pack_of(callee) != nullptr) fail("L0016", "the types of '" + resolved->m_display + "' come from its arguments: a function with a type pack takes no type arguments", call->m_span);
            if (path->m_generic_args.size() > callee->m_type_params.size()) {
                fail("L0016", "'" + resolved->m_display + "' takes " + std::to_string(callee->m_type_params.size()) + " type argument(s), the call gives " +
                         std::to_string(path->m_generic_args.size()), call->m_span);
            }
            for (const auto& [param, arg] : std::views::zip(callee->m_type_params, path->m_generic_args)) {
                if (arg.m_type == nullptr || arg.m_name != INVALID_SYMBOL_ID) fail("L0016", "constant generic arguments (not lowerable yet)", call->m_span);
                bindings[param.m_name] = lower_type(arg.m_type);
            }
        }
    }
    if (const auto* member = fast_cast<const MemberExpr*>(call->m_callee); member != nullptr && !member->m_generic_args.empty()) {
        // `r.collect<Vec<i32>>()`: the method's own type arguments, written at the call
        if (callee->m_type_params.empty()) fail("L0016", "'" + resolved->m_display + "' is not generic: remove the type arguments", call->m_span);
        if (type_pack_of(callee) != nullptr) fail("L0016", "the types of '" + resolved->m_display + "' come from its arguments: a function with a type pack takes no type arguments", call->m_span);
        if (member->m_generic_args.size() > callee->m_type_params.size()) {
            fail("L0016", "'" + resolved->m_display + "' takes " + std::to_string(callee->m_type_params.size()) + " type argument(s), the call gives " +
                     std::to_string(member->m_generic_args.size()), call->m_span);
        }
        for (const auto& [param, arg] : std::views::zip(callee->m_type_params, member->m_generic_args)) {
            if (arg.m_type == nullptr || arg.m_name != INVALID_SYMBOL_ID) fail("L0016", "constant generic arguments (not lowerable yet)", call->m_span);
            bindings[param.m_name] = lower_type(arg.m_type);
        }
    }
    // `fn f<T, Ts...>(a: T, rest: Ts...)`: the values after the fixed parameters are the pack's, the type of value k is `Ts#k`
    const GenericParam* type_pack = type_pack_of(callee);
    const size_t fixed_params = type_pack != nullptr ? callee->m_params.size() - 1 : callee->m_params.size();
    const size_t pack_count = type_pack != nullptr ? resolved->m_slots.size() - fixed_params : 0;
    if (pack_count > MAX_PACK_SIZE) {
        fail("L0016", "the pack of '" + resolved->m_display + "' would hold " + std::to_string(pack_count) + " values, more than " + std::to_string(MAX_PACK_SIZE) +
                 " (does each call add values to the pack it passes on?)", call->m_span);
    }
    const std::vector<GenericParam> type_params = type_pack != nullptr ? expanded_type_params(callee, pack_count) : callee->m_type_params;
    for (const GenericParam& param : type_params) generics.insert(param.m_name);
    if (generic_intrinsic) {
        // `atomic_load<u32>(p, order)`: the written type arguments bind as they do for a generic function; the rest come from the arguments
        if (const auto* path = fast_cast<const PathExpr*>(call->m_callee); path != nullptr && !path->m_generic_args.empty()) {
            for (const auto& [param, arg] : std::views::zip(callee->m_type_params, path->m_generic_args)) {
                if (arg.m_type != nullptr) bindings[param.m_name] = lower_type(arg.m_type);
            }
        }
    }
    // `@extern fn printf(fmt: *const u8, ...)`: the arguments after the parameters have no parameter type; C promotes them
    const auto c_extra = [&](size_t slot) { return callee->m_c_variadic && slot >= callee->m_params.size(); };
    const auto param_node_of = [&](size_t slot) -> const TypeNode* {
        if (c_extra(slot)) return nullptr;
        if (type_pack == nullptr || slot < fixed_params) return callee->m_params[slot].m_type;
        return pack_element_type(callee->m_params.back().m_type, type_pack->m_name, slot - fixed_params);
    };

    // Arguments: typed ones first (they bind the type arguments), then literals and defaults (which adapt to them), then lambdas
    // whose types are inferred (`(x) => x + 1`: they take the types the others bound).
    const size_t count = resolved->m_slots.size();
    std::vector<ExprPtr> values(count);
    const auto infer_from_arguments = [&] {
        const ContextScope context(*this, callee);
        infer_from_bounds(type_params, bindings, generics);
        infer_from_condition(declaration->m_where, bindings, generics);
        if (callee != declaration) infer_from_condition(callee->m_where, bindings, generics);
    };
    for (int pass = 0; pass < 3; ++pass) {
        // what the typed arguments bound decides more through the requirements, before a literal takes its default type:
        // `find(&a, &4)` with `a: [i64; 3]` and `requires Contiguous<C, T>` makes `T` an `i64`, not an `i32`
        if (pass > 0 && generic_fn) infer_from_arguments();
        for (size_t i = 0; i < count; ++i) {
            const ResolvedArgument& slot = resolved->m_slots[i];
            const auto* lambda = slot.m_is_default ? nullptr : fast_cast<const LambdaExpr*>(slot.m_value);
            const bool inferring = lambda != nullptr && has_inferred_types(lambda->m_function);
            if ((inferring ? 2 : slot.m_is_default || is_untyped(slot.m_value) ? 1 : 0) != pass) continue;
            const TypeNode* param_node = param_node_of(i);
            const bool unbound = mentions_unbound(param_node, generics, bindings);
            if (inferring && unbound) {
                // `map<U>(f: fn(T) -> U)`: the parts already bound are the lambda's; it gives `U` (its result) in turn
                const TypeNode* function = param_node->m_kind == TypeNodeKind::Optional ? param_node->m_inner : param_node;
                if (function != nullptr && function->m_kind == TypeNodeKind::Function) {
                    LambdaTarget parts{lambda, NO_TYPE, {}, NO_TYPE};
                    const ContextScope context(*this, callee);
                    SubstScope scope(*this, bindings);
                    const SignatureScope signature(*this, callee);
                    parts.m_params.reserve(function->m_param_types.size());
                    for (const TypeNode* param : function->m_param_types) parts.m_params.push_back(mentions_unbound(param, generics, bindings) ? NO_TYPE : lower_type(param));
                    if (!mentions_unbound(function->m_inner, generics, bindings)) parts.m_result = lower_type(function->m_inner);
                    m_lambda_target = std::move(parts);
                }
            }
            TypeId expected = NO_TYPE;
            if (c_extra(i)) {
                // a string literal is passed as its `*const u8`; anything else keeps its own type (promoted below)
                if (fast_cast<const StringLiteralExpr*>(slot.m_value) != nullptr) expected = view(TypeKind::Pointer, true, prim("u8"));
            } else if (!unbound) {
                const ContextScope context(*this, callee);   // the callee's spelling of its types, in the callee's module
                SubstScope scope(*this, bindings);
                const SignatureScope signature(*this, callee);
                expected = lower_type(param_node);
            }
            const bool saved_isolated = m_isolated;
            m_isolated = slot.m_is_default;   // a default is written in the callee's world: no locals of the caller
            if (slot.m_is_default) {
                SubstScope scope(*this, bindings);
                values[i] = lower_operand(slot.m_value, expected, steps[first_argument + i]);
            } else {
                values[i] = lower_operand(slot.m_value, expected, steps[first_argument + i]);
            }
            m_isolated = saved_isolated;
            if (unbound && ty(values[i]->m_type).m_kind == TypeKind::Optional && param_node != nullptr && param_node->m_kind != TypeNodeKind::Optional) {
                // `if (x != null) { print("{}", x); }`: the checker narrowed x, so the type argument is its value's type, not `T?`
                const StaticType* seen = m_checker->type_of(slot.m_value);
                if ((seen != nullptr && seen->known() && !seen->is_optional()) || m_checker->reads_narrowed(slot.m_value)) {
                    const TypeId inner = ty(values[i]->m_type).m_inner;
                    values[i] = wrap_one(ExprKind::Unwrap, inner, std::move(values[i]));
                }
            }
            if (unbound) infer(param_node, values[i]->m_type, bindings, generics);
        }
    }
    if (generic_owner) {
        // `String::create()` names no `A`, and nothing else decides it: the parameter's default does (`A = Global`)
        for (size_t k = 0; k < owner_params.size(); ++k) {
            const GenericParam& param = owner->m_type_params[k];
            if (bindings.contains(owner_params[k]) || param.m_default_type == nullptr) continue;
            Bindings earlier;
            for (size_t j = 0; j < k; ++j) {
                if (const auto bound = bindings.find(owner_params[j]); bound != bindings.end()) earlier[owner->m_type_params[j].m_name] = bound->second;
            }
            const ContextScope context(*this, owner);
            const SubstScope scope(*this, std::move(earlier));
            bindings[owner_params[k]] = lower_type(param.m_default_type);
        }
    }
    if (generic_fn) infer_from_arguments();
    if (expected != NO_TYPE && callee->m_return_type != nullptr && std::ranges::any_of(generics, [&bindings](SymbolID name) { return !bindings.contains(name); })) {
        // `const v: Vec<i32> = chain.collect();`: what the arguments leave open, the type the value goes to gives (never the
        // other way round). A reference or pointer target tells nothing (the call would make a temporary; the checker agrees, see
        // mark_typed_place); a `T?` target gives `T` to a result that is not an optional itself.
        TypeId target = expected;
        if (ty(target).m_kind == TypeKind::Optional && callee->m_return_type->m_kind != TypeNodeKind::Optional) target = ty(target).m_inner;
        const TypeKind kind = ty(target).m_kind;
        if (kind != TypeKind::Void && kind != TypeKind::Never && kind != TypeKind::Reference && kind != TypeKind::Pointer) {
            const size_t before = bindings.size();
            infer(callee->m_return_type, target, bindings, generics);
            if (generic_fn && bindings.size() != before) infer_from_arguments();   // what the new ones tell through the bounds
        }
    }
    for (const SymbolID name : generics) {
        if (bindings.contains(name)) continue;
        if (mentions_unbound(callee->m_return_type, std::unordered_set<SymbolID>{name}, bindings)) {
            // only the result names it: the place the value goes to has to
            const std::string short_name = name_of(declaration->m_name);
            fail("L0016", "cannot tell the type argument '" + name_of(name) + "' of '" + short_name + "': give the variable a type ('var x: Vec<i32> = ...')" +
                     " or write '" + (fast_cast<const MemberExpr*>(call->m_callee) == nullptr ? short_name + "<...>()'" : "x." + short_name + "<...>()'"),
                 call->m_span);
        }
        fail("L0016", "cannot infer the type argument '" + name_of(name) + "' of '" + resolved->m_display + "'", call->m_span);
    }
    if (generic_fn) {
        std::vector<TypeId> arguments;
        for (const GenericParam& param : type_params) arguments.push_back(bindings.at(param.m_name));
        const ContextScope context(*this, callee);
        require_bounds(type_params, arguments, "'" + resolved->m_display + "'", call->m_span);
    }
    // `requires ...` on the declaration (in the class body, with the class's names) or on the definition (with its own)
    std::vector<const FunctionDeclNode*> conditions{declaration};
    if (callee != declaration) conditions.push_back(callee);
    for (const FunctionDeclNode* written : conditions) {
        if (written->m_where == nullptr) continue;
        Bindings condition_bindings = bindings;
        if (written == declaration && generic_owner && declaration != callee) {
            for (size_t k = 0; k < owner_params.size() && k < owner->m_type_params.size(); ++k) {
                if (const auto bound = bindings.find(owner_params[k]); bound != bindings.end()) condition_bindings[owner->m_type_params[k].m_name] = bound->second;
            }
        }
        const ContextScope context(*this, written);
        const SubstScope scope(*this, std::move(condition_bindings));
        std::string why;
        if (!satisfies(written->m_where, why)) {
            fail("L0016", "'" + resolved->m_display + "' can only be called when '" + constraint_text(written->m_where) + "': " + why, call->m_span);
        }
    }

    // The signature under the type arguments.
    TypeId return_type = NO_TYPE;
    std::vector<TypeId> param_types(count, NO_TYPE);
    {
        const ContextScope context(*this, callee);   /* the signature is spelled in the callee's module (a key type of the program) */
        SubstScope scope(*this, bindings);
        const SignatureScope signature(*this, callee);
        return_type = lower_type(callee->m_return_type);
        if (callee->m_return_type != nullptr && callee->m_return_type->m_is_auto && m_checker->deduced_call_is_mutable(call)) {
            // `&auto T` of a method called on a mutable object is `&T` (the method itself is compiled with `&const T`)
            return_type = view(TypeKind::Reference, false, ty(return_type).m_inner);
        }
        for (size_t i = 0; i < count; ++i) param_types[i] = c_extra(i) ? c_promoted(values[i]->m_type, call->m_span) : lower_type(param_node_of(i));
    }

    // A generic callee is lowered once per set of type arguments: name the instance and queue it.
    std::string display = canonical_name(callee, owner);
    if (generic_owner || generic_fn) {
        TypeId self_type = NO_TYPE;
        display.clear();
        if (owner != nullptr) {
            if (generic_owner) {
                std::vector<TypeId> owner_args;
                for (const SymbolID name : owner_params) owner_args.push_back(bindings.at(name));
                self_type = instance_of(owner, owner_args);
                display = m_module.m_types.text(self_type);
            } else {
                display = name_of(owner->m_name);
            }
            display += "::";
        } else if (callee->m_owner != INVALID_SYMBOL_ID) {
            display = name_of(callee->m_owner) + "::";
        } else if (callee->m_namespace != INVALID_SYMBOL_ID) {
            display = name_of(callee->m_namespace) + "::";
        }
        display += name_of(callee->m_name);
        if (generic_fn) {
            display += "<";
            display += join(type_params, ", ", [&](const GenericParam& param) { return m_module.m_types.text(bindings.at(param.m_name)); });
            display += ">";
        }
        request_instance(callee, owner, bindings, self_type, display, call->m_span);
    } else if (foreign_async) {
        request_instance(callee, owner, {}, NO_TYPE, display, call->m_span);
    }

    if (callee->m_is_async) return_type = frame_type(display, return_type, callee);   // the call builds the frame; nothing runs yet
    ExprPtr out = node(ExprKind::Call, return_type, call->m_span);
    out->m_callee = callee;
    out->m_text = display;
    out->m_name = callee->m_name;

    if (receiver != nullptr) {
        if (kind == ReceiverKind::ByValue) {
            out->m_operands.push_back(to_value(std::move(receiver)));
        } else {
            if (const TypeKind object_kind = ty(receiver->m_type).m_kind; object_kind != TypeKind::Pointer && object_kind != TypeKind::Reference) {
                const TypeId ref_type = view(TypeKind::Reference, false, receiver->m_type);
                receiver = wrap_one(ExprKind::AddrOf, ref_type, std::move(receiver));
            }
            const TypeId inner = ty(receiver->m_type).m_inner;
            const TypeId target_view = view(TypeKind::Reference, kind == ReceiverKind::ByConstRef || kind == ReceiverKind::Deduced, inner);
            out->m_operands.push_back(coerce(std::move(receiver), target_view, call->m_span));
        }
    }
    for (size_t i = 0; i < count; ++i) {
        const SourceSpan span = resolved->m_slots[i].m_value != nullptr ? resolved->m_slots[i].m_value->m_span : call->m_span;
        if (c_extra(i) && values[i]->m_type != param_types[i]) {
            // C's promotion of a variadic argument: an unchecked widening (`bool` and narrow integers to `i32`, `f32` to `f64`)
            ExprPtr promoted = node(ExprKind::Cast, param_types[i], span);
            promoted->m_cast = CastKind::Unchecked;
            promoted->m_operands.push_back(std::move(values[i]));
            out->m_operands.push_back(std::move(promoted));
            continue;
        }
        out->m_operands.push_back(coerce(std::move(values[i]), param_types[i], span));
    }
    run_in_order(operand_list(*out), steps);
    return out;
}

TypeId Lowerer::c_promoted(TypeId type, SourceSpan span) {
    const Type& shape = ty(type);
    switch (shape.m_kind) {
        case TypeKind::Bool: return prim("i32");
        case TypeKind::Int: return shape.m_bits < 32 ? prim("i32") : type;
        case TypeKind::Float: return shape.m_bits < 64 ? prim("f64") : type;
        case TypeKind::Pointer: return type;
        default: fail("L0035", "an argument of type '" + m_module.m_types.text(type) + "' for C's '...' (integers, floats, bools and pointers only)", span);
    }
}

ExprPtr Lowerer::lower_list_items(const IntrinsicCallExpr* items, TypeId type) {
    if (type != NO_TYPE && ty(type).m_kind == TypeKind::Optional && ty(ty(type).m_inner).m_kind == TypeKind::Array) type = ty(type).m_inner;
    if (type != NO_TYPE && ty(type).m_kind == TypeKind::Array) {
        // `{ 1, 2, 3 }` or `{}` going to an array: its elements in order (`{}`: zeros)
        StructLiteralExpr braces;
        braces.m_values = items->m_args;
        braces.m_span = items->m_span;
        return lower_array_literal(&braces, type);
    }
    if (type == NO_TYPE) fail("L0036", "the type of the list's values is not known here: write it before the braces, e.g. 'Vec<i32> { 1, 2 }'", items->m_span);
    const ClassView list = class_view(type, items->m_span);
    if (name_of(list.m_decl->m_name) != "InitList" || list.m_args.size() != 1 || list.m_decl->m_fields.size() != 3) {
        fail("L0036", "a list of values goes to a constructor that takes an 'InitList<T>', not '" + m_module.m_types.text(type) + "'", items->m_span);
    }
    const TypeId element = list.m_args[0];
    ExprPtr slots = node(ExprKind::ListItems, field_type(list, list.m_decl->m_fields[0]), items->m_span);
    std::vector<Steps> steps(items->m_args.size());
    for (size_t i = 0; i < items->m_args.size(); ++i) {
        slots->m_operands.push_back(coerce(lower_operand(items->m_args[i], element, steps[i]), element, items->m_args[i]->m_span));
    }
    run_in_order(operand_list(*slots), steps);
    // the fields of InitList (stdlib/core/init_list.fo): the first slot, the number of values, how many were taken
    ExprPtr out = node(ExprKind::StructLit, type, items->m_span);
    ExprPtr count = node(ExprKind::IntLit, prim("usize"), items->m_span);
    count->m_int = static_cast<int64_t>(items->m_args.size());
    out->m_operands.push_back(std::move(slots));
    out->m_operands.push_back(std::move(count));
    out->m_operands.push_back(node(ExprKind::IntLit, prim("usize"), items->m_span));
    return out;
}

ExprPtr Lowerer::construct_with(const FunctionDeclNode* ctor, TypeId type, ExprNode* argument, SourceSpan span) {
    return construct_with(ctor, type, std::vector<ExprNode*>{argument}, span);
}

ExprPtr Lowerer::construct_with(const FunctionDeclNode* ctor, TypeId type, const std::vector<ExprNode*>& arguments, SourceSpan span) {
    auto callee = std::make_unique<PathExpr>();
    callee->m_segments.push_back(ctor->m_name);
    callee->m_span = span;
    auto call = std::make_unique<CallExpr>();
    call->m_callee = callee.get();
    for (ExprNode* argument : arguments) {
        CallArg arg;
        arg.m_expr = argument;
        arg.m_span = span;
        call->m_args.push_back(arg);
    }
    call->m_span = span;
    const CallExpr* made = call.get();
    m_call_owner[made] = ForcedCall{type, ctor};
    m_synthetic.push_back(std::move(callee));
    m_synthetic.push_back(std::move(call));
    return lower_call(made, type);
}

ExprPtr Lowerer::convert_from(ExprPtr& value, TypeId to, SourceSpan span) {
    // `var s: String = "ann";`: the one conversion `ctor ~From<T>` of the target type that takes the value
    if (ty(to).m_kind != TypeKind::Named) return nullptr;
    const std::optional<ClassView> cls = lookup_class(to);
    if (!cls.has_value()) return nullptr;
    const FunctionDeclNode* chosen = nullptr;
    std::string names;
    for (const FunctionDeclNode* ctor : conversions(cls->m_decl)) {
        TypeId source = NO_TYPE;
        {
            const ContextScope context(*this, cls->m_decl);
            SubstScope scope(*this, cls->m_bindings);
            source = lower_type(ctor->m_params.front().m_type);
        }
        if (source != value->m_type && !convertible(value->m_type, source)) continue;
        names += (names.empty() ? "" : ", ") + name_of(ctor->m_name);
        if (chosen != nullptr) fail("L0037", "'" + m_module.m_types.text(value->m_type) + "' converts to '" + m_module.m_types.text(to) + "' through more than one constructor (" + names + ")", span);
        chosen = ctor;
    }
    if (chosen == nullptr) return nullptr;
    if (ExprPtr compiled = compile_format_pattern(cls->m_decl, value, to, span)) return compiled;
    return construct_with(chosen, to, prelowered(std::move(value), span), span);
}

/// A value already lowered, standing as an argument of a call the lowering makes.
ExprNode* Lowerer::prelowered(ExprPtr value, SourceSpan span) {
    auto holder = std::make_unique<IntrinsicCallExpr>();
    holder->m_name = StringInterner::get().intern("<value>");
    holder->m_span = span;
    m_prelowered[holder.get()] = std::move(value);
    ExprNode* argument = holder.get();
    m_synthetic.push_back(std::move(holder));
    return argument;
}

/// `println("{} of {:>5}", a, b)`: a string literal that becomes a `@format_pattern` type is handed over already read, through the
/// type's `ctor compiled(this &out self, source: StringView, plan: StringView)`, so `formatInto` neither looks for braces nor parses a
/// spec when it runs (the plan: fool.sema:format_pattern). The type checker has checked the literal; one it could not read keeps `~From`.
ExprPtr Lowerer::compile_format_pattern(const ClassDeclNode* cls, ExprPtr& value, TypeId to, SourceSpan span) {
    if (value == nullptr || value->m_kind != ExprKind::StrLit) return nullptr;
    if (!std::ranges::any_of(cls->m_attributes, [](const AttributeNode& attr) { return name_of(attr.m_name) == "format_pattern"; })) return nullptr;
    const auto compiled = std::ranges::find_if(cls->m_methods, [](const FunctionDeclNode* method) {
        return method->m_is_ctor && method->m_params.size() == 2 && name_of(method->m_name) == "compiled";
    });
    if (compiled == cls->m_methods.end()) return nullptr;
    const FormatPatternParse parse = parse_format_pattern(value->m_text);
    if (parse.m_unreadable || !parse.m_error.empty()) return nullptr;
    ExprPtr plan = node(ExprKind::StrLit, value->m_type, span);
    plan->m_text = quote_bytes(encode_format_plan(parse));
    ExprNode* source = prelowered(std::move(value), span);
    ExprNode* steps = prelowered(std::move(plan), span);
    return construct_with(*compiled, to, std::vector<ExprNode*>{source, steps}, span);
}

ExprPtr Lowerer::lower_array_literal(const StructLiteralExpr* literal, TypeId type) {
    const TypeId element = ty(type).m_inner;   // copied: interning below may move the type table
    const uint64_t length = ty(type).m_length;
    if (!literal->m_fields.empty()) fail("L0038", "an array is filled with values in braces ('{ 1, 2, 3 }'), not named fields", literal->m_span);
    if (!literal->m_values.empty() && literal->m_values.size() != length) {
        fail("L0038", "'" + m_module.m_types.text(type) + "' holds " + std::to_string(length) + " values, and the braces give " + std::to_string(literal->m_values.size()) +
             " (write all of them, or '{}' for zeros)", literal->m_span);
    }
    // `{}`: every element zero (an aggregate with no operands)
    ExprPtr out = node(ExprKind::StructLit, type, literal->m_span);
    std::vector<Steps> steps(literal->m_values.size());
    for (size_t i = 0; i < literal->m_values.size(); ++i) {
        out->m_operands.push_back(coerce(lower_operand(literal->m_values[i], element, steps[i]), element, literal->m_values[i]->m_span));
    }
    run_in_order(operand_list(*out), steps);
    return out;
}

ExprPtr Lowerer::lower_array_method(const CallExpr* call) {
    const auto* member = fast_cast<const MemberExpr*>(call->m_callee);
    if (member == nullptr || m_checker->find_resolved_call(call) != nullptr) return nullptr;
    const std::string method = name_of(member->m_member);
    if (const StaticType* receiver = m_checker->type_of(member->m_object)) {
        while (receiver->m_kind == StaticType::Kind::Reference && receiver->m_pointee) receiver = receiver->m_pointee.get();
        if (receiver->m_kind == StaticType::Kind::Array && receiver->m_simd && method != "len" && method != "data" && method != "asSpan" &&
            method != "iter" && method != "constIter" && method != "walk" && method != "walkConst")
            return lower_simd_method(call, member, method);
    }
    if (method != "len" && method != "data" && method != "asSpan" && method != "iter" && method != "constIter" && method != "walk" && method != "walkConst") return nullptr;
    // only an array: the type the checker found for the object when it checked the call
    const StaticType* held = m_checker->type_of(member->m_object);
    if (held == nullptr) return nullptr;
    while (held->m_kind == StaticType::Kind::Reference && held->m_pointee) held = held->m_pointee.get();
    if (held->m_kind != StaticType::Kind::Array) return nullptr;
    if (!call->m_args.empty()) fail("L0039", "'" + method + "' of an array takes no arguments", call->m_span);
    const StaticType* typed = m_checker->type_of(call);
    const bool constant = typed != nullptr && typed->m_kind == StaticType::Kind::Pointer && typed->m_const;
    return array_builtin(lower_expr(member->m_object, NO_TYPE), method, constant, call);
}

ExprPtr Lowerer::lower_simd_method(const CallExpr* call, const MemberExpr* member, const std::string& method) {
    ExprPtr object = lower_expr(member->m_object, NO_TYPE);
    if (ty(object->m_type).m_kind == TypeKind::Reference) {
        const TypeId referred = ty(object->m_type).m_inner;
        object = wrap_one(ExprKind::Deref, referred, std::move(object));
    }
    const TypeId type = object->m_type;
    const TypeId lane = ty(type).m_inner;
    const TypeKind kind = ty(lane).m_kind;
    const std::string spelled = "'" + method + "' of '" + m_module.m_types.text(type) + "'";
    const bool compare = method == "eq" || method == "ne" || method == "lt" || method == "le" || method == "gt" || method == "ge";
    const bool reduce = method == "reduceAdd" || method == "reduceMin" || method == "reduceMax";
    const bool reduce_bits = method == "reduceAnd" || method == "reduceOr" || method == "reduceXor";
    const bool mask = kind == TypeKind::Bool;
    const bool known = (!mask && (compare || reduce)) || (kind == TypeKind::Int && (reduce_bits || method == "rotateLeft")) ||
                       (!mask && method == "rotateLanes") || (mask && (method == "any" || method == "all" || method == "select"));
    if (!known) fail("L0040", spelled + " (there is no such method for these lanes)", call->m_span);
    const size_t wanted = compare || method == "rotateLeft" || method == "rotateLanes" ? 1 : method == "select" ? 2 : 0;
    if (call->m_args.size() != wanted) fail("L0039", spelled + " takes " + std::to_string(wanted) + " argument(s)", call->m_span);
    ExprPtr out = node(ExprKind::SimdOp, reduce || reduce_bits || method == "any" || method == "all" ? lane : type, call->m_span);
    out->m_text = method;
    out->m_operands.push_back(std::move(object));
    if (compare) {
        Type lanes = ty(type);
        lanes.m_inner = bool_type();
        out->m_type = intern(std::move(lanes));
        ExprPtr other = lower_expr(call->m_args[0].m_expr, is_untyped(call->m_args[0].m_expr) ? lane : NO_TYPE);
        if (other->m_type == lane) other = splat(std::move(other), type, call->m_span);
        if (other->m_type != type) fail("L0040", spelled + " compares with '" + m_module.m_types.text(type) + "' or one of its lanes", call->m_span);
        out->m_operands.push_back(std::move(other));
    } else if (method == "rotateLanes") {
        const auto* count = fast_cast<const IntegerLiteralExpr*>(call->m_args[0].m_expr);
        if (count == nullptr) fail("L0040", spelled + " takes a literal number of lanes", call->m_span);
        out->m_int = static_cast<int64_t>(static_cast<uint64_t>(count->m_value) % ty(type).m_length);
    } else if (method == "rotateLeft") {
        ExprPtr amount = lower_expr(call->m_args[0].m_expr, is_untyped(call->m_args[0].m_expr) ? lane : NO_TYPE);
        if (ty(amount->m_type).m_kind != TypeKind::Int) fail("L0040", spelled + " takes an integer", call->m_span);
        out->m_operands.push_back(splat(std::move(amount), type, call->m_span));
    } else if (method == "select") {
        ExprPtr first = lower_expr(call->m_args[0].m_expr, NO_TYPE);
        const TypeId picked = first->m_type;
        if (ty(picked).m_kind != TypeKind::Array || !ty(picked).m_simd || ty(picked).m_length != ty(type).m_length)
            fail("L0040", spelled + " picks between two 'Simd' values of " + std::to_string(ty(type).m_length) + " lanes", call->m_span);
        ExprPtr second = lower_expr(call->m_args[1].m_expr, picked);
        if (second->m_type != picked) fail("L0040", spelled + " picks between two values of one type", call->m_span);
        out->m_type = picked;
        out->m_operands.push_back(std::move(first));
        out->m_operands.push_back(std::move(second));
    }
    return out;
}

ExprPtr Lowerer::array_builtin(ExprPtr object, const std::string& method, bool constant, const CallExpr* call) {
    if (ty(object->m_type).m_kind == TypeKind::Reference || ty(object->m_type).m_kind == TypeKind::Pointer) {
        const TypeId array = ty(object->m_type).m_inner;
        object = wrap_one(ExprKind::Deref, array, std::move(object));
    }
    if (ty(object->m_type).m_kind != TypeKind::Array) fail("L0040", "'" + method + "' of '" + m_module.m_types.text(object->m_type) + "', which is not an array", call->m_span);
    const TypeId element = ty(object->m_type).m_inner;
    const uint64_t length = ty(object->m_type).m_length;
    const auto count = [&] {
        ExprPtr n = node(ExprKind::IntLit, prim("usize"), call->m_span);
        n->m_int = static_cast<int64_t>(length);
        return n;
    };
    if (method == "len") return count();
    // the address of the first element
    ExprPtr first = node(ExprKind::Index, element, call->m_span);
    first->m_operands.push_back(std::move(object));
    first->m_operands.push_back(widen_index(node(ExprKind::IntLit, prim("usize"), call->m_span)));
    if (method == "data") {
        // `*T`, or `*const T` where the checker found the array read-only (a `const` variable, through `&const`)
        return wrap_one(ExprKind::AddrOf, view(TypeKind::Pointer, constant, element), std::move(first));
    }
    const bool read_only = method == "constIter" || method == "walkConst";
    const TypeId pointer = view(TypeKind::Pointer, read_only, element);
    ExprPtr data = wrap_one(ExprKind::AddrOf, pointer, std::move(first));
    const bool walk = method == "walk" || method == "walkConst";   // a `View<Walk<*T>, *T>` of the elements: `Walk<P>::over(data, N)`
    const char* class_name = method == "asSpan" ? "Span" : method == "iter" ? "Iter" : walk ? "Walk" : "ConstIter";
    const ClassDeclNode* cls = m_pass0->find_class(StringInterner::get().intern(class_name));
    if (cls == nullptr) fail("L0040", "'" + method + "' of an array makes a '" + class_name + "', which needs '#import @std:core;'", call->m_span);
    const TypeId made = instance_of(cls, {walk ? pointer : element});
    const char* maker = method == "asSpan" ? "fromParts" : "over";
    const auto found = std::ranges::find_if(cls->m_methods, [&](const FunctionDeclNode* fn) { return name_of(fn->m_name) == maker; });
    if (found == cls->m_methods.end()) fail("L0040", std::string("'") + class_name + "' has no '" + maker + "'", call->m_span);
    ExprNode* data_arg = prelowered(std::move(data), call->m_span);
    ExprNode* count_arg = prelowered(count(), call->m_span);
    return construct_with(*found, made, std::vector<ExprNode*>{data_arg, count_arg}, call->m_span);
}

ExprPtr Lowerer::lower_struct_literal(const StructLiteralExpr* literal, TypeId expected) {
    if (literal->m_type != nullptr && literal->m_type->m_kind == TypeNodeKind::Array) return lower_array_literal(literal, lower_type(literal->m_type));   // `@list(...)`
    if (literal->m_type == nullptr && expected != NO_TYPE) {
        const TypeId target = ty(expected).m_kind == TypeKind::Optional ? ty(expected).m_inner : expected;
        if (ty(target).m_kind == TypeKind::Array) return lower_array_literal(literal, target);
    }
    TypeId type = NO_TYPE;
    if (literal->m_type != nullptr) {
        type = lower_type(literal->m_type);
    } else {
        // `{ ... }` without a type: the type of the place it goes to (a list element, an argument, an assignment, a `return`)
        type = expected;
        if (type != NO_TYPE && ty(type).m_kind == TypeKind::Optional) type = ty(type).m_inner;   // wrapped by the place
        if (type == NO_TYPE) {
            fail("L0041", "braces without a type take the type of the place they go to, and nothing gives one here: write the type before them, e.g. 'Point { 1, 2 }'", literal->m_span);
        }
        if (ty(type).m_kind != TypeKind::Named || !lookup_class(type).has_value()) {
            fail("L0041", "braces cannot build a '" + m_module.m_types.text(type) + "'", literal->m_span);
        }
    }
    const ClassView cls = class_view(type, literal->m_span);
    if (literal->m_type == nullptr && name_of(cls.m_decl->m_name) == "InitList") {
        // a parameter `items: InitList<T>` (`map.update({ ... })`): the braces are the list itself
        const auto* call = fast_cast<const CallExpr*>(literal->m_list);
        if (call == nullptr || call->m_args.size() != 1) fail("L0041", "an 'InitList' is a list of values in braces: '{ a, b }', not named fields", literal->m_span);
        return lower_list_items(static_cast<const IntrinsicCallExpr*>(call->m_args.front().m_expr), type);
    }
    if (literal->m_list != nullptr && list_constructor(cls.m_decl) != nullptr) {
        if (literal->m_type == nullptr) m_call_owner[static_cast<const CallExpr*>(literal->m_list)] = ForcedCall{type, list_constructor(cls.m_decl)};
        return lower_expr(literal->m_list, type);
    }
    if (literal->m_type == nullptr) {
        // the rules the checker applies to `Type { ... }` where the type is written (in its own code, private fields are seen too)
        const std::string text = m_module.m_types.text(type);
        const bool has_ctor = std::ranges::any_of(cls.m_decl->m_methods, [](const FunctionDeclNode* method) { return method->m_is_ctor; });
        if (has_ctor && !cls.m_decl->m_fields_ctor) {
            fail("L0041", "'" + text + "' is built by its constructors, not by braces" + (literal->m_values.empty() ? "" : " (and it has no list constructor '~From<InitList<T>>')"), literal->m_span);
        }
        if (std::ranges::any_of(cls.m_decl->m_methods, [](const FunctionDeclNode* method) { return method->m_is_dtor; })) {
            fail("L0041", "'" + text + "' has a destructor, so braces without its type cannot build it: write '" + text + " { ... }' in its own code", literal->m_span);
        }
        for (const ParameterDecl& field : cls.m_decl->m_fields) {
            if (!field.m_is_pub) fail("L0041", "braces without a type fill only public fields, and '" + name_of(field.m_name) + "' of '" + text + "' is not: write the type before them", literal->m_span);
        }
    }
    ExprPtr out = node(ExprKind::StructLit, type, literal->m_span);
    std::vector<Steps> steps(cls.m_decl->m_fields.size());   // one per operand
    size_t next_value = 0;   // `{ 1, 2 }`: the values fill the fields that exist in this instance, in order
    for (const ParameterDecl& field : cls.m_decl->m_fields) {
        const TypeId declared = field_type(cls, field);
        const ExprNode* value = nullptr;
        SourceSpan span = literal->m_span;
        if (!literal->m_values.empty()) {
            if (!(field.m_where != nullptr && declared == absent_type()) && next_value < literal->m_values.size()) {
                value = literal->m_values[next_value++];
                span = value->m_span;
            }
        } else {
            for (const FieldInit& candidate : literal->m_fields) {
                if (candidate.m_name == field.m_name) {
                    value = candidate.m_value;
                    span = candidate.m_span;
                }
            }
        }
        if (field.m_where != nullptr && declared == absent_type()) {
            if (value != nullptr) require_present(cls, field, span);   // fails: the instance has no such field
            out->m_operands.push_back(node(ExprKind::StructLit, declared, literal->m_span));
            continue;
        }
        if (value != nullptr) {
            out->m_operands.push_back(coerce(lower_operand(value, declared, steps[out->m_operands.size()]), declared, span));
        } else if (ty(declared).m_kind == TypeKind::Optional) {
            out->m_operands.push_back(node(ExprKind::NullLit, declared, literal->m_span));   // an omitted optional field starts as null
        } else {
            fail("L0016", "missing " + std::string(literal->m_values.empty() ? "initializer" : "value") + " for field '" + name_of(field.m_name) + "'", literal->m_span);
        }
    }
    if (next_value < literal->m_values.size()) {
        fail("L0016", "'" + m_module.m_types.text(type) + "' has fewer fields than the " + std::to_string(literal->m_values.size()) + " values in braces",
             literal->m_values[next_value]->m_span);
    }
    run_in_order(operand_list(*out), steps);
    return out;
}

/// `c ? a : b`: a Select whose two sides have one type. Without a type from the context, a side that is not a literal or `null`
/// decides it (`c ? x : 0` has the type of `x`), and a `null` or optional side makes it an optional.
ExprPtr Lowerer::lower_choice(const IntrinsicCallExpr* pick, TypeId expected) {
    const SourceSpan span = pick->m_span;
    ExprPtr condition = as_condition(lower_expr(pick->m_args[0], bool_type()), pick->m_args[0]->m_span);
    const PreludeScope one_side(*this, nullptr);   // only one side runs: nothing a side needs may run before the choice
    const auto adapts = [](const ExprNode* side) {
        if (const auto* unary = fast_cast<const UnaryExpr*>(side); unary != nullptr && unary->m_op == TokenKind::Minus) side = unary->m_operand;
        return fast_cast<const IntegerLiteralExpr*>(side) != nullptr || fast_cast<const FloatLiteralExpr*>(side) != nullptr ||
               fast_cast<const NullLiteralExpr*>(side) != nullptr;
    };
    ExprPtr sides[2];
    TypeId result = expected;
    if (result == NO_TYPE) {
        const size_t lead = (adapts(pick->m_args[1]) && !adapts(pick->m_args[2])) || fast_cast<const NullLiteralExpr*>(pick->m_args[1]) != nullptr ? 1 : 0;
        sides[lead] = lower_expr(pick->m_args[1 + lead], NO_TYPE);
        result = sides[lead]->m_type;
        const bool never = ty(result).m_kind == TypeKind::Never;   // `c ? x : fail()`: the other side decides
        const ExprNode* other = pick->m_args[2 - lead];
        if (!never && fast_cast<const NullLiteralExpr*>(other) != nullptr && ty(result).m_kind != TypeKind::Optional) result = optional_of(result);
        sides[1 - lead] = lower_expr(other, never ? NO_TYPE : result);
        const TypeId second = sides[1 - lead]->m_type;
        if (never || (ty(second).m_kind == TypeKind::Optional && ty(result).m_kind != TypeKind::Optional)) result = second;
    } else {
        sides[0] = lower_expr(pick->m_args[1], result);
        sides[1] = lower_expr(pick->m_args[2], result);
    }
    if (ty(result).m_kind == TypeKind::Void) fail("L0014", "a '?:' whose sides give no value", span);
    ExprPtr out = node(ExprKind::Select, result, span);
    out->m_operands.push_back(std::move(condition));
    for (size_t i = 0; i < 2; ++i) {
        if (ty(sides[i]->m_type).m_kind != TypeKind::Never) sides[i] = coerce(std::move(sides[i]), result, pick->m_args[1 + i]->m_span);
        out->m_operands.push_back(std::move(sides[i]));
    }
    return out;
}

/// `opt!`: the value of the optional, or the program stops; an optional the checker already narrowed is its value as it is.
ExprPtr Lowerer::lower_must_unwrap(const IntrinsicCallExpr* must) {
    ExprPtr value = lower_expr(must->m_args.front(), NO_TYPE);
    if (ty(value->m_type).m_kind == TypeKind::Reference && ty(ty(value->m_type).m_inner).m_kind == TypeKind::Optional) {
        value = wrap_one(ExprKind::Deref, ty(value->m_type).m_inner, std::move(value));   // `r!` with `r: &(T?)`: the optional it names
    }
    if (ty(value->m_type).m_kind != TypeKind::Optional) return value;
    const TypeId inner = ty(value->m_type).m_inner;
    ExprPtr out = wrap_one(ExprKind::Unwrap, inner, std::move(value));
    out->m_index = 1;
    out->m_span = must->m_span;
    return out;
}

ExprPtr Lowerer::lower_tuple(const IntrinsicCallExpr* tuple, TypeId expected) {
    // The place's tuple type, when it has one of this size, gives each element its type (`var t: (i64, f64) = (1, 2.5);`).
    if (expected != NO_TYPE && ty(expected).m_kind == TypeKind::Optional) expected = ty(expected).m_inner;
    const bool typed = expected != NO_TYPE && ty(expected).m_kind == TypeKind::Tuple && ty(expected).m_params.size() == tuple->m_args.size();
    const std::vector<TypeId> wanted = typed ? ty(expected).m_params : std::vector<TypeId>{};
    ExprPtr out = node(ExprKind::StructLit, NO_TYPE, tuple->m_span);
    std::vector<Steps> steps(tuple->m_args.size());
    Type type;
    type.m_kind = TypeKind::Tuple;
    type.m_const = typed && ty(expected).m_const;
    for (size_t i = 0; i < tuple->m_args.size(); ++i) {
        const ExprNode* element = tuple->m_args[i];
        ExprPtr value = lower_operand(element, typed ? wanted[i] : NO_TYPE, steps[i]);
        if (typed) value = coerce(std::move(value), wanted[i], element->m_span);
        type.m_params.push_back(value->m_type);
        out->m_operands.push_back(std::move(value));
    }
    out->m_type = intern(std::move(type));
    run_in_order(operand_list(*out), steps);
    return out;
}

} // namespace fool::hir::lower_detail

namespace fool::hir::lower_detail {

TypeId Lowerer::unit_type() {
    Type unit;
    unit.m_kind = TypeKind::Tuple;
    return intern(std::move(unit));
}

TypeId Lowerer::frame_type(const std::string& name, TypeId output, const FunctionDeclNode* decl) {
    Type frame;
    frame.m_kind = TypeKind::Frame;
    frame.m_name = StringInterner::get().intern(name);
    frame.m_module = decl != nullptr ? decl->m_module : INVALID_SYMBOL_ID;   // `left::run` and `right::run` are two frames
    frame.m_inner = output;
    const TypeId id = intern(std::move(frame));
    m_frames[id] = decl;
    return id;
}

TypeId Lowerer::poll_type(TypeId output, SourceSpan span) {
    const EnumDeclNode* poll = m_pass0->find_enum(StringInterner::get().intern("Poll"));
    const ClassDeclNode* context = m_pass0->find_class(StringInterner::get().intern("Context"));
    if (poll == nullptr || context == nullptr) {
        fail("L0042", "async code needs '#import @std:async;' (or '#import @std:async:future;'): 'Poll' and 'Context' come from there", span);
    }
    return enum_type(poll, span, {ty(output).m_kind == TypeKind::Void ? unit_type() : output});
}

ExprPtr Lowerer::lower_await(const UnaryExpr* unary) {
    // `await f`: the future moves into a hidden variable of the frame, then it is polled there until it is ready (the MIR builder
    // makes the loop: poll, and on Pending remember where to come back, and return Pending)
    if (m_fn == nullptr || !m_fn->m_async) fail("L0043", "'await' outside an async fn", unary->m_span);
    ExprPtr future = to_value(lower_expr(unary->m_operand, NO_TYPE));
    const TypeId future_type = future->m_type;
    const Type shape = ty(future_type);
    const LocalId held = declare(StringInterner::get().intern("<future " + std::to_string(m_await_count++) + ">"), future_type, true, false);
    ExprPtr address = wrap_one(ExprKind::AddrOf, view(TypeKind::Reference, false, future_type), local_read(held, unary->m_span));
    TypeId output = NO_TYPE;
    ExprPtr poll;
    if (shape.m_kind == TypeKind::Frame) {
        // the async fn's own poll: `<name>#poll(&frame, cx)`
        output = shape.m_inner;
        const auto decl = m_frames.find(future_type);
        poll = node(ExprKind::Call, poll_type(output, unary->m_span), unary->m_span);
        poll->m_callee = decl != m_frames.end() ? decl->second : nullptr;
        poll->m_text = name_of(shape.m_name);
        poll->m_op = TokenKind::KwAwait;   // marks the call of a frame's poll
        poll->m_operands.push_back(std::move(address));
        poll->m_operands.push_back(local_read(m_fn->m_cx, unary->m_span));
    } else {
        // a hand-written future: its method `poll(this &self, cx: &Context) -> Poll<T>`
        const ClassInfo* info = shape.m_kind == TypeKind::Named ? m_module.find_class(shape) : nullptr;
        const ClassDeclNode* cls = info != nullptr ? info->m_decl : nullptr;
        const FunctionDeclNode* method = cls != nullptr ? m_pass0->find_method(cls, StringInterner::get().intern("poll")) : nullptr;
        if (method == nullptr) fail("L0043", "'await' of '" + m_module.m_types.text(future_type) + "', which has no 'poll' method", unary->m_span);
        const FunctionDeclNode* callee = method;
        Bindings bindings;
        std::string display = canonical_name(method, cls);
        if (!cls->m_type_params.empty()) {
            // a generic future (`Join2<A, B>`): its poll is instantiated for this instance
            callee = find_definition(method);
            if (callee == nullptr) fail("L0043", "the 'poll' of '" + name_of(cls->m_name) + "' has no definition", unary->m_span);
            for (size_t k = 0; k < cls->m_type_params.size() && k < info->m_args.size(); ++k) bindings[cls->m_type_params[k].m_name] = info->m_args[k];
            display = m_module.m_types.text(future_type) + "::" + name_of(method->m_name);
            request_instance(callee, cls, bindings, future_type, display, unary->m_span);
        } else if (!method->m_has_body) {
            if (const FunctionDeclNode* definition = find_definition(method)) callee = definition;
        }
        TypeId result = NO_TYPE;
        {
            const ContextScope context(*this, callee);
            const SubstScope scope(*this, bindings);
            result = lower_type(callee->m_return_type);
        }
        const EnumInfo* poll_info = m_module.find_enum(ty(result));
        if (poll_info == nullptr || poll_info->m_args.size() != 1) fail("L0043", "the 'poll' of '" + name_of(cls->m_name) + "' must return 'Poll<T>'", unary->m_span);
        output = poll_info->m_args[0];
        poll = node(ExprKind::Call, result, unary->m_span);
        poll->m_callee = callee;
        poll->m_text = display;
        poll->m_name = method->m_name;
        poll->m_operands.push_back(std::move(address));
        poll->m_operands.push_back(local_read(m_fn->m_cx, unary->m_span));
    }
    if (output == unit_type()) output = void_type();
    ExprPtr out = node(ExprKind::Await, output, unary->m_span);
    out->m_local = held;
    out->m_index = m_fn->m_ready;
    out->m_operands.push_back(std::move(future));
    out->m_operands.push_back(std::move(poll));
    return out;
}

} // namespace fool::hir::lower_detail
