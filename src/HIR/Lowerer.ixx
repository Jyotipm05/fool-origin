//
// AST -> HIR lowering (split out of Lower.cpp).
//

/**
 * @file Lowerer.ixx
 * @brief Partition fool.hir:lowerer: the `Lowerer` (AST -> HIR) with its members declared, and the helpers its files share.
 *        Nothing here is exported: the module's users call `lower_module`. The member functions are defined by area in
 *        Lower.cpp (entry, drop host), LowerTypes.cpp, LowerGenerics.cpp, LowerFunctions.cpp, LowerStatements.cpp and
 *        LowerExpressions.cpp.
 */

module;

#include <cstdint>
#include <deque>
#include <map>
#include <set>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

export module fool.hir:lowerer;

import fool.common;
import fool.lexer;
import fool.ast;
import fool.sema;
import :core;

namespace fool::hir::lower_detail {

/// Runs `m_undo` when the scope ends, also when an exception (a NotLowerable) leaves it: the undo of a temporary change.
template <class F>
struct OnExit {
    F m_undo;
    ~OnExit() { m_undo(); }
};

struct NotLowerable {
    std::string m_reason;
    SourceSpan m_span;
    std::string_view m_code;   ///< its entry in docs/errors.md (`L0067`)
};

[[noreturn]] void fail(std::string_view code, std::string reason, SourceSpan span) { throw NotLowerable{std::move(reason), span, code}; }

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
    if (fast_cast<const IdentifierExpr*>(node) != nullptr || fast_cast<const IntegerLiteralExpr*>(node) != nullptr ||
        fast_cast<const PathExpr*>(node) != nullptr) {
        return true;
    }
    if (const auto* member = fast_cast<const MemberExpr*>(node)) return is_pure_place(member->m_object);
    if (const auto* unary = fast_cast<const UnaryExpr*>(node)) return unary->m_op == TokenKind::Star && is_pure_place(unary->m_operand);
    if (const auto* index = fast_cast<const IndexExpr*>(node)) return is_pure_place(index->m_base) && is_pure_place(index->m_index);
    if (const auto* binary = fast_cast<const BinaryExpr*>(node)) {
        return is_arithmetic(binary->m_op) && is_pure_place(binary->m_lhs) && is_pure_place(binary->m_rhs);
    }
    if (const auto* cast = fast_cast<const CastExpr*>(node)) return is_pure_place(cast->m_operand);
    return false;
}

