//
// Split out of Sema/SymbolTable.ixx.
//

/**
 * @file TypeChecker.ixx
 * @brief Partition fool.sema:checker: Pass 2 type checking (`TypeCheckerPass2`) and what it records (`StaticType`,
 *        `ResolvedCall`, ...).
 */

module;

#if defined(__MINGW64__) || defined(__GNUC__)
#include <cstddef>
#endif
#include <cstdint>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

export module fool.sema:checker;

import fool.common;
import fool.diagnostics;
import fool.lexer;
import fool.ast;
import :base;
import :const_eval;
import :symbols;

export namespace fool {

// =============================================================================================
// Pass 2: type checking
// =============================================================================================

/**
 * @struct StaticType
 * @brief Lightweight static type used to validate casts. `Unknown` means the type could not be
 * inferred (generics, calls into other modules, ...); checks that need it are skipped, never guessed.
 */
struct StaticType {
    enum class Kind : uint8_t { Unknown, Int, Float, Bool, Void, Pointer, Reference, Named, Optional, Null, Function, Tuple, Future, Array };

    // 1. Member variables
    Kind m_kind{Kind::Unknown};
    SymbolID m_name{INVALID_SYMBOL_ID};     ///< Primitive or nominal type name
    SymbolID m_module{INVALID_SYMBOL_ID};   ///< Named: the module that declares it; INVALID when not known (then the name decides)
    unsigned m_bits{0};                     ///< Int/Float width in bits; 0 for an untyped literal
    bool m_signed{false};
    bool m_char{false};                     ///< Int that is a character (`char8`, `char`): not an integer for conversions and arithmetic
    bool m_literal{false};                  ///< Type of a literal: adapts to its context
    bool m_wide{false};                     ///< Int literal above 2^64 - 1: adapts only to `i128` and `u128`
    bool m_const{false};                    ///< Pointer/Reference: the pointee is read-only; Function: a C function pointer (`@extern("C") fn`)
    std::shared_ptr<StaticType> m_pointee;  ///< Pointer/Reference target, the wrapped type of an Optional, the result of a Function (Void when none), the output of a Future (m_name: its async fn)
    std::vector<StaticType> m_params;       ///< Parameter types of a Function, the elements of a Tuple (m_const: `@c(...)`; m_literal: written `(a, b)` here), the type arguments of a Named instance (`Vec<i32>`)
    bool m_simd{false};                     ///< Array: a `Simd<T, N>` / `Mask<N>`
    uint64_t m_length{0};                   ///< Array: N of `[T; N]` (the element is m_pointee); 0 when not known

    // 2. Member functions
    [[nodiscard]] bool known() const { return m_kind != Kind::Unknown; }
    [[nodiscard]] bool is_numeric() const { return m_kind == Kind::Int || m_kind == Kind::Float; }
    [[nodiscard]] bool is_view() const { return m_kind == Kind::Pointer || m_kind == Kind::Reference; }
    [[nodiscard]] bool is_optional() const { return m_kind == Kind::Optional; }
    /// Two Named types are one type: the same name, declared in the same module (when both modules are known).
    [[nodiscard]] bool same_nominal(const StaticType& other) const {
        return m_name == other.m_name && (m_module == INVALID_SYMBOL_ID || other.m_module == INVALID_SYMBOL_ID || m_module == other.m_module);
    }
};

/**
 * @struct SymbolBinding
 * @brief Tracks variable binding mutability, type shape, and destructive move state in local scopes.
 */
struct SymbolBinding {
    // 1. Member variables FIRST on top with 'm_' prefix
    SymbolID m_name{INVALID_SYMBOL_ID};
    SymbolID m_type_name{INVALID_SYMBOL_ID}; ///< Class/struct name when known (through views)
    BindingKind m_binding_kind{BindingKind::Mutable};
    bool m_is_const_view{false};  ///< Declared as &const / *const (transitive immutability)
    bool m_is_pointer{false};
    bool m_is_view{false};        ///< Reference or pointer: cannot be moved out of
    bool m_is_moved{false};       ///< Tracked for destructive move invalidation
    std::optional<ConstValue> m_constant; ///< Value of a local `constx`; scoped (and shadowed) with the binding
    StaticType m_static_type;     ///< Inferred or declared type, for cast validation
    bool m_narrowed{false};       ///< An optional that is known to hold a value at the current point of the flow
    bool m_escaped{false};        ///< Its address was taken or a lambda captures it: a call or a write through a pointer may change it
    bool m_unsafe_narrowed{false};   ///< `@unsafe_narrowed var x: T? = ...`: its narrowing survives escapes (the programmer vouches)
    const LambdaExpr* m_lambda{nullptr}; ///< The lambda this variable was initialized with (calls may use its parameter names)
    const LambdaExpr* m_holds{nullptr};  ///< Holds a lambda that captures locals by address (directly, or in a view or struct)
    size_t m_holds_level{0};             ///< ... the scope level (1 = outermost) of the innermost local that lambda captures
    SymbolID m_holds_name{INVALID_SYMBOL_ID};   ///< ... one local it captures there (for messages)
    bool m_is_pack{false};        ///< A pack parameter (`args: Ts...`): only `@for`, `@len` and `args...` use it
    SourceSpan m_span;

