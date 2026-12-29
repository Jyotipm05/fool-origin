//
// AST -> HIR lowering.
//

/**
 * @file Lower.cpp
 * @brief Lowers the checked AST of the monomorphic subset into HIR (see HIR.ixx).
 *
 * The lowering types every expression itself, from the declarations, instead of reading the checker's
 * inference table: that table keeps "integer literal" types and optional narrowing as flow state, which HIR has
 * to resolve (a literal gets the type of its context, `i32` / `f64` by default; a narrowed `T?` used as `T`
 * becomes an explicit Unwrap). The checker supplies what only it knows: which callee a call binds to (with
 * arguments in parameter order and defaults filled in) and which branch of a compile-time `@if` is active.
 *
 * Anything outside the subset aborts the function with a reason; the function is then reported as "not
 * lowerable yet" instead of producing a wrong tree.
 *
 * The `Lowerer` is declared in partition fool.hir:lowerer (Lowerer.ixx); this file holds `lower_module`, its entry point and
 * the drop-host hooks, and the other member functions are defined by area in LowerTypes.cpp, LowerGenerics.cpp,
 * LowerFunctions.cpp, LowerStatements.cpp and LowerExpressions.cpp.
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

void Lowerer::run() {
    std::vector<const VarDeclNode*> own_globals;   // this module's globals, in declaration order: their run-time initial values
    for (const DeclNode* decl : m_pass0->active_declarations()) {
        if (const auto* fn = fast_cast<const FunctionDeclNode*>(decl)) {
            if (fn->m_has_body) add_function(fn, fn->m_owner != INVALID_SYMBOL_ID ? m_pass0->find_class(fn->m_owner) : nullptr);
        } else if (const auto* cls = fast_cast<const ClassDeclNode*>(decl)) {
            for (const FunctionDeclNode* method : cls->m_methods) {
                if (method->m_has_body) add_function(method, cls);
            }
            for (const VarDeclNode* member : cls->m_statics) {
                if (member->m_type == nullptr) continue;
                try {
                    register_global(member, global_key(member), lower_type(member->m_type));
                    own_globals.push_back(member);
                } catch (const NotLowerable&) {
                }
            }
        } else if (const auto* var = fast_cast<const VarDeclNode*>(decl)) {
            // Every module-level variable of this module is recorded, used here or not: other modules may use it.
            if (var->m_type != nullptr) {
                try {
                    register_global(var, global_key(var), lower_type(var->m_type));
                    own_globals.push_back(var);
                } catch (const NotLowerable&) {   // a type the backend cannot describe: the functions that use the variable fail
                }
            }
        }
    }
    lower_global_initializers(own_globals);
    // Instantiations requested by the code above, and by the instantiations themselves, in request order.
    for (size_t i = 0; i < m_queue.size(); ++i) {
        const Instantiation instantiation = m_queue[i];   // copied: lowering may request more and move the queue
        lower_function(instantiation.m_decl, instantiation.m_owner, &instantiation);
    }
}

const ClassInfo* Lowerer::class_of(TypeId type) {
    const Type shape = ty(type);   // a copy: registering the class interns types
    if (shape.m_kind != TypeKind::Named) return nullptr;
    const SymbolID name = shape.m_name;
    if (const ClassInfo* known = m_module.find_class(shape)) return known;
    const std::optional<ClassView> view = lookup_class(type);
    if (!view.has_value()) return nullptr;
    register_class(view->m_decl, name, view->m_args);
    return m_module.find_class(shape);
}

ExprPtr Lowerer::destructor_call(TypeId class_type, ExprPtr address, SourceSpan span) {
    const ClassView cls = class_view(class_type, span);
    const FunctionDeclNode* declaration = nullptr;
    for (const FunctionDeclNode* method : cls.m_decl->m_methods) {
        if (method->m_is_dtor) declaration = method;
    }
    if (declaration == nullptr) fail("L0013", "'" + m_module.m_types.text(class_type) + "' has no destructor", span);
    const FunctionDeclNode* callee = find_definition(declaration);
    if (callee == nullptr) fail("L0013", "the destructor of '" + m_module.m_types.text(class_type) + "' has no definition", span);
    std::string display = canonical_name(callee, cls.m_decl);
    if (!cls.m_decl->m_type_params.empty()) {
        std::vector<SymbolID> owner_params;   // the owner's parameters as the definition spells them
        if (!callee->m_owner_args.empty()) {
            for (const GenericArg& arg : callee->m_owner_args) {
                if (arg.m_type == nullptr || arg.m_type->m_kind != TypeNodeKind::Path || arg.m_type->m_path.size() != 1) {
                    fail("L0013", "destructor of a generic type whose owner arguments are not plain type parameters", span);
                }
                owner_params.push_back(arg.m_type->m_path[0]);
            }
        } else {
            for (const GenericParam& param : cls.m_decl->m_type_params) owner_params.push_back(param.m_name);
        }
        if (owner_params.size() != cls.m_args.size()) fail("L0013", "owner arguments of the destructor do not match the type's parameters", span);
        Bindings bindings;
        for (const auto& [name, arg] : std::views::zip(owner_params, cls.m_args)) bindings[name] = arg;
        display = m_module.m_types.text(class_type) + "::dtor";
        request_instance(callee, cls.m_decl, std::move(bindings), class_type, display, span);
    }
    ExprPtr out = node(ExprKind::Call, void_type(), span);
    out->m_callee = callee;
    out->m_text = display;
    out->m_name = callee->m_name;
    out->m_operands.push_back(std::move(address));
    return out;
}

void Lowerer::index_declarations(const ModuleContext& context) {
    for (const DeclNode* decl : context.m_pass0->active_declarations()) {
        m_home[decl] = context;
        if (const auto* cls = fast_cast<const ClassDeclNode*>(decl)) {
            for (const FunctionDeclNode* method : cls->m_methods) {
                m_method_owner[method] = cls;
                m_home[method] = context;
            }
        }
    }
}

} // namespace fool::hir::lower_detail

namespace fool::hir {

Module lower_module(const TypeCheckerPass2& checker, const SymbolTablePass0& pass0, std::span<const ModuleContext> imported, bool contracts) {
    Module module;
    module.m_contracts = contracts;
    lower_detail::Lowerer(checker, pass0, imported, module).run();
    return module;
}

} // namespace fool::hir