/// A literal (or arithmetic on literals, or `null`) whose type comes from the other operand or the context.
bool is_untyped(const ExprNode* node) {
    if (fast_cast<const IntegerLiteralExpr*>(node) != nullptr || fast_cast<const FloatLiteralExpr*>(node) != nullptr ||
        fast_cast<const NullLiteralExpr*>(node) != nullptr) {
        return true;
    }
    if (const auto* braces = fast_cast<const StructLiteralExpr*>(node); braces != nullptr && braces->m_type == nullptr) return true;   // `{ ... }` of the place's type
    if (const auto* unary = fast_cast<const UnaryExpr*>(node)) {
        // `&4` (for a `&const T` parameter) adapts as `4` does
        return (unary->m_op == TokenKind::Minus || unary->m_op == TokenKind::Tilde || unary->m_op == TokenKind::Ampersand) && is_untyped(unary->m_operand);
    }
    if (const auto* binary = fast_cast<const BinaryExpr*>(node)) {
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
    // The body of `for (x in view)` made a function for `view.forEachWhile(...)` (Lowerer::lower_push_for); m_lambda is null.
    const ForStmt* m_loop{nullptr};
    SymbolID m_element_name{INVALID_SYMBOL_ID};  ///< the value pushed in (`__n`), which the loop's `var x = __n;` reads
    TypeId m_element{NO_TYPE};
    SymbolID m_flag_name{INVALID_SYMBOL_ID};     ///< the enclosing function's flag that a `return` in the body sets (INVALID: none)
    SymbolID m_result_name{INVALID_SYMBOL_ID};   ///< the optional the value of such a `return` goes to (INVALID: none)
};

/// What the place a lambda is written gives its inferred types (`(x) => x + 1`): the type expected there, or, for the parameter of a
/// generic call whose type is only partly bound so far (`map<U>(f: fn(T) -> U)`), the known parts (NO_TYPE: not known). Set just
/// before the lambda is lowered, and taken by lower_lambda (Lowerer::m_lambda_target).
struct LambdaTarget {
    const LambdaExpr* m_lambda{nullptr};
    TypeId m_expected{NO_TYPE};
    std::vector<TypeId> m_params;
    TypeId m_result{NO_TYPE};
};

/// The loop body being lowered as the function of a `forEachWhile` (see PendingLambda::m_loop): its `break` returns false, its
/// `continue` returns true, and its `return` sets the enclosing function's flag (and result) and returns false.
struct PushLoop {
    const Function* m_fn{nullptr};   ///< the body's function: lambdas lowered inside it have their own break and return
    LocalId m_flag{NO_LOCAL};
    LocalId m_result{NO_LOCAL};
    int m_depth{0};                  ///< loops entered inside the body: their `break` and `continue` are their own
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
    std::unordered_set<LocalId> m_settled;           ///< compiler-made locals that are written once, before anything reads them
    std::unordered_set<LocalId> m_defaulted;         ///< locals of the current attempt whose type came from an untyped literal
    std::unordered_map<LocalId, LocalId> m_counters; ///< `i` of `for (i in 0..9)` -> the counter it copies: a use of `i` as another integer type retypes that
    std::vector<std::unique_ptr<BinaryExpr>> m_compound_nodes;   ///< `a += b` read as `a = a + b`: the `a + b` the lowering builds
    Bindings m_subst;                                ///< type arguments of the function being lowered
    std::vector<Instantiation> m_queue;              ///< instantiations requested so far; lowered after the non-generic functions
    std::vector<ModuleContext> m_contexts;           ///< this module and the imported ones
    std::vector<Stmt>* m_prelude{nullptr};           ///< where `try` puts the statements it needs before the statement being lowered (null: `try` is not allowed here)
    size_t m_try_count{0};                           ///< `try`s met in the function being lowered (their temporaries are numbered)
    std::vector<std::unique_ptr<ExprNode>> m_synthetic;   ///< nodes the lowering builds itself (the call of `From::from` in a `try`)
    struct ForcedCall {
        TypeId m_type{NO_TYPE};                         ///< the type the constructor builds
        const FunctionDeclNode* m_ctor{nullptr};
    };
    std::unordered_map<const CallExpr*, ForcedCall> m_call_owner;   ///< constructor calls the lowering made (conversions, typeless lists)
    std::unordered_map<const ExprNode*, ExprPtr> m_prelowered;      ///< values lowered before the call that takes them was made
    std::deque<ResolvedCall> m_late_calls;           ///< method calls bound while lowering an instance (their receiver's class was a type parameter)
    std::vector<PendingLambda> m_pending;            ///< lambdas met in the function being lowered; their bodies are lowered when it is done
    size_t m_lambda_count{0};                        ///< lambdas met so far in the function being lowered (they are numbered)
    LambdaTarget m_lambda_target;                    ///< the inferred types for the lambda about to be lowered (see LambdaTarget)
    std::optional<PushLoop> m_push;                  ///< lowering the body of a `for` over a view, as a function (lower_push_for)
    /// Counts a loop entered inside a pushed loop body, whose `break` and `continue` are then its own.
    struct LoopDepth {
        Lowerer& m_lowerer;
        bool m_counted;
        explicit LoopDepth(Lowerer& lowerer)
            : m_lowerer(lowerer), m_counted(lowerer.m_push.has_value() && lowerer.m_push->m_fn == lowerer.m_fn) { if (m_counted) ++m_lowerer.m_push->m_depth; }
        ~LoopDepth() { if (m_counted && m_lowerer.m_push) --m_lowerer.m_push->m_depth; }
        LoopDepth(const LoopDepth&) = delete;
        LoopDepth& operator=(const LoopDepth&) = delete;
    };
    /// Whether a `break` / `continue` / `return` here belongs to a pushed loop body (not to a loop or lambda inside it).
    [[nodiscard]] bool in_push_body(bool loop_exit) const {
        return m_push.has_value() && m_push->m_fn == m_fn && (!loop_exit || m_push->m_depth == 0);
    }
    std::unordered_map<const FunctionDeclNode*, const ClassDeclNode*> m_method_owner;   ///< methods declared inside a class body -> that class
    std::unordered_set<SymbolID> m_registering;      ///< enums whose payload types are being lowered right now
    std::unordered_map<TypeId, const FunctionDeclNode*> m_frames;   ///< the async fn of each frame type made so far
    size_t m_await_count{0};                         ///< numbers the hidden locals that hold awaited futures
    std::unordered_set<SymbolID> m_registering_classes;   ///< classes whose field types are being lowered right now
    const FunctionDeclNode* m_signature{nullptr};    ///< the function whose parameter or result types are being lowered: `@type_of` sees its parameters
    TypeId m_signature_self{NO_TYPE};                ///< the receiver's type for m_signature (an instance's owner), else found from the declaration
    int m_type_of_depth{0};                          ///< `@type_of` inside `@type_of`: a type that names itself is cut off
    std::map<std::pair<const RulesetDeclNode*, std::vector<TypeId>>, std::string> m_ruleset_results;   ///< "" = met, else why not
    std::set<std::pair<const RulesetDeclNode*, std::vector<TypeId>>> m_ruleset_checking;              ///< being checked (a ruleset that uses itself)
    /// The pack of the function instance being lowered: `args: Ts...` holding m_size values, the locals `args#0`, `args#1`, ... of
    /// the types bound to `Ts#0`, `Ts#1`, ...
    struct PackInfo {
        SymbolID m_values{INVALID_SYMBOL_ID};
        SymbolID m_types{INVALID_SYMBOL_ID};
        size_t m_size{0};
    };
    std::optional<PackInfo> m_pack;
    std::map<std::tuple<const TypeNode*, SymbolID, size_t>, std::unique_ptr<TypeNode>> m_pack_types;   ///< a pack's type with `Ts` replaced by `Ts#i`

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
    void run();

    // 4. DropHost
    [[nodiscard]] const ClassInfo* class_of(TypeId type) override;

    [[nodiscard]] ExprPtr destructor_call(TypeId class_type, ExprPtr address, SourceSpan span) override;

private:
    /// Records which module declares each function, class and method, and which class declares each method in its body.
    void index_declarations(const ModuleContext& context);

    // ---- namespaces ----------------------------------------------------------------------------

    /// The namespace of the function being lowered (an instance uses its template's).
    [[nodiscard]] SymbolID current_namespace() const;

    /// `name` for a top-level function, `ns::name` for one declared in a namespace.
    [[nodiscard]] static std::string namespaced(SymbolID ns, SymbolID name);

    /// The name a global is known by in the program: namespace-qualified.
    [[nodiscard]] static SymbolID global_key(const VarDeclNode* var);

    // ---- types ---------------------------------------------------------------------------------

    [[nodiscard]] TypeId intern(Type type) { return m_module.m_types.intern(std::move(type)); }
    [[nodiscard]] const Type& ty(TypeId id) const { return m_module.m_types.get(id); }

    [[nodiscard]] TypeId simple(TypeKind kind);

    /// The Named type `name` declared in `module` (the declaration's m_module; INVALID when it has none).
    [[nodiscard]] TypeId named(SymbolID name, SymbolID module);
    /// The Named type of the class or enum `name` as this context finds it (`owner`, when given, is that class).
    [[nodiscard]] TypeId named_in_scope(SymbolID name, const ClassDeclNode* owner = nullptr);

    [[nodiscard]] TypeId view(TypeKind kind, bool is_const, TypeId inner);

    [[nodiscard]] TypeId optional_of(TypeId inner);

    [[nodiscard]] std::optional<TypeId> primitive(std::string_view name);

    [[nodiscard]] TypeId prim(std::string_view name) { return *primitive(name); }
    [[nodiscard]] TypeId unit_type();                                  ///< `()`, the empty tuple
    [[nodiscard]] TypeId frame_type(const std::string& name, TypeId output, const FunctionDeclNode* decl);
    [[nodiscard]] TypeId poll_type(TypeId output, SourceSpan span);   ///< `Poll<output>` (`Poll<()>` for void)
    ExprPtr lower_await(const UnaryExpr* unary);
    ExprPtr lower_static_function_value(const PathExpr* path);   ///< `Holder<T>::run` as a value; null when the path is not one
    [[nodiscard]] TypeId bool_type() { return simple(TypeKind::Bool); }
    [[nodiscard]] TypeId void_type() { return simple(TypeKind::Void); }

    [[nodiscard]] TypeId lower_type(const TypeNode* node);

    // ---- computed types ------------------------------------------------------------------------

    /// The receiver type of m_signature when no instance gave one: the class or scalar the method belongs to.
    [[nodiscard]] TypeId signature_receiver_type(const FunctionDeclNode* decl);

    /// Is the value of `e` a place (a variable, a field, an element, a dereference)? Its constness, if so.
    [[nodiscard]] std::optional<bool> place_is_const(const Expr& e) const;

    /// The value of an integer or `bool` expression made of literals, constant globals and operators; nothing otherwise.
    [[nodiscard]] std::optional<int64_t> fold_constant(const Expr& e) const;

    /// `@type_of(expr)` / `@ref_type_of(expr)`: lowers the expression only for its type, then throws it away. In a body it sees the
    /// locals in scope; in a signature (m_signature) it sees the receiver and the parameters.
    [[nodiscard]] TypeId lower_type_of(const TypeNode* node);

    /// `@remove_ref<T>`, `@remove_const<T>`, `@pointee<T>`, `@result_of<F, A...>` and `@if_type<(cond), A, B>`.
    [[nodiscard]] TypeId lower_type_function(const TypeNode* node);

    // ---- enums ---------------------------------------------------------------------------------

    /// `Maybe<i32>`: the instance's name, built the same way for classes and enums.
    [[nodiscard]] SymbolID instance_name(SymbolID base, const std::vector<TypeId>& args);

    /// The Named type of an enum (of the instance `Maybe<i32>` for a generic one); the first use records it, with the
    /// types of every variant's payload.
    [[nodiscard]] TypeId enum_type(const EnumDeclNode* en, SourceSpan span, const std::vector<TypeId>& args = {});

    /// `Enum::Variant` when the path names one (and is not a function of the enum).
    [[nodiscard]] const EnumDeclNode* variant_path(const PathExpr* path, size_t& index) const;

    /// `Mode::Read` or `Shape::Circle(2.0)`: the payload arguments are converted to the variant's payload types. For a
    /// generic enum the type arguments come from `Maybe<i32>::Some(..)`, else from the type the context expects, else from
    /// the payload values themselves (`Maybe::Some(5)` is a `Maybe<i32>`).
    [[nodiscard]] ExprPtr lower_enum_value(const EnumDeclNode* en, size_t index, const std::vector<CallArg>& args, SourceSpan span, const PathExpr* path = nullptr, TypeId expected = NO_TYPE);

    // ---- generics ------------------------------------------------------------------------------

    /// The type arguments of `Name<...>`: the ones written, then the defaults of the parameters left out (`A: Allocator = Global`), which are
    /// spelled in the declaration's module and may name the parameters before them.
    [[nodiscard]] std::vector<TypeId> lower_type_arguments(const DeclNode* owner, const std::vector<GenericParam>& params, const std::vector<GenericArg>& written, const std::string& text, SourceSpan span);

    /// Does the type list the interface in its header (or a base class of it)? `args` are the arguments of a generic interface; none
    /// given accepts any. A scalar satisfies the interfaces whose operators the language gives it.
    [[nodiscard]] bool implements(TypeId type, const InterfaceDeclNode* interface, const std::vector<TypeId>& args);

    /// `IsInteger<T>` and the other rulesets the compiler knows by itself, but `Implements` (its second argument is not a type):
    /// nullopt for any other name.
    [[nodiscard]] std::optional<bool> builtin_ruleset(std::string_view name, const std::vector<TypeId>& types) const;

    /// What to write so that the type implements the interface, for the end of a message.
    [[nodiscard]] std::string interface_advice(TypeId type, const std::string& interface) const;

    /// `(this &const self, u64) -> bool`: a signature with its types lowered (the last one is the result).
    [[nodiscard]] std::string signature_text(const FunctionDeclNode* fn, const std::vector<TypeId>& types);

    /// Whether the type a ruleset's function is about has it, with the same receiver, parameters and result (its own or inherited).
    bool has_function(const RulesetDeclNode* ruleset, const FunctionDeclNode* wanted, std::string& reason);

    /// `K: Hashable` asks `args[k]` to implement the interface; a bound that names no interface (a constant's type) is not this check's.
    void require_bounds(const std::vector<GenericParam>& params, const std::vector<TypeId>& args, const std::string& what, SourceSpan span);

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
        {
            const OnExit undo{restore};   // also when lowering fails
            push_scope();
            for (const auto& [name, type] : values) declare(name, type, true, true);
            body();
        }
    }

    /// The written spelling of a condition, for messages.
    [[nodiscard]] static std::string constraint_text(const ConstraintNode* c);

    /// Whether `types` meet the ruleset or the interface `name` (an interface: the first type has an `impl` of it).
    bool satisfies_named(SymbolID name, const std::vector<TypeId>& types, std::string& why, SourceSpan span);

    /// Whether the condition holds for the type arguments in force (m_subst); `why` says what failed. `Cond<Ts>...` holds for each type of the pack.
    bool satisfies(const ConstraintNode* c, std::string& why);
    bool satisfies_one(const ConstraintNode* c, std::string& why);

    /// Whether `args` meet `ruleset`: every requirement of it, checked with its type parameters bound to them. Remembered per arguments.
    bool satisfies_ruleset(const RulesetDeclNode* ruleset, const std::vector<TypeId>& args, std::string& why);

    /// The requirements of a ruleset in order; `reason` is left empty when all hold.
    void check_ruleset_requirements(const RulesetDeclNode* ruleset, std::string& reason);

    /// `Box<i32>`: records the instance (once) and returns its type.
    [[nodiscard]] TypeId instance_of(const ClassDeclNode* cls, const std::vector<TypeId>& args);

    /// Records the class (once) with the resolved type of every field. A field type that cannot be lowered does not make
    /// the class unusable for the code that only passes it around: the reason is kept in ClassInfo::m_problem for the backend.
    void register_class(const ClassDeclNode* cls, SymbolID name, const std::vector<TypeId>& args);

    [[nodiscard]] std::optional<ClassView> lookup_class(TypeId value_type) const;

    [[nodiscard]] ClassView class_view(TypeId value_type, SourceSpan span) const;

    /// The type a value of `id` finally refers to: optionals and views stripped.
    [[nodiscard]] TypeId value_type(TypeId id) const;

    /// True when `node` names a generic parameter that has no binding yet.
    [[nodiscard]] static bool mentions_unbound(const TypeNode* node, const std::unordered_set<SymbolID>& generics, const Bindings& bindings);

    /// Binds generic parameters by matching a parameter's written type against the type of its argument.
    void infer(const TypeNode* pattern, TypeId actual, Bindings& bound, const std::unordered_set<SymbolID>& generics) const;
    /// `fn run<T, F: Future<T>>(f: F)`: a parameter still unbound is read from the bound of one that is (`F` = a class `: Future<i32>`,
    /// or an async fn's frame, gives `T` = `i32`).
    void infer_from_bounds(const std::vector<GenericParam>& params, Bindings& bound, const std::unordered_set<SymbolID>& generics);
    /// `fn sort<C, T>(c: &C) requires Contiguous<C, T>`: `T` from what `C`'s own `asSpan()` gives (the ruleset's functions, matched
    /// against the bound type's).
    void infer_from_condition(const ConstraintNode* where, Bindings& bound, const std::unordered_set<SymbolID>& generics);
    /// The result of `subject`'s method `name` (no arguments of its own), as written for that type; an array's built-in
    /// `len`, `data` and `asSpan` too. NO_TYPE when it has none.
    [[nodiscard]] TypeId member_result(TypeId subject, SymbolID name);
    /// An array's built-in `len`, `data`, `asSpan`, `iter`, `constIter` on the lowered array (or a view of one).
    ExprPtr array_builtin(ExprPtr object, const std::string& method, bool constant, const CallExpr* call);

    /// The class a method belongs to: the one written in `fn Owner::name`, else the one whose body declares it.
    [[nodiscard]] const ClassDeclNode* owner_of(const FunctionDeclNode* fn) const;

    /// A call binds to a declaration (a class-body `fn get(...);` or an interface entry); instantiating needs the body.
    [[nodiscard]] const FunctionDeclNode* find_definition(const FunctionDeclNode* declaration) const;

    void request_instance(const FunctionDeclNode* decl, const ClassDeclNode* owner, Bindings bindings, TypeId self, std::string name, SourceSpan span);

    // ---- packs ---------------------------------------------------------------------------------

    /// `Ts#2`: the name the third type (or value) of the pack `Ts` goes by in an instance.
    [[nodiscard]] static SymbolID pack_element(SymbolID pack, size_t index);
    /// `pack` of `Ts#2`, and 2; nullopt for a name that is not an element of a pack.
    [[nodiscard]] static std::optional<std::pair<std::string, size_t>> pack_element_of(SymbolID name);
    /// The type parameter `Ts...` of a function, or null.
    [[nodiscard]] static const GenericParam* type_pack_of(const FunctionDeclNode* fn);
    /// `type` with the type pack `pack` replaced by its element `index` (`&const Ts` -> `&const Ts#1`); kept for the whole lowering.
    [[nodiscard]] const TypeNode* pack_element_type(const TypeNode* type, SymbolID pack, size_t index);
    /// How many types the pack `pack` holds in the type arguments in force (`Ts#0`, `Ts#1`, ... are bound).
    [[nodiscard]] size_t pack_size(SymbolID pack) const;
    /// `args[i]` / `Ts[i]`: i, which this instance's pack of `size` values must hold (L0101); `written` is the pack's name in messages
    [[nodiscard]] size_t pack_index(const ExprNode* index, std::string_view written, size_t size);
    /// The type parameters of `fn` with its pack written out as `count` parameters `Ts#0`, `Ts#1`, ..., each with the pack's bound.
    [[nodiscard]] static std::vector<GenericParam> expanded_type_params(const FunctionDeclNode* fn, size_t count);
    /// `'T'`, or `the pack 'Ts' (its value 2)` for an element of a pack: for messages.
    [[nodiscard]] static std::string param_role(SymbolID name);
    /// The arguments of a call bound to the parameters of `callee`, with `args...` written out as this instance's pack values: by
    /// position and label, the values after the fixed parameters going to the callee's pack.
    [[nodiscard]] const ResolvedCall* bind_expanded(const CallExpr* call, const FunctionDeclNode* callee, const ExprNode* receiver, const std::string& display);

    // ---- locals --------------------------------------------------------------------------------

    void push_scope() { m_scopes.emplace_back(); }
    void pop_scope() { m_scopes.pop_back(); }

    LocalId declare(SymbolID name, TypeId type, bool is_mutable, bool is_param);

    [[nodiscard]] std::optional<LocalId> find_local(SymbolID name) const;

    // ---- node construction ---------------------------------------------------------------------

    [[nodiscard]] static ExprPtr node(ExprKind kind, TypeId type, SourceSpan span);

    [[nodiscard]] static ExprPtr wrap_one(ExprKind kind, TypeId type, ExprPtr operand);

    // ---- conversions ---------------------------------------------------------------------------

    /// True when `coerce` can turn a value of type `from` into `to` (the conversions the checker allows implicitly).
    [[nodiscard]] bool convertible(TypeId from, TypeId to) const;

    /// If `value` is a literal-initialized local that is being used as another numeric type, ask for a second attempt.
    void maybe_retype(const Expr& value, TypeId target) const;

    [[nodiscard]] ExprPtr coerce(ExprPtr value, TypeId to, SourceSpan span);

    /// A condition: `bool`, or an optional (true when it holds a value).
    [[nodiscard]] ExprPtr as_condition(ExprPtr value, SourceSpan span);

    /// Strips optionals (proved non-null by the checker) and views until a value is left, for member access.
    [[nodiscard]] ExprPtr to_value(ExprPtr value);

    /// Makes both operands one type: the checker allowed one to convert to the other.
    void unify(ExprPtr& lhs, ExprPtr& rhs, bool equality, SourceSpan span);

    // ---- functions -----------------------------------------------------------------------------

    /// A non-generic function is lowered now; a generic one is kept as a template and lowered per instantiation.
    void add_function(const FunctionDeclNode* decl, const ClassDeclNode* owner);

    void add_template(const FunctionDeclNode* decl, const ClassDeclNode* owner);

    /// The name a function has in the program, however a call spells it (`alias::f`): `f`, `ns::f` or `Class::method`.
    [[nodiscard]] static std::string canonical_name(const FunctionDeclNode* decl, const ClassDeclNode* owner);

    void record_noalias(const FunctionDeclNode* decl);
    void lower_function(const FunctionDeclNode* decl, const ClassDeclNode* owner, const Instantiation* instantiation);

    /// `__init_globals`: assigns this module's globals whose initial value is not a literal, in declaration order. The backend
    /// runs it before `main` (after the modules this one imports); until then those globals hold zeros.
    void lower_global_initializers(const std::vector<const VarDeclNode*>& own);

    /// Inserts the destructor calls of the function just lowered and checks its moves.
    void run_drops();

    /// Runs `lower` on the current function (`m_fn`) until it settles: once per literal-initialized local that turns out to
    /// need another type; bounded by the number of locals. The function is left empty and with its reason when it fails.
    template <typename Body>
    void lower_attempts(const Bindings& bindings, const Body& lower) {
        const size_t pending_mark = m_pending.size();
        m_lambda_count = 0;
        for (size_t attempt = 0;; ++attempt) {
            m_scopes.clear();
            m_defaulted.clear();
            m_counters.clear();
            m_settled.clear();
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
                m_fn->m_reason_code = reason.m_code;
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
    void lower_pending_lambda(const PendingLambda& pending);

    void lower_body(const FunctionDeclNode* decl, const ClassDeclNode* owner, SymbolID owner_name, const Instantiation* instantiation);

    /// `return self;` of a constructor.
    [[nodiscard]] Stmt return_self(SourceSpan span);

    // ---- statements ----------------------------------------------------------------------------

    void lower_statements(const std::vector<StmtNode*>& stmts, std::vector<Stmt>& out);

    void lower_scoped(const BlockStmt* block, std::vector<Stmt>& out);

    [[nodiscard]] static Stmt make_stmt(StmtKind kind, SourceSpan span);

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

    void lower_statement(const StmtNode* stmt, std::vector<Stmt>& out);

    /// `var x = value;` / `x = value;`: the local takes the value's type. A literal gives `i32` / `f64` unless the
    /// local's uses demanded another numeric type on an earlier attempt.
    [[nodiscard]] Stmt lower_inferred_let(SymbolID name, const ExprNode* init, bool is_mutable, SourceSpan span);

    void require_storable(TypeId type, SourceSpan span);

    /// `for (init; condition; step) { body }`: the initializer and the loop share a scope, so they become a Block
    /// (when there is an initializer). The step is its own field, not appended to the body, because `continue` must
    /// still run it.
    void lower_for(const ForStmt* for_stmt, std::vector<Stmt>& out);
    /// `for (x in view)` as `view.forEachWhile(body)` with the body made a function: false (nothing written) when the loop is not
    /// one it can take, which then pulls with `next()`. `scope` already holds `var __it = view;`.
    bool lower_push_for(const ForStmt* for_stmt, Stmt& scope);
    void lower_push_body(const PendingLambda& pending);
    /// The result type of the function the program wrote, also inside a pushed loop body (whose own function returns bool).
    [[nodiscard]] TypeId push_result_type();
    /// `return value;` (or `return;`) inside a pushed loop body: keep the value, set the flag, stop the walk.
    void push_return(const ExprNode* value, SourceSpan span, std::vector<Stmt>& out);
    void finish_push_return(ExprPtr value, SourceSpan span, std::vector<Stmt>& out);
    /// `@for (x in args)`: the body once per value of this instance's pack, `x` naming that value and `Ts` its type.
    void lower_pack_for(const PackForStmt* each, std::vector<Stmt>& out);

    /// The pattern of one arm against enum `info`: pushes a scope holding the arm's payload names (the caller pops it).
    [[nodiscard]] MatchCase lower_match_pattern(const MatchArm& arm, const EnumInfo& info);

    /// The variants `Ok(T)` and `Err(E)` of a `Result`-shaped enum (any enum named like one: two variants, each with one payload value).
    struct ResultShape {
        size_t m_ok{0};
        size_t m_err{0};
        TypeId m_ok_type{NO_TYPE};
        TypeId m_err_type{NO_TYPE};
    };

    [[nodiscard]] std::optional<ResultShape> result_shape(TypeId type);

    [[nodiscard]] ExprPtr local_read(LocalId local, SourceSpan span);

    /// Statements an operand needs before it (a `match` on values, `try`), kept apart so that they can be put in written order.
    using Steps = std::vector<Stmt>;
    [[nodiscard]] ExprPtr splat(ExprPtr scalar, TypeId vector, SourceSpan span);
    [[nodiscard]] ExprPtr lower_lanes(const BinaryExpr* binary, ExprPtr lhs, std::vector<Steps>& steps);
    [[nodiscard]] ExprPtr lower_simd_method(const CallExpr* call, const MemberExpr* member, const std::string& method);

    /// Lowers one operand of several; what it needs first goes to `steps` (nowhere when such statements are not allowed here).
    [[nodiscard]] ExprPtr lower_operand(const ExprNode* e, TypeId expected, Steps& steps);
    [[nodiscard]] ExprPtr lower_tuple(const IntrinsicCallExpr* tuple, TypeId expected);   ///< `(a, b)`: a StructLit of a tuple type
    [[nodiscard]] ExprPtr lower_choice(const IntrinsicCallExpr* pick, TypeId expected);   ///< `c ? a : b`: a Select
    [[nodiscard]] ExprPtr lower_must_unwrap(const IntrinsicCallExpr* must);               ///< `opt!`: a checked Unwrap

    /// Puts the steps of the operands in front of the statement so that the operands still run from left to right: an operand
    /// with a later one that has steps is evaluated into a local before those steps. `operands` are finished (converted) values.
    void run_in_order(const std::vector<ExprPtr*>& operands, std::vector<Steps>& steps);

    [[nodiscard]] static std::vector<ExprPtr*> operand_list(Expr& e) {
        std::vector<ExprPtr*> out;
        for (ExprPtr& operand : e.m_operands) out.push_back(&operand);
        return out;
    }

    /// Evaluates `value` now, into a local it then reads (unless running other code cannot change it).
    void hold_value(ExprPtr& value, Steps& out);
    /// The same for the place `&place` or a member call works on: the place stays, what computes its address runs now.
    void hold_place(ExprPtr& place, Steps& out);
    /// Gives a local to every temporary inside `value` that has a destructor and is borrowed: it must outlive the statement that holds `value`.
    void hold_temporaries(ExprPtr& value, Steps& out);
    [[nodiscard]] bool borrows_temporary(const Expr& value);
    void hold_in_local(ExprPtr& value, Steps& out);

    /// `try expr`: `expr` is a `Result<T, E>`. When it holds a value, that is the result; when it holds an error, the function returns that
    /// error as its own (`Result<_, E2>`; `E2::from(error)` when `E2` is not `E`). Lowered into statements before the one it is in:
    ///     let r = expr;  let value: T;  match r { Ok(v) => value = v, Err(e) => return Err(convert(e)) }
    [[nodiscard]] ExprPtr lower_try(const IntrinsicCallExpr* intrinsic);

    /// The error `error` (a read of the local `name`) as a `target`, by the first rule that fits: `target` is the general `Error`: convert; one variant holds only that
    /// error type: wrap; one variant holds only an `Error`: convert and wrap; a class: its `ctor ~From<E>`. `out` takes
    /// the statements the conversion needs first.
    [[nodiscard]] ExprPtr convert_error(ExprPtr error, SymbolID name, TypeId target, SourceSpan span, std::vector<Stmt>& out);

    /// The general `Error` of the standard library.
    [[nodiscard]] bool is_general_error(TypeId type) const;

    /// `target::function(names...)`, a static function called on local variables.
    [[nodiscard]] ExprPtr call_static(TypeId target, SymbolID function, const std::vector<SymbolID>& names, SourceSpan span);

    /// `Error::convert(error, "ParseError", "Bad")`.
    [[nodiscard]] ExprPtr to_general_error(SymbolID name, TypeId source, LocalId holder, TypeId target, SourceSpan span, std::vector<Stmt>& out);

    /// A `match` that is not a plain switch on enum variants: a match on numbers, characters, booleans or strings, or one with guards.
    [[nodiscard]] static bool needs_sequential_match(const std::vector<MatchArm>& arms);
    [[nodiscard]] static bool has_inner_pattern(const MatchArm& pattern);   ///< `Some(0)`, `Some(Shape::Circle(r))`
    [[nodiscard]] static bool joins_variants(const MatchArm& pattern);      ///< `A | B`, also inside: `Some(A | B)`

    /// `result = value;` of an arm that gives a value (or just the value when it never returns); the first arm that gives one sets the type.
    [[nodiscard]] Stmt store_arm_value(const MatchArm& arm, LocalId result, TypeId& result_type);

    [[nodiscard]] ExprPtr bool_value(bool value, SourceSpan span);

    [[nodiscard]] ExprPtr binary_of(TokenKind op, ExprPtr lhs, ExprPtr rhs, SourceSpan span);

    /// A match with scalar patterns or guards, written out as a sequence of tests, each running its arm only when no earlier one did:
    ///     let held = subject;  let done = false;
    ///     if (!done && (held == 1 || held >= 10 && held <= 20)) { let n = held; if (guard) { done = true; body } }
    ///     if (!done) { match held { Enum::A(x) => { if (guard) { done = true; body } } _ => {} } }
    /// The statements go to `out`; in the value form the arms store into one local, which is returned (NO_LOCAL for the statement form).
    LocalId lower_sequential_match(const ExprNode* subject_node, const std::vector<MatchArm>& arms, SourceSpan span, bool as_value, TypeId expected, std::vector<Stmt>& out);

    /// `match value { Enum::A(x) => expr, _ => expr }` as a value: every arm is converted to one type, the expected
    /// type when the context gives one, otherwise the type of the first arm.
    [[nodiscard]] ExprPtr lower_match_expr(const MatchExpr* match, TypeId expected);

    /// `match value { Enum::A(x) => {...} _ => {...} }`: each arm gets locals for the payload it names.
    Stmt lower_match(const MatchStmt* match_stmt);

    void lower_if(const IfStmt* if_stmt, std::vector<Stmt>& out);

    void lower_expression_statement(const ExprStmt* expr_stmt, std::vector<Stmt>& out);

    // ---- expressions ---------------------------------------------------------------------------

    /// Type a literal takes: the context's (through an optional) when it fits the literal's kind, else the default.
    [[nodiscard]] TypeId literal_type(TypeId expected, TypeKind kind, TypeId fallback) const;

    [[nodiscard]] ExprPtr lower_expr(const ExprNode* e, TypeId expected);

    /// `@ptr_write(p, value)`, `@ptr_read(p)` and `@drop_in_place(p)`: the operations of a container that owns elements in raw memory.
    /// A write initializes the memory without dropping what was there; a read moves the value out and leaves the memory as it was;
    /// the drop pass turns `@drop_in_place` into the destructor calls of the element (or nothing, for plain data).
    [[nodiscard]] ExprPtr lower_pointer_intrinsic(const IntrinsicCallExpr* intrinsic);

    /// A read of a module-level variable; the variable is recorded (once) for the backend.
    [[nodiscard]] ExprPtr lower_global(const VarDeclNode* global, SourceSpan span);

    /// A number, bool, string or `null` as written, or a number with a sign: what a global's initial value may be.
    [[nodiscard]] static bool is_literal_text(const ExprNode* node);
    /// A lowered value that is an array or tuple whose elements are literals or such arrays and tuples: program data, not code.
    [[nodiscard]] bool is_constant_table(const Expr& value) const;

    /// Stores a compile-time value as the initial value of a global of the given type; false when the two do not fit together.
    [[nodiscard]] bool set_evaluated_value(GlobalInfo& info, const ConstValue& value, TypeId type);

    /// Records the global (once) with its initial value when that is a literal.
    void register_global(const VarDeclNode* global, SymbolID key, TypeId type);

    [[nodiscard]] ExprPtr lower_identifier(const IdentifierExpr* id);

    /// The function type of a lambda: its parameter types and result.
    [[nodiscard]] TypeId function_type_of(const FunctionDeclNode* decl);

    /// A named function used as a value (`apply(double, 4)`): a function value that captures nothing.
    [[nodiscard]] ExprPtr lower_function_value(const FunctionDeclNode* declaration, SourceSpan span);

    /// `(x: i32) -> i32 { ... }`: the body becomes a hidden function (lowered after the enclosing one); the value is a closure
    /// over the variables named in its capture list, which it uses by reference.
    [[nodiscard]] ExprPtr lower_lambda(const LambdaExpr* lambda);

    /// A call through a function value: a variable, a field or a parameter of function type, or a lambda that was just written.
    [[nodiscard]] ExprPtr lower_value_call(const CallExpr* call, const ResolvedCall* resolved);

    [[nodiscard]] ExprPtr lower_unary(const UnaryExpr* unary, TypeId expected);

    [[nodiscard]] ExprPtr lower_binary(const BinaryExpr* binary, TypeId expected);
    /// `p + n`, `p - n` (as `&p[n]`, `&p[-n]`) and `p - q` (the addresses' difference over the element size); `lhs` is lowered.
    [[nodiscard]] ExprPtr lower_pointer_arithmetic(TokenKind op, ExprPtr lhs, const ExprNode* rhs_node, std::vector<Steps>& steps, SourceSpan span);
    /// An index widened to the pointer's width (`usize` from an unsigned type, `isize` from a signed one): an address offset is
    /// signed in the backend, so a narrower unsigned index must not be sign-extended (`p[200 as u8]` is element 200).
    [[nodiscard]] ExprPtr widen_index(ExprPtr index);

    /// A place that can be assigned to or have its address taken: a local, a global, a field, a dereference or an index.
    [[nodiscard]] ExprPtr lower_place(const ExprNode* target);

    [[nodiscard]] ExprPtr lower_assignment(const BinaryExpr* assign);

    /// `a += b` of a built-in type: `a = a + b`, which reads and writes `a` as two evaluations (so `a` must have no effect).
    [[nodiscard]] ExprPtr lower_compound_assignment(const BinaryExpr* assign);

    /// The type of a field of the class behind `cls`, written in terms of the class's own type parameters; absent_type() for a
    /// field whose `requires` the instance does not meet.
    [[nodiscard]] TypeId field_type(const ClassView& cls, const ParameterDecl& field);

    /// The type of a field that an instance leaves out: an empty struct, which takes no bytes.
    [[nodiscard]] TypeId absent_type();

    /// Fails when the field `field` of `cls` is left out of this instance: it exists only where its `requires` holds.
    void require_present(const ClassView& cls, const ParameterDecl& field, SourceSpan span);

    /// `value.super` of a class that has a base: the base subobject, which is the first field (so it starts where the derived object does).
    [[nodiscard]] ExprPtr project_base(ExprPtr value, const ClassView& cls, SourceSpan span);

    /// Whether the class `derived` has `base` among its bases (nearest first).
    [[nodiscard]] bool derives_from(TypeId derived, TypeId base);

    /// `value` (a class value) viewed as the class `owner`: its base subobject, however many levels up.
    [[nodiscard]] ExprPtr upcast_to(ExprPtr value, const ClassDeclNode* owner, SourceSpan span);

    [[nodiscard]] ExprPtr lower_member(const MemberExpr* member);

    [[nodiscard]] ExprPtr lower_index(const IndexExpr* index);
    /// `a.len()`, `a.asSpan()`, `a.iter()`, `a.constIter()` of an array `a`; nullptr when the call is not one of them.
    [[nodiscard]] ExprPtr lower_array_method(const CallExpr* call);
    /// `{ a, b, c }` or `{}` going to an array of `type`.
    [[nodiscard]] ExprPtr lower_array_literal(const StructLiteralExpr* literal, TypeId type);

    /// The function `name` of a type argument: a member of its class or of a base class of it. Null when it has none.
    [[nodiscard]] const FunctionDeclNode* bound_function(TypeId type, SymbolID name);

    /// Binds the arguments of `object.method(...)` where the checker could not: the type of `object` is a type parameter of the generic
    /// being instantiated, so its class (and with it the method) is only known now. Same rules as the checker's binding of a call.
    [[nodiscard]] const ResolvedCall* bind_late(const CallExpr* call, const FunctionDeclNode* method, const ExprNode* receiver);
    /// `twice(x)` with `x: T`, `x.put(3)` on a `T` value, `*m * 3` in a generic body (the checker left the choice to the instance):
    /// the overload the arguments fit best by their types here, graded as the checker grades (L0100 when none is); a non-generic one before a generic
    /// one. `holder`: the receiver's class, whose bindings its methods' parameter types are read with.
    [[nodiscard]] const FunctionDeclNode* choose_late(const std::vector<FunctionDeclNode*>& set, const CallExpr* call, const ClassView* holder = nullptr);

    [[nodiscard]] ExprPtr lower_call(const CallExpr* call, TypeId expected = NO_TYPE);
    /// The type C passes a variadic argument of `type` as: integers narrower than `i32` and `bool` as `i32`, `f32` as `f64`.
    [[nodiscard]] TypeId c_promoted(TypeId type, SourceSpan span);

    [[nodiscard]] ExprPtr lower_struct_literal(const StructLiteralExpr* literal, TypeId expected);
    /// Whether a write to `place` goes through a read-only view (`*r = x`, `r.field = x` with `r: &const T`).
    [[nodiscard]] bool writes_through_const(const Expr& place);
    /// Fails when a member is reached through a pointer with `.` (`p.x` where `(*p).x` is meant).
    void require_no_pointer(TypeId object, const MemberExpr* member);
    /// `++x` / `x--` of an integer or a float (in place), or of a class (its `operator++` / `operator--`).
    [[nodiscard]] ExprPtr lower_step(const UnaryExpr* unary);
    /// `Type::ctor(argument)` for a constructor of `type` that the lowering calls by itself.
    [[nodiscard]] ExprPtr construct_with(const FunctionDeclNode* ctor, TypeId type, ExprNode* argument, SourceSpan span);
    [[nodiscard]] ExprPtr construct_with(const FunctionDeclNode* ctor, TypeId type, const std::vector<ExprNode*>& arguments, SourceSpan span);
    [[nodiscard]] ExprNode* prelowered(ExprPtr value, SourceSpan span);
    [[nodiscard]] ExprPtr compile_format_pattern(const ClassDeclNode* cls, ExprPtr& value, TypeId to, SourceSpan span);
    /// The value converted to `to` by the one `ctor ~From<T>` of `to` that takes it; null (and the value untouched) when there is none.
    [[nodiscard]] ExprPtr convert_from(ExprPtr& value, TypeId to, SourceSpan span);
    [[nodiscard]] ExprPtr late_operator(const ExprNode* lhs_node, ExprNode* rhs, const std::string& operator_name, SourceSpan span);
    /// The argument of a list constructor: an `InitList<T>` (`type`) over the values, which are moved into slots of this function's frame.
    [[nodiscard]] ExprPtr lower_list_items(const IntrinsicCallExpr* items, TypeId type);
};

} // namespace fool::hir::lower_detail
