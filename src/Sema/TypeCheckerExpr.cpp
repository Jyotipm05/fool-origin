//
// Created by jmbab on 07-11-2026.
//

/**
 * @file TypeCheckerExpr.cpp
 * @brief Pass 2 (part 2): expressions, assignments, mutability, receivers, moves and call binding.
 */

module;

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

module fool.sema;

namespace fool {

namespace {

std::string_view text_of(SymbolID id) { return StringInterner::get().resolve(id); }
std::string name_of(SymbolID id) { return std::string(text_of(id)); }

SymbolID nominal_name(const TypeNode* type) {
    if (type == nullptr) return INVALID_SYMBOL_ID;
    switch (type->m_kind) {
        case TypeNodeKind::Path: return type->m_path.empty() ? INVALID_SYMBOL_ID : type->m_path.back();
        case TypeNodeKind::Pointer:
        case TypeNodeKind::Reference:
        case TypeNodeKind::Optional: return nominal_name(type->m_inner);
        case TypeNodeKind::Never:
        case TypeNodeKind::Function:
        case TypeNodeKind::Tuple:
        case TypeNodeKind::Array:
        case TypeNodeKind::TypeOf:
        case TypeNodeKind::Intrinsic: return INVALID_SYMBOL_ID;
    }
    return INVALID_SYMBOL_ID;
}

} // namespace

// ---------------------------------------------------------------------------------------------
// Resolution helpers
// ---------------------------------------------------------------------------------------------

const FunctionDeclNode* TypeCheckerPass2::resolve_callee(const CallExpr* call) const {
    if (const auto chosen = m_chosen_overload.find(call); chosen != m_chosen_overload.end()) return chosen->second;   // an overload
    if (const auto* id = fast_cast<const IdentifierExpr*>(call->m_callee)) {
        return m_pass0.find_function_from(m_namespace, id->m_identifier);
    }
    if (const auto* path = fast_cast<const PathExpr*>(call->m_callee)) {
        if (path->m_segments.size() == 1 && !path->m_generic_args.empty()) return m_pass0.find_function_from(m_namespace, path->m_segments[0]);
        if (path->m_segments.size() == 2) {
            if (const FunctionDeclNode* method = m_pass0.find_method(path->m_segments[0], path->m_segments[1], path->m_decl_module)) {
                return method;
            }
        }
        if (const FunctionDeclNode* fn = m_pass0.find_namespace_function(path_segments(path), m_namespace)) return fn;
        if (path->m_segments.size() != 2) return nullptr;
        return m_pass0.find_function_in_import(path->m_segments[0], path->m_segments[1]);
    }
    return nullptr;
}

const SymbolBinding* TypeCheckerPass2::root_binding(const ExprNode* expr) {
    while (expr != nullptr) {
        if (const auto* member = fast_cast<const MemberExpr*>(expr)) {
            expr = member->m_object;
        } else if (const auto* index = fast_cast<const IndexExpr*>(expr)) {
            expr = index->m_base;
        } else if (const auto* unary = fast_cast<const UnaryExpr*>(expr)) {
            if (unary->m_op != TokenKind::Star) return nullptr;
            expr = unary->m_operand;
        } else if (const auto* id = fast_cast<const IdentifierExpr*>(expr)) {
            return lookup(id->m_identifier);
        } else {
            return nullptr;
        }
    }
    return nullptr;
}

// ---------------------------------------------------------------------------------------------
// Expressions
// ---------------------------------------------------------------------------------------------

void TypeCheckerPass2::check_expression(const ExprNode* expr) {
    if (expr == nullptr) return;

    // Every visited expression gets its type recorded once its operands have been checked (this also
    // runs on the early returns below). The left side of `=` is never visited on its own, so it is recorded here.
    struct RecordType {
        TypeCheckerPass2& m_self;
        const ExprNode* m_expr;
        ~RecordType() {
            if (const auto* assign = fast_cast<const BinaryExpr*>(m_expr); assign != nullptr && is_assignment_token(assign->m_op)) {
                (void)m_self.infer_type(assign->m_lhs);
                m_self.m_expr_types.try_emplace(assign->m_lhs);   // unknown: recorded as such now that it is checked
            }
            (void)m_self.infer_type(m_expr);
            m_self.m_expr_types.try_emplace(m_expr);
        }
    } record_type{*this, expr};

    if (const auto* id = fast_cast<const IdentifierExpr*>(expr)) {
        if (const SymbolBinding* binding = lookup(id->m_identifier)) {
            if (binding->m_narrowed) m_narrowed_reads.insert(id);   // the lowering reads the value (see reads_narrowed)
            if (binding->m_is_pack) {
                const std::string name = name_of(id->m_identifier);
                m_diag.error(expr->m_span, "T0051", "'" + name + "' is a pack of values, not one value: go through it with '@for (x in " + name + ")', count it with '@len(" + name +
                                           ")' or pass it on with '" + name + "...'");
            } else if (binding->m_is_moved) {
                m_diag.error(expr->m_span, "T0051", "use of moved value '" + name_of(id->m_identifier) + "'");
            }
            return;
        }
        if (report_uncaptured(id->m_identifier, expr->m_span)) return;
        if (const VarDeclNode* global = m_pass0.find_global_from(m_namespace, id->m_identifier)) {
            check_access(global, expr->m_span, global->m_kind == BindingKind::Constx ? "constant" : "variable", name_of(id->m_identifier));
            return;
        }
        if (!is_known_name(id->m_identifier) && !is_generic_parameter(id->m_identifier)) {
            // Resolves nowhere: if a variable of this name is declared further down this block, it is a use before its declaration.
            // With strict names, one that is never declared is reported when the body ends (report_undeclared).
            if (!m_unresolved.empty()) m_unresolved.back().push_back({id->m_identifier, expr->m_span, close_name(id->m_identifier)});
            else if (m_strict_names) report_undeclared_name(id->m_identifier, expr->m_span, close_name(id->m_identifier));
        }
    } else if (const auto* spread = fast_cast<const SpreadExpr*>(expr)) {
        const auto* id = fast_cast<const IdentifierExpr*>(spread->m_operand);
        const SymbolBinding* pack = id != nullptr ? lookup(id->m_identifier) : nullptr;
        if (pack == nullptr || !pack->m_is_pack) {
            m_diag.error(spread->m_span, "T0051", "only a pack parameter ('args: Ts...') is passed on with '...'");
            if (pack == nullptr) check_expression(spread->m_operand);
        }
    } else if (const auto* match = fast_cast<const MatchExpr*>(expr)) {
        check_match_expression(match);
    } else if (const auto* lambda = fast_cast<const LambdaExpr*>(expr)) {
        check_lambda(lambda);
    } else if (const auto* path = fast_cast<const PathExpr*>(expr)) {
        SymbolID first = path->m_segments.front();
        const SymbolID module = path->m_decl_module;   // set when an import prefix was removed (`kit::Color::Red`)
        bool known_type = m_pass0.find_class(first, module) != nullptr || m_pass0.find_enum(first, module) != nullptr ||
                          m_pass0.find_blueprint(first) != nullptr || m_pass0.find_interface(first) != nullptr;
        if (!known_type && (m_pass0.is_namespace_from(m_namespace, first) || (path->m_segments.size() >= 2 && m_pass0.is_import_alias(first)))) {
            // `ns::NAME`, `outer::inner::NAME` or `alias::NAME`: a constant or variable of a namespace or an imported module.
            // (A function named this way is checked where it is called.)
            if (const VarDeclNode* global = m_pass0.find_namespace_global(path_segments(path), m_namespace)) {
                std::string text;
                for (SymbolID segment : path->m_segments) text += (text.empty() ? "" : "::") + name_of(segment);
                check_access(global, expr->m_span, global->m_kind == BindingKind::Constx ? "constant" : "variable", text);
            }
            return;
        }
        if (known_type) {
            const DeclNode* type_decl = m_pass0.find_class(first, module);
            if (type_decl == nullptr) type_decl = m_pass0.find_enum(first, module);
            if (type_decl == nullptr) type_decl = m_pass0.find_interface(first);
            if (type_decl == nullptr) type_decl = m_pass0.find_blueprint(first);
            check_access(type_decl, expr->m_span, "type", name_of(first));
        }
        if (path->m_segments.size() == 2) {
            SymbolID second = path->m_segments[1];
            if (const EnumDeclNode* en = m_pass0.find_enum(first, module)) {
                bool found = m_pass0.find_method(first, second, module) != nullptr;
                for (const EnumVariant& variant : en->m_variants) found = found || variant.m_name == second;
                if (!found) {
                    m_diag.error(expr->m_span, "T0051", "enum '" + name_of(first) + "' has no variant or function '" + name_of(second) + "'");
                }
            } else if (const ClassDeclNode* cls = m_pass0.find_class(first, module); cls != nullptr && m_pass0.find_method(first, second, module) == nullptr &&
                       m_pass0.method_overloads(cls, second).empty()) {   /* `Money::parse` of an overloaded static function: the call chooses */
                if (const VarDeclNode* member = m_pass0.find_namespace_global(path_segments(path), m_namespace)) {
                    check_access(member, expr->m_span, member->m_kind == BindingKind::Constx ? "constant" : "static variable", name_of(first) + "::" + name_of(second));
                } else {
                    m_diag.error(expr->m_span, "T0051", "'" + name_of(first) + "' has no function or static variable '" + name_of(second) + "'");
                }
            }
        }
        if (m_strict_names && !known_type && !m_pass0.is_import_alias(first) && !is_generic_parameter(first) &&
            lookup(first) == nullptr && !is_known_name(first)) {
            m_diag.error(expr->m_span, "T0051", "unknown name '" + name_of(first) + "' in qualified path");
        }
    } else if (const auto* lit = fast_cast<const StructLiteralExpr*>(expr)) {
        check_struct_literal(lit);
    } else if (const auto* unary = fast_cast<const UnaryExpr*>(expr)) {
        if (unary->m_op == TokenKind::KwAwait) m_awaited = unary->m_operand;   // `await scope(...)`: the scope call is awaited in place
        check_expression(unary->m_operand);
        if (unary->m_op == TokenKind::Ampersand) {
            // `&x` of an optional: code that gets the address may set it to null. While x is narrowed, `&x` is a reference to its
            // value (`&T`), through which no one can empty it.
            if (const auto* id = fast_cast<const IdentifierExpr*>(unary->m_operand)) {
                if (SymbolBinding* binding = lookup(id->m_identifier); binding != nullptr && !binding->m_narrowed) {
                    binding->m_escaped = true;
                    m_any_escaped = true;
                }
            }
        }
        if (unary->m_op == TokenKind::KwAwait) {
            forget_escaped_narrowing();   // other tasks run meanwhile
            if (m_current_fn == nullptr || !m_current_fn->m_is_async) {
                m_diag.error(unary->m_span, "T0051", "'await' is only allowed inside an 'async fn' (from ordinary code, run a future with 'block_on(...)')");
            }
            if (const StaticType operand = infer_type(unary->m_operand); operand.known() && !future_output(operand)) {
                m_diag.error(unary->m_operand->m_span, "T0051", "'await' needs a future (the call of an async fn, or a value with 'fn poll(this &self, cx: &Context) -> Poll<T>'), and '" +
                                                       describe(operand) + "' is not one");
            }
        }
        if (unary->m_op == TokenKind::Star && infer_type(unary->m_operand).m_kind == StaticType::Kind::Named) {
            // `*it` of a class (an iterator) is `*it.operator*()`: its prefix `operator*` returns a reference to the current element
            if (const CallExpr* call = make_operator_call(unary, unary->m_operand, nullptr, "prefix operator*")) {
                check_call(call);
                const auto* callee = fast_cast<const MemberExpr*>(call->m_callee);
                const ClassDeclNode* cls = receiver_class(unary->m_operand);
                const FunctionDeclNode* method = cls != nullptr && callee != nullptr ? m_pass0.find_method(cls, callee->m_member) : nullptr;
                if (method != nullptr && (method->m_return_type == nullptr || (method->m_return_type->m_kind != TypeNodeKind::Reference &&
                                                                               method->m_return_type->m_kind != TypeNodeKind::Pointer))) {
                    m_diag.error(unary->m_span, "T0051", "the prefix 'operator*' of '" + name_of(cls->m_name) + "' must return a reference (&T) to the current element");
                }
                return;
            }
            if (const ClassDeclNode* cls = receiver_class(unary->m_operand)) {
                m_diag.error(unary->m_span, "T0051", "'" + name_of(cls->m_name) + "' has no prefix 'operator*' (fn operator*(this &self) -> &T), so '*' cannot dereference it");
                return;
            }
        }
        if (unary->m_op == TokenKind::PlusPlus || unary->m_op == TokenKind::MinusMinus) {
            check_step(unary);
            return;
        }
        if (unary->m_op == TokenKind::Star) require_non_null(unary->m_operand, unary->m_span);
        if (unary->m_op == TokenKind::Bang || unary->m_op == TokenKind::Tilde) {
            const StaticType operand = infer_type(unary->m_operand);   // unknown (a generic parameter): checked after instantiation
            if (unary->m_op == TokenKind::Bang && operand.is_numeric()) {
                m_diag.error(expr->m_span, "T0051", "'!' needs a 'bool', found '" + describe(operand) + "': compare with '== 0'" +
                                               (operand.m_kind == StaticType::Kind::Int ? ", or write '~' to flip the bits" : ""));
            } else if (unary->m_op == TokenKind::Tilde && operand.known() && operand.m_kind != StaticType::Kind::Int && !operand.m_simd) {
                m_diag.error(expr->m_span, "T0051", "'~' flips the bits of an integer, found '" + describe(operand) + "'" +
                                               (operand.m_kind == StaticType::Kind::Bool ? ": write '!' for logical not" : ""));
            }
        }
    } else if (const auto* binary = fast_cast<const BinaryExpr*>(expr)) {
        const bool overloadable = binary->m_op != TokenKind::Equal && binary->m_op != TokenKind::AmpAmp && binary->m_op != TokenKind::PipePipe;
        bool lhs_checked = false;
        if (overloadable) {
            // An operator on a class is a call of its `operator<op>` method: `a + b` is `a.operator+(b)`, `a += b` is `a.operator+=(b)`.
            const size_t errors_before = m_diag.error_count();
            check_expression(binary->m_lhs);
            lhs_checked = true;
            if (m_diag.error_count() == errors_before) {
                const std::string name = "operator" + std::string(token_kind_to_str(binary->m_op));
                if (const CallExpr* call = make_operator_call(binary, binary->m_lhs, binary->m_rhs, name)) {
                    check_call(call);
                    return;
                }
            }
        }
        if (binary->m_op == TokenKind::Tilde) {
            if (!lhs_checked) check_expression(binary->m_lhs);
            check_expression(binary->m_rhs);
            m_diag.error(binary->m_span, "T0047", "binary '~' is only for compile-time version requirement checks (for example '@if (@version(\"kit\") ~ \"^2.1\")')");
            return;
        }
        if (binary->m_op == TokenKind::Equal) {
            check_assignment(binary);
        } else if (is_assignment_token(binary->m_op)) {
            // `a += b` of a built-in type reads `a` and writes it.
            check_assignment(binary);
        } else if (binary->m_op == TokenKind::AmpAmp || binary->m_op == TokenKind::PipePipe) {
            // `a && a.ready`: the right operand only runs when the left one was true (`||`: false).
            check_expression(binary->m_lhs);
            std::vector<SymbolID> holds_value;
            collect_narrowing(binary->m_lhs, binary->m_op == TokenKind::AmpAmp, holds_value);
            const size_t mark = m_narrow_log.size();
            narrow(holds_value);
            check_expression(binary->m_rhs);
            unnarrow_to(mark);
            check_operands(binary);
        } else {
            if (!lhs_checked) check_expression(binary->m_lhs);
            check_expression(binary->m_rhs);
            check_operands(binary);
        }
    } else if (const auto* cast = fast_cast<const CastExpr*>(expr)) {
        check_expression(cast->m_operand);
        check_type_access(cast->m_target, cast->m_span);
        check_type_expressions(cast->m_target);
        if (!check_enum_cast(cast) && cast->m_cast_kind != CastKind::Unchecked) check_named_cast(cast);
    } else if (const auto* member = fast_cast<const MemberExpr*>(expr)) {
        // the object first: its type is recorded once, and `ps[0]` has one only after its `operator[]` call is made
        check_member_access(member);
        check_pointer_member(member);
    } else if (const auto* index = fast_cast<const IndexExpr*>(expr)) {
        if (is_pack_value(index->m_base)) {   // `args[0]`: one value of the pack, with the pack's type here
            check_pack_index(index->m_index, name_of(fast_cast<const IdentifierExpr*>(index->m_base)->m_identifier));
            return;
        }
        const size_t errors_before = m_diag.error_count();
        check_expression(index->m_base);
        if (m_diag.error_count() == errors_before) {
            if (const CallExpr* call = make_operator_call(index, index->m_base, index->m_index, "operator[]")) {
                check_call(call);   // `a[i]` of a class is `*a.operator[](i)`
                return;
            }
        }
        check_expression(index->m_index);
        StaticType held = infer_type(index->m_base);
        while (held.m_kind == StaticType::Kind::Reference && held.m_pointee) held = StaticType(*held.m_pointee);
        if (held.m_kind == StaticType::Kind::Array) {
            // an array index is an integer; a constant one is checked here, any other when the program runs
            const StaticType position = infer_type(index->m_index);
            if (position.known() && position.m_kind != StaticType::Kind::Int) {
                m_diag.error(index->m_index->m_span, "T0051", "an array index is an integer, found '" + describe(position) + "'");
            } else if (held.m_length != 0 && may_be_constant(index->m_index)) {
                const ConstTable constants = visible_constants();
                const ConstEvaluator evaluator(constants, m_diag, m_pass0.target().m_pointer_width, m_namespace, &m_pass0.const_functions());
                if (const auto value = evaluator.evaluate(index->m_index, /*report=*/false); value && value->m_kind == ConstValue::Kind::Int) {
                    const bool negative = !value->m_unsigned && value->m_int < 0;
                    if (negative || value->m_wide || static_cast<uint64_t>(value->m_int) >= held.m_length) {
                        m_diag.error(index->m_index->m_span, "T0051", "index " + (value->m_wide ? std::string("(128-bit)") : negative ? std::to_string(value->m_int)
                                                                       : std::to_string(static_cast<uint64_t>(value->m_int))) + " is past the end of '" + describe(held) +
                                                                 "' (indexes go from 0 to " + std::to_string(held.m_length - 1) + ")");
                    }
                }
            }
            return;
        }
        require_non_null(index->m_base, index->m_span);
    } else if (const auto* call = fast_cast<const CallExpr*>(expr)) {
        const bool awaited = m_awaited == call;   // read first: the arguments may hold awaits of their own
        check_call(call);
        check_spawn_borrow(call, awaited);        // after the call: its arguments are bound (a method call among them)
    } else if (const auto* pick = fast_cast<const IntrinsicCallExpr*>(expr); pick != nullptr && pick->m_type == nullptr && pick->m_args.size() == 3 &&
                                                                             text_of(pick->m_name) == "?:") {
        check_choice(pick);
    } else if (const auto* must = fast_cast<const IntrinsicCallExpr*>(expr); must != nullptr && must->m_type == nullptr && must->m_args.size() == 1 &&
                                                                             text_of(must->m_name) == "!") {
        check_must_unwrap(must);
    } else if (const auto* contract = fast_cast<const IntrinsicCallExpr*>(expr); contract != nullptr && contract->m_type == nullptr && contract->m_args.size() == 2 &&
                                                                                 text_of(contract->m_name) == "contract check") {
        check_contract(contract);
    } else if (const auto* intrinsic = fast_cast<const IntrinsicCallExpr*>(expr)) {
        // a write through a pointer, once its arguments are checked
        struct WriteThrough {
            TypeCheckerPass2& m_self;
            bool m_on;
            ~WriteThrough() { if (m_on) m_self.forget_escaped_narrowing(); }
        } write_through{*this, text_of(intrinsic->m_name) == "ptr_write" || text_of(intrinsic->m_name) == "drop_in_place"};
        if (intrinsic->m_type != nullptr) {   // @size_of<T>(), @declval<T>()
            check_type_access(intrinsic->m_type, intrinsic->m_span);
            check_type_expressions(intrinsic->m_type);
            if (m_unevaluated == 0 && text_of(intrinsic->m_name) == "declval") {
                m_diag.error(intrinsic->m_span, "T0051", "'@declval<T>()' only stands for a value inside '@type_of(...)', '@ref_type_of(...)' or a ruleset "
                                                "requirement, where nothing is evaluated");
            }
        }
        for (const ExprNode* arg : intrinsic->m_args) {
            // Reflection such as &field_count(T) takes type names, which are not value expressions.
            const bool list = intrinsic->m_type == nullptr && (text_of(intrinsic->m_name) == "{}" || text_of(intrinsic->m_name) == "tuple");
            if (!list && (fast_cast<const IdentifierExpr*>(arg) != nullptr || fast_cast<const PathExpr*>(arg) != nullptr)) continue;
            check_expression(arg);
        }
        if (intrinsic->m_type == nullptr && text_of(intrinsic->m_name) == "len") check_pack_length(intrinsic);
        if (intrinsic->m_type == nullptr && text_of(intrinsic->m_name) == "unreachable") {
            m_diag.error(intrinsic->m_span, "T0051", "'@unreachable()' gives no value: it is a statement of its own ('@unreachable();') or the whole value of a match arm ('_ => @unreachable()')");
        }
        check_reflection_intrinsic(intrinsic);
        if (intrinsic->m_type != nullptr && text_of(intrinsic->m_name) == "slice") check_slice(intrinsic);
    }
}

void TypeCheckerPass2::check_c_variadic_argument(const ExprNode* value, std::string_view display_name) {
    // C passes only scalars through `...`: an integer, a float, a bool or a pointer (a string literal is a `*const u8` there)
    if (fast_cast<const StringLiteralExpr*>(value) != nullptr || fast_cast<const IntegerLiteralExpr*>(value) != nullptr ||
        fast_cast<const FloatLiteralExpr*>(value) != nullptr || fast_cast<const BooleanLiteralExpr*>(value) != nullptr) {
        return;
    }
    const StaticType type = infer_type(value);
    using Kind = StaticType::Kind;
    if (!type.known() || type.m_kind == Kind::Int || type.m_kind == Kind::Float || type.m_kind == Kind::Bool || type.m_kind == Kind::Pointer) return;
    m_diag.error(value->m_span, "T0052", "an argument for the '...' of the C function '" + std::string(display_name) + "' is an integer, a float, a bool or a pointer, not '" +
                                describe(type) + "'");
}

void TypeCheckerPass2::check_pack_length(const IntrinsicCallExpr* intrinsic) {
    // `@len(args)` or `@len(Ts)`: how many values the pack holds, a constant of each instance
    const auto* id = intrinsic->m_args.size() == 1 ? fast_cast<const IdentifierExpr*>(intrinsic->m_args[0]) : nullptr;
    bool pack = false;
    if (id != nullptr) {
        if (const SymbolBinding* binding = lookup(id->m_identifier)) {
            pack = binding->m_is_pack;
        } else if (m_current_fn != nullptr) {
            for (const GenericParam& param : m_current_fn->m_type_params) pack = pack || (param.m_pack && param.m_name == id->m_identifier);
        }
    }
    if (!pack) m_diag.error(intrinsic->m_span, "T0053", "'@len' takes a pack: a pack parameter ('@len(args)') or a type pack ('@len(Ts)')");
}

bool TypeCheckerPass2::is_pack_value(const ExprNode* expr) {
    const auto* id = fast_cast<const IdentifierExpr*>(expr);
    const SymbolBinding* binding = id != nullptr ? lookup(id->m_identifier) : nullptr;
    return binding != nullptr && binding->m_is_pack;
}

void TypeCheckerPass2::check_pack_index(const ExprNode* index, std::string_view pack) {
    const std::string name(pack);
    if (!may_be_constant(index)) {
        m_diag.error(index->m_span, "T0082", "the index of a pack element is a constant ('" + name + "[0]'): each element has a type of its own, so it is chosen when the program is compiled");
        return;
    }
    check_expression(index);
    const ConstTable constants = visible_constants();
    const ConstEvaluator evaluator(constants, m_diag, m_pass0.target().m_pointer_width, m_namespace, &m_pass0.const_functions());
    const auto value = evaluator.evaluate(index, /*report=*/false);
    if (!value.has_value() || value->m_kind != ConstValue::Kind::Int) {
        m_diag.error(index->m_span, "T0082", "the index of a pack element is a constant integer ('" + name + "[0]')");
    } else if (!value->m_unsigned && value->m_int < 0) {
        m_diag.error(index->m_span, "T0082", "the index " + std::to_string(value->m_int) + " of '" + name + "' is negative: the first element is '" + name + "[0]'");
    } else {
        m_pack_indexes[index] = value->m_wide ? UINT64_MAX : static_cast<uint64_t>(value->m_int);
    }
}

void TypeCheckerPass2::check_slice(const IntrinsicCallExpr* intrinsic) {
    if (intrinsic->m_args.size() != 1) {
        m_diag.error(intrinsic->m_span, "T0054", "'@slice' takes one argument: the derived object, e.g. @slice<Animal>(dog)");
        return;
    }
    const StaticType target = static_type_of(intrinsic->m_type);
    StaticType given = infer_type(intrinsic->m_args.front());
    if (!given.known() || target.m_kind != StaticType::Kind::Named) return;
    if (given.is_view() && given.m_pointee) given = StaticType(*given.m_pointee);   // a reference to a derived object is read through
    if (given.m_kind != StaticType::Kind::Named) return;
    if (given.same_nominal(target)) return;
    int depth = 0;
    for (const ClassDeclNode* cls = m_pass0.find_class(given.m_name, given.m_module); cls != nullptr && depth < 64; cls = m_pass0.base_class(cls), ++depth) {
        if (cls->m_name == target.m_name) return;
    }
    if (m_pass0.find_class(given.m_name, given.m_module) != nullptr) {
        m_diag.error(intrinsic->m_span, "T0054", "'" + name_of(given.m_name) + "' does not derive from '" + name_of(target.m_name) + "'");
    }
}

void TypeCheckerPass2::check_member_access(const MemberExpr* member) {
    check_expression(member->m_object);
    require_non_null(member->m_object, member->m_span);
    if (const SymbolID param = generic_parameter_of(member->m_object); param != INVALID_SYMBOL_ID) {
        check_bound_use(param, member->m_member, BoundUse::Field, member->m_span);   // `x.cap` with `x: T`: a field its bounds require
        return;
    }
    if (const StaticType object_type = infer_type(member->m_object); object_type.m_kind == StaticType::Kind::Tuple ||
        (object_type.is_view() && object_type.m_pointee && object_type.m_pointee->m_kind == StaticType::Kind::Tuple)) {
        // `t.1`: an element by position, within the tuple's size
        const StaticType& tuple = object_type.m_kind == StaticType::Kind::Tuple ? object_type : *object_type.m_pointee;
        const std::string name = name_of(member->m_member);
        if (const auto* hidden = fast_cast<const IdentifierExpr*>(member->m_object); hidden != nullptr && name_of(hidden->m_identifier).starts_with("<take ")) {
            return;   // a structured binding's own read: check_binding reported a wrong count or shape
        }
        if (name.empty() || name.find_first_not_of("0123456789") != std::string::npos) {
            m_diag.error(member->m_span, "T0055", "a tuple has no field '" + name + "': its elements are '.0' to '." + std::to_string(tuple.m_params.size() - 1) + "'");
        } else if (std::stoul(name) >= tuple.m_params.size()) {
            m_diag.error(member->m_span, "T0055", "the tuple '" + describe(tuple) + "' has " + std::to_string(tuple.m_params.size()) + " elements: '." + name +
                                             "' is past the last ('." + std::to_string(tuple.m_params.size() - 1) + "')");
        }
        return;
    }
    const ExprNode* named = member->m_object;   // a variable, or the pointer variable of `(*p).x`
    if (const auto* deref = fast_cast<const UnaryExpr*>(named); deref != nullptr && deref->m_op == TokenKind::Star) named = deref->m_operand;
    const auto* object = fast_cast<const IdentifierExpr*>(named);
    const SymbolBinding* binding = object != nullptr ? lookup(object->m_identifier) : nullptr;
    // A plain variable names its class; any other object (`a.b.id`, `make().id`, `(*p).id`, a global) takes it from the types it is
    // made of, so a private field cannot be reached through a longer path. Only a variable's class is sure enough to say "no field".
    const ClassDeclNode* cls = binding != nullptr ? class_of_binding(*binding) : receiver_class(member->m_object);
    if (cls == nullptr || cls->m_fields.empty()) return;
    for (const ClassDeclNode* holder = cls; holder != nullptr && holder->m_fields.size() > 0; holder = m_pass0.base_class(holder)) {
        for (const ParameterDecl& field : holder->m_fields) {
            if (field.m_name == member->m_member) {
                check_field_access(holder, field, member->m_span);
                return;
            }
        }
        if (holder->m_base == nullptr || m_pass0.base_class(holder) == holder) break;
    }
    const bool tuple_binding_read = object != nullptr && name_of(object->m_identifier).starts_with("<take ") &&
                                    name_of(member->m_member).find_first_not_of("0123456789") == std::string::npos;   // `var (a, b) = point;`: reported by check_binding
    if (binding != nullptr && !tuple_binding_read) m_diag.error(member->m_span, "T0055", "'" + name_of(cls->m_name) + "' has no field '" + name_of(member->m_member) + "'");
}

const FunctionDeclNode* list_constructor(const ClassDeclNode* cls) {
    if (cls == nullptr) return nullptr;
    for (const FunctionDeclNode* method : cls->m_methods) {
        if (!method->m_is_ctor || name_of(method->m_name) != "~From" || method->m_params.size() != 1) continue;
        const TypeNode* items = method->m_params.front().m_type;
        if (items != nullptr && items->m_kind == TypeNodeKind::Path && !items->m_path.empty() && name_of(items->m_path.back()) == "InitList" &&
            items->m_generic_args.size() == 1) return method;
    }
    return nullptr;
}

std::vector<const FunctionDeclNode*> conversions(const ClassDeclNode* cls) {
    std::vector<const FunctionDeclNode*> found;
    if (cls == nullptr) return found;
    for (const FunctionDeclNode* method : cls->m_methods) {
        if (method->m_is_ctor && method->m_params.size() == 1 && name_of(method->m_name).starts_with("~From<")) found.push_back(method);
    }
    return found;
}

bool TypeCheckerPass2::check_list(const PathExpr* path, const IntrinsicCallExpr* items) {
    const ClassDeclNode* cls = path->m_segments.size() == 2 ? m_pass0.find_class(path->m_segments[0], path->m_decl_module) : nullptr;
    const FunctionDeclNode* ctor = list_constructor(cls);
    if (ctor == nullptr) {
        for (const ExprNode* value : items->m_args) check_expression(value);
        const std::string type = name_of(path->m_segments[path->m_segments.size() - 2]);
        std::string constructors;
        if (cls != nullptr) {
            for (const FunctionDeclNode* method : cls->m_methods) {
                if (method->m_is_ctor) constructors += (constructors.empty() ? "" : ", ") + name_of(method->m_name);
            }
        }
        m_diag.error(items->m_span, "T0056", "'" + type + "' cannot be built from a list of values: it has no constructor '~From<InitList<T>>(this &out self, items: InitList<T>)'; " +
                                    (constructors.empty() ? "name the fields: '" + type + " { .field = value }'" : "use one of its constructors (" + constructors + ")"));
        return false;
    }
    // the element type: written in the constructor, or one of the type arguments written before the braces
    const TypeNode* element = ctor->m_params.front().m_type->m_generic_args.front().m_type;
    if (element == nullptr) return true;
    if (!cls->m_type_params.empty()) {
        if (element->m_kind != TypeNodeKind::Path || element->m_path.size() != 1) return true;   // checked in each instance
        size_t index = 0;
        while (index < cls->m_type_params.size() && cls->m_type_params[index].m_name != element->m_path[0]) ++index;
        if (index < cls->m_type_params.size()) {
            if (index >= path->m_generic_args.size() || path->m_generic_args[index].m_type == nullptr) return true;
            element = path->m_generic_args[index].m_type;
        }
    }
    const StaticType type = static_type_of(element);
    const ConstTable constants = visible_constants();
    const ConstEvaluator evaluator(constants, m_diag, m_pass0.target().m_pointer_width, m_namespace, &m_pass0.const_functions());
    for (size_t i = 0; i < items->m_args.size(); ++i) {
        const ExprNode* item = items->m_args[i];
        const auto errors = m_diag.error_count();
        if (fast_cast<const CastExpr*>(item) == nullptr) {   // as for a variable: an explicit cast may wrap
            if (const auto value = evaluator.evaluate(item, /*report=*/false)) check_const_fits_type(element, *value, item->m_span, "list element");
        }
        if (m_diag.error_count() == errors) check_assignable(type, item, "value " + std::to_string(i + 1) + " of the list");
    }
    return true;
}

void TypeCheckerPass2::check_struct_literal(const StructLiteralExpr* lit) {
    if (lit->m_type == nullptr) {
        // `{ ... }` without a type takes the type of the place it goes to (a list element, an argument, an assignment, a `return`):
        // the lowering knows it, also inside generic code, and checks the braces against it there
        for (const FieldInit& field : lit->m_fields) check_expression(field.m_value);
        for (const ExprNode* value : lit->m_values) check_expression(value);
        return;
    }
    if (lit->m_type->m_kind == TypeNodeKind::Array) {
        // `@list(3, 1, 4)`: braces with the type `[@type_of(v); N]`; the lowering fits each value to the element type
        check_type_expressions(lit->m_type);
        for (const ExprNode* value : lit->m_values) check_expression(value);
        return;
    }
    check_type_access(lit->m_type, lit->m_span);
    SymbolID type_name = nominal_name(lit->m_type);
    const ClassDeclNode* cls = type_name != INVALID_SYMBOL_ID ? m_pass0.find_class(type_name, lit->m_type->m_decl_module) : nullptr;
    if (cls != nullptr && lit->m_list != nullptr && list_constructor(cls) != nullptr) {   // a type with a list constructor: the braces are its list
        check_expression(lit->m_list);
        return;
    }
    for (const FieldInit& field : lit->m_fields) check_expression(field.m_value);
    for (const ExprNode* value : lit->m_values) check_expression(value);
    if (cls == nullptr) return;
    const std::string type = name_of(cls->m_name);

    // Braces fill the fields of a type without constructors. A type with constructors keeps its invariants by being built through them:
    // only its own code fills its fields, or code that sees its `@implicit ctor ~fields;`. A type with a destructor: only its own code.
    if (!fields_by_braces(cls)) {
        std::string constructors;
        for (const FunctionDeclNode* method : cls->m_methods) {
            if (method->m_is_ctor) constructors += (constructors.empty() ? "" : ", ") + name_of(method->m_name);
        }
        if (!lit->m_values.empty()) {
            m_diag.error(lit->m_span, "T0057", "'" + type + "' cannot be built from values in braces: it has constructors (" + constructors +
                                      ") and no list constructor '~From<InitList<T>>'");
        } else {
            m_diag.error(lit->m_span, "T0057", "'" + type + "' is built by its constructors (" + constructors + "), not by braces; '@implicit ctor ~fields;' in '" + type +
                                      "' lets braces fill its fields");
        }
        return;
    }
    if (!is_own_code(cls) && std::ranges::any_of(cls->m_methods, [](const FunctionDeclNode* method) { return method->m_is_dtor; })) {
        m_diag.error(lit->m_span, "T0057", "'" + type + "' has a destructor, so it can only be built by its own code: braces are not allowed here");
        return;
    }
    const auto may_be_left_out = [](const ParameterDecl& field) {
        // an optional field starts out as `null`; a field with `requires` exists only in some instances
        return (field.m_type != nullptr && field.m_type->m_kind == TypeNodeKind::Optional) || field.m_where != nullptr;
    };

    if (!lit->m_values.empty()) {
        // `{ 1, "hello" }`: the values fill the fields in order (the base `super` first), so every field must be visible here
        std::string hidden;
        for (const ParameterDecl& field : cls->m_fields) {
            if (!sees_field(cls, field)) hidden += (hidden.empty() ? "'" : ", '") + name_of(field.m_name) + "'";
        }
        if (!hidden.empty()) {
            m_diag.error(lit->m_span, "T0057", "values in braces fill every field of '" + type + "' in order, and this code cannot see " + hidden +
                                      ": name the fields ('{ .field = value }') or give '" + type + "' a constructor");
            return;
        }
        const bool has_where = std::ranges::any_of(cls->m_fields, [](const ParameterDecl& field) { return field.m_where != nullptr; });
        if (lit->m_values.size() > cls->m_fields.size() && !has_where) {
            m_diag.error(lit->m_values[cls->m_fields.size()]->m_span, "T0057", "'" + type + "' has " + std::to_string(cls->m_fields.size()) + " field" +
                                                                     (cls->m_fields.size() == 1 ? "" : "s") + ", but the braces hold " +
                                                                     std::to_string(lit->m_values.size()) + " values");
            return;
        }
        for (size_t i = lit->m_values.size(); i < cls->m_fields.size(); ++i) {
            if (may_be_left_out(cls->m_fields[i])) continue;
            m_diag.error(lit->m_span, "T0057", "missing value for field '" + name_of(cls->m_fields[i].m_name) + "' of '" + type + "' (values fill the fields in order)");
            return;
        }
        if (!cls->m_type_params.empty() || has_where) return;   // checked in each instance
        for (size_t i = 0; i < lit->m_values.size(); ++i) {
            const ParameterDecl& field = cls->m_fields[i];
            check_assignable(static_type_of(field.m_type), lit->m_values[i], "value " + std::to_string(i + 1) + " (field '" + name_of(field.m_name) + "')");
        }
        return;
    }

    std::set<SymbolID> provided;
    for (const FieldInit& init : lit->m_fields) {
        bool exists = false;
        for (const ParameterDecl& field : cls->m_fields) {
            if (field.m_name != init.m_name) continue;
            exists = true;
            check_field_access(cls, field, init.m_span);
        }
        if (!exists) {
            m_diag.error(init.m_span, "T0057", "'" + type + "' has no field '" + name_of(init.m_name) + "'");
        } else if (!provided.insert(init.m_name).second) {
            m_diag.error(init.m_span, "T0057", "field '" + name_of(init.m_name) + "' is initialized more than once");
        } else if (cls->m_type_params.empty()) {
            for (const ParameterDecl& field : cls->m_fields) {
                if (field.m_name == init.m_name) {
                    check_assignable(static_type_of(field.m_type), init.m_value, "initializer of field '" + name_of(field.m_name) + "'");
                }
            }
        }
    }
    for (const ParameterDecl& field : cls->m_fields) {
        if (!provided.contains(field.m_name) && !may_be_left_out(field)) {
            m_diag.error(lit->m_span, "T0057", "missing initializer for field '" + name_of(field.m_name) + "' of '" + type + "'");
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Assignment and mutability
// ---------------------------------------------------------------------------------------------

void TypeCheckerPass2::check_mutation_target(const ExprNode* target, SourceSpan span) {
    // `self.hits = n`, `self.cache[k] = v`, `self.stats.count = n` inside a `mut` field: changeable through a const object. The walk
    // stops at a reference or pointer on the way: past it, that view's `const` decides.
    for (const ExprNode* part = target;;) {
        if (const auto* member = fast_cast<const MemberExpr*>(part)) {
            if (is_mut_field(member)) return;
            if (infer_type(member->m_object).is_view()) break;
            part = member->m_object;
        } else if (const auto* index = fast_cast<const IndexExpr*>(part); index != nullptr && receiver_class(index->m_base) != nullptr &&
                                                                                !infer_type(index->m_base).is_view() && infer_type(index->m_base).m_kind != StaticType::Kind::Pointer) {
            part = index->m_base;   // an element of a class value (`operator[]`): it is as changeable as the value
        } else {
            break;
        }
    }
    // `*it = x`, `it[n] = x`, `(*it).f = x` of an iterator whose operator takes `this &const self`: like a `const` pointer, the
    // binding's `const` does not matter; the operator's result decides (`&T` writes, `&const T` does not)
    const ExprNode* place = target;
    while (const auto* member = fast_cast<const MemberExpr*>(place)) place = member->m_object;
    const ExprNode* holder = nullptr;
    std::string_view operator_name;
    if (const auto* unary = fast_cast<const UnaryExpr*>(place); unary != nullptr && unary->m_op == TokenKind::Star) {
        holder = unary->m_operand;
        operator_name = "prefix operator*";
    } else if (const auto* index = fast_cast<const IndexExpr*>(place)) {
        holder = index->m_base;
        operator_name = "operator[]";
    }
    if (holder != nullptr && infer_type(holder).m_kind != StaticType::Kind::Pointer && !infer_type(holder).is_view()) {
        const ClassDeclNode* cls = receiver_class(holder);
        const FunctionDeclNode* method = cls != nullptr ? m_pass0.find_method(cls, StringInterner::get().intern(std::string(operator_name))) : nullptr;
        if (method != nullptr && method->m_receiver.m_kind == ReceiverKind::ByConstRef) {
            if (method->m_return_type != nullptr && method->m_return_type->is_const_view()) {
                m_diag.error(span, "T0058", "cannot assign through '" + name_of(cls->m_name) + "': its '" + std::string(operator_name == "operator[]" ? "[]" : "*") +
                                       "' gives a read-only reference ('&const')");
            }
            return;
        }
    }
    if (const auto* index = fast_cast<const IndexExpr*>(target); index != nullptr && fast_cast<const CallExpr*>(index->m_base) != nullptr) {
        // `a.data()[0] = x`: the pointer the call returns decides
        if (const StaticType view = infer_type(index->m_base); view.m_kind == StaticType::Kind::Pointer && view.m_const) {
            m_diag.error(span, "T0058", "cannot assign through a const reference or pointer returned by a call");
            return;
        }
    }
    const SymbolBinding* root = root_binding(target);
    if (root == nullptr) {
        // `*call() = x`: the reference or pointer the call returns decides (`&auto T` of a const object is `&const T`)
        if (const auto* unary = fast_cast<const UnaryExpr*>(target); unary != nullptr && unary->m_op == TokenKind::Star) {
            if (const StaticType view = infer_type(unary->m_operand); view.is_view() && view.m_const) {
                m_diag.error(span, "T0058", "cannot assign through a const reference or pointer returned by a call");
            }
        }
        return;
    }
    std::string root_name = name_of(root->m_name);
    if (root->m_is_view) {
        // Writing through a reference or pointer depends on the view's constness only.
        if (root->m_is_const_view) {
            m_diag.error(span, "T0058", "cannot assign through '" + root_name + "': it is a const reference or pointer");
        }
    } else if (root->m_binding_kind != BindingKind::Mutable && !(fast_cast<const UnaryExpr*>(place) != nullptr &&
                                                                   fast_cast<const UnaryExpr*>(place)->m_op == TokenKind::Star)) {
        // (`(*p).f = x` writes where `p` points, not to `p`: a `const p` whose pointer type was not inferred, in generic code, is
        // still a pointer; the operand of `*` cannot be a plain value)
        m_diag.error(span, "T0058", "cannot assign through '" + root_name + "': it is an immutable binding" +
                           (root->m_binding_kind == BindingKind::Constx ? " (constx)" : " (declared with 'const')"));
    }
}

void TypeCheckerPass2::check_assignment(const BinaryExpr* assign) {
    const ExprNode* lhs = assign->m_lhs;
    // The right-hand side is evaluated first, so `x = x + 1` never sees the new `x`.
    if (assign->m_op == TokenKind::Equal) mark_typed_place(assign->m_rhs);   // the place's type tells a result-only type argument
    check_expression(assign->m_rhs);
    if (assign->m_op == TokenKind::Equal) check_lambda_store(lhs, assign->m_rhs);
    if (fast_cast<const IdentifierExpr*>(lhs) == nullptr) {
        // `*p = v`, `p.x = v` through a pointer or reference, a place a call returned: it may be an escaped variable
        bool through = false;
        const ExprNode* place = lhs;
        while (place != nullptr && !through) {
            if (const auto* member = fast_cast<const MemberExpr*>(place)) place = member->m_object;
            else if (const auto* index = fast_cast<const IndexExpr*>(place)) place = index->m_base;
            else if (const auto* unary = fast_cast<const UnaryExpr*>(place); unary != nullptr && unary->m_op == TokenKind::Star) through = true;
            else break;
        }
        if (!through) {
            const auto* root = fast_cast<const IdentifierExpr*>(place);
            const SymbolBinding* binding = root != nullptr ? lookup(root->m_identifier) : nullptr;
            through = binding == nullptr || binding->m_is_view;
        }
        if (through) forget_escaped_narrowing();
    }

    if (assign->m_op == TokenKind::PlusEqual || assign->m_op == TokenKind::MinusEqual) {
        // `p += n` / `p -= n` on a pointer: `p = p + n`, moved by n elements
        if (const StaticType target = infer_type(lhs); target.m_kind == StaticType::Kind::Pointer) {
            check_expression(lhs);
            const auto* id = fast_cast<const IdentifierExpr*>(lhs);
            if (const SymbolBinding* binding = id != nullptr ? lookup(id->m_identifier) : nullptr) {
                if (binding->m_binding_kind == BindingKind::Constx) {
                    m_diag.error(lhs->m_span, "T0059", "cannot assign to constant '" + name_of(id->m_identifier) + "'");
                } else if (binding->m_binding_kind == BindingKind::Immutable) {
                    m_diag.error(lhs->m_span, "T0059", "cannot assign twice to immutable binding '" + name_of(id->m_identifier) + "' (declared with 'const')");
                }
            } else {
                check_mutation_target(lhs, lhs->m_span);
            }
            check_pointer_arithmetic(assign, target, infer_type(assign->m_rhs));
            return;
        }
    }

    if (const auto* id = fast_cast<const IdentifierExpr*>(lhs)) {
        SymbolID name = id->m_identifier;
        if (SymbolBinding* binding = lookup(name)) {
            if (binding->m_binding_kind == BindingKind::Constx) {
                m_diag.error(lhs->m_span, "T0059", "cannot assign to constant '" + name_of(name) + "'");
            } else if (binding->m_binding_kind == BindingKind::Immutable) {
                m_diag.error(lhs->m_span, "T0059", "cannot assign twice to immutable binding '" + name_of(name) +
                                          "' (declared with 'const')");
            } else {
                binding->m_is_moved = false; // assignment re-initializes a moved-from variable
                binding->m_lambda = fast_cast<const LambdaExpr*>(assign->m_rhs); // parameter names are known only for the latest lambda
                check_assignable(binding->m_static_type, assign->m_rhs, "assignment to '" + name_of(name) + "'");
                if (binding->m_static_type.is_optional()) {
                    // What was just stored decides whether the variable holds a value from here on.
                    const StaticType stored = infer_type(assign->m_rhs);
                    kill_narrowing(name);
                    if (stored.known() && stored.m_kind != StaticType::Kind::Null && !stored.is_optional()) narrow({name});
                }
            }
            return;
        }
        if (report_uncaptured(name, lhs->m_span)) return;
        if (const VarDeclNode* global = m_pass0.find_global_from(m_namespace, name)) {
            check_access(global, lhs->m_span, "variable", name_of(name));
            if (global->m_kind != BindingKind::Mutable) {
                m_diag.error(lhs->m_span, "T0059", "cannot assign to " +
                                          std::string(global->m_kind == BindingKind::Constx ? "constant" : "immutable binding") +
                                          " '" + name_of(name) + "'");
            } else {
                check_assignable(static_type_of(global->m_type), assign->m_rhs, "assignment to '" + name_of(name) + "'");
            }
            return;
        }
        if (is_known_name(name)) {
            m_diag.error(lhs->m_span, "T0059", "cannot assign to '" + name_of(name) + "': it is not a variable");
            return;
        }

        // A variable is declared with `var` (or `const`); assigning to a name that is not declared is an error.
        m_diag.error(lhs->m_span, "T0059", "'" + name_of(name) + "' is not declared; declare it with `var " + name_of(name) + " = ...;`");
        return;
    }

    if (const auto* path = fast_cast<const PathExpr*>(lhs)) {
        // `Counter::count = 3;` or `limits::depth = 3;`: a static variable or a variable of a namespace.
        if (const VarDeclNode* global = m_pass0.find_namespace_global(path_segments(path), m_namespace)) {
            check_expression(lhs);
            std::string text;
            for (SymbolID segment : path->m_segments) text += (text.empty() ? "" : "::") + name_of(segment);
            if (global->m_kind != BindingKind::Mutable) {
                m_diag.error(lhs->m_span, "T0059", "cannot assign to " + std::string(global->m_kind == BindingKind::Constx ? "constant" : "immutable binding") + " '" + text + "'");
            } else {
                check_assignable(static_type_of(global->m_type), assign->m_rhs, "assignment to '" + text + "'");
            }
            return;
        }
    }
    bool is_place = fast_cast<const MemberExpr*>(lhs) != nullptr || fast_cast<const IndexExpr*>(lhs) != nullptr;
    if (const auto* unary = fast_cast<const UnaryExpr*>(lhs)) is_place = unary->m_op == TokenKind::Star;
    if (!is_place) {
        m_diag.error(lhs->m_span, "T0059", "left-hand side of assignment is not assignable");
        return;
    }
    check_expression(lhs);
    check_mutation_target(lhs, lhs->m_span);
    check_assignable(infer_type(lhs), assign->m_rhs, "assignment");
}

// ---------------------------------------------------------------------------------------------
// Calls
// ---------------------------------------------------------------------------------------------

const ResolvedCall* TypeCheckerPass2::find_resolved_call(const CallExpr* call) const {
    auto it = m_resolved_call_index.find(call);
    return it == m_resolved_call_index.end() ? nullptr : &m_resolved_calls[it->second];
}

namespace {
    /// Why `spec` does not suit a value of `type`, or empty. Only the types the formatter knows are judged: a type that formats itself
    /// (`formatTo`) reads the spec its own way.
    std::string pattern_spec_misfit(const StaticType& type, const FormatHole& spec) {
        using Kind = StaticType::Kind;
        enum class Shape { Integer, Float, Text, Character, Pointer } shape;
        const char* what = nullptr;
        if (type.m_kind == Kind::Int && type.m_char) { shape = Shape::Character; what = "a character"; }
        else if (type.m_kind == Kind::Int) { shape = Shape::Integer; what = "an integer"; }
        else if (type.m_kind == Kind::Float) { shape = Shape::Float; what = "a float"; }
        else if (type.m_kind == Kind::Bool) { shape = Shape::Text; what = "a bool"; }
        else if (type.m_kind == Kind::Pointer) { shape = Shape::Pointer; what = "a pointer"; }
        else if (type.m_kind == Kind::Named) {
            const std::string_view name = text_of(type.m_name);
            if (name != "StringView" && name != "Utf8View" && name != "String" && name != "Utf8String") return {};
            shape = Shape::Text;
            what = "text";
        } else {
            return {};
        }
        const std::string kind = spec.m_kind != 0 ? std::string(1, spec.m_kind) : std::string{};
        const bool radix = kind == "x" || kind == "X" || kind == "b" || kind == "o";
        switch (shape) {
            case Shape::Integer:
            case Shape::Pointer:
                if (spec.m_places >= 0) return std::string(what) + " takes no precision ('.N')";
                if (!kind.empty() && !radix) return "'" + kind + "' does not apply to " + what + " (it takes 'x', 'X', 'b' or 'o')";
                return {};
            case Shape::Float:
                if (!kind.empty() && kind != "e" && kind != "E") return "'" + kind + "' does not apply to " + what + " (it takes 'e' or 'E')";
                if (spec.m_prefix) return "'#' does not apply to " + std::string(what);
                return {};
            case Shape::Text:
                if (!kind.empty() && kind != "?") return "'" + kind + "' does not apply to " + what + " (it takes '?')";
                if (spec.m_plus || spec.m_prefix || spec.m_zero) return "'+', '#' and '0' do not apply to " + std::string(what);
                return {};
            case Shape::Character:
                if (!kind.empty() || spec.m_places >= 0 || spec.m_plus || spec.m_prefix || spec.m_zero) {
                    return std::string(what) + " takes only a width, a fill and an alignment";
                }
                return {};
        }
        return {};
    }
}

/// A type marked `@format_pattern` (`FormatPattern` of `@std:core`): its values are format patterns.
bool TypeCheckerPass2::is_pattern_type(const StaticType& type) const {
    if (type.m_kind != StaticType::Kind::Named) return false;
    const ClassDeclNode* cls = m_pass0.find_class(type.m_name, type.m_module);
    return cls != nullptr && std::ranges::any_of(cls->m_attributes, [](const AttributeNode& attr) { return text_of(attr.m_name) == "format_pattern"; });
}

/// A value that becomes a pattern type is a string literal, checked here (against the values that follow it, when `pack_sources` names
/// them), or a pattern already. Text built at run time is named as such, `FormatPattern::runtime(text)`, and is checked when it runs.
void TypeCheckerPass2::check_pattern_value(const StaticType& to, const ExprNode* value, std::string_view what, const CallExpr* call,
                                           const std::vector<size_t>* pack_sources) {
    if (fast_cast<const StringLiteralExpr*>(value) != nullptr) {
        check_format_pattern(call, value, pack_sources);
        return;
    }
    const StaticType from = infer_type(value);
    if (!from.known() || (is_pattern_type(from) && from.m_name == to.m_name)) return;
    m_diag.error(value->m_span, "T0060", "a '" + describe(to) + "' is made from a string literal, which is checked while compiling; write '" + describe(to) +
                                    "::runtime(text)' for a pattern built at run time ('" + describe(from) + "' in " + std::string(what) + ")");
}

/// A literal pattern is read here as `format` reads it at run time: the braces, the number of placeholders and each spec, which must also
/// suit the type of its value (the count and the types only when the values are known: `pack_sources`).
void TypeCheckerPass2::check_format_pattern(const CallExpr* call, const ExprNode* pattern, const std::vector<size_t>* pack_sources) {
    const auto* literal = fast_cast<const StringLiteralExpr*>(pattern);
    if (literal == nullptr) return;
    const FormatPatternParse parse = parse_format_pattern(literal->m_value);
    if (parse.m_unreadable) return;
    const auto fail = [&](const std::string& message) { m_diag.error(pattern->m_span, "T0062", "format pattern: " + message); };
    if (!parse.m_error.empty()) return fail(parse.m_error);
    std::vector<const FormatHole*> holes;
    for (const FormatPatternParse::Piece& piece : parse.m_pieces) {
        if (piece.m_hole) holes.push_back(&piece.m_spec);
    }
    if (call == nullptr || pack_sources == nullptr) return;
    if (holes.size() != pack_sources->size()) {
        return fail("the pattern has " + std::to_string(holes.size()) + (holes.size() == 1 ? " placeholder" : " placeholders") + " but " +
                    std::to_string(pack_sources->size()) + (pack_sources->size() == 1 ? " value is" : " values are") + " given");
    }
    for (size_t k = 0; k < holes.size(); ++k) {
        const ExprNode* value = call->m_args[(*pack_sources)[k]].m_expr;
        const StaticType type = infer_type(value);
        if (!type.known()) continue;
        const std::string why = pattern_spec_misfit(type, *holes[k]);
        if (!why.empty()) {
            m_diag.error(value->m_span, "T0061", "format pattern: '{" + holes[k]->m_written + "}' of value " + std::to_string(k + 1) + " ('" + describe(type) +
                                            "'): " + why);
        }
    }
}

void TypeCheckerPass2::bind_arguments(const FunctionDeclNode* fn, const CallExpr* call, std::string_view display_name,
                                      const ExprNode* receiver) {
    const auto& params = fn->m_params;
    std::vector<bool> filled(params.size(), false);
    std::vector<size_t> source_of(params.size(), ResolvedArgument::NO_SOURCE);
    const size_t errors_before = m_diag.error_count();
    bool seen_label = false;
    size_t next_positional = 0;
    bool reported_too_many = false;
    // `fn log<Ts...>(level: i32, args: Ts...)`: the arguments after the fixed parameters are the values of the pack
    const bool has_pack = !params.empty() && params.back().m_pack;
    const size_t fixed = has_pack ? params.size() - 1 : params.size();
    std::vector<size_t> pack_sources;   // the values of the pack, or the arguments after the parameters of a C variadic function

    if (!call->m_args.empty() && fast_cast<const SpreadExpr*>(call->m_args.back().m_expr) != nullptr) {
        // `f(a, rest...)`: how many values `rest` holds is known per instance, so the arguments are bound there, by position
        for (const CallArg& arg : call->m_args) {
            if (arg.m_label != INVALID_SYMBOL_ID) m_diag.error(arg.m_span, "T0063", "a call that passes a pack on ('args...') takes its arguments by position, without labels");
        }
        if (m_diag.error_count() != errors_before || m_resolved_call_index.contains(call)) return;
        ResolvedCall resolved;
        resolved.m_call = call;
        resolved.m_callee = fn;
        resolved.m_display = std::string(display_name);
        resolved.m_receiver = receiver;
        resolved.m_spread = true;
        for (size_t k = 0; k < call->m_args.size(); ++k) {
            ResolvedArgument slot;
            slot.m_source_index = k;
            slot.m_value = call->m_args[k].m_expr;
            resolved.m_slots.push_back(slot);
        }
        m_resolved_call_index.emplace(call, m_resolved_calls.size());
        m_resolved_calls.push_back(std::move(resolved));
        return;
    }

    for (size_t arg_index = 0; arg_index < call->m_args.size(); ++arg_index) {
        const CallArg& arg = call->m_args[arg_index];
        if (arg.m_label == INVALID_SYMBOL_ID) {
            if (seen_label) {
                m_diag.error(arg.m_span, "T0063", "positional argument cannot follow a named argument in call to '" +
                                         std::string(display_name) + "'");
                continue;
            }
            if ((has_pack || fn->m_c_variadic) && next_positional >= fixed) {
                pack_sources.push_back(arg_index);
                if (fn->m_c_variadic) check_c_variadic_argument(arg.m_expr, display_name);
                continue;
            }
            if (next_positional >= params.size()) {
                if (!reported_too_many) {
                    m_diag.error(arg.m_span, "T0063", "too many arguments in call to '" + std::string(display_name) +
                                             "': expected at most " + std::to_string(params.size()));
                    reported_too_many = true;
                }
                continue;
            }
            source_of[next_positional] = arg_index;
            filled[next_positional++] = true;
        } else {
            seen_label = true;
            size_t index = params.size();
            for (size_t i = 0; i < params.size(); ++i) {
                if (params[i].m_name == arg.m_label) index = i;
            }
            if (index == params.size()) {
                m_diag.error(arg.m_span, "T0063", "'" + std::string(display_name) + "' has no parameter named '" + name_of(arg.m_label) + "'");
            } else if (params[index].m_pack) {
                m_diag.error(arg.m_span, "T0063", "the pack parameter '" + name_of(arg.m_label) + "' takes its values by position, without a label");
            } else if (filled[index]) {
                m_diag.error(arg.m_span, "T0063", "multiple values for parameter '" + name_of(arg.m_label) + "' in call to '" +
                                         std::string(display_name) + "'");
            } else {
                source_of[index] = arg_index;
                filled[index] = true;
            }
        }
    }

    if (has_pack && pack_sources.size() > MAX_PACK_SIZE) {
        m_diag.error(call->m_span, "T0063", "'" + std::string(display_name) + "' is given " + std::to_string(pack_sources.size()) + " values for its pack; a pack holds at most " +
                                   std::to_string(MAX_PACK_SIZE));
    }
    // `fn println<Ts: CanFormat...>(pattern: FormatPattern, args: Ts...)`: a pattern argument is a literal, checked against the values of
    // the pack right after it, or a pattern already; generic callees too, since the parameter's type does not depend on the instance
    std::vector<bool> pattern_param(params.size(), false);
    if (m_diag.error_count() == errors_before) {
        for (size_t i = 0; i < fixed; ++i) {
            if (!filled[i]) continue;
            const StaticType type = static_type_of(params[i].m_type);
            if (!is_pattern_type(type)) continue;
            pattern_param[i] = true;
            check_pattern_value(type, call->m_args[source_of[i]].m_expr, "argument '" + name_of(params[i].m_name) + "' of call to '" + std::string(display_name) + "'",
                                call, has_pack && i + 1 == fixed ? &pack_sources : nullptr);
        }
    }
    for (size_t i = 0; i < fixed; ++i) {
        if (!filled[i] && params[i].m_default_value == nullptr) {
            m_diag.error(call->m_span, "T0063", "missing argument for parameter '" + name_of(params[i].m_name) +
                                       "' in call to '" + std::string(display_name) + "'");
        }
    }

    // Argument types are compared with the parameter types of non-generic callees only: the types of a
    // generic callee mean something different once instantiated.
    if (m_diag.error_count() == errors_before && fn->m_type_params.empty() && fn->m_owner_args.empty()) {
        const ClassDeclNode* owner = fn->m_owner != INVALID_SYMBOL_ID ? m_pass0.find_class(fn->m_owner) : nullptr;
        // A method declared in the class body has no `Owner::`: the class of its receiver tells whether it is generic
        // (`v.sortBy(f)` with a `fn(&const T, &const T) -> bool` parameter is compared once `T` is known).
        if (owner == nullptr && receiver != nullptr) owner = receiver_class(receiver);
        if (owner == nullptr || owner->m_type_params.empty()) {
            for (size_t i = 0; i < params.size(); ++i) {
                if (!filled[i] || pattern_param[i]) continue;
                check_assignable(static_type_of(params[i].m_type), call->m_args[source_of[i]].m_expr,
                                 "argument '" + name_of(params[i].m_name) + "' of call to '" + std::string(display_name) + "'");
            }
        }
    }

    // Only a call that bound cleanly has a canonical form; erroneous calls never reach later stages.
    if (m_diag.error_count() != errors_before || m_resolved_call_index.contains(call)) return;
    ResolvedCall resolved;
    resolved.m_call = call;
    resolved.m_callee = fn;
    resolved.m_display = std::string(display_name);
    resolved.m_receiver = receiver;
    for (size_t i = 0; i < fixed; ++i) {
        ResolvedArgument slot;
        if (filled[i]) {
            slot.m_source_index = source_of[i];
            slot.m_value = call->m_args[source_of[i]].m_expr;
        } else {
            slot.m_is_default = true;
            slot.m_value = params[i].m_default_value;
        }
        resolved.m_slots.push_back(slot);
    }
    for (const size_t source : pack_sources) {
        ResolvedArgument slot;
        slot.m_source_index = source;
        slot.m_value = call->m_args[source].m_expr;
        resolved.m_slots.push_back(slot);
    }
    m_resolved_call_index.emplace(call, m_resolved_calls.size());
    m_resolved_calls.push_back(std::move(resolved));
}

const CallExpr* TypeCheckerPass2::find_operator_call(const ExprNode* expr) const {
    auto it = m_operator_call_of.find(expr);
    return it == m_operator_call_of.end() ? nullptr : it->second;
}

const CallExpr* TypeCheckerPass2::make_operator_call(const ExprNode* expr, ExprNode* lhs, ExprNode* rhs, std::string_view operator_name) {
    if (const CallExpr* made = find_operator_call(expr)) return made;
    // `s == null` / `s != null` with `s: String?` asks whether the optional holds a value, not the class's operator
    if (fast_cast<const NullLiteralExpr*>(rhs) != nullptr || fast_cast<const NullLiteralExpr*>(lhs) != nullptr) return nullptr;
    const ClassDeclNode* cls = receiver_class(lhs);
    if (cls == nullptr) return nullptr;
    const SymbolID name = StringInterner::get().intern(std::string(operator_name));
    const FunctionDeclNode* method = m_pass0.find_method(cls, name);

    const FunctionDeclNode* overload = nullptr;
    if (method == nullptr) {
        // `money * 2` and `money * other` of an overloaded operator: the operand decides, taken by reference where the overload says so
        if (const std::vector<FunctionDeclNode*> set = m_pass0.method_overloads(cls, name); !set.empty()) {
            CallExpr trial;
            trial.m_span = expr->m_span;
            if (rhs != nullptr) trial.m_args.emplace_back(INVALID_SYMBOL_ID, rhs);
            m_grading_operator = true;
            overload = choose_overload(set, &trial, name_of(cls->m_name) + "::" + std::string(operator_name));
            m_grading_operator = false;
            m_chosen_overload.erase(&trial);
            if (overload == nullptr) return nullptr;
            method = overload;
        }
    }
    if (method == nullptr || method->m_receiver.m_kind == ReceiverKind::None || method->m_receiver.m_kind == ReceiverKind::ByValue) return nullptr;

    ExprNode* argument = rhs;
    if (rhs != nullptr && !method->m_params.empty() && method->m_params[0].m_type != nullptr &&
        method->m_params[0].m_type->m_kind == TypeNodeKind::Reference) {
        // A parameter of type `&T` or `&const T` takes the operand by reference: `a == b` passes `&b` (the operand must be a place).
        const StaticType given = infer_type(rhs);
        if (!given.is_view()) {
            UnaryExpr& reference = m_operator_references.emplace_back(TokenKind::Ampersand, rhs);
            reference.m_span = rhs->m_span;
            argument = &reference;
        }
    }
    MemberExpr& callee = m_operator_callees.emplace_back(lhs, name);
    callee.m_span = lhs->m_span;
    CallExpr& call = m_operator_calls.emplace_back();
    call.m_callee = &callee;
    if (argument != nullptr) call.m_args.emplace_back(INVALID_SYMBOL_ID, argument);
    call.m_span = expr->m_span;
    if (overload != nullptr) m_chosen_overload.emplace(&call, overload);
    m_operator_call_of.emplace(expr, &call);
    return &call;
}

const ClassDeclNode* TypeCheckerPass2::class_named(const TypeNode* node) const {
    while (node != nullptr && (node->m_kind == TypeNodeKind::Pointer || node->m_kind == TypeNodeKind::Reference || node->m_kind == TypeNodeKind::Optional)) {
        node = node->m_inner;
    }
    if (node == nullptr || node->m_kind != TypeNodeKind::Path || node->m_path.empty()) return nullptr;
    return m_pass0.find_class(node->m_path.back(), node->m_decl_module);
}

const ClassDeclNode* TypeCheckerPass2::receiver_class(const ExprNode* expr) {
    if (const auto* id = fast_cast<const IdentifierExpr*>(expr)) {
        if (const SymbolBinding* binding = lookup(id->m_identifier)) return class_of_binding(*binding);
        const VarDeclNode* global = m_pass0.find_global_from(m_namespace, id->m_identifier);
        return global != nullptr ? class_named(global->m_type) : nullptr;
    }
    if (const auto* member = fast_cast<const MemberExpr*>(expr)) {
        if (const ClassDeclNode* holder = receiver_class(member->m_object)) {
            for (const ParameterDecl& field : holder->m_fields) {
                if (field.m_name == member->m_member) return class_named(field.m_type);
            }
            return nullptr;
        }
        // not a class: `t.0` of a tuple takes its class from the element type (below)
    }
    if (const auto* call = fast_cast<const CallExpr*>(expr)) {
        // not `infer_type(call)`: it may be computing this call's type right now (a generic result is found through the operator below)
        const ResolvedCall* resolved = find_resolved_call(call);
        return resolved != nullptr ? class_named(resolved->m_callee->m_return_type) : nullptr;
    }
    if (const auto* unary = fast_cast<const UnaryExpr*>(expr); unary != nullptr && unary->m_op == TokenKind::Star && find_operator_call(expr) == nullptr) {
        // `*p`: the class of what `p` points to. `*it` of an iterator (a class with a prefix `operator*`) is its element: below.
        const ClassDeclNode* operand = receiver_class(unary->m_operand);
        static const SymbolID prefix_star = StringInterner::get().intern("prefix operator*");
        if (operand == nullptr || m_pass0.find_method(operand, prefix_star) == nullptr) return operand;
    }
    if (const CallExpr* call = find_operator_call(expr); call != nullptr && fast_cast<const UnaryExpr*>(expr) == nullptr) {
        if (const ClassDeclNode* cls = receiver_class(call)) return cls;   // `(v << 1) << 2`: the class `operator<<` returns
        // `v[0]`: `operator[]` returns `&auto T`, so the class is the inferred type of the element (below)
    }
    StaticType type = infer_type(expr);
    while (type.is_view() && type.m_pointee) type = StaticType(*type.m_pointee);
    return type.m_kind == StaticType::Kind::Named ? m_pass0.find_class(type.m_name, type.m_module) : nullptr;
}

const FunctionDeclNode* TypeCheckerPass2::pick_const_pair(const ClassDeclNode* cls, const FunctionDeclNode* method, const ExprNode* receiver, SymbolID& declared_in) {
    if (cls == nullptr || method == nullptr || method->m_receiver.m_kind != ReceiverKind::ByMutRef || receiver_is_mutable(receiver)) return method;
    const SymbolID paired = StringInterner::get().intern(name_of(method->m_name) + " const");
    SymbolID owner = declared_in;
    if (const FunctionDeclNode* other = m_pass0.find_method_inherited(cls, paired, &owner)) {
        declared_in = owner;
        return other;
    }
    return method;
}

bool TypeCheckerPass2::is_mut_field(const MemberExpr* member) {
    const ClassDeclNode* cls = receiver_class(member->m_object);
    for (const ClassDeclNode* holder = cls; holder != nullptr; holder = m_pass0.base_class(holder)) {
        for (const ParameterDecl& field : holder->m_fields) {
            if (field.m_name == member->m_member) return field.m_is_mut;
        }
        if (holder->m_base == nullptr || m_pass0.base_class(holder) == holder) break;
    }
    return false;
}

bool TypeCheckerPass2::receiver_is_mutable(const ExprNode* expr) {
    if (const auto* member = fast_cast<const MemberExpr*>(expr); member != nullptr && is_mut_field(member)) return true;   // `self.lock` of `mut lock`
    if (const auto* id = fast_cast<const IdentifierExpr*>(expr)) {
        if (const SymbolBinding* binding = lookup(id->m_identifier)) {
            return binding->m_is_view ? !binding->m_is_const_view : binding->m_binding_kind == BindingKind::Mutable;
        }
        const VarDeclNode* global = m_pass0.find_global_from(m_namespace, id->m_identifier);
        return global != nullptr && global->m_kind == BindingKind::Mutable;
    }
    const StaticType type = infer_type(expr);
    if (type.is_view()) return !type.m_const;   // reached through a pointer or reference: that view decides
    if (const auto* member = fast_cast<const MemberExpr*>(expr)) return receiver_is_mutable(member->m_object);
    if (const auto* index = fast_cast<const IndexExpr*>(expr)) return receiver_is_mutable(index->m_base);
    if (const auto* unary = fast_cast<const UnaryExpr*>(expr); unary != nullptr && unary->m_op == TokenKind::Star) return receiver_is_mutable(unary->m_operand);
    return false;
}

/// `this &self` on a chain of fields (`a.b.c.method()`): the variable at its root must be mutable, and no pointer or reference may
/// lie on the way (the pointee decides there, which is not tracked).
void TypeCheckerPass2::check_mutable_receiver_chain(const MemberExpr* call_member, const std::string& display) {
    const ExprNode* current = call_member->m_object;
    while (const auto* field = fast_cast<const MemberExpr*>(current)) {
        if (is_mut_field(field)) return;   // `self.lock.lock()` of `mut lock`: changeable through a const object
        const StaticType holder = infer_type(field->m_object);
        if (holder.is_view()) {
            // `self.items.push(x)` in a `this &const self` method, `b.items.push(x)` of `b: &const Box`: the view's `const` decides
            if (holder.m_const) {
                m_diag.error(call_member->m_span, "T0064", "cannot call '" + display + "' (takes 'this &self') on a field reached through a read-only reference or pointer ('&const' / '*const')");
            }
            return;
        }
        current = field->m_object;
    }
    // `(*v).push(x)`, `(*p).items.push(x)`: reached through a reference or pointer, whose `const` decides
    if (const auto* deref = fast_cast<const UnaryExpr*>(current); deref != nullptr && deref->m_op == TokenKind::Star) {
        if (const StaticType view = infer_type(deref->m_operand); view.is_view() && view.m_const) {
            m_diag.error(call_member->m_span, "T0064", "cannot call '" + display + "' (takes 'this &self') through a read-only reference or pointer ('&const' / '*const')");
        }
        return;
    }
    const auto* root = fast_cast<const IdentifierExpr*>(current);
    const SymbolBinding* binding = root != nullptr ? lookup(root->m_identifier) : nullptr;
    if (binding == nullptr || current == call_member->m_object) return;
    if (binding->m_is_view ? binding->m_is_const_view : binding->m_binding_kind != BindingKind::Mutable) {
        m_diag.error(call_member->m_span, "T0064", "cannot call '" + display + "' (takes 'this &self') on a field of immutable '" + name_of(binding->m_name) + "'");
    }
}

void TypeCheckerPass2::check_step(const UnaryExpr* unary) {
    // `++x` / `x++` (and `--`): adds 1 to an integer or a float in place; of a class, calls its `operator++` (an iterator's step)
    const std::string op = unary->m_op == TokenKind::PlusPlus ? "++" : "--";
    const StaticType type = infer_type(unary->m_operand);
    if (type.m_kind == StaticType::Kind::Named) {
        if (const CallExpr* call = make_operator_call(unary, unary->m_operand, nullptr, "operator" + op)) {
            check_call(call);
            return;
        }
        if (const ClassDeclNode* cls = receiver_class(unary->m_operand)) {
            m_diag.error(unary->m_span, "T0065", "'" + name_of(cls->m_name) + "' has no 'operator" + op + "' (fn operator" + op + "(this &self)), so '" + op +
                                            "' cannot step it");
            return;
        }
    }
    if (type.known() && !type.is_numeric()) {
        m_diag.error(unary->m_span, "T0065", "'" + op + "' steps an integer, a float or a class with 'operator" + op + "', not '" + describe(type) + "'");
        return;
    }
    check_mutation_target(unary->m_operand, unary->m_span);
}

void TypeCheckerPass2::check_pointer_member(const MemberExpr* member) {
    // A pointer reaches its members only as `(*p).x`: a dereference is always written, so it is never hidden in a `.`
    if (infer_type(member->m_object).m_kind != StaticType::Kind::Pointer) return;
    m_diag.error(member->m_object->m_span, "T0066", "a pointer reaches its members through '(*pointer)." + name_of(member->m_member) + "', not '." + name_of(member->m_member) +
                         "'");
}

namespace {
/// Whether the type `node` names `name` anywhere in it (a computed type counts: what it names is not read here)
bool type_mentions(const TypeNode* node, SymbolID name) {
    if (node == nullptr) return false;
    if (node->m_kind == TypeNodeKind::TypeOf) return true;
    if (node->m_kind == TypeNodeKind::Path && node->m_path.size() == 1 && node->m_path[0] == name) return true;
    for (const GenericArg& arg : node->m_generic_args) {
        if (type_mentions(arg.m_type, name)) return true;
    }
    for (const TypeNode* part : node->m_param_types) {
        if (type_mentions(part, name)) return true;
    }
    return type_mentions(node->m_inner, name);
}

/// Whether `name` is in a place of the condition the lowering infers from (`Seq<S, T>` gives `T` once `S` is known): any but
/// the first type of a ruleset, the arguments of an interface; `!` and `||` count too (nothing is guessed)
bool condition_gives(const ConstraintNode* c, SymbolID name) {
    if (c == nullptr) return false;
    if (condition_gives(c->m_lhs, name) || condition_gives(c->m_rhs, name)) return true;
    const size_t first = c->m_kind == ConstraintKind::Ruleset ? 1 : 0;
    for (size_t k = first; k < c->m_args.size(); ++k) {
        if (type_mentions(c->m_args[k].m_type, name)) return true;
    }
    return false;
}
} // namespace

void TypeCheckerPass2::check_target_type_args(const FunctionDeclNode* fn, const CallExpr* call) {
    if (fn->m_type_params.empty() || fn->m_return_type == nullptr || m_typed_places.contains(call)) return;
    size_t written = 0;   // `fresh<Seven>()`: the type arguments written at the call come first
    if (const auto* path = fast_cast<const PathExpr*>(call->m_callee); path != nullptr && path->m_generic_at + 1 == path->m_segments.size()) {
        written = path->m_generic_args.size();
    } else if (const auto* member = fast_cast<const MemberExpr*>(call->m_callee)) {
        written = member->m_generic_args.size();   // `r.collect<Vec<i32>>()`
    }
    for (size_t k = written; k < fn->m_type_params.size(); ++k) {
        const GenericParam& param = fn->m_type_params[k];
        if (param.m_pack || !type_mentions(fn->m_return_type, param.m_name) || condition_gives(fn->m_where, param.m_name)) continue;
        const auto told = [&](const auto& list, auto type_of) {
            return std::ranges::any_of(list, [&](const auto& item) { return type_mentions(type_of(item), param.m_name); });
        };
        if (told(fn->m_params, [](const ParameterDecl& p) { return p.m_type; })) continue;
        if (told(fn->m_type_params, [](const GenericParam& p) { return p.m_constraint; })) continue;   // `F: Future<T>` gives `T`
        const std::string name = name_of(fn->m_name);
        m_diag.error(call->m_span, "T0068", "cannot tell the type argument '" + name_of(param.m_name) + "' of '" + name +
                                            "': give the variable a type ('var x: Vec<i32> = ...')" +
                                             " or write '" + (fast_cast<const MemberExpr*>(call->m_callee) == nullptr ? name + "<...>()'" : "x." + name + "<...>()'"));
        return;
    }
}

namespace {
/// `v`, `self.items`, `a.b.c`: the place a plain path names, as text ("" for anything else)
std::string place_text(const ExprNode* expr) {
    if (const auto* id = fast_cast<const IdentifierExpr*>(expr)) return std::string(StringInterner::get().resolve(id->m_identifier));
    if (const auto* member = fast_cast<const MemberExpr*>(expr)) {
        const std::string object = place_text(member->m_object);
        return object.empty() ? object : object + "." + std::string(StringInterner::get().resolve(member->m_member));
    }
    return {};
}
} // namespace

void TypeCheckerPass2::check_self_sink(const CallExpr* call, const MemberExpr* member) {
    // `v.walk().….appendTo(&v)`: the sink grows `v` while the walk holds pointers into its old storage
    const std::string_view sink = StringInterner::get().resolve(member->m_member);
    if ((sink != "appendTo" && sink != "refill" && sink != "collect") || call->m_args.size() != 1) return;
    const ExprNode* target = call->m_args[0].m_expr;
    if (const auto* address = fast_cast<const UnaryExpr*>(target); address != nullptr && address->m_op == TokenKind::Ampersand) target = address->m_operand;
    const std::string target_place = place_text(target);
    if (target_place.empty()) return;
    // down the chain of method calls to the walk that started it
    for (const ExprNode* link = member->m_object; link != nullptr;) {
        const auto* inner = fast_cast<const CallExpr*>(link);
        const auto* inner_member = inner != nullptr ? fast_cast<const MemberExpr*>(inner->m_callee) : nullptr;
        if (inner_member == nullptr) return;
        const std::string_view name = StringInterner::get().resolve(inner_member->m_member);
        if (name == "walk" || name == "walkConst") {
            if (place_text(inner_member->m_object) != target_place) return;
            m_diag.error(call->m_args[0].m_span, "T0067", "'" + std::string(sink) + "' would grow '" + target_place + "' while the chain still walks it: growing moves its "
                                                 "elements, so the walk would read freed memory. Collect into another container, or change the elements in place with '" +
                                                 target_place + ".walk().forEach(...)' (or '" + target_place + ".retain(...)' to remove some)");
            return;
        }
        link = inner_member->m_object;
    }
}

void TypeCheckerPass2::check_call(const CallExpr* call) {
    // the callee runs once the arguments are checked: it may change any escaped variable
    struct AfterCall {
        TypeCheckerPass2& m_self;
        ~AfterCall() { m_self.forget_escaped_narrowing(); }
    } after_call{*this};
    if (const auto* member = fast_cast<const MemberExpr*>(call->m_callee)) {
        check_pointer_member(member);
        check_self_sink(call, member);
    }
    const FunctionDeclNode* target = nullptr;
    std::string display;
    const FunctionDeclNode* consuming_method = nullptr;
    SymbolID receiver_name = INVALID_SYMBOL_ID;
    const ExprNode* receiver_object = nullptr;
    const LambdaExpr* callee_lambda = nullptr;
    bool builtin_serialize = false;

    if (const auto* id = fast_cast<const IdentifierExpr*>(call->m_callee)) {
        display = name_of(id->m_identifier);
        // `250ms` is a call of `literal ms` (`1.5s` of `literal s f64`): say which suffix is missing, and whether only the other form exists
        if (display.starts_with("literal pre ") && resolve_callee(call) == nullptr) {
            const std::string prefix = display.substr(12);
            m_diag.error(call->m_span, "T0068", "no literal prefix '" + prefix + "': declare 'pre literal fn " + prefix + "(text: StringView) -> T', or import the module that does");
            return;
        }
        if (display.starts_with("literal ") && resolve_callee(call) == nullptr) {
            const bool is_float = display.ends_with(" f64");
            const std::string suffix = display.substr(8, display.size() - 8 - (is_float ? 4 : 0));
            const SymbolID other = StringInterner::get().intern(is_float ? "literal " + suffix : "literal " + suffix + " f64");
            if (m_pass0.find_function_from(m_namespace, other) != nullptr) {
                m_diag.error(call->m_span, "T0068", std::string("the literal suffix '") + suffix + "' has only " + (is_float ? "an integer" : "a float") + " form ('post literal fn " +
                                               suffix + "(n: " + (is_float ? "i64" : "f64") + ")'): write the number " + (is_float ? "without a fraction" : "with a fraction ('3.0" + suffix + "')"));
            } else {
                m_diag.error(call->m_span, "T0068", "no literal suffix '" + suffix + "': declare 'post literal fn " + suffix + "(n: " + (is_float ? "f64" : "i64") +
                                               ") -> T', or import the module that does (time units are in '@std:time')");
            }
            return;
        }
        if (const SymbolBinding* local = lookup(id->m_identifier)) {
            check_expression(call->m_callee); // calling a local value
            callee_lambda = local->m_lambda;
        } else if (const std::vector<FunctionDeclNode*> overloads = m_pass0.overloads_from(m_namespace, id->m_identifier); !overloads.empty()) {
            target = choose_overload(overloads, call, display);
            if (target == nullptr) {   // none fits, or two fit as well (reported); or the instance chooses
                if (m_deferred_overloads.contains(call)) {
                    for (const CallArg& arg : call->m_args) check_expression(arg.m_expr);
                }
                return;
            }
            check_access(target, call->m_callee->m_span, "function", display);
            if (target->m_namespace != INVALID_SYMBOL_ID) display = name_of(target->m_namespace) + "::" + display;
        } else if (const FunctionDeclNode* fn = m_pass0.find_function_from(m_namespace, id->m_identifier)) {
            target = fn;
            // two imported modules that both give the name: no silent pick of the first import
            if (const std::vector<SymbolID> modules = m_pass0.modules_giving_function(m_namespace, id->m_identifier); modules.size() > 1) {
                std::string listed;
                for (const SymbolID module : modules) listed += (listed.empty() ? "'" : ", '") + name_of(module) + "'";
                m_diag.error(call->m_callee->m_span, "T0068", "'" + display + "' is imported from more than one module (" + listed +
                                                         "), so this call could mean either: take the names you use from one of them ('#import {" + display +
                                                         "} from " + name_of(modules.front()) + ";'), or rename one ('#import {" + display + "} as {other} from ...;')");
            }
            check_access(fn, call->m_callee->m_span, "function", display);
            if (fn->m_namespace != INVALID_SYMBOL_ID && fn->m_owner == INVALID_SYMBOL_ID) display = name_of(fn->m_namespace) + "::" + display;
        } else if (call->m_range_literal) {
            m_diag.error(call->m_span, "T0068", std::string("a range written as a value is a view of @std:range ('a..b' is 'range(a, b)', 'a..=b' is "
                                       "'rangeInclusive(a, b)'): add '#import @std:range;' (a 'for (i in a..b)' loop needs no import)"));
        } else if (is_builtin_serialize(id->m_identifier)) {
            builtin_serialize = true;
        } else if (report_uncaptured(id->m_identifier, call->m_callee->m_span)) {
            // a variable of the enclosing code used as a function without being captured
        } else if (m_strict_names && !is_known_name(id->m_identifier) &&
                   !is_generic_parameter(id->m_identifier)) {
            m_diag.error(call->m_callee->m_span, "T0068", "call to undeclared function '" + display + "'");
        }
    } else if (const auto* path = fast_cast<const PathExpr*>(call->m_callee); path != nullptr && path->m_segments.size() == 1 && !path->m_generic_args.empty()) {
        // `zero<i32>()`: a function called with its type arguments written out
        display = name_of(path->m_segments[0]);
        if (const FunctionDeclNode* fn = m_pass0.find_function_from(m_namespace, path->m_segments[0])) {
            target = fn;
            check_access(fn, call->m_callee->m_span, "function", display);
            if (fn->m_type_params.empty()) m_diag.error(call->m_callee->m_span, "T0068", "'" + display + "' is not generic: remove the type arguments");
            else if (path->m_generic_args.size() > fn->m_type_params.size()) {
                m_diag.error(call->m_callee->m_span, "T0068", "'" + display + "' takes " + std::to_string(fn->m_type_params.size()) + " type argument(s), the call gives " + std::to_string(path->m_generic_args.size()));
            }
            for (const GenericArg& arg : path->m_generic_args) {
                if (arg.m_type != nullptr) check_type_access(arg.m_type, arg.m_type->m_span);
            }
        } else if (m_strict_names) {
            m_diag.error(call->m_callee->m_span, "T0068", "call to undeclared function '" + display + "'");
        }
    } else if (const auto* path = fast_cast<const PathExpr*>(call->m_callee)) {
        const auto* items = call->m_args.size() == 1 ? fast_cast<const IntrinsicCallExpr*>(call->m_args[0].m_expr) : nullptr;
        if (items != nullptr && text_of(items->m_name) == "{}" && !check_list(path, items)) return;
        check_expression(call->m_callee);
        for (SymbolID segment : path->m_segments) display += (display.empty() ? "" : "::") + name_of(segment);
        const FunctionDeclNode* method = path->m_segments.size() == 2 ? m_pass0.find_method(path->m_segments[0], path->m_segments[1], path->m_decl_module) : nullptr;
        if (method == nullptr && path->m_segments.size() == 2) {
            // `Money::parse(text)` of an overloaded static function
            bool failed = false;
            SymbolID declared_in = path->m_segments[0];
            if (const ClassDeclNode* cls = m_pass0.find_class(path->m_segments[0], path->m_decl_module); cls != nullptr && !m_pass0.method_overloads(cls, path->m_segments[1]).empty()) {
                method = method_for_call(cls, path->m_segments[1], call, &declared_in, failed);
                if (failed) return;
            }
        }
        if (method != nullptr) {
            if (method->m_is_dtor) m_diag.error(call->m_callee->m_span, "T0068", "a destructor is not called: '" + name_of(path->m_segments[0]) + "' values are dropped when they go out of scope");
            if (method->m_receiver.m_kind == ReceiverKind::None) target = method;
            check_method_access(method, path->m_segments[0], call->m_callee->m_span);
        } else if (const FunctionDeclNode* fn = m_pass0.find_namespace_function(path_segments(path), m_namespace)) {
            target = fn;
            check_access(fn, call->m_callee->m_span, "function", display);
            if (fn->m_namespace != INVALID_SYMBOL_ID) display = name_of(fn->m_namespace) + "::" + name_of(fn->m_name);
        } else if (path->m_segments.size() == 2) {
            if (const FunctionDeclNode* imported = m_pass0.find_function_in_import(path->m_segments[0], path->m_segments[1])) {
                target = imported;
                check_access(imported, call->m_callee->m_span, "function", display);
            }
        }
        // `T::create()` in a generic body: a function the bounds of `T` provide
        if (path->m_segments.size() == 2 && path->m_generic_args.empty() && is_generic_parameter(path->m_segments[0]) && m_unevaluated == 0 &&
            lookup(path->m_segments[0]) == nullptr) {
            check_bound_use(path->m_segments[0], path->m_segments[1], BoundUse::Static, call->m_callee->m_span);
        }
        // `kit::twice<i32>(...)`: a function of an import or a namespace called with its type arguments written out
        if (target != nullptr && method == nullptr && !path->m_generic_args.empty()) {
            if (path->m_generic_at + 1 != path->m_segments.size()) {
                m_diag.error(call->m_callee->m_span, "T0068", "type arguments follow the function's name: '" + display + "<...>(...)'");
            } else if (target->m_type_params.empty()) {
                m_diag.error(call->m_callee->m_span, "T0068", "'" + display + "' is not generic: remove the type arguments");
            } else if (path->m_generic_args.size() > target->m_type_params.size()) {
                m_diag.error(call->m_callee->m_span, "T0068", "'" + display + "' takes " + std::to_string(target->m_type_params.size()) + " type argument(s), the call gives " + std::to_string(path->m_generic_args.size()));
            }
            for (const GenericArg& arg : path->m_generic_args) {
                if (arg.m_type != nullptr) check_type_access(arg.m_type, arg.m_type->m_span);
            }
        }
        // `prefix::f` where no import under that prefix declares `f` (types, enums and namespaces are handled above)
        if (target == nullptr && method == nullptr && m_strict_names && m_pass0.is_import_alias(path->m_segments[0]) &&
            m_pass0.find_class(path->m_segments[0], path->m_decl_module) == nullptr && m_pass0.find_enum(path->m_segments[0], path->m_decl_module) == nullptr &&
            !m_pass0.is_namespace_from(m_namespace, path->m_segments[0]) && lookup(path->m_segments[0]) == nullptr) {
            m_diag.error(call->m_callee->m_span, "T0068", "call to undeclared function '" + display + "'");
        }
    } else if (const auto* member = fast_cast<const MemberExpr*>(call->m_callee)) {
        check_expression(member->m_object);
        require_non_null(member->m_object, member->m_span);
        display = name_of(member->m_member);
        if (const SymbolID param = generic_parameter_of(member->m_object); param != INVALID_SYMBOL_ID) {
            check_bound_use(param, member->m_member, BoundUse::Method, member->m_span);   // `x.score()` with `x: T`: a method its bounds provide
        }
        if (display == "walk") {
            // `a.walk()` of an array gives `*T` pointers that change its elements: not of a read-only one
            StaticType held = infer_type(member->m_object);
            bool read_only = false;
            while (held.m_kind == StaticType::Kind::Reference && held.m_pointee) {
                read_only = read_only || held.m_const;
                held = StaticType(*held.m_pointee);
            }
            if (held.m_kind == StaticType::Kind::Array && (read_only || array_is_read_only(member->m_object))) {
                m_diag.error(member->m_span, "T0068", "'walk()' gives pointers that change the elements, and this array is read-only here: write 'walkConst()'");
            }
        }
        const auto* object = fast_cast<const IdentifierExpr*>(member->m_object);
        const SymbolBinding* binding = object != nullptr ? lookup(object->m_identifier) : nullptr;
        const ClassDeclNode* cls = binding != nullptr ? class_of_binding(*binding) : nullptr;
        if (cls != nullptr) {
            SymbolID declared_in = cls->m_name;
            bool failed = false;
            const FunctionDeclNode* method = method_for_call(cls, member->m_member, call, &declared_in, failed);
            if (failed) return;
            method = pick_const_pair(cls, method, member->m_object, declared_in);   // `v.begin()` of a const `v`: `begin const`
            bool is_field = false;
            for (const ClassDeclNode* holder = cls; holder != nullptr && !is_field; holder = m_pass0.base_class(holder)) {
                for (const ParameterDecl& field : holder->m_fields) is_field = is_field || field.m_name == member->m_member;
                if (holder->m_base == nullptr || m_pass0.base_class(holder) == holder) break;
            }
            if (method == nullptr && !is_field) {
                m_diag.error(member->m_span, "T0068", "'" + name_of(cls->m_name) + "' has no method '" + display + "'");
            } else if (method != nullptr) {
                target = method;
                check_method_access(method, declared_in, member->m_span);
                receiver_object = member->m_object;
                display = name_of(declared_in) + "::" + display;
                std::string binding_name = name_of(binding->m_name);
                ReceiverKind kind = method->m_receiver.m_kind;
                if (method->m_is_dtor) {
                    m_diag.error(member->m_span, "T0068", "a destructor is not called: '" + binding_name + "' is dropped when it goes out of scope");
                } else if (method->m_is_ctor) {
                    m_diag.error(member->m_span, "T0068", "'" + display + "' is a constructor: write '" + name_of(cls->m_name) + "::" + name_of(member->m_member) + "(...)' to build a new object");
                } else if (kind == ReceiverKind::None) {
                    m_diag.error(member->m_span, "T0068", "'" + display + "' has no 'this' receiver and cannot be called on an instance");
                } else if (kind == ReceiverKind::ByMutRef) {
                    if (binding->m_is_view ? binding->m_is_const_view : binding->m_binding_kind != BindingKind::Mutable) {
                        m_diag.error(member->m_span, "T0068", "cannot call '" + display + "' (takes 'this &self') on immutable '" +
                                                     binding_name + "'");
                    }
                } else if (kind == ReceiverKind::ByValue) {
                    if (binding->m_is_view) {
                        m_diag.error(member->m_span, "T0068", "cannot call consuming method '" + display + "' on borrowed '" +
                                                     binding_name + "'");
                    } else {
                        consuming_method = method;
                        receiver_name = binding->m_name;
                    }
                }
            }
        } else {
            // A receiver that is not a plain variable (a field, a call's result, an element, ...): its class comes from the declared
            // types it is made of. The mutability of a `this &self` receiver is checked along a chain of fields of a variable.
            const ClassDeclNode* object_class = receiver_class(member->m_object);
            if (object_class == nullptr) {
                // An enum receiver: its methods come from `impl` blocks. Only their visibility is checked here (an `impl` of a `pkg`
                // interface, a `pkg` / `mod` enum handed out by a `pub` function).
                StaticType object_type = infer_type(member->m_object);
                while (object_type.is_view() && object_type.m_pointee) object_type = StaticType(*object_type.m_pointee);
                if (object_type.m_kind == StaticType::Kind::Named && m_pass0.find_enum(object_type.m_name, object_type.m_module) != nullptr) {
                    if (const FunctionDeclNode* method = m_pass0.find_method(object_type.m_name, member->m_member, object_type.m_module)) {
                        check_method_access(method, object_type.m_name, member->m_span);
                    }
                }
            }
            SymbolID declared_in = object_class != nullptr ? object_class->m_name : INVALID_SYMBOL_ID;
            bool failed = false;
            const FunctionDeclNode* method = method_for_call(object_class, member->m_member, call, &declared_in, failed);
            if (failed) return;
            method = pick_const_pair(object_class, method, member->m_object, declared_in);
            if (method != nullptr && method->m_receiver.m_kind != ReceiverKind::None && method->m_receiver.m_kind != ReceiverKind::ByValue) {
                target = method;
                check_method_access(method, declared_in, member->m_span);
                receiver_object = member->m_object;
                display = name_of(declared_in) + "::" + display;
                if (method->m_is_dtor) m_diag.error(member->m_span, "T0068", "a destructor is not called: the value is dropped when it goes out of scope");
                if (method->m_receiver.m_kind == ReceiverKind::ByMutRef) check_mutable_receiver_chain(member, display);
            }
        }
        if (!member->m_generic_args.empty()) {
            // `r.collect<Vec<i32>>()`: the method's own type arguments, written at the call
            if (target != nullptr && target->m_type_params.empty()) {
                m_diag.error(member->m_span, "T0068", "'" + display + "' is not generic: remove the type arguments");
            } else if (target != nullptr && member->m_generic_args.size() > target->m_type_params.size()) {
                m_diag.error(member->m_span, "T0068", "'" + display + "' takes " + std::to_string(target->m_type_params.size()) + " type argument(s), the call gives " +
                                                      std::to_string(member->m_generic_args.size()));
            }
            for (const GenericArg& arg : member->m_generic_args) {
                if (arg.m_type != nullptr) check_type_access(arg.m_type, arg.m_type->m_span);
            }
        }
    } else {
        check_expression(call->m_callee);
    }

    size_t positional = 0;
    for (size_t k = 0; k < call->m_args.size(); ++k) {
        const ExprNode* value = call->m_args[k].m_expr;
        if (target != nullptr) {
            // a parameter that names none of the callee's own type parameters is a typed place for the value (`total(r.collect())`)
            const auto& params = target->m_params;
            size_t index = params.size();
            if (call->m_args[k].m_label == INVALID_SYMBOL_ID) {
                index = positional++;
            } else {
                for (size_t i = 0; i < params.size(); ++i) {
                    if (params[i].m_name == call->m_args[k].m_label) index = i;
                }
            }
            if (index < params.size() && !params[index].m_pack &&
                std::ranges::none_of(target->m_type_params, [&](const GenericParam& p) { return type_mentions(params[index].m_type, p.m_name); })) {
                mark_typed_place(value, params[index].m_type);
            }
        }
        // `v.filter((x) => *x > 0)`: a lambda with types left out takes them from the parameter it is passed to
        if (const auto* lambda = fast_cast<const LambdaExpr*>(value); lambda != nullptr && has_inferred_types(lambda->m_function)) {
            m_lambda_hint = lambda_argument_hint(call, k, target, receiver_object);
            m_lambda_hint.m_lambda = lambda;
        }
        check_expression(value);
    }
    if (builtin_serialize) {
        check_serialize_call(call);
    } else if (target != nullptr) {
        bind_arguments(target, call, display, receiver_object);
        check_target_type_args(target, call);
        if (target->m_receiver.m_kind == ReceiverKind::Deduced && receiver_object != nullptr && receiver_is_mutable(receiver_object)) {
            m_mutable_deduced_calls.insert(call);   // `&auto T` is `&T` here (and `&const T` on a const object)
        }
    } else if (const StaticType callee_type = infer_type(call->m_callee); callee_type.m_kind == StaticType::Kind::Function) {
        check_function_value_call(call, callee_type, callee_lambda, display);
    }

    // `this self` consumes the receiver: later uses are errors until it is assigned again.
    if (consuming_method != nullptr) {
        if (SymbolBinding* binding = lookup(receiver_name)) binding->m_is_moved = true;
    }
}

} // namespace fool

namespace fool {

StaticType TypeCheckerPass2::settle_tuple(StaticType type) const {
    // the literals of a written tuple take their default types once it is a variable's: an integer `i32`, a float `f64`
    if (type.m_kind != StaticType::Kind::Tuple) return type;
    type.m_literal = false;
    for (StaticType& element : type.m_params) {
        if (element.m_kind == StaticType::Kind::Tuple) {
            element = settle_tuple(element);
        } else if (element.m_literal && !element.m_char && (element.m_kind == StaticType::Kind::Int || element.m_kind == StaticType::Kind::Float)) {
            const bool is_float = element.m_kind == StaticType::Kind::Float;
            element.m_literal = false;
            element.m_bits = is_float ? 64 : 32;
            element.m_signed = true;
            element.m_name = StringInterner::get().intern(is_float ? "f64" : "i32");
        }
    }
    return type;
}

void TypeCheckerPass2::check_binding(const VarDeclNode* hidden) {
    // `var (a, b) = t;` takes a tuple apart by position, `var { x, y } = p;` a struct or class by field name.
    StaticType type = hidden->m_type != nullptr ? static_type_of(hidden->m_type) : settle_tuple(infer_type(hidden->m_initializer));
    if (!type.known()) return;
    if (hidden->m_take_arity >= 0) {
        if (type.m_kind != StaticType::Kind::Tuple) {
            m_diag.error(hidden->m_span, "T0069", "'var (...)' takes a tuple apart, and '" + describe(type) + "' is not a tuple" +
                                         (type.m_kind == StaticType::Kind::Named ? ": take a struct apart by field name ('var { a, b } = value;')" : ""));
            return;
        }
        if (static_cast<size_t>(hidden->m_take_arity) != type.m_params.size()) {
            m_diag.error(hidden->m_span, "T0069", "the binding names " + std::to_string(hidden->m_take_arity) + " element" + (hidden->m_take_arity == 1 ? "" : "s") +
                                         ", but '" + describe(type) + "' has " + std::to_string(type.m_params.size()) + " (write '_' for one you do not need)");
        }
        return;
    }
    const ClassDeclNode* cls = type.m_kind == StaticType::Kind::Named ? m_pass0.find_class(type.m_name, type.m_module) : nullptr;
    if (cls == nullptr) {
        m_diag.error(hidden->m_span, "T0069", "'var { ... }' takes a struct or class apart by field name, and '" + describe(type) + "' is not one" +
                                     (type.m_kind == StaticType::Kind::Tuple ? ": take a tuple apart by position ('var (a, b) = value;')" : ""));
        return;
    }
    if (std::ranges::any_of(cls->m_methods, [](const FunctionDeclNode* method) { return method->m_is_dtor; })) {
        m_diag.error(hidden->m_span, "T0069", "'" + name_of(cls->m_name) + "' has a destructor, so it cannot be taken apart: its fields are released together");
        return;
    }
    if (hidden->m_take_rest) return;
    std::vector<std::string> missing;
    for (const ParameterDecl& field : cls->m_fields) {
        if (!std::ranges::contains(hidden->m_take_fields, field.m_name)) missing.push_back("'" + name_of(field.m_name) + "'");
    }
    if (!missing.empty()) {
        std::string list;
        for (const std::string& name : missing) list += (list.empty() ? "" : ", ") + name;
        m_diag.error(hidden->m_span, "T0069", "'" + name_of(cls->m_name) + "' also has " + list + ": name " + (missing.size() == 1 ? "it" : "them") +
                                     ", or end the binding with '..' to leave the rest");
    }
}

} // namespace fool

namespace fool {

std::optional<StaticType> TypeCheckerPass2::generic_future_output(const ExprNode* awaited) {
    const auto* call = fast_cast<const CallExpr*>(awaited);
    const auto* id = call != nullptr ? fast_cast<const IdentifierExpr*>(call->m_callee) : nullptr;
    const FunctionDeclNode* fn = id != nullptr && lookup(id->m_identifier) == nullptr ? m_pass0.find_function_from(m_namespace, id->m_identifier) : nullptr;
    if (fn == nullptr || fn->m_type_params.empty() || fn->m_return_type == nullptr || fn->m_return_type->m_kind != TypeNodeKind::Path) return std::nullopt;
    using Map = std::unordered_map<SymbolID, StaticType>;
    const auto bare = [](const TypeNode* node) {   // a type written as one plain name: a type parameter, perhaps
        return node != nullptr && node->m_kind == TypeNodeKind::Path && node->m_path.size() == 1 && node->m_generic_args.empty() ? node->m_path[0] : INVALID_SYMBOL_ID;
    };
    const auto substituted = [&](const TypeNode* node, const Map& map) -> StaticType {
        if (const auto found = map.find(bare(node)); found != map.end()) return found->second;
        if (node != nullptr && node->m_kind == TypeNodeKind::Tuple) {
            StaticType tuple;
            tuple.m_kind = StaticType::Kind::Tuple;
            for (const TypeNode* element : node->m_param_types) {
                const auto found = map.find(bare(element));
                tuple.m_params.push_back(found != map.end() ? found->second : static_type_of(element));
            }
            return tuple;
        }
        return static_type_of(node);
    };
    Map bound;
    for (size_t i = 0; i < fn->m_params.size() && i < call->m_args.size(); ++i) {
        if (const SymbolID name = bare(fn->m_params[i].m_type); name != INVALID_SYMBOL_ID) {
            if (const StaticType argument = infer_type(call->m_args[i].m_expr); argument.known()) bound[name] = argument;
        }
    }
    for (const GenericParam& param : fn->m_type_params) {   // `A: Future<TA>`: TA is what awaiting A gives
        const TypeNode* bound_by = param.m_constraint;
        if (bound_by == nullptr || bound_by->m_kind != TypeNodeKind::Path || bound_by->m_path.empty() || text_of(bound_by->m_path.back()) != "Future" ||
            bound_by->m_generic_args.size() != 1 || !bound.contains(param.m_name)) {
            continue;
        }
        if (const SymbolID output = bare(bound_by->m_generic_args[0].m_type); output != INVALID_SYMBOL_ID) {
            if (auto produced = future_output(bound.at(param.m_name)); produced && produced->known()) bound[output] = *produced;
        }
    }
    // the returned class's own parameters, then the `Poll<...>` its poll gives
    const TypeNode* returned = fn->m_return_type;
    const ClassDeclNode* cls = m_pass0.find_class(returned->m_path.back());
    if (cls == nullptr || cls->m_type_params.size() != returned->m_generic_args.size()) return std::nullopt;
    Map of_class;
    for (size_t k = 0; k < cls->m_type_params.size(); ++k) of_class[cls->m_type_params[k].m_name] = substituted(returned->m_generic_args[k].m_type, bound);
    const FunctionDeclNode* poll = m_pass0.find_method(cls, StringInterner::get().intern("poll"));
    if (poll == nullptr || poll->m_return_type == nullptr || poll->m_return_type->m_generic_args.size() != 1) return std::nullopt;
    StaticType output = substituted(poll->m_return_type->m_generic_args[0].m_type, of_class);
    if (!output.known()) return std::nullopt;
    if (output.m_kind == StaticType::Kind::Tuple && std::ranges::any_of(output.m_params, [](const StaticType& element) { return !element.known(); })) return std::nullopt;
    return output;
}

std::optional<StaticType> TypeCheckerPass2::future_output(const StaticType& type) const {
    if (type.m_kind == StaticType::Kind::Future) return type.m_pointee ? *type.m_pointee : StaticType{};
    // a hand-written future: a class with `fn poll(this &self, cx: &Context) -> Poll<T>`
    const ClassDeclNode* cls = type.m_kind == StaticType::Kind::Named ? m_pass0.find_class(type.m_name, type.m_module) : nullptr;
    if (cls == nullptr) return std::nullopt;
    const FunctionDeclNode* poll = m_pass0.find_method(cls, StringInterner::get().intern("poll"));
    if (poll == nullptr || poll->m_return_type == nullptr) return std::nullopt;
    const TypeNode* result = poll->m_return_type;
    if (result->m_kind != TypeNodeKind::Path || result->m_path.empty() || text_of(result->m_path.back()) != "Poll" || result->m_generic_args.size() != 1) {
        return std::nullopt;
    }
    return static_type_of(result->m_generic_args[0].m_type);
}

} // namespace fool

namespace fool {

namespace {

/// `@unsafe_sendable class C { ... }`: the programmer vouches that a C (and a `*C`) may move to another thread.
bool marked_unsafe_sendable(const ClassDeclNode* cls) {
    return cls != nullptr && std::ranges::any_of(cls->m_attributes, [](const AttributeNode& attr) { return name_of(attr.m_name) == "unsafe_sendable"; });
}

/// A class of the standard library (`std`, `std:async`, ...).
bool from_standard_library(const DeclNode* decl) {
    if (decl->m_module == INVALID_SYMBOL_ID) return false;
    const std::string module = name_of(decl->m_module);
    return module == "std" || module.starts_with("std:") || module.starts_with("std.") || module.starts_with("@std");
}

/// The local variables of a function body, in nested blocks too (not in `@if` branches, which may be for another target).
void collect_locals(const StmtNode* stmt, std::vector<const VarDeclNode*>& out) {
    if (stmt == nullptr) return;
    if (const auto* decl = fast_cast<const DeclStmt*>(stmt)) {
        if (const auto* var = fast_cast<const VarDeclNode*>(decl->m_decl)) out.push_back(var);
    } else if (const auto* block = fast_cast<const BlockStmt*>(stmt)) {
        for (const StmtNode* inner : block->m_statements) collect_locals(inner, out);
    } else if (const auto* branch = fast_cast<const IfStmt*>(stmt)) {
        collect_locals(branch->m_then, out);
        collect_locals(branch->m_else, out);
    } else if (const auto* loop = fast_cast<const WhileStmt*>(stmt)) {
        collect_locals(loop->m_body, out);
    } else if (const auto* for_loop = fast_cast<const ForStmt*>(stmt)) {
        collect_locals(for_loop->m_init, out);
        collect_locals(for_loop->m_body, out);
    } else if (const auto* match = fast_cast<const MatchStmt*>(stmt)) {
        for (const MatchArm& arm : match->m_arms) collect_locals(arm.m_body, out);
    }
}

} // namespace

std::string TypeCheckerPass2::unsendable_in(const StaticType& type, const std::string& path, int depth) const {
    if (depth > 8) return {};
    const std::string why = ", which another thread may not use; spawn runs the task on any worker thread (use spawnLocal";
    switch (type.m_kind) {
        case StaticType::Kind::Pointer:
            if (type.m_pointee && type.m_pointee->m_kind == StaticType::Kind::Named && marked_unsafe_sendable(m_pass0.find_class(type.m_pointee->m_name))) return {};
            return "'" + path + "' (" + describe(type) + "), a raw pointer" + why + ", or mark the pointee class @unsafe_sendable)";
        case StaticType::Kind::Optional: return type.m_pointee ? unsendable_in(*type.m_pointee, path, depth + 1) : std::string();
        case StaticType::Kind::Array: return type.m_pointee ? unsendable_in(*type.m_pointee, path + "[]", depth + 1) : std::string();
        case StaticType::Kind::Tuple:
            for (size_t i = 0; i < type.m_params.size(); ++i) {
                if (std::string found = unsendable_in(type.m_params[i], path + "." + std::to_string(i), depth + 1); !found.empty()) return found;
            }
            return {};
        case StaticType::Kind::Named: {
            const ClassDeclNode* cls = m_pass0.find_class(type.m_name);
            if (cls == nullptr || marked_unsafe_sendable(cls)) return {};
            const std::string name = name_of(type.m_name);
            if (from_standard_library(cls)) {
                // trusted, but for the types that only their own thread may use; a generic one (`Vec<T>`) is trusted whatever its
                // arguments, which a StaticType does not carry
                if (name == "Rc" || name == "Weak") return "'" + path + "' (" + describe(type) + "), a " + name + " with a count that is not atomic" + why + ", or Arc)";
                if (name == "MutexGuard" || name == "Scope") return "'" + path + "' (" + describe(type) + "), a " + name + " tied to the thread that made it" + why + ")";
                return {};
            }
            if (!cls->m_type_params.empty()) return {};   // a generic class without its arguments: the written type is checked instead
            for (const ParameterDecl& field : cls->m_fields) {
                if (std::string found = unsendable_in_type(field.m_type, path + "." + name_of(field.m_name), depth + 1, nullptr); !found.empty()) return found;
            }
            return {};
        }
        default: return {};   // references and views: the spawn-borrow check refuses them
    }
}

std::string TypeCheckerPass2::unsendable_in_type(const TypeNode* node, const std::string& path, int depth, const SendableArgs* args) const {
    if (node == nullptr || depth > 8) return {};
    const std::string why = ", which another thread may not use; spawn runs the task on any worker thread (use spawnLocal";
    // a parameter of the generic class looked into: the type written for it, where it was written
    if (node->m_kind == TypeNodeKind::Path && node->m_path.size() == 1 && node->m_generic_args.empty() && args != nullptr) {
        for (const auto& [name, written] : args->m_args) {
            if (name == node->m_path.front()) return unsendable_in_type(written, path, depth + 1, args->m_written_in);
        }
    }
    switch (node->m_kind) {
        case TypeNodeKind::Pointer: {
            const TypeNode* pointee = node->m_inner;
            const SendableArgs* pointee_args = args;
            while (pointee != nullptr && pointee->m_kind == TypeNodeKind::Path && pointee->m_path.size() == 1 && pointee->m_generic_args.empty() &&
                   pointee_args != nullptr) {   // `*T` with T a parameter: what T stands for
                const TypeNode* found = nullptr;
                for (const auto& [name, written] : pointee_args->m_args) {
                    if (name == pointee->m_path.front()) found = written;
                }
                if (found == nullptr) break;
                pointee = found;
                pointee_args = pointee_args->m_written_in;
            }
            if (pointee != nullptr && pointee->m_kind == TypeNodeKind::Path && !pointee->m_path.empty() &&
                marked_unsafe_sendable(m_pass0.find_class(pointee->m_path.back()))) return {};
            const StaticType shown = static_type_of(node);
            return "'" + path + "' (" + (shown.known() ? describe(shown) : std::string("a pointer")) + "), a raw pointer" + why +
                   ", or mark the pointee class @unsafe_sendable)";
        }
        case TypeNodeKind::Optional: return unsendable_in_type(node->m_inner, path, depth + 1, args);
        case TypeNodeKind::Array: return unsendable_in_type(node->m_inner, path + "[]", depth + 1, args);
        case TypeNodeKind::Tuple:
            for (size_t i = 0; i < node->m_param_types.size(); ++i) {
                if (std::string found = unsendable_in_type(node->m_param_types[i], path + "." + std::to_string(i), depth + 1, args); !found.empty()) return found;
            }
            return {};
        case TypeNodeKind::Path: break;
        default: return {};   // references (the spawn-borrow check), function values, types computed later
    }
    if (node->m_path.empty()) return {};
    const ClassDeclNode* cls = m_pass0.find_class(node->m_path.back());
    if (cls == nullptr) return {};   // primitives, enums, a parameter of the function (known once instantiated)
    if (marked_unsafe_sendable(cls)) return {};
    if (node->m_generic_args.empty()) return unsendable_in(static_type_of(node), path, depth);
    if (from_standard_library(cls)) {
        const std::string name = name_of(cls->m_name);
        if (name == "Rc" || name == "Weak") return "'" + path + "', a " + name + " with a count that is not atomic" + why + ", or Arc)";
        if (name == "MutexGuard" || name == "Scope") return "'" + path + "', a " + name + " tied to the thread that made it" + why + ")";
        // a container owns what it holds (Vec<T>, HashMap<K, V>, Box<T>): Sendable when its arguments are
        for (size_t i = 0; i < node->m_generic_args.size(); ++i) {
            const std::string inner = path + "<" + std::to_string(i) + ">";
            if (std::string found = unsendable_in_type(node->m_generic_args[i].m_type, inner, depth + 1, args); !found.empty()) return found;
        }
        return {};
    }
    // a generic class of the program: its fields, with the arguments put in for its parameters
    SendableArgs inner;
    inner.m_written_in = args;
    for (size_t i = 0; i < cls->m_type_params.size() && i < node->m_generic_args.size(); ++i) {
        if (node->m_generic_args[i].m_type != nullptr) inner.m_args.emplace_back(cls->m_type_params[i].m_name, node->m_generic_args[i].m_type);
    }
    for (const ParameterDecl& field : cls->m_fields) {
        if (std::string found = unsendable_in_type(field.m_type, path + "." + name_of(field.m_name), depth + 1, &inner); !found.empty()) return found;
    }
    return {};
}

void TypeCheckerPass2::check_spawn_sendable(const CallExpr* inner, const FunctionDeclNode* task) {
    const std::string lead = "the task '" + name_of(task->m_name) + "' holds ";
    // `spawn(job.run())` with `this self`: the receiver moves into the frame
    if (task->m_receiver.m_kind == ReceiverKind::ByValue) {
        if (const auto* member = fast_cast<const MemberExpr*>(inner->m_callee)) {
            if (const std::string found = unsendable_in(infer_type(member->m_object), "self", 0); !found.empty()) {
                report_check("sendable", member->m_object->m_span, "T0070", lead + found);
                return;
            }
        }
    }
    for (size_t i = 0; i < inner->m_args.size(); ++i) {
        const ExprNode* arg = inner->m_args[i].m_expr;
        const std::string shown = i < task->m_params.size() ? name_of(task->m_params[i].m_name) : std::to_string(i);
        // the parameter's written type keeps its generic arguments (`Vec<*u8>`); the argument's inferred type may have lost them
        std::string found = i < task->m_params.size() ? unsendable_in_type(task->m_params[i].m_type, shown, 0, nullptr) : std::string();
        if (found.empty()) found = unsendable_in(infer_type(arg), shown, 0);
        if (!found.empty()) {
            report_check("sendable", arg->m_span, "T0070", lead + found);
            return;
        }
    }
    // the frame also keeps the task's locals (it may move to another worker at each await): by their written type, else by the
    // written type of what makes them (a cast, a call's result type), else by the type inferred for their initializer
    std::vector<const VarDeclNode*> locals;
    for (const StmtNode* stmt : task->m_body) collect_locals(stmt, locals);
    for (const VarDeclNode* var : locals) {
        const std::string name = name_of(var->m_name);
        std::string found;
        if (var->m_type != nullptr) {
            found = unsendable_in_type(var->m_type, name, 0, nullptr);
        } else if (const auto* cast = fast_cast<const CastExpr*>(var->m_initializer); cast != nullptr && cast->m_target != nullptr) {
            found = unsendable_in_type(cast->m_target, name, 0, nullptr);
        } else if (const auto* intrinsic = fast_cast<const IntrinsicCallExpr*>(var->m_initializer);
                   intrinsic != nullptr && intrinsic->m_type != nullptr && name_of(intrinsic->m_name) == "reinterpret_cast") {
            found = unsendable_in_type(intrinsic->m_type, name, 0, nullptr);
        } else if (var->m_initializer != nullptr) {
            const FunctionDeclNode* callee = nullptr;
            const ClassDeclNode* owner = nullptr;
            if (const auto* call = fast_cast<const CallExpr*>(var->m_initializer)) {
                callee = resolve_callee(call);
                if (callee == nullptr) {
                    if (const ResolvedCall* resolved = find_resolved_call(call)) callee = resolved->m_callee;
                }
                if (callee != nullptr) {
                    if (callee->m_owner != INVALID_SYMBOL_ID) owner = m_pass0.find_class(callee->m_owner);
                    else if (const auto* member = fast_cast<const MemberExpr*>(call->m_callee)) owner = receiver_class(member->m_object);
                }
            }
            // a generic function's result (`-> T`), or a generic class's method's (`v.asPtr()` is `*T`), names a parameter: only
            // the inferred type can tell
            if (callee != nullptr && callee->m_type_params.empty() && (owner == nullptr || owner->m_type_params.empty())) {
                found = unsendable_in_type(callee->m_return_type, name, 0, nullptr);
            }
            if (found.empty()) found = unsendable_in(infer_type(var->m_initializer), name, 0);
        }
        if (!found.empty()) {
            report_check("sendable", inner->m_span, "T0070", lead + "its local " + found);
            return;
        }
    }
}

std::string TypeCheckerPass2::borrow_in(const StaticType& type, const std::string& path, int depth) const {
    if (depth > 8) return {};
    switch (type.m_kind) {
        case StaticType::Kind::Reference: return "'" + path + "' is a reference";
        case StaticType::Kind::Pointer:
            // design-async.md 6.1: a pointer to a class marked @unsafe_sendable is the programmer's promise
            if (type.m_pointee && type.m_pointee->m_kind == StaticType::Kind::Named && marked_unsafe_sendable(m_pass0.find_class(type.m_pointee->m_name))) return {};
            return "'" + path + "' is a raw pointer, which says nothing about how long its target lives";
        case StaticType::Kind::Optional: return type.m_pointee ? borrow_in(*type.m_pointee, path, depth + 1) : std::string();
        case StaticType::Kind::Array: return type.m_pointee ? borrow_in(*type.m_pointee, path + "[]", depth + 1) : std::string();
        case StaticType::Kind::Tuple:
            for (size_t i = 0; i < type.m_params.size(); ++i) {
                if (std::string found = borrow_in(type.m_params[i], path + "." + std::to_string(i), depth + 1); !found.empty()) return found;
            }
            return {};
        case StaticType::Kind::Named: {
            const std::string name = name_of(type.m_name);
            if (name == "StringView" || name == "Slice" || name == "ConstSlice") return "'" + path + "' is a " + name + " into data the task does not own";
            const ClassDeclNode* cls = m_pass0.find_class(type.m_name);
            if (cls == nullptr || !cls->m_type_params.empty()) return {};   // a generic class: checked once instantiated (not yet)
            // a standard-library class owns what its pointer fields point at (a TcpStream's registration, a Vec's buffer); its views
            // are named above
            if (from_standard_library(cls)) return {};
            for (const ParameterDecl& field : cls->m_fields) {
                if (field.m_type == nullptr) continue;
                if (std::string found = borrow_in(static_type_of(field.m_type), path + "." + name_of(field.m_name), depth + 1); !found.empty()) return found;
            }
            return {};
        }
        default: return {};
    }
}

void TypeCheckerPass2::check_spawn_borrow(const CallExpr* call, bool awaited) {
    const FunctionDeclNode* spawner = resolve_callee(call);
    if (spawner == nullptr || spawner->m_module == INVALID_SYMBOL_ID || !name_of(spawner->m_module).contains("async")) return;
    const std::string spawner_name = name_of(spawner->m_name);
    if (spawner_name == "scope" && spawner->m_receiver.m_kind == ReceiverKind::None && !awaited) {
        // its children may borrow this function's locals: the scope must finish (or be dropped) before they go
        m_diag.error(call->m_span, "T0071", "a 'scope(...)' must be awaited where it is written ('await scope(...)'): its children may borrow from this "
                                   "function, so the scope cannot be kept or passed on");
        return;
    }
    if (spawner_name == "spawnBlocking" && spawner->m_receiver.m_kind == ReceiverKind::None && call->m_args.size() == 2) {
        // the job runs on another thread: what it reads must be its own (the input moves in) and its function must bring nothing along
        const std::string why = ": a blocking job runs on another thread, which must not hold references into this function; move what it needs in as the input";
        const ExprNode* work = call->m_args[1].m_expr;
        if (const auto* lambda = fast_cast<const LambdaExpr*>(work)) {
            if (!lambda->m_captures.empty()) {
                report_check("sendable", lambda->m_captures.front().m_span, "T0071", "the job's lambda captures '" + name_of(lambda->m_captures.front().m_name) + "'" + why);
            }
        } else if (const auto* id = fast_cast<const IdentifierExpr*>(work); id == nullptr || lookup(id->m_identifier) != nullptr) {
            report_check("sendable", work->m_span, "T0071", "pass a named function or a lambda written here (a function value may carry captures)" + why);
        }
        if (const std::string found = borrow_in(infer_type(call->m_args[0].m_expr), "input", 0); !found.empty()) {
            report_check("sendable", call->m_args[0].m_expr->m_span, "T0071", "the job's input holds a view: " + found + why);
        }
        return;
    }
    // `s.spawn(...)` of a Scope may borrow: the scope ends before what it borrows
    if ((spawner_name != "spawnLocal" && spawner_name != "spawn") || spawner->m_receiver.m_kind != ReceiverKind::None || call->m_args.empty()) return;
    const ExprNode* future = call->m_args[0].m_expr;
    const std::string hint = ": the task may outlive what it points at; pass an owned value (a String, a Vec) or use 'scope' (see docs/workarounds.md)";
    // `spawnLocal(work(a, b))`: the arguments become the frame's parameters
    if (const auto* inner = fast_cast<const CallExpr*>(future)) {
        const FunctionDeclNode* task = resolve_callee(inner);
        if (task == nullptr) {
            if (const ResolvedCall* resolved = find_resolved_call(inner)) task = resolved->m_callee;   // a method call
        }
        if (task != nullptr && task->m_is_async) {
            // with spawn-borrow off, the pool's `sendable` check still looks at what the frame holds
            const bool sendable_after = spawner_name == "spawn" && m_checks.level("spawn-borrow") == CheckLevel::Off;
            // `spawnLocal(c.bump(1))` with `this &self` / `&const self`: the task keeps a reference to `c`
            if (task->m_receiver.m_kind != ReceiverKind::None && task->m_receiver.m_kind != ReceiverKind::ByValue) {
                const auto* member = fast_cast<const MemberExpr*>(inner->m_callee);
                const auto* object = member != nullptr ? fast_cast<const IdentifierExpr*>(member->m_object) : nullptr;
                if (object == nullptr || lookup(object->m_identifier) != nullptr) {   // a global object lives as long as the program
                    report_check("spawn-borrow", inner->m_span, "T0071", "the task '" + name_of(task->m_name) + "' would borrow from its caller: its receiver 'self' is a reference" + hint);
                    if (!sendable_after) return;
                }
            }
            for (size_t i = 0; i < inner->m_args.size(); ++i) {
                const ExprNode* arg = inner->m_args[i].m_expr;
                if (fast_cast<const StringLiteralExpr*>(arg) != nullptr) continue;   // a literal's view points at static data
                if (const auto* unary = fast_cast<const UnaryExpr*>(arg); unary != nullptr && unary->m_op == TokenKind::Ampersand) {
                    // `&GLOBAL` lives as long as the program
                    if (const auto* id = fast_cast<const IdentifierExpr*>(unary->m_operand); id != nullptr && lookup(id->m_identifier) == nullptr) continue;
                }
                const std::string shown = i < task->m_params.size() ? name_of(task->m_params[i].m_name) : std::to_string(i);
                const std::string found = borrow_in(infer_type(arg), shown, 0);
                if (!found.empty()) {
                    report_check("spawn-borrow", arg->m_span, "T0071", "the task '" + name_of(task->m_name) + "' would borrow from its caller: " + found + hint);
                    if (!sendable_after) return;
                    break;
                }
            }
            if (spawner_name == "spawn") check_spawn_sendable(inner, task);   // the pool's worker threads take the frame (design-async.md 7)
            return;
        }
    }
    const std::string found = borrow_in(infer_type(future), "future", 0);
    if (!found.empty()) report_check("spawn-borrow", future->m_span, "T0071", "the spawned future borrows from its caller: " + found + hint);
}

} // namespace fool