    // 2. Constructors in the MIDDLE
    SymbolBinding() = default;
};

/// The constructor that `Type { a, b }` calls: `ctor ~From<InitList<T>>(this &out self, items: InitList<T>)`. Null: the type has none.
[[nodiscard]] const FunctionDeclNode* list_constructor(const ClassDeclNode* cls);
/// The conversions of a type: its constructors `~From<T>(this &out self, value: T)` (the list constructor is not one).
[[nodiscard]] std::vector<const FunctionDeclNode*> conversions(const ClassDeclNode* cls);

/// One filled parameter slot of a resolved call: the caller's argument or the parameter's default.
/// The most values a pack holds: a call that gives more, or a generic whose pack grows on each call, stops here.
inline constexpr size_t MAX_PACK_SIZE = 64;

struct ResolvedArgument {
    static constexpr size_t NO_SOURCE = static_cast<size_t>(-1);
    const ExprNode* m_value{nullptr};   ///< the argument expression, or the parameter's default expression
    bool m_is_default{false};
    size_t m_source_index{NO_SOURCE};   ///< position in `CallExpr::m_args` (NO_SOURCE for defaults)
};

/**
 * @struct ResolvedCall
 * @brief A call whose arguments were bound successfully: one entry per parameter of the callee in
 *        declaration (ABI) order, with named arguments moved into place and defaults filled in.
 * @details This is the form later stages (HIR lowering) consume; `m_args` keeps the source order, which
 *          is the order the arguments must be evaluated in.
 */
struct ResolvedCall {
    const CallExpr* m_call{nullptr};
    const FunctionDeclNode* m_callee{nullptr};
    std::string m_display;                  ///< `f`, `Type::method`, `module::f`
    const ExprNode* m_receiver{nullptr};    ///< object of a method call (`obj.method(...)`), else nullptr
    std::vector<ResolvedArgument> m_slots;  ///< one per parameter, canonical order; a pack parameter has one slot per value it takes, last
    bool m_spread{false};                   ///< the last argument passes a pack on (`args...`): m_slots are the arguments in order, bound per instance
};

/// A name used in a function body that resolves nowhere (yet): if the same scope declares it afterwards, that is a use before its declaration.
struct UnresolvedUse {
    // 1. Member variables
    SymbolID m_name{INVALID_SYMBOL_ID};
    SourceSpan m_span;
    SymbolID m_close{INVALID_SYMBOL_ID};   ///< a name in scope where it was used that is spelled almost the same ("did you mean")
};

/**
 * @class TypeCheckerPass2
 * @brief Pass 2 Semantic Engine: scoping, assignment-vs-declaration, transitive immutability,
 * receiver verification, destructive move tracking, call-argument binding (named and default
 * arguments), constant checking and compile-time @if pruning inside function bodies.
 */
class TypeCheckerPass2 {
    // 1. Member variables FIRST on top with 'm_' prefix
    SymbolTablePass0& m_pass0;
    DiagnosticEngine& m_diag;
    std::vector<std::vector<SymbolBinding>> m_scopes;
    std::vector<std::vector<UnresolvedUse>> m_unresolved;   ///< parallel to `m_scopes`: unresolved uses made while that scope was the innermost (or inside it)
    const FunctionDeclNode* m_current_fn{nullptr};
    std::vector<std::vector<std::vector<SymbolBinding>>> m_enclosing_scopes; ///< scope stacks of the code around the lambda being checked
    const ClassDeclNode* m_current_owner{nullptr};
    std::vector<const ConstraintNode*> m_type_assumptions;   ///< the `@if Ruleset<T>` branches the code being checked is in
    const FunctionDeclNode* m_member_fn{nullptr};   ///< the named function being checked; a lambda inside it keeps it (member privacy)
    const ClassDeclNode* m_member_owner{nullptr};   ///< the class whose own code is being checked (its methods, or a static's initializer)
    SymbolID m_namespace{INVALID_SYMBOL_ID};   ///< qualified namespace of the function or global being checked
    int m_loop_depth{0};
    int m_unevaluated{0};   ///< inside `@type_of(...)` / a ruleset requirement: nothing runs, `@declval` is allowed
    std::vector<SymbolID> m_narrow_log;   ///< names narrowed so far, undone in LIFO order when their scope ends
    bool m_any_escaped{false};            ///< a variable of this function escaped: calls must look for narrowings to forget
    std::vector<size_t> m_narrow_marks;   ///< m_narrow_log size at the start of each open scope
    bool m_strict_names{false};
    bool m_strict_types{false};
    bool m_warn_shadow{false};
    CheckLevels m_checks;   ///< levels of the checks that can be turned down (design-async.md 6.3)
    const ExprNode* m_awaited{nullptr};   ///< the operand of the `await` being checked
    std::unordered_map<const ExprNode*, StaticType> m_expr_types;     ///< inferred type of every expression checked
    std::unordered_set<const ExprNode*> m_narrowed_reads;             ///< a variable read where the flow has narrowed its optional to a value
    std::unordered_map<const TypeNode*, StaticType> m_computed_types; ///< `@type_of(...)` / `@ref_type_of(...)` checked with the names in scope
    std::vector<ResolvedCall> m_resolved_calls;                       ///< in the order the calls were checked
    std::unordered_map<const CallExpr*, size_t> m_resolved_call_index;
    std::unordered_map<const CallExpr*, const FunctionDeclNode*> m_chosen_overload;   ///< the overload each call of an overloaded name chose
    std::unordered_map<const ExprNode*, uint64_t> m_pack_indexes;   ///< the value of each index of a pack element (`args[1]`, `Ts[N - 1]`)
    std::unordered_set<const CallExpr*> m_deferred_overloads;   ///< calls whose overload the instance's argument types choose (HIR)
    bool m_grading_operator{false};   ///< choosing an overloaded operator: a `&T` parameter takes its operand by reference
    std::deque<CallExpr> m_operator_calls;                            ///< `a + b` of a class read as `a.operator+(b)`: the calls the checker builds (stable addresses)
    std::deque<MemberExpr> m_operator_callees;                        ///< their callees
    std::deque<UnaryExpr> m_operator_references;                      ///< `&b` of an argument whose parameter is a reference
    /// Where a lambda argument goes, set by check_call for the lambda it checks next (TypeCheckerLambda.cpp)
    struct LambdaHint {
        const LambdaExpr* m_lambda{nullptr};
        StaticType m_expected;        ///< the parameter's type: a Function, whose parts may be Unknown (a generic callee's own `U`)
        bool m_deferred{false};       ///< not known here (a generic callee, a pack): the lowering, which knows the instance, decides
    };
    LambdaHint m_lambda_hint;
    std::unordered_map<const ExprNode*, const CallExpr*> m_operator_call_of;   ///< operator expression -> the call it means
    std::unordered_set<const CallExpr*> m_mutable_deduced_calls;      ///< calls of a `this &auto self` method on an object that can be modified
    /// values whose place has a known type (a declared variable, a `return`, an assignment, a parameter that is no type parameter of
    /// its callee's): a type argument that only a callee's result names is taken from it (check_target_type_args)
    std::unordered_set<const ExprNode*> m_typed_places;
    void mark_typed_place(const ExprNode* value, const TypeNode* type = nullptr) {
        // only a call asks (the set stays small); a reference or pointer place tells nothing (the call would make a temporary)
        if (fast_cast<const CallExpr*>(value) != nullptr && (type == nullptr || !type->is_view())) m_typed_places.insert(value);
    }
    std::unordered_set<const StmtNode*> m_endless_loops;              ///< `while (true)` / `for (;;)` loops with no `break` of their own: they never end normally

public:
    // 2. Constructors in the MIDDLE
    TypeCheckerPass2(SymbolTablePass0& pass0, DiagnosticEngine& diag);
    ~TypeCheckerPass2() = default;

