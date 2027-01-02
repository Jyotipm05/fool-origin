//
// AST -> HIR lowering (split out of Lower.cpp).
//

/**
 * @file LowerExpressions.cpp
 * @brief Lowerer: expressions (calls, operators, members, literals, intrinsics).
 */

module;

#include <functional>
#include <cstdint>
#include <algorithm>
#include <deque>
#include <map>
#include <mutex>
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

namespace {


/// `(x) => print(x)` where the result is `void`: the same lambda whose body ends with the statement `print(x);` instead of
/// `return print(x);` (a function that returns nothing returns no value). Made once per lambda and kept for the whole run.
const LambdaExpr* without_result(const LambdaExpr* lambda) {
    struct Copy {
        LambdaExpr m_lambda;
        FunctionDeclNode m_function;
        ExprStmt m_statement;
    };
    static std::mutex mutex;
    static std::unordered_map<const LambdaExpr*, std::unique_ptr<Copy>> copies;
    const std::scoped_lock lock(mutex);
    std::unique_ptr<Copy>& copy = copies[lambda];
    if (copy == nullptr) {
        const auto* ret = fast_cast<const ReturnStmt*>(lambda->m_function->m_body.back());
        copy = std::make_unique<Copy>(Copy{*lambda, *lambda->m_function, ExprStmt(ret->m_value)});
        copy->m_statement.m_span = ret->m_span;
        copy->m_function.m_body.back() = &copy->m_statement;
        copy->m_lambda.m_function = &copy->m_function;
    }
    return &copy->m_lambda;
}
} // namespace

TypeId Lowerer::literal_type(TypeId expected, TypeKind kind, TypeId fallback) const {
    if (expected == NO_TYPE) return fallback;
    const Type* type = &ty(expected);
    if (type->m_kind == TypeKind::Optional) type = &ty(type->m_inner);
    if (type->m_kind != kind) return fallback;
    return type == &ty(expected) ? expected : ty(expected).m_inner;
}

ExprPtr Lowerer::lower_expr(const ExprNode* e, TypeId expected) {
    if (e == nullptr) fail("L0014", "missing expression", SourceSpan{});
    if (const auto held = m_prelowered.find(e); held != m_prelowered.end()) {   // a value lowered before (the argument of a conversion)
        ExprPtr out = std::move(held->second);
        m_prelowered.erase(held);
        return out;
    }
    if (const auto* literal = fast_cast<const IntegerLiteralExpr*>(e)) {
        if (const TypeId real = literal_type(expected, TypeKind::Float, NO_TYPE); real != NO_TYPE && !literal->m_is_char) {
            // An integer literal adapts to a floating-point context (`scale: f32 = 1`).
            ExprPtr out = node(ExprKind::FloatLit, real, e->m_span);
            out->m_float = static_cast<double>(literal->m_value);
            return out;
        }
        // Without a type from its context a literal is the first of i32, i64, u64 and u128 that holds it (a literal is never negative:
        // `m_value` below 0 is the bits of one above INT64_MAX), so `10000000000000000000 as u128` is not sign-extended.
        const bool fits_i32 = literal->m_high == 0 && literal->m_value >= INT32_MIN && literal->m_value <= INT32_MAX;
        const char* fallback = literal->m_is_char ? "char" : fits_i32 ? "i32" : literal->m_high != 0 ? "u128" : literal->m_value < 0 ? "u64" : "i64";
        ExprPtr out = node(ExprKind::IntLit, literal_type(expected, TypeKind::Int, prim(fallback)), e->m_span);
        out->m_int = literal->m_value;
        out->m_high = literal->m_high;
        if (literal->m_high != 0 && ty(out->m_type).m_bits <= 64) {
            fail("L0014", "integer literal " + Wide128::words(literal->m_high, static_cast<uint64_t>(literal->m_value)).to_string(false) +
                 " does not fit in '" + m_module.m_types.text(out->m_type) + "' (only 'i128' and 'u128' hold values above 2^64 - 1)", e->m_span);
        }
        return out;
    }
    if (const auto* literal = fast_cast<const FloatLiteralExpr*>(e)) {
        ExprPtr out = node(ExprKind::FloatLit, literal_type(expected, TypeKind::Float, prim("f64")), e->m_span);
        out->m_float = literal->m_value;
        return out;
    }
    if (const auto* literal = fast_cast<const BooleanLiteralExpr*>(e)) {
        ExprPtr out = node(ExprKind::BoolLit, bool_type(), e->m_span);
        out->m_int = literal->m_value ? 1 : 0;
        return out;
    }
    if (const auto* literal = fast_cast<const StringLiteralExpr*>(e)) {
        // `u8"..."` (valid UTF-8, checked by the lexer) is a Utf8View, a plain literal a StringView or, in a `*const u8` context, a pointer.
        const bool utf8 = literal->m_value.starts_with("u8");
        TypeId text_type = named_in_scope(StringInterner::get().intern(utf8 ? "Utf8View" : "StringView"));
        if (!utf8 && expected != NO_TYPE && ty(expected).m_kind == TypeKind::Pointer) {
            const Type& pointee = ty(ty(expected).m_inner);
            if (pointee.m_kind == TypeKind::Int && pointee.m_bits == 8) text_type = expected;   // a literal doubles as `*const u8`
        }
        ExprPtr out = node(ExprKind::StrLit, text_type, e->m_span);
        out->m_text = std::string(utf8 ? literal->m_value.substr(2) : literal->m_value);
        return out;
    }
    if (fast_cast<const NullLiteralExpr*>(e) != nullptr) {
        if (expected == NO_TYPE || ty(expected).m_kind != TypeKind::Optional) fail("L0014", "'null' needs an optional type from its context", e->m_span);
        return node(ExprKind::NullLit, expected, e->m_span);
    }
    if (const auto* id = fast_cast<const IdentifierExpr*>(e)) {
        // `const g: fn(i32) -> i32 = twice;`: an overloaded function as a value is the one whose parameters the written type names
        if (!find_local(id->m_identifier) && m_pass0->find_function_from(current_namespace(), id->m_identifier) == nullptr) {
            if (const std::vector<FunctionDeclNode*> set = m_pass0->overloads_from(current_namespace(), id->m_identifier); !set.empty()) {
                const bool typed = expected != NO_TYPE && ty(expected).m_kind == TypeKind::Function;
                for (const FunctionDeclNode* fn : set) {
                    if (!typed || !fn->m_type_params.empty() || fn->m_params.size() != ty(expected).m_params.size()) continue;
                    bool same = true;
                    for (size_t k = 0; k < fn->m_params.size() && same; ++k) same = lower_type(fn->m_params[k].m_type) == ty(expected).m_params[k];
                    if (same) return lower_function_value(fn, id->m_span);
                }
                fail("L0100", "'" + name_of(id->m_identifier) + "' has several parameter lists: " +
                              (typed ? "none takes the parameters of '" + m_module.m_types.text(expected) + "'" : "write the type of the one you mean ('const g: fn(i32) -> i32 = " + name_of(id->m_identifier) + ";')"),
                     id->m_span);
            }
        }
        return lower_identifier(id);
    }
    if (const auto* unary = fast_cast<const UnaryExpr*>(e)) return lower_unary(unary, expected);
    if (const auto* binary = fast_cast<const BinaryExpr*>(e)) return lower_binary(binary, expected);
    if (const auto* cast = fast_cast<const CastExpr*>(e)) {
        ExprPtr operand = lower_expr(cast->m_operand, NO_TYPE);
        const TypeId target = lower_type(cast->m_target);
        // a cast of an optional the checker narrowed (`if x == null { return; } x as u64`): of its value
        if (ty(operand->m_type).m_kind == TypeKind::Optional && ty(target).m_kind != TypeKind::Optional) {
            const TypeId inner = ty(operand->m_type).m_inner;
            operand = wrap_one(ExprKind::Unwrap, inner, std::move(operand));
        }
        // An enum value can be turned into its number, never the other way round (the checker rejects that).
        const Type& from_type = ty(operand->m_type);
        if (from_type.m_kind == TypeKind::Named && m_module.find_enum(from_type) != nullptr) {
            if (!m_module.find_enum(from_type)->is_plain()) fail("L0014", "a cast of an enum with payloads", e->m_span);
            if (ty(target).m_kind != TypeKind::Int) fail("L0014", "a cast of an enum to a non-integer type", e->m_span);
        }
        const auto is_number = [&](TypeId t) { return ty(t).m_kind == TypeKind::Int || ty(t).m_kind == TypeKind::Float; };
        if (ty(target).m_kind == TypeKind::Array && ty(target).m_simd && operand->m_type != target) {
            // `x as Simd<u32, 4>`: every lane is `x`
            if (cast->m_cast_kind != CastKind::Unchecked || (!is_number(operand->m_type) && ty(operand->m_type).m_kind != TypeKind::Bool))
                fail("L0014", "only a number (or a bool, for a mask) can be cast to '" + m_module.m_types.text(target) + "' with 'as'", e->m_span);
            return splat(std::move(operand), target, e->m_span);
        }
        if ((cast->m_cast_kind == CastKind::Try || cast->m_cast_kind == CastKind::Must) &&
            (!is_number(operand->m_type) || !is_number(target))) {
            fail("L0014", "'as?' and 'as!' convert between number types", e->m_span);
        }
        ExprPtr out = node(ExprKind::Cast, cast->m_cast_kind == CastKind::Try ? optional_of(target) : target, e->m_span);   // `as?`: a `T?`
        out->m_cast = cast->m_cast_kind;
        out->m_operands.push_back(std::move(operand));
        return out;
    }
    if (const auto* member = fast_cast<const MemberExpr*>(e)) return lower_member(member);
    if (const auto* index = fast_cast<const IndexExpr*>(e)) return lower_index(index);
    if (const auto* call = fast_cast<const CallExpr*>(e)) return lower_call(call, expected);
    if (const auto* literal = fast_cast<const StructLiteralExpr*>(e)) return lower_struct_literal(literal, expected);
    if (const auto* match = fast_cast<const MatchExpr*>(e)) return lower_match_expr(match, expected);
    if (const auto* lambda = fast_cast<const LambdaExpr*>(e)) {
        if (expected != NO_TYPE) m_lambda_target = LambdaTarget{lambda, expected, {}, NO_TYPE};   // else: a generic call's parts, if any
        return lower_lambda(lambda);
    }
    if (const auto* intrinsic = fast_cast<const IntrinsicCallExpr*>(e); intrinsic != nullptr && intrinsic->m_type != nullptr && name_of(intrinsic->m_name) == "declval") {
        // A made-up value of a type, for `@type_of`: a local nobody initializes, dropped with the rest of the expression.
        if (m_type_of_depth == 0) fail("L0014", "'@declval<T>()' outside '@type_of(...)' (it is never evaluated)", e->m_span);
        const LocalId local = declare(INVALID_SYMBOL_ID, lower_type(intrinsic->m_type), true, false);
        ExprPtr out = node(ExprKind::Local, m_fn->m_locals[local].m_type, e->m_span);
        out->m_local = local;
        return out;
    }
    if (const auto* intrinsic = fast_cast<const IntrinsicCallExpr*>(e); intrinsic != nullptr && intrinsic->m_type == nullptr && name_of(intrinsic->m_name) == "try") {
        return lower_try(intrinsic);
    }
    if (const auto* pick = fast_cast<const IntrinsicCallExpr*>(e); pick != nullptr && pick->m_type == nullptr && pick->m_args.size() == 3 && name_of(pick->m_name) == "?:") {
        return lower_choice(pick, expected);
    }
    if (const auto* must = fast_cast<const IntrinsicCallExpr*>(e); must != nullptr && must->m_type == nullptr && must->m_args.size() == 1 && name_of(must->m_name) == "!") {
        return lower_must_unwrap(must);
    }
    if (const auto* tuple = fast_cast<const IntrinsicCallExpr*>(e); tuple != nullptr && tuple->m_type == nullptr && name_of(tuple->m_name) == "tuple") {
        return lower_tuple(tuple, expected);
    }
    if (const auto* items = fast_cast<const IntrinsicCallExpr*>(e); items != nullptr && items->m_type == nullptr && name_of(items->m_name) == "{}") {
        return lower_list_items(items, expected);
    }
    if (const auto* intrinsic = fast_cast<const IntrinsicCallExpr*>(e); intrinsic != nullptr && intrinsic->m_type != nullptr && name_of(intrinsic->m_name) == "slice") {
        // `@slice<Animal>(dog)`: the base part of a derived value, by value (what is left of the derived part is not copied)
        if (intrinsic->m_args.size() != 1) fail("L0014", "'@slice' takes one argument", e->m_span);
        const TypeId target = lower_type(intrinsic->m_type);
        if (m_drops.kind_of(target) != DropKind::None) {
            fail("L0014", "'@slice<" + m_module.m_types.text(target) + ">' would copy a value that has a destructor: one owner drops it. Borrow the base instead ('&" +
                 m_module.m_types.text(target) + "' accepts a derived object)", e->m_span);
        }
        ExprPtr value = to_value(lower_expr(intrinsic->m_args[0], NO_TYPE));
        if (value->m_type != target && !derives_from(value->m_type, target)) {
            fail("L0014", "'" + m_module.m_types.text(value->m_type) + "' does not derive from '" + m_module.m_types.text(target) + "'", e->m_span);
        }
        while (value->m_type != target) {
            const ClassView view = class_view(value->m_type, e->m_span);
            value = project_base(std::move(value), view, e->m_span);
        }
        return value;
    }
    if (const auto* intrinsic = fast_cast<const IntrinsicCallExpr*>(e); intrinsic != nullptr && intrinsic->m_type != nullptr && name_of(intrinsic->m_name) == "needs_drop") {
        ExprPtr out = node(ExprKind::BoolLit, bool_type(), e->m_span);
        out->m_int = m_drops.kind_of(lower_type(intrinsic->m_type)) != DropKind::None ? 1 : 0;
        return out;
    }
    if (const auto* intrinsic = fast_cast<const IntrinsicCallExpr*>(e); intrinsic != nullptr && intrinsic->m_type == nullptr) {
        if (name_of(intrinsic->m_name) == "len") {
            // `@len(args)` / `@len(Ts)`: the number of values of the pack in this instance
            const auto* id = intrinsic->m_args.size() == 1 ? fast_cast<const IdentifierExpr*>(intrinsic->m_args[0]) : nullptr;
            if (id == nullptr) fail("L0014", "'@len' takes a pack", e->m_span);
            size_t count = 0;
            if (m_pack.has_value() && (id->m_identifier == m_pack->m_values || id->m_identifier == m_pack->m_types)) count = m_pack->m_size;
            else count = pack_size(id->m_identifier);
            ExprPtr out = node(ExprKind::IntLit, prim("usize"), e->m_span);
            out->m_int = static_cast<int64_t>(count);
            return out;
        }
        if (const std::string intr = name_of(intrinsic->m_name);
            intr == "option" || intr == "info" || intr == "version" || intr == "has" || intr == "feature") {
            ConstValue value;
            std::string error;
            if (!resolve_package_fact(intr, std::span<const ExprNode* const>(intrinsic->m_args.data(), intrinsic->m_args.size()),
                                      &m_pass0->facts(), m_pass0->definitions(), value, error)) {
                fail(intr == "option" ? "L0103" : "L0104", std::move(error), e->m_span);
            }
            if (value.is_text()) {
                std::string literal = "\"";
                for (const char c : StringInterner::get().resolve(value.m_text)) {
                    if (c == '"' || c == '\\') { literal += '\\'; literal += c; }
                    else if (c == '\n') literal += "\\n";
                    else if (c == '\r') literal += "\\r";
                    else if (c == '\t') literal += "\\t";
                    else literal += c;
                }
                ExprPtr out = node(ExprKind::StrLit, named_in_scope(StringInterner::get().intern("StringView")), e->m_span);
                out->m_text = literal + "\"";
                return out;
            }
            if (value.m_kind == ConstValue::Kind::Bool) {
                ExprPtr out = node(ExprKind::BoolLit, bool_type(), e->m_span);
                out->m_int = value.m_bool ? 1 : 0;
                return out;
            }
            ExprPtr out = node(ExprKind::IntLit, prim(value.fits(32, true) ? "i32" : "i64"), e->m_span);
            out->m_int = value.m_int;
            return out;
        }
        if (name_of(intrinsic->m_name) == "unreachable") {
            Type never;
            never.m_kind = TypeKind::Never;
            ExprPtr out = node(ExprKind::Call, m_module.m_types.intern(std::move(never)), e->m_span);
            out->m_text = "@unreachable";
            return out;
        }
        if (ExprPtr out = lower_pointer_intrinsic(intrinsic)) return out;
    }
    if (const auto* intrinsic = fast_cast<const IntrinsicCallExpr*>(e); intrinsic != nullptr && intrinsic->m_type != nullptr) {
        ExprPtr out = node(ExprKind::SizeOf, prim("usize"), e->m_span);
        out->m_subject = lower_type(intrinsic->m_type);
        out->m_index = name_of(intrinsic->m_name) == "align_of" ? 1 : 0;
        return out;
    }
    if (fast_cast<const IntrinsicCallExpr*>(e) != nullptr) fail("L0014", "reflection (not evaluated yet)", e->m_span);
    if (const auto* path = fast_cast<const PathExpr*>(e)) {
        size_t index = 0;
        if (const EnumDeclNode* en = variant_path(path, index)) return lower_enum_value(en, index, {}, e->m_span, path, expected);
        if (const VarDeclNode* global = m_pass0->find_namespace_global({path->m_segments.begin(), path->m_segments.end()}, current_namespace())) {
            return lower_global(global, e->m_span);
        }
        if (ExprPtr function = lower_static_function_value(path)) return function;
        fail("L0014", "qualified paths other than enum variants and namespace constants (not lowerable yet)", e->m_span);
    }
    fail("L0014", "unsupported expression", e->m_span);
}

