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

TypeId Lowerer::literal_type(TypeId expected, TypeKind kind, TypeId fallback) const {
    if (expected == NO_TYPE) return fallback;
    const Type* type = &ty(expected);
    if (type->m_kind == TypeKind::Optional) type = &ty(type->m_inner);
    if (type->m_kind != kind) return fallback;
    return type == &ty(expected) ? expected : ty(expected).m_inner;
}

ExprPtr Lowerer::lower_expr(const ExprNode* e, TypeId expected) {
    if (e == nullptr) fail("missing expression", SourceSpan{});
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
            fail("integer literal " + Wide128::words(literal->m_high, static_cast<uint64_t>(literal->m_value)).to_string(false) +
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
        if (expected == NO_TYPE || ty(expected).m_kind != TypeKind::Optional) fail("'null' needs an optional type from its context", e->m_span);
        return node(ExprKind::NullLit, expected, e->m_span);
    }
    if (const auto* id = fast_cast<const IdentifierExpr*>(e)) return lower_identifier(id);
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
            if (!m_module.find_enum(from_type)->is_plain()) fail("a cast of an enum with payloads", e->m_span);
            if (ty(target).m_kind != TypeKind::Int) fail("a cast of an enum to a non-integer type", e->m_span);
        }
        ExprPtr out = node(ExprKind::Cast, target, e->m_span);
        out->m_cast = cast->m_cast_kind;
        out->m_operands.push_back(std::move(operand));
        return out;
    }
    if (const auto* member = fast_cast<const MemberExpr*>(e)) return lower_member(member);
    if (const auto* index = fast_cast<const IndexExpr*>(e)) return lower_index(index);
    if (const auto* call = fast_cast<const CallExpr*>(e)) return lower_call(call, expected);
    if (const auto* literal = fast_cast<const StructLiteralExpr*>(e)) return lower_struct_literal(literal, expected);
    if (const auto* match = fast_cast<const MatchExpr*>(e)) return lower_match_expr(match, expected);
    if (const auto* lambda = fast_cast<const LambdaExpr*>(e)) return lower_lambda(lambda);
    if (const auto* intrinsic = fast_cast<const IntrinsicCallExpr*>(e); intrinsic != nullptr && intrinsic->m_type != nullptr && name_of(intrinsic->m_name) == "declval") {
        // A made-up value of a type, for `@type_of`: a local nobody initializes, dropped with the rest of the expression.
        if (m_type_of_depth == 0) fail("'@declval<T>()' outside '@type_of(...)' (it is never evaluated)", e->m_span);
        const LocalId local = declare(INVALID_SYMBOL_ID, lower_type(intrinsic->m_type), true, false);
        ExprPtr out = node(ExprKind::Local, m_fn->m_locals[local].m_type, e->m_span);
        out->m_local = local;
        return out;
    }
    if (const auto* intrinsic = fast_cast<const IntrinsicCallExpr*>(e); intrinsic != nullptr && intrinsic->m_type == nullptr && name_of(intrinsic->m_name) == "try") {
        return lower_try(intrinsic);
    }
    if (const auto* tuple = fast_cast<const IntrinsicCallExpr*>(e); tuple != nullptr && tuple->m_type == nullptr && name_of(tuple->m_name) == "tuple") {
        return lower_tuple(tuple, expected);
    }
    if (const auto* items = fast_cast<const IntrinsicCallExpr*>(e); items != nullptr && items->m_type == nullptr && name_of(items->m_name) == "{}") {
        return lower_list_items(items, expected);
    }
    if (const auto* intrinsic = fast_cast<const IntrinsicCallExpr*>(e); intrinsic != nullptr && intrinsic->m_type != nullptr && name_of(intrinsic->m_name) == "slice") {
        // `@slice<Animal>(dog)`: the base part of a derived value, by value (what is left of the derived part is not copied)
        if (intrinsic->m_args.size() != 1) fail("'@slice' takes one argument", e->m_span);
        const TypeId target = lower_type(intrinsic->m_type);
        if (m_drops.kind_of(target) != DropKind::None) {
            fail("'@slice<" + m_module.m_types.text(target) + ">' would copy a value that has a destructor: one owner drops it. Borrow the base instead ('&" +
                 m_module.m_types.text(target) + "' accepts a derived object)", e->m_span);
        }
        ExprPtr value = to_value(lower_expr(intrinsic->m_args[0], NO_TYPE));
        if (value->m_type != target && !derives_from(value->m_type, target)) {
            fail("'" + m_module.m_types.text(value->m_type) + "' does not derive from '" + m_module.m_types.text(target) + "'", e->m_span);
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
            if (id == nullptr) fail("'@len' takes a pack", e->m_span);
            size_t count = 0;
            if (m_pack.has_value() && (id->m_identifier == m_pack->m_values || id->m_identifier == m_pack->m_types)) count = m_pack->m_size;
            else count = pack_size(id->m_identifier);
            ExprPtr out = node(ExprKind::IntLit, prim("usize"), e->m_span);
            out->m_int = static_cast<int64_t>(count);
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
    if (fast_cast<const IntrinsicCallExpr*>(e) != nullptr) fail("reflection (not evaluated yet)", e->m_span);
    if (const auto* path = fast_cast<const PathExpr*>(e)) {
        size_t index = 0;
        if (const EnumDeclNode* en = variant_path(path, index)) return lower_enum_value(en, index, {}, e->m_span, path, expected);
        if (const VarDeclNode* global = m_pass0->find_namespace_global({path->m_segments.begin(), path->m_segments.end()}, current_namespace())) {
            return lower_global(global, e->m_span);
        }
        if (ExprPtr function = lower_static_function_value(path)) return function;
        fail("qualified paths other than enum variants and namespace constants (not lowerable yet)", e->m_span);
    }
    fail("unsupported expression", e->m_span);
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
    if (intrinsic->m_args.size() != expected) fail("'@" + name + "' takes " + std::to_string(expected) + " argument(s)", intrinsic->m_span);
    std::vector<Steps> steps(2);   // the value, then the pointer: the order of an assignment
    ExprPtr pointer = lower_operand(intrinsic->m_args[0], NO_TYPE, steps[1]);
    const TypeKind pointer_kind = ty(pointer->m_type).m_kind;
    if (pointer_kind != TypeKind::Pointer && pointer_kind != TypeKind::Reference) fail("'@" + name + "' needs a pointer", intrinsic->m_span);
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
    if (global->m_type == nullptr) fail("global '" + name_of(global->m_name) + "' has no declared type", span);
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
    fail("unresolved name '" + name_of(id->m_identifier) + "'", id->m_span);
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
    if (!declaration->m_type_params.empty()) fail("generic function '" + shown + "' used as a value (a call instantiates it; a value needs one function)", span);
    if (declaration->m_receiver.m_kind != ReceiverKind::None || declaration->m_owner != INVALID_SYMBOL_ID) fail("method '" + shown + "' used as a value", span);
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
    const FunctionDeclNode* decl = lambda->m_function;
    if (decl == nullptr) fail("a lambda without a body", lambda->m_span);
    if (decl->m_is_async) fail("async lambdas", lambda->m_span);
    if (m_isolated) fail("a lambda in a parameter default", lambda->m_span);
    PendingLambda pending;
    pending.m_lambda = lambda;
    pending.m_name = m_fn->m_name + ".lambda." + std::to_string(m_lambda_count++);
    pending.m_outer = m_fn->m_decl;
    pending.m_subst = m_subst;
    pending.m_checker = m_checker;
    pending.m_pass0 = m_pass0;
    ExprPtr out = node(ExprKind::Lambda, function_type_of(decl), lambda->m_span);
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
        fail("call that is not bound to a function (built-ins and calls into unseen modules are not lowerable yet)", call->m_span);
    }
    const std::vector<TypeId> params = ty(callee->m_type).m_params;   // copied: lowering the arguments may intern more types
    const TypeId result = ty(callee->m_type).m_inner;
    ExprPtr out = node(ExprKind::CallValue, result, call->m_span);
    out->m_operands.push_back(std::move(callee));
    if (resolved != nullptr) {
        // The variable holds a lambda it was initialized with: its parameter names, labels and defaults apply.
        if (resolved->m_slots.size() != params.size()) fail("call of a function value with the wrong number of arguments", call->m_span);
        for (size_t i = 0; i < params.size(); ++i) {
            const ResolvedArgument& slot = resolved->m_slots[i];
            const bool saved_isolated = m_isolated;
            m_isolated = slot.m_is_default;
            ExprPtr value = lower_operand(slot.m_value, params[i], steps[i + 1]);
            m_isolated = saved_isolated;
            out->m_operands.push_back(coerce(std::move(value), params[i], slot.m_value != nullptr ? slot.m_value->m_span : call->m_span));
        }
    } else {
        if (call->m_args.size() != params.size()) fail("call of a function value with the wrong number of arguments", call->m_span);
        for (size_t i = 0; i < params.size(); ++i) {
            if (call->m_args[i].m_label != INVALID_SYMBOL_ID) fail("a labelled argument in a call of a function value", call->m_args[i].m_span);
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
            if (ty(type).m_kind == TypeKind::Int) fail("'!' on '" + m_module.m_types.text(type) + "' (it needs a bool; '~' flips the bits of an integer)", unary->m_span);
            ExprPtr out = wrap_one(ExprKind::Unary, type, std::move(operand));
            out->m_op = TokenKind::Bang;
            out->m_span = unary->m_span;
            return out;
        }
        case TokenKind::Tilde: {
            // `x & ~7`: the literal takes the type of the place, so the mask is as wide as `x`.
            ExprPtr operand = lower_expr(unary->m_operand, is_untyped(unary->m_operand) ? expected : NO_TYPE);
            const TypeId type = operand->m_type;
            if (ty(type).m_kind != TypeKind::Int) fail("'~' on '" + m_module.m_types.text(type) + "' (it flips the bits of an integer)", unary->m_span);
            ExprPtr out = wrap_one(ExprKind::Unary, type, std::move(operand));
            out->m_op = TokenKind::Tilde;
            out->m_span = unary->m_span;
            return out;
        }
        case TokenKind::Ampersand: {
            ExprPtr operand = lower_expr(unary->m_operand, NO_TYPE);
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
                    fail("the prefix 'operator*' of a class must return a reference (&T), not '" + m_module.m_types.text(reference->m_type) + "'", unary->m_span);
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
                    fail("'" + m_module.m_types.text(operand->m_type) + "' has no prefix 'operator*' (fn operator*(this &self) -> &T), so '*' cannot dereference it", unary->m_span);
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
                fail("cannot dereference a value of type '" + m_module.m_types.text(operand->m_type) + "'", unary->m_span);
            }
            const TypeId deref_type = type.m_inner;
            ExprPtr out = wrap_one(ExprKind::Deref, deref_type, std::move(operand));
            out->m_span = unary->m_span;
            return out;
        }
        case TokenKind::PlusPlus:
        case TokenKind::MinusMinus: return lower_step(unary);
        default: fail("unsupported unary operator", unary->m_span);
    }
}

