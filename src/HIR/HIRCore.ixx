//
// High-level intermediate representation (HIR).
//

/**
 * @file HIRCore.ixx
 * @brief HIR v1: typed, name-resolved, desugared function bodies lowered from the checked AST.
 *
 * What the HIR fixes that the AST leaves open:
 *   - every expression has one concrete type (literals take the type of their context, `i32` / `f64` otherwise)
 *   - every name is resolved: a local (by index), a global, or a callee
 *   - every conversion is explicit: widening, `T` -> `T?`, `T?` -> `T` after narrowing, `&T` <-> `*T`, casts
 *   - every call lists its arguments in the callee's parameter order, defaults filled in, receiver first
 *   - member access goes through explicit dereferences and field indices
 *   - compile-time `@if` statements are gone: only the selected branch remains
 *   - an enum value is an EnumLit (`Mode::Read`, `Shape::Circle(2.0)`); equality is only defined on enums without payloads
 *   - `for (init; condition; step)` is a Block holding the initializer and a For, so the loop variable has a scope of its own
 *
 * Generics are monomorphized: a generic function or class is lowered once per set of type arguments that a call or
 * a type mentions (`identity<i32>`, `Box<i64>::make`), starting from the non-generic functions; the generic
 * declaration itself is kept as a template entry. A function that uses something HIR cannot express (lambdas,
 * async, reflection, generic enums, ...) is kept as "not lowerable yet" with the reason and the
 * line, so a later stage knows exactly what is missing instead of silently skipping it.
 */

module;

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

export module fool.hir:core;

import fool.common;
import fool.lexer;
import fool.ast;
import fool.sema;

export namespace fool::hir {

using TypeId = uint32_t;
using LocalId = uint32_t;
inline constexpr TypeId NO_TYPE = static_cast<TypeId>(-1);
inline constexpr LocalId NO_LOCAL = static_cast<LocalId>(-1);

enum class TypeKind : uint8_t { Void, Never, Bool, Int, Float, Pointer, Reference, Named, Optional, Function, Tuple, Frame, Array };

/// One structural type. Types are interned in a TypeTable, so equal types have equal ids.
struct Type {
    // 1. Member variables
    TypeKind m_kind{TypeKind::Void};
    unsigned m_bits{0};                  ///< Int / Float width
    bool m_signed{false};                ///< Int
    bool m_const{false};                 ///< Pointer / Reference: the pointee is read-only; Tuple: `@c(...)`, laid out in C order; Function: a C function pointer
    SymbolID m_name{INVALID_SYMBOL_ID};  ///< Int / Float / Named: the spelled name (`usize` and `u64` stay distinct)
    SymbolID m_module{INVALID_SYMBOL_ID};///< Named: the module that declares it, so two types of one name stay apart (INVALID: unknown)
    TypeId m_inner{NO_TYPE};             ///< pointee, referent, wrapped type, the result of a Function, the output of a Frame (Void: none)
    // Frame: the state machine of the async fn m_name (its HIR function name, an instance's spelling included): a future of m_inner
    std::vector<TypeId> m_params;        ///< Function parameters, Tuple elements (in written order)
    bool m_simd{false};                  ///< Array: `Simd<T, N>`, or `Mask<N>` when the element is bool
    uint64_t m_length{0};                ///< Array: N of `[T; N]` (the element type is m_inner)