ExprPtr Lowerer::lower_operand(const ExprNode* e, TypeId expected, Steps& steps) {
    const PreludeScope apart(*this, m_prelude != nullptr ? &steps : nullptr);
    return lower_expr(e, expected);
}

void Lowerer::run_in_order(const std::vector<ExprPtr*>& operands, std::vector<Steps>& steps) {
    size_t end = steps.size();
    while (end > 0 && steps[end - 1].empty()) --end;
    for (size_t i = 0; i < end; ++i) {
        for (Stmt& step : steps[i]) m_prelude->push_back(std::move(step));
        if (i + 1 < end) hold_value(*operands[i], *m_prelude);
    }
}

void Lowerer::hold_in_local(ExprPtr& value, Steps& out) {
    const SourceSpan span = value->m_span;
    const LocalId local = declare(StringInterner::get().intern("__held" + std::to_string(m_try_count++)), value->m_type, true, false);
    m_settled.insert(local);
    Stmt let = make_stmt(StmtKind::Let, span);
    let.m_local = local;
    let.m_expr = std::move(value);
    out.push_back(std::move(let));
    value = local_read(local, span);
}

void Lowerer::hold_value(ExprPtr& value, Steps& out) {
    if (value == nullptr) return;
    switch (value->m_kind) {
        case ExprKind::IntLit:
        case ExprKind::FloatLit:
        case ExprKind::BoolLit:
        case ExprKind::StrLit:
        case ExprKind::NullLit:
        case ExprKind::FuncRef:
        case ExprKind::SizeOf: return;
        case ExprKind::Local:
            if (m_settled.contains(value->m_local) || !m_fn->m_locals[value->m_local].m_mutable) return;
            break;
        case ExprKind::AddrOf: hold_place(value->m_operands[0], out); return;
        case ExprKind::StructLit:
        case ExprKind::EnumLit:
            if (value->m_operands.empty()) return;
            break;
        case ExprKind::Convert:
        case ExprKind::Cast:
            if (value->m_operands[0]->m_kind == ExprKind::AddrOf) { hold_value(value->m_operands[0], out); return; }
            break;
        default: break;
    }
    if (const TypeKind kind = ty(value->m_type).m_kind; kind == TypeKind::Void || kind == TypeKind::Never) return;
    hold_temporaries(value, out);
    hold_in_local(value, out);
}

void Lowerer::hold_place(ExprPtr& place, Steps& out) {
    switch (place->m_kind) {
        case ExprKind::Local:
        case ExprKind::Global: return;
        case ExprKind::Field:
        case ExprKind::Unwrap: hold_place(place->m_operands[0], out); return;
        case ExprKind::Deref: hold_value(place->m_operands[0], out); return;
        case ExprKind::Index:
            hold_value(place->m_operands[0], out);
            hold_value(place->m_operands[1], out);
            return;
        default:   // a temporary: it lives in a local from here on
            hold_temporaries(place, out);
            hold_in_local(place, out);
    }
}

bool Lowerer::borrows_temporary(const Expr& value) {
    if (value.m_kind == ExprKind::Lambda) return false;
    if (value.m_kind == ExprKind::AddrOf) {
        const Expr* place = value.m_operands[0].get();
        while (place->m_kind == ExprKind::Field || place->m_kind == ExprKind::Unwrap) place = place->m_operands[0].get();
        const bool stays = place->m_kind == ExprKind::Local || place->m_kind == ExprKind::Global || place->m_kind == ExprKind::Deref || place->m_kind == ExprKind::Index;
        if (!stays && m_drops.kind_of(place->m_type) != DropKind::None) return true;
    }
    return std::ranges::any_of(value.m_operands, [this](const ExprPtr& operand) { return borrows_temporary(*operand); });
}