    // 3. Member functions LAST at the bottom
    /// When enabled, uses of names that resolve nowhere are errors (requires every sibling file and import to be loaded).
    void set_strict_names(bool strict) { m_strict_names = strict; }
    /// Report a type name that is nothing at all: only where every module the file uses has been loaded (a single file does not
    /// know the types of its same-stem `.fo` file or of its imports).
    void set_strict_types(bool strict) { m_strict_types = strict; }
    /// Opt-in `-Wshadow`: warn when a declaration hides a variable of an enclosing scope or a global.
    void set_warn_shadow(bool enabled) { m_warn_shadow = enabled; }
    void set_checks(CheckLevels checks) { m_checks = std::move(checks); }
    /// A value that holds a lambda capturing locals by address (the lambda itself, a variable holding one, a view or struct built
    /// from one): the lambda, the scope level of the innermost local it captures, and that local's name. m_lambda null: none.
    struct CaptureHold {
        const LambdaExpr* m_lambda{nullptr};
        size_t m_level{0};
        SymbolID m_name{INVALID_SYMBOL_ID};
    };
    [[nodiscard]] CaptureHold capture_hold(const ExprNode* e, int depth = 0);
    [[nodiscard]] size_t scope_level(SymbolID name) const;   ///< 1 for the outermost scope of the current function, 0: not a local
    void check_lambda_return(const ExprNode* value);          ///< a returned value must not hold a lambda that captures locals
    /// `place = value`: a variable takes the lambda (when it does not outlive what it captures), a field or element must not
    void check_lambda_store(const ExprNode* place, const ExprNode* value);
    void check_spawn_borrow(const CallExpr* call, bool awaited);   ///< design-async.md 6.1: a spawned task must not borrow from its caller
    /// The path to a borrow inside a value of `type` (`'.name' is a StringView`), empty when it holds none.
    [[nodiscard]] std::string borrow_in(const StaticType& type, const std::string& path, int depth) const;
    /// Why a value of `type` may not move to another thread (`'.p' (*u8) is a raw pointer`), empty when it is Sendable (design-async.md 7).
    [[nodiscard]] std::string unsendable_in(const StaticType& type, const std::string& path, int depth) const;
    /// The type arguments of the generic class being looked into: each parameter's name and the type written for it, and the
    /// arguments in force where those types were written (null: written outside any generic class).
    struct SendableArgs {
        std::vector<std::pair<SymbolID, const TypeNode*>> m_args;
        const SendableArgs* m_written_in{nullptr};
    };
    /// unsendable_in for a written type, which still has its generic arguments (`Vec<*u8>`, `Wrapper<Rc<T>>`): a standard container
    /// is checked through its arguments, a generic class of the program through its fields with the arguments put in.
    [[nodiscard]] std::string unsendable_in_type(const TypeNode* node, const std::string& path, int depth, const SendableArgs* args) const;
    /// The `sendable` check of `spawn(task(...))`: the task's frame (its arguments, a by-value receiver, its annotated locals) moves to a worker thread.
    void check_spawn_sendable(const CallExpr* inner, const FunctionDeclNode* task);
    /// Reports what the named check refuses, at its level: an error, a warning, or (when it is off) a note under --show-unchecked.
    void report_check(std::string_view check, SourceSpan span, std::string_view code, const std::string& message) {
        switch (m_checks.level(check)) {
            case CheckLevel::Error: m_diag.error(span, code, message + " [" + std::string(check) + "]"); break;
            case CheckLevel::Warn: m_diag.warning(span, message + " [" + std::string(check) + "]"); break;
            case CheckLevel::Off:
                if (m_checks.m_show_unchecked) m_diag.note(span, "unchecked (" + std::string(check) + " is off): " + message);
                break;
        }
    }
    /// Checks every active declaration known to the Pass 0 table. Returns true if no errors were reported.
    bool check_module();
    bool check_function(const FunctionDeclNode* fn, const ClassDeclNode* owner);
    /// A constructor body: every field is assigned once before `self` is used and before the constructor ends (CtorChecker.cpp).
    void check_constructor_init(const FunctionDeclNode* fn, const ClassDeclNode* owner);
    /// Calls whose arguments were bound without errors, with canonical slot order and defaults filled.
    [[nodiscard]] const std::vector<ResolvedCall>& resolved_calls() const { return m_resolved_calls; }
    [[nodiscard]] const ResolvedCall* find_resolved_call(const CallExpr* call) const;
    /// The call an operator expression (`a + b`, `a += b`, `a[i]`) of a class means: `a.operator+(b)`; null for a built-in operator.
    [[nodiscard]] const CallExpr* find_operator_call(const ExprNode* expr) const;
    /// The value of the index of `args[i]` / `Ts[i]` (the index expression), worked out when the body was checked
    [[nodiscard]] std::optional<uint64_t> pack_index(const ExprNode* index) const {
        const auto found = m_pack_indexes.find(index);
        return found != m_pack_indexes.end() ? std::optional<uint64_t>(found->second) : std::nullopt;
    }
    void check_binding(const VarDeclNode* hidden);
    [[nodiscard]] StaticType settle_tuple(StaticType type) const;
    /// `await join(a, b)`: the output of a future a generic function returns, with its type parameters bound from the arguments
    /// and from `F: Future<T>` bounds (the checker keeps no type arguments otherwise); none when that does not settle it.
    [[nodiscard]] std::optional<StaticType> generic_future_output(const ExprNode* awaited);
    [[nodiscard]] std::optional<StaticType> future_output(const StaticType& type) const;   ///< what `await` of a value of `type` gives; none: not a future   ///< a tuple written `(1, 2.5)` held in a variable: `(i32, f64)`   ///< `var (a, b) = t;` / `var { x, .. } = p;`: the value fits the pattern
    /// A call of a `this &auto self` method: true when its receiver is a mutable object, so its `&auto T` result is `&T` (else `&const T`).
    [[nodiscard]] bool deduced_call_is_mutable(const CallExpr* call) const { return m_mutable_deduced_calls.contains(call); }
    /// The branch of a compile-time `@if` / `@elif` / `@else` statement that is active for the target, or nullptr when none is.
    [[nodiscard]] const ConditionalBranch* active_branch(const ConditionalStmt* stmt) const { return select_branch(stmt, false); }
    /// Inferred type of every expression the checker visited (Unknown entries are kept: "could not tell").
    [[nodiscard]] const std::unordered_map<const ExprNode*, StaticType>& expression_types() const { return m_expr_types; }
    /// Metadata of every class, struct and enum of the module: serialization attribute, fields, and whether each can be serialized.
    [[nodiscard]] std::string reflection_report() const;
    [[nodiscard]] const StaticType* type_of(const ExprNode* expr) const;
    /// The variable read here is an optional the flow has narrowed: it stands for its value, also where the checker could not name
    /// the type (the result of a generic's method: `var n = it.next(); if (n == null) { break; } var x = n; print("{}", n);`).
    [[nodiscard]] bool reads_narrowed(const ExprNode* read) const { return m_narrowed_reads.contains(read); }
    /// Source-like spelling of a type (`i32`, `&const Buffer`, `integer literal`).
    [[nodiscard]] std::string type_text(const StaticType& type) const { return describe(type); }

private:
    // scopes
    void push_scope();
    void pop_scope();
    /// The uses of names that resolved nowhere and were not declared later in their block either: with strict names, each is
    /// "use of undeclared identifier" (called when a function or lambda body ends; cleared afterwards).
    void report_undeclared(std::vector<UnresolvedUse>& uses);
    SymbolBinding* lookup(SymbolID name);
    /// A local in scope or a function or variable of this module spelled almost like `name` (one or two letters off, or another
    /// case), when exactly one is closest; else INVALID_SYMBOL_ID.
    [[nodiscard]] SymbolID close_name(SymbolID name) const;
    /// "use of undeclared identifier 'x'", with "did you mean" and its fix when a name is close
    void report_undeclared_name(SymbolID name, SourceSpan span, SymbolID close) const;
    SymbolBinding* lookup_in_current_scope(SymbolID name);
    SymbolBinding* declare(SymbolBinding binding);
    void warn_if_shadowing(const SymbolBinding& binding) const;