    // 2. Member functions
    [[nodiscard]] bool operator==(const Type&) const = default;
    [[nodiscard]] size_t hash() const {
        size_t h = static_cast<size_t>(m_kind) * 0x9E3779B97F4A7C15ull;
        const auto mix = [&h](size_t v) { h = (h ^ v) * 0x100000001B3ull; };
        mix(m_bits); mix(m_signed); mix(m_const); mix(m_name); mix(m_module); mix(m_inner); mix(static_cast<size_t>(m_length)); mix(m_simd);
        for (const TypeId param : m_params) mix(param);
        return h;
    }
};

class TypeTable {
    // 1. Member variables
    std::vector<Type> m_types;
    std::unordered_multimap<size_t, TypeId> m_index;   ///< hash -> the types with it: interning looks up, never scans

public:
    // 2. Member functions
    [[nodiscard]] TypeId intern(Type type);
    [[nodiscard]] const Type& get(TypeId id) const { return m_types[id]; }
    [[nodiscard]] size_t size() const { return m_types.size(); }
    /// Source-like spelling: `i32`, `*u8`, `&const Buffer`, `Player?`, `fn(i32) -> bool`.
    [[nodiscard]] std::string text(TypeId id) const;
};

struct Stmt;
struct Expr;

enum class ExprKind : uint8_t {
    IntLit,     ///< m_int
    FloatLit,   ///< m_float
    BoolLit,    ///< m_int (0 / 1)
    StrLit,     ///< m_text: the literal including its quotes
    NullLit,    ///< the empty optional; m_type is the optional type
    Local,      ///< m_local
    Global,     ///< m_name
    Unary,      ///< m_op (Minus, Bang, Tilde) ; operands[0]
    Binary,     ///< m_op ; operands[0], operands[1]; arithmetic keeps the operand type, comparisons and `&&` `||` are bool
    Assign,     ///< operands[0] = place, operands[1] = value; type void
    Convert,    ///< implicit conversion of operands[0] to m_type (widening, retagging, `&T` <-> `*T`, const added)
    Cast,       ///< explicit cast, m_cast ; operands[0]
    Field,      ///< operands[0] is a value of the class (never a view); m_index in declaration order, m_name
    Index,      ///< operands[0][operands[1]]
    Call,       ///< m_callee / m_text; operands in parameter order, the receiver first for methods
    AddrOf,     ///< `&operands[0]`
    Deref,      ///< `*operands[0]`
    Unwrap,     ///< `T?` -> `T`; the checker proved the optional holds a value, or (m_index 1, `opt!`) the program stops when it holds none
    Wrap,       ///< `T` -> `T?`
    StructLit,  ///< operands in field declaration order
    ListItems,  ///< the values of a `{ a, b }` list, moved into slots of the enclosing function's frame; m_type is `*T`, the first slot
    EnumLit,    ///< a variant of an enum: m_type is the enum, m_index the variant, m_text `Enum::Variant`; operands are the payload in order
    Match,      ///< operands[0] is the enum value; m_arms, each giving a value of m_type (see MatchCase::m_value)
    FuncRef,    ///< a named function used as a value: m_callee / m_text as in Call; m_type is its function type
    Lambda,     ///< a closure: m_text names the hidden function the body became; operands are Local reads of the captured variables (taken by address)
    CallValue,  ///< a call through a function value: operands[0] is the function value, then the arguments in parameter order
    SimdOp,     ///< a method of `Simd<T, N>` / `Mask<N>`: m_text names it, operands are the receiver and the arguments
    Select,     ///< `c ? a : b`: operands[0] is the bool condition; only one of operands[1] and operands[2] runs, each already of m_type
    SizeOf,     ///< `@size_of<T>()` (m_index 0) or `@align_of<T>()` (m_index 1) of m_subject; a `usize` the backend computes from the layout
    Await       ///< in an async fn: operands[0] is the future, moved into the hidden local m_local; operands[1] polls it (a `Poll<T>`);
                ///< m_index is the variant `Ready`, whose payload is the value (m_type; void when the future gives nothing)
};

/// One arm of a Match, statement or expression (HIR): the variant it handles (or everything else, for `_`) and the locals bound to the payload.
struct MatchCase {
    // 1. Member variables
    bool m_wildcard{false};
    size_t m_variant{0};                 ///< index into the enum's variants
    std::vector<size_t> m_also;          ///< `A | B => ...`: the other variants this arm handles; such an arm binds nothing
    std::vector<LocalId> m_bindings;     ///< one per payload value (NO_LOCAL for `_`); empty when the pattern named no payload
    std::vector<Stmt> m_body;            ///< statement form
    std::unique_ptr<Expr> m_value;       ///< expression form: the arm's result, already converted to the type of the match
    SourceSpan m_span;
};

struct Expr {
    // 1. Member variables
    ExprKind m_kind{ExprKind::IntLit};
    TypeId m_type{NO_TYPE};
    SourceSpan m_span;
    int64_t m_int{0};
    uint64_t m_high{0};                         ///< IntLit of a 128-bit type: bits 64..127 (m_int holds bits 0..63)
    double m_float{0.0};
    std::string m_text;                         ///< StrLit text, Call display name (`f`, `Type::method`)
    LocalId m_local{NO_LOCAL};
    SymbolID m_name{INVALID_SYMBOL_ID};         ///< Global / Field name
    TokenKind m_op{TokenKind::Invalid};
    CastKind m_cast{CastKind::Unchecked};
    size_t m_index{0};
    TypeId m_subject{NO_TYPE};                  ///< SizeOf: the type asked about
    const FunctionDeclNode* m_callee{nullptr};
    std::vector<std::unique_ptr<Expr>> m_operands;
    std::vector<MatchCase> m_arms;              ///< Match
    std::vector<Stmt> m_cancel;                 ///< Await: what dropping the frame while it waits here drops (the drop pass fills it in)
    std::vector<Stmt> m_finish;                 ///< Await: the drop of the awaited future once it is ready
};

enum class StmtKind : uint8_t {
    Let,        ///< declares m_local, initialized by m_expr when present
    Expr,       ///< m_expr evaluated for its effects
    Return,     ///< m_expr, or none for `return;`
    If,         ///< condition m_expr, m_body, m_else (an `else if` chain is one nested If in m_else)
    While,      ///< condition m_expr, m_body
    For,        ///< condition m_expr (none: loop until `break`), m_step runs after every iteration, also after `continue`; m_body
    Break,
    Continue,
    Block,      ///< m_body, a scope of its own
    Match       ///< subject m_expr (an enum value); m_arms, each with its own scope
};

struct Stmt {
    // 1. Member variables
    StmtKind m_kind{StmtKind::Expr};
    SourceSpan m_span;
    LocalId m_local{NO_LOCAL};
    std::unique_ptr<Expr> m_expr;
    std::unique_ptr<Expr> m_step;     ///< For: evaluated after the body and after `continue`; may be absent
    std::vector<Stmt> m_body;
    std::vector<Stmt> m_else;
    std::vector<MatchCase> m_arms;    ///< Match
    bool m_inspect{false};            ///< Match: the subject is a place looked at where it is (nothing moves); each binding is a
                                      ///< reference to its payload value. A match of patterns on an owned value tests with these.
};

struct Local {
    // 1. Member variables
    SymbolID m_name{INVALID_SYMBOL_ID};
    TypeId m_type{NO_TYPE};
    bool m_mutable{true};     ///< false for `const` / `constx` bindings
    bool m_is_param{false};   ///< the receiver and the parameters come first, in order
    int m_capture{-1};        ///< in a lambda: the position of the captured variable in the closure's environment, else -1 (it stands for a variable of the enclosing function)
};

/// A generic class instantiated with type arguments (`Box<i32>`): a Named type whose name is the instance's spelling.
struct ClassInstance {
    // 1. Member variables
    SymbolID m_name{INVALID_SYMBOL_ID};          ///< `Box<i32>`
    const ClassDeclNode* m_decl{nullptr};
    std::vector<TypeId> m_args;                  ///< one per type parameter of m_decl, in order
};

/// One field of a class or struct, in declaration order, with its type already resolved (for an instance, with the type arguments applied).
struct ClassFieldInfo {
    // 1. Member variables
    SymbolID m_name{INVALID_SYMBOL_ID};
    TypeId m_type{NO_TYPE};
};

/// A class or struct that some lowered code mentions (an instance, for a generic class): a Named type whose fields are listed in declaration order.
/// A backend needs the field types to lay a value out; a field whose type HIR cannot lower leaves m_problem set and m_fields incomplete.
struct ClassInfo {
    // 1. Member variables
    SymbolID m_name{INVALID_SYMBOL_ID};          ///< `Point`, or `Box<i32>` for an instance of a generic class
    const ClassDeclNode* m_decl{nullptr};
    std::vector<TypeId> m_args;                  ///< type arguments of an instance, one per type parameter
    bool m_is_struct{false};
    std::vector<ClassFieldInfo> m_fields;
    std::string m_problem;                       ///< why the fields could not all be resolved (empty when they could)
};

/// A module-level `var`, `const` or `constx` that some lowered code reads or writes. The backend defines it with its initial value,
/// which HIR keeps when it is a literal (a number, a bool, a string, `null`, or a negated number) or folds to one. Any other initial
/// value is computed at run time, before `main`, by the module's `__init_globals` function (m_runtime_init), except a table:
/// an array or tuple of literals, which is program data (m_table).
struct GlobalInfo {
    // 1. Member variables
    SymbolID m_name{INVALID_SYMBOL_ID};          ///< the key HIR expressions use: `LIMIT`, or `ns::LIMIT` inside a namespace
    const VarDeclNode* m_decl{nullptr};
    TypeId m_type{NO_TYPE};
    bool m_constant{false};                      ///< `const` / `constx`: never written after its definition
    bool m_has_value{false};                     ///< the initial value below is known
    ExprKind m_value_kind{ExprKind::IntLit};     ///< IntLit, FloatLit, BoolLit, StrLit or NullLit
    TypeId m_value_type{NO_TYPE};
    int64_t m_int{0};
    uint64_t m_high{0};                          ///< an IntLit value of a 128-bit type: bits 64..127
    double m_float{0.0};
    std::string m_text;
    bool m_runtime_init{false};                  ///< the initial value is computed before `main` (stored zeros until then)
    std::shared_ptr<const Expr> m_table;         ///< an array or tuple of literals (nested ones too): written as program data, like a string
    std::string m_problem;                       ///< why the global cannot be defined (empty when it can)
};

/// The name of the function, without a declaration, that computes a module's run-time global initial values in dependency order.
inline constexpr const char* GLOBAL_INIT_FUNCTION = "__init_globals";

/// One variant of an enum and the types of its payload (empty for `Mode::Read`).
struct EnumVariantInfo {
    // 1. Member variables
    SymbolID m_name{INVALID_SYMBOL_ID};
    std::vector<TypeId> m_payload;
    int64_t m_value{0};                  ///< the variant's number: `Read = 2`, else the previous value + 1 (0 for the first)
};

/// An enum that some lowered code mentions (an instance, for a generic enum): a Named type whose variants are listed in declaration order.
/// `decl` is declared in `module`, or one of them is unknown (INVALID).
[[nodiscard]] inline bool same_module(const DeclNode* decl, SymbolID module) {
    return module == INVALID_SYMBOL_ID || decl == nullptr || decl->m_module == INVALID_SYMBOL_ID || decl->m_module == module;
}

struct EnumInfo {
    // 1. Member variables
    SymbolID m_name{INVALID_SYMBOL_ID};          ///< `Shape`, or `Maybe<i32>` for an instance of a generic enum
    const EnumDeclNode* m_decl{nullptr};
    std::vector<TypeId> m_args;                  ///< type arguments of an instance of a generic enum, one per type parameter
    TypeId m_underlying{NO_TYPE};        ///< `enum Mode: u8`: the integer type of the values; NO_TYPE when not written
    bool m_valued{false};                ///< the declaration wrote the underlying type or at least one explicit value
    std::vector<EnumVariantInfo> m_variants;

