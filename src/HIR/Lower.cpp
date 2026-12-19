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

namespace fool::hir {

namespace {

struct NotLowerable {
    std::string m_reason;
    SourceSpan m_span;
};

[[noreturn]] void fail(std::string reason, SourceSpan span) { throw NotLowerable{std::move(reason), span}; }

/// A local that was initialized from an untyped literal (`sum = 0;`) is used as another numeric type
/// (`return sum;` in a function returning `f32`): the function is lowered again with that local typed accordingly.
struct RetypeLocal {
    LocalId m_local;
    TypeId m_type;
};

std::string name_of(SymbolID id) { return std::string(StringInterner::get().resolve(id)); }

using ExprPtr = std::unique_ptr<Expr>;

bool is_arithmetic(TokenKind op) {
    switch (op) {
        case TokenKind::Plus:
        case TokenKind::Minus:
        case TokenKind::Star:
        case TokenKind::Slash:
        case TokenKind::Percent:
        case TokenKind::Ampersand:
        case TokenKind::Pipe:
        case TokenKind::Caret:
        case TokenKind::LessLess:
        case TokenKind::GreaterGreater: return true;
        default: return false;
    }
}

bool is_shift(TokenKind op) { return op == TokenKind::LessLess || op == TokenKind::GreaterGreater; }

bool is_comparison(TokenKind op) {
    switch (op) {
        case TokenKind::EqualEqual:
        case TokenKind::ExclaimEqual:
        case TokenKind::Less:
        case TokenKind::LessEqual:
        case TokenKind::Greater:
        case TokenKind::GreaterEqual: return true;
        default: return false;
    }
}

/// A place whose evaluation has no effect, so that `a[i] += 1` can read and write it as two evaluations.
bool is_pure_place(const ExprNode* node) {
    if (dynamic_cast<const IdentifierExpr*>(node) != nullptr || dynamic_cast<const IntegerLiteralExpr*>(node) != nullptr ||
        dynamic_cast<const PathExpr*>(node) != nullptr) {
        return true;
    }
    if (const auto* member = dynamic_cast<const MemberExpr*>(node)) return is_pure_place(member->m_object);
    if (const auto* unary = dynamic_cast<const UnaryExpr*>(node)) return unary->m_op == TokenKind::Star && is_pure_place(unary->m_operand);
    if (const auto* index = dynamic_cast<const IndexExpr*>(node)) return is_pure_place(index->m_base) && is_pure_place(index->m_index);
    if (const auto* binary = dynamic_cast<const BinaryExpr*>(node)) {
        return is_arithmetic(binary->m_op) && is_pure_place(binary->m_lhs) && is_pure_place(binary->m_rhs);
    }
    if (const auto* cast = dynamic_cast<const CastExpr*>(node)) return is_pure_place(cast->m_operand);
    return false;
}

/// A literal (or arithmetic on literals, or `null`) whose type comes from the other operand or the context.
bool is_untyped(const ExprNode* node) {
    if (dynamic_cast<const IntegerLiteralExpr*>(node) != nullptr || dynamic_cast<const FloatLiteralExpr*>(node) != nullptr ||
        dynamic_cast<const NullLiteralExpr*>(node) != nullptr) {
        return true;
    }
    if (const auto* unary = dynamic_cast<const UnaryExpr*>(node)) {
        return unary->m_op == TokenKind::Minus && is_untyped(unary->m_operand);
    }
    if (const auto* binary = dynamic_cast<const BinaryExpr*>(node)) {
        return is_arithmetic(binary->m_op) && is_untyped(binary->m_lhs) && is_untyped(binary->m_rhs);
    }
    return false;
}

/// Type arguments in force: generic parameter name -> concrete type.
using Bindings = std::unordered_map<SymbolID, TypeId>;

/// A function body to lower for one set of type arguments (generic function, or method of a generic type).
struct Instantiation {
    const FunctionDeclNode* m_decl{nullptr};
    const ClassDeclNode* m_owner{nullptr};
    Bindings m_bindings;
    TypeId m_self{NO_TYPE};      ///< the instantiated owner type of a method (`Box<i32>`)
    std::string m_name;
};

/// A lambda whose body is lowered after the function that contains it: it becomes a hidden function of its own.
struct PendingLambda {
    struct Capture {
        SymbolID m_name{INVALID_SYMBOL_ID};
        TypeId m_type{NO_TYPE};
        bool m_mutable{true};
    };
    const LambdaExpr* m_lambda{nullptr};
    std::string m_name;                          ///< `<enclosing function>.lambda.<n>`
    const FunctionDeclNode* m_outer{nullptr};    ///< the declaration of the enclosing function: the lambda has its module and namespace
    std::vector<Capture> m_captures;             ///< the captured variables of the enclosing function, in environment order
    Bindings m_subst;                            ///< the type arguments in force where the lambda is written
    const TypeCheckerPass2* m_checker{nullptr};  ///< the context the lambda is written in
    const SymbolTablePass0* m_pass0{nullptr};
};

/// The class behind a value type, with its type arguments bound to the class's own parameter names.
struct ClassView {
    const ClassDeclNode* m_decl{nullptr};
    Bindings m_bindings;
    std::vector<TypeId> m_args;
};

class Lowerer final : public DropHost {
    // 1. Member variables
    const TypeCheckerPass2* m_checker;               ///< of the module whose function is being lowered (an instance uses its template's)
    const SymbolTablePass0* m_pass0;                 ///< likewise
    const ModuleContext m_own;                       ///< the module being lowered
    std::unordered_map<const DeclNode*, ModuleContext> m_home;   ///< function and class declarations (of this and the imported modules) -> their module
    Module& m_module;
    DropPass m_drops;                                ///< destructor calls and move checking, run on every lowered function
    Function* m_fn{nullptr};
    std::vector<std::vector<std::pair<SymbolID, LocalId>>> m_scopes;
    bool m_isolated{false};   ///< lowering a parameter default: the caller's locals are not visible
    std::unordered_map<LocalId, TypeId> m_retypes;   ///< literal-initialized locals of the current function and the type their uses demand
    LocalId m_ctor_self{NO_LOCAL};                   ///< the object a constructor under lowering builds
    Function* m_ctor_fn{nullptr};                    ///< the function that constructor is (a lambda inside it has its own returns)
    std::unordered_set<LocalId> m_defaulted;         ///< locals of the current attempt whose type came from an untyped literal
    std::vector<std::unique_ptr<BinaryExpr>> m_compound_nodes;   ///< `a += b` read as `a = a + b`: the `a + b` the lowering builds
    Bindings m_subst;                                ///< type arguments of the function being lowered
    std::vector<Instantiation> m_queue;              ///< instantiations requested so far; lowered after the non-generic functions
    std::vector<ModuleContext> m_contexts;           ///< this module and the imported ones: where `impl Interface for Type` blocks are looked for
    std::vector<Stmt>* m_prelude{nullptr};           ///< where `try` puts the statements it needs before the statement being lowered (null: `try` is not allowed here)
    size_t m_try_count{0};                           ///< `try`s met in the function being lowered (their temporaries are numbered)
    std::vector<std::unique_ptr<ExprNode>> m_synthetic;   ///< nodes the lowering builds itself (the call of `From::from` in a `try`)
    std::deque<ResolvedCall> m_late_calls;           ///< method calls bound while lowering an instance (their receiver's class was a type parameter)
    std::vector<PendingLambda> m_pending;            ///< lambdas met in the function being lowered; their bodies are lowered when it is done
    size_t m_lambda_count{0};                        ///< lambdas met so far in the function being lowered (they are numbered)
    std::unordered_map<const FunctionDeclNode*, const ClassDeclNode*> m_method_owner;   ///< methods declared inside a class body -> that class
    std::unordered_set<SymbolID> m_registering;      ///< enums whose payload types are being lowered right now
    std::unordered_set<SymbolID> m_registering_classes;   ///< classes whose field types are being lowered right now
    const FunctionDeclNode* m_signature{nullptr};    ///< the function whose parameter or result types are being lowered: `@type_of` sees its parameters
    TypeId m_signature_self{NO_TYPE};                ///< the receiver's type for m_signature (an instance's owner), else found from the declaration
    int m_type_of_depth{0};                          ///< `@type_of` inside `@type_of`: a type that names itself is cut off
    std::map<std::pair<const RulesetDeclNode*, std::vector<TypeId>>, std::string> m_ruleset_results;   ///< "" = met, else why not
    std::set<std::pair<const RulesetDeclNode*, std::vector<TypeId>>> m_ruleset_checking;              ///< being checked (a ruleset that uses itself)

    /// Looks names up and reads checker results in another module for the duration of a scope: a generic that was declared
    /// there is lowered as that module wrote it, whichever module asked for the instance.
    class ContextScope {
        Lowerer& m_lowerer;
        const TypeCheckerPass2* m_checker;
        const SymbolTablePass0* m_pass0;

    public:
        ContextScope(Lowerer& lowerer, const DeclNode* declaration) : m_lowerer(lowerer), m_checker(lowerer.m_checker), m_pass0(lowerer.m_pass0) {
            if (const auto home = lowerer.m_home.find(declaration); home != lowerer.m_home.end()) {
                lowerer.m_checker = home->second.m_checker;
                lowerer.m_pass0 = home->second.m_pass0;
            }
        }
        ContextScope(const ContextScope&) = delete;
        ContextScope& operator=(const ContextScope&) = delete;
        ~ContextScope() {
            m_lowerer.m_checker = m_checker;
            m_lowerer.m_pass0 = m_pass0;
        }
    };

    /// Marks the types lowered in a scope as the signature of `decl`: a `@type_of` among them sees its parameters.
    class SignatureScope {
        Lowerer& m_lowerer;
        const FunctionDeclNode* m_saved;
        TypeId m_saved_self;

    public:
        SignatureScope(Lowerer& lowerer, const FunctionDeclNode* decl, TypeId self = NO_TYPE)
            : m_lowerer(lowerer), m_saved(std::exchange(lowerer.m_signature, decl)), m_saved_self(std::exchange(lowerer.m_signature_self, self)) {}
        SignatureScope(const SignatureScope&) = delete;
        SignatureScope& operator=(const SignatureScope&) = delete;
        ~SignatureScope() {
            m_lowerer.m_signature = m_saved;
            m_lowerer.m_signature_self = m_saved_self;
        }
    };

    /// Swaps in other type arguments for the duration of a scope (the callee's signature, a class's field types).
    class SubstScope {
        Lowerer& m_lowerer;
        Bindings m_saved;

    public:
        SubstScope(Lowerer& lowerer, Bindings bindings) : m_lowerer(lowerer), m_saved(std::exchange(lowerer.m_subst, std::move(bindings))) {}
        SubstScope(const SubstScope&) = delete;
        SubstScope& operator=(const SubstScope&) = delete;
        ~SubstScope() { m_lowerer.m_subst = std::move(m_saved); }
    };

public:
    // 2. Constructors
    Lowerer(const TypeCheckerPass2& checker, const SymbolTablePass0& pass0, std::span<const ModuleContext> imported, Module& module)
        : m_checker(&checker), m_pass0(&pass0), m_own{&pass0, &checker}, m_module(module), m_drops(module, *this) {
        // Imported modules first, so that this module's own declarations win if one pointer were ever listed twice.
        for (const ModuleContext& context : imported) index_declarations(context);
        index_declarations(m_own);
        m_contexts.assign(imported.begin(), imported.end());
        m_contexts.push_back(m_own);
    }

