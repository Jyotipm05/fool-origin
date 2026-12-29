//
// Created by jmbab on 17-11-2026.
//

/**
 * @file TypeCheckerLambda.cpp
 * @brief Pass 2 (part 5): lambdas, function values and explicit captures.
 *
 *     twice = (x: i32) -> i32 { return x * 2; };          // a lambda; `twice(3)` and `twice(x = 3)` both work
 *     run(capture=[counter, log]) { counter = counter + 1; }   // trailing block passed as the last argument
 *
 * A lambda body is checked as if it were a function of its own. The only names it can see besides its parameters
 * and locals are the variables listed in its capture list and program-wide functions, types and constants.
 * Using any other variable of the enclosing code, or any mutable global, is an error, so what a block like
 * `thread_task(capture=[a, b]) { ... }` can touch is exactly what its capture list says. Captured variables are
 * shared with the enclosing code (captured by reference); they keep their type, constness and moved state.
 * The guarantee covers names written inside the body: what a called function does with other globals is not tracked.
 *
 * Types can be left out where the lambda goes somewhere that names them, one way only (the body never picks a type):
 *
 *     v.filter((x) => *x > 0);                  // `x` takes the parameter type of `filter`'s `fn(&const T) -> bool`
 *     const twice: fn(i32) -> i32 = (x) => x * 2;
 *     v.filter((*x) => x > 0);                  // `x` is the value read through the `&const T` passed (a copy)
 *
 * Here the parameter's type is known when the callee is not generic, or its generics are the receiver's known arguments; a
 * generic callee's own parameters are known once instantiated, so the lowering gives those (and reports what stays unknown).
 */

module;

#include <cstddef>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

module fool.sema;