    // 2. Member functions
    /// True when no variant carries a payload: the values are plain tags and can be compared with `==` / `!=`.
    [[nodiscard]] bool is_plain() const {
        for (const EnumVariantInfo& variant : m_variants) {
            if (!variant.m_payload.empty()) return false;
        }
        return true;
    }
};

/// `@noalias` on one parameter: which one, and how many elements it covers (`m_count`, or the integer parameter `m_count_param`).
struct NoAliasParam {
    size_t m_param{0};
    size_t m_count_param{SIZE_MAX};
    uint64_t m_count{1};
};

struct Function {
    // 1. Member variables
    std::string m_name;                          ///< `f`, `Type::method`, or an instance such as `identity<i32>` / `Box<i32>::get`
    bool m_is_template{false};                   ///< a generic function (or method of a generic type): lowered once per instantiation, not itself
    bool m_is_instance{false};                   ///< one instantiation of a template: every module that needs it lowers its own copy
    bool m_is_private_copy{false};               ///< an async fn's copy for this module's callers: internal linkage
    bool m_is_lambda{false};                     ///< the body of a lambda: the parameters are followed by one local per captured variable (Local::m_capture)
    const FunctionDeclNode* m_decl{nullptr};
    uint8_t m_inline{0};                         ///< `@inline` on the declaration or the definition: 1 a hint, 2 `always`, 3 `never`
    std::vector<Local> m_locals;                 ///< parameters first (receiver, then parameters), then every `let`
    size_t m_param_count{0};
    std::vector<NoAliasParam> m_noalias;         ///< the `@noalias` parameters
    TypeId m_return{NO_TYPE};
    LocalId m_ctor_self{NO_LOCAL};               ///< a constructor: the object it builds (never dropped by the function itself; it is what the function returns)
    // An async fn (design-async.md 4.1): its locals live in its frame, and it is entered through `poll`, which returns m_poll.
    bool m_async{false};
    TypeId m_poll{NO_TYPE};                      ///< `Poll<T>` of the output (`Poll<()>` when it gives nothing)
    TypeId m_unit{NO_TYPE};                      ///< `()`: the value a future that gives nothing is ready with
    TypeId m_bool{NO_TYPE};                      ///< `bool`, for the state tests
    size_t m_ready{0};                           ///< the variants of Poll
    size_t m_pending{1};
    LocalId m_cx{NO_LOCAL};                      ///< `&Context` given to this poll
    LocalId m_state{NO_LOCAL};                   ///< `u32`: 0 not started, k waiting at the k-th suspension, 0xFFFFFFFF finished
                                                 ///< (with the high bit set: the frame is being dropped while in that state)
    std::vector<Stmt> m_cancel_start;            ///< what dropping a frame that never ran drops: its parameters
    std::vector<Stmt> m_body;
    bool m_lowered{false};
    std::string m_reason;                        ///< why it is not lowered (when !m_lowered)
    std::string_view m_reason_code;              ///< the reason's entry in docs/errors.md
    SourceSpan m_reason_span;
};

/// An error found while lowering that is the program's fault (not a construct HIR cannot express yet): a use of a moved value, a move out of a field, ...
struct Diagnostic {
    SourceSpan m_span;
    std::string m_message;
    std::string_view m_code;   ///< its entry in docs/errors.md
};

struct Module {
    // 1. Member variables
    TypeTable m_types;
    std::vector<Function> m_functions;         ///< the non-generic functions in declaration order, then the instantiations in the order they were requested
    std::vector<ClassInstance> m_instances;
    std::vector<EnumInfo> m_enums;             ///< the enums that the lowered code mentions, in order of first use
    std::vector<ClassInfo> m_classes;          ///< the classes and structs that the lowered code mentions, a class after the classes its fields hold
    std::vector<GlobalInfo> m_globals;         ///< the module-level variables that the lowered code mentions, in order of first use
    std::vector<Diagnostic> m_errors;          ///< errors of the program found by the drop pass (use after move, move out of a field, ...)
    bool m_contracts{true};                    ///< `@pre` / `@post` are checked (a debug build); a release build leaves them out

