//
// Created by jmbab on 09-11-2026.
//

/**
 * @file TypeCheckerCasts.cpp
 * @brief Lightweight static types and validation of the named casts
 *        `@static_cast<T>`, `@dynamic_cast<T>`, `@reinterpret_cast<T>` and `@bit_cast<T>`, and the checked number
 *        conversions `x as? T` and `x as! T`.
 *
 * The checker has no full type system yet, so inference is deliberately partial: whenever a type
 * can not be determined (generics, other modules' functions) the corresponding check is skipped
 * instead of guessed.
 */

module;

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

module fool.sema;

namespace fool {

namespace {

std::string_view text_of(SymbolID id) { return StringInterner::get().resolve(id); }

struct Primitive {
    StaticType::Kind m_kind{StaticType::Kind::Unknown};
    unsigned m_bits{0};
    bool m_signed{false};
    bool m_char{false};
};

Primitive primitive_named(std::string_view name, unsigned pointer_width) {
    using Kind = StaticType::Kind;
    if (name == "i8") return {Kind::Int, 8, true};
    if (name == "i16") return {Kind::Int, 16, true};
    if (name == "i32") return {Kind::Int, 32, true};
    if (name == "i64") return {Kind::Int, 64, true};
    if (name == "i128") return {Kind::Int, 128, true};
    if (name == "isize") return {Kind::Int, pointer_width, true};
    if (name == "u8") return {Kind::Int, 8, false};
    if (name == "u16") return {Kind::Int, 16, false};
    if (name == "u32") return {Kind::Int, 32, false};
    if (name == "u64") return {Kind::Int, 64, false};
    if (name == "u128") return {Kind::Int, 128, false};
    if (name == "usize") return {Kind::Int, pointer_width, false};
    if (name == "char8") return {Kind::Int, 8, false, true};    // a UTF-8 code unit
    if (name == "char") return {Kind::Int, 32, false, true};    // a Unicode scalar value
    if (name == "f32") return {Kind::Float, 32, true};
    if (name == "f64") return {Kind::Float, 64, true};
    if (name == "bool") return {Kind::Bool, 8, false};
    if (name == "void") return {Kind::Void, 0, false};
    return {};
}

StaticType make_view(StaticType::Kind kind, bool is_const, StaticType pointee) {
    StaticType view;
    view.m_kind = kind;
    view.m_const = is_const;
    view.m_pointee = std::make_shared<StaticType>(std::move(pointee));
    return view;
}

bool same_type(const StaticType& a, const StaticType& b) {
    if (a.m_kind != b.m_kind) return false;
    switch (a.m_kind) {
        case StaticType::Kind::Int:
        case StaticType::Kind::Float:
            if (a.m_kind == StaticType::Kind::Int && a.m_char != b.m_char) return false;   // a character is not an integer
            if (a.m_literal || b.m_literal) return true; // an untyped literal adapts to the other side
            return a.m_bits == b.m_bits && a.m_signed == b.m_signed;
        case StaticType::Kind::Named: return a.same_nominal(b);
        case StaticType::Kind::Optional:
            return a.m_pointee && b.m_pointee && same_type(*a.m_pointee, *b.m_pointee);
        case StaticType::Kind::Future: return a.m_name == b.m_name;   // the frame of one async fn
        case StaticType::Kind::Array:
            if (a.m_simd != b.m_simd) return false;
            if (a.m_length != 0 && b.m_length != 0 && a.m_length != b.m_length) return false;
            return !a.m_pointee || !b.m_pointee || !a.m_pointee->known() || !b.m_pointee->known() || same_type(*a.m_pointee, *b.m_pointee);
        case StaticType::Kind::Tuple: {
            if (a.m_params.size() != b.m_params.size() || a.m_const != b.m_const) return false;
            for (const auto& [element_a, element_b] : std::views::zip(a.m_params, b.m_params)) {
                if (element_a.known() && element_b.known() && !same_type(element_a, element_b)) return false;
            }
            return true;
        }
        case StaticType::Kind::Function: {
            if (a.m_params.size() != b.m_params.size() || !a.m_pointee || !b.m_pointee || a.m_const != b.m_const) return false;
            for (const auto& [param_a, param_b] : std::views::zip(a.m_params, b.m_params)) {
                // an unknown parameter type (generic, foreign) never makes two signatures differ
                if (param_a.known() && param_b.known() && !same_type(param_a, param_b)) return false;
            }
            return !a.m_pointee->known() || !b.m_pointee->known() || same_type(*a.m_pointee, *b.m_pointee);
        }
        case StaticType::Kind::Pointer:
        case StaticType::Kind::Reference:
            return a.m_const == b.m_const && a.m_pointee && b.m_pointee && same_type(*a.m_pointee, *b.m_pointee);
        default: return true;
    }
}

bool is_pointee_void(const StaticType& view) { return view.m_pointee && view.m_pointee->m_kind == StaticType::Kind::Void; }

} // namespace

// ---------------------------------------------------------------------------------------------
// Static types
// ---------------------------------------------------------------------------------------------

StaticType TypeCheckerPass2::static_type_of(const TypeNode* node) const {
    if (node == nullptr) return {};
    if (node->m_kind == TypeNodeKind::TypeOf || is_inferred_type(node)) {
        // The type check_type_expressions recorded with the names in scope; unknown until then (or inside a generic: after instantiation).
        // A lambda's parameter or result written without a type: what check_lambda inferred for it (unknown: decided when lowered).
        const auto recorded = m_computed_types.find(node);
        return recorded == m_computed_types.end() ? StaticType{} : recorded->second;
    }
    if (node->m_kind == TypeNodeKind::Intrinsic) {
        const std::string_view name = node->m_path.empty() ? std::string_view{} : text_of(node->m_path.front());
        if (node->m_generic_args.empty()) return {};
        const StaticType first = static_type_of(node->m_generic_args.front().m_type);
        if (name == "remove_ref") {
            if (first.m_kind == StaticType::Kind::Reference && first.m_pointee) return *first.m_pointee;
            return first;
        }
        if (name == "remove_const") {
            StaticType copy = first;
            copy.m_const = false;
            return copy;
        }
        if (name == "pointee") {
            if ((first.m_kind == StaticType::Kind::Pointer || first.m_kind == StaticType::Kind::Reference) && first.m_pointee) return *first.m_pointee;
            return {};
        }
        if (name == "result_of") {
            if (first.m_kind == StaticType::Kind::Function && first.m_pointee) return *first.m_pointee;
            return {};
        }
        // @if_type<(cond), A, B>: the condition is a constant only known for certain after instantiation
        return {};
    }
    if (node->m_kind == TypeNodeKind::Array) {
        StaticType array;
        array.m_kind = StaticType::Kind::Array;
        array.m_length = node->m_array_length;
        array.m_simd = node->m_is_simd;
        array.m_pointee = std::make_shared<StaticType>(static_type_of(node->m_inner));
        return array;
    }
    if (node->m_kind == TypeNodeKind::Tuple) {
        StaticType tuple;
        tuple.m_kind = StaticType::Kind::Tuple;
        tuple.m_const = node->m_is_const;
        for (const TypeNode* element : node->m_param_types) tuple.m_params.push_back(static_type_of(element));
        return tuple;
    }
    if (node->m_kind == TypeNodeKind::Function) {
        StaticType function;
        function.m_kind = StaticType::Kind::Function;
        function.m_const = node->m_is_const;   // `@extern("C") fn(...)`: a C function pointer
        for (const TypeNode* param : node->m_param_types) function.m_params.push_back(static_type_of(param));
        StaticType result;
        if (node->m_inner == nullptr) result.m_kind = StaticType::Kind::Void;
        else result = static_type_of(node->m_inner);
        function.m_pointee = std::make_shared<StaticType>(std::move(result));
        return function;
    }
    if (node->m_kind == TypeNodeKind::Optional) {
        StaticType optional;
        optional.m_kind = StaticType::Kind::Optional;
        optional.m_pointee = std::make_shared<StaticType>(static_type_of(node->m_inner));
        return optional;
    }
    if (node->m_kind == TypeNodeKind::Pointer || node->m_kind == TypeNodeKind::Reference) {
        return make_view(node->m_kind == TypeNodeKind::Pointer ? StaticType::Kind::Pointer : StaticType::Kind::Reference,
                         node->m_is_const, static_type_of(node->m_inner));
    }
    if (node->m_kind != TypeNodeKind::Path || node->m_path.empty()) return {};
    if (node->m_path.size() == 1 && node->m_generic_args.empty()) {
        const SymbolID name = node->m_path.front();
        Primitive primitive = primitive_named(text_of(name), m_pass0.target().m_pointer_width);
        if (primitive.m_kind != StaticType::Kind::Unknown) {
            StaticType type;
            type.m_kind = primitive.m_kind;
            type.m_name = name;
            type.m_bits = primitive.m_bits;
            type.m_signed = primitive.m_signed;
            type.m_char = primitive.m_char;
            return type;
        }
        if (is_generic_parameter(name)) return {}; // resolved only after instantiation
    }
    StaticType named;
    named.m_kind = StaticType::Kind::Named;
    named.m_name = node->m_path.back();
    named.m_module = node->m_decl_module;
    if (named.m_name == INVALID_SYMBOL_ID) return {};
    // a generic instance keeps its arguments (`Vec<i32>`): the results of its methods are known through them (instance_result)
    for (const GenericArg& arg : node->m_generic_args) named.m_params.push_back(arg.m_type != nullptr ? static_type_of(arg.m_type) : StaticType{});
    return named;
}

namespace {
/// `type` with each Named that is one of `names` (and has no arguments) replaced by the matching type; `missing` is set when a
/// name has no known type
StaticType substitute_params(const StaticType& type, const std::vector<SymbolID>& names, const std::vector<StaticType>& types, bool& missing) {
    if (type.m_kind == StaticType::Kind::Named && type.m_params.empty()) {
        for (size_t i = 0; i < names.size(); ++i) {
            if (names[i] != type.m_name) continue;
            if (i >= types.size() || !types[i].known()) missing = true;
            return i < types.size() ? types[i] : StaticType{};
        }
        return type;
    }
    StaticType copy = type;
    if (copy.m_pointee) copy.m_pointee = std::make_shared<StaticType>(substitute_params(*copy.m_pointee, names, types, missing));
    for (StaticType& param : copy.m_params) param = substitute_params(param, names, types, missing);
    return copy;
}
} // namespace

StaticType TypeCheckerPass2::instance_result(const FunctionDeclNode* method, const ClassDeclNode* owner, const StaticType& receiver,
                                             const std::vector<GenericArg>* written) const {
    if (method->m_return_type == nullptr) return {};   // `&auto T` is typed as `&T`: the caller decides its constness
    std::vector<SymbolID> names;
    for (const GenericParam& param : owner->m_type_params) {
        if (param.m_pack) return {};
        names.push_back(param.m_name);
    }
    std::vector<StaticType> types = receiver.m_params;
    // a parameter left out takes its default when that names no other parameter (`A: Allocator = Global`)
    for (size_t i = types.size(); i < owner->m_type_params.size(); ++i) {
        const TypeNode* fallback = owner->m_type_params[i].m_default_type;
        types.push_back(fallback != nullptr && fallback->m_generic_args.empty() ? static_type_of(fallback) : StaticType{});
    }
    for (size_t k = 0; k < method->m_type_params.size(); ++k) {   // the method's own parameters: only those written at the call
        names.push_back(method->m_type_params[k].m_name);
        const TypeNode* given = written != nullptr && k < written->size() ? (*written)[k].m_type : nullptr;
        types.push_back(given != nullptr ? static_type_of(given) : StaticType{});
    }
    bool missing = false;
    StaticType result = substitute_params(static_type_of(method->m_return_type), names, types, missing);
    return missing ? StaticType{} : result;
}

StaticType TypeCheckerPass2::infer_type(const ExprNode* expr) {
    if (expr == nullptr) return {};
    if (auto it = m_expr_types.find(expr); it != m_expr_types.end()) return it->second;
    StaticType type = compute_type(expr);
    // An unknown type asked for before `expr` is checked may become known by checking it (`ps[0]` has a type once its `operator[]`
    // call is made), so it is kept only when the check of `expr` ends (check_expression records every type it visits).
    if (type.known()) m_expr_types.emplace(expr, type);
    return type;
}

const StaticType* TypeCheckerPass2::type_of(const ExprNode* expr) const {
    auto it = m_expr_types.find(expr);
    return it == m_expr_types.end() ? nullptr : &it->second;
}

StaticType TypeCheckerPass2::compute_type(const ExprNode* expr) {
    using Kind = StaticType::Kind;
    if (expr == nullptr) return {};

    if (const auto* integer = fast_cast<const IntegerLiteralExpr*>(expr)) {
        StaticType type;
        type.m_kind = Kind::Int;
        type.m_literal = true;
        type.m_char = integer->m_is_char;   // `'x'` is a `char` (or a `char8` where it fits), never an integer
        type.m_wide = integer->m_high != 0;
        return type;
    }
    if (fast_cast<const FloatLiteralExpr*>(expr) != nullptr) {
        StaticType type;
        type.m_kind = Kind::Float;
        type.m_literal = true;
        return type;
    }
    if (fast_cast<const BooleanLiteralExpr*>(expr) != nullptr) {
        StaticType type;
        type.m_kind = Kind::Bool;
        type.m_bits = 8;
        return type;
    }
    if (fast_cast<const NullLiteralExpr*>(expr) != nullptr) {
        StaticType type;
        type.m_kind = Kind::Null;
        return type;
    }
    if (const auto* id = fast_cast<const IdentifierExpr*>(expr)) {
        if (const SymbolBinding* binding = lookup(id->m_identifier)) {
            // Where the flow analysis proved the optional holds a value, it is used as the plain type.
            if (binding->m_narrowed && binding->m_static_type.is_optional() && binding->m_static_type.m_pointee) {
                return *binding->m_static_type.m_pointee;
            }
            return binding->m_static_type;
        }
        if (const VarDeclNode* global = m_pass0.find_global_from(m_namespace, id->m_identifier)) return static_type_of(global->m_type);
        return {};
    }
    if (const auto* path = fast_cast<const PathExpr*>(expr)) {
        if (path->m_segments.size() >= 2) {
            if (const VarDeclNode* global = m_pass0.find_namespace_global(path_segments(path), m_namespace)) return static_type_of(global->m_type);
        }
        return {};
    }
    if (const auto* cast = fast_cast<const CastExpr*>(expr)) {
        StaticType target = static_type_of(cast->m_target);
        if (cast->m_cast_kind != CastKind::Try || !target.known() || target.is_optional()) return target;   // (`as? T?` is reported)
        StaticType optional;   // `x as? u8` is a `u8?`
        optional.m_kind = Kind::Optional;
        optional.m_pointee = std::make_shared<StaticType>(std::move(target));
        return optional;
    }
    if (const auto* unary = fast_cast<const UnaryExpr*>(expr)) {
        StaticType operand = infer_type(unary->m_operand);
        switch (unary->m_op) {
            case TokenKind::Ampersand:
                return operand.known() ? make_view(Kind::Reference, false, std::move(operand)) : StaticType{};
            case TokenKind::Star:
                if (const CallExpr* overloaded = find_operator_call(expr)) operand = infer_type(overloaded);   // `*it`: `*it.operator*()`
                return (operand.is_view() && operand.m_pointee) ? *operand.m_pointee : StaticType{};
            case TokenKind::Tilde: return operand.m_kind == Kind::Int || operand.m_simd ? operand : StaticType{};
            case TokenKind::Bang: {
                if (operand.m_kind != Kind::Bool) return {};
                StaticType type;
                type.m_kind = Kind::Bool;
                type.m_bits = 8;
                return type;
            }
            case TokenKind::Minus: return operand;
            case TokenKind::KwAwait: {   // the output of the future: `await fetch(1)` is an i32
                auto output = future_output(operand);
                if (!output || !output->known()) {
                    if (auto inferred = generic_future_output(unary->m_operand)) output = std::move(inferred);
                }
                return output && output->m_kind != Kind::Void ? *output : StaticType{};
            }
            case TokenKind::PlusPlus:
            case TokenKind::MinusMinus:
                return operand.is_numeric() ? operand : StaticType{};   // of a class: its operator, whose result is not a value
            default: return {};
        }
    }
    if (const CallExpr* overloaded = find_operator_call(expr)) {
        StaticType result = infer_type(overloaded);
        if (fast_cast<const IndexExpr*>(expr) != nullptr) return (result.is_view() && result.m_pointee) ? *result.m_pointee : StaticType{};
        return result;
    }
    if (const auto* binary = fast_cast<const BinaryExpr*>(expr)) {
        // `a + b` of a class with `operator+`: the type the operator returns (`var d = a + b; d.method()` then binds)
        if (const CallExpr* op = find_operator_call(binary)) return infer_type(op);
        switch (binary->m_op) {
            case TokenKind::LessLess:
            case TokenKind::GreaterGreater: {
                const StaticType value = infer_type(binary->m_lhs);   // the amount does not decide the type
                return value.m_kind == Kind::Int || value.m_simd ? value : StaticType{};
            }
            case TokenKind::Plus:
            case TokenKind::Minus:
            case TokenKind::Star:
            case TokenKind::Slash:
            case TokenKind::Percent:
            case TokenKind::Ampersand:
            case TokenKind::Pipe:
            case TokenKind::Caret: {
                StaticType lhs = infer_type(binary->m_lhs);
                StaticType rhs = infer_type(binary->m_rhs);
                if (lhs.m_kind == Kind::Pointer && (binary->m_op == TokenKind::Plus || binary->m_op == TokenKind::Minus)) {
                    if (rhs.m_kind == Kind::Int && !rhs.m_char) return lhs;   // `p + n`, `p - n`: a pointer of the same type
                    if (binary->m_op == TokenKind::Minus && rhs.m_kind == Kind::Pointer) {
                        StaticType distance;   // `q - p`: the elements between them, signed
                        distance.m_kind = Kind::Int;
                        distance.m_name = StringInterner::get().intern("isize");
                        distance.m_bits = m_pass0.target().m_pointer_width;
                        distance.m_signed = true;
                        return distance;
                    }
                    return {};
                }
                if (lhs.m_simd) return lhs;
                if (!lhs.is_numeric() || !rhs.is_numeric()) return {};
                if (lhs.m_literal && rhs.m_literal) return lhs.m_kind == Kind::Float ? lhs : rhs.m_kind == Kind::Float ? rhs : lhs;
                if (lhs.m_literal) return rhs;
                if (rhs.m_literal) return lhs;
                // Both typed: the operand the other converts to (the wider one); mismatches are reported by check_operands.
                return conversion_error(lhs, rhs).empty() ? lhs : rhs;
            }
            case TokenKind::EqualEqual:
            case TokenKind::ExclaimEqual:
            case TokenKind::Less:
            case TokenKind::LessEqual:
            case TokenKind::Greater:
            case TokenKind::GreaterEqual:
            case TokenKind::AmpAmp:
            case TokenKind::PipePipe: {
                StaticType type;
                type.m_kind = Kind::Bool;
                type.m_bits = 8;
                return type;
            }
            default: return {};
        }
    }
    if (const auto* index = fast_cast<const IndexExpr*>(expr)) {
        // `a[i]` of an array (also through a reference to one): the element; `args[0]` of a pack: the pack's type, as in `@for`
        if (is_pack_value(index->m_base)) return infer_type(index->m_base);
        StaticType base = infer_type(index->m_base);
        while (base.m_kind == Kind::Reference && base.m_pointee) base = StaticType(*base.m_pointee);
        if (base.m_kind == Kind::Array && base.m_pointee) return *base.m_pointee;
        if (base.m_kind == Kind::Pointer && base.m_pointee && base.m_pointee->m_simd) return *base.m_pointee;   // its lanes' methods need the type
        return {};
    }
    if (const auto* member = fast_cast<const MemberExpr*>(expr)) {
        StaticType base = infer_type(member->m_object);
        while (base.is_view() && base.m_pointee) base = StaticType(*base.m_pointee);
        if (base.m_kind == Kind::Tuple) {   // `t.1`
            const std::string name = std::string(text_of(member->m_member));
            if (name.empty() || name.find_first_not_of("0123456789") != std::string::npos) return {};
            const size_t index = std::stoul(name);
            if (index >= base.m_params.size()) return {};
            StaticType element = base.m_params[index];
            element.m_literal = element.m_kind == Kind::Tuple ? false : element.m_literal;
            return element;
        }
        if (base.m_kind != Kind::Named) return {};
        const ClassDeclNode* cls = m_pass0.find_class(base.m_name, base.m_module);
        if (cls == nullptr || !cls->m_type_params.empty()) return {};
        for (const ParameterDecl& field : cls->m_fields) {
            if (field.m_name == member->m_member) return static_type_of(field.m_type);
        }
        return {};
    }
    if (const auto* literal = fast_cast<const StructLiteralExpr*>(expr)) return static_type_of(literal->m_type);
    if (const auto* lambda = fast_cast<const LambdaExpr*>(expr)) {
        StaticType function;
        function.m_kind = Kind::Function;
        for (const ParameterDecl& param : lambda->m_function->m_params) function.m_params.push_back(static_type_of(param.m_type));
        StaticType result;
        if (lambda->m_function->m_return_type == nullptr) result.m_kind = Kind::Void;
        else result = static_type_of(lambda->m_function->m_return_type);
        function.m_pointee = std::make_shared<StaticType>(std::move(result));
        return function;
    }
    if (fast_cast<const MatchExpr*>(expr) != nullptr) return {};   // recorded by check_match_arms, which sees the arms' scopes
    if (const auto* intrinsic = fast_cast<const IntrinsicCallExpr*>(expr)) {
        if (intrinsic->m_type == nullptr && text_of(intrinsic->m_name) == "tuple") {   // `(a, b)`
            StaticType tuple;
            tuple.m_kind = Kind::Tuple;
            tuple.m_literal = true;
            for (const ExprNode* element : intrinsic->m_args) tuple.m_params.push_back(infer_type(element));
            return tuple;
        }
        if (text_of(intrinsic->m_name) == "try") {
            // `try f(...)` is the Ok type of the `T!E` that `f` declares to return (when `f` is a plain function).
            if (intrinsic->m_args.size() != 1) return {};
            const auto* call = fast_cast<const CallExpr*>(intrinsic->m_args.front());
            const FunctionDeclNode* fn = call != nullptr ? resolve_callee(call) : nullptr;
            if (fn == nullptr || !fn->m_type_params.empty() || fn->m_return_type == nullptr) return {};
            const TypeNode* result = fn->m_return_type;
            if (result->m_kind != TypeNodeKind::Path || result->m_path.empty() || text_of(result->m_path.back()) != "Result" ||
                result->m_generic_args.empty() || result->m_generic_args.front().m_type == nullptr) return {};
            return static_type_of(result->m_generic_args.front().m_type);
        }
        if (intrinsic->m_type == nullptr) {
            const std::string_view intr = text_of(intrinsic->m_name);
            if (intr == "option" || intr == "info" || intr == "version" || intr == "has" || intr == "feature") {
                ConstValue value;
                std::string ignored;
                if (!resolve_package_fact(intr, std::span<const ExprNode* const>(intrinsic->m_args.data(), intrinsic->m_args.size()),
                                          &m_pass0.facts(), m_pass0.definitions(), value, ignored)) return {};
                if (value.is_text()) return {};   // untyped string literal, like StringLiteralExpr
                StaticType type;
                if (value.m_kind == ConstValue::Kind::Bool) {
                    type.m_kind = Kind::Bool;
                    type.m_bits = 8;
                } else {
                    type.m_kind = Kind::Int;
                    type.m_literal = true;
                }
                return type;
            }
        }
        if (intrinsic->m_type == nullptr && text_of(intrinsic->m_name) == "contract check") {
            StaticType none;
            none.m_kind = Kind::Void;
            return none;
        }
        if (intrinsic->m_type == nullptr && text_of(intrinsic->m_name) == "?:" && intrinsic->m_args.size() == 3) {
            const auto [yes, no] = choice_sides(intrinsic, false);
            return merge_choice(yes, no);
        }
        if (intrinsic->m_type == nullptr && text_of(intrinsic->m_name) == "!" && intrinsic->m_args.size() == 1) {
            const StaticType optional = infer_type(intrinsic->m_args.front());   // `opt!`: the value inside
            return optional.is_optional() && optional.m_pointee ? *optional.m_pointee : StaticType{};
        }
        return reflection_result_type(intrinsic);
    }
    if (const auto* call = fast_cast<const CallExpr*>(expr)) {
        if (const auto* callee_id = fast_cast<const IdentifierExpr*>(call->m_callee); callee_id != nullptr && is_builtin_serialize(callee_id->m_identifier)) {
            StaticType text; // `serialize(value)` yields the text of the value, as a StringView
            text.m_kind = Kind::Named;
            text.m_name = StringInterner::get().intern("StringView");
            return text;
        }
        if (const auto* callee_id = fast_cast<const IdentifierExpr*>(call->m_callee); callee_id != nullptr && lookup(callee_id->m_identifier) == nullptr) {
            // not a variable: a named function (handled below)
        } else {
            const StaticType callee = infer_type(call->m_callee);
            if (callee.m_kind == Kind::Function && callee.m_pointee) {
                return callee.m_pointee->m_kind == Kind::Void ? StaticType{} : *callee.m_pointee;
            }
        }
        if (const auto* member = fast_cast<const MemberExpr*>(call->m_callee); member != nullptr && find_resolved_call(call) == nullptr) {
            // the methods of `Simd<T, N>` and `Mask<N>` (`len`, `data` and the rest of the array methods are below)
            StaticType base = infer_type(member->m_object);
            while (base.m_kind == Kind::Reference && base.m_pointee) base = StaticType(*base.m_pointee);
            if (base.m_kind == Kind::Array && base.m_simd && base.m_pointee) {
                const std::string_view method = text_of(member->m_member);
                if (method == "reduceAdd" || method == "reduceAnd" || method == "reduceOr" || method == "reduceXor" || method == "reduceMin" || method == "reduceMax") return *base.m_pointee;
                if (method == "rotateLeft" || method == "rotateLanes") return base;
                if (method == "eq" || method == "ne" || method == "lt" || method == "le" || method == "gt" || method == "ge") {
                    StaticType mask = base;
                    StaticType lane;
                    lane.m_kind = Kind::Bool;
                    lane.m_bits = 8;
                    mask.m_pointee = std::make_shared<StaticType>(lane);
                    return mask;
                }
                if (method == "any" || method == "all") return *base.m_pointee;
                if (method == "select" && call->m_args.size() == 2) return infer_type(call->m_args.front().m_expr);
            }
        }
        if (const auto* member = fast_cast<const MemberExpr*>(call->m_callee); member != nullptr && call->m_args.empty() && find_resolved_call(call) == nullptr) {
            // `a.len()` and `a.data()` of an array (the methods every array has; `asSpan` and the walks are classes of @std:core)
            StaticType base = infer_type(member->m_object);
            bool read_only = false;
            while (base.m_kind == Kind::Reference && base.m_pointee) {
                read_only = read_only || base.m_const;
                base = StaticType(*base.m_pointee);
            }
            if (base.m_kind == Kind::Array && base.m_pointee) {
                const std::string method(text_of(member->m_member));
                if (method == "len") {
                    StaticType count;
                    count.m_kind = Kind::Int;
                    count.m_bits = m_pass0.target().m_pointer_width;
                    count.m_name = StringInterner::get().intern("usize");
                    return count;
                }
                if (method == "data") {
                    if (!read_only) read_only = array_is_read_only(member->m_object);
                    StaticType pointer;
                    pointer.m_kind = Kind::Pointer;
                    pointer.m_const = read_only;
                    pointer.m_pointee = base.m_pointee;
                    return pointer;
                }
                if (method == "asSpan") {
                    // `a.asSpan()`: a `Span<T>` of @std:core over the elements, so the span's own methods resolve on it
                    static const SymbolID span_name = StringInterner::get().intern("Span");
                    if (m_pass0.find_class(span_name) != nullptr) {
                        StaticType span;
                        span.m_kind = Kind::Named;
                        span.m_name = span_name;
                        span.m_params.push_back(*base.m_pointee);
                        return span;
                    }
                }
            }
        }
        const FunctionDeclNode* fn = resolve_callee(call);
        if (const auto* member = fast_cast<const MemberExpr*>(call->m_callee); fn != nullptr && member != nullptr && !fn->m_is_async && fn->m_type_params.empty()) {
            // `ps[0]` with `ps: &Vec<P>` (a method found through the variable's class): a result that names the class's parameters
            // (`&auto T`) is known through the receiver's type arguments, as below
            const ClassDeclNode* owner = fn->m_owner != INVALID_SYMBOL_ID ? m_pass0.find_class(fn->m_owner) : receiver_class(member->m_object);
            if (owner != nullptr && !owner->m_type_params.empty()) {
                StaticType receiver = infer_type(member->m_object);
                while (receiver.is_view() && receiver.m_pointee) receiver = StaticType(*receiver.m_pointee);
                if (receiver.m_kind == Kind::Named && receiver.m_name == owner->m_name && !receiver.m_params.empty()) {
                    StaticType result = instance_result(fn, owner, receiver, &member->m_generic_args);
                    if (result.known() && result.m_kind != Kind::Void) {
                        if (result.is_view() && fn->m_return_type->m_is_auto) result.m_const = !deduced_call_is_mutable(call);
                        return result;
                    }
                }
            }
        }
        if (fn == nullptr) {
            // A method called on an expression: the call was bound when it was checked. A method of a generic class is left out
            // (its result may mention the class's parameters).
            if (const ResolvedCall* resolved = find_resolved_call(call)) {
                const ClassDeclNode* owner = resolved->m_callee->m_owner != INVALID_SYMBOL_ID ? m_pass0.find_class(resolved->m_callee->m_owner) : nullptr;
                if (owner == nullptr && resolved->m_receiver != nullptr) {
                    // a method declared in its class's body carries no owner name: the class is the receiver's
                    owner = receiver_class(resolved->m_receiver);
                }
                if (owner == nullptr || owner->m_type_params.empty()) {
                    fn = resolved->m_callee;
                } else if (const auto* member = fast_cast<const MemberExpr*>(call->m_callee); member != nullptr && !resolved->m_callee->m_is_async) {
                    // a method of a generic class: its result through the receiver's type arguments
                    StaticType receiver = infer_type(member->m_object);
                    while (receiver.is_view() && receiver.m_pointee) receiver = StaticType(*receiver.m_pointee);
                    if (receiver.m_kind == Kind::Named && receiver.m_name == owner->m_name) {
                        StaticType result = instance_result(resolved->m_callee, owner, receiver, &member->m_generic_args);
                        if (result.m_kind == Kind::Void) return {};
                        // `v[0]` of a `Vec<T>` (`operator[]` gives `&auto T`): writable when the receiver is
                        if (result.is_view() && resolved->m_callee->m_return_type->m_is_auto) result.m_const = !deduced_call_is_mutable(call);
                        return result;
                    }
                    if (!member->m_generic_args.empty()) {
                        // `chain.collect<Vec<i32>>()` of a chain whose type is not known here: a result that names only the method's
                        // own written parameters (`-> C`) is known all the same
                        StaticType result = instance_result(resolved->m_callee, owner, StaticType{}, &member->m_generic_args);
                        if (result.m_kind != Kind::Void) return result;
                    }
                }
            }
        }
        if (fn != nullptr && fn->m_is_async) {
            // calling an async fn runs nothing: it builds the function's frame, a future of its result
            StaticType future;
            future.m_kind = Kind::Future;
            future.m_name = fn->m_name;
            future.m_pointee = std::make_shared<StaticType>();
            if (fn->m_return_type == nullptr) future.m_pointee->m_kind = Kind::Void;
            else if (fn->m_type_params.empty()) *future.m_pointee = static_type_of(fn->m_return_type);
            return future;
        }
        if (fn == nullptr || !fn->m_type_params.empty() || fn->m_return_type == nullptr) return {};
        if (const auto* path = fast_cast<const PathExpr*>(call->m_callee); path != nullptr && path->m_segments.size() >= 2) {
            // `Vec<i32>::create()`: a static function or constructor of a generic class, through the arguments written on the path
            const SymbolID owner_name = path->m_segments[path->m_segments.size() - 2];
            if (const ClassDeclNode* owner = m_pass0.find_class(owner_name, path->m_decl_module); owner != nullptr && !owner->m_type_params.empty()) {
                StaticType receiver;
                receiver.m_kind = Kind::Named;
                receiver.m_name = owner->m_name;
                if (path->m_generic_at + 2 == path->m_segments.size()) {
                    for (const GenericArg& arg : path->m_generic_args) receiver.m_params.push_back(arg.m_type != nullptr ? static_type_of(arg.m_type) : StaticType{});
                }
                if (receiver.m_params.empty()) return {};   // `Vec::create()`: the arguments come from the context
                StaticType result = instance_result(fn, owner, receiver);
                return result.m_kind == Kind::Void ? StaticType{} : result;
            }
        }
        StaticType result = static_type_of(fn->m_return_type);
        if (fn->m_return_type->m_is_auto) result.m_const = !deduced_call_is_mutable(call);   // `&auto T`: the receiver decides
        return result;
    }
    return {};
}

std::optional<uint64_t> TypeCheckerPass2::type_alignment(const StaticType& type, unsigned depth) const {
    switch (type.m_kind) {
        case StaticType::Kind::Int:
        case StaticType::Kind::Float:
            if (type.m_bits == 0) return std::nullopt;
            return type.m_bits / 8;
        case StaticType::Kind::Bool: return 1;
        case StaticType::Kind::Pointer:
        case StaticType::Kind::Reference: return m_pass0.target().m_pointer_width / 8;
        case StaticType::Kind::Named: {
            const ClassDeclNode* cls = m_pass0.find_class(type.m_name, type.m_module);
            if (cls == nullptr || !cls->m_type_params.empty() || depth > 8) return std::nullopt;
            uint64_t alignment = 1;
            for (const ParameterDecl& field : cls->m_fields) {
                auto field_alignment = type_alignment(static_type_of(field.m_type), depth + 1);
                if (!field_alignment) return std::nullopt;
                alignment = std::max(alignment, *field_alignment);
            }
            return alignment;
        }
        default: return std::nullopt;
    }
}

/// Size in bytes with natural alignment (fields in declaration order, like a C struct).
std::optional<uint64_t> TypeCheckerPass2::type_size(const StaticType& type, unsigned depth) const {
    switch (type.m_kind) {
        case StaticType::Kind::Int:
        case StaticType::Kind::Float:
            if (type.m_bits == 0) return std::nullopt;
            return type.m_bits / 8;
        case StaticType::Kind::Bool: return 1;
        case StaticType::Kind::Pointer:
        case StaticType::Kind::Reference: return m_pass0.target().m_pointer_width / 8;
        case StaticType::Kind::Named: {
            const ClassDeclNode* cls = m_pass0.find_class(type.m_name, type.m_module);
            if (cls == nullptr || !cls->m_type_params.empty() || depth > 8) return std::nullopt;
            uint64_t offset = 0;
            uint64_t alignment = 1;
            for (const ParameterDecl& field : cls->m_fields) {
                StaticType field_type = static_type_of(field.m_type);
                auto size = type_size(field_type, depth + 1);
                auto field_alignment = type_alignment(field_type, depth + 1);
                if (!size || !field_alignment) return std::nullopt;
                offset = (offset + *field_alignment - 1) / *field_alignment * *field_alignment;
                offset += *size;
                alignment = std::max(alignment, *field_alignment);
            }
            return (offset + alignment - 1) / alignment * alignment;
        }
        default: return std::nullopt;
    }
}

std::string TypeCheckerPass2::describe(const StaticType& type) const {
    switch (type.m_kind) {
        case StaticType::Kind::Int:
            if (type.m_literal) return type.m_char ? "char literal" : "integer literal";
            return std::string(text_of(type.m_name));
        case StaticType::Kind::Float: return type.m_literal ? "floating-point literal" : std::string(text_of(type.m_name));
        case StaticType::Kind::Bool: return "bool";
        case StaticType::Kind::Void: return "void";
        case StaticType::Kind::Named: {
            std::string text(text_of(type.m_name));
            if (!type.m_params.empty()) text += "<" + join(type.m_params, ", ", [this](const StaticType& arg) { return arg.known() ? describe(arg) : std::string("_"); }) + ">";
            return text;
        }
        case StaticType::Kind::Null: return "null";
        case StaticType::Kind::Function: {
            std::string text = type.m_const ? "@extern(\"C\") fn(" : "fn(";
            text += join(type.m_params, ", ", [this](const StaticType& param) { return describe(param); });
            text += ")";
            if (type.m_pointee && type.m_pointee->m_kind != StaticType::Kind::Void) text += " -> " + describe(*type.m_pointee);
            return text;
        }
        case StaticType::Kind::Future:
            return "future of '" + std::string(text_of(type.m_name)) + "'" + (type.m_pointee && type.m_pointee->known() ? " (gives " + describe(*type.m_pointee) + ")" : "");
        case StaticType::Kind::Array:
            if (type.m_simd) {
                const std::string lanes = type.m_length != 0 ? std::to_string(type.m_length) : std::string("?");
                if (type.m_pointee && type.m_pointee->m_kind == StaticType::Kind::Bool) return "Mask<" + lanes + ">";
                return "Simd<" + (type.m_pointee ? describe(*type.m_pointee) : std::string("?")) + ", " + lanes + ">";
            }
            return "[" + (type.m_pointee ? describe(*type.m_pointee) : std::string("?")) + "; " + (type.m_length != 0 ? std::to_string(type.m_length) : std::string("?")) + "]";
        case StaticType::Kind::Tuple: {
            std::string text = type.m_const ? "@c(" : "(";
            text += join(type.m_params, ", ", [this](const StaticType& element) { return describe(element); });
            return text + (type.m_params.size() == 1 ? ",)" : ")");
        }
        case StaticType::Kind::Optional: return (type.m_pointee ? describe(*type.m_pointee) : "?") + "?";
        case StaticType::Kind::Pointer:
        case StaticType::Kind::Reference: {
            std::string text = type.m_kind == StaticType::Kind::Pointer ? "*" : "&";
            text += type.m_const ? "const " : "";
            return text + (type.m_pointee ? describe(*type.m_pointee) : "?");
        }
        default: return "<unknown>";
    }
}

// ---------------------------------------------------------------------------------------------
// Implicit conversions and operand rules
// ---------------------------------------------------------------------------------------------
//
// Only lossless conversions happen implicitly: an integer widens to a wider integer of the same signedness
// (or an unsigned one to a strictly wider signed one), `f32` widens to `f64`, a literal adapts to the type
// it is used as, `&T`/`*T` interconvert, and `const` may be added to a view. Everything else needs
// `@static_cast` / `@bit_cast` / ... . Types that are unknown (generics, foreign names, ...) are never
// reported: a missed error is acceptable, a wrong one is not.

bool TypeCheckerPass2::is_nominal(const StaticType& type) const {
    return type.m_kind == StaticType::Kind::Named &&
           (m_pass0.find_class(type.m_name, type.m_module) != nullptr || m_pass0.find_interface(type.m_name) != nullptr ||
            m_pass0.find_enum(type.m_name, type.m_module) != nullptr);
}

std::string TypeCheckerPass2::conversion_error(const StaticType& to, const StaticType& from) const {
    using Kind = StaticType::Kind;
    if (!to.known() || !from.known()) return {};
    if (to.m_kind == Kind::Named && !is_nominal(to)) return {};
    if (from.m_kind == Kind::Named && !is_nominal(from)) return {};

    const std::string base = "cannot convert '" + describe(from) + "' to '" + describe(to) + "'";
    if (from.m_kind == Kind::Named && to.m_kind == Kind::Named && from.m_name == to.m_name && !from.same_nominal(to)) {
        return base + ": they are two types, declared in the modules '" + std::string(text_of(from.m_module)) + "' and '" +
               std::string(text_of(to.m_module)) + "'";
    }
    const std::string numeric_hint = "; use @static_cast<" + describe(to) + ">(...) to convert explicitly";

    if (from.m_kind == Kind::Void) return to.m_kind == Kind::Void ? std::string{} : "a void value cannot be used as '" + describe(to) + "'";
    if (to.m_kind == Kind::Optional) {
        // `null` and any `U` that converts to `T` become a `T?`; `U?` converts to `T?` when `U` converts to `T`.
        if (from.m_kind == Kind::Null || !to.m_pointee) return {};
        if (from.m_kind == Kind::Optional) {
            if (!from.m_pointee || conversion_error(*to.m_pointee, *from.m_pointee).empty()) return {};
            return base;
        }
        return conversion_error(*to.m_pointee, from).empty() ? std::string{} : base;
    }
    if (to.m_kind == Kind::Array || from.m_kind == Kind::Array) {
        // an array converts only to the same array type: no length or element changes, no decay to a pointer (`&a[0]`, `a.asSpan()`)
        if (to.m_kind == Kind::Void) return {};
        return to.m_kind == from.m_kind && same_type(to, from) ? std::string{} : base;
    }
    if (to.m_kind == Kind::Tuple || from.m_kind == Kind::Tuple) {
        // A tuple converts to the same tuple type. A tuple written here (`(1, 2.5)`) is built in place, so it becomes any tuple of
        // as many elements that its elements convert to (`(i64, f64)`, `@c(i64, f64)`).
        if (to.m_kind == Kind::Void) return {};
        if (to.m_kind != from.m_kind || to.m_params.size() != from.m_params.size()) return base;
        if (!from.m_literal) return same_type(to, from) ? std::string{} : base;
        for (const auto& [element_to, element_from] : std::views::zip(to.m_params, from.m_params)) {
            if (element_to.known() && element_from.known() && !conversion_error(element_to, element_from).empty()) return base;
        }
        return {};
    }
    if (to.m_kind == Kind::Function || from.m_kind == Kind::Function) {
        // A function value only converts to a function type with the same parameters and result.
        if (to.m_kind == Kind::Void) return {};
        if (to.m_kind == Kind::Function && from.m_kind == Kind::Function && to.m_const != from.m_const) {
            return base + (to.m_const ? ": a lambda or a Fool function value carries an environment, so it is not a C function pointer; pass a named function"
                                      : ": a C function pointer is called as it is; it does not convert to a Fool function value");
        }
        return (to.m_kind == from.m_kind && same_type(to, from)) ? std::string{} : base;
    }
    if (from.m_kind == Kind::Null) {
        return to.m_kind == Kind::Void ? std::string{}
                                       : "cannot use 'null' as '" + describe(to) + "': only an optional type can hold null; declare it as '" + describe(to) + "?'";
    }
    if (from.m_kind == Kind::Optional && to.m_kind != Kind::Void) {
        return base + ": it may be null; check it first, e.g. 'if (x) { ... }'";
    }
    switch (to.m_kind) {
        case Kind::Void: return {};
        case Kind::Bool:
            if (from.m_kind == Kind::Bool) return {};
            return base + (from.is_numeric() ? "; compare explicitly, e.g. 'x != 0'" : "");
        case Kind::Int: {
            if (from.m_kind != Kind::Int) return base + (from.m_kind == Kind::Float || from.m_kind == Kind::Bool ? numeric_hint : "");
            if (to.m_char || from.m_char) {
                // A character converts only to the same character type (a character literal adapts to either); numbers need 'as'.
                if (to.m_char && from.m_char) {
                    if (from.m_literal || to.m_literal || from.m_bits == to.m_bits) return {};
                    return base + ": 'char8' (a UTF-8 code unit) and 'char' (a Unicode scalar value) are different types; use 'as'";
                }
                return base + ": a character is not an integer; use 'as' (for example 'c as u32', 'n as char')";
            }
            if (from.m_wide && !to.m_literal && to.m_bits <= 64) {
                return "cannot convert an integer literal above 2^64 - 1 to '" + describe(to) + "' (only 'i128' and 'u128' hold one)";
            }
            if (from.m_literal || to.m_literal) return {};
            if (from.m_signed == to.m_signed && from.m_bits <= to.m_bits) return {};
            if (!from.m_signed && to.m_signed && from.m_bits < to.m_bits) return {};
            return base + numeric_hint;
        }
        case Kind::Float: {
            if (from.m_kind == Kind::Float) {
                if (from.m_literal || to.m_literal || to.m_bits >= from.m_bits) return {};
                return base + numeric_hint;
            }
            if (from.m_kind == Kind::Int && from.m_literal) return {};
            return base + (from.m_kind == Kind::Int || from.m_kind == Kind::Bool ? numeric_hint : "");
        }
        case Kind::Pointer:
        case Kind::Reference: {
            if (!from.is_view()) return base + (from.m_kind == Kind::Int ? "; use @reinterpret_cast to turn an address into a pointer" : "");
            if (from.m_const && !to.m_const) return base + " (discards const)";
            const StaticType* a = to.m_pointee.get();
            const StaticType* b = from.m_pointee.get();
            // Pointees are only compared when both are primitive: a named pointee may be an interface the other implements.
            const auto primitive = [](const StaticType* t) { return t != nullptr && t->known() && t->m_kind != Kind::Named && t->m_kind != Kind::Void; };
            if (primitive(a) && primitive(b) && !same_type(*a, *b)) return base + "; use @reinterpret_cast to change the pointee type";
            if (a != nullptr && b != nullptr && a->m_kind == Kind::Named && b->m_kind == Kind::Named && !a->same_nominal(*b)) {
                // a view of a base object is not a view of a derived one: the object may be a plain base
                int depth = 0;
                for (const ClassDeclNode* cls = m_pass0.find_class(a->m_name, a->m_module); cls != nullptr && depth < 64; cls = m_pass0.base_class(cls), ++depth) {
                    if (cls->m_name == b->m_name) return base + "; '" + describe(*b) + "' is a base of '" + describe(*a) + "', and only the other way round converts";
                }
            }
            return {};
        }
        case Kind::Named: {
            if (from.m_kind != Kind::Named) return base;
            if (from.same_nominal(to)) return {};
            // Distinct classes never convert; interfaces and enums may relate through conformance, so they are not judged.
            const ClassDeclNode* to_class = m_pass0.find_class(to.m_name, to.m_module);
            if (to_class != nullptr && m_pass0.find_class(from.m_name, from.m_module) != nullptr) {
                // a derived object is not copied into a base one (that would cut the derived part off): a reference converts, a copy is `@slice`
                int depth = 0;
                for (const ClassDeclNode* cls = m_pass0.find_class(from.m_name, from.m_module); cls != nullptr && depth < 64; cls = m_pass0.base_class(cls), ++depth) {
                    if (cls == to_class) {
                        return base + "; pass a reference ('&" + describe(from) + "' converts to '&" + describe(to) + "') or write @slice<" + describe(to) +
                               ">(x) to copy just the base part";
                    }
                }
                return base;
            }
            return {};
        }
        default: return {};
    }
}

/// An integer literal (`300`, `-1`) that becomes an integer type must be in its range: `take(300)` for a `u8` parameter would
/// otherwise keep only the low bits. A character literal is checked where it is typed (`char8`, `char`).
void TypeCheckerPass2::check_literal_range(const StaticType& to, const ExprNode* value, std::string_view what) {
    if (const auto* pick = fast_cast<const IntrinsicCallExpr*>(value); pick != nullptr && pick->m_type == nullptr && pick->m_args.size() == 3 &&
                                                                       text_of(pick->m_name) == "?:") {
        check_literal_range(to, pick->m_args[1], what);   // `var b: u8 = c ? 1 : 300;`: each side becomes the type
        check_literal_range(to, pick->m_args[2], what);
        return;
    }
    if (to.m_kind != StaticType::Kind::Int || to.m_literal || to.m_char || to.m_bits == 0) return;
    bool negative = false;
    const auto* literal = fast_cast<const IntegerLiteralExpr*>(value);
    if (const auto* unary = fast_cast<const UnaryExpr*>(value); literal == nullptr && unary != nullptr && unary->m_op == TokenKind::Minus) {
        literal = fast_cast<const IntegerLiteralExpr*>(unary->m_operand);
        negative = true;
    }
    if (literal == nullptr || literal->m_is_char) return;
    const Wide128 magnitude = Wide128::words(literal->m_high, static_cast<uint64_t>(literal->m_value));
    // a negative value read as signed: past -2^127 it fits no type (and its two's complement would wrap)
    const bool fits = negative ? !Wide128::of_unsigned(1).shl(127).less_unsigned(magnitude) && (-magnitude).fits(to.m_bits, true, to.m_signed)
                               : magnitude.fits(to.m_bits, false, to.m_signed);
    if (fits) return;
    m_diag.error(value->m_span, "T0044", "value " + std::string(negative ? "-" : "") + magnitude.to_string(false) + " does not fit in '" + describe(to) + "' in " +
                                    std::string(what));
}

void TypeCheckerPass2::check_assignable(const StaticType& to, const ExprNode* value, std::string_view what) {
    if (value == nullptr) return;
    const StaticType* c_pointer = to.m_kind == StaticType::Kind::Function && to.m_const ? &to
                                : to.is_optional() && to.m_pointee && to.m_pointee->m_kind == StaticType::Kind::Function && to.m_pointee->m_const ? to.m_pointee.get() : nullptr;
    if (const auto* id = fast_cast<const IdentifierExpr*>(value); c_pointer != nullptr && id != nullptr && lookup(id->m_identifier) == nullptr) {
        // a named function as a C function pointer: one address, so not a generic one, and its signature must be the same
        if (const FunctionDeclNode* fn = m_pass0.find_function_from(m_namespace, id->m_identifier)) {
            if (!fn->m_type_params.empty()) {
                m_diag.error(value->m_span, "T0045", "'" + std::string(text_of(fn->m_name)) + "' is generic, so it has no single address to use as '" + describe(*c_pointer) + "'");
                return;
            }
            StaticType signature;
            signature.m_kind = StaticType::Kind::Function;
            signature.m_const = true;
            for (const ParameterDecl& param : fn->m_params) signature.m_params.push_back(static_type_of(param.m_type));
            StaticType result;
            result.m_kind = StaticType::Kind::Void;
            if (fn->m_return_type != nullptr) result = static_type_of(fn->m_return_type);
            signature.m_pointee = std::make_shared<StaticType>(std::move(result));
            if (fn->m_is_async || !same_type(signature, *c_pointer)) {
                signature.m_const = false;
                m_diag.error(value->m_span, "T0045", "cannot use '" + std::string(text_of(fn->m_name)) + "' (" + (fn->m_is_async ? "an async fn" : describe(signature)) + ") as '" +
                                                describe(*c_pointer) + "' in " + std::string(what) + ": the parameters and the result must be the same");
            }
            return;
        }
    }
    if (!to.is_view()) check_pinned_move(value, what);
    if (!to.known()) return;
    if (to.m_kind == StaticType::Kind::Array) {
        const auto* braces = fast_cast<const StructLiteralExpr*>(value);
        const auto* list = fast_cast<const IntrinsicCallExpr*>(value);
        if (list != nullptr && (list->m_type != nullptr || text_of(list->m_name) != "{}")) list = nullptr;
        if ((braces != nullptr && braces->m_type == nullptr) || list != nullptr) {
            // `{ 1, 2, 3 }` fills the array in order, every element given; `{}` is all zeros
            if (braces != nullptr && !braces->m_fields.empty()) {
                m_diag.error(value->m_span, "T0045", "an array is filled with values in braces ('{ 1, 2, 3 }'), not named fields, in " + std::string(what));
                return;
            }
            const std::vector<ExprNode*>& values = braces != nullptr ? braces->m_values : list->m_args;
            if (!values.empty() && to.m_length != 0 && values.size() != to.m_length) {
                m_diag.error(value->m_span, "T0045", "'" + describe(to) + "' holds " + std::to_string(to.m_length) + " values, and the braces give " +
                                                std::to_string(values.size()) + " in " + std::string(what) + " (write all of them, or '{}' for zeros)");
                return;
            }
            if (to.m_pointee) {
                for (const ExprNode* element : values) check_assignable(*to.m_pointee, element, what);
            }
            return;
        }
    }
    if (is_pattern_type(to)) {
        check_pattern_value(to, value, what, nullptr, nullptr);   // `var p: FormatPattern = "{} of {}";`: the literal alone is checked
        return;
    }
    // the checker leaves a string literal untyped (a `StringView`, a `*const u8` for C, or one conversion away), so the general
    // check below lets it through; a number, a bool or a character it never becomes
    // (text facts, `@version("kit")` or a text `@option`, are left untyped the same way)
    const auto untyped_text = [&]() -> const char* {
        if (fast_cast<const StringLiteralExpr*>(value) != nullptr) return "a string literal";
        const auto* fact = fast_cast<const IntrinsicCallExpr*>(value);
        if (fact == nullptr || fact->m_type != nullptr) return nullptr;
        const std::string_view intr = text_of(fact->m_name);
        if (intr != "option" && intr != "info" && intr != "version") return nullptr;
        ConstValue text;
        std::string ignored;
        const bool known = resolve_package_fact(intr, std::span<const ExprNode* const>(fact->m_args.data(), fact->m_args.size()), &m_pass0.facts(),
                                                m_pass0.definitions(), text, ignored);
        return known && text.is_text() ? "text" : nullptr;
    };
    if (to.m_kind == StaticType::Kind::Int || to.m_kind == StaticType::Kind::Float || to.m_kind == StaticType::Kind::Bool) {
        if (const char* text = untyped_text()) {
            m_diag.error(value->m_span, "T0045", std::string("cannot convert ") + text + " to '" + describe(to) + "' in " + std::string(what) +
                                            (to.m_char ? "; a character is written in single quotes ('a')" : ""));
            return;
        }
    }
    const StaticType from = infer_type(value);
    const std::string reason = conversion_error(to, from);
    if (reason.empty()) {
        check_literal_range(to, value, what);
        return;
    }
    // `var s: String = "ann";`: one conversion `ctor ~From<T>` of the target type that takes the value (one hop, never ranked)
    if (to.m_kind == StaticType::Kind::Named) {
        if (const ClassDeclNode* cls = m_pass0.find_class(to.m_name, to.m_module)) {
            std::vector<std::string> fits;
            for (const FunctionDeclNode* ctor : conversions(cls)) {
                const StaticType source = static_type_of(ctor->m_params.front().m_type);
                if (!source.known() || conversion_error(source, from).empty()) fits.emplace_back(text_of(ctor->m_name));
            }
            if (fits.size() == 1) return;
            if (fits.size() > 1) {
                m_diag.error(value->m_span, "T0045", "'" + describe(from) + "' converts to '" + describe(to) + "' through more than one constructor (" +
                                                join(fits, ", ", [](const std::string& name) { return name; }) + ") in " + std::string(what) + ": convert it yourself first");
                return;
            }
        }
    }
    m_diag.error(value->m_span, "T0045", reason + " in " + std::string(what));
}

void TypeCheckerPass2::check_condition(const ExprNode* condition, std::string_view what) {
    using Kind = StaticType::Kind;
    if (condition == nullptr) return;
    const StaticType type = infer_type(condition);
    if (!type.known() || type.m_kind == Kind::Bool || type.is_view() || type.is_optional() || (type.m_kind == Kind::Named && !is_nominal(type))) return;
    m_diag.error(condition->m_span, "T0046", "the condition of '" + std::string(what) + "' must be 'bool', found '" + describe(type) +
                                    "'" + (type.is_numeric() ? "; compare explicitly, e.g. 'x != 0'" : ""));
}

void TypeCheckerPass2::check_operands(const BinaryExpr* binary) {
    using Kind = StaticType::Kind;
    const TokenKind op = binary->m_op;
    const bool arithmetic = op == TokenKind::Plus || op == TokenKind::Minus || op == TokenKind::Star ||
                            op == TokenKind::Slash || op == TokenKind::Percent;
    const bool equality = op == TokenKind::EqualEqual || op == TokenKind::ExclaimEqual;
    const bool ordering = op == TokenKind::Less || op == TokenKind::LessEqual || op == TokenKind::Greater ||
                          op == TokenKind::GreaterEqual;
    const bool logical = op == TokenKind::AmpAmp || op == TokenKind::PipePipe;
    if (!arithmetic && !equality && !ordering && !logical) return;

    const StaticType lhs = infer_type(binary->m_lhs);
    const StaticType rhs = infer_type(binary->m_rhs);
    if (!lhs.known() || !rhs.known()) return;

    if (lhs.m_simd || rhs.m_simd) {
        if (equality || ordering) {
            m_diag.error(binary->m_span, "T0047", "lanes are compared with '.eq', '.ne', '.lt', '.le', '.gt' or '.ge', which give a 'Mask<N>'");
        } else if (logical) {
            m_diag.error(binary->m_span, "T0047", "a 'Mask<N>' is not a condition: use '.any()' or '.all()', and '&', '|' to combine masks");
        }
        return;   // the lowering checks the operand types
    }

    // Optionals: only `x == null` / `x != null` (and truthiness in `&&` / `||`) are meaningful.
    if (lhs.m_kind == Kind::Null || rhs.m_kind == Kind::Null || lhs.is_optional() || rhs.is_optional()) {
        const auto text = [&] {
            switch (op) {
                case TokenKind::Plus: return "+"; case TokenKind::Minus: return "-"; case TokenKind::Star: return "*";
                case TokenKind::Slash: return "/"; case TokenKind::Percent: return "%"; case TokenKind::EqualEqual: return "==";
                case TokenKind::ExclaimEqual: return "!="; case TokenKind::Less: return "<"; case TokenKind::LessEqual: return "<=";
                case TokenKind::Greater: return ">"; case TokenKind::GreaterEqual: return ">="; case TokenKind::AmpAmp: return "&&";
                default: return "||";
            }
        }();
        if (logical) {
            for (const auto& [operand, node] : {std::pair{&lhs, binary->m_lhs}, std::pair{&rhs, binary->m_rhs}}) {
                if (operand->m_kind == Kind::Null) m_diag.error(node->m_span, "T0047", "operand of '" + std::string(text) + "' cannot be 'null'");
            }
            return;
        }
        const bool lhs_null = lhs.m_kind == Kind::Null;
        const bool rhs_null = rhs.m_kind == Kind::Null;
        if (equality && (lhs_null != rhs_null)) {
            const StaticType& other = lhs_null ? rhs : lhs;
            if (!other.is_optional()) {
                m_diag.error(binary->m_span, "T0047", "cannot compare '" + describe(other) + "' with 'null': it is not an optional type, so it is never null");
            }
            return;
        }
        if (equality && lhs_null && rhs_null) return;
        m_diag.error(binary->m_span, "T0047", "operator '" + std::string(text) + "' cannot be applied to '" + describe(lhs) + "' and '" +
                                     describe(rhs) + "'" +
                                     (equality ? "; compare with 'null', or check the value with 'if (x)' and compare the plain value"
                                               : "; check the optional with 'if (x)' first") +
                                     escape_hint(binary->m_lhs) + escape_hint(binary->m_rhs));
        return;
    }
    if (arithmetic && (lhs.is_view() || rhs.is_view())) {
        check_pointer_arithmetic(binary, lhs, rhs);
        return;
    }
    const auto judged = [&](const StaticType& t) { return t.m_kind == Kind::Int || t.m_kind == Kind::Float || t.m_kind == Kind::Bool; };
    if (!judged(lhs) || !judged(rhs)) return; // classes and the like: operators on them are not modelled

    const std::string symbol = [&] {
        switch (op) {
            case TokenKind::Plus: return "+"; case TokenKind::Minus: return "-"; case TokenKind::Star: return "*";
            case TokenKind::Slash: return "/"; case TokenKind::Percent: return "%"; case TokenKind::EqualEqual: return "==";
            case TokenKind::ExclaimEqual: return "!="; case TokenKind::Less: return "<"; case TokenKind::LessEqual: return "<=";
            case TokenKind::Greater: return ">"; case TokenKind::GreaterEqual: return ">="; case TokenKind::AmpAmp: return "&&";
            default: return "||";
        }
    }();

    if (logical) {
        for (const auto& [operand, node] : {std::pair{&lhs, binary->m_lhs}, std::pair{&rhs, binary->m_rhs}}) {
            if (operand->m_kind != Kind::Bool) {
                m_diag.error(node->m_span, "T0047", "operand of '" + symbol + "' must be 'bool', found '" + describe(*operand) + "'");
            }
        }
        return;
    }
    if (lhs.m_kind == Kind::Bool || rhs.m_kind == Kind::Bool) {
        if (equality && lhs.m_kind == Kind::Bool && rhs.m_kind == Kind::Bool) return;
        m_diag.error(binary->m_span, "T0047", "operator '" + symbol + "' cannot be applied to '" + describe(lhs) + "' and '" +
                                     describe(rhs) + "'");
        return;
    }
    if ((lhs.m_kind == Kind::Int && lhs.m_char) || (rhs.m_kind == Kind::Int && rhs.m_char)) {
        if (arithmetic) {
            m_diag.error(binary->m_span, "T0047", "operator '" + symbol + "' cannot be applied to '" + describe(lhs) + "' and '" + describe(rhs) +
                                         "': arithmetic is not defined on characters; cast to an integer first (for example 'c as u32')");
            return;
        }
    }
    // Both numeric: one side must convert to the other without loss (literals adapt).
    if (!conversion_error(lhs, rhs).empty() && !conversion_error(rhs, lhs).empty()) {
        m_diag.error(binary->m_span, "T0047", "mismatched operand types for '" + symbol + "': '" + describe(lhs) + "' and '" +
                                     describe(rhs) + "'; convert one side with @static_cast");
    }
}

void TypeCheckerPass2::check_pointer_arithmetic(const BinaryExpr* binary, const StaticType& lhs, const StaticType& rhs) {
    using Kind = StaticType::Kind;
    const TokenKind op = compound_operator(binary->m_op) != TokenKind::Invalid ? compound_operator(binary->m_op) : binary->m_op;   // `p += n` is `p + n`
    const std::string symbol = op == TokenKind::Plus ? "+" : op == TokenKind::Minus ? "-" : op == TokenKind::Star ? "*" : op == TokenKind::Slash ? "/" : "%";
    const std::string shown = "'" + describe(lhs) + "' and '" + describe(rhs) + "'";
    if (lhs.m_kind == Kind::Reference || rhs.m_kind == Kind::Reference) {
        m_diag.error(binary->m_span, "T0048", "operator '" + symbol + "' cannot be applied to " + shown +
                                         ": a reference names one object; use a pointer ('*T') to move through memory");
        return;
    }
    const bool offset = lhs.m_kind == Kind::Pointer && rhs.m_kind == Kind::Int && !rhs.m_char && (op == TokenKind::Plus || op == TokenKind::Minus);
    const bool distance = lhs.m_kind == Kind::Pointer && rhs.m_kind == Kind::Pointer && op == TokenKind::Minus;
    if (!offset && !distance) {
        const bool swapped = op == TokenKind::Plus && rhs.m_kind == Kind::Pointer && lhs.m_kind == Kind::Int;
        m_diag.error(binary->m_span, "T0048", "operator '" + symbol + "' cannot be applied to " + shown +
                                         (swapped ? ": write the pointer first ('p + n')"
                                                  : ": pointer arithmetic is 'p + n' and 'p - n' (n an integer, counted in elements) and 'p - q' (two pointers to one type)"));
        return;
    }
    const StaticType pointee = lhs.m_pointee ? *lhs.m_pointee : StaticType{};
    if (pointee.m_kind == Kind::Void) {
        m_diag.error(binary->m_span, "T0048", "pointer arithmetic on '" + describe(lhs) + "': 'void' has no size; cast to '*u8' to count in bytes");
        return;
    }
    if (distance && rhs.m_pointee && pointee.known() && rhs.m_pointee->known() && describe(pointee) != describe(*rhs.m_pointee)) {
        m_diag.error(binary->m_span, "T0048", "'p - q' needs two pointers to one type, found " + shown);
    }
}

// ---------------------------------------------------------------------------------------------
// Named casts
// ---------------------------------------------------------------------------------------------

bool TypeCheckerPass2::check_enum_cast(const CastExpr* cast) {
    using Kind = StaticType::Kind;
    if (cast->m_cast_kind != CastKind::Unchecked && cast->m_cast_kind != CastKind::Static) return false;
    const StaticType target = static_type_of(cast->m_target);
    const StaticType source = infer_type(cast->m_operand);
    const EnumDeclNode* to = target.m_kind == Kind::Named ? m_pass0.find_enum(target.m_name, target.m_module) : nullptr;
    const EnumDeclNode* from = source.m_kind == Kind::Named ? m_pass0.find_enum(source.m_name, source.m_module) : nullptr;
    if (to == nullptr && from == nullptr) return false;
    const std::string spelling = cast->m_cast_kind == CastKind::Static ? "@static_cast" : "'as'";

    if (to != nullptr) {
        if (from != to) {
            m_diag.error(cast->m_span, "T0049", spelling + " cannot produce enum '" + std::string(text_of(to->m_name)) + "' from '" + describe(source) +
                                           "': not every value names a variant");
        }
        return true;
    }
    for (const EnumVariant& variant : from->m_variants) {
        if (!variant.m_payload.empty()) {
            m_diag.error(cast->m_span, "T0049", "enum '" + std::string(text_of(from->m_name)) + "' has variants with a payload and cannot be cast to a number; use 'match'");
            return true;
        }
    }
    if (!target.known()) return true;   // a generic parameter: checked after instantiation
    if (target.m_kind != Kind::Int || target.m_literal) {
        m_diag.error(cast->m_span, "T0049", spelling + " can turn enum '" + std::string(text_of(from->m_name)) + "' only into an integer type, found '" + describe(target) + "'");
        return true;
    }
    if (cast->m_cast_kind == CastKind::Static) {
        // value-preserving: every variant's value must fit the target ('as' wraps instead)
        const EnumValues values = evaluate_enum_values(*from, visible_constants(), m_pass0.target().m_pointer_width, m_diag);
        for (size_t i = 0; i < values.m_values.size(); ++i) {
            if (!values.m_known[i]) continue;
            ConstValue value = ConstValue::from_int(values.m_values[i]);
            value.m_unsigned = values.m_unsigned;
            if (!value.fits(target.m_bits, target.m_signed)) {
                m_diag.error(cast->m_span, "T0049", "@static_cast of enum '" + std::string(text_of(from->m_name)) + "' to '" + describe(target) + "' would lose the value " +
                                               value.to_string() + " of variant '" + std::string(text_of(from->m_variants[i].m_name)) + "'; use 'as' to wrap explicitly");
                break;
            }
        }
    }
    return true;
}

void TypeCheckerPass2::check_named_cast(const CastExpr* cast) {
    using Kind = StaticType::Kind;
    StaticType target = static_type_of(cast->m_target);
    const StaticType source = infer_type(cast->m_operand);
    const SourceSpan span = cast->m_span;
    const unsigned pointer_bits = m_pass0.target().m_pointer_width;

    const char* spelling = "@static_cast";
    switch (cast->m_cast_kind) {
        case CastKind::Dynamic: spelling = "@dynamic_cast"; break;
        case CastKind::Reinterpret: spelling = "@reinterpret_cast"; break;
        case CastKind::Bit: spelling = "@bit_cast"; break;
        case CastKind::Try: spelling = "'as?'"; break;
        case CastKind::Must: spelling = "'as!'"; break;
        default: break;
    }
    const std::string name = spelling;
    auto fail = [&](const std::string& message) { m_diag.error(span, "T0050", message); };
    auto would_discard_const = [&] { return source.is_view() && source.m_const && target.is_view() && !target.m_const; };

    if (cast->m_target != nullptr && cast->m_target->m_kind == TypeNodeKind::Never) {
        fail(name + " can not target the never type '!'");
        return;
    }
    // `@dynamic_cast<*T?>(p)` states that the result may be null; every other cast works on plain values.
    if (target.is_optional()) {
        if (cast->m_cast_kind != CastKind::Dynamic) {
            fail(name + " can not produce the optional type '" + describe(target) + "'; cast to '" +
                 (target.m_pointee ? describe(*target.m_pointee) : std::string("T")) + "'" +
                 (cast->m_cast_kind == CastKind::Try ? " ('as?' already gives an optional)" : " and let it convert implicitly"));
            return;
        }
        if (target.m_pointee) target = StaticType(*target.m_pointee);
    }
    if (source.is_optional() || source.m_kind == Kind::Null) {
        fail(name + " can not convert '" + describe(source) + "'; " +
             (source.is_optional() ? "check it first with 'if (x)' so it is a plain value" : "'null' has no representation to cast"));
        return;
    }

    switch (cast->m_cast_kind) {
    // -----------------------------------------------------------------------------------------
    case CastKind::Static: {
        if (!target.known() || !source.known()) return;
        if (target.m_kind == Kind::Void) return; // explicitly discard a value
        if (target.m_kind == Kind::Bool && source.m_kind != Kind::Bool) {
            fail("cannot " + name + " '" + describe(source) + "' to 'bool'; compare explicitly, e.g. 'x != 0'");
            return;
        }
        const bool source_numeric = source.is_numeric() || source.m_kind == Kind::Bool;
        if (target.is_numeric() && source_numeric) {
            if (target.m_kind == Kind::Int && !target.m_literal) {
                // A constant operand must be representable: static_cast never truncates silently.
                const ConstTable constants = visible_constants();
                const ConstEvaluator evaluator(constants, m_diag, pointer_bits, m_namespace);
                if (auto value = evaluator.evaluate(cast->m_operand, /*report=*/false)) {
                    const ConstValue integer = value->m_kind == ConstValue::Kind::Int ? *value : ConstValue::from_int(value->as_int());
                    if (!integer.fits(target.m_bits, target.m_signed)) {
                        fail("constant " + integer.to_string() + " does not fit in '" + describe(target) + "' (" + name +
                             " never truncates constants; use '" + "as" + "' to wrap explicitly)");
                    }
                }
            }
            return;
        }
        if (source.is_view() && target.is_view()) {
            if (target.m_kind == Kind::Reference && source.m_kind == Kind::Pointer) {
                fail("cannot " + name + " a pointer to a reference; dereference it instead");
            } else if (would_discard_const()) {
                fail(name + " from '" + describe(source) + "' to '" + describe(target) + "' would discard 'const'");
            } else if (source.m_pointee && target.m_pointee && !same_type(*source.m_pointee, *target.m_pointee) &&
                       !is_pointee_void(source) && !is_pointee_void(target) && source.m_pointee->known() &&
                       target.m_pointee->known()) {
                fail("cannot " + name + " between unrelated pointer types '" + describe(source) + "' and '" +
                     describe(target) + "'; use @reinterpret_cast");
            }
            return;
        }
        if ((source.is_view() && target.m_kind == Kind::Int) || (source.m_kind == Kind::Int && target.is_view())) {
            fail(name + " does not convert between pointers and integers; use @reinterpret_cast");
            return;
        }
        if (source.m_kind == Kind::Named && target.m_kind == Kind::Named && same_type(source, target)) return;
        fail("cannot " + name + " '" + describe(source) + "' to '" + describe(target) + "'");
        return;
    }
    // -----------------------------------------------------------------------------------------
    case CastKind::Dynamic: {
        if (target.m_kind != Kind::Pointer) {
            if (target.known()) fail(name + " needs a pointer target type (the result is null when the cast fails), found '" + describe(target) + "'");
            return;
        }
        // The target must designate a concrete data type, not a primitive.
        if (target.m_pointee) {
            const StaticType& to = *target.m_pointee;
            if ((to.known() && to.m_kind != Kind::Named) ||
                (to.m_kind == Kind::Named && (m_pass0.find_interface(to.m_name) != nullptr || m_pass0.find_enum(to.m_name, to.m_module) != nullptr))) {
                fail(name + " target must point to a class or struct, found '" + describe(*target.m_pointee) + "'");
                return;
            }
        }
        if (!source.known()) return;
        const StaticType* from = source.is_view() ? source.m_pointee.get() : nullptr;
        const bool is_interface_view = from != nullptr && from->m_kind == Kind::Named && m_pass0.find_interface(from->m_name) != nullptr;
        const bool known_not_interface = from == nullptr || (from->known() && !(from->m_kind == Kind::Named && m_pass0.find_interface(from->m_name) == nullptr && m_pass0.find_class(from->m_name, from->m_module) == nullptr));
        if (!is_interface_view && known_not_interface) {
            fail(name + " needs a view of an interface (&Interface / *Interface) as operand, found '" + describe(source) + "'; use @static_cast for statically known types");
            return;
        }
        if (would_discard_const()) fail(name + " would discard 'const'");
        return;
    }
    // -----------------------------------------------------------------------------------------
    case CastKind::Reinterpret: {
        if (!target.known() || !source.known()) return;
        auto pointer_sized = [&](const StaticType& t) { return t.m_kind == Kind::Int && (t.m_literal || t.m_bits == pointer_bits); };
        if (target.m_kind == Kind::Reference) {
            fail(name + " can not produce a reference; cast to a pointer and dereference it");
            return;
        }
        if (source.is_view() && target.m_kind == Kind::Pointer) {
            if (would_discard_const()) fail(name + " from '" + describe(source) + "' to '" + describe(target) + "' would discard 'const'");
            return;
        }
        if (source.is_view() && target.m_kind == Kind::Int) {
            if (!pointer_sized(target)) {
                fail(name + " from a pointer needs a pointer-sized integer (usize or isize); '" + describe(target) + "' has " +
                     std::to_string(target.m_bits) + " bits but pointers have " + std::to_string(pointer_bits) + " on this target");
            }
            return;
        }
        if (source.m_kind == Kind::Int && target.m_kind == Kind::Pointer) {
            if (!pointer_sized(source)) {
                fail(name + " to a pointer needs a pointer-sized integer (usize or isize); '" + describe(source) + "' has " +
                     std::to_string(source.m_bits) + " bits but pointers have " + std::to_string(pointer_bits) + " on this target");
            }
            return;
        }
        fail(name + " only converts between pointers and pointer-sized integers ('" + describe(source) + "' to '" +
             describe(target) + "'); use @static_cast for numeric conversions or @bit_cast to reinterpret the bits of a value");
        return;
    }
    // -----------------------------------------------------------------------------------------
    case CastKind::Bit: {
        if (target.m_kind == Kind::Reference || source.m_kind == Kind::Reference) {
            fail(name + " can not convert references; use @reinterpret_cast on a pointer");
            return;
        }
        if (!target.known() || !source.known() || source.m_literal) return;
        const auto target_size = type_size(target);
        const auto source_size = type_size(source);
        if (!target_size || !source_size) {
            const StaticType& unsized = !target_size ? target : source;
            fail(name + " needs types of known size; the size of '" + describe(unsized) + "' is not known at compile time");
            return;
        }
        if (*target_size != *source_size) {
            fail(name + " requires types of the same size: '" + describe(source) + "' is " + std::to_string(*source_size) +
                 " byte(s) but '" + describe(target) + "' is " + std::to_string(*target_size) + " byte(s)");
        }
        return;
    }
    // -----------------------------------------------------------------------------------------
    case CastKind::Try:
    case CastKind::Must: {
        if (!target.known() || !source.known()) return;
        if (!source.is_numeric() || !target.is_numeric()) {
            if (source.is_view() || target.is_view() || source.m_kind == Kind::Named || target.m_kind == Kind::Named) {
                fail(name + " converts between number types, not '" + describe(source) + "' to '" + describe(target) +
                     "': a reference to a derived class already converts to its base, and a checked cast down to a derived class needs the "
                     "class tables of 'virtual', which are not there yet");
            } else {
                fail(name + " converts between number types (integers and floats), not '" + describe(source) + "' to '" + describe(target) + "'" +
                     (target.m_kind == Kind::Bool || source.m_kind == Kind::Bool ? "; compare explicitly, e.g. 'x != 0'" : ""));
            }
            return;
        }
        if (cast->m_cast_kind != CastKind::Must || target.m_kind != Kind::Int || target.m_literal) return;
        // a constant that never converts would stop the program every time: say so now
        const ConstTable constants = visible_constants();
        const ConstEvaluator evaluator(constants, m_diag, pointer_bits, m_namespace);
        const auto value = evaluator.evaluate(cast->m_operand, /*report=*/false);
        if (!value) return;
        bool fits = true;
        if (value->m_kind == ConstValue::Kind::Float) {
            const double real = value->m_float;
            fits = std::isfinite(real) && std::trunc(real) == real && std::fabs(real) < 9.2e18 &&
                   ConstValue::from_int(static_cast<int64_t>(real)).fits(target.m_bits, target.m_signed);
        } else if (value->m_kind == ConstValue::Kind::Int) {
            fits = value->fits(target.m_bits, target.m_signed);
        }
        if (!fits) fail("the constant " + value->to_string() + " does not fit in '" + describe(target) + "', so 'as!' would always stop the program");
        return;
    }
    default: return;
    }
}

// ---------------------------------------------------------------------------------------------
// Overloads: which of the functions of one name a call means
// ---------------------------------------------------------------------------------------------

bool TypeCheckerPass2::grade_call(const FunctionDeclNode* fn, const CallExpr* call, std::vector<int>& grades) {
    using Kind = StaticType::Kind;
    // 0: exact (the same type, a literal to its own type, a view gaining `const`); 1: fits (a literal to another type of its kind
    // that holds it, a wider number, `T` to `T?`, a type not known here); 2: an integer literal to a float (`scale(3)` picks `i64`
    // over `f64`); 3: converts (one `ctor ~From<T>`); -1: does not take it
    const auto grade = [&](const StaticType& to, const ExprNode* value) {
        // `x: T` of `fn pick<T>`: any value (the generic loses to a non-generic that fits as well)
        const bool type_parameter = to.m_kind == Kind::Named && to.m_params.empty() &&
                                    std::ranges::any_of(fn->m_type_params, [&](const auto& param) { return param.m_name == to.m_name; });
        if (!to.known() || type_parameter) return 1;
        if (fast_cast<const StringLiteralExpr*>(value) != nullptr) {
            // the checker leaves a string literal untyped: it is a `StringView`, a `*const u8` for C, or one conversion away
            if (to.m_kind == Kind::Named && text_of(to.m_name) == "StringView") return 0;
            if (to.m_kind == Kind::Pointer && to.m_const) return 1;
            if (to.m_kind != Kind::Named) return -1;
            const ClassDeclNode* cls = m_pass0.find_class(to.m_name, to.m_module);
            const auto takes_text = [&](const FunctionDeclNode* ctor) {
                const StaticType source = static_type_of(ctor->m_params.front().m_type);
                return source.m_kind == Kind::Named && text_of(source.m_name) == "StringView";
            };
            return cls != nullptr && std::ranges::count_if(conversions(cls), takes_text) == 1 ? 3 : -1;
        }
        const StaticType from = infer_type(value);
        if (!from.known()) return 1;
        if (m_grading_operator && to.m_kind == Kind::Reference && to.m_pointee && !from.is_view()) {
            // `a == b` with `operator==(this &const self, other: &const T)`: `b` is passed as `&b`
            return same_type(*to.m_pointee, from) ? 0 : -1;
        }
        if (conversion_error(to, from).empty()) {
            if (from.m_literal && from.is_numeric()) {   // `7` is an `i32` and `1.5` an `f64` of their own; any other type that holds them fits
                const bool own = (from.m_kind == Kind::Int && to.m_kind == Kind::Int && to.m_bits == 32 && to.m_signed && !to.m_char) ||
                                 (from.m_kind == Kind::Float && to.m_kind == Kind::Float && to.m_bits == 64);
                return own ? 0 : from.m_kind == to.m_kind ? 1 : 2;
            }
            if (same_type(to, from)) return 0;
            if (to.is_view() && from.m_kind == to.m_kind) {
                StaticType relaxed = from;
                relaxed.m_const = to.m_const;
                if (same_type(to, relaxed)) return 0;
            }
            return 1;
        }
        if (to.m_kind == Kind::Named) {
            if (const ClassDeclNode* cls = m_pass0.find_class(to.m_name, to.m_module)) {
                const auto takes = [&](const FunctionDeclNode* ctor) {
                    const StaticType source = static_type_of(ctor->m_params.front().m_type);
                    return !source.known() || conversion_error(source, from).empty();
                };
                if (std::ranges::count_if(conversions(cls), takes) == 1) return 3;
            }
        }
        return -1;
    };
    const auto& params = fn->m_params;
    const bool has_pack = !params.empty() && params.back().m_pack;
    const size_t fixed = has_pack ? params.size() - 1 : params.size();
    std::vector<bool> given(fixed, false);
    grades.assign(call->m_args.size(), 1);
    size_t next = 0;
    for (size_t k = 0; k < call->m_args.size(); ++k) {
        const CallArg& arg = call->m_args[k];
        if (fast_cast<const SpreadExpr*>(arg.m_expr) != nullptr) {
            if (!has_pack) return false;   // `f(a, rest...)`: only a function with a pack takes a pack on
            continue;
        }
        size_t index = fixed;
        if (arg.m_label == INVALID_SYMBOL_ID) {
            if (next >= fixed) {
                if (has_pack || fn->m_c_variadic) continue;   // a value of the pack
                return false;
            }
            index = next++;
        } else {
            for (size_t i = 0; i < fixed; ++i) {
                if (params[i].m_name == arg.m_label) index = i;
            }
            if (index == fixed || given[index]) return false;
        }
        given[index] = true;
        grades[k] = grade(static_type_of(params[index].m_type), arg.m_expr);
        if (grades[k] < 0) return false;
    }
    for (size_t i = 0; i < fixed; ++i) {
        if (!given[i] && params[i].m_default_value == nullptr) return false;
    }
    return true;
}

const FunctionDeclNode* TypeCheckerPass2::choose_overload(const std::vector<FunctionDeclNode*>& candidates, const CallExpr* call, std::string_view display) {
    if (const auto known = m_chosen_overload.find(call); known != m_chosen_overload.end()) return known->second;   // checked once already
    struct Graded {
        const FunctionDeclNode* m_fn;
        std::vector<int> m_grades;
    };
    std::vector<Graded> viable;
    for (const FunctionDeclNode* fn : candidates) {
        Graded graded{fn, {}};
        if (grade_call(fn, call, graded.m_grades)) viable.push_back(std::move(graded));
    }
    const auto generic = [](const FunctionDeclNode* fn) { return !fn->m_type_params.empty(); };
    // at least as good for every argument and better for one; when they are as good, a non-generic beats a generic
    const auto better = [&](const Graded& a, const Graded& b) {
        bool strictly = false;
        for (size_t i = 0; i < a.m_grades.size(); ++i) {
            if (a.m_grades[i] > b.m_grades[i]) return false;
            strictly = strictly || a.m_grades[i] < b.m_grades[i];
        }
        return strictly || (generic(b.m_fn) && !generic(a.m_fn));
    };
    for (const Graded& a : viable) {
        if (std::ranges::all_of(viable, [&](const Graded& b) { return &a == &b || better(a, b); })) {
            m_chosen_overload.emplace(call, a.m_fn);
            return a.m_fn;
        }
    }
    const auto parameters = [](const FunctionDeclNode* fn) {
        std::string text = "(";
        for (size_t i = 0; i < fn->m_params.size(); ++i) text += (i == 0 ? "" : ", ") + type_to_string(fn->m_params[i].m_type) + (fn->m_params[i].m_pack ? "..." : "");
        return text + ")";
    };
    if (viable.empty()) {
        std::string given = "(";
        for (size_t k = 0; k < call->m_args.size(); ++k) {
            const StaticType type = infer_type(call->m_args[k].m_expr);
            given += (k == 0 ? "" : ", ") + (call->m_args[k].m_label != INVALID_SYMBOL_ID ? std::string(text_of(call->m_args[k].m_label)) + ": " : std::string()) +
                     (type.known() ? describe(type) : std::string("?"));
        }
        m_diag.error(call->m_span, "T0081", "no overload of '" + std::string(display) + "' takes " + given + "): it is declared for " +
                                    join(candidates, ", ", [&](const FunctionDeclNode* fn) { return parameters(fn); }));
        return nullptr;
    }
    // `twice(x)` with `x: T` in a generic body: the instance's types choose, when it is lowered
    const auto untyped = [&](const CallArg& arg) { return fast_cast<const StringLiteralExpr*>(arg.m_expr) == nullptr && !infer_type(arg.m_expr).known(); };
    if (std::ranges::any_of(call->m_args, untyped)) {
        m_deferred_overloads.insert(call);
        return nullptr;
    }
    // the ones no other beats: each is as good as another for some argument and worse for another
    std::vector<const FunctionDeclNode*> best;
    for (const Graded& a : viable) {
        if (std::ranges::none_of(viable, [&](const Graded& b) { return &a != &b && better(b, a); })) best.push_back(a.m_fn);
    }
    m_diag.error(call->m_span, "T0081", "the call of '" + std::string(display) + "' fits more than one overload as well: " +
                                join(best, " and ", [&](const FunctionDeclNode* fn) { return parameters(fn); }) +
                                "; give an argument its type ('7 as u8') to choose one");
    return nullptr;
}

const FunctionDeclNode* TypeCheckerPass2::method_for_call(const ClassDeclNode* cls, SymbolID name, const CallExpr* call, SymbolID* declared_in, bool& failed) {
    failed = false;
    if (cls == nullptr) return nullptr;
    const std::vector<FunctionDeclNode*> set = m_pass0.method_overloads(cls, name);
    if (set.empty()) return m_pass0.find_method_inherited(cls, name, declared_in);
    const FunctionDeclNode* chosen = choose_overload(set, call, std::string(text_of(cls->m_name)) + "::" + std::string(text_of(name)));
    failed = chosen == nullptr;
    if (chosen != nullptr && declared_in != nullptr) {
        constexpr int MAX_DEPTH = 64;
        const ClassDeclNode* holder = cls;
        for (int depth = 0; depth < MAX_DEPTH && holder != nullptr; ++depth, holder = m_pass0.base_class(holder)) {
            if (std::ranges::contains(holder->m_methods, chosen) || chosen->m_owner == holder->m_name) {
                *declared_in = holder->m_name;
                break;
            }
        }
    }
    return chosen;
}

} // namespace fool