    SymbolBinding make_binding(SymbolID name, const TypeNode* type, BindingKind kind, const SourceSpan &span);

    // visibility (`pub`) and namespaces
    /// Reports a use of a private `decl` from a file outside its privacy unit. `what` is "function", "constant", ...
    void check_access(const DeclNode* decl, SourceSpan span, std::string_view what, const std::string& name) const;
    /// `generics_of`: the class whose type parameters are in scope where the type is written (its field types), if no function is.
    void check_type_access(const TypeNode* type, SourceSpan span, const ClassDeclNode* generics_of = nullptr) const;
    void note_declared_here(std::string_view file, SourceSpan span, const std::string& name, std::string_view how = "without `pub`") const;
    void check_field_access(const ClassDeclNode* cls, const ParameterDecl& field, SourceSpan span) const;
    /// True where the type (a class, struct or enum) itself cannot be used (a `pkg` / `mod` type seen from outside, an unmarked one
    /// from another unit): its members are then unusable too, whatever their own marks.
    [[nodiscard]] bool is_limited_by_type(const DeclNode* type) const;
    [[nodiscard]] std::string type_limit_words(const DeclNode* type) const;
    [[nodiscard]] std::string type_limit_mark(const DeclNode* type) const;
    /// A method is not more visible than its type, whatever its own mark: reports the use and returns true when that refuses it.
    bool check_method_ceiling(const FunctionDeclNode* method, const DeclNode* type, const std::string& method_name, SourceSpan span) const;
    void check_method_access(const FunctionDeclNode* method, SymbolID owner, SourceSpan span) const;
    /// The own code of `cls`: its methods, constructors and destructor (in the class body or any `impl` of it), the lambdas inside
    /// them and the initializers of its statics. Only there are its members without `pub` usable.
    [[nodiscard]] bool is_own_code(const ClassDeclNode* cls) const;
    /// Whether this code may fill the fields of `cls` with braces: its own code, a type without constructors, or `@implicit ctor ~fields;` visible here.
    [[nodiscard]] bool fields_by_braces(const ClassDeclNode* cls) const;
    /// Whether this code sees `field` of `cls` (check_field_access without the report).
    [[nodiscard]] bool sees_field(const ClassDeclNode* cls, const ParameterDecl& field) const;
    [[nodiscard]] bool is_known_name(SymbolID name) const;
    [[nodiscard]] std::vector<SymbolID> path_segments(const PathExpr* path) const;