ExprPtr Lowerer::late_operator(const ExprNode* lhs_node, ExprNode* rhs, const std::string& operator_name, SourceSpan span) {
    // `it + 3`, `it += 1` where `it` is a variable whose class the checker could not name (`var it = v.begin() + 1;`): the class's
    // operator, found now that the type is known. Only for a variable: lowering it twice has no effect.
    if (fast_cast<const IdentifierExpr*>(lhs_node) == nullptr) return nullptr;
    if (fast_cast<const NullLiteralExpr*>(rhs) != nullptr) return nullptr;   // `s != null`: whether the optional holds a value
    ExprPtr lhs = lower_expr(lhs_node, NO_TYPE);
    if (ty(lhs->m_type).m_kind == TypeKind::Pointer) return nullptr;   // `p[i]` of a pointer indexes memory; `p + n` moves it
    const TypeId type = value_type(lhs->m_type);
    if (ty(type).m_kind != TypeKind::Named) return nullptr;
    const SymbolID name = StringInterner::get().intern(operator_name);
    const FunctionDeclNode* method = bound_function(type, name);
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
        if (bound_function(operand->m_type, name) == nullptr) fail("'" + m_module.m_types.text(operand->m_type) + "' has no 'operator" + op + "', so '" + op + "' cannot step it", unary->m_span);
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
        fail("'" + op + "' steps an integer or a float, not '" + m_module.m_types.text(operand->m_type) + "'", unary->m_span);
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
        fail("'" + op + "' on a place that calls a function or has another effect; put the place in a variable first", unary->m_operand->m_span);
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
    if (!comparison && !is_arithmetic(binary->m_op)) fail("unsupported binary operator", span);
    std::vector<Steps> steps(2);
    if (is_shift(binary->m_op)) {
        // The amount may be of another integer type than the value that is shifted; the result has the value's type.
        ExprPtr value = lower_operand(binary->m_lhs, expected, steps[0]);
        if (ty(value->m_type).m_kind != TypeKind::Int) fail("a shift of '" + m_module.m_types.text(value->m_type) + "' (only integers can be shifted)", span);
        ExprPtr amount = lower_operand(binary->m_rhs, value->m_type, steps[1]);
        if (ty(amount->m_type).m_kind != TypeKind::Int) fail("a shift by '" + m_module.m_types.text(amount->m_type) + "' (the amount must be an integer)", binary->m_rhs->m_span);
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
        if (!comparison && ty(lhs->m_type).m_kind == TypeKind::Pointer && (binary->m_op == TokenKind::Plus || binary->m_op == TokenKind::Minus)) {
            return lower_pointer_arithmetic(binary->m_op, std::move(lhs), binary->m_rhs, steps, span);
        }
        rhs = narrowed(lower_operand(binary->m_rhs, lhs->m_type, steps[1]), binary->m_rhs);
    }
    unify(lhs, rhs, equality, span);
    const EnumInfo* enum_info = ty(lhs->m_type).m_kind == TypeKind::Named ? m_module.find_enum(ty(lhs->m_type).m_name) : nullptr;
    if (const EnumInfo* info = enum_info) {
        if (!equality) fail("ordering of enum values (not defined)", span);
        if (!info->is_plain()) fail("comparing values of enum '" + name_of(info->m_name) + "', whose variants carry payloads (equality is not defined for them)", span);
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
    fail("assignment to something that is not a place", target->m_span);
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
        fail("declaration '" + name_of(id->m_identifier) + " = ...' used as a value", assign->m_span);
    }
    std::vector<Steps> steps(2);   // the value is evaluated first (as in the checker), then the place is written
    ExprPtr place;
    {
        const PreludeScope apart(*this, m_prelude != nullptr ? &steps[1] : nullptr);
        place = lower_place(assign->m_lhs);
    }
    if (writes_through_const(*place)) fail("cannot assign through a read-only reference or pointer ('&const' / '*const')", assign->m_lhs->m_span);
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
        fail("compound assignment to a place that calls a function or has another effect; write 'place = place " +
                 std::string(token_kind_to_str(compound_operator(assign->m_op))) + " value' with the place in a variable",
             assign->m_lhs->m_span);
    }
    auto& read = m_compound_nodes.emplace_back(std::make_unique<BinaryExpr>(compound_operator(assign->m_op), assign->m_lhs, assign->m_rhs));
    read->m_span = assign->m_span;
    ExprPtr place = lower_place(assign->m_lhs);
    if (writes_through_const(*place)) fail("cannot assign through a read-only reference or pointer ('&const' / '*const')", assign->m_lhs->m_span);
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
    fail("field '" + name_of(field.m_name) + "' of '" + instance + "' exists only when '" + constraint_text(field.m_where) + "': " + why, span);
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
        fail("a pointer reaches its members through '(*pointer)." + name_of(member->m_member) + "', not '." + name_of(member->m_member) + "'", member->m_span);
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
            fail("the tuple '" + m_module.m_types.text(object->m_type) + "' has no element '" + name + "'", member->m_span);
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
            fail("'" + name_of(cls.m_decl->m_name) + "' has no field '" + name_of(member->m_member) + "' (methods are only lowerable when called)", member->m_span);
        }
        object = project_base(std::move(object), cls, member->m_span);   // not its own field: look in the base
    }
}