void Lowerer::hold_temporaries(ExprPtr& value, Steps& out) {
    if (value->m_kind == ExprKind::Select) return;   // only one side runs: nothing of it may run earlier
    const TypeKind kind = ty(value->m_type).m_kind;
    if (kind == TypeKind::Int || kind == TypeKind::Float || kind == TypeKind::Bool) return;   // the result cannot refer to a temporary
    size_t end = value->m_operands.size();
    while (end > 0 && !borrows_temporary(*value->m_operands[end - 1])) --end;
    for (size_t i = 0; i < end; ++i) hold_value(value->m_operands[i], out);   // the ones before it too: they run first
}

ExprPtr Lowerer::lower_pointer_intrinsic(const IntrinsicCallExpr* intrinsic) {
    const std::string name = name_of(intrinsic->m_name);
    const bool write = name == "ptr_write";
    if (!write && name != "ptr_read" && name != "drop_in_place") return nullptr;
    const size_t expected = write ? 2 : 1;
    if (intrinsic->m_args.size() != expected) fail("L0015", "'@" + name + "' takes " + std::to_string(expected) + " argument(s)", intrinsic->m_span);
    std::vector<Steps> steps(2);   // the value, then the pointer: the order of an assignment
    ExprPtr pointer = lower_operand(intrinsic->m_args[0], NO_TYPE, steps[1]);
    const TypeKind pointer_kind = ty(pointer->m_type).m_kind;
    if (pointer_kind != TypeKind::Pointer && pointer_kind != TypeKind::Reference) fail("L0016", "'@" + name + "' needs a pointer", intrinsic->m_span);
    const TypeId element = ty(pointer->m_type).m_inner;
    if (name == "drop_in_place") {
        ExprPtr out = node(ExprKind::Call, void_type(), intrinsic->m_span);
        out->m_text = "@drop_in_place";
        out->m_operands.push_back(std::move(pointer));
        run_in_order({}, steps);
        return out;
    }
    ExprPtr place = wrap_one(ExprKind::Deref, element, std::move(pointer));
    place->m_index = 1;   // raw: the value is not dropped / moved by the usual rules
    if (!write) {
        run_in_order({}, steps);
        return place;
    }
    ExprPtr value = coerce(lower_operand(intrinsic->m_args[1], element, steps[0]), element, intrinsic->m_args[1]->m_span);
    run_in_order({&value, &place}, steps);
    ExprPtr out = node(ExprKind::Assign, void_type(), intrinsic->m_span);
    out->m_index = 1;
    out->m_operands.push_back(std::move(place));
    out->m_operands.push_back(std::move(value));
    return out;
}

ExprPtr Lowerer::lower_global(const VarDeclNode* global, SourceSpan span) {
    if (global->m_type == nullptr) fail("L0017", "global '" + name_of(global->m_name) + "' has no declared type", span);
    const TypeId type = lower_type(global->m_type);
    ExprPtr out = node(ExprKind::Global, type, span);
    out->m_name = global_key(global);
    register_global(global, out->m_name, type);
    return out;
}

bool Lowerer::is_literal_text(const ExprNode* node) {
    if (fast_cast<const IntegerLiteralExpr*>(node) != nullptr || fast_cast<const FloatLiteralExpr*>(node) != nullptr ||
        fast_cast<const BooleanLiteralExpr*>(node) != nullptr || fast_cast<const StringLiteralExpr*>(node) != nullptr ||
        fast_cast<const NullLiteralExpr*>(node) != nullptr) {
        return true;
    }
    const auto* unary = fast_cast<const UnaryExpr*>(node);
    return unary != nullptr && unary->m_op == TokenKind::Minus && unary->m_operand != nullptr &&
           (fast_cast<const IntegerLiteralExpr*>(unary->m_operand) != nullptr || fast_cast<const FloatLiteralExpr*>(unary->m_operand) != nullptr);
}

bool Lowerer::set_evaluated_value(GlobalInfo& info, const ConstValue& value, TypeId type) {
    const Type& target = ty(type);
    info.m_value_type = type;
    switch (target.m_kind) {
        case TypeKind::Bool:
            if (value.m_kind != ConstValue::Kind::Bool) return false;
            info.m_value_kind = ExprKind::BoolLit;
            info.m_int = value.m_bool ? 1 : 0;
            break;
        case TypeKind::Int:
            if (value.m_kind != ConstValue::Kind::Int) return false;
            info.m_value_kind = ExprKind::IntLit;
            info.m_int = value.m_int;
            info.m_high = value.wide().m_high;
            break;
        case TypeKind::Float:
            if (value.m_kind == ConstValue::Kind::Bool) return false;
            info.m_value_kind = ExprKind::FloatLit;
            info.m_float = value.m_kind == ConstValue::Kind::Float ? value.m_float : static_cast<double>(value.m_int);
            break;
        default: return false;
    }
    info.m_has_value = true;
    return true;
}

bool Lowerer::is_constant_table(const Expr& value) const {
    switch (value.m_kind) {
        case ExprKind::IntLit:
        case ExprKind::FloatLit:
        case ExprKind::BoolLit:
        case ExprKind::StrLit:
        case ExprKind::NullLit: return true;
        case ExprKind::Unary:   // `-3`, `-1.5`
            return value.m_op == TokenKind::Minus && (value.m_operands[0]->m_kind == ExprKind::IntLit || value.m_operands[0]->m_kind == ExprKind::FloatLit) &&
                   value.m_operands[0]->m_type == value.m_type;
        case ExprKind::StructLit: {
            const TypeKind kind = ty(value.m_type).m_kind;
            if (kind != TypeKind::Array && kind != TypeKind::Tuple) return false;
            return std::ranges::all_of(value.m_operands, [&](const ExprPtr& element) { return is_constant_table(*element); });
        }
        default: return false;
    }
}

void Lowerer::register_global(const VarDeclNode* global, SymbolID key, TypeId type) {
    if (m_module.find_global(key) != nullptr) return;
    GlobalInfo info;
    info.m_name = key;
    info.m_decl = global;
    info.m_type = type;
    info.m_constant = global->m_kind != BindingKind::Mutable;
    const TypeKind shape = type != NO_TYPE ? ty(type).m_kind : TypeKind::Void;
    if (global->m_initializer != nullptr && (shape == TypeKind::Array || shape == TypeKind::Tuple)) {
        // a table (`const ROUND: [u32; 64] = { ... };`): program data when every element is a literal, else computed before `main`
        try {
            ExprPtr value = lower_expr(global->m_initializer, type);
            if (is_constant_table(*value)) info.m_table = std::shared_ptr<const Expr>(std::move(value));
            else info.m_runtime_init = true;
        } catch (const NotLowerable&) {
            info.m_runtime_init = true;   // said again, with its reason, where `__init_globals` lowers it
        }
    } else if (global->m_initializer != nullptr && !is_literal_text(global->m_initializer)) {
        // A `constx` has its value from the compile-time evaluator (`constx LIMIT: i32 = SIZE * 2;`): that is what is stored.
        const auto evaluated = global->m_kind == BindingKind::Constx ? m_pass0->definitions().find(key) : m_pass0->definitions().end();
        if (evaluated == m_pass0->definitions().end() || !set_evaluated_value(info, evaluated->second, type)) {
            info.m_runtime_init = true;   // folded when it can be, else computed before `main` (lower_global_initializers)
        }
    } else if (global->m_initializer != nullptr) {
        try {
            ExprPtr value = lower_expr(global->m_initializer, type);
            bool negate = false;
            if (value->m_kind == ExprKind::Unary && value->m_op == TokenKind::Minus && value->m_operands[0]->m_kind != ExprKind::Unary) {
                negate = true;
                value = std::move(value->m_operands[0]);
            }
            switch (value->m_kind) {
                case ExprKind::IntLit:
                case ExprKind::FloatLit:
                case ExprKind::BoolLit:
                case ExprKind::StrLit:
                case ExprKind::NullLit:
                    if (negate && (value->m_kind == ExprKind::BoolLit || value->m_kind == ExprKind::StrLit || value->m_kind == ExprKind::NullLit)) {
                        info.m_runtime_init = true;
                        break;
                    }
                    info.m_has_value = true;
                    info.m_value_kind = value->m_kind;
                    info.m_value_type = value->m_type;
                    // Negate through unsigned so the smallest i64 wraps to itself instead of overflowing.
                    info.m_int = negate ? static_cast<int64_t>(0ULL - static_cast<uint64_t>(value->m_int)) : value->m_int;
                    if (ty(value->m_type).m_kind == TypeKind::Int && ty(value->m_type).m_bits > 64) {   // 128 bits: negate both words
                        const Wide128 whole = Wide128::words(value->m_high, static_cast<uint64_t>(value->m_int));
                        const Wide128 result = negate ? -whole : whole;
                        info.m_int = static_cast<int64_t>(result.m_low);
                        info.m_high = result.m_high;
                    }
                    info.m_float = negate ? -value->m_float : value->m_float;
                    info.m_text = value->m_text;
                    break;
                default: info.m_runtime_init = true; break;
            }
        } catch (const NotLowerable& problem) {
            info.m_problem = problem.m_reason;
        }
    }
    m_module.m_globals.push_back(std::move(info));
}

ExprPtr Lowerer::lower_identifier(const IdentifierExpr* id) {
    if (const auto local = find_local(id->m_identifier)) {
        ExprPtr out = node(ExprKind::Local, m_fn->m_locals[*local].m_type, id->m_span);
        out->m_local = *local;
        return out;
    }
    if (const VarDeclNode* global = m_pass0->find_global_from(current_namespace(), id->m_identifier)) {
        return lower_global(global, id->m_span);
    }
    if (const FunctionDeclNode* function = m_pass0->find_function_from(current_namespace(), id->m_identifier)) return lower_function_value(function, id->m_span);
    // a module parameter (`#params LEVEL = 1;`, or set by an import or `-D`) used as a value: its number, as a literal is typed
    if (const auto parameter = m_pass0->definitions().find(id->m_identifier); parameter != m_pass0->definitions().end()) {
        const ConstValue& value = parameter->second;
        if (value.m_kind == ConstValue::Kind::Bool) {
            ExprPtr out = node(ExprKind::BoolLit, prim("bool"), id->m_span);
            out->m_int = value.m_bool ? 1 : 0;
            return out;
        }
        if (value.m_kind == ConstValue::Kind::Int && !value.m_wide) {
            ExprPtr out = node(ExprKind::IntLit, prim(value.fits(32, true) ? "i32" : "i64"), id->m_span);
            out->m_int = value.m_int;
            return out;
        }
    }
    fail("L0018", "unresolved name '" + name_of(id->m_identifier) + "'", id->m_span);
}