namespace fool {

namespace {

std::string name_of(SymbolID id) { return std::string(StringInterner::get().resolve(id)); }

/// `type` with each Named that is one of `names` (and has no arguments) replaced by the matching type (Unknown when not known).
StaticType substitute(const StaticType& type, const std::vector<SymbolID>& names, const std::vector<StaticType>& types) {
    if (type.m_kind == StaticType::Kind::Named && type.m_params.empty()) {
        for (size_t i = 0; i < names.size(); ++i) {
            if (names[i] == type.m_name) return types[i];
        }
        return type;
    }
    if (type.m_pointee == nullptr && type.m_params.empty()) return type;
    StaticType copy = type;
    if (copy.m_pointee) copy.m_pointee = std::make_shared<StaticType>(substitute(*copy.m_pointee, names, types));
    for (StaticType& param : copy.m_params) param = substitute(param, names, types);
    return copy;
}

} // namespace

bool TypeCheckerPass2::is_enclosing_variable(SymbolID name) const {
    for (const auto& scopes : m_enclosing_scopes) {
        for (const auto& scope : scopes) {
            for (const SymbolBinding& binding : scope) {
                if (binding.m_name == name) return true;
            }
        }
    }
    return false;
}

bool TypeCheckerPass2::report_uncaptured(SymbolID name, SourceSpan span) {
    if (m_enclosing_scopes.empty()) return false;
    if (lookup(name) != nullptr) return false;
    const std::string text = name_of(name);
    if (is_enclosing_variable(name)) {
        m_diag.error(span, "T0072", "'" + text + "' belongs to the enclosing code and is not captured by this lambda: add it to the capture list, e.g. capture=[" + text + "]");
        return true;
    }
    if (const VarDeclNode* global = m_pass0.find_global(name); global != nullptr && global->m_kind == BindingKind::Mutable) {
        m_diag.error(span, "T0072", "global variable '" + text + "' is not captured by this lambda: add it to the capture list, e.g. capture=[" + text + "]");
        return true;
    }
    return false;
}

TypeCheckerPass2::LambdaHint TypeCheckerPass2::lambda_argument_hint(const CallExpr* call, size_t index, const FunctionDeclNode* target,
                                                                    const ExprNode* receiver) {
    LambdaHint hint;
    hint.m_deferred = true;
    const CallArg& arg = call->m_args[index];
    if (target == nullptr) {
        // a function value: `apply(f)` with `apply: fn(fn(i32) -> i32)`; its parameters are positional
        const StaticType callee = infer_type(call->m_callee);
        if (callee.m_kind == StaticType::Kind::Function && arg.m_label == INVALID_SYMBOL_ID && index < callee.m_params.size()) {
            hint.m_expected = callee.m_params[index];
            hint.m_deferred = hint.m_expected.m_kind != StaticType::Kind::Function;
        }
        return hint;
    }
    const std::vector<ParameterDecl>& params = target->m_params;
    size_t slot = 0;
    if (arg.m_label != INVALID_SYMBOL_ID) {
        while (slot < params.size() && params[slot].m_name != arg.m_label) ++slot;
    } else {
        for (size_t k = 0; k < index; ++k) slot += call->m_args[k].m_label == INVALID_SYMBOL_ID ? 1 : 0;
    }
    if (slot >= params.size() || params[slot].m_pack) return hint;   // reported by bind_arguments, or a pack's own type
    hint.m_expected = static_type_of(params[slot].m_type);
    // A generic callee: the class's parameters are the receiver's arguments when its type is known here; the function's own are
    // known only per instance (Unknown here)
    std::vector<SymbolID> names;
    std::vector<StaticType> types;
    const ClassDeclNode* owner = target->m_owner != INVALID_SYMBOL_ID ? m_pass0.find_class(target->m_owner) : nullptr;
    if (owner == nullptr && receiver != nullptr) owner = receiver_class(receiver);
    if (owner != nullptr && !owner->m_type_params.empty()) {
        StaticType object = receiver != nullptr ? infer_type(receiver) : StaticType{};
        while (object.is_view() && object.m_pointee) object = StaticType(*object.m_pointee);
        const bool known = object.m_kind == StaticType::Kind::Named && object.m_name == owner->m_name;
        for (size_t k = 0; k < owner->m_type_params.size(); ++k) {
            names.push_back(owner->m_type_params[k].m_name);
            types.push_back(known && !owner->m_type_params[k].m_pack && k < object.m_params.size() ? object.m_params[k] : StaticType{});
        }
    }
    for (const GenericParam& param : target->m_type_params) {
        names.push_back(param.m_name);
        types.emplace_back();
    }
    if (!names.empty()) hint.m_expected = substitute(hint.m_expected, names, types);
    hint.m_deferred = !names.empty() || hint.m_expected.m_kind != StaticType::Kind::Function;
    return hint;
}

void TypeCheckerPass2::infer_lambda_types(const LambdaExpr* lambda, const StaticType& expected, bool deferred) {
    const FunctionDeclNode* fn = lambda->m_function;
    const StaticType* function = expected.m_kind == StaticType::Kind::Function ? &expected : nullptr;
    // A type that does not fit (not a function, another number of parameters) is reported where the lambda is passed or stored.
    const bool quiet = deferred || (expected.known() && (function == nullptr || function->m_params.size() != fn->m_params.size()));
    for (size_t i = 0; i < fn->m_params.size(); ++i) {
        const ParameterDecl& param = fn->m_params[i];
        if (!is_inferred_type(param.m_type)) continue;
        if (function != nullptr && i < function->m_params.size() && function->m_params[i].known()) {
            m_computed_types.insert_or_assign(param.m_type, function->m_params[i]);
            continue;
        }
        m_computed_types.erase(param.m_type);
        if (quiet) continue;
        const std::string name = name_of(param.m_name);
        m_diag.error(param.m_span, "T0073", "cannot infer the type of lambda parameter '" + name + "': write it, e.g. '(" + name +
                                            (name.starts_with('*') ? ": &const i32)'" : ": i32)'"));
    }
    if (is_inferred_type(fn->m_return_type)) {
        // the result the context expects; otherwise found from the body once it is checked (check_lambda)
        if (function != nullptr && function->m_pointee && function->m_pointee->known()) {
            m_computed_types.insert_or_assign(fn->m_return_type, *function->m_pointee);
        } else {
            m_computed_types.erase(fn->m_return_type);
        }
    }
}

void TypeCheckerPass2::check_lambda(const LambdaExpr* lambda) {
    const FunctionDeclNode* fn = lambda->m_function;
    const LambdaHint hint = std::exchange(m_lambda_hint, LambdaHint{});   // a lambda inside this one gets its own
    if (fn == nullptr) return;

    // 0. Types left out: from where the lambda goes (an argument's parameter, a declared variable, the function's result)
    const bool infers = has_inferred_types(fn);
    if (infers) {
        if (hint.m_lambda == lambda) {
            infer_lambda_types(lambda, hint.m_expected, hint.m_deferred);
        } else if (lambda->m_declared_type != nullptr) {
            infer_lambda_types(lambda, static_type_of(lambda->m_declared_type), false);
        } else if (lambda->m_is_returned && m_current_fn != nullptr) {
            // an enclosing lambda's own inferred result may be known only when lowered
            infer_lambda_types(lambda, static_type_of(m_current_fn->m_return_type), is_inferred_type(m_current_fn->m_return_type));
        } else {
            infer_lambda_types(lambda, StaticType{}, false);
        }
    }

    // 1. Resolve the capture list in the enclosing code, before its scopes are set aside.
    std::vector<SymbolBinding> captured;
    std::set<SymbolID> seen;
    for (const CaptureName& capture : lambda->m_captures) {
        const std::string text = name_of(capture.m_name);
        if (!seen.insert(capture.m_name).second) {
            m_diag.error(capture.m_span, "T0073", "'" + text + "' is captured more than once");
            continue;
        }
        if (SymbolBinding* outer = lookup(capture.m_name)) {
            if (outer->m_is_moved) m_diag.error(capture.m_span, "T0073", "use of moved value '" + text + "'");
            outer->m_escaped = true;
            m_any_escaped = true;   // captured by reference: calling the lambda may change it
            SymbolBinding copy = *outer;
            copy.m_narrowed = false; // the enclosing code may change it while the lambda lives
            copy.m_holds = nullptr;  // what it holds lives in the enclosing code, which outlives the lambda's calls
            captured.push_back(std::move(copy));
        } else if (const VarDeclNode* global = m_pass0.find_global(capture.m_name)) {
            captured.push_back(make_binding(capture.m_name, global->m_type, global->m_kind, capture.m_span));
        } else {
            m_diag.error(capture.m_span, "T0073", "cannot capture '" + text + "': there is no variable of that name here");
        }
    }

    // 2. Check the body like a function of its own, with only the captures visible.
    m_enclosing_scopes.push_back(std::move(m_scopes));
    m_scopes.clear();
    std::vector<std::vector<UnresolvedUse>> saved_unresolved = std::move(m_unresolved);
    m_unresolved.clear();
    std::vector<SymbolID> saved_log = std::move(m_narrow_log);
    std::vector<size_t> saved_marks = std::move(m_narrow_marks);
    m_narrow_log.clear();
    m_narrow_marks.clear();
    const FunctionDeclNode* saved_fn = m_current_fn;
    const ClassDeclNode* saved_owner = m_current_owner;
    const int saved_loops = m_loop_depth;
    m_current_fn = fn;
    m_current_owner = nullptr;
    m_loop_depth = 0;

    push_scope();
    for (SymbolBinding& binding : captured) m_scopes.back().push_back(std::move(binding));
    push_scope();

    for (const ParameterDecl& param : fn->m_params) {
        if (lookup_in_current_scope(param.m_name) != nullptr) {
            m_diag.error(param.m_span, "T0073", "duplicate parameter name '" + name_of(param.m_name) + "'");
            continue;
        }
        SymbolBinding binding = make_binding(param.m_name, param.m_type, BindingKind::Mutable, param.m_span);
        if (is_inferred_type(param.m_type)) {
            // its shape comes from the inferred type, not from the placeholder written for it
            const StaticType& type = binding.m_static_type;
            const StaticType* shape = type.is_optional() && type.m_pointee ? type.m_pointee.get() : &type;
            binding.m_is_view = shape->is_view();
            binding.m_is_pointer = shape->m_kind == StaticType::Kind::Pointer;
            binding.m_is_const_view = shape->is_view() && shape->m_const;
            const StaticType* named = &type;
            while ((named->is_view() || named->is_optional()) && named->m_pointee) named = named->m_pointee.get();
            binding.m_type_name = named->m_kind == StaticType::Kind::Named ? named->m_name : INVALID_SYMBOL_ID;
        }
        if (StringInterner::get().resolve(param.m_name).starts_with('*') && binding.m_static_type.known() && !binding.m_static_type.is_view()) {
            const std::string name = name_of(param.m_name).substr(1);
            m_diag.error(param.m_span, "T0073", "'(*" + name + ")' reads the value a reference points to, but this parameter is '" + describe(binding.m_static_type) +
                                                "': write '(" + name + ")'");
        }
        declare(std::move(binding));
    }
    check_statements(fn->m_body);
    if (infers && is_inferred_type(fn->m_return_type) && !m_computed_types.contains(fn->m_return_type)) {
        // `(x) => expr` where nothing gives the result: the type of `expr` (any other body without `-> R` returns nothing)
        if (const ReturnStmt* result = lambda_result_statement(fn)) {
            if (StaticType type = infer_type(result->m_value); type.known()) m_computed_types.emplace(fn->m_return_type, std::move(type));
        } else {
            StaticType none;
            none.m_kind = StaticType::Kind::Void;
            m_computed_types.emplace(fn->m_return_type, std::move(none));
        }
    }
    const auto returns_nothing = [&] {   // an inferred result that is `void`, or not known before the lowering
        const StaticType::Kind kind = static_type_of(fn->m_return_type).m_kind;
        return kind == StaticType::Kind::Void || kind == StaticType::Kind::Unknown;
    };
    if (fn->m_return_type != nullptr && fn->m_return_type->m_kind != TypeNodeKind::Never && !always_returns(fn->m_body) &&
        !(infers && is_inferred_type(fn->m_return_type) && returns_nothing())) {
        m_diag.error(fn->m_span, "T0073", "lambda does not return a value on all paths");
    }
    pop_scope();
    pop_scope();

    m_loop_depth = saved_loops;
    m_current_owner = saved_owner;
    m_current_fn = saved_fn;
    m_narrow_log = std::move(saved_log);
    m_narrow_marks = std::move(saved_marks);
    m_scopes = std::move(m_enclosing_scopes.back());
    m_enclosing_scopes.pop_back();
    m_unresolved = std::move(saved_unresolved);
}

void TypeCheckerPass2::check_function_value_call(const CallExpr* call, const StaticType& callee, const LambdaExpr* lambda,
                                                 const std::string& display) {
    // The variable still holds the lambda it was initialized with: its parameter names, defaults and
    // labels work exactly like a function's.
    if (lambda != nullptr && lambda->m_function != nullptr) {
        bind_arguments(lambda->m_function, call, display, nullptr);
        return;
    }
    const std::string name = display.empty() ? "function value" : "'" + display + "'";
    bool labelled = false;
    for (const CallArg& arg : call->m_args) {
        if (arg.m_label == INVALID_SYMBOL_ID) continue;
        labelled = true;
        m_diag.error(arg.m_span, "T0074", "argument '" + name_of(arg.m_label) + "' cannot be named: the parameter names of a function value are not part of its type '" +
                                 describe(callee) + "'");
    }
    if (labelled) return;
    if (call->m_args.size() != callee.m_params.size()) {
        m_diag.error(call->m_span, "T0074", name + " of type '" + describe(callee) + "' takes " + std::to_string(callee.m_params.size()) +
                                   " argument(s) but " + std::to_string(call->m_args.size()) + " were given");
        return;
    }
    for (size_t i = 0; i < call->m_args.size(); ++i) {
        check_assignable(callee.m_params[i], call->m_args[i].m_expr, "argument " + std::to_string(i + 1) + " of " + name);
    }
}

size_t TypeCheckerPass2::scope_level(SymbolID name) const {
    for (size_t i = m_scopes.size(); i > 0; --i) {
        for (const SymbolBinding& binding : m_scopes[i - 1]) {
            if (binding.m_name == name) return i;
        }
    }
    return 0;
}

TypeCheckerPass2::CaptureHold TypeCheckerPass2::capture_hold(const ExprNode* e, int depth) {
    if (e == nullptr || depth > 64) return {};
    CaptureHold best;
    const auto merge = [&best](const CaptureHold& found) {
        if (found.m_lambda != nullptr && found.m_level > best.m_level) best = found;
    };
    if (const auto* lambda = fast_cast<const LambdaExpr*>(e)) {
        for (const CaptureName& capture : lambda->m_captures) {
            const size_t level = scope_level(capture.m_name);
            // a global lives as long as the program; in a lambda's body, level 1 holds what the enclosing code lent it, which
            // outlives every call of that lambda
            if (level == 0 || (level == 1 && !m_enclosing_scopes.empty())) continue;
            merge(CaptureHold{lambda, level, capture.m_name});
        }
        return best;
    }
    if (const auto* id = fast_cast<const IdentifierExpr*>(e)) {
        const SymbolBinding* binding = lookup(id->m_identifier);
        if (binding != nullptr && binding->m_holds != nullptr) return CaptureHold{binding->m_holds, binding->m_holds_level, binding->m_holds_name};
        return {};
    }
    if (const auto* member = fast_cast<const MemberExpr*>(e)) return capture_hold(member->m_object, depth + 1);   // `h.callback`
    if (const auto* literal = fast_cast<const StructLiteralExpr*>(e)) {
        for (const FieldInit& field : literal->m_fields) merge(capture_hold(field.m_value, depth + 1));
        for (const ExprNode* value : literal->m_values) merge(capture_hold(value, depth + 1));
        return best;
    }
    if (const auto* call = fast_cast<const CallExpr*>(e)) {
        // A call keeps the lambdas given to it only when its result can hold them: a function value, or an instance of a
        // generic type (`r.filter(f)` is a `View<Filter<S, F>, T>`). `count()`, `sum() -> T`, `collect<C>() -> C` keep none.
        const FunctionDeclNode* callee = resolve_callee(call);
        if (callee == nullptr) {
            if (const ResolvedCall* resolved = find_resolved_call(call)) callee = resolved->m_callee;
        }
        const TypeNode* result = callee != nullptr ? callee->m_return_type : nullptr;
        if (result == nullptr || !(result->m_kind == TypeNodeKind::Function || (result->m_kind == TypeNodeKind::Path && !result->m_generic_args.empty()))) return {};
        for (const CallArg& arg : call->m_args) merge(capture_hold(arg.m_expr, depth + 1));
        if (const auto* receiver = fast_cast<const MemberExpr*>(call->m_callee)) merge(capture_hold(receiver->m_object, depth + 1));
        return best;
    }
    return {};
}

void TypeCheckerPass2::check_lambda_return(const ExprNode* value) {
    const CaptureHold hold = capture_hold(value);
    if (hold.m_lambda == nullptr) return;
    const std::string name = name_of(hold.m_name);
    report_check("lambda-escape", value->m_span, "T0073", "cannot return a value that holds a lambda capturing '" + name + "': the lambda refers to '" + name +
                                                          "' by address, and '" + name + "' ends with the function (pass it as a parameter, or capture nothing)");
}

void TypeCheckerPass2::check_lambda_store(const ExprNode* place, const ExprNode* value) {
    const CaptureHold hold = capture_hold(value);
    if (const auto* id = fast_cast<const IdentifierExpr*>(place)) {
        SymbolBinding* binding = lookup(id->m_identifier);
        const size_t level = binding != nullptr ? scope_level(id->m_identifier) : 0;
        if (hold.m_lambda != nullptr && level < hold.m_level) {
            const std::string name = name_of(hold.m_name);
            report_check("lambda-escape", value->m_span, "T0073", "'" + name_of(id->m_identifier) + "' lives longer than '" + name + "', which this lambda captures by address: " +
                                                                  "after '" + name + "' ends, '" + name_of(id->m_identifier) + "' would refer to it (declare '" +
                                                                  name_of(id->m_identifier) + "' in the same block, or capture nothing)");
            return;
        }
        if (binding != nullptr) {
            binding->m_holds = hold.m_lambda;
            binding->m_holds_level = hold.m_level;
            binding->m_holds_name = hold.m_name;
        }
        return;
    }
    if (hold.m_lambda == nullptr) return;
    // a field or element: only of a local value (not through a reference or pointer) that ends no later than what is captured
    const ExprNode* root = place;
    while (root != nullptr) {
        if (const auto* member = fast_cast<const MemberExpr*>(root)) root = member->m_object;
        else if (const auto* index = fast_cast<const IndexExpr*>(root)) root = index->m_base;
        else break;
    }
    const auto* id = fast_cast<const IdentifierExpr*>(root);
    SymbolBinding* binding = id != nullptr ? lookup(id->m_identifier) : nullptr;
    if (binding != nullptr && !binding->m_is_view && scope_level(id->m_identifier) >= hold.m_level) {
        if (hold.m_level > binding->m_holds_level || binding->m_holds == nullptr) {
            binding->m_holds = hold.m_lambda;
            binding->m_holds_level = hold.m_level;
            binding->m_holds_name = hold.m_name;
        }
        return;
    }
    const std::string name = name_of(hold.m_name);
    report_check("lambda-escape", value->m_span, "T0073", "a lambda capturing '" + name + "' cannot be stored in a field or element that may outlive '" + name +
                                                          "' (the lambda refers to it by address): store a local value in the same block, or capture nothing");
}

} // namespace fool