ExprPtr Lowerer::lower_index(const IndexExpr* index) {
    const CallExpr* overloaded = m_checker->find_operator_call(index);
    ExprPtr late = overloaded == nullptr ? late_operator(index->m_base, index->m_index, "operator[]", index->m_span) : nullptr;
    if (overloaded != nullptr || late != nullptr) {
        // `a[i]` of a class is `*a.operator[](i)`: the operator returns a reference, which is the place.
        ExprPtr reference = late != nullptr ? std::move(late) : lower_call(overloaded);
        const Type& reference_type = ty(reference->m_type);
        if (reference_type.m_kind != TypeKind::Reference && reference_type.m_kind != TypeKind::Pointer) {
            fail("'operator[]' of '" + m_module.m_types.text(reference->m_type) + "' must return a reference (&T)", index->m_span);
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
        if (ty(position->m_type).m_kind != TypeKind::Int) fail("an index must be an integer", index->m_index->m_span);
        if (position->m_kind == ExprKind::IntLit && (position->m_int < 0 || static_cast<uint64_t>(position->m_int) >= length)) {
            fail("index " + std::to_string(position->m_int) + " is past the end of '" + m_module.m_types.text(base->m_type) + "' (indexes go from 0 to " +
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
        fail("indexing a value of type '" + m_module.m_types.text(base->m_type) + "' (only pointers and references can be indexed)", index->m_span);
    }
    const TypeId element = ty(base->m_type).m_inner;   // copied: interning below may move the type table
    ExprPtr position = lower_operand(index->m_index, prim("usize"), steps[1]);
    if (ty(position->m_type).m_kind != TypeKind::Int) fail("an index must be an integer", index->m_index->m_span);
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
    if (ty(element).m_kind == TypeKind::Void) fail("pointer arithmetic on '" + m_module.m_types.text(pointer) + "' ('void' has no size)", span);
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
        if (op != TokenKind::Minus) fail("'p + q' of two pointers", span);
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
    if (ty(rhs->m_type).m_kind != TypeKind::Int) fail("pointer arithmetic by '" + m_module.m_types.text(rhs->m_type) + "' (the amount must be an integer)", span);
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

const FunctionDeclNode* Lowerer::bound_function(TypeId type, SymbolID name) {
    if (const std::optional<ClassView> holder = lookup_class(type); holder.has_value()) {
        const ContextScope context(*this, holder->m_decl);
        return m_pass0->find_method_inherited(holder->m_decl, name);   // its own, or one of its base class
    }
    return nullptr;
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
        if (index == params.size()) fail("call of '" + display + "' has an argument that matches no parameter", arg.m_span);
        if (source_of[index] != ResolvedArgument::NO_SOURCE) fail("call of '" + display + "' has two values for parameter '" + name_of(params[index].m_name) + "'", arg.m_span);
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
            fail("call of '" + display + "' is missing the argument for parameter '" + name_of(params[i].m_name) + "'", call->m_span);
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
    if (resolved == nullptr) {
        // `A::default()` where `A` is a type parameter here: a function of the type argument without a receiver.
        if (const auto* path = fast_cast<const PathExpr*>(call->m_callee); path != nullptr && path->m_segments.size() == 2 && path->m_generic_args.empty()) {
            if (const auto bound = m_subst.find(path->m_segments[0]); bound != m_subst.end()) {
                const FunctionDeclNode* function = bound_function(bound->second, path->m_segments[1]);
                if (function == nullptr) fail("type '" + m_module.m_types.text(bound->second) + "' has no function '" + name_of(path->m_segments[1]) + "' (required through '" + name_of(path->m_segments[0]) + "')", call->m_span);
                if (function->m_receiver.m_kind != ReceiverKind::None) fail("'" + name_of(path->m_segments[1]) + "' of '" + m_module.m_types.text(bound->second) + "' needs a receiver: call it on a value", call->m_span);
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
                if (call->m_args.size() != 1) fail("'poll' of a future takes one argument, the '&Context'", call->m_span);
                if (!early_steps.empty()) fail("polling a frame that is computed in the call itself (keep it in a variable first)", call->m_span);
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
            const FunctionDeclNode* method = bound_function(value_type(object->m_type), member->m_member);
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
                if (!field) fail("'" + m_module.m_types.text(type) + "' has no method '" + name_of(member->m_member) + "'", call->m_span);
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
        if (kind == ReceiverKind::None) fail("method call of '" + resolved->m_display + "', which has no receiver", call->m_span);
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
        fail("call of method '" + resolved->m_display + "' without a receiver", call->m_span);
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
        if (callee == nullptr) fail("definition of generic '" + resolved->m_display + "' has no definition in the module that declares it", call->m_span);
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
                    fail("method of a generic type whose owner arguments are not plain type parameters", call->m_span);
                }
                owner_params.push_back(arg.m_type->m_path[0]);
            }
        } else {
            for (const GenericParam& param : owner->m_type_params) owner_params.push_back(param.m_name);
        }
        if (owner_params.size() != owner->m_type_params.size()) fail("owner arguments of '" + resolved->m_display + "' do not match the type's parameters", call->m_span);
        for (const SymbolID name : owner_params) generics.insert(name);
        const auto* path = fast_cast<const PathExpr*>(call->m_callee);
        if (receiver_class.has_value() && receiver_class->m_decl == owner && receiver_class->m_args.size() == owner_params.size()) {
            for (const auto& [name, arg] : std::views::zip(owner_params, receiver_class->m_args)) bindings[name] = arg;
        } else if (const std::optional<ClassView> made = forced_owner ? lookup_class(forced->second.m_type) : std::nullopt;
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
            if (type_pack_of(callee) != nullptr) fail("the types of '" + resolved->m_display + "' come from its arguments: a function with a type pack takes no type arguments", call->m_span);
            if (path->m_generic_args.size() > callee->m_type_params.size()) {
                fail("'" + resolved->m_display + "' takes " + std::to_string(callee->m_type_params.size()) + " type argument(s), the call gives " +
                         std::to_string(path->m_generic_args.size()), call->m_span);
            }
            for (const auto& [param, arg] : std::views::zip(callee->m_type_params, path->m_generic_args)) {
                if (arg.m_type == nullptr || arg.m_name != INVALID_SYMBOL_ID) fail("constant generic arguments (not lowerable yet)", call->m_span);
                bindings[param.m_name] = lower_type(arg.m_type);
            }
        }
    }
    // `fn f<T, Ts...>(a: T, rest: Ts...)`: the values after the fixed parameters are the pack's, the type of value k is `Ts#k`
    const GenericParam* type_pack = type_pack_of(callee);
    const size_t fixed_params = type_pack != nullptr ? callee->m_params.size() - 1 : callee->m_params.size();
    const size_t pack_count = type_pack != nullptr ? resolved->m_slots.size() - fixed_params : 0;
    if (pack_count > MAX_PACK_SIZE) {
        fail("the pack of '" + resolved->m_display + "' would hold " + std::to_string(pack_count) + " values, more than " + std::to_string(MAX_PACK_SIZE) +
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

    // Arguments: typed ones first (they bind the type arguments), then literals and defaults (which adapt to them).
    const size_t count = resolved->m_slots.size();
    std::vector<ExprPtr> values(count);
    for (int pass = 0; pass < 2; ++pass) {
        for (size_t i = 0; i < count; ++i) {
            const ResolvedArgument& slot = resolved->m_slots[i];
            if ((slot.m_is_default || is_untyped(slot.m_value)) != (pass == 1)) continue;
            const TypeNode* param_node = param_node_of(i);
            const bool unbound = mentions_unbound(param_node, generics, bindings);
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
                if (seen != nullptr && seen->known() && !seen->is_optional()) {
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
    if (generic_fn) {
        const ContextScope context(*this, callee);
        infer_from_bounds(type_params, bindings, generics);
    }
    for (const SymbolID name : generics) {
        if (!bindings.contains(name)) fail("cannot infer the type argument '" + name_of(name) + "' of '" + resolved->m_display + "'", call->m_span);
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
            fail("'" + resolved->m_display + "' can only be called when '" + constraint_text(written->m_where) + "': " + why, call->m_span);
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
        default: fail("an argument of type '" + m_module.m_types.text(type) + "' for C's '...' (integers, floats, bools and pointers only)", span);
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
    if (type == NO_TYPE) fail("the type of the list's values is not known here: write it before the braces, e.g. 'Vec<i32> { 1, 2 }'", items->m_span);
    const ClassView list = class_view(type, items->m_span);
    if (name_of(list.m_decl->m_name) != "InitList" || list.m_args.size() != 1 || list.m_decl->m_fields.size() != 3) {
        fail("a list of values goes to a constructor that takes an 'InitList<T>', not '" + m_module.m_types.text(type) + "'", items->m_span);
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
        if (chosen != nullptr) fail("'" + m_module.m_types.text(value->m_type) + "' converts to '" + m_module.m_types.text(to) + "' through more than one constructor (" + names + ")", span);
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
    if (!literal->m_fields.empty()) fail("an array is filled with values in braces ('{ 1, 2, 3 }'), not named fields", literal->m_span);
    if (!literal->m_values.empty() && literal->m_values.size() != length) {
        fail("'" + m_module.m_types.text(type) + "' holds " + std::to_string(length) + " values, and the braces give " + std::to_string(literal->m_values.size()) +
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
    if (method != "len" && method != "data" && method != "asSpan" && method != "iter" && method != "constIter") return nullptr;
    // only an array: the type the checker found for the object when it checked the call
    const StaticType* held = m_checker->type_of(member->m_object);
    if (held == nullptr) return nullptr;
    while (held->m_kind == StaticType::Kind::Reference && held->m_pointee) held = held->m_pointee.get();
    if (held->m_kind != StaticType::Kind::Array) return nullptr;
    if (!call->m_args.empty()) fail("'" + method + "' of an array takes no arguments", call->m_span);
    ExprPtr object = lower_expr(member->m_object, NO_TYPE);
    if (ty(object->m_type).m_kind == TypeKind::Reference) {
        const TypeId array = ty(object->m_type).m_inner;
        object = wrap_one(ExprKind::Deref, array, std::move(object));
    }
    if (ty(object->m_type).m_kind != TypeKind::Array) fail("'" + method + "' of '" + m_module.m_types.text(object->m_type) + "', which is not an array", call->m_span);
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
        const StaticType* typed = m_checker->type_of(call);
        const bool constant = typed != nullptr && typed->m_kind == StaticType::Kind::Pointer && typed->m_const;
        return wrap_one(ExprKind::AddrOf, view(TypeKind::Pointer, constant, element), std::move(first));
    }
    const bool read_only = method == "constIter";
    ExprPtr data = wrap_one(ExprKind::AddrOf, view(TypeKind::Pointer, read_only, element), std::move(first));
    const char* class_name = method == "asSpan" ? "Span" : method == "iter" ? "Iter" : "ConstIter";
    const ClassDeclNode* cls = m_pass0->find_class(StringInterner::get().intern(class_name));
    if (cls == nullptr) fail("'" + method + "' of an array makes a '" + class_name + "', which needs '#import @std:core;'", call->m_span);
    const TypeId made = instance_of(cls, {element});
    const char* maker = method == "asSpan" ? "fromParts" : "over";
    const auto found = std::ranges::find_if(cls->m_methods, [&](const FunctionDeclNode* fn) { return name_of(fn->m_name) == maker; });
    if (found == cls->m_methods.end()) fail(std::string("'") + class_name + "' has no '" + maker + "'", call->m_span);
    ExprNode* data_arg = prelowered(std::move(data), call->m_span);
    ExprNode* count_arg = prelowered(count(), call->m_span);
    return construct_with(*found, made, std::vector<ExprNode*>{data_arg, count_arg}, call->m_span);
}

ExprPtr Lowerer::lower_struct_literal(const StructLiteralExpr* literal, TypeId expected) {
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
            fail("braces without a type take the type of the place they go to, and nothing gives one here: write the type before them, e.g. 'Point { 1, 2 }'", literal->m_span);
        }
        if (ty(type).m_kind != TypeKind::Named || !lookup_class(type).has_value()) {
            fail("braces cannot build a '" + m_module.m_types.text(type) + "'", literal->m_span);
        }
    }
    const ClassView cls = class_view(type, literal->m_span);
    if (literal->m_type == nullptr && name_of(cls.m_decl->m_name) == "InitList") {
        // a parameter `items: InitList<T>` (`map.update({ ... })`): the braces are the list itself
        const auto* call = fast_cast<const CallExpr*>(literal->m_list);
        if (call == nullptr || call->m_args.size() != 1) fail("an 'InitList' is a list of values in braces: '{ a, b }', not named fields", literal->m_span);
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
            fail("'" + text + "' is built by its constructors, not by braces" + (literal->m_values.empty() ? "" : " (and it has no list constructor '~From<InitList<T>>')"), literal->m_span);
        }
        if (std::ranges::any_of(cls.m_decl->m_methods, [](const FunctionDeclNode* method) { return method->m_is_dtor; })) {
            fail("'" + text + "' has a destructor, so braces without its type cannot build it: write '" + text + " { ... }' in its own code", literal->m_span);
        }
        for (const ParameterDecl& field : cls.m_decl->m_fields) {
            if (!field.m_is_pub) fail("braces without a type fill only public fields, and '" + name_of(field.m_name) + "' of '" + text + "' is not: write the type before them", literal->m_span);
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
            fail("missing " + std::string(literal->m_values.empty() ? "initializer" : "value") + " for field '" + name_of(field.m_name) + "'", literal->m_span);
        }
    }
    if (next_value < literal->m_values.size()) {
        fail("'" + m_module.m_types.text(type) + "' has fewer fields than the " + std::to_string(literal->m_values.size()) + " values in braces",
             literal->m_values[next_value]->m_span);
    }
    run_in_order(operand_list(*out), steps);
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
        fail("async code needs '#import @std:async;' (or '#import @std:async:future;'): 'Poll' and 'Context' come from there", span);
    }
    return enum_type(poll, span, {ty(output).m_kind == TypeKind::Void ? unit_type() : output});
}

ExprPtr Lowerer::lower_await(const UnaryExpr* unary) {
    // `await f`: the future moves into a hidden variable of the frame, then it is polled there until it is ready (the MIR builder
    // makes the loop: poll, and on Pending remember where to come back, and return Pending)
    if (m_fn == nullptr || !m_fn->m_async) fail("'await' outside an async fn", unary->m_span);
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
        if (method == nullptr) fail("'await' of '" + m_module.m_types.text(future_type) + "', which has no 'poll' method", unary->m_span);
        const FunctionDeclNode* callee = method;
        Bindings bindings;
        std::string display = canonical_name(method, cls);
        if (!cls->m_type_params.empty()) {
            // a generic future (`Join2<A, B>`): its poll is instantiated for this instance
            callee = find_definition(method);
            if (callee == nullptr) fail("the 'poll' of '" + name_of(cls->m_name) + "' has no definition", unary->m_span);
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
        if (poll_info == nullptr || poll_info->m_args.size() != 1) fail("the 'poll' of '" + name_of(cls->m_name) + "' must return 'Poll<T>'", unary->m_span);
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