TypeId Lowerer::function_type_of(const FunctionDeclNode* decl) {
    Type type;
    type.m_kind = TypeKind::Function;
    const SignatureScope signature(*this, decl);
    for (const ParameterDecl& param : decl->m_params) type.m_params.push_back(lower_type(param.m_type));
    type.m_inner = lower_type(decl->m_return_type);
    return intern(std::move(type));
}

ExprPtr Lowerer::lower_static_function_value(const PathExpr* path) {
    // `Type::make` / `Holder<T>::run` as a value: a static function of a class, of one instance when the class is generic (a
    // function value made in generic code is how a runtime keeps tasks of many future types in one queue)
    if (path->m_segments.size() != 2) return nullptr;
    const ClassDeclNode* cls = m_pass0->find_class(path->m_segments[0]);
    const FunctionDeclNode* declaration = cls != nullptr ? m_pass0->find_method(cls, path->m_segments[1]) : nullptr;
    if (declaration == nullptr || declaration->m_receiver.m_kind != ReceiverKind::None || declaration->m_is_ctor || declaration->m_is_dtor ||
        !declaration->m_type_params.empty()) {
        return nullptr;
    }
    const FunctionDeclNode* callee = find_definition(declaration);
    if (callee == nullptr) callee = declaration;
    Bindings bindings;
    std::string display;
    if (!cls->m_type_params.empty()) {
        const std::vector<TypeId> args = lower_type_arguments(cls, cls->m_type_params, path->m_generic_args, name_of(cls->m_name), path->m_span);
        for (size_t k = 0; k < args.size(); ++k) bindings[cls->m_type_params[k].m_name] = args[k];
        const TypeId self = instance_of(cls, args);
        display = m_module.m_types.text(self) + "::" + name_of(declaration->m_name);
        request_instance(callee, cls, bindings, self, display, path->m_span);
    } else {
        display = canonical_name(callee, cls);
    }
    TypeId type = NO_TYPE;
    {
        const ContextScope context(*this, callee);
        const SubstScope scope(*this, bindings);
        type = function_type_of(callee);
    }
    ExprPtr out = node(ExprKind::FuncRef, type, path->m_span);
    out->m_callee = callee;
    out->m_text = display;
    out->m_name = callee->m_name;
    return out;
}

ExprPtr Lowerer::lower_function_value(const FunctionDeclNode* declaration, SourceSpan span) {
    const std::string shown = name_of(declaration->m_name);
    if (!declaration->m_type_params.empty()) fail("L0019", "generic function '" + shown + "' used as a value (a call instantiates it; a value needs one function)", span);
    if (declaration->m_receiver.m_kind != ReceiverKind::None || declaration->m_owner != INVALID_SYMBOL_ID) fail("L0019", "method '" + shown + "' used as a value", span);
    const FunctionDeclNode* callee = declaration;
    if (!declaration->m_has_body) {
        if (const FunctionDeclNode* definition = find_definition(declaration)) callee = definition;
    }
    TypeId type = NO_TYPE;
    {
        const ContextScope context(*this, callee);   // its types are spelled in its own module
        type = function_type_of(callee);
    }
    ExprPtr out = node(ExprKind::FuncRef, type, span);
    out->m_callee = callee;
    out->m_text = canonical_name(callee, nullptr);
    out->m_name = callee->m_name;
    return out;
}

ExprPtr Lowerer::lower_lambda(const LambdaExpr* lambda) {
    LambdaTarget target = std::exchange(m_lambda_target, LambdaTarget{});
    const FunctionDeclNode* decl = lambda->m_function;
    if (decl == nullptr) fail("L0020", "a lambda without a body", lambda->m_span);
    if (decl->m_is_async) fail("L0020", "async lambdas", lambda->m_span);
    if (m_isolated) fail("L0020", "a lambda in a parameter default", lambda->m_span);
    PendingLambda pending;
    pending.m_lambda = lambda;
    pending.m_name = m_fn->m_name + ".lambda." + std::to_string(m_lambda_count++);
    pending.m_outer = m_fn->m_decl;
    pending.m_subst = m_subst;
    pending.m_checker = m_checker;
    pending.m_pass0 = m_pass0;
    TypeId type = NO_TYPE;
    if (!has_inferred_types(decl)) {
        type = function_type_of(decl);
    } else {
        // `(x) => x + 1`: each type left out is the placeholder `<infer N>` (is_inferred_type), bound here to what the place the
        // lambda is written expects, for its signature and its body (pending.m_subst). One way: the body never picks a type.
        if (target.m_lambda == lambda && target.m_expected != NO_TYPE) {
            TypeId expected = target.m_expected;
            if (ty(expected).m_kind == TypeKind::Optional) expected = ty(expected).m_inner;   // `f: fn(i32)?`
            if (ty(expected).m_kind == TypeKind::Function) {
                target.m_params = ty(expected).m_params;
                target.m_result = ty(expected).m_inner;
            }
        } else if (target.m_lambda != lambda) {
            target.m_params.clear();
            target.m_result = NO_TYPE;
        }
        for (size_t i = 0; i < decl->m_params.size(); ++i) {
            const ParameterDecl& param = decl->m_params[i];
            const std::string shown = name_of(param.m_name);
            TypeId param_type = NO_TYPE;
            if (is_inferred_type(param.m_type)) {
                if (i >= target.m_params.size() || target.m_params[i] == NO_TYPE) {
                    fail("L0020", "cannot infer the type of lambda parameter '" + shown + "': write it, e.g. '(" + shown + (shown.starts_with('*') ? ": &const i32)'" : ": i32)'"),
                         param.m_span);
                }
                param_type = target.m_params[i];
                pending.m_subst.insert_or_assign(param.m_type->m_path.front(), param_type);
            }
            if (!shown.starts_with('*')) continue;
            // `(*x)`: `x` is a copy of the value the reference points to
            if (param_type == NO_TYPE) {
                const SubstScope scope(*this, pending.m_subst);
                const SignatureScope signature(*this, decl);
                param_type = lower_type(param.m_type);
            }
            const Type& reference = ty(param_type);
            if (reference.m_kind != TypeKind::Reference && reference.m_kind != TypeKind::Pointer) {
                fail("L0020", "'(" + shown + ")' reads the value a reference points to, but this parameter is '" + m_module.m_types.text(param_type) + "': write '(" +
                                  shown.substr(1) + ")'", param.m_span);
            }
            if (const TypeId value = reference.m_inner; m_drops.kind_of(value) != DropKind::None) {
                fail("L0020", "'(" + shown + ")' copies the value, and a '" + m_module.m_types.text(value) + "' has one owner: write '(" + shown.substr(1) + ")' and use '(" +
                                  shown + ")' in the body", param.m_span);
            }
        }
        if (is_inferred_type(decl->m_return_type)) {
            // the result the place expects; else, for `(x) => expr`, the type of `expr`; else nothing (`void`)
            TypeId result = target.m_result;
            if (result == NO_TYPE) {
                result = void_type();
                if (const ReturnStmt* ret = lambda_result_statement(decl)) {
                    // `expr` lowered once to see its type, with the parameters as locals here, and all it added rolled back (as
                    // `@type_of` does); captured variables are the enclosing function's own here
                    const SubstScope scope(*this, pending.m_subst);
                    const size_t locals = m_fn->m_locals.size();
                    const size_t pending_count = m_pending.size();
                    const size_t lambdas = m_lambda_count;
                    const auto scopes = m_scopes;
                    const auto restore = [&] {
                        m_fn->m_locals.resize(locals);
                        m_pending.resize(pending_count);
                        m_lambda_count = lambdas;
                        m_scopes = scopes;
                    };
                    {
                        const OnExit undo{restore};   // also when lowering fails
                        push_scope();
                        for (const ParameterDecl& param : decl->m_params) {
                            TypeId param_type = NO_TYPE;
                            {
                                const SignatureScope signature(*this, decl);
                                param_type = lower_type(param.m_type);
                            }
                            declare(param.m_name, param_type, true, false);
                        }
                        if (decl->m_body.size() > 1) {   // the reads of `(*x)` parameters
                            const std::vector<StmtNode*> reads(decl->m_body.begin(), decl->m_body.end() - 1);
                            std::vector<Stmt> scratch;
                            lower_statements(reads, scratch);
                        }
                        result = lower_expr(ret->m_value, NO_TYPE)->m_type;
                    }
                }
            }
            pending.m_subst.insert_or_assign(decl->m_return_type->m_path.front(), result);
            if (ty(result).m_kind == TypeKind::Void && lambda_result_statement(decl) != nullptr) pending.m_lambda = without_result(lambda);
        }
        const SubstScope scope(*this, pending.m_subst);
        type = function_type_of(decl);
    }
    ExprPtr out = node(ExprKind::Lambda, type, lambda->m_span);
    out->m_text = pending.m_name;
    for (const CaptureName& capture : lambda->m_captures) {
        const auto local = find_local(capture.m_name);
        if (!local) continue;   // a module-level variable: the lambda reaches it by name, nothing is captured
        ExprPtr variable = node(ExprKind::Local, m_fn->m_locals[*local].m_type, capture.m_span);
        variable->m_local = *local;
        out->m_operands.push_back(std::move(variable));
        pending.m_captures.push_back({capture.m_name, m_fn->m_locals[*local].m_type, m_fn->m_locals[*local].m_mutable});
    }
    m_pending.push_back(std::move(pending));
    return out;
}