    // declarations
    void check_declaration_consistency() const;
    /// The interfaces a class lists in its header: each function is declared, with the same signature.
    void check_class_interfaces(const ClassDeclNode* cls) const;
    /// The names in `requires` conditions: rulesets, not interfaces.
    void check_condition(const ConstraintNode* condition) const;
    void check_condition_names() const;
    void check_type_declarations() const;
    void check_base_class(const ClassDeclNode* cls) const;
    void check_dispatch_modifiers(const ClassDeclNode* cls) const;
    void check_global_variable(const VarDeclNode* var);
    void check_extern_rules(const FunctionDeclNode* fn) const;
    /// `@pinned`: the class of a by-value `type` when it is pinned (its values stay where they were built), else null.
    [[nodiscard]] const ClassDeclNode* pinned_class(const StaticType& type) const;
    /// A pinned value is neither taken nor returned by value (only a constructor builds one, in place).
    void check_pinned_signature(const FunctionDeclNode* fn) const;
    /// `value` flows by value into a new place (`what`): an error when it is a place holding a pinned value (it would be moved or copied).
    void check_pinned_move(const ExprNode* value, std::string_view what);

    // statements
    void check_statements(const std::vector<StmtNode*>& stmts);
    void check_statement(const StmtNode* stmt);
    void check_var_decl(const VarDeclNode* var);
    /// `for (x in v)` (a loop with a `m_each` form): the read-only forms walk with `constIter()` when `v` has it; `&x` needs `iter()`
    /// on a mutable `v` and an iterator whose `next()` can change the element.
    void choose_for_each_iterator(const ForStmt* loop);
    bool take_sequence_loop(const ForStmt* loop, const ClassDeclNode* cls);   ///< a loop over a sequence (`next() -> T?`): rewritten; true when it is one
    [[nodiscard]] const ClassDeclNode* declared_class_of(const ExprNode* expr);   ///< the class an unchecked call will give, from the declarations
    /// `for (i in a..b)`: both ends must be integers of one type (a literal takes the type of the other end). False: reported.
    [[nodiscard]] bool check_range_loop(const ForStmt* loop);
    /// Checks the expressions inside a type (`@type_of(x + 1)`) with the names in scope, as never evaluated.
    void check_type_expressions(const TypeNode* type);
    /// Is `expr` a place (a variable, a field, an element, a dereference)? Whether it is read-only, if so.
    [[nodiscard]] std::optional<bool> place_is_const(const ExprNode* expr);
    void check_block_scoped(const BlockStmt* block);
    /// `match`: the arms name variants of one enum, bind its payload, and must cover every variant (or end with `_`).
    void check_match(const MatchStmt* match);
    /// `match` as an expression: the same arms, each giving a value; the arms must agree on one type.
    void check_match_expression(const MatchExpr* match);
    void check_match_arms(const ExprNode* subject, const std::vector<MatchArm>& arms, const SourceSpan& span, const MatchExpr* value);
    [[nodiscard]] bool always_returns(const std::vector<StmtNode*>& stmts) const;
    [[nodiscard]] bool stmt_always_returns(const StmtNode* stmt) const;
    /// `@unreachable()` or a call of a function declared `-> !`: nothing after it runs, and it gives no value.
    [[nodiscard]] bool never_returns(const ExprNode* expr) const;
    /// Checks an expression where one that never returns may stand: a statement of its own, or the value of a match arm.
    void check_final_expression(const ExprNode* expr);
    [[nodiscard]] bool stmt_always_exits(const StmtNode* stmt) const;   ///< returns, breaks, continues or calls a `-> !` function
    /// Records a `while` / `for` loop that can only be left by `return` (or a `-> !` call): its condition is missing or a constant
    /// `true`, and no `break` of its own is in its body. Called where the loop is checked, while the names of its condition are in scope.
    void note_endless_loop(const StmtNode* loop, const ExprNode* condition, const BlockStmt* body);
    /// Could `expr` be a compile-time constant? Literals, constants and operators on them; a variable or a call says no. A cheap
    /// test before the evaluator, whose table of the constants in scope is a copy of every constant of the program.
    [[nodiscard]] bool may_be_constant(const ExprNode* expr);
    /// Is the array `object` (a variable, a field or element of one) read-only: a `const` binding, or reached through `&const`?
    [[nodiscard]] bool array_is_read_only(const ExprNode* object);