    // 3. Member functions
    void run() {
        std::vector<const VarDeclNode*> own_globals;   // this module's globals, in declaration order: their run-time initial values
        for (const DeclNode* decl : m_pass0->active_declarations()) {
            if (const auto* fn = dynamic_cast<const FunctionDeclNode*>(decl)) {
                if (fn->m_has_body) add_function(fn, fn->m_owner != INVALID_SYMBOL_ID ? m_pass0->find_class(fn->m_owner) : nullptr);
            } else if (const auto* cls = dynamic_cast<const ClassDeclNode*>(decl)) {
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
            } else if (const auto* var = dynamic_cast<const VarDeclNode*>(decl)) {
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

    // 4. DropHost
    [[nodiscard]] const ClassInfo* class_of(TypeId type) override {
        const Type& shape = ty(type);
        if (shape.m_kind != TypeKind::Named) return nullptr;
        const SymbolID name = shape.m_name;
        if (const ClassInfo* known = m_module.find_class(name)) return known;
        const std::optional<ClassView> view = lookup_class(type);
        if (!view.has_value()) return nullptr;
        register_class(view->m_decl, name, view->m_args);
        return m_module.find_class(name);
    }

    [[nodiscard]] ExprPtr destructor_call(TypeId class_type, ExprPtr address, SourceSpan span) override {
        const ClassView cls = class_view(class_type, span);
        const FunctionDeclNode* declaration = nullptr;
        for (const FunctionDeclNode* method : cls.m_decl->m_methods) {
            if (method->m_is_dtor) declaration = method;
        }
        if (declaration == nullptr) fail("'" + m_module.m_types.text(class_type) + "' has no destructor", span);
        const FunctionDeclNode* callee = find_definition(declaration);
        if (callee == nullptr) fail("the destructor of '" + m_module.m_types.text(class_type) + "' has no definition", span);
        std::string display = canonical_name(callee, cls.m_decl);
        if (!cls.m_decl->m_type_params.empty()) {
            std::vector<SymbolID> owner_params;   // the owner's parameters as the definition spells them
            if (!callee->m_owner_args.empty()) {
                for (const GenericArg& arg : callee->m_owner_args) {
                    if (arg.m_type == nullptr || arg.m_type->m_kind != TypeNodeKind::Path || arg.m_type->m_path.size() != 1) {
                        fail("destructor of a generic type whose owner arguments are not plain type parameters", span);
                    }
                    owner_params.push_back(arg.m_type->m_path[0]);
                }
            } else {
                for (const GenericParam& param : cls.m_decl->m_type_params) owner_params.push_back(param.m_name);
            }
            if (owner_params.size() != cls.m_args.size()) fail("owner arguments of the destructor do not match the type's parameters", span);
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

private:
    /// Records which module declares each function, class and method, and which class declares each method in its body.
    void index_declarations(const ModuleContext& context) {
        for (const DeclNode* decl : context.m_pass0->active_declarations()) {
            m_home[decl] = context;
            if (const auto* cls = dynamic_cast<const ClassDeclNode*>(decl)) {
                for (const FunctionDeclNode* method : cls->m_methods) {
                    m_method_owner[method] = cls;
                    m_home[method] = context;
                }
            }
        }
    }

    // ---- namespaces ----------------------------------------------------------------------------

    /// The namespace of the function being lowered (an instance uses its template's).
    [[nodiscard]] SymbolID current_namespace() const {
        return m_fn != nullptr && m_fn->m_decl != nullptr ? m_fn->m_decl->m_namespace : INVALID_SYMBOL_ID;
    }

    /// `name` for a top-level function, `ns::name` for one declared in a namespace.
    [[nodiscard]] static std::string namespaced(SymbolID ns, SymbolID name) {
        return ns == INVALID_SYMBOL_ID ? name_of(name) : name_of(ns) + "::" + name_of(name);
    }

    /// The name a global is known by in the program: namespace-qualified.
    [[nodiscard]] static SymbolID global_key(const VarDeclNode* var) {
        if (var->m_namespace == INVALID_SYMBOL_ID) return var->m_name;
        return StringInterner::get().intern(namespaced(var->m_namespace, var->m_name));
    }

    // ---- types ---------------------------------------------------------------------------------

    [[nodiscard]] TypeId intern(Type type) { return m_module.m_types.intern(std::move(type)); }
    [[nodiscard]] const Type& ty(TypeId id) const { return m_module.m_types.get(id); }

    [[nodiscard]] TypeId simple(TypeKind kind) {
        Type type;
        type.m_kind = kind;
        return intern(std::move(type));
    }

    [[nodiscard]] TypeId named(SymbolID name) {
        Type type;
        type.m_kind = TypeKind::Named;
        type.m_name = name;
        return intern(std::move(type));
    }

    [[nodiscard]] TypeId view(TypeKind kind, bool is_const, TypeId inner) {
        Type type;
        type.m_kind = kind;
        type.m_const = is_const;
        type.m_inner = inner;
        return intern(std::move(type));
    }

    [[nodiscard]] TypeId optional_of(TypeId inner) {
        Type type;
        type.m_kind = TypeKind::Optional;
        type.m_inner = inner;
        return intern(std::move(type));
    }

    [[nodiscard]] std::optional<TypeId> primitive(std::string_view name) {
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
        if (name == "isize") return integer(pointer_bits, true);
        if (name == "u8") return integer(8, false);
        if (name == "u16") return integer(16, false);
        if (name == "u32") return integer(32, false);
        if (name == "u64") return integer(64, false);
        if (name == "usize") return integer(pointer_bits, false);
        if (name == "char8") return integer(8, false);    // a UTF-8 code unit: an 8-bit unsigned integer that is a distinct type
        if (name == "char") return integer(32, false);    // a Unicode scalar value
        if (name == "f32") return real(32);
        if (name == "f64") return real(64);
        return std::nullopt;
    }

    [[nodiscard]] TypeId prim(std::string_view name) { return *primitive(name); }
    [[nodiscard]] TypeId bool_type() { return simple(TypeKind::Bool); }
    [[nodiscard]] TypeId void_type() { return simple(TypeKind::Void); }

    [[nodiscard]] TypeId lower_type(const TypeNode* node) {
        if (node == nullptr) return void_type();
        switch (node->m_kind) {
            case TypeNodeKind::Never: return simple(TypeKind::Never);
            case TypeNodeKind::Pointer: return view(TypeKind::Pointer, node->m_is_const, lower_type(node->m_inner));
            case TypeNodeKind::Reference: return view(TypeKind::Reference, node->m_is_const, lower_type(node->m_inner));
            case TypeNodeKind::Optional: return optional_of(lower_type(node->m_inner));
            case TypeNodeKind::Function: {
                Type type;
                type.m_kind = TypeKind::Function;
                for (const TypeNode* param : node->m_param_types) type.m_params.push_back(lower_type(param));
                type.m_inner = lower_type(node->m_inner);
                return intern(std::move(type));
            }
            case TypeNodeKind::TypeOf: return lower_type_of(node);
            case TypeNodeKind::Intrinsic: return lower_type_function(node);
            case TypeNodeKind::Path: break;
        }
        if (node->m_path.empty()) fail("empty type path", node->m_span);
        const SymbolID last = node->m_path.back();
        const std::string text = name_of(last);
        if (node->m_path.size() == 1 && node->m_generic_args.empty()) {
            if (const auto bound = m_subst.find(last); bound != m_subst.end()) return bound->second;   // a type argument in force
            if (const auto builtin = primitive(text)) return *builtin;
        }
        if (const ClassDeclNode* cls = m_pass0->find_class(last)) {
            if (cls->m_type_params.empty()) {
                if (!node->m_generic_args.empty()) fail("type '" + text + "' is not generic", node->m_span);
                register_class(cls, last, {});
                return named(last);
            }
            return instance_of(cls, lower_type_arguments(cls, cls->m_type_params, node->m_generic_args, text, node->m_span));
        }
        if (const EnumDeclNode* en = m_pass0->find_enum(last)) {
            if (en->m_type_params.empty() && !node->m_generic_args.empty()) fail("type '" + text + "' is not generic", node->m_span);
            if (en->m_type_params.empty()) return enum_type(en, node->m_span);
            const std::vector<TypeId> args = lower_type_arguments(en, en->m_type_params, node->m_generic_args, text, node->m_span);
            return enum_type(en, node->m_span, args);
        }
        if (m_pass0->find_interface(last) != nullptr) fail("interface type '" + text + "' (interface views are not lowerable yet)", node->m_span);
        fail("cannot resolve type '" + text + "' (generic parameters and types of modules that are not loaded are not lowerable yet)", node->m_span);
    }

    // ---- computed types ------------------------------------------------------------------------

    /// The receiver type of m_signature when no instance gave one: the class or scalar the method belongs to.
    [[nodiscard]] TypeId signature_receiver_type(const FunctionDeclNode* decl) {
        if (m_signature_self != NO_TYPE) return m_signature_self;
        SymbolID owner = decl->m_owner;
        if (owner == INVALID_SYMBOL_ID) {
            if (const auto found = m_method_owner.find(decl); found != m_method_owner.end()) owner = found->second->m_name;
        }
        if (owner == INVALID_SYMBOL_ID) fail("'@type_of' in the signature of a method without an owner type", decl->m_span);
        if (const auto scalar = primitive(name_of(owner))) return *scalar;
        return named(owner);
    }

    /// Is the value of `e` a place (a variable, a field, an element, a dereference)? Its constness, if so.
    [[nodiscard]] std::optional<bool> place_is_const(const Expr& e) const {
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

    /// The value of an integer or `bool` expression made of literals, constant globals and operators; nothing otherwise.
    [[nodiscard]] std::optional<int64_t> fold_constant(const Expr& e) const {
        switch (e.m_kind) {
            case ExprKind::IntLit:
            case ExprKind::BoolLit: return e.m_int;
            case ExprKind::Convert:
            case ExprKind::Cast: return e.m_operands.empty() ? std::nullopt : fold_constant(*e.m_operands.front());
            case ExprKind::Unary: {
                if (e.m_operands.empty()) return std::nullopt;
                const auto operand = fold_constant(*e.m_operands.front());
                if (!operand) return std::nullopt;
                if (e.m_op == TokenKind::Bang) return *operand == 0 ? 1 : 0;
                if (e.m_op == TokenKind::Minus) return -*operand;
                return std::nullopt;
            }
            case ExprKind::Binary: {
                if (e.m_operands.size() != 2) return std::nullopt;
                const auto a = fold_constant(*e.m_operands[0]);
                const auto b = fold_constant(*e.m_operands[1]);
                if (!a || !b) return std::nullopt;
                switch (e.m_op) {
                    case TokenKind::EqualEqual: return *a == *b;
                    case TokenKind::ExclaimEqual: return *a != *b;
                    case TokenKind::Less: return *a < *b;
                    case TokenKind::LessEqual: return *a <= *b;
                    case TokenKind::Greater: return *a > *b;
                    case TokenKind::GreaterEqual: return *a >= *b;
                    case TokenKind::AmpAmp: return (*a != 0 && *b != 0) ? 1 : 0;
                    case TokenKind::PipePipe: return (*a != 0 || *b != 0) ? 1 : 0;
                    case TokenKind::Plus: return *a + *b;
                    case TokenKind::Minus: return *a - *b;
                    case TokenKind::Star: return *a * *b;
                    case TokenKind::Slash: return *b == 0 ? std::nullopt : std::optional<int64_t>(*a / *b);
                    case TokenKind::Percent: return *b == 0 ? std::nullopt : std::optional<int64_t>(*a % *b);
                    default: return std::nullopt;
                }
            }
            default: return std::nullopt;
        }
    }

    /// `@type_of(expr)` / `@ref_type_of(expr)`: lowers the expression only for its type, then throws it away. In a body it sees the
    /// locals in scope; in a signature (m_signature) it sees the receiver and the parameters.
    [[nodiscard]] TypeId lower_type_of(const TypeNode* node) {
        static constexpr int max_depth = 64;
        if (m_type_of_depth >= max_depth) {
            fail("'@type_of' nested more than " + std::to_string(max_depth) + " deep: does the type depend on itself (e.g. 'fn f() -> @type_of(f())')?", node->m_span);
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
            try {
                const ExprPtr value = lower_expr(node->m_expr, NO_TYPE);
                type = value->m_type;
                place = place_is_const(*value);
            } catch (...) {
                restore();
                throw;
            }
            restore();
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
            try {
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
            } catch (...) {
                restore();
                throw;
            }
            restore();
        }
        if (type == NO_TYPE) fail("the expression of '@type_of' has no type", node->m_span);
        const Type& result = ty(type);
        if (!node->m_keep_ref) {
            return result.m_kind == TypeKind::Reference ? result.m_inner : type;   // `@type_of`: the value's type, without the reference
        }
        if (result.m_kind == TypeKind::Reference || !place.has_value()) return type;   // already a reference, or not a place: the value
        return view(TypeKind::Reference, *place, type);   // `@ref_type_of` of a place: a reference to it
    }

    /// `@remove_ref<T>`, `@remove_const<T>`, `@pointee<T>`, `@result_of<F, A...>` and `@if_type<(cond), A, B>`.
    [[nodiscard]] TypeId lower_type_function(const TypeNode* node) {
        const std::string name = node->m_path.empty() ? std::string() : name_of(node->m_path.front());
        const auto& args = node->m_generic_args;
        if (name == "if_type") {
            if (args.size() != 3 || args[0].m_value == nullptr) fail("'@if_type' takes a condition and two types", node->m_span);
            const ExprPtr condition = lower_expr(args[0].m_value, bool_type());
            const std::optional<int64_t> value = fold_constant(*condition);
            if (!value.has_value()) {
                fail("the condition of '@if_type' must be a constant known at compile time (literals, constants and their operators; "
                     "'@size_of' is not folded yet)", node->m_span);
            }
            return lower_type(*value != 0 ? args[1].m_type : args[2].m_type);
        }
        if (args.empty() || args.front().m_type == nullptr) fail("'@" + name + "' needs a type", node->m_span);
        const TypeId first = lower_type(args.front().m_type);
        const Type& type = ty(first);
        if (name == "remove_ref") return type.m_kind == TypeKind::Reference ? type.m_inner : first;
        if (name == "remove_const") {
            if (type.m_kind != TypeKind::Pointer && type.m_kind != TypeKind::Reference) return first;
            return view(type.m_kind, false, type.m_inner);
        }
        if (name == "pointee") {
            if (type.m_kind != TypeKind::Pointer && type.m_kind != TypeKind::Reference) {
                fail("'@pointee<" + m_module.m_types.text(first) + ">': the type is not a pointer or a reference", node->m_span);
            }
            return type.m_inner;
        }
        if (name == "result_of") {
            if (type.m_kind != TypeKind::Function) fail("'@result_of<" + m_module.m_types.text(first) + ", ...>': the first type is not a function type", node->m_span);
            const TypeId result = type.m_inner;
            const std::vector<TypeId> params = type.m_params;
            if (params.size() != args.size() - 1) {
                fail("'@result_of': the function takes " + std::to_string(params.size()) + " argument(s), " + std::to_string(args.size() - 1) + " given",
                     node->m_span);
            }
            for (size_t i = 1; i < args.size(); ++i) {
                if (args[i].m_type == nullptr) fail("'@result_of' takes types", node->m_span);
                const TypeId given = lower_type(args[i].m_type);
                if (given != params[i - 1]) {
                    fail("'@result_of': argument " + std::to_string(i) + " is '" + m_module.m_types.text(given) + "', the function takes '" +
                         m_module.m_types.text(params[i - 1]) + "'", node->m_span);
                }
            }
            return result;
        }
        fail("unknown type function '@" + name + "'", node->m_span);
    }

    // ---- enums ---------------------------------------------------------------------------------

    /// `Maybe<i32>`: the instance's name, built the same way for classes and enums.
    [[nodiscard]] SymbolID instance_name(SymbolID base, const std::vector<TypeId>& args) {
        std::string text = name_of(base) + "<";
        text += join(args, ", ", [this](TypeId arg) { return m_module.m_types.text(arg); });
        return StringInterner::get().intern(text + ">");
    }

    /// The Named type of an enum (of the instance `Maybe<i32>` for a generic one); the first use records it, with the
    /// types of every variant's payload.
    [[nodiscard]] TypeId enum_type(const EnumDeclNode* en, SourceSpan span, const std::vector<TypeId>& args = {}) {
        if (args.size() != en->m_type_params.size()) {
            fail("generic enum '" + name_of(en->m_name) + "' needs " + std::to_string(en->m_type_params.size()) + " type argument(s)", span);
        }
        const SymbolID name = args.empty() ? en->m_name : instance_name(en->m_name, args);
        const TypeId type = named(name);
        if (m_module.find_enum(name) != nullptr || m_registering.contains(name)) return type;
        m_registering.insert(name);   // a payload may mention the enum itself
        EnumInfo info;
        info.m_name = name;
        info.m_decl = en;
        info.m_args = args;
        try {
            const EnumValues values = evaluate_enum_values(*en, m_pass0->definitions(), m_pass0->target().m_pointer_width, m_pass0->diagnostics());
            if (!values.m_problems.empty()) fail(values.m_problems.front().m_message, values.m_problems.front().m_span);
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
                for (const TypeNode* payload : variant.m_payload) entry.m_payload.push_back(lower_type(payload));
                info.m_variants.push_back(std::move(entry));
            }
        } catch (...) {
            m_registering.erase(name);
            throw;
        }
        m_registering.erase(name);
        m_module.m_enums.push_back(std::move(info));
        return type;
    }

    /// `Enum::Variant` when the path names one (and is not a function of the enum).
    [[nodiscard]] const EnumDeclNode* variant_path(const PathExpr* path, size_t& index) const {
        if (path->m_segments.size() != 2) return nullptr;
        const EnumDeclNode* en = m_pass0->find_enum(path->m_segments[0]);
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

    /// `Mode::Read` or `Shape::Circle(2.0)`: the payload arguments are converted to the variant's payload types. For a
    /// generic enum the type arguments come from `Maybe<i32>::Some(..)`, else from the type the context expects, else from
    /// the payload values themselves (`Maybe::Some(5)` is a `Maybe<i32>`).
    [[nodiscard]] ExprPtr lower_enum_value(const EnumDeclNode* en, size_t index, const std::vector<CallArg>& args, SourceSpan span,
                                           const PathExpr* path = nullptr, TypeId expected = NO_TYPE) {
        const std::string full_base = name_of(en->m_name) + "::" + name_of(en->m_variants[index].m_name);
        std::vector<ExprPtr> early(args.size());   // payload values already lowered while inferring type arguments
        TypeId type = NO_TYPE;
        if (en->m_type_params.empty()) {
            type = enum_type(en, span);
        } else {
            std::vector<TypeId> type_args(en->m_type_params.size(), NO_TYPE);
            if (path != nullptr && !path->m_generic_args.empty()) {
                if (path->m_generic_args.size() != type_args.size()) fail("generic enum '" + name_of(en->m_name) + "' takes " + std::to_string(type_args.size()) + " type argument(s)", span);
                for (size_t i = 0; i < type_args.size(); ++i) {
                    if (path->m_generic_args[i].m_type == nullptr) fail("constant generic arguments of '" + name_of(en->m_name) + "' (not lowerable yet)", span);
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
                        early[i] = lower_expr(args[i].m_expr, NO_TYPE);
                        type_args[p] = early[i]->m_type;
                    }
                }
            }
            for (size_t p = 0; p < type_args.size(); ++p) {
                if (type_args[p] == NO_TYPE) {
                    fail("cannot tell the type argument '" + name_of(en->m_type_params[p].m_name) + "' of '" + full_base + "': write '" + name_of(en->m_name) +
                         "<type>::" + name_of(en->m_variants[index].m_name) + "' or give the value a type", span);
                }
            }
            type = enum_type(en, span, type_args);
        }
        const EnumInfo* info = m_module.find_enum(ty(type).m_name);
        const EnumVariantInfo variant = info->m_variants[index];   // a copy: lowering the arguments may register more enums
        const std::string full = name_of(ty(type).m_name) + "::" + name_of(variant.m_name);
        if (args.size() != variant.m_payload.size()) {
            fail("variant '" + full + "' takes " + std::to_string(variant.m_payload.size()) + " payload value(s), not " + std::to_string(args.size()), span);
        }
        ExprPtr out = node(ExprKind::EnumLit, type, span);
        out->m_index = index;
        out->m_text = full;
        for (size_t i = 0; i < args.size(); ++i) {
            if (args[i].m_label != INVALID_SYMBOL_ID) fail("a labelled payload value of '" + full + "' (not lowerable yet)", args[i].m_span);
            ExprPtr value = early[i] != nullptr ? std::move(early[i]) : lower_expr(args[i].m_expr, variant.m_payload[i]);
            out->m_operands.push_back(coerce(std::move(value), variant.m_payload[i], args[i].m_span));
        }
        return out;
    }

    // ---- generics ------------------------------------------------------------------------------

    /// The type arguments of `Name<...>`: the ones written, then the defaults of the parameters left out (`A: Allocator = Global`), which are
    /// spelled in the declaration's module and may name the parameters before them.
    [[nodiscard]] std::vector<TypeId> lower_type_arguments(const DeclNode* owner, const std::vector<GenericParam>& params, const std::vector<GenericArg>& written,
                                                           const std::string& text, SourceSpan span) {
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

    /// The name an `impl Interface for Name` block uses for a type: the class (not the instance) or the primitive.
    [[nodiscard]] SymbolID impl_owner_name(TypeId type) const {
        const Type& shape = ty(type);
        if (shape.m_kind != TypeKind::Named) return StringInterner::get().intern(m_module.m_types.text(type));
        if (const ClassInstance* instance = m_module.find_instance(shape.m_name)) return instance->m_decl->m_name;
        return shape.m_name;
    }

    /// Whether `type` keeps the promise of `interface`: an `impl` block names it, or it is a number and the interface is one that numbers satisfy.
    [[nodiscard]] bool implements(TypeId type, SymbolID interface) const {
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

    /// `K: Hashable` asks `args[k]` to implement the interface; a bound that names no interface (a constant's type) is not this check's.
    void require_bounds(const std::vector<GenericParam>& params, const std::vector<TypeId>& args, const std::string& what, SourceSpan span) {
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

    // ---- rulesets ------------------------------------------------------------------------------

    /// Runs `body` with a scratch function whose locals are `values` (made-up values of their types): what a ruleset's
    /// requirements are lowered in, never evaluated and thrown away afterwards.
    template <class Body>
    void unevaluated(const std::vector<std::pair<SymbolID, TypeId>>& values, Body&& body) {
        Function scratch;
        Function* const saved_fn = std::exchange(m_fn, &scratch);
        auto saved_scopes = std::exchange(m_scopes, {});
        const bool saved_isolated = std::exchange(m_isolated, false);
        const size_t pending = m_pending.size();
        const size_t lambdas = m_lambda_count;
        const FunctionDeclNode* const signature = std::exchange(m_signature, nullptr);
        const TypeId signature_self = m_signature_self;
        ++m_type_of_depth;   // `@declval` is allowed
        auto restore = [&] {
            --m_type_of_depth;
            m_fn = saved_fn;
            m_scopes = std::move(saved_scopes);
            m_isolated = saved_isolated;
            m_pending.resize(pending);
            m_lambda_count = lambdas;
            m_signature = signature;
            m_signature_self = signature_self;
        };
        try {
            push_scope();
            for (const auto& [name, type] : values) declare(name, type, true, true);
            body();
        } catch (...) {
            restore();
            throw;
        }
        restore();
    }

    /// The written spelling of a condition, for messages.
    [[nodiscard]] static std::string constraint_text(const ConstraintNode* c) {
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

    /// Whether `types` meet the ruleset or the interface `name` (an interface: the first type has an `impl` of it).
    bool satisfies_named(SymbolID name, const std::vector<TypeId>& types, std::string& why, SourceSpan span) {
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

    /// Whether the condition holds for the type arguments in force (m_subst); `why` says what failed.
    bool satisfies(const ConstraintNode* c, std::string& why) {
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

    /// Whether `args` meet `ruleset`: every requirement of it, checked with its type parameters bound to them. Remembered per arguments.
    bool satisfies_ruleset(const RulesetDeclNode* ruleset, const std::vector<TypeId>& args, std::string& why) {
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

    /// The requirements of a ruleset in order; `reason` is left empty when all hold.
    void check_ruleset_requirements(const RulesetDeclNode* ruleset, std::string& reason) {
        if (ruleset->m_alias != nullptr && !satisfies(ruleset->m_alias, reason)) return;
        for (const ConstraintNode* constraint : ruleset->m_constraints) {
            if (!satisfies(constraint, reason)) return;
        }
        for (const FieldRequirement& field : ruleset->m_fields) {
            const TypeId owner = lower_type(field.m_owner);
            const TypeId wanted = lower_type(field.m_type);
            const Type& shape = ty(owner);
            const ClassInfo* info = shape.m_kind == TypeKind::Named ? m_module.find_class(shape.m_name) : nullptr;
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

    /// `Box<i32>`: records the instance (once) and returns its type.
    [[nodiscard]] TypeId instance_of(const ClassDeclNode* cls, const std::vector<TypeId>& args) {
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
        return named(name);
    }

    /// Records the class (once) with the resolved type of every field. A field type that cannot be lowered does not make
    /// the class unusable for the code that only passes it around: the reason is kept in ClassInfo::m_problem for the backend.
    void register_class(const ClassDeclNode* cls, SymbolID name, const std::vector<TypeId>& args) {
        if (m_module.find_class(name) != nullptr || m_registering_classes.contains(name)) return;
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

    [[nodiscard]] std::optional<ClassView> lookup_class(TypeId value_type) const {
        const Type& type = ty(value_type);
        if (type.m_kind != TypeKind::Named) return std::nullopt;
        ClassView result;
        if (const ClassInstance* instance = m_module.find_instance(type.m_name)) {
            result.m_decl = instance->m_decl;
            result.m_args = instance->m_args;
            for (const auto& [param, arg] : std::views::zip(instance->m_decl->m_type_params, instance->m_args)) result.m_bindings[param.m_name] = arg;
            return result;
        }
        if (const ClassDeclNode* cls = m_pass0->find_class(type.m_name); cls != nullptr && cls->m_type_params.empty()) {
            result.m_decl = cls;
            return result;
        }
        // A class of another module (the instance of a generic from a library lowered with the library's names): already recorded.
        if (const ClassInfo* info = m_module.find_class(type.m_name); info != nullptr && info->m_decl != nullptr && info->m_decl->m_type_params.empty()) {
            result.m_decl = info->m_decl;
            return result;
        }
        return std::nullopt;
    }

    [[nodiscard]] ClassView class_view(TypeId value_type, SourceSpan span) const {
        if (const auto result = lookup_class(value_type)) return *result;
        const Type& type = ty(value_type);
        if (type.m_kind != TypeKind::Named) fail("member access on a value of type '" + m_module.m_types.text(value_type) + "'", span);
        fail("'" + name_of(type.m_name) + "' is not a class or struct (enum members are not lowerable yet)", span);
    }

    /// The type a value of `id` finally refers to: optionals and views stripped.
    [[nodiscard]] TypeId value_type(TypeId id) const {
        while (true) {
            const Type& type = ty(id);
            if (type.m_kind != TypeKind::Optional && type.m_kind != TypeKind::Pointer && type.m_kind != TypeKind::Reference) return id;
            id = type.m_inner;
        }
    }

    /// True when `node` names a generic parameter that has no binding yet.
    [[nodiscard]] static bool mentions_unbound(const TypeNode* node, const std::unordered_set<SymbolID>& generics, const Bindings& bindings) {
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

    /// Binds generic parameters by matching a parameter's written type against the type of its argument.
    void infer(const TypeNode* pattern, TypeId actual, Bindings& bound, const std::unordered_set<SymbolID>& generics) const {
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

    /// The class a method belongs to: the one written in `fn Owner::name`, else the one whose body declares it.
    [[nodiscard]] const ClassDeclNode* owner_of(const FunctionDeclNode* fn) const {
        if (fn->m_owner != INVALID_SYMBOL_ID) return m_pass0->find_class(fn->m_owner);
        const auto declared = m_method_owner.find(fn);
        return declared != m_method_owner.end() ? declared->second : nullptr;
    }

    /// A call binds to a declaration (a class-body `fn get(...);` or an interface entry); instantiating needs the body.
    [[nodiscard]] const FunctionDeclNode* find_definition(const FunctionDeclNode* declaration) const {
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

    void request_instance(const FunctionDeclNode* decl, const ClassDeclNode* owner, Bindings bindings, TypeId self, std::string name, SourceSpan span) {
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

    // ---- locals --------------------------------------------------------------------------------

    void push_scope() { m_scopes.emplace_back(); }
    void pop_scope() { m_scopes.pop_back(); }

    LocalId declare(SymbolID name, TypeId type, bool is_mutable, bool is_param) {
        Local local;
        local.m_name = name;
        local.m_type = type;
        local.m_mutable = is_mutable;
        local.m_is_param = is_param;
        m_fn->m_locals.push_back(local);
        const auto id = static_cast<LocalId>(m_fn->m_locals.size() - 1);
        m_scopes.back().emplace_back(name, id);
        return id;
    }

    [[nodiscard]] std::optional<LocalId> find_local(SymbolID name) const {
        if (m_isolated) return std::nullopt;
        for (const auto& scope : m_scopes | std::views::reverse) {
            for (const auto& [local_name, id] : scope | std::views::reverse) {
                if (local_name == name) return id;
            }
        }
        return std::nullopt;
    }

    // ---- node construction ---------------------------------------------------------------------

    [[nodiscard]] static ExprPtr node(ExprKind kind, TypeId type, SourceSpan span) {
        auto expr = std::make_unique<Expr>();
        expr->m_kind = kind;
        expr->m_type = type;
        expr->m_span = span;
        return expr;
    }

    [[nodiscard]] static ExprPtr wrap_one(ExprKind kind, TypeId type, ExprPtr operand) {
        const SourceSpan span = operand->m_span;
        ExprPtr expr = node(kind, type, span);
        expr->m_operands.push_back(std::move(operand));
        return expr;
    }

    // ---- conversions ---------------------------------------------------------------------------

    /// True when `coerce` can turn a value of type `from` into `to` (the conversions the checker allows implicitly).
    [[nodiscard]] bool convertible(TypeId from, TypeId to) const {
        if (from == to) return true;
        const Type& f = ty(from);
        const Type& t = ty(to);
        if (f.m_kind == TypeKind::Never) return true;
        if (f.m_kind == TypeKind::Int && t.m_kind == TypeKind::Int) {
            if (f.m_bits == t.m_bits && f.m_signed == t.m_signed) return true;   // usize <-> u64 on this target
            if (t.m_bits <= f.m_bits) return false;
            return f.m_signed == t.m_signed || (!f.m_signed && t.m_signed);
        }
        if (f.m_kind == TypeKind::Float && t.m_kind == TypeKind::Float) return f.m_bits <= t.m_bits;
        if ((f.m_kind == TypeKind::Pointer || f.m_kind == TypeKind::Reference) &&
            (t.m_kind == TypeKind::Pointer || t.m_kind == TypeKind::Reference)) {
            return (f.m_inner == t.m_inner || const_cast<Lowerer*>(this)->derives_from(f.m_inner, t.m_inner)) && (t.m_const || !f.m_const);   // `&Dog` where `&Animal` is expected
        }
        if (t.m_kind == TypeKind::Optional && f.m_kind != TypeKind::Optional) return convertible(from, t.m_inner);
        if (f.m_kind == TypeKind::Optional && t.m_kind != TypeKind::Optional) return convertible(f.m_inner, to);
        return false;
    }

    /// If `value` is a literal-initialized local that is being used as another numeric type, ask for a second attempt.
    void maybe_retype(const Expr& value, TypeId target) const {
        if (value.m_kind != ExprKind::Local || !m_defaulted.contains(value.m_local) || m_retypes.contains(value.m_local)) return;
        const TypeKind from_kind = ty(value.m_type).m_kind;
        const TypeKind to_kind = ty(target).m_kind;
        const auto numeric = [](TypeKind kind) { return kind == TypeKind::Int || kind == TypeKind::Float; };
        if (numeric(from_kind) && numeric(to_kind) && value.m_type != target) throw RetypeLocal{value.m_local, target};
    }

    [[nodiscard]] ExprPtr coerce(ExprPtr value, TypeId to, SourceSpan span) {
        if (value->m_type == to) return value;
        if (!convertible(value->m_type, to)) {
            maybe_retype(*value, to);
            fail("cannot convert '" + m_module.m_types.text(value->m_type) + "' to '" + m_module.m_types.text(to) + "'", span);
        }
        const Type& f = ty(value->m_type);
        const Type& t = ty(to);
        if (t.m_kind == TypeKind::Optional && f.m_kind != TypeKind::Optional) {
            return wrap_one(ExprKind::Wrap, to, coerce(std::move(value), t.m_inner, span));
        }
        if (f.m_kind == TypeKind::Optional && t.m_kind != TypeKind::Optional) {
            // The checker only lets a `T?` stand for a `T` where flow analysis proved it holds a value.
            return coerce(wrap_one(ExprKind::Unwrap, f.m_inner, std::move(value)), to, span);
        }
        return wrap_one(ExprKind::Convert, to, std::move(value));
    }

    /// A condition: `bool`, or an optional (true when it holds a value).
    [[nodiscard]] ExprPtr as_condition(ExprPtr value, SourceSpan span) {
        if (ty(value->m_type).m_kind == TypeKind::Optional) {
            ExprPtr null = node(ExprKind::NullLit, value->m_type, span);
            ExprPtr test = node(ExprKind::Binary, bool_type(), span);
            test->m_op = TokenKind::ExclaimEqual;
            test->m_operands.push_back(std::move(value));
            test->m_operands.push_back(std::move(null));
            return test;
        }
        return coerce(std::move(value), bool_type(), span);
    }

    /// Strips optionals (proved non-null by the checker) and views until a value is left, for member access.
    [[nodiscard]] ExprPtr to_value(ExprPtr value) {
        while (true) {
            const Type& type = ty(value->m_type);
            if (type.m_kind == TypeKind::Optional) {
                const TypeId inner = type.m_inner;
                value = wrap_one(ExprKind::Unwrap, inner, std::move(value));
            } else if (type.m_kind == TypeKind::Pointer || type.m_kind == TypeKind::Reference) {
                const TypeId inner = type.m_inner;
                value = wrap_one(ExprKind::Deref, inner, std::move(value));
            } else {
                return value;
            }
        }
    }

    /// Makes both operands one type: the checker allowed one to convert to the other.
    void unify(ExprPtr& lhs, ExprPtr& rhs, bool equality, SourceSpan span) {
        if (lhs->m_type == rhs->m_type) return;
        const bool lhs_optional = ty(lhs->m_type).m_kind == TypeKind::Optional;
        const bool rhs_optional = ty(rhs->m_type).m_kind == TypeKind::Optional;
        if (equality && lhs_optional != rhs_optional) {
            // `a == 5` compares optionals: the plain side is wrapped.
            if (lhs_optional) rhs = coerce(std::move(rhs), lhs->m_type, span);
            else lhs = coerce(std::move(lhs), rhs->m_type, span);
            return;
        }
        if (convertible(rhs->m_type, lhs->m_type)) {
            rhs = coerce(std::move(rhs), lhs->m_type, span);
        } else if (convertible(lhs->m_type, rhs->m_type)) {
            lhs = coerce(std::move(lhs), rhs->m_type, span);
        } else {
            maybe_retype(*lhs, rhs->m_type);
            maybe_retype(*rhs, lhs->m_type);
            fail("operands of type '" + m_module.m_types.text(lhs->m_type) + "' and '" + m_module.m_types.text(rhs->m_type) +
                     "' have no common type",
                 span);
        }
    }

    // ---- functions -----------------------------------------------------------------------------

    /// A non-generic function is lowered now; a generic one is kept as a template and lowered per instantiation.
    void add_function(const FunctionDeclNode* decl, const ClassDeclNode* owner) {
        const bool generic = !decl->m_type_params.empty() || (owner != nullptr && !owner->m_type_params.empty());
        if (generic) add_template(decl, owner);
        else lower_function(decl, owner, nullptr);
    }

    void add_template(const FunctionDeclNode* decl, const ClassDeclNode* owner) {
        const SymbolID owner_name = decl->m_owner != INVALID_SYMBOL_ID ? decl->m_owner : (owner != nullptr ? owner->m_name : INVALID_SYMBOL_ID);
        std::string name;
        if (owner_name != INVALID_SYMBOL_ID) {
            name = name_of(owner_name);
            if (owner != nullptr && !owner->m_type_params.empty()) {
                name += "<";
                if (!decl->m_owner_args.empty()) {
                    name += join(decl->m_owner_args, ", ", [](const GenericArg& generic) {
                        const TypeNode* arg = generic.m_type;
                        return arg != nullptr && !arg->m_path.empty() ? name_of(arg->m_path.back()) : std::string("?");
                    });
                } else {
                    name += join(owner->m_type_params, ", ", [](const GenericParam& param) { return name_of(param.m_name); });
                }
                name += ">";
            }
            name += "::";
        } else {
            name = decl->m_namespace == INVALID_SYMBOL_ID ? std::string() : name_of(decl->m_namespace) + "::";
        }
        name += name_of(decl->m_name);
        if (!decl->m_type_params.empty()) {
            name += "<";
            name += join(decl->m_type_params, ", ", [](const GenericParam& param) { return name_of(param.m_name); });
            name += ">";
        }
        Function fn;
        fn.m_name = std::move(name);
        fn.m_decl = decl;
        fn.m_is_template = true;
        fn.m_reason_span = decl->m_span;
        m_module.m_functions.push_back(std::move(fn));
    }

    /// The name a function has in the program, however a call spells it (`alias::f`): `f`, `ns::f` or `Class::method`.
    [[nodiscard]] static std::string canonical_name(const FunctionDeclNode* decl, const ClassDeclNode* owner) {
        const SymbolID owner_name = decl->m_owner != INVALID_SYMBOL_ID ? decl->m_owner : (owner != nullptr ? owner->m_name : INVALID_SYMBOL_ID);
        if (owner_name != INVALID_SYMBOL_ID) return name_of(owner_name) + "::" + name_of(decl->m_name);
        if (decl->m_namespace != INVALID_SYMBOL_ID) return name_of(decl->m_namespace) + "::" + name_of(decl->m_name);
        return name_of(decl->m_name);
    }

    void lower_function(const FunctionDeclNode* decl, const ClassDeclNode* owner, const Instantiation* instantiation) {
        Function fn;
        const SymbolID owner_name = decl->m_owner != INVALID_SYMBOL_ID ? decl->m_owner : (owner != nullptr ? owner->m_name : INVALID_SYMBOL_ID);
        fn.m_name = instantiation != nullptr ? instantiation->m_name : canonical_name(decl, owner);
        fn.m_decl = decl;
        fn.m_is_instance = instantiation != nullptr;
        fn.m_reason_span = decl->m_span;
        m_module.m_functions.push_back(std::move(fn));
        m_fn = &m_module.m_functions.back();
        {
            const ContextScope context(*this, instantiation != nullptr ? decl : nullptr);   // an instance of another module's generic
            m_retypes.clear();
            lower_attempts(instantiation != nullptr ? instantiation->m_bindings : Bindings{},
                           [&] { lower_body(decl, owner, owner_name, instantiation); });
            if (m_fn->m_lowered) run_drops();
        }
        m_fn = nullptr;
        // The lambdas written in the function (and in those lambdas) are functions of their own, lowered now.
        for (size_t i = 0; i < m_pending.size(); ++i) lower_pending_lambda(m_pending[i]);
        m_pending.clear();
    }

    /// `__init_globals`: assigns this module's globals whose initial value is not a literal, in declaration order. The backend
    /// runs it before `main` (after the modules this one imports); until then those globals hold zeros.
    void lower_global_initializers(const std::vector<const VarDeclNode*>& own) {
        std::vector<const VarDeclNode*> runtime;
        for (const VarDeclNode* decl : own) {
            const GlobalInfo* info = m_module.find_global(global_key(decl));
            if (info != nullptr && info->m_runtime_init && info->m_problem.empty() && decl->m_initializer != nullptr) runtime.push_back(decl);
        }
        if (runtime.empty()) return;
        Function fn;
        fn.m_name = GLOBAL_INIT_FUNCTION;
        fn.m_reason_span = runtime.front()->m_span;
        m_module.m_functions.push_back(std::move(fn));
        m_fn = &m_module.m_functions.back();
        m_retypes.clear();
        lower_attempts(Bindings{}, [&] {
            m_fn->m_return = void_type();
            push_scope();
            for (const VarDeclNode* decl : runtime) {
                const GlobalInfo* info = m_module.find_global(global_key(decl));
                ExprPtr place = node(ExprKind::Global, info->m_type, decl->m_span);
                place->m_name = info->m_name;
                ExprPtr value = lower_expr(decl->m_initializer, info->m_type);
                ExprPtr assign = node(ExprKind::Assign, void_type(), decl->m_span);
                assign->m_operands.push_back(std::move(place));
                assign->m_operands.push_back(std::move(value));
                Stmt statement = make_stmt(StmtKind::Expr, decl->m_span);
                statement.m_expr = std::move(assign);
                m_fn->m_body.push_back(std::move(statement));
            }
            pop_scope();
        });
        if (m_fn->m_lowered) run_drops();
        m_fn = nullptr;
        for (size_t i = 0; i < m_pending.size(); ++i) lower_pending_lambda(m_pending[i]);
        m_pending.clear();
    }

    /// Inserts the destructor calls of the function just lowered and checks its moves.
    void run_drops() {
        try {
            m_drops.run(*m_fn);
        } catch (const NotLowerable& reason) {
            m_fn->m_lowered = false;
            m_fn->m_reason = reason.m_reason;
            m_fn->m_reason_span = reason.m_span;
            m_fn->m_body.clear();
            m_fn->m_locals.clear();
            m_fn->m_param_count = 0;
        }
    }

    /// Runs `lower` on the current function (`m_fn`) until it settles: once per literal-initialized local that turns out to
    /// need another type; bounded by the number of locals. The function is left empty and with its reason when it fails.
    template <typename Body>
    void lower_attempts(const Bindings& bindings, const Body& lower) {
        const size_t pending_mark = m_pending.size();
        m_lambda_count = 0;
        for (size_t attempt = 0;; ++attempt) {
            m_scopes.clear();
            m_defaulted.clear();
            m_isolated = false;
            m_subst = bindings;
            m_fn->m_locals.clear();
            m_fn->m_body.clear();
            m_fn->m_param_count = 0;
            m_pending.resize(pending_mark);   // the lambdas of an earlier attempt are met again
            m_lambda_count = 0;
            try {
                lower();
                m_fn->m_lowered = true;
                break;
            } catch (const RetypeLocal& retype) {
                if (attempt >= 64) {
                    m_fn->m_reason = "the types of literal-initialized locals do not settle";
                    break;
                }
                m_retypes[retype.m_local] = retype.m_type;
            } catch (const NotLowerable& reason) {
                m_fn->m_reason = reason.m_reason;
                m_fn->m_reason_span = reason.m_span;
                break;
            }
        }
        if (!m_fn->m_lowered) {
            m_fn->m_body.clear();
            m_fn->m_locals.clear();
            m_fn->m_param_count = 0;
            m_pending.resize(pending_mark);   // a function that is not lowered has no lambdas
        }
        m_scopes.clear();
        m_subst.clear();
        m_isolated = false;
    }

    /// The body of a lambda as a function: its parameters, then one local per captured variable of the enclosing function.
    void lower_pending_lambda(const PendingLambda& pending) {
        Function fn;
        fn.m_name = pending.m_name;
        fn.m_decl = pending.m_outer;
        fn.m_is_lambda = true;
        fn.m_reason_span = pending.m_lambda->m_span;
        m_module.m_functions.push_back(std::move(fn));
        m_fn = &m_module.m_functions.back();
        const TypeCheckerPass2* saved_checker = m_checker;
        const SymbolTablePass0* saved_pass0 = m_pass0;
        m_checker = pending.m_checker;
        m_pass0 = pending.m_pass0;
        m_retypes.clear();
        lower_attempts(pending.m_subst, [&] {
            const FunctionDeclNode* decl = pending.m_lambda->m_function;
            {
                const SignatureScope signature(*this, decl);
                m_fn->m_return = lower_type(decl->m_return_type);
            }
            push_scope();
            for (const ParameterDecl& param : decl->m_params) {
                const SignatureScope signature(*this, decl);
                const TypeId type = lower_type(param.m_type);
                declare(param.m_name, type, true, true);
            }
            m_fn->m_param_count = m_fn->m_locals.size();
            for (size_t i = 0; i < pending.m_captures.size(); ++i) {
                const PendingLambda::Capture& capture = pending.m_captures[i];
                const LocalId id = declare(capture.m_name, capture.m_type, capture.m_mutable, false);
                m_fn->m_locals[id].m_capture = static_cast<int>(i);
            }
            lower_statements(decl->m_body, m_fn->m_body);
            pop_scope();
        });
        if (m_fn->m_lowered) run_drops();
        m_checker = saved_checker;
        m_pass0 = saved_pass0;
        m_fn = nullptr;
    }

    void lower_body(const FunctionDeclNode* decl, const ClassDeclNode* owner, SymbolID owner_name, const Instantiation* instantiation) {
        if (decl->m_is_async) fail("async functions (state machine lowering is not implemented)", decl->m_span);
        if (instantiation == nullptr) {
            if (!decl->m_type_params.empty()) fail("generic function lowered without type arguments", decl->m_span);
            if (owner != nullptr && !owner->m_type_params.empty()) fail("method of a generic type lowered without type arguments", decl->m_span);
        }
        const TypeId signature_self = instantiation != nullptr ? instantiation->m_self : NO_TYPE;
        {
            const SignatureScope signature(*this, decl, signature_self);
            m_fn->m_return = lower_type(decl->m_return_type);
        }
        push_scope();
        if (decl->m_receiver.m_kind != ReceiverKind::None) {
            TypeId self_type = instantiation != nullptr ? instantiation->m_self : NO_TYPE;
            if (self_type == NO_TYPE) {
                if (owner_name == INVALID_SYMBOL_ID) fail("method without an owner type", decl->m_span);
                const auto scalar = primitive(name_of(owner_name));   // `impl Hashable for i32`
                self_type = scalar.has_value() ? *scalar : named(owner_name);
            }
            switch (decl->m_receiver.m_kind) {
                case ReceiverKind::ByValue: declare(decl->m_receiver.m_self_name, self_type, true, true); break;
                case ReceiverKind::ByConstRef:
                case ReceiverKind::Deduced:   // read-only inside: one body serves mutable and const objects
                    declare(decl->m_receiver.m_self_name, view(TypeKind::Reference, true, self_type), true, true);
                    break;
                default: declare(decl->m_receiver.m_self_name, view(TypeKind::Reference, false, self_type), true, true); break;
            }
        }
        for (const ParameterDecl& param : decl->m_params) {
            const SignatureScope signature(*this, decl, signature_self);
            const TypeId type = lower_type(param.m_type);
            declare(param.m_name, type, true, true);
        }
        m_fn->m_param_count = m_fn->m_locals.size();
        if (decl->m_is_ctor) {
            // A constructor fills the object `self` field by field (the checker proved that every field is set) and hands it back.
            TypeId self_type = instantiation != nullptr ? instantiation->m_self : NO_TYPE;
            if (self_type == NO_TYPE) {
                if (owner_name == INVALID_SYMBOL_ID) fail("constructor without an owner type", decl->m_span);
                self_type = named(owner_name);
            }
            Stmt let = make_stmt(StmtKind::Let, decl->m_span);
            let.m_local = declare(decl->m_ctor_self, self_type, true, false);
            m_ctor_self = let.m_local;
            m_fn->m_ctor_self = let.m_local;
            m_ctor_fn = m_fn;
            m_fn->m_body.push_back(std::move(let));
        }
        lower_statements(decl->m_body, m_fn->m_body);
        if (decl->m_is_ctor && (m_fn->m_body.empty() || m_fn->m_body.back().m_kind != StmtKind::Return)) {
            m_fn->m_body.push_back(return_self(decl->m_span));
        }
        m_ctor_self = NO_LOCAL;
        m_ctor_fn = nullptr;
        pop_scope();
    }

    /// `return self;` of a constructor.
    [[nodiscard]] Stmt return_self(SourceSpan span) {
        Stmt ret = make_stmt(StmtKind::Return, span);
        ret.m_expr = node(ExprKind::Local, m_fn->m_locals[m_ctor_self].m_type, span);
        ret.m_expr->m_local = m_ctor_self;
        return ret;
    }

    // ---- statements ----------------------------------------------------------------------------

    void lower_statements(const std::vector<StmtNode*>& stmts, std::vector<Stmt>& out) {
        for (const StmtNode* stmt : stmts) lower_statement(stmt, out);
    }

    void lower_scoped(const BlockStmt* block, std::vector<Stmt>& out) {
        if (block == nullptr) return;
        push_scope();
        lower_statements(block->m_statements, out);
        pop_scope();
    }

    [[nodiscard]] static Stmt make_stmt(StmtKind kind, SourceSpan span) {
        Stmt stmt;
        stmt.m_kind = kind;
        stmt.m_span = span;
        return stmt;
    }

    /// A `try` may appear in the plain statements (an expression, a declaration, a return): its statements go in front of the statement,
    /// where it runs once. A condition, a loop or the right side of `&&` / `||` do not run once and in order, so `try` is refused there.
    struct PreludeScope {
        Lowerer& m_lowerer;
        std::vector<Stmt>* m_saved;
        PreludeScope(Lowerer& lowerer, std::vector<Stmt>* target) : m_lowerer(lowerer), m_saved(lowerer.m_prelude) { lowerer.m_prelude = target; }
        ~PreludeScope() { m_lowerer.m_prelude = m_saved; }
        PreludeScope(const PreludeScope&) = delete;
        PreludeScope& operator=(const PreludeScope&) = delete;
    };

    void lower_statement(const StmtNode* stmt, std::vector<Stmt>& out) {
        const bool plain = dynamic_cast<const ReturnStmt*>(stmt) != nullptr || dynamic_cast<const ExprStmt*>(stmt) != nullptr || dynamic_cast<const DeclStmt*>(stmt) != nullptr;
        const PreludeScope prelude(*this, plain ? &out : nullptr);
        if (const auto* ret = dynamic_cast<const ReturnStmt*>(stmt)) {
            if (m_ctor_self != NO_LOCAL && m_ctor_fn == m_fn) {   // `return;` in a constructor hands back the finished object
                out.push_back(return_self(stmt->m_span));
                return;
            }
            Stmt s = make_stmt(StmtKind::Return, stmt->m_span);
            if (ret->m_value != nullptr) {
                if (ty(m_fn->m_return).m_kind == TypeKind::Never) fail("'return' in a function that never returns", stmt->m_span);
                s.m_expr = coerce(lower_expr(ret->m_value, m_fn->m_return), m_fn->m_return, ret->m_value->m_span);
            }
            out.push_back(std::move(s));
        } else if (const auto* expr_stmt = dynamic_cast<const ExprStmt*>(stmt)) {
            lower_expression_statement(expr_stmt, out);
        } else if (const auto* decl_stmt = dynamic_cast<const DeclStmt*>(stmt)) {
            const auto* var = dynamic_cast<const VarDeclNode*>(decl_stmt->m_decl);
            if (var == nullptr) fail("declarations other than variables inside a function", stmt->m_span);
            Stmt s = make_stmt(StmtKind::Let, stmt->m_span);
            TypeId type = NO_TYPE;
            if (var->m_type != nullptr) {
                type = lower_type(var->m_type);
                if (var->m_initializer != nullptr) s.m_expr = coerce(lower_expr(var->m_initializer, type), type, var->m_initializer->m_span);
            } else {
                if (var->m_initializer == nullptr) fail("variable '" + name_of(var->m_name) + "' has neither a type nor an initializer", stmt->m_span);
                out.push_back(lower_inferred_let(var->m_name, var->m_initializer, var->m_kind == BindingKind::Mutable, stmt->m_span));
                return;
            }
            require_storable(type, stmt->m_span);
            s.m_local = declare(var->m_name, type, var->m_kind == BindingKind::Mutable, false);
            out.push_back(std::move(s));
        } else if (const auto* block = dynamic_cast<const BlockStmt*>(stmt)) {
            Stmt s = make_stmt(StmtKind::Block, stmt->m_span);
            lower_scoped(block, s.m_body);
            out.push_back(std::move(s));
        } else if (const auto* if_stmt = dynamic_cast<const IfStmt*>(stmt)) {
            out.push_back(lower_if(if_stmt));
        } else if (const auto* match_stmt = dynamic_cast<const MatchStmt*>(stmt)) {
            out.push_back(lower_match(match_stmt));
        } else if (const auto* while_stmt = dynamic_cast<const WhileStmt*>(stmt)) {
            Stmt s = make_stmt(StmtKind::While, stmt->m_span);
            s.m_expr = as_condition(lower_expr(while_stmt->m_condition, bool_type()), while_stmt->m_condition->m_span);
            lower_scoped(while_stmt->m_body, s.m_body);
            out.push_back(std::move(s));
        } else if (const auto* for_stmt = dynamic_cast<const ForStmt*>(stmt)) {
            lower_for(for_stmt, out);
        } else if (dynamic_cast<const BreakStmt*>(stmt) != nullptr) {
            out.push_back(make_stmt(StmtKind::Break, stmt->m_span));
        } else if (dynamic_cast<const ContinueStmt*>(stmt) != nullptr) {
            out.push_back(make_stmt(StmtKind::Continue, stmt->m_span));
        } else if (const auto* conditional = dynamic_cast<const ConditionalStmt*>(stmt)) {
            const bool on_types = std::ranges::any_of(conditional->m_branches, [](const ConditionalBranch& b) { return b.m_constraint != nullptr; });
            const ConditionalBranch* chosen = nullptr;
            if (on_types) {
                // `@if Hashable<T> { ... } @else { ... }`: decided for this instance (an `@elif` among them is folded here too)
                for (const ConditionalBranch& branch : conditional->m_branches) {
                    std::string ignored;
                    if (branch.m_constraint != nullptr) {
                        if (satisfies(branch.m_constraint, ignored)) { chosen = &branch; break; }
                    } else if (branch.m_condition == nullptr) {
                        chosen = &branch;   // @else
                        break;
                    } else {
                        std::optional<int64_t> value;
                        unevaluated({}, [&] { value = fold_constant(*lower_expr(branch.m_condition, bool_type())); });
                        if (!value.has_value()) fail("the condition of '@elif' is not a constant known at compile time", branch.m_condition->m_span);
                        if (*value != 0) {
                            chosen = &branch;
                            break;
                        }
                    }
                }
            } else {
                chosen = m_checker->active_branch(conditional);
            }
            if (const ConditionalBranch* branch = chosen) {
                Stmt s = make_stmt(StmtKind::Block, stmt->m_span);
                push_scope();
                lower_statements(branch->m_body, s.m_body);
                pop_scope();
                out.push_back(std::move(s));
            }
        } else {
            fail("unsupported statement", stmt->m_span);
        }
    }

    /// `var x = value;` / `x = value;`: the local takes the value's type. A literal gives `i32` / `f64` unless the
    /// local's uses demanded another numeric type on an earlier attempt.
    [[nodiscard]] Stmt lower_inferred_let(SymbolID name, const ExprNode* init, bool is_mutable, SourceSpan span) {
        Stmt s = make_stmt(StmtKind::Let, span);
        const auto next_id = static_cast<LocalId>(m_fn->m_locals.size());
        const bool literal = is_untyped(init) && dynamic_cast<const NullLiteralExpr*>(init) == nullptr;
        TypeId type = NO_TYPE;
        if (const auto retyped = m_retypes.find(next_id); literal && retyped != m_retypes.end()) {
            type = retyped->second;
            s.m_expr = coerce(lower_expr(init, type), type, span);
        } else {
            s.m_expr = lower_expr(init, NO_TYPE);
            type = s.m_expr->m_type;
        }
        require_storable(type, span);
        s.m_local = declare(name, type, is_mutable, false);
        if (literal) m_defaulted.insert(s.m_local);
        return s;
    }

    void require_storable(TypeId type, SourceSpan span) {
        const TypeKind kind = ty(type).m_kind;
        if (kind == TypeKind::Void || kind == TypeKind::Never) fail("a variable cannot hold a value of type '" + m_module.m_types.text(type) + "'", span);
    }

    /// `for (init; condition; step) { body }`: the initializer and the loop share a scope, so they become a Block
    /// (when there is an initializer). The step is its own field, not appended to the body, because `continue` must
    /// still run it.
    void lower_for(const ForStmt* for_stmt, std::vector<Stmt>& out) {
        push_scope();
        Stmt loop = make_stmt(StmtKind::For, for_stmt->m_span);
        Stmt scope = make_stmt(StmtKind::Block, for_stmt->m_span);
        if (for_stmt->m_init != nullptr) lower_statement(for_stmt->m_init, scope.m_body);
        if (for_stmt->m_condition != nullptr) {
            loop.m_expr = as_condition(lower_expr(for_stmt->m_condition, bool_type()), for_stmt->m_condition->m_span);
        }
        lower_scoped(for_stmt->m_body, loop.m_body);
        if (for_stmt->m_step != nullptr) loop.m_step = lower_expr(for_stmt->m_step, NO_TYPE);
        pop_scope();
        if (for_stmt->m_init == nullptr) {
            out.push_back(std::move(loop));
        } else {
            scope.m_body.push_back(std::move(loop));
            out.push_back(std::move(scope));
        }
    }

    /// The pattern of one arm against enum `info`: pushes a scope holding the arm's payload names (the caller pops it).
    [[nodiscard]] MatchCase lower_match_pattern(const MatchArm& arm, const EnumInfo& info) {
        MatchCase lowered;
        lowered.m_span = arm.m_span;
        push_scope();
        if (arm.m_wildcard) {
            lowered.m_wildcard = true;
            return lowered;
        }
        bool known = false;
        for (size_t i = 0; i < info.m_variants.size(); ++i) {
            if (info.m_variants[i].m_name == arm.m_path.back()) { lowered.m_variant = i; known = true; }
        }
        if (!known) fail("variant '" + name_of(arm.m_path.back()) + "' of '" + name_of(info.m_name) + "'", arm.m_span);
        const EnumVariantInfo& variant = info.m_variants[lowered.m_variant];
        if (arm.m_has_bindings && arm.m_bindings.size() == variant.m_payload.size()) {
            for (size_t i = 0; i < arm.m_bindings.size(); ++i) {
                lowered.m_bindings.push_back(arm.m_bindings[i].m_ignored ? NO_LOCAL
                                                                         : declare(arm.m_bindings[i].m_name, variant.m_payload[i], false, false));
            }
        }
        return lowered;
    }

    /// The variants `Ok(T)` and `Err(E)` of a `Result`-shaped enum (any enum named like one: two variants, each with one payload value).
    struct ResultShape {
        size_t m_ok{0};
        size_t m_err{0};
        TypeId m_ok_type{NO_TYPE};
        TypeId m_err_type{NO_TYPE};
    };

    [[nodiscard]] std::optional<ResultShape> result_shape(TypeId type) {
        const Type& named = ty(type);
        const EnumInfo* info = named.m_kind == TypeKind::Named ? m_module.find_enum(named.m_name) : nullptr;
        if (info == nullptr || info->m_variants.size() != 2) return std::nullopt;
        ResultShape shape;
        bool ok = false;
        bool err = false;
        for (size_t i = 0; i < 2; ++i) {
            const EnumVariantInfo& variant = info->m_variants[i];
            if (variant.m_payload.size() != 1) return std::nullopt;
            if (name_of(variant.m_name) == "Ok") {
                shape.m_ok = i;
                shape.m_ok_type = variant.m_payload[0];
                ok = true;
            } else if (name_of(variant.m_name) == "Err") {
                shape.m_err = i;
                shape.m_err_type = variant.m_payload[0];
                err = true;
            }
        }
        if (!ok || !err) return std::nullopt;
        return shape;
    }

    [[nodiscard]] ExprPtr local_read(LocalId local, SourceSpan span) {
        ExprPtr out = node(ExprKind::Local, m_fn->m_locals[local].m_type, span);
        out->m_local = local;
        return out;
    }

    /// `try expr`: `expr` is a `Result<T, E>`. When it holds a value, that is the result; when it holds an error, the function returns that
    /// error as its own (`Result<_, E2>`; `E2::from(error)` when `E2` is not `E`). Lowered into statements before the one it is in:
    ///     let r = expr;  let value: T;  match r { Ok(v) => value = v, Err(e) => return Err(convert(e)) }
    [[nodiscard]] ExprPtr lower_try(const IntrinsicCallExpr* intrinsic) {
        const SourceSpan span = intrinsic->m_span;
        if (intrinsic->m_args.size() != 1) fail("'try' takes the value to unwrap: try f(x)", span);
        if (m_prelude == nullptr) {
            fail("'try' can only be used in a statement that is an expression, a declaration or a return, and not in a condition, a loop head, a match arm or the "
                 "right side of '&&' / '||' (there it would not run exactly once): write 'var r = try f();' first", span);
        }
        std::vector<Stmt>& out = *m_prelude;
        ExprPtr inner = to_value(lower_expr(intrinsic->m_args[0], NO_TYPE));
        const std::optional<ResultShape> source = result_shape(inner->m_type);
        if (!source.has_value()) fail("'try' needs a value of type Result<T, E> (written T!E), found '" + m_module.m_types.text(inner->m_type) + "'", span);
        const std::optional<ResultShape> target = result_shape(m_fn->m_return);
        if (!target.has_value()) {
            fail("'try' returns the error to the caller, so the function must return a Result<T, E> (written T!E), not '" + m_module.m_types.text(m_fn->m_return) + "'", span);
        }
        const ResultShape from = *source;
        const ResultShape to = *target;
        const size_t number = m_try_count++;
        const TypeId result_type = inner->m_type;
        const LocalId holder = declare(StringInterner::get().intern("__try" + std::to_string(number)), result_type, false, false);
        {
            Stmt let = make_stmt(StmtKind::Let, span);
            let.m_local = holder;
            let.m_expr = std::move(inner);
            out.push_back(std::move(let));
        }
        const LocalId value = declare(StringInterner::get().intern("__try" + std::to_string(number) + "_value"), from.m_ok_type, true, false);
        {
            Stmt let = make_stmt(StmtKind::Let, span);
            let.m_local = value;
            out.push_back(std::move(let));
        }
        Stmt match = make_stmt(StmtKind::Match, span);
        match.m_expr = local_read(holder, span);
        {   // Ok(v) => value = v
            MatchCase arm;
            arm.m_span = span;
            arm.m_variant = from.m_ok;
            push_scope();
            const LocalId payload = declare(StringInterner::get().intern("__try" + std::to_string(number) + "_ok"), from.m_ok_type, false, false);
            arm.m_bindings.push_back(payload);
            Stmt assign = make_stmt(StmtKind::Expr, span);
            assign.m_expr = node(ExprKind::Assign, void_type(), span);
            assign.m_expr->m_operands.push_back(local_read(value, span));
            assign.m_expr->m_operands.push_back(local_read(payload, span));
            arm.m_body.push_back(std::move(assign));
            pop_scope();
            match.m_arms.push_back(std::move(arm));
        }
        {   // Err(e) => return Err(e converted)
            MatchCase arm;
            arm.m_span = span;
            arm.m_variant = from.m_err;
            push_scope();
            const SymbolID error_name = StringInterner::get().intern("__try" + std::to_string(number) + "_err");
            const LocalId payload = declare(error_name, from.m_err_type, false, false);
            arm.m_bindings.push_back(payload);
            ExprPtr error = local_read(payload, span);
            if (from.m_err_type != to.m_err_type) error = convert_error(std::move(error), error_name, to.m_err_type, span);
            ExprPtr failure = node(ExprKind::EnumLit, m_fn->m_return, span);
            failure->m_index = to.m_err;
            failure->m_text = name_of(ty(m_fn->m_return).m_name) + "::Err";
            failure->m_operands.push_back(std::move(error));
            Stmt ret = make_stmt(StmtKind::Return, span);
            ret.m_expr = std::move(failure);
            arm.m_body.push_back(std::move(ret));
            pop_scope();
            match.m_arms.push_back(std::move(arm));
        }
        out.push_back(std::move(match));
        return local_read(value, span);
    }

    /// The error `error` (a read of the local `name`) as a `target`: `Target::from(error)`, the function of the `impl From<E> for Target`.
    [[nodiscard]] ExprPtr convert_error(ExprPtr error, SymbolID name, TypeId target, SourceSpan span) {
        const SymbolID from = StringInterner::get().intern("from");
        const FunctionDeclNode* function = bound_function(target, from);
        if (function == nullptr || function->m_receiver.m_kind != ReceiverKind::None || function->m_params.size() != 1) {
            fail("'try' cannot turn an error of type '" + m_module.m_types.text(error->m_type) + "' into the function's '" + m_module.m_types.text(target) +
                     "': write 'impl From<" + m_module.m_types.text(error->m_type) + "> for " + m_module.m_types.text(target) + " { static fn from(error: " +
                     m_module.m_types.text(error->m_type) + ") -> " + m_module.m_types.text(target) + " { ... } }'",
                 span);
        }
        const SymbolID alias = StringInterner::get().intern("__target" + std::to_string(m_try_count));
        auto path = std::make_unique<PathExpr>();
        path->m_segments = {alias, from};
        path->m_span = span;
        auto argument = std::make_unique<IdentifierExpr>(name);
        argument->m_span = span;
        auto call = std::make_unique<CallExpr>();
        call->m_callee = path.get();
        call->m_args.emplace_back(INVALID_SYMBOL_ID, argument.get());
        call->m_span = span;
        const CallExpr* call_ptr = call.get();
        m_synthetic.push_back(std::move(path));
        m_synthetic.push_back(std::move(argument));
        m_synthetic.push_back(std::move(call));
        m_subst[alias] = target;
        ExprPtr converted = lower_call(call_ptr, target);
        m_subst.erase(alias);
        if (converted->m_type != target) {
            fail("'" + m_module.m_types.text(target) + "::from' returns '" + m_module.m_types.text(converted->m_type) + "', not '" + m_module.m_types.text(target) + "'", span);
        }
        return converted;
    }

    /// A `match` that is not a plain switch on enum variants: a match on numbers, characters, booleans or strings, or one with guards.
    [[nodiscard]] static bool needs_sequential_match(const std::vector<MatchArm>& arms) {
        return std::ranges::any_of(arms, [](const MatchArm& arm) { return !arm.m_alternatives.empty() || arm.m_binding != INVALID_SYMBOL_ID || arm.m_guard != nullptr ||
                                                    std::ranges::any_of(arm.m_bindings, [](const MatchBinding& b) { return b.m_nested != nullptr; }); });
    }

    [[nodiscard]] ExprPtr bool_value(bool value, SourceSpan span) {
        ExprPtr out = node(ExprKind::BoolLit, bool_type(), span);
        out->m_int = value ? 1 : 0;
        return out;
    }

    [[nodiscard]] ExprPtr binary_of(TokenKind op, ExprPtr lhs, ExprPtr rhs, SourceSpan span) {
        ExprPtr out = node(ExprKind::Binary, bool_type(), span);
        out->m_op = op;
        out->m_operands.push_back(std::move(lhs));
        out->m_operands.push_back(std::move(rhs));
        return out;
    }

    /// A match with scalar patterns or guards, written out as a sequence of tests, each running its arm only when no earlier one did:
    ///     let held = subject;  let done = false;
    ///     if (!done && (held == 1 || held >= 10 && held <= 20)) { let n = held; if (guard) { done = true; body } }
    ///     if (!done) { match held { Enum::A(x) => { if (guard) { done = true; body } } _ => {} } }
    /// The statements go to `out`; in the value form the arms store into one local, which is returned (NO_LOCAL for the statement form).
    LocalId lower_sequential_match(const ExprNode* subject_node, const std::vector<MatchArm>& arms, SourceSpan span, bool as_value, TypeId expected,
                                   std::vector<Stmt>& out) {
        ExprPtr subject = to_value(lower_expr(subject_node, NO_TYPE));
        const PreludeScope no_try(*this, nullptr);   // only some arms run: no `try` in a guard or an arm's value
        const TypeId subject_type = subject->m_type;
        const std::string tag = "__match" + std::to_string(m_try_count++);
        auto& interner = StringInterner::get();
        const LocalId held = declare(interner.intern(tag), subject_type, false, false);
        {
            Stmt let = make_stmt(StmtKind::Let, span);
            let.m_local = held;
            let.m_expr = std::move(subject);
            out.push_back(std::move(let));
        }
        const LocalId done = declare(interner.intern(tag + "_done"), bool_type(), true, false);
        {
            Stmt let = make_stmt(StmtKind::Let, span);
            let.m_local = done;
            let.m_expr = bool_value(false, span);
            out.push_back(std::move(let));
        }
        TypeId result_type = expected;
        LocalId result = NO_LOCAL;
        if (as_value) {
            result = declare(interner.intern(tag + "_value"), result_type, true, false);
            Stmt let = make_stmt(StmtKind::Let, span);
            let.m_local = result;
            out.push_back(std::move(let));
        }
        const Type& subject_shape = ty(subject_type);
        const EnumInfo* enum_info = subject_shape.m_kind == TypeKind::Named ? m_module.find_enum(subject_shape.m_name) : nullptr;
        const EnumInfo enum_copy = enum_info != nullptr ? *enum_info : EnumInfo{};   // a copy: lowering an arm may register more enums

        // `done = true;` then the arm's statements (or its value), all behind the guard when there is one
        const auto arm_run = [&](const MatchArm& arm, std::vector<Stmt>& body) {
            std::vector<Stmt> run;
            Stmt flag = make_stmt(StmtKind::Expr, arm.m_span);
            flag.m_expr = node(ExprKind::Assign, void_type(), arm.m_span);
            flag.m_expr->m_operands.push_back(local_read(done, arm.m_span));
            flag.m_expr->m_operands.push_back(bool_value(true, arm.m_span));
            run.push_back(std::move(flag));
            if (!as_value) {
                lower_scoped(arm.m_body, run);
            } else {
                ExprPtr value = lower_expr(arm.m_value, result_type);
                if (result_type == NO_TYPE) {
                    result_type = value->m_type;
                    m_fn->m_locals[result].m_type = result_type;
                }
                Stmt store = make_stmt(StmtKind::Expr, arm.m_span);
                store.m_expr = node(ExprKind::Assign, void_type(), arm.m_span);
                store.m_expr->m_operands.push_back(local_read(result, arm.m_span));
                store.m_expr->m_operands.push_back(coerce(std::move(value), result_type, arm.m_value->m_span));
                run.push_back(std::move(store));
            }
            if (arm.m_guard != nullptr) {
                Stmt guarded = make_stmt(StmtKind::If, arm.m_span);
                guarded.m_expr = as_condition(lower_expr(arm.m_guard, bool_type()), arm.m_guard->m_span);
                guarded.m_body = std::move(run);
                body.push_back(std::move(guarded));
            } else {
                for (Stmt& s : run) body.push_back(std::move(s));
            }
        };
        const auto not_done = [&](SourceSpan at) {
            ExprPtr flag = node(ExprKind::Unary, bool_type(), at);
            flag->m_op = TokenKind::Bang;
            flag->m_operands.push_back(local_read(done, at));
            return flag;
        };

        // `value == 1 || value >= 10 && value <= 20` for the values of a scalar pattern (null when it names none); `name` is the local's name
        const auto scalar_test = [&](const MatchArm& pattern, LocalId value, TypeId value_type, const std::string& name) -> ExprPtr {
            ExprPtr test;
            for (const MatchAlternative& alternative : pattern.m_alternatives) {
                ExprPtr one;
                const auto* text = dynamic_cast<const StringLiteralExpr*>(alternative.m_low);
                if (text != nullptr) {
                    // `held.equals("text")`, written as the call it is
                    auto receiver = std::make_unique<IdentifierExpr>(interner.intern(name));
                    receiver->m_span = alternative.m_low->m_span;
                    auto member = std::make_unique<MemberExpr>(receiver.get(), interner.intern("equals"));
                    member->m_span = alternative.m_low->m_span;
                    auto call = std::make_unique<CallExpr>();
                    call->m_callee = member.get();
                    call->m_args.emplace_back(INVALID_SYMBOL_ID, alternative.m_low);
                    call->m_span = alternative.m_low->m_span;
                    const CallExpr* call_ptr = call.get();
                    m_synthetic.push_back(std::move(receiver));
                    m_synthetic.push_back(std::move(member));
                    m_synthetic.push_back(std::move(call));
                    one = as_condition(lower_call(call_ptr, bool_type()), alternative.m_low->m_span);
                } else if (alternative.m_high == nullptr) {
                    one = binary_of(TokenKind::EqualEqual, local_read(value, pattern.m_span), lower_expr(alternative.m_low, value_type), alternative.m_low->m_span);
                } else {
                    ExprPtr low = binary_of(TokenKind::GreaterEqual, local_read(value, pattern.m_span), lower_expr(alternative.m_low, value_type), alternative.m_low->m_span);
                    ExprPtr high = binary_of(alternative.m_inclusive ? TokenKind::LessEqual : TokenKind::Less, local_read(value, pattern.m_span),
                                             lower_expr(alternative.m_high, value_type), alternative.m_high->m_span);
                    one = binary_of(TokenKind::AmpAmp, std::move(low), std::move(high), alternative.m_low->m_span);
                }
                test = test == nullptr ? std::move(one) : binary_of(TokenKind::PipePipe, std::move(test), std::move(one), pattern.m_span);
            }
            return test;
        };

        // The pattern `pattern` tested against the local `value` (an enum: a one-arm match that binds the payload, the patterns inside it
        // tested in turn; numbers and the like: an `if`); `inner` adds the statements that run when everything matched, with the names in scope.
        std::function<void(const MatchArm&, LocalId, TypeId, const std::string&, const std::function<void(std::vector<Stmt>&)>&, std::vector<Stmt>&)> match_pattern;
        match_pattern = [&](const MatchArm& pattern, LocalId value, TypeId value_type, const std::string& name,
                            const std::function<void(std::vector<Stmt>&)>& inner, std::vector<Stmt>& into) {
            if (m_drops.kind_of(value_type) != DropKind::None) {
                fail("a guard (`if`) or a pattern inside a pattern on an enum that owns a value needing a drop is not supported yet: the arm would own the payload "
                     "before the test has decided; test the condition inside the arm instead", pattern.m_span);
            }
            if (pattern.m_path.empty()) {
                Stmt gate = make_stmt(StmtKind::If, pattern.m_span);
                gate.m_expr = scalar_test(pattern, value, value_type, name);
                if (gate.m_expr == nullptr) { inner(into); return; }
                inner(gate.m_body);
                into.push_back(std::move(gate));
                return;
            }
            const Type& shape = ty(value_type);
            const EnumInfo* found = shape.m_kind == TypeKind::Named ? m_module.find_enum(shape.m_name) : nullptr;
            if (found == nullptr) fail("a match on '" + m_module.m_types.text(value_type) + "' (only enum values, numbers, characters, booleans and strings can be matched)", pattern.m_span);
            const EnumInfo info = *found;
            MatchCase lowered;
            lowered.m_span = pattern.m_span;
            push_scope();
            bool known = false;
            for (size_t i = 0; i < info.m_variants.size(); ++i) {
                if (info.m_variants[i].m_name == pattern.m_path.back()) { lowered.m_variant = i; known = true; }
            }
            if (!known) fail("variant '" + name_of(pattern.m_path.back()) + "' of '" + name_of(info.m_name) + "'", pattern.m_span);
            const EnumVariantInfo& variant = info.m_variants[lowered.m_variant];
            struct Inside { LocalId m_local; const MatchArm* m_pattern; TypeId m_type; std::string m_name; };
            std::vector<Inside> inside;
            if (pattern.m_has_bindings && pattern.m_bindings.size() == variant.m_payload.size()) {
                for (size_t i = 0; i < pattern.m_bindings.size(); ++i) {
                    const MatchBinding& binding = pattern.m_bindings[i];
                    if (binding.m_nested != nullptr) {
                        const std::string hidden = "__inner" + std::to_string(m_try_count++);
                        const LocalId temp = declare(interner.intern(hidden), variant.m_payload[i], false, false);
                        lowered.m_bindings.push_back(temp);
                        inside.push_back({temp, binding.m_nested, variant.m_payload[i], hidden});
                    } else {
                        lowered.m_bindings.push_back(binding.m_ignored ? NO_LOCAL : declare(binding.m_name, variant.m_payload[i], false, false));
                    }
                }
            }
            const std::function<void(size_t, std::vector<Stmt>&)> step = [&](size_t k, std::vector<Stmt>& body) {
                if (k == inside.size()) { inner(body); return; }
                match_pattern(*inside[k].m_pattern, inside[k].m_local, inside[k].m_type, inside[k].m_name,
                              [&](std::vector<Stmt>& deeper) { step(k + 1, deeper); }, body);
            };
            step(0, lowered.m_body);
            pop_scope();
            Stmt one = make_stmt(StmtKind::Match, pattern.m_span);
            one.m_expr = local_read(value, pattern.m_span);
            one.m_arms.push_back(std::move(lowered));
            MatchCase rest;
            rest.m_wildcard = true;
            rest.m_span = pattern.m_span;
            one.m_arms.push_back(std::move(rest));
            into.push_back(std::move(one));
        };

        for (const MatchArm& arm : arms) {
            const bool by_value = arm.m_wildcard || arm.m_binding != INVALID_SYMBOL_ID || !arm.m_alternatives.empty();
            Stmt gate = make_stmt(StmtKind::If, arm.m_span);
            if (!by_value) {
                // an enum arm with a guard or a pattern inside it
                if (enum_info == nullptr) fail("a match on '" + m_module.m_types.text(subject_type) + "' (only enum values, numbers, characters, booleans and strings can be matched)", subject_node->m_span);
                gate.m_expr = not_done(arm.m_span);
                match_pattern(arm, held, subject_type, tag, [&](std::vector<Stmt>& body) { arm_run(arm, body); }, gate.m_body);
                out.push_back(std::move(gate));
                continue;
            }
            push_scope();
            ExprPtr test = scalar_test(arm, held, subject_type, tag);
            if (arm.m_binding != INVALID_SYMBOL_ID) {
                const LocalId name = declare(arm.m_binding, subject_type, false, false);
                Stmt let = make_stmt(StmtKind::Let, arm.m_span);
                let.m_local = name;
                let.m_expr = local_read(held, arm.m_span);
                gate.m_body.push_back(std::move(let));
            }
            arm_run(arm, gate.m_body);
            pop_scope();
            gate.m_expr = test == nullptr ? not_done(arm.m_span) : binary_of(TokenKind::AmpAmp, not_done(arm.m_span), std::move(test), arm.m_span);
            out.push_back(std::move(gate));
        }
        return result;
    }

    /// `match value { Enum::A(x) => expr, _ => expr }` as a value: every arm is converted to one type, the expected
    /// type when the context gives one, otherwise the type of the first arm.
    [[nodiscard]] ExprPtr lower_match_expr(const MatchExpr* match, TypeId expected) {
        if (needs_sequential_match(match->m_arms)) {
            if (m_prelude == nullptr) {
                fail("a 'match' on values or with guards can only be used in a statement that is an expression, a declaration or a return, and not in a condition, "
                     "a loop head, a match arm or the right side of '&&' / '||': write 'var r = match ...;' first", match->m_span);
            }
            std::vector<Stmt>& out = *m_prelude;
            const LocalId result = lower_sequential_match(match->m_subject, match->m_arms, match->m_span, true, expected, out);
            return local_read(result, match->m_span);
        }
        ExprPtr subject = lower_expr(match->m_subject, NO_TYPE);
        const Type& subject_type = ty(subject->m_type);
        const EnumInfo* found = subject_type.m_kind == TypeKind::Named ? m_module.find_enum(subject_type.m_name) : nullptr;
        if (found == nullptr) fail("a match on '" + m_module.m_types.text(subject->m_type) + "' (only non-generic enum values can be matched)", match->m_subject->m_span);
        const EnumInfo info = *found;   // a copy: lowering an arm may register more enums
        TypeId result = expected;
        if (m_prelude != nullptr && m_drops.kind_of(subject->m_type) != DropKind::None) {
            // An enum that owns a value needing a drop is taken apart by a match statement (its arms own the payloads and drop them),
            // so the value form is written as one: each arm stores its value into a local that the match then stands for.
            std::vector<Stmt>& out = *m_prelude;
            const LocalId slot = declare(StringInterner::get().intern("__match" + std::to_string(m_try_count++) + "_value"), result, true, false);
            {
                Stmt let = make_stmt(StmtKind::Let, match->m_span);
                let.m_local = slot;
                out.push_back(std::move(let));
            }
            Stmt taken = make_stmt(StmtKind::Match, match->m_span);
            taken.m_expr = std::move(subject);
            const PreludeScope no_try_inside(*this, nullptr);
            for (const MatchArm& arm : match->m_arms) {
                MatchCase lowered = lower_match_pattern(arm, info);
                ExprPtr value = lower_expr(arm.m_value, result);
                if (result == NO_TYPE) {
                    result = value->m_type;
                    m_fn->m_locals[slot].m_type = result;
                }
                Stmt store = make_stmt(StmtKind::Expr, arm.m_span);
                store.m_expr = node(ExprKind::Assign, void_type(), arm.m_span);
                store.m_expr->m_operands.push_back(local_read(slot, arm.m_span));
                store.m_expr->m_operands.push_back(coerce(std::move(value), result, arm.m_value->m_span));
                lowered.m_body.push_back(std::move(store));
                pop_scope();
                taken.m_arms.push_back(std::move(lowered));
            }
            out.push_back(std::move(taken));
            return local_read(slot, match->m_span);
        }
        std::vector<MatchCase> arms;
        const PreludeScope no_try(*this, nullptr);   // only one arm runs: no `try` inside
        for (const MatchArm& arm : match->m_arms) {
            MatchCase lowered = lower_match_pattern(arm, info);
            ExprPtr value = lower_expr(arm.m_value, result);
            if (result == NO_TYPE) result = value->m_type;
            lowered.m_value = coerce(std::move(value), result, arm.m_value->m_span);
            pop_scope();
            arms.push_back(std::move(lowered));
        }
        ExprPtr out = node(ExprKind::Match, result, match->m_span);
        out->m_operands.push_back(std::move(subject));
        out->m_arms = std::move(arms);
        return out;
    }

    /// `match value { Enum::A(x) => {...} _ => {...} }`: each arm gets locals for the payload it names.
    Stmt lower_match(const MatchStmt* match_stmt) {
        if (needs_sequential_match(match_stmt->m_arms)) {
            Stmt block = make_stmt(StmtKind::Block, match_stmt->m_span);
            push_scope();
            (void)lower_sequential_match(match_stmt->m_subject, match_stmt->m_arms, match_stmt->m_span, false, NO_TYPE, block.m_body);
            pop_scope();
            return block;
        }
        Stmt s = make_stmt(StmtKind::Match, match_stmt->m_span);
        s.m_expr = lower_expr(match_stmt->m_subject, NO_TYPE);
        const Type& subject = ty(s.m_expr->m_type);
        const EnumInfo* found = subject.m_kind == TypeKind::Named ? m_module.find_enum(subject.m_name) : nullptr;
        if (found == nullptr) fail("a match on '" + m_module.m_types.text(s.m_expr->m_type) + "' (only non-generic enum values can be matched)", match_stmt->m_subject->m_span);
        const EnumInfo info = *found;   // a copy: lowering an arm may register more enums
        for (const MatchArm& arm : match_stmt->m_arms) {
            MatchCase lowered = lower_match_pattern(arm, info);   // opens the scope of the payload names
            lower_scoped(arm.m_body, lowered.m_body);
            pop_scope();
            s.m_arms.push_back(std::move(lowered));
        }
        return s;
    }

    Stmt lower_if(const IfStmt* if_stmt) {
        Stmt s = make_stmt(StmtKind::If, if_stmt->m_span);
        s.m_expr = as_condition(lower_expr(if_stmt->m_condition, bool_type()), if_stmt->m_condition->m_span);
        lower_scoped(if_stmt->m_then, s.m_body);
        if (const auto* chained = dynamic_cast<const IfStmt*>(if_stmt->m_else)) {
            s.m_else.push_back(lower_if(chained));
        } else if (const auto* block = dynamic_cast<const BlockStmt*>(if_stmt->m_else)) {
            lower_scoped(block, s.m_else);
        }
        return s;
    }

    void lower_expression_statement(const ExprStmt* expr_stmt, std::vector<Stmt>& out) {
        Stmt s = make_stmt(StmtKind::Expr, expr_stmt->m_span);
        s.m_expr = lower_expr(expr_stmt->m_expr, NO_TYPE);
        out.push_back(std::move(s));
    }

    // ---- expressions ---------------------------------------------------------------------------

    /// Type a literal takes: the context's (through an optional) when it fits the literal's kind, else the default.
    [[nodiscard]] TypeId literal_type(TypeId expected, TypeKind kind, TypeId fallback) const {
        if (expected == NO_TYPE) return fallback;
        const Type* type = &ty(expected);
        if (type->m_kind == TypeKind::Optional) type = &ty(type->m_inner);
        if (type->m_kind != kind) return fallback;
        return type == &ty(expected) ? expected : ty(expected).m_inner;
    }

    [[nodiscard]] ExprPtr lower_expr(const ExprNode* e, TypeId expected) {
        if (e == nullptr) fail("missing expression", SourceSpan{});
        if (const auto* literal = dynamic_cast<const IntegerLiteralExpr*>(e)) {
            if (const TypeId real = literal_type(expected, TypeKind::Float, NO_TYPE); real != NO_TYPE && !literal->m_is_char) {
                // An integer literal adapts to a floating-point context (`scale: f32 = 1`).
                ExprPtr out = node(ExprKind::FloatLit, real, e->m_span);
                out->m_float = static_cast<double>(literal->m_value);
                return out;
            }
            const bool fits_i32 = literal->m_value >= INT32_MIN && literal->m_value <= INT32_MAX;
            ExprPtr out = node(ExprKind::IntLit, literal_type(expected, TypeKind::Int, prim(literal->m_is_char ? "char" : fits_i32 ? "i32" : "i64")), e->m_span);
            out->m_int = literal->m_value;
            return out;
        }
        if (const auto* literal = dynamic_cast<const FloatLiteralExpr*>(e)) {
            ExprPtr out = node(ExprKind::FloatLit, literal_type(expected, TypeKind::Float, prim("f64")), e->m_span);
            out->m_float = literal->m_value;
            return out;
        }
        if (const auto* literal = dynamic_cast<const BooleanLiteralExpr*>(e)) {
            ExprPtr out = node(ExprKind::BoolLit, bool_type(), e->m_span);
            out->m_int = literal->m_value ? 1 : 0;
            return out;
        }
        if (const auto* literal = dynamic_cast<const StringLiteralExpr*>(e)) {
            // `u8"..."` (valid UTF-8, checked by the lexer) is a Utf8View, a plain literal a StringView or, in a `*const u8` context, a pointer.
            const bool utf8 = literal->m_value.starts_with("u8");
            TypeId text_type = named(StringInterner::get().intern(utf8 ? "Utf8View" : "StringView"));
            if (!utf8 && expected != NO_TYPE && ty(expected).m_kind == TypeKind::Pointer) {
                const Type& pointee = ty(ty(expected).m_inner);
                if (pointee.m_kind == TypeKind::Int && pointee.m_bits == 8) text_type = expected;   // a literal doubles as `*const u8`
            }
            ExprPtr out = node(ExprKind::StrLit, text_type, e->m_span);
            out->m_text = std::string(utf8 ? literal->m_value.substr(2) : literal->m_value);
            return out;
        }
        if (dynamic_cast<const NullLiteralExpr*>(e) != nullptr) {
            if (expected == NO_TYPE || ty(expected).m_kind != TypeKind::Optional) fail("'null' needs an optional type from its context", e->m_span);
            return node(ExprKind::NullLit, expected, e->m_span);
        }
        if (const auto* id = dynamic_cast<const IdentifierExpr*>(e)) return lower_identifier(id);
        if (const auto* unary = dynamic_cast<const UnaryExpr*>(e)) return lower_unary(unary, expected);
        if (const auto* binary = dynamic_cast<const BinaryExpr*>(e)) return lower_binary(binary, expected);
        if (const auto* cast = dynamic_cast<const CastExpr*>(e)) {
            ExprPtr operand = lower_expr(cast->m_operand, NO_TYPE);
            const TypeId target = lower_type(cast->m_target);
            // An enum value can be turned into its number, never the other way round (the checker rejects that).
            const Type& from_type = ty(operand->m_type);
            if (from_type.m_kind == TypeKind::Named && m_module.find_enum(from_type.m_name) != nullptr) {
                if (!m_module.find_enum(from_type.m_name)->is_plain()) fail("a cast of an enum with payloads", e->m_span);
                if (ty(target).m_kind != TypeKind::Int) fail("a cast of an enum to a non-integer type", e->m_span);
            }
            ExprPtr out = node(ExprKind::Cast, target, e->m_span);
            out->m_cast = cast->m_cast_kind;
            out->m_operands.push_back(std::move(operand));
            return out;
        }
        if (const auto* member = dynamic_cast<const MemberExpr*>(e)) return lower_member(member);
        if (const auto* index = dynamic_cast<const IndexExpr*>(e)) return lower_index(index);
        if (const auto* call = dynamic_cast<const CallExpr*>(e)) return lower_call(call, expected);
        if (const auto* literal = dynamic_cast<const StructLiteralExpr*>(e)) return lower_struct_literal(literal);
        if (const auto* match = dynamic_cast<const MatchExpr*>(e)) return lower_match_expr(match, expected);
        if (const auto* lambda = dynamic_cast<const LambdaExpr*>(e)) return lower_lambda(lambda);
        if (const auto* intrinsic = dynamic_cast<const IntrinsicCallExpr*>(e); intrinsic != nullptr && intrinsic->m_type != nullptr && name_of(intrinsic->m_name) == "declval") {
            // A made-up value of a type, for `@type_of`: a local nobody initializes, dropped with the rest of the expression.
            if (m_type_of_depth == 0) fail("'@declval<T>()' outside '@type_of(...)' (it is never evaluated)", e->m_span);
            const LocalId local = declare(INVALID_SYMBOL_ID, lower_type(intrinsic->m_type), true, false);
            ExprPtr out = node(ExprKind::Local, m_fn->m_locals[local].m_type, e->m_span);
            out->m_local = local;
            return out;
        }
        if (const auto* intrinsic = dynamic_cast<const IntrinsicCallExpr*>(e); intrinsic != nullptr && intrinsic->m_type == nullptr && name_of(intrinsic->m_name) == "try") {
            return lower_try(intrinsic);
        }
        if (const auto* intrinsic = dynamic_cast<const IntrinsicCallExpr*>(e); intrinsic != nullptr && intrinsic->m_type != nullptr && name_of(intrinsic->m_name) == "slice") {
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
        if (const auto* intrinsic = dynamic_cast<const IntrinsicCallExpr*>(e); intrinsic != nullptr && intrinsic->m_type != nullptr && name_of(intrinsic->m_name) == "needs_drop") {
            ExprPtr out = node(ExprKind::BoolLit, bool_type(), e->m_span);
            out->m_int = m_drops.kind_of(lower_type(intrinsic->m_type)) != DropKind::None ? 1 : 0;
            return out;
        }
        if (const auto* intrinsic = dynamic_cast<const IntrinsicCallExpr*>(e); intrinsic != nullptr && intrinsic->m_type == nullptr) {
            if (ExprPtr out = lower_pointer_intrinsic(intrinsic)) return out;
        }
        if (const auto* intrinsic = dynamic_cast<const IntrinsicCallExpr*>(e); intrinsic != nullptr && intrinsic->m_type != nullptr) {
            ExprPtr out = node(ExprKind::SizeOf, prim("usize"), e->m_span);
            out->m_subject = lower_type(intrinsic->m_type);
            out->m_index = name_of(intrinsic->m_name) == "align_of" ? 1 : 0;
            return out;
        }
        if (dynamic_cast<const IntrinsicCallExpr*>(e) != nullptr) fail("reflection (not evaluated yet)", e->m_span);
        if (const auto* path = dynamic_cast<const PathExpr*>(e)) {
            size_t index = 0;
            if (const EnumDeclNode* en = variant_path(path, index)) return lower_enum_value(en, index, {}, e->m_span, path, expected);
            if (const VarDeclNode* global = m_pass0->find_namespace_global({path->m_segments.begin(), path->m_segments.end()}, current_namespace())) {
                return lower_global(global, e->m_span);
            }
            fail("qualified paths other than enum variants and namespace constants (not lowerable yet)", e->m_span);
        }
        fail("unsupported expression", e->m_span);
    }

    /// `@ptr_write(p, value)`, `@ptr_read(p)` and `@drop_in_place(p)`: the operations of a container that owns elements in raw memory.
    /// A write initializes the memory without dropping what was there; a read moves the value out and leaves the memory as it was;
    /// the drop pass turns `@drop_in_place` into the destructor calls of the element (or nothing, for plain data).
    [[nodiscard]] ExprPtr lower_pointer_intrinsic(const IntrinsicCallExpr* intrinsic) {
        const std::string name = name_of(intrinsic->m_name);
        const bool write = name == "ptr_write";
        if (!write && name != "ptr_read" && name != "drop_in_place") return nullptr;
        const size_t expected = write ? 2 : 1;
        if (intrinsic->m_args.size() != expected) fail("'@" + name + "' takes " + std::to_string(expected) + " argument(s)", intrinsic->m_span);
        ExprPtr pointer = lower_expr(intrinsic->m_args[0], NO_TYPE);
        const TypeKind pointer_kind = ty(pointer->m_type).m_kind;
        if (pointer_kind != TypeKind::Pointer && pointer_kind != TypeKind::Reference) fail("'@" + name + "' needs a pointer", intrinsic->m_span);
        const TypeId element = ty(pointer->m_type).m_inner;
        if (name == "drop_in_place") {
            ExprPtr out = node(ExprKind::Call, void_type(), intrinsic->m_span);
            out->m_text = "@drop_in_place";
            out->m_operands.push_back(std::move(pointer));
            return out;
        }
        ExprPtr place = wrap_one(ExprKind::Deref, element, std::move(pointer));
        place->m_index = 1;   // raw: the value is not dropped / moved by the usual rules
        if (!write) return place;
        ExprPtr value = coerce(lower_expr(intrinsic->m_args[1], element), element, intrinsic->m_args[1]->m_span);
        ExprPtr out = node(ExprKind::Assign, void_type(), intrinsic->m_span);
        out->m_index = 1;
        out->m_operands.push_back(std::move(place));
        out->m_operands.push_back(std::move(value));
        return out;
    }

    /// A read of a module-level variable; the variable is recorded (once) for the backend.
    [[nodiscard]] ExprPtr lower_global(const VarDeclNode* global, SourceSpan span) {
        if (global->m_type == nullptr) fail("global '" + name_of(global->m_name) + "' has no declared type", span);
        const TypeId type = lower_type(global->m_type);
        ExprPtr out = node(ExprKind::Global, type, span);
        out->m_name = global_key(global);
        register_global(global, out->m_name, type);
        return out;
    }

    /// A number, bool, string or `null` as written, or a number with a sign: what a global's initial value may be.
    [[nodiscard]] static bool is_literal_text(const ExprNode* node) {
        if (dynamic_cast<const IntegerLiteralExpr*>(node) != nullptr || dynamic_cast<const FloatLiteralExpr*>(node) != nullptr ||
            dynamic_cast<const BooleanLiteralExpr*>(node) != nullptr || dynamic_cast<const StringLiteralExpr*>(node) != nullptr ||
            dynamic_cast<const NullLiteralExpr*>(node) != nullptr) {
            return true;
        }
        const auto* unary = dynamic_cast<const UnaryExpr*>(node);
        return unary != nullptr && unary->m_op == TokenKind::Minus && unary->m_operand != nullptr &&
               (dynamic_cast<const IntegerLiteralExpr*>(unary->m_operand) != nullptr || dynamic_cast<const FloatLiteralExpr*>(unary->m_operand) != nullptr);
    }

    /// Stores a compile-time value as the initial value of a global of the given type; false when the two do not fit together.
    [[nodiscard]] bool set_evaluated_value(GlobalInfo& info, const ConstValue& value, TypeId type) {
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

    /// Records the global (once) with its initial value when that is a literal.
    void register_global(const VarDeclNode* global, SymbolID key, TypeId type) {
        if (m_module.find_global(key) != nullptr) return;
        GlobalInfo info;
        info.m_name = key;
        info.m_decl = global;
        info.m_type = type;
        info.m_constant = global->m_kind != BindingKind::Mutable;
        if (global->m_initializer != nullptr && !is_literal_text(global->m_initializer)) {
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
                        info.m_int = negate ? -value->m_int : value->m_int;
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

    [[nodiscard]] ExprPtr lower_identifier(const IdentifierExpr* id) {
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

    /// The function type of a lambda: its parameter types and result.
    [[nodiscard]] TypeId function_type_of(const FunctionDeclNode* decl) {
        Type type;
        type.m_kind = TypeKind::Function;
        const SignatureScope signature(*this, decl);
        for (const ParameterDecl& param : decl->m_params) type.m_params.push_back(lower_type(param.m_type));
        type.m_inner = lower_type(decl->m_return_type);
        return intern(std::move(type));
    }

    /// A named function used as a value (`apply(double, 4)`): a function value that captures nothing.
    [[nodiscard]] ExprPtr lower_function_value(const FunctionDeclNode* declaration, SourceSpan span) {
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

    /// `(x: i32) -> i32 { ... }`: the body becomes a hidden function (lowered after the enclosing one); the value is a closure
    /// over the variables named in its capture list, which it uses by reference.
    [[nodiscard]] ExprPtr lower_lambda(const LambdaExpr* lambda) {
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

    /// A call through a function value: a variable, a field or a parameter of function type, or a lambda that was just written.
    [[nodiscard]] ExprPtr lower_value_call(const CallExpr* call, const ResolvedCall* resolved) {
        ExprPtr callee = lower_expr(call->m_callee, NO_TYPE);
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
                ExprPtr value = lower_expr(slot.m_value, params[i]);
                m_isolated = saved_isolated;
                out->m_operands.push_back(coerce(std::move(value), params[i], slot.m_value != nullptr ? slot.m_value->m_span : call->m_span));
            }
        } else {
            if (call->m_args.size() != params.size()) fail("call of a function value with the wrong number of arguments", call->m_span);
            for (size_t i = 0; i < params.size(); ++i) {
                if (call->m_args[i].m_label != INVALID_SYMBOL_ID) fail("a labelled argument in a call of a function value", call->m_args[i].m_span);
                ExprPtr value = lower_expr(call->m_args[i].m_expr, params[i]);
                out->m_operands.push_back(coerce(std::move(value), params[i], call->m_args[i].m_span));
            }
        }
        return out;
    }

    [[nodiscard]] ExprPtr lower_unary(const UnaryExpr* unary, TypeId expected) {
        switch (unary->m_op) {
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
                ExprPtr out = wrap_one(ExprKind::Unary, type, std::move(operand));
                out->m_op = TokenKind::Bang;
                out->m_span = unary->m_span;
                return out;
            }
            case TokenKind::Ampersand: {
                ExprPtr operand = lower_expr(unary->m_operand, NO_TYPE);
                const TypeId ref_type = view(TypeKind::Reference, false, operand->m_type);
                ExprPtr out = wrap_one(ExprKind::AddrOf, ref_type, std::move(operand));
                out->m_span = unary->m_span;
                return out;
            }
            case TokenKind::Star: {
                ExprPtr operand = lower_expr(unary->m_operand, NO_TYPE);
                if (ty(operand->m_type).m_kind == TypeKind::Optional) {
                    const TypeId inner = ty(operand->m_type).m_inner;
                    operand = wrap_one(ExprKind::Unwrap, inner, std::move(operand));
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
            default: fail("unsupported unary operator", unary->m_span);
        }
    }

    [[nodiscard]] ExprPtr lower_binary(const BinaryExpr* binary, TypeId expected) {
        const SourceSpan span = binary->m_span;
        if (const CallExpr* overloaded = m_checker->find_operator_call(binary)) return lower_call(overloaded, expected);   // `a op b` of a class: its `operator`
        if (binary->m_op == TokenKind::Equal) return lower_assignment(binary);
        if (is_assignment_token(binary->m_op)) return lower_compound_assignment(binary);
        if (binary->m_op == TokenKind::AmpAmp || binary->m_op == TokenKind::PipePipe) {
            ExprPtr lhs = as_condition(lower_expr(binary->m_lhs, bool_type()), binary->m_lhs->m_span);
            const PreludeScope no_try(*this, nullptr);   // the right side may not run: no `try` there
            ExprPtr rhs = as_condition(lower_expr(binary->m_rhs, bool_type()), binary->m_rhs->m_span);
            ExprPtr out = node(ExprKind::Binary, bool_type(), span);
            out->m_op = binary->m_op;
            out->m_operands.push_back(std::move(lhs));
            out->m_operands.push_back(std::move(rhs));
            return out;
        }
        const bool comparison = is_comparison(binary->m_op);
        if (!comparison && !is_arithmetic(binary->m_op)) fail("unsupported binary operator", span);
        if (is_shift(binary->m_op)) {
            // The amount may be of another integer type than the value that is shifted; the result has the value's type.
            ExprPtr value = lower_expr(binary->m_lhs, expected);
            if (ty(value->m_type).m_kind != TypeKind::Int) fail("a shift of '" + m_module.m_types.text(value->m_type) + "' (only integers can be shifted)", span);
            ExprPtr amount = lower_expr(binary->m_rhs, value->m_type);
            if (ty(amount->m_type).m_kind != TypeKind::Int) fail("a shift by '" + m_module.m_types.text(amount->m_type) + "' (the amount must be an integer)", binary->m_rhs->m_span);
            if (amount->m_type != value->m_type) {
                ExprPtr cast = node(ExprKind::Cast, value->m_type, binary->m_rhs->m_span);
                cast->m_cast = CastKind::Unchecked;
                cast->m_operands.push_back(std::move(amount));
                amount = std::move(cast);
            }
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
        ExprPtr lhs;
        ExprPtr rhs;
        if (lhs_untyped && !rhs_untyped) {
            rhs = lower_expr(binary->m_rhs, NO_TYPE);
            lhs = lower_expr(binary->m_lhs, rhs->m_type);
        } else {
            lhs = lower_expr(binary->m_lhs, lhs_untyped ? hint : NO_TYPE);
            rhs = lower_expr(binary->m_rhs, lhs->m_type);
        }
        const bool equality = binary->m_op == TokenKind::EqualEqual || binary->m_op == TokenKind::ExclaimEqual;
        unify(lhs, rhs, equality, span);
        const EnumInfo* enum_info = ty(lhs->m_type).m_kind == TypeKind::Named ? m_module.find_enum(ty(lhs->m_type).m_name) : nullptr;
        if (const EnumInfo* info = enum_info) {
            if (!equality) fail("ordering of enum values (not defined)", span);
            if (!info->is_plain()) fail("comparing values of enum '" + name_of(info->m_name) + "', whose variants carry payloads (equality is not defined for them)", span);
        }
        const TypeId type = comparison ? bool_type() : lhs->m_type;
        ExprPtr out = node(ExprKind::Binary, type, span);
        out->m_op = binary->m_op;
        out->m_operands.push_back(std::move(lhs));
        out->m_operands.push_back(std::move(rhs));
        return out;
    }

    /// A place that can be assigned to or have its address taken: a local, a global, a field, a dereference or an index.
    [[nodiscard]] ExprPtr lower_place(const ExprNode* target) {
        if (dynamic_cast<const IdentifierExpr*>(target) != nullptr || dynamic_cast<const MemberExpr*>(target) != nullptr ||
            dynamic_cast<const IndexExpr*>(target) != nullptr || dynamic_cast<const PathExpr*>(target) != nullptr) {
            return lower_expr(target, NO_TYPE);
        }
        if (const auto* unary = dynamic_cast<const UnaryExpr*>(target); unary != nullptr && unary->m_op == TokenKind::Star) {
            return lower_expr(target, NO_TYPE);
        }
        fail("assignment to something that is not a place", target->m_span);
    }

    [[nodiscard]] ExprPtr lower_assignment(const BinaryExpr* assign) {
        if (const auto* id = dynamic_cast<const IdentifierExpr*>(assign->m_lhs);
            id != nullptr && !find_local(id->m_identifier) && m_pass0->find_global_from(current_namespace(), id->m_identifier) == nullptr) {
            fail("declaration '" + name_of(id->m_identifier) + " = ...' used as a value", assign->m_span);
        }
        ExprPtr place = lower_place(assign->m_lhs);
        // The value is evaluated first (as in the checker), then the place is written.
        ExprPtr value = lower_expr(assign->m_rhs, place->m_type);
        if (value->m_type != place->m_type && !convertible(value->m_type, place->m_type)) maybe_retype(*place, value->m_type);
        value = coerce(std::move(value), place->m_type, assign->m_rhs->m_span);
        ExprPtr out = node(ExprKind::Assign, void_type(), assign->m_span);
        out->m_operands.push_back(std::move(place));
        out->m_operands.push_back(std::move(value));
        return out;
    }

    /// `a += b` of a built-in type: `a = a + b`, which reads and writes `a` as two evaluations (so `a` must have no effect).
    [[nodiscard]] ExprPtr lower_compound_assignment(const BinaryExpr* assign) {
        if (!is_pure_place(assign->m_lhs)) {
            fail("compound assignment to a place that calls a function or has another effect; write 'place = place " +
                     std::string(token_kind_to_str(compound_operator(assign->m_op))) + " value' with the place in a variable",
                 assign->m_lhs->m_span);
        }
        auto& read = m_compound_nodes.emplace_back(std::make_unique<BinaryExpr>(compound_operator(assign->m_op), assign->m_lhs, assign->m_rhs));
        read->m_span = assign->m_span;
        ExprPtr place = lower_place(assign->m_lhs);
        ExprPtr value = lower_binary(read.get(), place->m_type);
        value = coerce(std::move(value), place->m_type, assign->m_rhs->m_span);
        ExprPtr out = node(ExprKind::Assign, void_type(), assign->m_span);
        out->m_operands.push_back(std::move(place));
        out->m_operands.push_back(std::move(value));
        return out;
    }

    /// The type of a field of the class behind `cls`, written in terms of the class's own type parameters; absent_type() for a
    /// field whose `where` the instance does not meet.
    [[nodiscard]] TypeId field_type(const ClassView& cls, const ParameterDecl& field) {
        const ContextScope context(*this, cls.m_decl);
        SubstScope scope(*this, cls.m_bindings);
        std::string why;
        if (field.m_where != nullptr && !satisfies(field.m_where, why)) return absent_type();
        return lower_type(field.m_type);
    }

    /// The type of a field that an instance leaves out: an empty struct, which takes no bytes.
    [[nodiscard]] TypeId absent_type() {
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
        return named(name);
    }

    /// Fails when the field `field` of `cls` is left out of this instance: it exists only where its `where` holds.
    void require_present(const ClassView& cls, const ParameterDecl& field, SourceSpan span) {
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
        fail("field '" + name_of(field.m_name) + "' of '" + instance + "' exists only 'where " + constraint_text(field.m_where) + "': " + why, span);
    }

    /// `value.super` of a class that has a base: the base subobject, which is the first field (so it starts where the derived object does).
    [[nodiscard]] ExprPtr project_base(ExprPtr value, const ClassView& cls, SourceSpan span) {
        const ParameterDecl& field = cls.m_decl->m_fields.front();
        ExprPtr out = node(ExprKind::Field, field_type(cls, field), span);
        out->m_index = 0;
        out->m_name = field.m_name;
        out->m_operands.push_back(std::move(value));
        return out;
    }

    /// Whether the class `derived` has `base` among its bases (nearest first).
    [[nodiscard]] bool derives_from(TypeId derived, TypeId base) {
        for (std::optional<ClassView> view = lookup_class(derived); view.has_value() && view->m_decl->m_base != nullptr;) {
            const TypeId next = field_type(*view, view->m_decl->m_fields.front());
            if (next == base) return true;
            view = lookup_class(next);
        }
        return false;
    }

    /// `value` (a class value) viewed as the class `owner`: its base subobject, however many levels up.
    [[nodiscard]] ExprPtr upcast_to(ExprPtr value, const ClassDeclNode* owner, SourceSpan span) {
        while (true) {
            const std::optional<ClassView> view = lookup_class(value->m_type);
            if (!view.has_value() || view->m_decl == owner || view->m_decl->m_base == nullptr) return value;
            value = project_base(std::move(value), *view, span);
        }
    }

    [[nodiscard]] ExprPtr lower_member(const MemberExpr* member) {
        ExprPtr object = to_value(lower_expr(member->m_object, NO_TYPE));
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

    [[nodiscard]] ExprPtr lower_index(const IndexExpr* index) {
        if (const CallExpr* overloaded = m_checker->find_operator_call(index)) {
            // `a[i]` of a class is `*a.operator[](i)`: the operator returns a reference, which is the place.
            ExprPtr reference = lower_call(overloaded);
            const Type& reference_type = ty(reference->m_type);
            if (reference_type.m_kind != TypeKind::Reference && reference_type.m_kind != TypeKind::Pointer) {
                fail("'operator[]' of '" + m_module.m_types.text(reference->m_type) + "' must return a reference (&T)", index->m_span);
            }
            const TypeId element = reference_type.m_inner;
            return wrap_one(ExprKind::Deref, element, std::move(reference));
        }
        ExprPtr base = lower_expr(index->m_base, NO_TYPE);
        if (ty(base->m_type).m_kind == TypeKind::Optional) {
            const TypeId inner = ty(base->m_type).m_inner;
            base = wrap_one(ExprKind::Unwrap, inner, std::move(base));
        }
        const TypeKind base_kind = ty(base->m_type).m_kind;
        if (base_kind != TypeKind::Pointer && base_kind != TypeKind::Reference) {
            fail("indexing a value of type '" + m_module.m_types.text(base->m_type) + "' (only pointers and references can be indexed)", index->m_span);
        }
        const TypeId element = ty(base->m_type).m_inner;   // copied: interning below may move the type table
        ExprPtr position = lower_expr(index->m_index, prim("usize"));
        if (ty(position->m_type).m_kind != TypeKind::Int) fail("an index must be an integer", index->m_index->m_span);
        ExprPtr out = node(ExprKind::Index, element, index->m_span);
        out->m_operands.push_back(std::move(base));
        out->m_operands.push_back(std::move(position));
        return out;
    }

    /// The function `name` of a type argument: a method of its class, or a function of an `impl Interface for i32` block of a scalar (in any
    /// module the program reaches). Null when the type has none.
    [[nodiscard]] const FunctionDeclNode* bound_function(TypeId type, SymbolID name) {
        if (const std::optional<ClassView> holder = lookup_class(type); holder.has_value()) {
            const ContextScope context(*this, holder->m_decl);
            return m_pass0->find_method(holder->m_decl->m_name, name);
        }
        if (ty(type).m_kind == TypeKind::Named && m_module.find_enum(ty(type).m_name) != nullptr) {
            for (const ModuleContext& context : m_contexts) {   // `impl From<E> for MyEnum { static fn from(...) }`
                if (const FunctionDeclNode* method = context.m_pass0->find_method(ty(type).m_name, name)) return method;
            }
        }
        if (const TypeKind kind = ty(type).m_kind; kind != TypeKind::Named && kind != TypeKind::Optional) {
            const SymbolID scalar = impl_owner_name(type);
            for (const ModuleContext& context : m_contexts) {
                if (const FunctionDeclNode* method = context.m_pass0->find_method(scalar, name)) return method;
            }
        }
        return nullptr;
    }

    /// Binds the arguments of `object.method(...)` where the checker could not: the type of `object` is a type parameter of the generic
    /// being instantiated, so its class (and with it the method) is only known now. Same rules as the checker's binding of a call.
    [[nodiscard]] const ResolvedCall* bind_late(const CallExpr* call, const FunctionDeclNode* method, const ExprNode* receiver) {
        const auto& params = method->m_params;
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

    [[nodiscard]] ExprPtr lower_call(const CallExpr* call, TypeId expected = NO_TYPE) {
        if (const auto* path = dynamic_cast<const PathExpr*>(call->m_callee)) {
            size_t index = 0;
            if (const EnumDeclNode* en = variant_path(path, index)) return lower_enum_value(en, index, call->m_args, call->m_span, path, expected);
        }
        const ResolvedCall* resolved = m_checker->find_resolved_call(call);
        ExprPtr early_receiver;
        if (resolved == nullptr) {
            // `A::default()` where `A` is a type parameter here: a function of the type argument without a receiver.
            if (const auto* path = dynamic_cast<const PathExpr*>(call->m_callee); path != nullptr && path->m_segments.size() == 2 && path->m_generic_args.empty()) {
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
            if (const auto* member = dynamic_cast<const MemberExpr*>(call->m_callee); member != nullptr &&
                (!m_subst.empty() || dynamic_cast<const IdentifierExpr*>(member->m_object) != nullptr || dynamic_cast<const CallExpr*>(member->m_object) != nullptr ||
                 dynamic_cast<const IndexExpr*>(member->m_object) != nullptr)) {
                /* also a variable, a call or an index whose type the checker could not name (`s` bound by `var s = it.next()`, `e.key().len()`, `map[k].len()`) */
                ExprPtr object = lower_expr(member->m_object, NO_TYPE);
                const FunctionDeclNode* method = bound_function(value_type(object->m_type), member->m_member);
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
        const FunctionDeclNode* declaration = resolved->m_callee;
        const ReceiverKind kind = declaration->m_receiver.m_kind;

        // The receiver is lowered first: its type also tells which instance of a generic owner is meant.
        ExprPtr receiver;
        if (resolved->m_receiver != nullptr) {
            if (kind == ReceiverKind::None) fail("method call of '" + resolved->m_display + "', which has no receiver", call->m_span);
            receiver = early_receiver != nullptr ? std::move(early_receiver) : lower_expr(resolved->m_receiver, NO_TYPE);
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
        const bool generic_fn = !declaration->m_type_params.empty();

        // Generic callees are instantiated from their definition (its spelling of the type parameters is the one its body uses).
        const FunctionDeclNode* callee = declaration;
        if (generic_owner || generic_fn) {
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
            const auto* path = dynamic_cast<const PathExpr*>(call->m_callee);
            if (receiver_class.has_value() && receiver_class->m_decl == owner && receiver_class->m_args.size() == owner_params.size()) {
                for (const auto& [name, arg] : std::views::zip(owner_params, receiver_class->m_args)) bindings[name] = arg;
            } else if (path != nullptr && !path->m_generic_args.empty()) {
                const std::vector<TypeId> written = lower_type_arguments(owner, owner->m_type_params, path->m_generic_args, name_of(owner->m_name), call->m_span);
                for (const auto& [name, arg] : std::views::zip(owner_params, written)) bindings[name] = arg;
            }
        } else if (generic_fn) {
            // `zero<i32>()`: the type arguments of the function itself, written at the call
            if (const auto* path = dynamic_cast<const PathExpr*>(call->m_callee); path != nullptr && path->m_segments.size() == 1 && !path->m_generic_args.empty()) {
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
        for (const GenericParam& param : callee->m_type_params) generics.insert(param.m_name);

        // Arguments: typed ones first (they bind the type arguments), then literals and defaults (which adapt to them).
        const size_t count = resolved->m_slots.size();
        std::vector<ExprPtr> values(count);
        for (int pass = 0; pass < 2; ++pass) {
            for (size_t i = 0; i < count; ++i) {
                const ResolvedArgument& slot = resolved->m_slots[i];
                if ((slot.m_is_default || is_untyped(slot.m_value)) != (pass == 1)) continue;
                const TypeNode* param_node = callee->m_params[i].m_type;
                const bool unbound = mentions_unbound(param_node, generics, bindings);
                TypeId expected = NO_TYPE;
                if (!unbound) {
                    const ContextScope context(*this, callee);   // the callee's spelling of its types, in the callee's module
                    SubstScope scope(*this, bindings);
                    const SignatureScope signature(*this, callee);
                    expected = lower_type(param_node);
                }
                const bool saved_isolated = m_isolated;
                m_isolated = slot.m_is_default;   // a default is written in the callee's world: no locals of the caller
                if (slot.m_is_default) {
                    SubstScope scope(*this, bindings);
                    values[i] = lower_expr(slot.m_value, expected);
                } else {
                    values[i] = lower_expr(slot.m_value, expected);
                }
                m_isolated = saved_isolated;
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
        for (const SymbolID name : generics) {
            if (!bindings.contains(name)) fail("cannot infer the type argument '" + name_of(name) + "' of '" + resolved->m_display + "'", call->m_span);
        }
        if (generic_fn) {
            std::vector<TypeId> arguments;
            for (const GenericParam& param : callee->m_type_params) arguments.push_back(bindings.at(param.m_name));
            const ContextScope context(*this, callee);
            require_bounds(callee->m_type_params, arguments, "'" + resolved->m_display + "'", call->m_span);
        }
        // `where ...` on the declaration (in the class body, with the class's names) or on the definition (with its own)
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
                fail("'" + resolved->m_display + "' can only be called 'where " + constraint_text(written->m_where) + "': " + why, call->m_span);
            }
        }

        // The signature under the type arguments.
        TypeId return_type = NO_TYPE;
        std::vector<TypeId> param_types(count, NO_TYPE);
        {
            const ContextScope context(*this, callee);   /* the signature is spelled in the callee's module (`impl Hashable for Point` in the program's) */
            SubstScope scope(*this, bindings);
            const SignatureScope signature(*this, callee);
            return_type = lower_type(callee->m_return_type);
            if (callee->m_return_type != nullptr && callee->m_return_type->m_is_auto && m_checker->deduced_call_is_mutable(call)) {
                // `&auto T` of a method called on a mutable object is `&T` (the method itself is compiled with `&const T`)
                return_type = view(TypeKind::Reference, false, ty(return_type).m_inner);
            }
            for (size_t i = 0; i < count; ++i) param_types[i] = lower_type(callee->m_params[i].m_type);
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
                display = name_of(callee->m_owner) + "::";   // `impl Hashable for u32 { fn hashInto<H>... }`: each owner has its own instances
            } else if (callee->m_namespace != INVALID_SYMBOL_ID) {
                display = name_of(callee->m_namespace) + "::";
            }
            display += name_of(callee->m_name);
            if (generic_fn) {
                display += "<";
                display += join(callee->m_type_params, ", ", [&](const GenericParam& param) { return m_module.m_types.text(bindings.at(param.m_name)); });
                display += ">";
            }
            request_instance(callee, owner, bindings, self_type, display, call->m_span);
        }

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
            out->m_operands.push_back(coerce(std::move(values[i]), param_types[i], span));
        }
        return out;
    }

    [[nodiscard]] ExprPtr lower_struct_literal(const StructLiteralExpr* literal) {
        const TypeId type = lower_type(literal->m_type);
        const ClassView cls = class_view(type, literal->m_span);
        ExprPtr out = node(ExprKind::StructLit, type, literal->m_span);
        for (const ParameterDecl& field : cls.m_decl->m_fields) {
            const TypeId declared = field_type(cls, field);
            const FieldInit* init = nullptr;
            for (const FieldInit& candidate : literal->m_fields) {
                if (candidate.m_name == field.m_name) init = &candidate;
            }
            if (field.m_where != nullptr && declared == absent_type()) {
                if (init != nullptr) require_present(cls, field, init->m_span);   // fails: the instance has no such field
                out->m_operands.push_back(node(ExprKind::StructLit, declared, literal->m_span));
                continue;
            }
            if (init != nullptr) {
                out->m_operands.push_back(coerce(lower_expr(init->m_value, declared), declared, init->m_span));
            } else if (ty(declared).m_kind == TypeKind::Optional) {
                out->m_operands.push_back(node(ExprKind::NullLit, declared, literal->m_span));   // an omitted optional field starts as null
            } else {
                fail("missing initializer for field '" + name_of(field.m_name) + "'", literal->m_span);
            }
        }
        return out;
    }
};

} // namespace

Module lower_module(const TypeCheckerPass2& checker, const SymbolTablePass0& pass0, std::span<const ModuleContext> imported) {
    Module module;
    Lowerer(checker, pass0, imported, module).run();
    return module;
}

} // namespace fool::hir