ExprPtr Lowerer::lower_value_call(const CallExpr* call, const ResolvedCall* resolved) {
    std::vector<Steps> steps(call->m_args.size() + 1 + (resolved != nullptr ? resolved->m_slots.size() : 0));
    ExprPtr callee = lower_operand(call->m_callee, NO_TYPE, steps[0]);
    if (ty(callee->m_type).m_kind == TypeKind::Optional) {   // a nullable function pointer the checker narrowed (`if f != null { f(x); }`)
        const TypeId inner = ty(callee->m_type).m_inner;
        callee = wrap_one(ExprKind::Unwrap, inner, std::move(callee));
    }
    if (ty(callee->m_type).m_kind != TypeKind::Function) {
        fail("L0021", "call that is not bound to a function (built-ins and calls into unseen modules are not lowerable yet)", call->m_span);
    }
    const std::vector<TypeId> params = ty(callee->m_type).m_params;   // copied: lowering the arguments may intern more types
    const TypeId result = ty(callee->m_type).m_inner;
    ExprPtr out = node(ExprKind::CallValue, result, call->m_span);
    out->m_operands.push_back(std::move(callee));
    if (resolved != nullptr) {
        // The variable holds a lambda it was initialized with: its parameter names, labels and defaults apply.
        if (resolved->m_slots.size() != params.size()) fail("L0021", "call of a function value with the wrong number of arguments", call->m_span);
        for (size_t i = 0; i < params.size(); ++i) {
            const ResolvedArgument& slot = resolved->m_slots[i];
            const bool saved_isolated = m_isolated;
            m_isolated = slot.m_is_default;
            ExprPtr value = lower_operand(slot.m_value, params[i], steps[i + 1]);
            m_isolated = saved_isolated;
            out->m_operands.push_back(coerce(std::move(value), params[i], slot.m_value != nullptr ? slot.m_value->m_span : call->m_span));
        }
    } else {
        if (call->m_args.size() != params.size()) fail("L0021", "call of a function value with the wrong number of arguments", call->m_span);
        for (size_t i = 0; i < params.size(); ++i) {
            if (call->m_args[i].m_label != INVALID_SYMBOL_ID) fail("L0021", "a labelled argument in a call of a function value", call->m_args[i].m_span);
            ExprPtr value = lower_operand(call->m_args[i].m_expr, params[i], steps[i + 1]);
            out->m_operands.push_back(coerce(std::move(value), params[i], call->m_args[i].m_span));
        }
    }
    run_in_order(operand_list(*out), steps);
    return out;
}

ExprPtr Lowerer::lower_unary(const UnaryExpr* unary, TypeId expected) {
    switch (unary->m_op) {
        case TokenKind::KwAwait: return lower_await(unary);
        case TokenKind::Minus: {
            ExprPtr operand = lower_expr(unary->m_operand, expected);
            const TypeId type = operand->m_type;
            ExprPtr out = wrap_one(ExprKind::Unary, type, std::move(operand));
            out->m_op = TokenKind::Minus;
            out->m_span = unary->m_span;
            return out;
        }
        case TokenKind::Bang: {
            ExprPtr operand = lower_expr(unary->m_operand, NO_TYPE);
            if (ty(operand->m_type).m_kind == TypeKind::Reference && ty(ty(operand->m_type).m_inner).m_kind == TypeKind::Optional) {
                const TypeId inner = ty(operand->m_type).m_inner;   // `!opt` with `opt: &(T?)`: the optional it names
                operand = wrap_one(ExprKind::Deref, inner, std::move(operand));
            }
            if (ty(operand->m_type).m_kind == TypeKind::Optional) {
                // `!a` on an optional: true when it is empty.
                ExprPtr null = node(ExprKind::NullLit, operand->m_type, unary->m_span);
                ExprPtr test = node(ExprKind::Binary, bool_type(), unary->m_span);
                test->m_op = TokenKind::EqualEqual;
                test->m_operands.push_back(std::move(operand));
                test->m_operands.push_back(std::move(null));
                return test;
            }
            const TypeId type = operand->m_type;
            if (ty(type).m_kind == TypeKind::Int) fail("L0022", "'!' on '" + m_module.m_types.text(type) + "' (it needs a bool; '~' flips the bits of an integer)", unary->m_span);
            ExprPtr out = wrap_one(ExprKind::Unary, type, std::move(operand));
            out->m_op = TokenKind::Bang;
            out->m_span = unary->m_span;
            return out;
        }
        case TokenKind::Tilde: {
            // `x & ~7`: the literal takes the type of the place, so the mask is as wide as `x`.
            ExprPtr operand = lower_expr(unary->m_operand, is_untyped(unary->m_operand) ? expected : NO_TYPE);
            const TypeId type = operand->m_type;
            const bool lanes = ty(type).m_kind == TypeKind::Array && ty(type).m_simd && ty(ty(type).m_inner).m_kind != TypeKind::Float;
            if (ty(type).m_kind != TypeKind::Int && !lanes) fail("L0022", "'~' on '" + m_module.m_types.text(type) + "' (it flips the bits of an integer)", unary->m_span);
            ExprPtr out = wrap_one(ExprKind::Unary, type, std::move(operand));
            out->m_op = TokenKind::Tilde;
            out->m_span = unary->m_span;
            return out;
        }
        case TokenKind::Ampersand: {
            // `&4` where a `&const i64` is wanted: the literal is an `i64`
            const TypeKind wanted = expected == NO_TYPE ? TypeKind::Void : ty(expected).m_kind;
            const bool adapts = is_untyped(unary->m_operand) && (wanted == TypeKind::Reference || wanted == TypeKind::Pointer);
            ExprPtr operand = lower_expr(unary->m_operand, adapts ? ty(expected).m_inner : NO_TYPE);
            // `&r` of a reference `r: &T` is the address of what it refers to (a `&T`, as in C++), not of the variable holding the
            // reference: code reads the same whether a variable is `T` or `&T`, and `@reinterpret_cast<*u8>(&r)` reaches the object.
            if (ty(operand->m_type).m_kind == TypeKind::Reference) {
                operand->m_span = unary->m_span;
                return operand;
            }
            const TypeId ref_type = view(TypeKind::Reference, false, operand->m_type);
            ExprPtr out = wrap_one(ExprKind::AddrOf, ref_type, std::move(operand));
            out->m_span = unary->m_span;
            return out;
        }
        case TokenKind::Star: {
            // `*it` of a class is `*it.operator*()`: the prefix operator returns a reference to the current element, which is the place
            const auto through_operator = [&](ExprPtr reference) {
                const Type& reference_type = ty(reference->m_type);
                if (reference_type.m_kind != TypeKind::Reference && reference_type.m_kind != TypeKind::Pointer) {
                    fail("L0022", "the prefix 'operator*' of a class must return a reference (&T), not '" + m_module.m_types.text(reference->m_type) + "'", unary->m_span);
                }
                ExprPtr out = wrap_one(ExprKind::Deref, reference_type.m_inner, std::move(reference));
                out->m_span = unary->m_span;
                return out;
            };
            if (const CallExpr* overloaded = m_checker->find_operator_call(unary)) return through_operator(lower_call(overloaded));
            ExprPtr operand = lower_expr(unary->m_operand, NO_TYPE);
            if (ty(operand->m_type).m_kind == TypeKind::Optional) {
                const TypeId inner = ty(operand->m_type).m_inner;
                operand = wrap_one(ExprKind::Unwrap, inner, std::move(operand));
            }
            if (ty(operand->m_type).m_kind == TypeKind::Named) {
                // in generic code the checker did not know the class: the call is made here, on the operand already lowered
                const SymbolID name = StringInterner::get().intern("prefix operator*");
                if (bound_function(operand->m_type, name) == nullptr) {
                    fail("L0022", "'" + m_module.m_types.text(operand->m_type) + "' has no prefix 'operator*' (fn operator*(this &self) -> &T), so '*' cannot dereference it", unary->m_span);
                }
                auto holder = std::make_unique<IntrinsicCallExpr>();
                holder->m_name = StringInterner::get().intern("<value>");
                holder->m_span = unary->m_operand->m_span;
                m_prelowered[holder.get()] = std::move(operand);
                auto callee = std::make_unique<MemberExpr>(holder.get(), name);
                callee->m_span = unary->m_span;
                auto call = std::make_unique<CallExpr>();
                call->m_callee = callee.get();
                call->m_span = unary->m_span;
                const CallExpr* made = call.get();
                m_synthetic.push_back(std::move(holder));
                m_synthetic.push_back(std::move(callee));
                m_synthetic.push_back(std::move(call));
                return through_operator(lower_call(made));
            }
            const Type& type = ty(operand->m_type);
            if (type.m_kind != TypeKind::Pointer && type.m_kind != TypeKind::Reference) {
                fail("L0022", "cannot dereference a value of type '" + m_module.m_types.text(operand->m_type) + "'", unary->m_span);
            }
            const TypeId deref_type = type.m_inner;
            ExprPtr out = wrap_one(ExprKind::Deref, deref_type, std::move(operand));
            out->m_span = unary->m_span;
            return out;
        }
        case TokenKind::PlusPlus:
        case TokenKind::MinusMinus: return lower_step(unary);
        default: fail("L0022", "unsupported unary operator", unary->m_span);
    }
}

ExprPtr Lowerer::late_operator(const ExprNode* lhs_node, ExprNode* rhs, const std::string& operator_name, SourceSpan span) {
    // `it + 3`, `it += 1` where `it` is a variable whose class the checker could not name (`var it = v.begin() + 1;`): the class's
    // operator, found now that the type is known. Only for a variable, or what one points to (`*m * 3` with `m: &const T`):
    // lowering it twice has no effect.
    const auto* deref = fast_cast<const UnaryExpr*>(lhs_node);
    const bool place = fast_cast<const IdentifierExpr*>(lhs_node) != nullptr ||
                       (deref != nullptr && deref->m_op == TokenKind::Star && fast_cast<const IdentifierExpr*>(deref->m_operand) != nullptr);
    if (!place) return nullptr;
    if (fast_cast<const NullLiteralExpr*>(rhs) != nullptr) return nullptr;   // `s != null`: whether the optional holds a value
    ExprPtr lhs = lower_expr(lhs_node, NO_TYPE);
    if (ty(lhs->m_type).m_kind == TypeKind::Pointer) return nullptr;   // `p[i]` of a pointer indexes memory; `p + n` moves it
    const TypeId type = value_type(lhs->m_type);
    if (ty(type).m_kind != TypeKind::Named) return nullptr;
    const SymbolID name = StringInterner::get().intern(operator_name);
    const FunctionDeclNode* method = nullptr;
    if (const std::optional<ClassView> holder = lookup_class(type); holder.has_value()) {
        // `money * 3` and `money * other` of an overloaded operator: the operand's type here chooses
        if (const std::vector<FunctionDeclNode*> set = m_pass0->method_overloads(holder->m_decl, name); !set.empty()) {
            CallExpr trial;
            CallArg operand;
            operand.m_expr = rhs;
            operand.m_span = rhs->m_span;
            trial.m_args.push_back(operand);
            trial.m_span = span;
            method = choose_late(set, &trial, &*holder);
        }
    }
    if (method == nullptr) method = bound_function(type, name);
    if (method == nullptr || method->m_receiver.m_kind == ReceiverKind::None || method->m_params.size() != 1) return nullptr;
    ExprNode* argument = rhs;
    const auto* given = fast_cast<const UnaryExpr*>(rhs);
    if (method->m_params[0].m_type != nullptr && method->m_params[0].m_type->m_kind == TypeNodeKind::Reference && (given == nullptr || given->m_op != TokenKind::Ampersand)) {
        auto reference = std::make_unique<UnaryExpr>(TokenKind::Ampersand, rhs);   // a `&const T` parameter takes the operand by reference
        reference->m_span = rhs->m_span;
        argument = reference.get();
        m_synthetic.push_back(std::move(reference));
    }
    auto holder = std::make_unique<IntrinsicCallExpr>();
    holder->m_name = StringInterner::get().intern("<value>");
    holder->m_span = lhs_node->m_span;
    m_prelowered[holder.get()] = std::move(lhs);
    auto callee = std::make_unique<MemberExpr>(holder.get(), name);
    callee->m_span = span;
    auto call = std::make_unique<CallExpr>();
    call->m_callee = callee.get();
    CallArg arg;
    arg.m_expr = argument;
    arg.m_span = rhs->m_span;
    call->m_args.push_back(arg);
    call->m_span = span;
    const CallExpr* made = call.get();
    m_synthetic.push_back(std::move(holder));
    m_synthetic.push_back(std::move(callee));
    m_synthetic.push_back(std::move(call));
    return lower_call(made);
}