    // Optional types: flow narrowing (TypeCheckerOptional.cpp)
    /// Names that are known to hold a value when `condition` evaluated to `when_true`.
    void collect_narrowing(const ExprNode* condition, bool when_true, std::vector<SymbolID>& out);
    void narrow(const std::vector<SymbolID>& names);
    void unnarrow_to(size_t log_size);
    void kill_narrowing(SymbolID name);
    /// A call, an await or a write through a pointer happened: what other code may reach (an escaped variable) is no longer known
    /// to hold a value, unless it is `@unsafe_narrowed`.
    void forget_escaped_narrowing();
    /// Why `expr`, a checked optional variable, no longer counts as checked (it escaped), or empty.
    [[nodiscard]] std::string escape_hint(const ExprNode* expr);
    /// Forgets the narrowing of every optional variable the statement may assign or take the address of.
    void kill_assigned_in(const StmtNode* stmt);
    void kill_assigned_in(const ExprNode* expr);
    void require_non_null(const ExprNode* object, SourceSpan span);
    [[nodiscard]] const ConditionalBranch* select_branch(const ConditionalStmt* stmt, bool report) const;
    /// `@if Hashable<T> { ... }`: a branch on a condition about types, chosen when the generic is instantiated.
    [[nodiscard]] static bool on_types(const ConditionalStmt* stmt) {
        for (const ConditionalBranch& branch : stmt->m_branches) {
            if (branch.m_constraint != nullptr) return true;
        }
        return false;
    }
    [[nodiscard]] bool is_generic_parameter(SymbolID name) const;
    [[nodiscard]] const FunctionDeclNode* resolve_callee(const CallExpr* call) const;
    /// How well a call's arguments fit `fn`, one grade per argument (0 exact, 1-2 fits, 3 converts); false when `fn` cannot take them.
    [[nodiscard]] bool grade_call(const FunctionDeclNode* fn, const CallExpr* call, std::vector<int>& grades);
    /// The overload of `candidates` that fits the call best, or nullptr after saying why none does (none fits, or two fit as well).
    const FunctionDeclNode* choose_overload(const std::vector<FunctionDeclNode*>& candidates, const CallExpr* call, std::string_view display);
    /// `cls`'s method `name` for `call`: the chosen overload when the name is overloaded, else the ordinary lookup.
    /// `failed` tells that an overload could not be chosen (and was reported).
    const FunctionDeclNode* method_for_call(const ClassDeclNode* cls, SymbolID name, const CallExpr* call, SymbolID* declared_in, bool& failed);

