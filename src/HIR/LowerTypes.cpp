//
// AST -> HIR lowering (split out of Lower.cpp).
//

/**
 * @file LowerTypes.cpp
 * @brief Lowerer: namespaces, types, computed types (`@type_of`, type functions) and enums.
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

SymbolID Lowerer::current_namespace() const {
    return m_fn != nullptr && m_fn->m_decl != nullptr ? m_fn->m_decl->m_namespace : INVALID_SYMBOL_ID;
}

std::string Lowerer::namespaced(SymbolID ns, SymbolID name) {
    return ns == INVALID_SYMBOL_ID ? name_of(name) : name_of(ns) + "::" + name_of(name);
}

SymbolID Lowerer::global_key(const VarDeclNode* var) {
    if (var->m_namespace == INVALID_SYMBOL_ID) return var->m_name;
    return StringInterner::get().intern(namespaced(var->m_namespace, var->m_name));
}

TypeId Lowerer::simple(TypeKind kind) {
    Type type;
    type.m_kind = kind;
    return intern(std::move(type));
}

TypeId Lowerer::named(SymbolID name, SymbolID module) {
    Type type;
    type.m_kind = TypeKind::Named;
    type.m_name = name;
    type.m_module = module;
    return intern(std::move(type));
}

TypeId Lowerer::named_in_scope(SymbolID name, const ClassDeclNode* owner) {
    const DeclNode* decl = owner != nullptr && owner->m_name == name ? owner : static_cast<const DeclNode*>(m_pass0->find_class(name));
    if (decl == nullptr) decl = m_pass0->find_enum(name);
    // Not visible here (a string literal in a generic lowered in the importer's context): the module that declares it among the
    // loaded ones, so the type is the same one its own module's signatures name.
    for (auto context = m_contexts.rbegin(); decl == nullptr && context != m_contexts.rend(); ++context) {
        if (context->m_pass0 == nullptr) continue;
        decl = context->m_pass0->find_local_class(name);
        if (decl == nullptr) decl = context->m_pass0->find_local_enum(name);
    }
    return named(name, decl != nullptr ? decl->m_module : INVALID_SYMBOL_ID);
}

TypeId Lowerer::view(TypeKind kind, bool is_const, TypeId inner) {
    Type type;
    type.m_kind = kind;
    type.m_const = is_const;
    type.m_inner = inner;
    return intern(std::move(type));
}

TypeId Lowerer::optional_of(TypeId inner) {
    Type type;
    type.m_kind = TypeKind::Optional;
    type.m_inner = inner;
    return intern(std::move(type));
}

std::optional<TypeId> Lowerer::primitive(std::string_view name) {
    Type type;
    const unsigned pointer_bits = m_pass0->target().m_pointer_width;
    if (name == "bool") { type.m_kind = TypeKind::Bool; return intern(std::move(type)); }
    if (name == "void") { type.m_kind = TypeKind::Void; return intern(std::move(type)); }
    const auto integer = [&](unsigned bits, bool is_signed) {
        type.m_kind = TypeKind::Int;
        type.m_bits = bits;
        type.m_signed = is_signed;
        type.m_name = StringInterner::get().intern(name);
        return std::optional<TypeId>(intern(std::move(type)));
    };
    const auto real = [&](unsigned bits) {
        type.m_kind = TypeKind::Float;
        type.m_bits = bits;
        type.m_signed = true;
        type.m_name = StringInterner::get().intern(name);
        return std::optional<TypeId>(intern(std::move(type)));
    };
    if (name == "i8") return integer(8, true);
    if (name == "i16") return integer(16, true);
    if (name == "i32") return integer(32, true);
    if (name == "i64") return integer(64, true);
    if (name == "i128") return integer(128, true);
    if (name == "isize") return integer(pointer_bits, true);
    if (name == "u8") return integer(8, false);
    if (name == "u16") return integer(16, false);
    if (name == "u32") return integer(32, false);
    if (name == "u64") return integer(64, false);
    if (name == "u128") return integer(128, false);
    if (name == "usize") return integer(pointer_bits, false);
    if (name == "char8") return integer(8, false);    // a UTF-8 code unit: an 8-bit unsigned integer that is a distinct type
    if (name == "char") return integer(32, false);    // a Unicode scalar value
    if (name == "f32") return real(32);
    if (name == "f64") return real(64);
    return std::nullopt;
}

TypeId Lowerer::lower_type(const TypeNode* node) {
    if (node == nullptr) return void_type();
    switch (node->m_kind) {
        case TypeNodeKind::Never: return simple(TypeKind::Never);
        case TypeNodeKind::Pointer: return view(TypeKind::Pointer, node->m_is_const, lower_type(node->m_inner));
        case TypeNodeKind::Reference: return view(TypeKind::Reference, node->m_is_const, lower_type(node->m_inner));
        case TypeNodeKind::Optional: return optional_of(lower_type(node->m_inner));
        case TypeNodeKind::Function: {
            Type type;
            type.m_kind = TypeKind::Function;
            type.m_const = node->m_is_const;   // `@extern("C") fn(...)`: a C function pointer
            for (const TypeNode* param : node->m_param_types) type.m_params.push_back(lower_type(param));
            type.m_inner = lower_type(node->m_inner);
            if (type.m_const) {
                // C passes these the same way Fool does: integers, floats, pointers (and C function pointers); nothing by value
                const auto c_passable = [this](TypeId id, bool result) {
                    const Type& t = ty(id);
                    if (t.m_kind == TypeKind::Int || t.m_kind == TypeKind::Float || t.m_kind == TypeKind::Pointer || t.m_kind == TypeKind::Reference) return true;
                    if (t.m_kind == TypeKind::Function) return t.m_const;
                    if (t.m_kind == TypeKind::Optional) { const Type& inner = ty(t.m_inner); return inner.m_kind == TypeKind::Pointer || (inner.m_kind == TypeKind::Function && inner.m_const); }
                    return result && t.m_kind == TypeKind::Void;
                };
                for (const TypeId param : type.m_params) {
                    if (!c_passable(param, false)) fail("L0067", "a C function pointer takes integers, floats and pointers ('" + m_module.m_types.text(param) + "' is not one; for a flag use 'i32' or 'u8')", node->m_span);
                }
                if (!c_passable(type.m_inner, true)) fail("L0067", "a C function pointer returns an integer, a float, a pointer or nothing ('" + m_module.m_types.text(type.m_inner) + "' is not one)", node->m_span);
            }
            return intern(std::move(type));
        }
        case TypeNodeKind::Tuple: {
            Type type;
            type.m_kind = TypeKind::Tuple;
            type.m_const = node->m_is_const;
            for (const TypeNode* element : node->m_param_types) type.m_params.push_back(lower_type(element));
            return intern(std::move(type));
        }
        case TypeNodeKind::Array: {
            if (node->m_array_length == 0) fail("L0067", "the length of the array type '" + type_to_string(node) + "' is not a known constant", node->m_span);
            Type type;
            type.m_kind = TypeKind::Array;
            type.m_inner = lower_type(node->m_inner);
            type.m_length = node->m_array_length;
            type.m_simd = node->m_is_simd;
            if (type.m_simd) {
                const Type& lane = ty(type.m_inner);
                if (lane.m_kind != TypeKind::Bool && lane.m_kind != TypeKind::Float && (lane.m_kind != TypeKind::Int || lane.m_bits > 64 || lane.m_name == INVALID_SYMBOL_ID || name_of(lane.m_name).starts_with("char")))
                    fail("L0067", "the lanes of a 'Simd' are integers up to 64 bits or 'f32' / 'f64', not '" + m_module.m_types.text(type.m_inner) + "'", node->m_span);
                if (lane.m_kind == TypeKind::Float && lane.m_bits > 64) fail("L0067", "the lanes of a 'Simd' are at most 'f64'", node->m_span);
            }
            if (ty(type.m_inner).m_kind == TypeKind::Void || ty(type.m_inner).m_kind == TypeKind::Never) fail("L0067", "an array of '" + m_module.m_types.text(type.m_inner) + "' holds nothing", node->m_span);
            return intern(std::move(type));
        }
        case TypeNodeKind::TypeOf: return lower_type_of(node);
        case TypeNodeKind::Intrinsic: return lower_type_function(node);
        case TypeNodeKind::Path: break;
    }
    if (node->m_path.empty()) fail("L0067", "empty type path", node->m_span);
    const SymbolID last = node->m_path.back();
    const std::string text = name_of(last);
    if (node->m_expr != nullptr) {
        // `Ts[1]`: the second type of the pack in this instance (the same inside `@for`, where `Ts` itself is each type in turn)
        const SymbolID element = pack_element(last, pack_index(node->m_expr, text, pack_size(last)));
        if (const auto bound = m_subst.find(element); bound != m_subst.end()) return bound->second;
        fail("L0101", "'" + type_to_string(node) + "' indexes a type pack, and '" + text + "' is not the type pack of this function", node->m_span);
    }
    if (node->m_path.size() == 1 && node->m_generic_args.empty()) {
        if (const auto bound = m_subst.find(last); bound != m_subst.end()) return bound->second;   // a type argument in force
        if (const auto builtin = primitive(text)) return *builtin;
    }
    if (const ClassDeclNode* cls = m_pass0->find_class(last, node->m_decl_module)) {
        if (cls->m_type_params.empty()) {
            if (!node->m_generic_args.empty()) fail("L0067", "type '" + text + "' is not generic", node->m_span);
            register_class(cls, last, {});
            return named(last, cls->m_module);
        }
        return instance_of(cls, lower_type_arguments(cls, cls->m_type_params, node->m_generic_args, text, node->m_span));
    }
    if (const EnumDeclNode* en = m_pass0->find_enum(last, node->m_decl_module)) {
        if (en->m_type_params.empty() && !node->m_generic_args.empty()) fail("L0067", "type '" + text + "' is not generic", node->m_span);
        if (en->m_type_params.empty()) return enum_type(en, node->m_span);
        const std::vector<TypeId> args = lower_type_arguments(en, en->m_type_params, node->m_generic_args, text, node->m_span);
        return enum_type(en, node->m_span, args);
    }
    if (m_pass0->find_interface(last) != nullptr) fail("L0067", "interface type '" + text + "' (interface views are not lowerable yet)", node->m_span);
    fail("L0067", "cannot resolve type '" + text + "' (generic parameters and types of modules that are not loaded are not lowerable yet)", node->m_span);
}

TypeId Lowerer::signature_receiver_type(const FunctionDeclNode* decl) {
    if (m_signature_self != NO_TYPE) return m_signature_self;
    SymbolID owner = decl->m_owner;
    if (owner == INVALID_SYMBOL_ID) {
        if (const auto found = m_method_owner.find(decl); found != m_method_owner.end()) owner = found->second->m_name;
    }
    if (owner == INVALID_SYMBOL_ID) fail("L0068", "'@type_of' in the signature of a method without an owner type", decl->m_span);
    const auto found = m_method_owner.find(decl);
    return named_in_scope(owner, found != m_method_owner.end() ? found->second : nullptr);
}

std::optional<bool> Lowerer::place_is_const(const Expr& e) const {
    switch (e.m_kind) {
        case ExprKind::Local: return !m_fn->m_locals[e.m_local].m_mutable;
        case ExprKind::Global: return false;
        case ExprKind::Field:
        case ExprKind::Index: {
            if (e.m_operands.empty()) return std::nullopt;
            const Type& base = ty(e.m_operands.front()->m_type);
            if (base.m_kind == TypeKind::Pointer || base.m_kind == TypeKind::Reference) return base.m_const;
            return place_is_const(*e.m_operands.front());
        }
        case ExprKind::Deref: {
            if (e.m_operands.empty()) return std::nullopt;
            const Type& view_type = ty(e.m_operands.front()->m_type);
            return view_type.m_const;
        }
        default: return std::nullopt;
    }
}

std::optional<int64_t> Lowerer::fold_constant(const Expr& e) const {
    // An integer is kept as its bits, cut to its type; an unsigned one is compared and divided as unsigned.
    const auto cut = [&](int64_t bits) -> int64_t {
        const Type& type = ty(e.m_type);
        if (type.m_kind != TypeKind::Int || type.m_bits == 0) return bits;
        return ConstValue::from_bits(static_cast<uint64_t>(bits), type.m_bits, type.m_signed).m_int;
    };
    const auto wrapping = [&](uint64_t bits) { return cut(static_cast<int64_t>(bits)); };
    switch (e.m_kind) {
        case ExprKind::IntLit:
        case ExprKind::BoolLit: return e.m_int;
        case ExprKind::Convert:
        case ExprKind::Cast: {
            if (e.m_kind == ExprKind::Cast && (e.m_cast == CastKind::Try || e.m_cast == CastKind::Must)) return std::nullopt;   // checked when the program runs
            const auto operand = e.m_operands.empty() ? std::nullopt : fold_constant(*e.m_operands.front());
            return operand ? std::optional(cut(*operand)) : std::nullopt;
        }
        case ExprKind::Unary: {
            if (e.m_operands.empty()) return std::nullopt;
            const auto operand = fold_constant(*e.m_operands.front());
            if (!operand) return std::nullopt;
            if (e.m_op == TokenKind::Bang) return *operand == 0 ? 1 : 0;
            if (e.m_op == TokenKind::Tilde) return cut(~*operand);
            if (e.m_op == TokenKind::Minus) return wrapping(0 - static_cast<uint64_t>(*operand));
            return std::nullopt;
        }
        case ExprKind::Binary: {
            if (e.m_operands.size() != 2) return std::nullopt;
            const auto a = fold_constant(*e.m_operands[0]);
            const auto b = fold_constant(*e.m_operands[1]);
            if (!a || !b) return std::nullopt;
            const Type& operands = ty(e.m_operands[0]->m_type);
            const bool is_unsigned = operands.m_kind == TypeKind::Int && !operands.m_signed;
            const auto ua = static_cast<uint64_t>(*a);
            const auto ub = static_cast<uint64_t>(*b);
            switch (e.m_op) {
                case TokenKind::EqualEqual: return *a == *b;
                case TokenKind::ExclaimEqual: return *a != *b;
                case TokenKind::Less: return is_unsigned ? ua < ub : *a < *b;
                case TokenKind::LessEqual: return is_unsigned ? ua <= ub : *a <= *b;
                case TokenKind::Greater: return is_unsigned ? ua > ub : *a > *b;
                case TokenKind::GreaterEqual: return is_unsigned ? ua >= ub : *a >= *b;
                case TokenKind::AmpAmp: return (*a != 0 && *b != 0) ? 1 : 0;
                case TokenKind::PipePipe: return (*a != 0 || *b != 0) ? 1 : 0;
                case TokenKind::Plus: return wrapping(ua + ub);
                case TokenKind::Minus: return wrapping(ua - ub);
                case TokenKind::Star: return wrapping(ua * ub);
                case TokenKind::Slash:
                case TokenKind::Percent: {
                    if (*b == 0) return std::nullopt;
                    const bool divide = e.m_op == TokenKind::Slash;
                    if (is_unsigned) return wrapping(divide ? ua / ub : ua % ub);
                    if (*b == -1) return divide ? wrapping(0 - ua) : 0;   // INT64_MIN / -1 is not defined in C++
                    return divide ? *a / *b : *a % *b;
                }
                default: return std::nullopt;
            }
        }
        default: return std::nullopt;
    }
}

TypeId Lowerer::lower_type_of(const TypeNode* node) {
    static constexpr int max_depth = 64;
    if (m_type_of_depth >= max_depth) {
        fail("L0069", "'@type_of' nested more than " + std::to_string(max_depth) + " deep: does the type depend on itself (e.g. 'fn f() -> @type_of(f())')?", node->m_span);
    }
    struct DepthGuard {
        int& m_depth;
        explicit DepthGuard(int& depth) : m_depth(depth) { ++m_depth; }
        ~DepthGuard() { --m_depth; }
    } depth_guard(m_type_of_depth);

    TypeId type = NO_TYPE;
    std::optional<bool> place;
    if (m_signature == nullptr && m_fn != nullptr) {
        // Inside a body: lower into the current function and roll back everything the expression added.
        const size_t locals = m_fn->m_locals.size();
        const size_t pending = m_pending.size();
        const size_t lambdas = m_lambda_count;
        const auto scopes = m_scopes;
        auto restore = [&] {
            m_fn->m_locals.resize(locals);
            m_pending.resize(pending);
            m_lambda_count = lambdas;
            m_scopes = scopes;
        };
        {
            const OnExit undo{restore};   // also when lowering fails
            const ExprPtr value = lower_expr(node->m_expr, NO_TYPE);
            type = value->m_type;
            place = place_is_const(*value);
        }
    } else {
        // In a signature (or a field): a scratch function holding the receiver and the parameters.
        Function scratch;
        Function* const saved_fn = std::exchange(m_fn, &scratch);
        auto saved_scopes = std::exchange(m_scopes, {});
        const bool saved_isolated = std::exchange(m_isolated, false);
        const size_t pending = m_pending.size();
        const size_t lambdas = m_lambda_count;
        const FunctionDeclNode* const signature = m_signature;
        const TypeId signature_self = m_signature_self;
        auto restore = [&] {
            m_fn = saved_fn;
            m_scopes = std::move(saved_scopes);
            m_isolated = saved_isolated;
            m_pending.resize(pending);
            m_lambda_count = lambdas;
            m_signature = signature;
            m_signature_self = signature_self;
        };
        {
            const OnExit undo{restore};   // also when lowering fails
            push_scope();
            if (signature != nullptr) {
                if (signature->m_receiver.m_kind != ReceiverKind::None) {
                    const TypeId self_type = signature_receiver_type(signature);
                    switch (signature->m_receiver.m_kind) {
                        case ReceiverKind::ByValue: declare(signature->m_receiver.m_self_name, self_type, true, true); break;
                        case ReceiverKind::ByConstRef:
                        case ReceiverKind::Deduced: declare(signature->m_receiver.m_self_name, view(TypeKind::Reference, true, self_type), false, true); break;
                        default: declare(signature->m_receiver.m_self_name, view(TypeKind::Reference, false, self_type), true, true); break;
                    }
                }
                for (const ParameterDecl& param : signature->m_params) {
                    if (param.m_type == node) break;   // a parameter's own type sees only the parameters before it
                    const TypeId param_type = lower_type(param.m_type);
                    declare(param.m_name, param_type, !param.m_is_const, true);
                }
            }
            const ExprPtr value = lower_expr(node->m_expr, NO_TYPE);
            type = value->m_type;
            place = place_is_const(*value);
        }
    }
    if (type == NO_TYPE) fail("L0069", "the expression of '@type_of' has no type", node->m_span);
    const Type& result = ty(type);
    if (!node->m_keep_ref) {
        return result.m_kind == TypeKind::Reference ? result.m_inner : type;   // `@type_of`: the value's type, without the reference
    }
    if (result.m_kind == TypeKind::Reference || !place.has_value()) return type;   // already a reference, or not a place: the value
    return view(TypeKind::Reference, *place, type);   // `@ref_type_of` of a place: a reference to it
}

TypeId Lowerer::lower_type_function(const TypeNode* node) {
    const std::string name = node->m_path.empty() ? std::string() : name_of(node->m_path.front());
    const auto& args = node->m_generic_args;
    if (name == "if_type") {
        if (args.size() != 3 || args[0].m_value == nullptr) fail("L0070", "'@if_type' takes a condition and two types", node->m_span);
        const ExprPtr condition = lower_expr(args[0].m_value, bool_type());
        const std::optional<int64_t> value = fold_constant(*condition);
        if (!value.has_value()) {
            fail("L0070", "the condition of '@if_type' must be a constant known at compile time (literals, constants and their operators; "
                 "'@size_of' is not folded yet)", node->m_span);
        }
        return lower_type(*value != 0 ? args[1].m_type : args[2].m_type);
    }
    if (args.empty() || args.front().m_type == nullptr) fail("L0070", "'@" + name + "' needs a type", node->m_span);
    const TypeId first = lower_type(args.front().m_type);
    const Type& type = ty(first);
    if (name == "remove_ref") return type.m_kind == TypeKind::Reference ? type.m_inner : first;
    if (name == "remove_const") {
        if (type.m_kind != TypeKind::Pointer && type.m_kind != TypeKind::Reference) return first;
        return view(type.m_kind, false, type.m_inner);
    }
    if (name == "pointee") {
        if (type.m_kind != TypeKind::Pointer && type.m_kind != TypeKind::Reference) {
            fail("L0070", "'@pointee<" + m_module.m_types.text(first) + ">': the type is not a pointer or a reference", node->m_span);
        }
        return type.m_inner;
    }
    if (name == "result_of") {
        if (type.m_kind != TypeKind::Function) fail("L0070", "'@result_of<" + m_module.m_types.text(first) + ", ...>': the first type is not a function type", node->m_span);
        const TypeId result = type.m_inner;
        const std::vector<TypeId> params = type.m_params;
        if (params.size() != args.size() - 1) {
            fail("L0070", "'@result_of': the function takes " + std::to_string(params.size()) + " argument(s), " + std::to_string(args.size() - 1) + " given",
                 node->m_span);
        }
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i].m_type == nullptr) fail("L0070", "'@result_of' takes types", node->m_span);
            const TypeId given = lower_type(args[i].m_type);
            if (given != params[i - 1]) {
                fail("L0070", "'@result_of': argument " + std::to_string(i) + " is '" + m_module.m_types.text(given) + "', the function takes '" +
                     m_module.m_types.text(params[i - 1]) + "'", node->m_span);
            }
        }
        return result;
    }
    fail("L0070", "unknown type function '@" + name + "'", node->m_span);
}

SymbolID Lowerer::instance_name(SymbolID base, const std::vector<TypeId>& args) {
    std::string text = name_of(base) + "<";
    text += join(args, ", ", [this](TypeId arg) { return m_module.m_types.text(arg); });
    return StringInterner::get().intern(text + ">");
}

const EnumDeclNode* Lowerer::variant_path(const PathExpr* path, size_t& index) const {
    if (path->m_segments.size() != 2) return nullptr;
    const EnumDeclNode* en = m_pass0->find_enum(path->m_segments[0], path->m_decl_module);
    if (en == nullptr) return nullptr;
    if (!path->m_generic_args.empty() && en->m_type_params.empty()) return nullptr;
    for (size_t i = 0; i < en->m_variants.size(); ++i) {
        if (en->m_variants[i].m_name == path->m_segments[1]) {
            index = i;
            return en;
        }
    }
    return nullptr;
}

ExprPtr Lowerer::lower_enum_value(const EnumDeclNode* en, size_t index, const std::vector<CallArg>& args, SourceSpan span, const PathExpr* path, TypeId expected) {
    const std::string full_base = name_of(en->m_name) + "::" + name_of(en->m_variants[index].m_name);
    std::vector<Steps> steps(args.size());
    std::vector<ExprPtr> early(args.size());   // payload values already lowered while inferring type arguments
    TypeId type = NO_TYPE;
    if (en->m_type_params.empty()) {
        type = enum_type(en, span);
    } else {
        std::vector<TypeId> type_args(en->m_type_params.size(), NO_TYPE);
        if (path != nullptr && !path->m_generic_args.empty()) {
            if (path->m_generic_args.size() != type_args.size()) fail("L0071", "generic enum '" + name_of(en->m_name) + "' takes " + std::to_string(type_args.size()) + " type argument(s)", span);
            for (size_t i = 0; i < type_args.size(); ++i) {
                if (path->m_generic_args[i].m_type == nullptr) fail("L0071", "constant generic arguments of '" + name_of(en->m_name) + "' (not lowerable yet)", span);
                type_args[i] = lower_type(path->m_generic_args[i].m_type);
            }
        } else if (expected != NO_TYPE && ty(expected).m_kind == TypeKind::Named) {
            if (const EnumInfo* wanted = m_module.find_enum(ty(expected).m_name); wanted != nullptr && wanted->m_decl == en) type_args = wanted->m_args;
        }
        const EnumVariant& declared = en->m_variants[index];
        if (args.size() == declared.m_payload.size()) {
            for (size_t i = 0; i < args.size(); ++i) {
                const TypeNode* slot = declared.m_payload[i];
                if (slot == nullptr || slot->m_kind != TypeNodeKind::Path || slot->m_path.size() != 1 || !slot->m_generic_args.empty()) continue;
                for (size_t p = 0; p < type_args.size(); ++p) {
                    if (en->m_type_params[p].m_name != slot->m_path[0] || type_args[p] != NO_TYPE || args[i].m_label != INVALID_SYMBOL_ID) continue;
                    early[i] = lower_operand(args[i].m_expr, NO_TYPE, steps[i]);
                    type_args[p] = early[i]->m_type;
                }
            }
        }
        for (size_t p = 0; p < type_args.size(); ++p) {
            if (type_args[p] == NO_TYPE) {
                fail("L0071", "cannot tell the type argument '" + name_of(en->m_type_params[p].m_name) + "' of '" + full_base + "': write '" + name_of(en->m_name) +
                     "<type>::" + name_of(en->m_variants[index].m_name) + "' or give the value a type", span);
            }
        }
        type = enum_type(en, span, type_args);
    }
    const EnumInfo* info = m_module.find_enum(ty(type).m_name);
    const EnumVariantInfo variant = info->m_variants[index];   // a copy: lowering the arguments may register more enums
    const std::string full = name_of(ty(type).m_name) + "::" + name_of(variant.m_name);
    if (args.size() != variant.m_payload.size()) {
        fail("L0071", "variant '" + full + "' takes " + std::to_string(variant.m_payload.size()) + " payload value(s), not " + std::to_string(args.size()), span);
    }
    ExprPtr out = node(ExprKind::EnumLit, type, span);
    out->m_index = index;
    out->m_text = full;
    for (size_t i = 0; i < args.size(); ++i) {
        if (args[i].m_label != INVALID_SYMBOL_ID) fail("L0071", "a labelled payload value of '" + full + "' (not lowerable yet)", args[i].m_span);
        ExprPtr value = early[i] != nullptr ? std::move(early[i]) : lower_operand(args[i].m_expr, variant.m_payload[i], steps[i]);
        out->m_operands.push_back(coerce(std::move(value), variant.m_payload[i], args[i].m_span));
    }
    run_in_order(operand_list(*out), steps);
    return out;
}

TypeId Lowerer::enum_type(const EnumDeclNode* en, SourceSpan span, const std::vector<TypeId>& args) {
    if (args.size() != en->m_type_params.size()) {
        fail("L0072", "generic enum '" + name_of(en->m_name) + "' needs " + std::to_string(en->m_type_params.size()) + " type argument(s)", span);
    }
    const SymbolID name = args.empty() ? en->m_name : instance_name(en->m_name, args);
    const TypeId type = named(name, en->m_module);
    if (m_module.find_enum(name, en->m_module) != nullptr || m_registering.contains(name)) return type;
    m_registering.insert(name);   // a payload may mention the enum itself
    const OnExit undo{[&] { m_registering.erase(name); }};
    EnumInfo info;
    info.m_name = name;
    info.m_decl = en;
    info.m_args = args;
    {
        const EnumValues values = evaluate_enum_values(*en, m_pass0->definitions(), m_pass0->target().m_pointer_width, m_pass0->diagnostics());
        if (!values.m_problems.empty()) fail("L0072", values.m_problems.front().m_message, values.m_problems.front().m_span);
        Bindings bindings;
        for (const auto& [param, arg] : std::views::zip(en->m_type_params, args)) bindings[param.m_name] = arg;
        const SubstScope scope(*this, std::move(bindings));   // the payload types name the enum's own type parameters
        if (en->m_underlying != nullptr) info.m_underlying = lower_type(en->m_underlying);
        info.m_valued = en->m_underlying != nullptr;
        for (const EnumVariant& variant : en->m_variants) info.m_valued = info.m_valued || variant.m_value != nullptr;
        size_t position = 0;
        for (const EnumVariant& variant : en->m_variants) {
            EnumVariantInfo entry;
            entry.m_name = variant.m_name;
            entry.m_value = values.m_values[position++];
            for (const TypeNode* payload : variant.m_payload) {
                const TypeId held = lower_type(payload);
                if (ty(held).m_kind != TypeKind::Void) entry.m_payload.push_back(held);   // `Ok(T)` with `T = void` holds nothing
            }
            info.m_variants.push_back(std::move(entry));
        }
    }
    m_module.m_enums.push_back(std::move(info));
    return type;
}

} // namespace fool::hir::lower_detail