ExprPtr Lowerer::lower_step(const UnaryExpr* unary) {
    // `++it` / `it++` of a class: its `operator++` (a statement: the result is not a value)
    if (const CallExpr* overloaded = m_checker->find_operator_call(unary)) return lower_call(overloaded);
    const std::string op = unary->m_op == TokenKind::PlusPlus ? "++" : "--";
    ExprPtr operand = lower_expr(unary->m_operand, NO_TYPE);
    if (ty(operand->m_type).m_kind == TypeKind::Named) {
        // in generic code the checker did not know the class
        const SymbolID name = StringInterner::get().intern("operator" + op);
        if (bound_function(operand->m_type, name) == nullptr) fail("L0023", "'" + m_module.m_types.text(operand->m_type) + "' has no 'operator" + op + "', so '" + op + "' cannot step it", unary->m_span);
        auto holder = std::make_unique<IntrinsicCallExpr>();
        holder->m_name = StringInterner::get().intern("<value>");
        holder->m_span = unary->m_operand->m_span;
        m_prelowered[holder.get()] = std::move(operand);
        auto callee = std::make_unique<MemberExpr>(holder.get(), name);
        callee->m_span = unary->m_span;
        auto call = std::make_unique<CallExpr>();
        call->m_callee = callee.get();
        call->m_span = unary->m_span;
        const CallExpr* made = call.get();
        m_synthetic.push_back(std::move(holder));
        m_synthetic.push_back(std::move(callee));
        m_synthetic.push_back(std::move(call));
        return lower_call(made);
    }
    const TypeKind kind = ty(operand->m_type).m_kind;
    if (kind != TypeKind::Int && kind != TypeKind::Float) {
        fail("L0023", "'" + op + "' steps an integer or a float, not '" + m_module.m_types.text(operand->m_type) + "'", unary->m_span);
    }
    const TypeId type = operand->m_type;
    // `x += 1` (the place has no effects: it is read and written more than once)
    auto one = std::make_unique<IntegerLiteralExpr>(int64_t{1});
    one->m_span = unary->m_span;
    auto& step = m_compound_nodes.emplace_back(std::make_unique<BinaryExpr>(unary->m_op == TokenKind::PlusPlus ? TokenKind::PlusEqual : TokenKind::MinusEqual,
                                                                            unary->m_operand, one.get()));
    step->m_span = unary->m_span;
    m_synthetic.push_back(std::move(one));
    if (!is_pure_place(unary->m_operand)) {
        fail("L0023", "'" + op + "' on a place that calls a function or has another effect; put the place in a variable first", unary->m_operand->m_span);
    }
    if (m_prelude == nullptr) return lower_compound_assignment(step.get());   // a statement (`i++;`, the step of a `for`): no value is needed
    // as a value: `++x` is x after the step, `x++` the value x had before it
    LocalId before = NO_LOCAL;
    if (unary->m_postfix) {
        before = declare(StringInterner::get().intern("__step" + std::to_string(m_try_count++)), type, false, false);
        m_settled.insert(before);
        Stmt let = make_stmt(StmtKind::Let, unary->m_span);
        let.m_local = before;
        let.m_expr = lower_expr(unary->m_operand, NO_TYPE);
        m_prelude->push_back(std::move(let));
    }
    Stmt change = make_stmt(StmtKind::Expr, unary->m_span);
    change.m_expr = lower_compound_assignment(step.get());
    m_prelude->push_back(std::move(change));
    return unary->m_postfix ? local_read(before, unary->m_span) : lower_expr(unary->m_operand, NO_TYPE);
}

ExprPtr Lowerer::splat(ExprPtr scalar, TypeId vector, SourceSpan span) {
    const TypeId lane = ty(vector).m_inner;
    if (scalar->m_type != lane) {
        ExprPtr cast = node(ExprKind::Cast, lane, span);
        cast->m_cast = CastKind::Unchecked;
        cast->m_operands.push_back(std::move(scalar));
        scalar = std::move(cast);
    }
    ExprPtr out = node(ExprKind::Cast, vector, span);
    out->m_cast = CastKind::Unchecked;
    out->m_operands.push_back(std::move(scalar));
    return out;
}

ExprPtr Lowerer::lower_lanes(const BinaryExpr* binary, ExprPtr lhs, std::vector<Steps>& steps) {
    const SourceSpan span = binary->m_span;
    const TypeId type = lhs->m_type;
    const TypeId lane = ty(type).m_inner;
    const TypeKind kind = ty(lane).m_kind;
    const TokenKind op = binary->m_op;
    const std::string spelled(token_kind_to_str(op));
    const bool shift = is_shift(op);
    const bool bitwise = op == TokenKind::Ampersand || op == TokenKind::Pipe || op == TokenKind::Caret;
    const bool additive = op == TokenKind::Plus || op == TokenKind::Minus || op == TokenKind::Star;
    const bool allowed = kind == TypeKind::Bool ? bitwise : kind == TypeKind::Float ? additive || op == TokenKind::Slash : additive || bitwise || shift;
    if (!allowed) fail("L0024", "'" + spelled + "' on '" + m_module.m_types.text(type) + "' (not an operator of its lanes)", span);
    ExprPtr rhs = lower_operand(binary->m_rhs, is_untyped(binary->m_rhs) ? lane : NO_TYPE, steps[1]);
    if (rhs->m_type != type) {
        // a single number on the right is used for every lane; a shift amount may be of any integer type
        const bool fits = shift ? ty(rhs->m_type).m_kind == TypeKind::Int : rhs->m_type == lane;
        if (!fits) fail("L0024", "'" + spelled + "' of '" + m_module.m_types.text(type) + "' and '" + m_module.m_types.text(rhs->m_type) + "'", span);
        rhs = splat(std::move(rhs), type, binary->m_rhs->m_span);
    }
    run_in_order({&lhs, &rhs}, steps);
    ExprPtr out = node(ExprKind::Binary, type, span);
    out->m_op = op;
    out->m_operands.push_back(std::move(lhs));
    out->m_operands.push_back(std::move(rhs));
    return out;
}