    // Generic bodies against their bounds (TypeCheckerBounds.cpp)
    /// What the bounds of a type parameter let its values do; `m_open` when a bound could not be read (nothing is checked).
    struct BoundUses {
        std::set<SymbolID> m_methods;
        std::set<SymbolID> m_statics;
        std::set<SymbolID> m_fields;
        bool m_open{false};
    };
    enum class BoundUse : uint8_t { Method, Field, Static };
    [[nodiscard]] BoundUses provided_by_bounds(SymbolID param) const;
    void add_constraint(const ConstraintNode* constraint, SymbolID param, BoundUses& out, int depth) const;
    void add_interface(const InterfaceDeclNode* interface, BoundUses& out) const;
    void add_bound(SymbolID name, BoundUses& out, int depth) const;
    void collect_requirement_uses(const ExprNode* expr, SymbolID subject, const std::set<SymbolID>& values, BoundUses& out) const;
    /// The type parameter `expr`'s type is (a variable or a `self` field declared `T`, `&T`, ...), or INVALID.
    [[nodiscard]] SymbolID generic_parameter_of(const ExprNode* expr);
    void check_bound_use(SymbolID param, SymbolID name, BoundUse use, SourceSpan span);

    // Static types and named casts (TypeCheckerCasts.cpp)
    [[nodiscard]] StaticType static_type_of(const TypeNode* node) const;
    /// The result of a method of a generic class called on `receiver` (`Vec<i32>`): its declared type with the class's parameters
    /// replaced by the receiver's arguments; unknown where a parameter has no known argument
    [[nodiscard]] StaticType instance_result(const FunctionDeclNode* method, const ClassDeclNode* owner, const StaticType& receiver,
                                             const std::vector<GenericArg>* written = nullptr) const;
    [[nodiscard]] StaticType infer_type(const ExprNode* expr);       ///< memoized in m_expr_types
    [[nodiscard]] StaticType compute_type(const ExprNode* expr);
    /// Reason `from` cannot be implicitly converted to `to`, or an empty string when it can (or when either is unknown).
    [[nodiscard]] std::string conversion_error(const StaticType& to, const StaticType& from) const;
    void check_literal_range(const StaticType& to, const ExprNode* value, std::string_view what);
    /// `c ? a : b`: the types of its two sides, each read where the condition's narrowing holds (`x != null ? x : 0`).
    [[nodiscard]] std::pair<StaticType, StaticType> choice_sides(const IntrinsicCallExpr* pick, bool check);
    /// The type of `c ? a : b` from its sides: a typed side over a literal, `T?` when one side is `null` or an optional.
    [[nodiscard]] static StaticType merge_choice(const StaticType& yes, const StaticType& no);
    void check_choice(const IntrinsicCallExpr* pick);
    void check_must_unwrap(const IntrinsicCallExpr* must);
    /// The check a `@pre` / `@post` became (Parser::apply_contracts): its condition is a `bool`.
    void check_contract(const IntrinsicCallExpr* contract);
    void check_number_cast(const CastExpr* cast);
    void check_assignable(const StaticType& to, const ExprNode* value, std::string_view what);
    void check_condition(const ExprNode* condition, std::string_view what);
    void check_operands(const BinaryExpr* binary);
    /// `p + n`, `p - n` (n an integer, counted in elements) and `p - q` (two pointers to one type); anything else on a view is an error.
    void check_pointer_arithmetic(const BinaryExpr* binary, const StaticType& lhs, const StaticType& rhs);
    [[nodiscard]] bool is_nominal(const StaticType& type) const;
    [[nodiscard]] std::optional<uint64_t> type_size(const StaticType& type, unsigned depth = 0) const;
    [[nodiscard]] std::optional<uint64_t> type_alignment(const StaticType& type, unsigned depth = 0) const;
    [[nodiscard]] std::string describe(const StaticType& type) const;
    void check_named_cast(const CastExpr* cast);
    /// `as` and `@static_cast` between an enum and an integer; false when neither side is an enum (nothing was checked).
    bool check_enum_cast(const CastExpr* cast);