    // 2. Member functions
    [[nodiscard]] size_t lowered_count() const;
    [[nodiscard]] size_t template_count() const;
    [[nodiscard]] const ClassInstance* find_instance(SymbolID name) const;
    /// The enum or class `name` declared in `module`; INVALID matches any module (the name decides).
    [[nodiscard]] const EnumInfo* find_enum(SymbolID name, SymbolID module = INVALID_SYMBOL_ID) const;
    [[nodiscard]] const ClassInfo* find_class(SymbolID name, SymbolID module = INVALID_SYMBOL_ID) const;
    [[nodiscard]] const EnumInfo* find_enum(const Type& named) const { return find_enum(named.m_name, named.m_module); }
    [[nodiscard]] const ClassInfo* find_class(const Type& named) const { return find_class(named.m_name, named.m_module); }
    [[nodiscard]] const GlobalInfo* find_global(SymbolID name) const;
};

/// What the drop pass needs from the lowering, which owns the class declarations, the type context and the queue of instantiations.
class DropHost {
public:
    virtual ~DropHost() = default;

    /// The class (or instance of a generic class) a value type is, with its fields resolved; null for every other type.
    [[nodiscard]] virtual const ClassInfo* class_of(TypeId type) = 0;

    /// A call of the destructor of `class_type` on `address` (a `&class_type`); queues the instance of the destructor of a generic class.
    [[nodiscard]] virtual std::unique_ptr<Expr> destructor_call(TypeId class_type, std::unique_ptr<Expr> address, SourceSpan span) = 0;
};

/// Whether values of a type run code when they are dropped.
enum class DropKind : uint8_t {
    None,         ///< plain data: copying and forgetting it are the same
    Needs,        ///< a destructor of its own, or a field that needs one: the value has one owner and is dropped when that owner goes
    Unsupported   ///< holds such a value in a place the drop pass cannot handle yet (an optional, an enum payload)
};

/// Inserts the destructor calls of a function: at the end of every scope, before `return` / `break` / `continue`, and before a
/// droppable place is overwritten. Values of a type that needs dropping are moved, not copied: reading the whole variable
/// (passing it, returning it, binding it to another variable) moves it, and a later use of the old variable is an error.
class DropPass {
public:
    // 1. Constructors
    DropPass(Module& module, DropHost& host);
    ~DropPass();
    DropPass(const DropPass&) = delete;
    DropPass& operator=(const DropPass&) = delete;

    // 2. Member functions
    [[nodiscard]] DropKind kind_of(TypeId type);
    /// Rewrites the body of a lowered function; errors of the program go to Module::m_errors.
    void run(Function& fn);

    struct Impl;   ///< defined with the pass (Drops.cpp)

private:
    std::unique_ptr<Impl> m_impl;
};

/// A module that was checked before the one being lowered: its generic functions and classes are instantiated from its
/// declarations, and their bodies are lowered with its symbol table and the checker's results for them.
struct ModuleContext {
    const SymbolTablePass0* m_pass0{nullptr};
    const TypeCheckerPass2* m_checker{nullptr};
};

/// Lowers every function with a body that the checker accepted. Call only after `checker.check_module()` succeeded.
/// `imported` lists the modules checked earlier (the ones the module may import), for generics declared in them.
/// `contracts`: check `@pre` / `@post` (false in a release build).
[[nodiscard]] Module lower_module(const TypeCheckerPass2& checker, const SymbolTablePass0& pass0, std::span<const ModuleContext> imported = {},
                                  bool contracts = true);

/// Text form of the HIR, one function after another (what `--dump-hir` prints).
[[nodiscard]] std::string dump(const Module& module);

} // namespace fool::hir