ExprPtr Lowerer::lower_binary(const BinaryExpr* binary, TypeId expected) {
    const SourceSpan span = binary->m_span;
    if (const CallExpr* overloaded = m_checker->find_operator_call(binary)) return lower_call(overloaded, expected);   // `a op b` of a class: its `operator`
    if (binary->m_op != TokenKind::Equal && binary->m_op != TokenKind::AmpAmp && binary->m_op != TokenKind::PipePipe) {
        if (ExprPtr late = late_operator(binary->m_lhs, binary->m_rhs, "operator" + std::string(token_kind_to_str(binary->m_op)), span)) return late;
    }
    if (binary->m_op == TokenKind::Equal) return lower_assignment(binary);
    if (is_assignment_token(binary->m_op)) return lower_compound_assignment(binary);
    if (binary->m_op == TokenKind::AmpAmp || binary->m_op == TokenKind::PipePipe) {
        ExprPtr lhs = as_condition(lower_expr(binary->m_lhs, bool_type()), binary->m_lhs->m_span);
        std::vector<Stmt> side;   // what the right side needs first (a `match` on values, `try`): it runs only when the right side does
        std::vector<Stmt>* const outer = m_prelude;
        ExprPtr rhs;
        {
            const PreludeScope right(*this, outer != nullptr ? &side : nullptr);
            rhs = as_condition(lower_expr(binary->m_rhs, bool_type()), binary->m_rhs->m_span);
        }
        if (!side.empty()) {
            // `var c = lhs; if (c) { side; c = rhs; }` for `&&`, `if (!c)` for `||`
            const LocalId held = declare(StringInterner::get().intern("__cond" + std::to_string(m_try_count++)), bool_type(), true, false);
            m_settled.insert(held);
            Stmt let = make_stmt(StmtKind::Let, span);
            let.m_local = held;
            let.m_expr = std::move(lhs);
            outer->push_back(std::move(let));
            Stmt gate = make_stmt(StmtKind::If, span);
            gate.m_expr = local_read(held, span);
            if (binary->m_op == TokenKind::PipePipe) {
                ExprPtr negated = node(ExprKind::Unary, bool_type(), span);
                negated->m_op = TokenKind::Bang;
                negated->m_operands.push_back(std::move(gate.m_expr));
                gate.m_expr = std::move(negated);
            }
            for (Stmt& step : side) gate.m_body.push_back(std::move(step));
            Stmt set = make_stmt(StmtKind::Expr, span);
            set.m_expr = node(ExprKind::Assign, void_type(), span);
            set.m_expr->m_operands.push_back(local_read(held, span));
            set.m_expr->m_operands.push_back(std::move(rhs));
            gate.m_body.push_back(std::move(set));
            outer->push_back(std::move(gate));
            return local_read(held, span);
        }
        ExprPtr out = node(ExprKind::Binary, bool_type(), span);
        out->m_op = binary->m_op;
        out->m_operands.push_back(std::move(lhs));
        out->m_operands.push_back(std::move(rhs));
        return out;
    }
    const bool comparison = is_comparison(binary->m_op);
    if (!comparison && !is_arithmetic(binary->m_op)) fail("L0024", "unsupported binary operator", span);
    std::vector<Steps> steps(2);
    if (is_shift(binary->m_op)) {
        // The amount may be of another integer type than the value that is shifted; the result has the value's type.
        ExprPtr value = lower_operand(binary->m_lhs, expected, steps[0]);
        if (ty(value->m_type).m_kind == TypeKind::Array && ty(value->m_type).m_simd) return lower_lanes(binary, std::move(value), steps);
        if (ty(value->m_type).m_kind != TypeKind::Int) fail("L0024", "a shift of '" + m_module.m_types.text(value->m_type) + "' (only integers can be shifted)", span);
        ExprPtr amount = lower_operand(binary->m_rhs, value->m_type, steps[1]);
        if (ty(amount->m_type).m_kind != TypeKind::Int) fail("L0024", "a shift by '" + m_module.m_types.text(amount->m_type) + "' (the amount must be an integer)", binary->m_rhs->m_span);
        if (amount->m_type != value->m_type) {
            ExprPtr cast = node(ExprKind::Cast, value->m_type, binary->m_rhs->m_span);
            cast->m_cast = CastKind::Unchecked;
            cast->m_operands.push_back(std::move(amount));
            amount = std::move(cast);
        }
        run_in_order({&value, &amount}, steps);
        ExprPtr out = node(ExprKind::Binary, value->m_type, span);
        out->m_op = binary->m_op;
        out->m_operands.push_back(std::move(value));
        out->m_operands.push_back(std::move(amount));
        return out;
    }

    // A literal takes its type from the other operand (or from the context when both are literals).
    const bool lhs_untyped = is_untyped(binary->m_lhs);
    const bool rhs_untyped = is_untyped(binary->m_rhs);
    const TypeId hint = comparison ? NO_TYPE : expected;
    const bool equality = binary->m_op == TokenKind::EqualEqual || binary->m_op == TokenKind::ExclaimEqual;
    // arithmetic or ordering on an optional the checker narrowed (`if x == null { return; } x + 1`): its value. An equality too
    // (`x != 3`), unless it tests for a value (`x == null`) or the checker saw an optional there
    const bool against_null = fast_cast<const NullLiteralExpr*>(binary->m_lhs) != nullptr || fast_cast<const NullLiteralExpr*>(binary->m_rhs) != nullptr;
    const auto narrowed = [&](ExprPtr operand, const ExprNode* written) {
        if (ty(operand->m_type).m_kind != TypeKind::Optional) return operand;
        if (equality) {
            const StaticType* seen = m_checker->type_of(written);
            if (against_null || seen == nullptr || !seen->known() || seen->is_optional()) return operand;
        }
        const TypeId inner = ty(operand->m_type).m_inner;
        return wrap_one(ExprKind::Unwrap, inner, std::move(operand));
    };
    ExprPtr lhs;
    ExprPtr rhs;
    if (lhs_untyped && !rhs_untyped) {
        rhs = narrowed(lower_operand(binary->m_rhs, NO_TYPE, steps[1]), binary->m_rhs);
        lhs = lower_operand(binary->m_lhs, rhs->m_type, steps[0]);
    } else {
        lhs = narrowed(lower_operand(binary->m_lhs, lhs_untyped ? hint : NO_TYPE, steps[0]), binary->m_lhs);
        if (ty(lhs->m_type).m_kind == TypeKind::Array && ty(lhs->m_type).m_simd) return lower_lanes(binary, std::move(lhs), steps);
        if (!comparison && ty(lhs->m_type).m_kind == TypeKind::Pointer && (binary->m_op == TokenKind::Plus || binary->m_op == TokenKind::Minus)) {
            return lower_pointer_arithmetic(binary->m_op, std::move(lhs), binary->m_rhs, steps, span);
        }
        rhs = narrowed(lower_operand(binary->m_rhs, lhs->m_type, steps[1]), binary->m_rhs);
    }
    unify(lhs, rhs, equality, span);
    const EnumInfo* enum_info = ty(lhs->m_type).m_kind == TypeKind::Named ? m_module.find_enum(ty(lhs->m_type).m_name) : nullptr;
    if (const EnumInfo* info = enum_info) {
        if (!equality) fail("L0024", "ordering of enum values (not defined)", span);
        if (!info->is_plain()) fail("L0024", "comparing values of enum '" + name_of(info->m_name) + "', whose variants carry payloads (equality is not defined for them)", span);
    }
    run_in_order({&lhs, &rhs}, steps);
    const TypeId type = comparison ? bool_type() : lhs->m_type;
    ExprPtr out = node(ExprKind::Binary, type, span);
    out->m_op = binary->m_op;
    out->m_operands.push_back(std::move(lhs));
    out->m_operands.push_back(std::move(rhs));
    return out;
}

ExprPtr Lowerer::lower_place(const ExprNode* target) {
    if (fast_cast<const IdentifierExpr*>(target) != nullptr || fast_cast<const MemberExpr*>(target) != nullptr ||
        fast_cast<const IndexExpr*>(target) != nullptr || fast_cast<const PathExpr*>(target) != nullptr) {
        return lower_expr(target, NO_TYPE);
    }
    if (const auto* unary = fast_cast<const UnaryExpr*>(target); unary != nullptr && unary->m_op == TokenKind::Star) {
        return lower_expr(target, NO_TYPE);
    }
    fail("L0025", "assignment to something that is not a place", target->m_span);
}

bool Lowerer::writes_through_const(const Expr& place) {
    // `*e.key() = 3` (or `e.key().field = 3`) with `key()` giving `&const K`: the checker may not know the view's type (a loop
    // variable), the lowering does. Only a call's own result: an `&auto` result is const in the method's body but not for a caller
    const Expr* at = &place;
    while (at->m_kind == ExprKind::Field && !at->m_operands.empty()) at = at->m_operands[0].get();
    if (at->m_kind != ExprKind::Deref || at->m_operands.empty()) return false;
    const Expr& view = *at->m_operands[0];
    if (view.m_kind != ExprKind::Call || view.m_callee == nullptr) return false;
    if (view.m_callee->m_return_type != nullptr && view.m_callee->m_return_type->m_is_auto) return false;
    const Type& through = ty(view.m_type);
    return (through.m_kind == TypeKind::Pointer || through.m_kind == TypeKind::Reference) && through.m_const;
}

ExprPtr Lowerer::lower_assignment(const BinaryExpr* assign) {
    if (const auto* id = fast_cast<const IdentifierExpr*>(assign->m_lhs);
        id != nullptr && !find_local(id->m_identifier) && m_pass0->find_global_from(current_namespace(), id->m_identifier) == nullptr) {
        fail("L0026", "declaration '" + name_of(id->m_identifier) + " = ...' used as a value", assign->m_span);
    }
    std::vector<Steps> steps(2);   // the value is evaluated first (as in the checker), then the place is written
    ExprPtr place;
    {
        const PreludeScope apart(*this, m_prelude != nullptr ? &steps[1] : nullptr);
        place = lower_place(assign->m_lhs);
    }
    if (writes_through_const(*place)) fail("L0016", "cannot assign through a read-only reference or pointer ('&const' / '*const')", assign->m_lhs->m_span);
    ExprPtr value = lower_operand(assign->m_rhs, place->m_type, steps[0]);
    if (value->m_type != place->m_type && !convertible(value->m_type, place->m_type)) maybe_retype(*place, value->m_type);
    value = coerce(std::move(value), place->m_type, assign->m_rhs->m_span);
    run_in_order({&value, &place}, steps);
    ExprPtr out = node(ExprKind::Assign, void_type(), assign->m_span);
    out->m_operands.push_back(std::move(place));
    out->m_operands.push_back(std::move(value));
    return out;
}

ExprPtr Lowerer::lower_compound_assignment(const BinaryExpr* assign) {
    if (!is_pure_place(assign->m_lhs)) {
        fail("L0027", "compound assignment to a place that calls a function or has another effect; write 'place = place " +
                 std::string(token_kind_to_str(compound_operator(assign->m_op))) + " value' with the place in a variable",
             assign->m_lhs->m_span);
    }
    auto& read = m_compound_nodes.emplace_back(std::make_unique<BinaryExpr>(compound_operator(assign->m_op), assign->m_lhs, assign->m_rhs));
    read->m_span = assign->m_span;
    ExprPtr place = lower_place(assign->m_lhs);
    if (writes_through_const(*place)) fail("L0027", "cannot assign through a read-only reference or pointer ('&const' / '*const')", assign->m_lhs->m_span);
    ExprPtr value = lower_binary(read.get(), place->m_type);
    value = coerce(std::move(value), place->m_type, assign->m_rhs->m_span);
    ExprPtr out = node(ExprKind::Assign, void_type(), assign->m_span);
    out->m_operands.push_back(std::move(place));
    out->m_operands.push_back(std::move(value));
    return out;
}

TypeId Lowerer::field_type(const ClassView& cls, const ParameterDecl& field) {
    const ContextScope context(*this, cls.m_decl);
    SubstScope scope(*this, cls.m_bindings);
    std::string why;
    if (field.m_where != nullptr && !satisfies(field.m_where, why)) return absent_type();
    return lower_type(field.m_type);
}

TypeId Lowerer::absent_type() {
    const SymbolID name = StringInterner::get().intern("where.absent");
    // The HIR module keeps a pointer to this declaration and outlives the lowering (the backend reads it), so it lives for
    // the whole run; it is the same for every module.
    static ClassDeclNode absent = [name] {
        ClassDeclNode decl;
        decl.m_name = name;
        decl.m_is_struct = true;
        return decl;
    }();
    register_class(&absent, name, {});
    return named(name, INVALID_SYMBOL_ID);
}

void Lowerer::require_present(const ClassView& cls, const ParameterDecl& field, SourceSpan span) {
    if (field.m_where == nullptr) return;
    const ContextScope context(*this, cls.m_decl);
    SubstScope scope(*this, cls.m_bindings);
    std::string why;
    if (satisfies(field.m_where, why)) return;
    std::string instance = name_of(cls.m_decl->m_name);
    if (!cls.m_args.empty()) {
        instance += "<";
        for (size_t k = 0; k < cls.m_args.size(); ++k) instance += (k == 0 ? "" : ", ") + m_module.m_types.text(cls.m_args[k]);
        instance += ">";
    }
    fail("L0028", "field '" + name_of(field.m_name) + "' of '" + instance + "' exists only when '" + constraint_text(field.m_where) + "': " + why, span);
}

ExprPtr Lowerer::project_base(ExprPtr value, const ClassView& cls, SourceSpan span) {
    const ParameterDecl& field = cls.m_decl->m_fields.front();
    ExprPtr out = node(ExprKind::Field, field_type(cls, field), span);
    out->m_index = 0;
    out->m_name = field.m_name;
    out->m_operands.push_back(std::move(value));
    return out;
}

bool Lowerer::derives_from(TypeId derived, TypeId base) {
    for (std::optional<ClassView> view = lookup_class(derived); view.has_value() && view->m_decl->m_base != nullptr;) {
        const TypeId next = field_type(*view, view->m_decl->m_fields.front());
        if (next == base) return true;
        view = lookup_class(next);
    }
    return false;
}