    // expressions
    void check_expression(const ExprNode* expr);
    void check_assignment(const BinaryExpr* assign);
    void check_mutation_target(const ExprNode* target, SourceSpan span);
    void check_call(const CallExpr* call);
    /// The class a type is written as, through pointers, references and optionals (a type parameter is no class).
    [[nodiscard]] const ClassDeclNode* class_named(const TypeNode* node) const;
    /// The class of a receiver expression, from the declared types of the variables, fields and callees it is made of; null if unknown.
    [[nodiscard]] const ClassDeclNode* receiver_class(const ExprNode* expr);
    /// `holder.f` names a `mut` field (of the holder's class or a base): changeable through a const object.
    [[nodiscard]] bool is_mut_field(const MemberExpr* member);
    /// A const pair (`fn begin(this &self)` / `fn begin(this &const self)`): the `this &const self` one when `receiver` cannot change.
    [[nodiscard]] const FunctionDeclNode* pick_const_pair(const ClassDeclNode* cls, const FunctionDeclNode* method, const ExprNode* receiver, SymbolID& declared_in);
    void check_mutable_receiver_chain(const MemberExpr* call_member, const std::string& display);
    /// Whether the object an expression designates can be modified: its variable is mutable and no const pointer or reference is on the way.
    [[nodiscard]] bool receiver_is_mutable(const ExprNode* expr);
    /// Builds `lhs.operator<op>(rhs)` when the class of `lhs` declares it (`rhs` is null for no argument); null otherwise.
    const CallExpr* make_operator_call(const ExprNode* expr, ExprNode* lhs, ExprNode* rhs, std::string_view operator_name);
    // Lambdas and function values (TypeCheckerLambda.cpp)
    void check_lambda(const LambdaExpr* lambda);
    /// The type the parameter that argument `index` of `call` goes to expects, for a lambda with inferred types (`(x) => x + 1`)
    [[nodiscard]] LambdaHint lambda_argument_hint(const CallExpr* call, size_t index, const FunctionDeclNode* target, const ExprNode* receiver);
    /// Gives the untyped parameters and result of `lambda` the types `expected` has (recorded for static_type_of); reports one that
    /// has none, unless `deferred`
    void infer_lambda_types(const LambdaExpr* lambda, const StaticType& expected, bool deferred);
    void check_function_value_call(const CallExpr* call, const StaticType& callee, const LambdaExpr* lambda, const std::string& display);
    [[nodiscard]] bool is_enclosing_variable(SymbolID name) const;   ///< a local of the code around the lambda being checked
    /// Inside a lambda: reports a use of a variable (local of the enclosing code, or mutable global) that is not in the capture list.
    bool report_uncaptured(SymbolID name, SourceSpan span);

    // Serialization and reflection (TypeCheckerSerialize.cpp)
    /// Empty when a value of this declared type can be written out by `serialize`; otherwise the reason it cannot.
    [[nodiscard]] std::string serialization_problem(const TypeNode* type) const;
    [[nodiscard]] std::string serialization_problem(const StaticType& type) const;
    void check_serializable_declarations();
    [[nodiscard]] bool is_builtin_serialize(SymbolID name);          ///< `serialize` that no user function or variable replaces
    void check_serialize_call(const CallExpr* call);
    void check_reflection_intrinsic(const IntrinsicCallExpr* intrinsic);
    void check_pack_length(const IntrinsicCallExpr* intrinsic);
    /// `args[0]` / `Ts[0]`: the index of one element of a pack is a constant that is not negative (T0082); whether the pack holds that
    /// many values is known per instance (L0101).
    void check_pack_index(const ExprNode* index, std::string_view pack);
    /// `args` in `args[0]`: a pack parameter of this function
    [[nodiscard]] bool is_pack_value(const ExprNode* expr);
    void check_c_variadic_argument(const ExprNode* value, std::string_view display_name);   ///< what C's `...` can take   ///< `@len(args)` / `@len(Ts)` names a pack
    void check_slice(const IntrinsicCallExpr* intrinsic);   ///< `@slice<Base>(derived)`: the argument must derive from the type
    /// The type an intrinsic argument stands for: a type name (`Player`, `i32`) or the type of a value.
    [[nodiscard]] StaticType intrinsic_subject(const ExprNode* arg);
    [[nodiscard]] StaticType reflection_result_type(const IntrinsicCallExpr* intrinsic);
    void check_member_access(const MemberExpr* member);
    /// The code being checked may use the private members of `cls`: its own code or its file unit.
    [[nodiscard]] bool sees_private_members(const ClassDeclNode* cls) const;
    /// The end of the message for a private member of `cls` used outside: where it is private and how to open it.
    [[nodiscard]] std::string private_member_advice(const ClassDeclNode* cls, std::string_view use) const;
    void check_struct_literal(const StructLiteralExpr* lit);
    void check_pointer_member(const MemberExpr* member);
    void check_self_sink(const CallExpr* call, const MemberExpr* member);
    void check_step(const UnaryExpr* unary);
    /// `Type { a, b }`, written by the parser as `Type::list({}(a, b))`: the type must have a list constructor and the values must fit
    /// its elements. False: reported, and the call is not checked further.
    [[nodiscard]] bool check_list(const PathExpr* path, const IntrinsicCallExpr* items);
    [[nodiscard]] bool is_pattern_type(const StaticType& type) const;
    void check_pattern_value(const StaticType& to, const ExprNode* value, std::string_view what, const CallExpr* call, const std::vector<size_t>* pack_sources);
    void check_format_pattern(const CallExpr* call, const ExprNode* pattern, const std::vector<size_t>* pack_sources);
    /// `var x = r.collect();`: a type parameter of `fn` that only its result names, with no typed place for the value to tell it
    void check_target_type_args(const FunctionDeclNode* fn, const CallExpr* call);
    void bind_arguments(const FunctionDeclNode* fn, const CallExpr* call, std::string_view display_name,
                        const ExprNode* receiver);
    [[nodiscard]] const SymbolBinding* root_binding(const ExprNode* expr);
    [[nodiscard]] ConstTable visible_constants() const;
    void check_const_fits_type(const TypeNode* type, const ConstValue& value, const SourceSpan &span, std::string_view what) const;
    [[nodiscard]] ClassDeclNode* class_of_binding(const SymbolBinding& binding) const;
};

} // namespace fool