ExprPtr Lowerer::upcast_to(ExprPtr value, const ClassDeclNode* owner, SourceSpan span) {
    while (true) {
        const std::optional<ClassView> view = lookup_class(value->m_type);
        if (!view.has_value() || view->m_decl == owner || view->m_decl->m_base == nullptr) return value;
        value = project_base(std::move(value), *view, span);
    }
}

void Lowerer::require_no_pointer(TypeId object, const MemberExpr* member) {
    // a pointer reaches its members only as `(*p).x` (the checker says so where it knows the type; inside generic code, here)
    TypeId type = object;
    if (ty(type).m_kind == TypeKind::Optional) type = ty(type).m_inner;
    if (ty(type).m_kind == TypeKind::Pointer) {
        fail("L0029", "a pointer reaches its members through '(*pointer)." + name_of(member->m_member) + "', not '." + name_of(member->m_member) + "'", member->m_span);
    }
}

ExprPtr Lowerer::lower_member(const MemberExpr* member) {
    ExprPtr object = lower_expr(member->m_object, NO_TYPE);
    require_no_pointer(object->m_type, member);
    object = to_value(std::move(object));
    if (ty(object->m_type).m_kind == TypeKind::Tuple) {
        // `t.1`: the element by position (the checker kept the index within the tuple)
        const std::string name = name_of(member->m_member);
        const std::vector<TypeId> elements = ty(object->m_type).m_params;
        if (name.empty() || name.find_first_not_of("0123456789") != std::string::npos || std::stoul(name) >= elements.size()) {
            fail("L0030", "the tuple '" + m_module.m_types.text(object->m_type) + "' has no element '" + name + "'", member->m_span);
        }
        const size_t index = std::stoul(name);
        ExprPtr out = node(ExprKind::Field, elements[index], member->m_span);
        out->m_index = index;
        out->m_name = member->m_member;
        out->m_operands.push_back(std::move(object));
        return out;
    }
    while (true) {
        const ClassView cls = class_view(object->m_type, member->m_span);
        for (size_t i = 0; i < cls.m_decl->m_fields.size(); ++i) {
            if (cls.m_decl->m_fields[i].m_name != member->m_member) continue;
            require_present(cls, cls.m_decl->m_fields[i], member->m_span);
            ExprPtr out = node(ExprKind::Field, field_type(cls, cls.m_decl->m_fields[i]), member->m_span);
            out->m_index = i;
            out->m_name = member->m_member;
            out->m_operands.push_back(std::move(object));
            return out;
        }
        if (cls.m_decl->m_base == nullptr) {
            fail("L0030", "'" + name_of(cls.m_decl->m_name) + "' has no field '" + name_of(member->m_member) + "' (methods are only lowerable when called)", member->m_span);
        }
        object = project_base(std::move(object), cls, member->m_span);   // not its own field: look in the base
    }
}

ExprPtr Lowerer::lower_index(const IndexExpr* index) {
    if (const auto* id = fast_cast<const IdentifierExpr*>(index->m_base); id != nullptr && m_pack.has_value() && id->m_identifier == m_pack->m_values) {
        // `args[1]`: the parameter `args#1` of this instance
        auto value = std::make_unique<IdentifierExpr>(pack_element(m_pack->m_values, pack_index(index->m_index, name_of(id->m_identifier), m_pack->m_size)));
        value->m_span = index->m_span;
        const IdentifierExpr* element = value.get();
        m_synthetic.push_back(std::move(value));
        return lower_expr(element, NO_TYPE);
    }
    const CallExpr* overloaded = m_checker->find_operator_call(index);
    ExprPtr late = overloaded == nullptr ? late_operator(index->m_base, index->m_index, "operator[]", index->m_span) : nullptr;
    if (overloaded != nullptr || late != nullptr) {
        // `a[i]` of a class is `*a.operator[](i)`: the operator returns a reference, which is the place.
        ExprPtr reference = late != nullptr ? std::move(late) : lower_call(overloaded);
        const Type& reference_type = ty(reference->m_type);
        if (reference_type.m_kind != TypeKind::Reference && reference_type.m_kind != TypeKind::Pointer) {
            fail("L0031", "'operator[]' of '" + m_module.m_types.text(reference->m_type) + "' must return a reference (&T)", index->m_span);
        }
        const TypeId element = reference_type.m_inner;
        return wrap_one(ExprKind::Deref, element, std::move(reference));
    }
    std::vector<Steps> steps(2);
    ExprPtr base = lower_operand(index->m_base, NO_TYPE, steps[0]);
    if (ty(base->m_type).m_kind == TypeKind::Optional) {
        const TypeId inner = ty(base->m_type).m_inner;
        base = wrap_one(ExprKind::Unwrap, inner, std::move(base));
    }
    if (ty(base->m_type).m_kind == TypeKind::Reference && ty(ty(base->m_type).m_inner).m_kind == TypeKind::Array) {
        const TypeId array = ty(base->m_type).m_inner;   // `r[i]` of `r: &[T; N]`: the array it refers to
        base = wrap_one(ExprKind::Deref, array, std::move(base));
    }
    if (ty(base->m_type).m_kind == TypeKind::Array) {
        // an element of the array: checked against the length when the program runs, unless the index is a constant (checked here)
        const TypeId element = ty(base->m_type).m_inner;
        const uint64_t length = ty(base->m_type).m_length;
        ExprPtr position = lower_operand(index->m_index, prim("usize"), steps[1]);
        if (ty(position->m_type).m_kind != TypeKind::Int) fail("L0031", "an index must be an integer", index->m_index->m_span);
        if (position->m_kind == ExprKind::IntLit && (position->m_int < 0 || static_cast<uint64_t>(position->m_int) >= length)) {
            fail("L0031", "index " + std::to_string(position->m_int) + " is past the end of '" + m_module.m_types.text(base->m_type) + "' (indexes go from 0 to " +
                 std::to_string(length - 1) + ")", index->m_index->m_span);
        }
        position = widen_index(std::move(position));
        run_in_order({&base, &position}, steps);
        ExprPtr out = node(ExprKind::Index, element, index->m_span);
        out->m_operands.push_back(std::move(base));
        out->m_operands.push_back(std::move(position));
        return out;
    }
    const TypeKind base_kind = ty(base->m_type).m_kind;
    if (base_kind != TypeKind::Pointer && base_kind != TypeKind::Reference) {
        fail("L0031", "indexing a value of type '" + m_module.m_types.text(base->m_type) + "' (only pointers and references can be indexed)", index->m_span);
    }
    const TypeId element = ty(base->m_type).m_inner;   // copied: interning below may move the type table
    ExprPtr position = lower_operand(index->m_index, prim("usize"), steps[1]);
    if (ty(position->m_type).m_kind != TypeKind::Int) fail("L0031", "an index must be an integer", index->m_index->m_span);
    position = widen_index(std::move(position));
    run_in_order({&base, &position}, steps);
    ExprPtr out = node(ExprKind::Index, element, index->m_span);
    out->m_operands.push_back(std::move(base));
    out->m_operands.push_back(std::move(position));
    return out;
}

ExprPtr Lowerer::widen_index(ExprPtr index) {
    const Type& type = ty(index->m_type);
    const TypeId wide = type.m_signed ? prim("isize") : prim("usize");
    if (type.m_bits >= ty(wide).m_bits) return index;
    ExprPtr cast = node(ExprKind::Cast, wide, index->m_span);
    cast->m_cast = CastKind::Unchecked;   // zero-extends an unsigned value, sign-extends a signed one
    cast->m_operands.push_back(std::move(index));
    return cast;
}

ExprPtr Lowerer::lower_pointer_arithmetic(TokenKind op, ExprPtr lhs, const ExprNode* rhs_node, std::vector<Steps>& steps, SourceSpan span) {
    const TypeId pointer = lhs->m_type;
    const TypeId element = ty(pointer).m_inner;   // copied: interning below may move the type table
    if (ty(element).m_kind == TypeKind::Void) fail("L0032", "pointer arithmetic on '" + m_module.m_types.text(pointer) + "' ('void' has no size)", span);
    ExprPtr rhs = lower_operand(rhs_node, prim("isize"), steps[1]);
    const TypeId isize = prim("isize");
    const auto cast_to = [&](ExprPtr value, TypeId to, CastKind kind) {
        ExprPtr cast = node(ExprKind::Cast, to, value->m_span);
        cast->m_cast = kind;
        cast->m_operands.push_back(std::move(value));
        return cast;
    };
    if (ty(rhs->m_type).m_kind == TypeKind::Pointer) {
        // `p - q`: (address of p - address of q) / size of the element, a signed count
        if (op != TokenKind::Minus) fail("L0032", "'p + q' of two pointers", span);
        run_in_order({&lhs, &rhs}, steps);
        ExprPtr bytes = node(ExprKind::Binary, isize, span);
        bytes->m_op = TokenKind::Minus;
        bytes->m_operands.push_back(cast_to(std::move(lhs), isize, CastKind::Reinterpret));
        bytes->m_operands.push_back(cast_to(std::move(rhs), isize, CastKind::Reinterpret));
        ExprPtr size = node(ExprKind::SizeOf, prim("usize"), span);
        size->m_subject = element;
        size->m_index = 0;
        ExprPtr out = node(ExprKind::Binary, isize, span);
        out->m_op = TokenKind::Slash;
        out->m_operands.push_back(std::move(bytes));
        out->m_operands.push_back(cast_to(std::move(size), isize, CastKind::Unchecked));
        return out;
    }
    if (ty(rhs->m_type).m_kind != TypeKind::Int) fail("L0032", "pointer arithmetic by '" + m_module.m_types.text(rhs->m_type) + "' (the amount must be an integer)", span);
    // `p + n` is `&p[n]`, `p - n` is `&p[-n]`: one address computation, counted in elements
    ExprPtr offset = widen_index(std::move(rhs));
    if (op == TokenKind::Minus) {
        if (offset->m_type != isize) offset = cast_to(std::move(offset), isize, CastKind::Unchecked);
        ExprPtr negated = node(ExprKind::Unary, isize, span);
        negated->m_op = TokenKind::Minus;
        negated->m_operands.push_back(std::move(offset));
        offset = std::move(negated);
    }
    run_in_order({&lhs, &offset}, steps);
    ExprPtr place = node(ExprKind::Index, element, span);
    place->m_operands.push_back(std::move(lhs));
    place->m_operands.push_back(std::move(offset));
    return wrap_one(ExprKind::AddrOf, pointer, std::move(place));
}


} // namespace fool::hir::lower_detail
