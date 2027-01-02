//
// Created by jmbab on 05-11-2026.
//

/**
 * @file AST.ixx
 * @brief Arena-allocated Abstract Syntax Tree (AST) definitions for Fool.
 */

module;

#include <vector>
#include <string>
#include <string_view>
#include <cstdint>
#include <optional>
#include <utility>

export module fool.ast;

import fool.common;
import fool.lexer;

export namespace fool {

/**
 * @enum ReceiverKind
 * @brief Specifies the parameter qualification of an explicit 'this' receiver method.
 */
enum class ReceiverKind {
    None,       ///< Free function
    ByValue,    ///< Consuming move receiver: 'this self'
    ByConstRef, ///< Read-only borrowed receiver: 'this &const self'
    ByMutRef,   ///< Mutable borrowed receiver: 'this &self' (default)
    Inherited,  ///< A method in an `impl` block that writes no receiver: the symbol table copies it from the declaration in the class
    Deduced     ///< 'this &auto self': read-only inside, and the result `&auto T` is `&T` for a mutable object and `&const T` otherwise
};

/**
 * @enum BindingKind
 * @brief Variable declaration and binding semantics in Fool.
 */
enum class BindingKind {
    Mutable,   ///< Declared with '=' (and 'var'): mutable variable
    Immutable, ///< Declared with 'const': Rust-like immutable binding
    Constx     ///< Declared with 'constx': C++ constexpr / Rust const compile-time constant
};

/**
 * @struct AttributeArg
 * @brief Key-value pair in an @target, @inline, or @extern directive.
 *        Positional arguments (e.g. the "C" in @extern("C", ...)) carry an invalid key.
 */
struct AttributeArg {
    // 1. Member variables
    SymbolID m_key{INVALID_SYMBOL_ID};
    std::string_view m_value; ///< Unquoted value text (string quotes are stripped)

    // 2. Constructors
    AttributeArg() = default;
    AttributeArg(SymbolID key, std::string_view value)
        : m_key(key), m_value(value) {}
};

/**
 * @class AttributeNode
 * @brief Compile-time directive node attached to declarations.
 */
class AttributeNode {
public:
    // 1. Member variables
    SymbolID m_name{INVALID_SYMBOL_ID};
    std::vector<AttributeArg> m_args;
    SourceSpan m_span;

    // 2. Constructors
    AttributeNode() = default;
    AttributeNode(SymbolID name, std::vector<AttributeArg> args, SourceSpan span)
        : m_name(name), m_args(std::move(args)), m_span(span) {}
};

/**
 * @class ASTNode
 * @brief Base AST node containing source location coordinates.
 * @details Nodes are arena allocated; Arena::create registers destructors of nodes that own
 *          heap memory (std::vector members), so they are released with the arena.
 */
class ASTNode {
public:
    // 1. Member variables
    SourceSpan m_span;

    // 2. Constructors & Destructor
    ASTNode() = default;
    virtual ~ASTNode() = default;
};

// ---------------------------------------------------------------------------------------------
// Types
// ---------------------------------------------------------------------------------------------

class TypeNode;
class ExprNode;

/**
 * @struct GenericArg
 * @brief One argument inside '<...>': a type (Atomic<u32>) or a named constant (Math<SIMD = true>).
 */
struct GenericArg {
    // 1. Member variables
    SymbolID m_name{INVALID_SYMBOL_ID}; ///< Set for 'NAME = value' arguments
    TypeNode* m_type{nullptr};          ///< Set for type arguments
    ExprNode* m_value{nullptr};         ///< Set for 'NAME = value' arguments
};

/**
 * @struct GenericParam
 * @brief One parameter inside a declaration's '<...>': 'T', 'T: Bound' or 'SIMD: bool = false'.
 */
struct GenericParam {
    // 1. Member variables
    SymbolID m_name{INVALID_SYMBOL_ID};
    TypeNode* m_constraint{nullptr};    ///< Interface bound or constant type
    ExprNode* m_default{nullptr};
    TypeNode* m_default_type{nullptr};  ///< `A: Allocator = Global`: the type used when the argument is left out
    bool m_pack{false};                 ///< `Ts...` / `Ts: Bound...`: a type pack, one type per value of the function's pack parameter
};

enum class TypeNodeKind : uint8_t {
    Path,      ///< u32, std::core::Span<T>
    Pointer,   ///< *T / *const T
    Reference, ///< &T / &const T
    Never,     ///< !
    Optional,  ///< T? (m_inner = T): a value that may be `null`
    Function,  ///< fn(A, B) -> R (m_param_types, m_inner = R; nullptr means void): a function or lambda value
    TypeOf,    ///< @type_of(expr) / @ref_type_of(expr) (m_expr, m_keep_ref): the type of an expression that is never evaluated
    Intrinsic, ///< @remove_ref<T>, @remove_const<T>, @pointee<T>, @result_of<F, A...>, @if_type<(cond), A, B>: m_path = {name}, m_generic_args
    Tuple,     ///< (A, B) / (A,): m_param_types are the elements; m_is_const marks `@c(A, B)`, the tuple laid out in C order
    Array      ///< [T; N]: m_inner is the element type, m_expr the length (a constant expression, worked out into m_array_length)
};

/**
 * @class TypeNode
 * @brief Parsed type expression.
 */
class TypeNode : public ASTNode {
public:
    // 1. Member variables
    TypeNodeKind m_kind{TypeNodeKind::Path};
    SymbolID m_home{INVALID_SYMBOL_ID};  ///< Path written by a macro template of another module: that module, where the type is looked up first
    bool m_is_const{false};              ///< '*const' / '&const'; on a Function: `@extern("C") fn(...)`, a C function pointer
    bool m_is_auto{false};               ///< '&auto T' (return type of a 'this &auto self' method): the constness of the receiver decides
    std::vector<SymbolID> m_path;        ///< Path segments (Path only)
    std::vector<GenericArg> m_generic_args;
    TypeNode* m_inner{nullptr};          ///< Pointee / referent (Pointer, Reference), wrapped type (Optional), result (Function)
    std::vector<TypeNode*> m_param_types; ///< Parameter types (Function only)
    ExprNode* m_expr{nullptr};           ///< TypeOf: the expression whose type this is; Array: the length; Path: `Ts[i]`'s index, one type of a type pack
    bool m_keep_ref{false};              ///< TypeOf: `@ref_type_of`, the exact type (a place is `&T` / `&const T`); else references are removed
    bool m_is_simd{false};               ///< Array: written `Simd<T, N>` or `Mask<N>`: the same layout as `[T; N]`, computed on lane by lane
    uint64_t m_array_length{0};          ///< Array: N, once the module the type is written in has evaluated m_expr (resolve_type_paths); 0 before
    SymbolID m_decl_module{INVALID_SYMBOL_ID}; ///< Path naming a class, struct or enum: the module that declares it, resolved in the
                                               ///< module the type is written in (resolve_type_paths), so an importer never re-resolves it

    // 2. Constructors
    TypeNode() = default;
    explicit TypeNode(TypeNodeKind kind) : m_kind(kind) {}

    // 3. Member functions
    [[nodiscard]] bool is_const_view() const {
        return (m_kind == TypeNodeKind::Pointer || m_kind == TypeNodeKind::Reference) && m_is_const;
    }
    [[nodiscard]] bool is_view() const {
        return m_kind == TypeNodeKind::Pointer || m_kind == TypeNodeKind::Reference;
    }
};

// ---------------------------------------------------------------------------------------------
// Expressions
// ---------------------------------------------------------------------------------------------

class ExprNode : public ASTNode {};

class IntegerLiteralExpr : public ExprNode {
public:
    // 1. Member variables
    int64_t m_value{0};      ///< the value, or its low 64 bits (read as unsigned) when `m_high` is not 0
    uint64_t m_high{0};      ///< bits 64..127 of a literal above 2^64 - 1, which only `i128` and `u128` hold
    bool m_is_char{false};   ///< written `'x'`: the Unicode scalar value, `u32` unless its context asks for another integer type

    // 2. Constructors
    explicit IntegerLiteralExpr(int64_t val) : m_value(val) {}
};

class FloatLiteralExpr : public ExprNode {
public:
    // 1. Member variables
    double m_value{0.0};

    // 2. Constructors
    explicit FloatLiteralExpr(double val) : m_value(val) {}
};

class StringLiteralExpr : public ExprNode {
public:
    // 1. Member variables
    std::string_view m_value; ///< Interned text including the surrounding quotes, and the prefix `u8` of a UTF-8 literal (`u8"..."`)

    // 2. Constructors
    explicit StringLiteralExpr(std::string_view val) : m_value(val) {}
};

class BooleanLiteralExpr : public ExprNode {
public:
    // 1. Member variables
    bool m_value{false};

    // 2. Constructors
    explicit BooleanLiteralExpr(bool val) : m_value(val) {}
};

/// `null`: the empty optional.
class NullLiteralExpr : public ExprNode {
public:
    NullLiteralExpr() = default;
};

class IdentifierExpr : public ExprNode {
public:
    // 1. Member variables
    SymbolID m_identifier{INVALID_SYMBOL_ID};
    SymbolID m_home{INVALID_SYMBOL_ID};   ///< written by a macro template of another module: that module, where the name is looked up first

    // 2. Constructors
    explicit IdentifierExpr(SymbolID id) : m_identifier(id) {}
};

/**
 * @class PathExpr
 * @brief Qualified expression path: ffi::wait, MemoryOrder::SeqCst, Atomic<u32>::new.
 */
class PathExpr : public ExprNode {
public:
    // 1. Member variables
    std::vector<SymbolID> m_segments;
    std::vector<GenericArg> m_generic_args; ///< Generic arguments, written after the segment `m_generic_at`
    uint32_t m_generic_at{0};               ///< the segment the generic arguments follow (`kit::Stack<i32>::of`: 1, `Box<i32>::make`: 0)
    SymbolID m_decl_module{INVALID_SYMBOL_ID};  ///< set when an import prefix was removed (`kit::Stack::of` -> `Stack::of`): the module of the type
    SymbolID m_home{INVALID_SYMBOL_ID};         ///< written by a macro template of another module: that module, where the first segment is looked up first

    // 2. Constructors
    PathExpr() = default;
};

class UnaryExpr : public ExprNode {
public:
    // 1. Member variables
    TokenKind m_op{TokenKind::Invalid}; ///< Bang, Tilde, Minus, Ampersand (address-of), Star (dereference), PlusPlus, MinusMinus
    ExprNode* m_operand{nullptr};
    bool m_postfix{false};              ///< `x++` / `x--` (its value is the old one); `++x` / `--x` give the new one

    // 2. Constructors
    UnaryExpr(TokenKind op, ExprNode* operand) : m_op(op), m_operand(operand) {}
};

class BinaryExpr : public ExprNode {
public:
    // 1. Member variables
    TokenKind m_op{TokenKind::Invalid}; ///< Equal means assignment
    ExprNode* m_lhs{nullptr};
    ExprNode* m_rhs{nullptr};

    // 2. Constructors
    BinaryExpr(TokenKind op, ExprNode* l, ExprNode* r)
        : m_op(op), m_lhs(l), m_rhs(r) {}
};

/// Which cast spelling produced a CastExpr.
enum class CastKind : uint8_t {
    Unchecked,   ///< `expr as T`: unchecked, C-style conversion (kept for FFI and low-level code)
    Static,      ///< `@static_cast<T>(expr)`: value-preserving numeric / pointer-qualification conversion
    Dynamic,     ///< `@dynamic_cast<*T>(expr)`: checked downcast of an interface view, null on mismatch
    Reinterpret, ///< `@reinterpret_cast<T>(expr)`: pointer <-> pointer / pointer-sized integer, never drops const
    Bit,         ///< `@bit_cast<T>(expr)`: reinterpret the object representation of a same-sized value
    Try,         ///< `expr as? T`: a number to another number type, `T?`; null when the value does not convert exactly
    Must         ///< `expr as! T`: a number to another number type, `T`; the program stops when the value does not convert exactly
};

class CastExpr : public ExprNode {
public:
    // 1. Member variables
    ExprNode* m_operand{nullptr};
    TypeNode* m_target{nullptr};
    CastKind m_cast_kind{CastKind::Unchecked};

    // 2. Constructors
    CastExpr(ExprNode* operand, TypeNode* target, CastKind kind = CastKind::Unchecked)
        : m_operand(operand), m_target(target), m_cast_kind(kind) {}
};

class MemberExpr : public ExprNode {
public:
    // 1. Member variables
    ExprNode* m_object{nullptr};
    SymbolID m_member{INVALID_SYMBOL_ID};
    std::vector<GenericArg> m_generic_args;   ///< `r.collect<Vec<i32>>()`: the method's own type arguments, written at the call

    // 2. Constructors
    MemberExpr(ExprNode* object, SymbolID member) : m_object(object), m_member(member) {}
};

/**
 * @class SpreadExpr
 * @brief `args...` as the last argument of a call: the values of a pack, passed on one by one.
 */
class SpreadExpr : public ExprNode {
public:
    // 1. Member variables
    ExprNode* m_operand{nullptr};

    // 2. Constructors
    explicit SpreadExpr(ExprNode* operand) : m_operand(operand) {}
};

class IndexExpr : public ExprNode {
public:
    // 1. Member variables
    ExprNode* m_base{nullptr};
    ExprNode* m_index{nullptr};

    // 2. Constructors
    IndexExpr(ExprNode* base, ExprNode* index) : m_base(base), m_index(index) {}
};

/**
 * @struct CallArg
 * @brief Argument at a call site, optionally labeled for named argument binding.
 */
struct CallArg {
    // 1. Member variables
    SymbolID m_label{INVALID_SYMBOL_ID}; ///< e.g. "width:" in draw_box(width: 100)
    ExprNode* m_expr{nullptr};
    SourceSpan m_span;

    // 2. Constructors
    CallArg() = default;
    CallArg(SymbolID label, ExprNode* expr) : m_label(label), m_expr(expr) {}
};

class CallExpr : public ExprNode {
public:
    // 1. Member variables
    ExprNode* m_callee{nullptr};
    std::vector<CallArg> m_args;
    bool m_range_literal{false};   ///< `a..b` / `a..=b` written as a value: the parser made it `range(a, b)` / `rangeInclusive(a, b)`

    // 2. Constructors
    CallExpr() = default;
};

/**
 * @class IntrinsicCallExpr
 * @brief Intrinsic invocation: reflection such as &field_count(T), or a query of a type such as @size_of<T>().
 * Some syntax is held as an intrinsic whose name cannot be written: `(a, b)` is `tuple`, `{ a, b }` is `{}`,
 * `c ? a : b` is `?:` (its arguments: the condition and the two sides) and `opt!` is `!` (one argument).
 */
class IntrinsicCallExpr : public ExprNode {
public:
    // 1. Member variables
    SymbolID m_name{INVALID_SYMBOL_ID};
    TypeNode* m_type{nullptr};   ///< `@size_of<T>()` and `@align_of<T>()`: the type asked about
    std::vector<ExprNode*> m_args;
    bool m_grouped{false};       ///< written inside parentheses: `(a ? b : c)` may be a side of another `?:`

    // 2. Constructors
    IntrinsicCallExpr() = default;
};

struct FieldInit {
    // 1. Member variables
    SymbolID m_name{INVALID_SYMBOL_ID};
    ExprNode* m_value{nullptr};
    SourceSpan m_span;
};

class StructLiteralExpr : public ExprNode {
public:
    // 1. Member variables
    TypeNode* m_type{nullptr};
    std::vector<FieldInit> m_fields;    ///< `Type { .a = 1, .b = 2 }`: the fields by name
    std::vector<ExprNode*> m_values;    ///< `Type { 1, 2 }`: the values, in order (the same nodes as the arguments of m_list)
    ExprNode* m_list{nullptr};          ///< `Type { 1, 2 }` and `Type {}`: the call `Type::~From(...)` of the list constructor. The type decides:
                                        ///< with `ctor ~From<InitList<T>>` the braces are this list, else the values fill the fields in order

    // 2. Constructors
    StructLiteralExpr() = default;
};

// ---------------------------------------------------------------------------------------------
// Statements
// ---------------------------------------------------------------------------------------------

class DeclNode;

class StmtNode : public ASTNode {};

class ReturnStmt : public StmtNode {
public:
    // 1. Member variables
    ExprNode* m_value{nullptr};

    // 2. Constructors
    ReturnStmt() = default;
    explicit ReturnStmt(ExprNode* val) : m_value(val) {}
};

class ExprStmt : public StmtNode {
public:
    // 1. Member variables
    ExprNode* m_expr{nullptr};

    // 2. Constructors
    ExprStmt() = default;
    explicit ExprStmt(ExprNode* expr) : m_expr(expr) {}
};

class DeclStmt : public StmtNode {
public:
    // 1. Member variables
    DeclNode* m_decl{nullptr};

    // 2. Constructors
    DeclStmt() = default;
    explicit DeclStmt(DeclNode* decl) : m_decl(decl) {}
};

class BlockStmt : public StmtNode {
public:
    // 1. Member variables
    std::vector<StmtNode*> m_statements;

    // 2. Constructors
    BlockStmt() = default;
};

/**
 * @class PackForStmt
 * @brief `@for (x in args) { ... }`: the body once per value of the pack `args`, with `x` that value (its own type each time). It
 *        is not a loop: the copies follow each other in the instance of the generic, and `break` / `continue` belong to an
 *        enclosing loop. m_statements is the body.
 */
class PackForStmt : public BlockStmt {
public:
    // 1. Member variables
    SymbolID m_var{INVALID_SYMBOL_ID};
    SymbolID m_pack{INVALID_SYMBOL_ID};
    SourceSpan m_pack_span;

    // 2. Constructors
    PackForStmt() = default;
};

class IfStmt : public StmtNode {
public:
    // 1. Member variables
    ExprNode* m_condition{nullptr};
    BlockStmt* m_then{nullptr};
    StmtNode* m_else{nullptr}; ///< nullptr, a BlockStmt, or a chained IfStmt

    // 2. Constructors
    IfStmt() = default;
};

class WhileStmt : public StmtNode {
public:
    // 1. Member variables
    ExprNode* m_condition{nullptr};
    BlockStmt* m_body{nullptr};

    // 2. Constructors
    WhileStmt() = default;
};

/// `for (init; condition; step) { body }`, all three header parts optional. The type, the starting value and the
/// step are written out by the programmer: `for (var i: usize = 0; i < n; i = i + 1)`.
/// The form of a `for (x in v)` loop. The parser writes such a loop as a walk with an iterator (`var it = v.iter();`); the form
/// tells the checker which iterator the walk may use and what it may do with the elements.
enum class ForEachForm : uint8_t {
    None,        ///< an ordinary `for (init; condition; step)`
    Copy,        ///< `for (x in v)`: a mutable copy of each element
    ConstCopy,   ///< `for (const x in v)`: an immutable copy
    Ref,         ///< `for (&x in v)` / `for (x: &auto in v)`: changes the elements, needs the mutable `iter()`
    ConstRef,    ///< `for (&const x in v)` / `for (x: &const auto in v)`: a read-only reference
    Range,       ///< `for (i in a..b)` / `for (i in a..=b)`: counts up, no iterator (see Parser::parse_for_range)
};

class ForStmt : public StmtNode {
public:
    // 1. Member variables
    StmtNode* m_init{nullptr};        ///< a declaration (`var i: usize = 0;`) or an expression statement; scoped to the loop
    ExprNode* m_condition{nullptr};   ///< nullptr: loop until `break` / `return`
    ExprNode* m_step{nullptr};        ///< runs after every iteration, also after `continue`
    BlockStmt* m_body{nullptr};
    ForEachForm m_each{ForEachForm::None};   ///< a `for (x in v)` loop written as a walk: `m_init` is `var it = v.iter();`
    // The same loop over a sequence (a view, or a value with `next() -> T?` and no `iter()`), which the checker puts in place of the
    // walk when it finds one: `m_init` becomes `var it = v;`, no condition, and the body starts `var n = it.next();`,
    // `if (n == null) { break; }`, then the element's declaration with `n` as its value.
    StmtNode* m_seq_init{nullptr};
    StmtNode* m_seq_next{nullptr};
    StmtNode* m_seq_stop{nullptr};
    ExprNode* m_seq_element{nullptr};

    // 2. Constructors
    ForStmt() = default;
};

struct MatchArm;

/// A name bound by a `match` arm: `r` in `Shape::Circle(r)`; `_` binds nothing. Or a pattern inside the pattern
/// (`Some(Shape::Circle(r))`, `Token::Num(0)`): then `m_nested` holds it (only its pattern fields are used).
struct MatchBinding {
    // 1. Member variables
    SymbolID m_name{INVALID_SYMBOL_ID};
    bool m_ignored{false};
    MatchArm* m_nested{nullptr};
    SourceSpan m_span;
};

/// One arm of a `match`: `Enum::Variant` or `Enum::Variant(a, _, c)` or `_`, then `=>` and a block (statement form)
/// or an expression (expression form).
/// One value a scalar pattern accepts: `3`, `'a'`, `true`, `-1`, a string, or a range `1..=5` / `1..5` (`m_high` set).
struct MatchAlternative {
    // 1. Member variables
    ExprNode* m_low{nullptr};
    ExprNode* m_high{nullptr};      ///< the end of a range; null for a single value
    bool m_inclusive{false};        ///< `..=`
};

struct MatchArm {
    // 1. Member variables
    std::vector<SymbolID> m_path;            ///< `Shape`, `Circle`; empty for the wildcard
    std::vector<MatchAlternative> m_alternatives;   ///< scalar pattern: `1 | 2 | 10..=20` (a match on a number, char, bool or string)
    SymbolID m_binding{INVALID_SYMBOL_ID};   ///< scalar pattern: a lone name that takes the whole value (`n if n > 3 =>`)
    ExprNode* m_guard{nullptr};              ///< `if condition` after the pattern: the arm runs only when it holds
    bool m_wildcard{false};
    bool m_has_bindings{false};              ///< parentheses were written (possibly empty)
    std::vector<MatchBinding> m_bindings;
    std::vector<MatchArm*> m_others;         ///< `Mode::Read | Mode::Write`: the variants after the first (only their pattern fields are used)
    BlockStmt* m_body{nullptr};              ///< statement form
    ExprNode* m_value{nullptr};              ///< expression form: the arm's result
    SourceSpan m_span;
};

/// `match value { Shape::Circle(r) => { ... } Shape::Empty => { ... } _ => { ... } }`: runs the first arm whose
/// variant the value holds, with the payload bound to the arm's names. A statement; see `MatchExpr` for the value form.
class MatchStmt : public StmtNode {
public:
    // 1. Member variables
    ExprNode* m_subject{nullptr};
    std::vector<MatchArm> m_arms;

    // 2. Constructors
    MatchStmt() = default;
};

/// `const a = match shape { Shape::Circle(r) => r * 2.0, Shape::Empty => 0.0, _ => 1.0 };`: the value of the arm whose
/// variant the subject holds. Every arm gives an expression (`m_value`) and the arms must agree on one type.
class MatchExpr : public ExprNode {
public:
    // 1. Member variables
    ExprNode* m_subject{nullptr};
    std::vector<MatchArm> m_arms;

    // 2. Constructors
    MatchExpr() = default;
};

class BreakStmt : public StmtNode {};
class ContinueStmt : public StmtNode {};

enum class ConstraintKind : uint8_t {
    Ruleset,     ///< `Hashable<T>`: a ruleset (or an interface) applied to types: m_name, m_args
    Implements,  ///< `T: Shape`: the type has an `impl` of the interface, or meets the ruleset: m_type, m_name, m_args (extra arguments)
    Expr,        ///< `(N > 0)`, `(@size_of<T>() <= 16)`: a constant `bool` expression: m_expr
    And,         ///< m_lhs && m_rhs
    Or,          ///< m_lhs || m_rhs
    Not          ///< !m_lhs
};

/**
 * @class ConstraintNode
 * @brief A condition on types, checked when a generic is instantiated: `requires Key<T> && !Pointer<T>`, `ruleset Key<T> = ...`,
 *        `@if Hashable<T> { ... }`.
 */
class ConstraintNode : public ASTNode {
public:
    // 1. Member variables
    ConstraintKind m_kind{ConstraintKind::Ruleset};
    SymbolID m_name{INVALID_SYMBOL_ID};
    std::vector<GenericArg> m_args;
    TypeNode* m_type{nullptr};
    ExprNode* m_expr{nullptr};
    ConstraintNode* m_lhs{nullptr};
    ConstraintNode* m_rhs{nullptr};
    bool m_each{false};   ///< `Implements<Ts, Shape>...`: holds for every type of the pack it names

    // 2. Constructors
    ConstraintNode() = default;
    explicit ConstraintNode(ConstraintKind kind) : m_kind(kind) {}
};

/**
 * @struct ConditionalBranch
 * @brief Represents a branch in a compile-time @if, @elif, or @else directive inside a function.
 */
struct ConditionalBranch {
    // 1. Member variables
    ExprNode* m_condition{nullptr};  ///< nullptr for @else
    ConstraintNode* m_constraint{nullptr};   ///< `@if Hashable<T> { ... }`: decided when the generic is instantiated (m_condition is then nullptr)
    std::vector<StmtNode*> m_body;   ///< Statements inside this branch

    // 2. Constructors
    ConditionalBranch() = default;
    ConditionalBranch(ExprNode* cond, std::vector<StmtNode*> body)
        : m_condition(cond), m_body(std::move(body)) {}
};

/**
 * @class ConditionalStmt
 * @brief Compile-time conditional branch inside function bodies (@if (...) { ... } @elif (...) { ... } @else { ... }).
 * Zero runtime overhead; inactive branches are pruned before type checking.
 */
class ConditionalStmt : public StmtNode {
public:
    // 1. Member variables
    std::vector<ConditionalBranch> m_branches;

    // 2. Constructors
    ConditionalStmt() = default;
};

// ---------------------------------------------------------------------------------------------
// Declarations
// ---------------------------------------------------------------------------------------------

/**
 * @class DeclNode
 * @brief Base class for declarations with attached attributes and target activation flags.
 */
class DeclNode : public ASTNode {
public:
    // 1. Member variables
    std::vector<AttributeNode> m_attributes;
    bool m_is_active{true};                 ///< Cleared during Pass 0 if @target / @if prunes it
    SymbolID m_module{INVALID_SYMBOL_ID};   ///< 'module' section this declaration appeared in
    bool m_is_pub{false};                   ///< written `pub`, or inside a `pub namespace`: visible outside its file unit
    bool m_is_mod{false};                   ///< written `mod` (or inside a `mod namespace`): visible in every file of its module
    bool m_is_pkg{false};                   ///< written `pkg` (or inside a `pkg namespace`): visible in every module of its package
    SymbolID m_namespace{INVALID_SYMBOL_ID};///< qualified name (`a::b`) of the enclosing `namespace`, INVALID at the top level
    std::string_view m_file;                ///< Interned path of the defining file (set by the driver / module graph)

    // 2. Constructors
    DeclNode() = default;
};

/**
 * @struct ConditionalDeclBranch
 * @brief Represents a branch in a top-level compile-time declaration block (@if (cond) { ... } @else { ... }).
 */
struct ConditionalDeclBranch {
    // 1. Member variables
    ExprNode* m_condition{nullptr}; ///< nullptr for @else
    std::vector<DeclNode*> m_declarations;

    // 2. Constructors
    ConditionalDeclBranch() = default;
    ConditionalDeclBranch(ExprNode* cond, std::vector<DeclNode*> decls)
        : m_condition(cond), m_declarations(std::move(decls)) {}
};

/**
 * @class ConditionalDeclBlock
 * @brief Top-level compile-time conditional (@if cond decl  |  @if cond { decls } @elif ... @else { ... }).
 */
class ConditionalDeclBlock : public DeclNode {
public:
    // 1. Member variables
    std::vector<ConditionalDeclBranch> m_branches;

    // 2. Constructors
    ConditionalDeclBlock() = default;
};

/**
 * @struct ImportArg
 * @brief Compile-time template argument passed into a parameterized module import (#import mod<A = 10, B = true>;).
 */
struct ImportArg {
    // 1. Member variables
    SymbolID m_name{INVALID_SYMBOL_ID};
    ExprNode* m_value{nullptr};
    SourceSpan m_span;

    // 2. Constructors
    ImportArg() = default;
    ImportArg(SymbolID name, ExprNode* val) : m_name(name), m_value(val) {}
};

/// Where an import path starts.
enum class ImportRoot : uint8_t {
    Relative,   ///< `a:b`        next to the importing file
    Std,        ///< `@std:a`     the standard library
    Src,        ///< `@src:a`     the `src` folder of the project
    Lib,        ///< `@lib:a`     the `lib` folder of the library or package
    Sup,        ///< `@sup:a`     the folder above the importing file's (repeat for more)
    Pack,       ///< `@pack:name:a` an installed package
    Drive,      ///< `:c:a`       a drive path
    Part        ///< `[name]`     a part of the importing file's own module (`m_segments` holds the part's name)
};

/**
 * @class ImportDeclNode
 * @brief Import directive: `#import @std:core;`, `#import {a, b} from @src:net:http<TLS = 1>;`, `pub #import ...;`.
 * @details The path names a file (`a:b` is `a/b` with any of `.fo`, `.fl`, `.fex`) or, when no such file exists, a folder.
 *          `m_module_path` holds the path as written (for messages); the structured form is in the other members.
 */
class ImportDeclNode : public DeclNode {
public:
    // 1. Member variables
    SymbolID m_module_path{INVALID_SYMBOL_ID};   ///< the path as written, e.g. `@std:core`
    ImportRoot m_root{ImportRoot::Relative};
    uint32_t m_up{0};                            ///< Sup: how many folders up
    SymbolID m_pack{INVALID_SYMBOL_ID};          ///< Pack: the package name
    SymbolID m_drive{INVALID_SYMBOL_ID};         ///< Drive: the drive letter
    std::vector<SymbolID> m_segments;            ///< the folders and file after the root
    bool m_selective{false};                     ///< `{a, b} from path`
    std::vector<SymbolID> m_names;               ///< the names in braces
    std::vector<SymbolID> m_aliases;             ///< `as {x, y}`: the name the file uses for m_names[i]; INVALID where there is none (m_aliases[i] is always present)
    bool m_star{false};                          ///< `* from path`: every `pub` name, unqualified
    SymbolID m_prefix{INVALID_SYMBOL_ID};        ///< `path as p`: the prefix this file writes for the import (INVALID: the default one)
    std::vector<ImportArg> m_template_args;

    // 2. Constructors
    ImportDeclNode() = default;
    explicit ImportDeclNode(SymbolID path) : m_module_path(path) {}
    ImportDeclNode(SymbolID path, std::vector<ImportArg> args)
        : m_module_path(path), m_template_args(std::move(args)) {}
};

/**
 * @class TypeAliasDeclNode
 * @brief `type Grid = Vec<Vec<f64>>;`, `type Table<V> = HashMap<String, V>;`: a transparent alias. Every `Path` type that names
 *        it is replaced by its type (the parameters by the arguments) when the module's types are resolved.
 */
class TypeAliasDeclNode : public DeclNode {
public:
    SymbolID m_name{INVALID_SYMBOL_ID};
    std::vector<GenericParam> m_type_params;
    TypeNode* m_type{nullptr};
    TypeAliasDeclNode() = default;
};

/**
 * @class UseDeclNode
 * @brief `use sh::volume;`, `use sh::volume as vol;`, `use sh::*;`, `pub use ...;`: names an imported module's names without
 *        their prefix. It loads nothing: the path starts with the prefix of an `#import` of the module.
 */
class UseDeclNode : public DeclNode {
public:
    std::vector<SymbolID> m_path;             ///< `sh::volume` -> {sh, volume}; with `*`, only the prefix
    bool m_star{false};                       ///< `use sh::*;`
    SymbolID m_alias{INVALID_SYMBOL_ID};      ///< `as vol`
    UseDeclNode() = default;
};

/**
 * @class VarDeclNode
 * @brief Represents a variable declaration, immutable binding, or compile-time constant.
 */
class VarDeclNode : public DeclNode {
public:
    // 1. Member variables
    SymbolID m_name{INVALID_SYMBOL_ID};
    TypeNode* m_type{nullptr};
    ExprNode* m_initializer{nullptr};
    BindingKind m_kind{BindingKind::Mutable};
    bool m_read_only_view{false};   ///< the reference it holds is read-only whatever the initializer gives (`for (&const x in v)`)
    bool m_str_param{false};        ///< written by `#str NAME = "text";`: a private string constant that `-D NAME=...` may replace
    // The hidden `<take N>` variable of a structured binding (checked by the checker):
    int m_take_arity{-1};                   ///< `var (a, _, c) = t;`: how many elements are named (-1: not a tuple binding)
    std::vector<SymbolID> m_take_fields;    ///< `var { x, y: b } = p;`: the fields taken (empty: not a struct binding)
    bool m_take_rest{false};                ///< `var { x, .. } = p;`: the other fields are not wanted

    // 2. Constructors
    VarDeclNode() = default;
    VarDeclNode(SymbolID name, TypeNode* type, ExprNode* init, BindingKind kind)
        : m_name(name), m_type(type), m_initializer(init), m_kind(kind) {}
};

struct ParameterDecl {
    // 1. Member variables
    SymbolID m_name{INVALID_SYMBOL_ID};
    TypeNode* m_type{nullptr};
    ExprNode* m_default_value{nullptr}; ///< Supports middle and trailing defaults
    SourceSpan m_span;
    bool m_is_pub{false};               ///< class / struct fields: written `pub` (or a struct field without `priv` / `mod`)
    bool m_is_mod{false};               ///< class / struct fields: written `mod`, visible in every file of the module
    bool m_is_pkg{false};               ///< class / struct fields: written `pkg`, visible in every module of the package
    bool m_is_const{false};             ///< function parameters: written `const name: T` (the parameter cannot be assigned)
    ConstraintNode* m_where{nullptr};   ///< class / struct fields: `cache: u64 where Hashable<T>;` exists only in the instances that meet it
    bool m_pack{false};                 ///< function parameters: `args: Ts...`, the values of the type pack `Ts` (always the last parameter)
    bool m_is_mut{false};               ///< class / struct fields: written `mut`, changeable through a const object (a lock, a cache)
    bool m_noalias{false};              ///< function parameters: written `@noalias name: *T` (nothing else reaches its data during the call)
    SymbolID m_noalias_count{INVALID_SYMBOL_ID};   ///< `@noalias(n)`: the element count, a parameter's name or a number

    // 2. Constructors
    ParameterDecl() = default;
    ParameterDecl(SymbolID name, TypeNode* type, ExprNode* default_val = nullptr)
        : m_name(name), m_type(type), m_default_value(default_val) {}
};

struct ReceiverDecl {
    // 1. Member variables
    ReceiverKind m_kind{ReceiverKind::None};
    SymbolID m_self_name{INVALID_SYMBOL_ID};
    bool m_noalias{false};   ///< `@noalias this &self`

    // 2. Constructors
    ReceiverDecl() = default;
    ReceiverDecl(ReceiverKind kind, SymbolID self_name)
        : m_kind(kind), m_self_name(self_name) {}
};

/// `@pre(cond)` / `@post(cond)` after a function's signature: a condition its callers promise (`@pre`) or the function promises
/// (`@post`, where `result` is the value returned). A debug build checks them in the function's body and stops the program with
/// the condition's text when one fails; a release build skips them.
struct ContractClause {
    // 1. Member variables
    bool m_post{false};
    ExprNode* m_condition{nullptr};
    std::string_view m_text;   ///< the condition as written
    SourceSpan m_span;
};

class FunctionDeclNode : public DeclNode {
public:
    // 1. Member variables
    SymbolID m_name{INVALID_SYMBOL_ID};
    SymbolID m_owner{INVALID_SYMBOL_ID};        ///< 'Owner' in `fn Owner::name(...)`
    std::vector<GenericArg> m_owner_args;       ///< `fn Owner<T>::name` / `fn Owner<SIMD = true>::name`
    std::vector<GenericParam> m_type_params;    ///< `fn name<T>(...)`
    bool m_is_async{false};                     ///< Lowers to a poll-based state machine
    bool m_c_variadic{false};                   ///< `@extern fn printf(fmt: *const u8, ...)` in a .fex file: C's own variadic arguments
    bool m_is_virtual{false};                   ///< `virtual fn` in a class body: opts into run-time dispatch (checked only, no code yet)
    bool m_is_override{false};                  ///< `override fn`: overrides a `virtual` method of a base class
    bool m_is_shadow{false};                    ///< `shadow fn`: hides a non-virtual method of a base class on purpose
    bool m_is_final{false};                     ///< `override final fn`: ends the chain of overrides
    bool m_is_constx{false};                    ///< `constx fn`: an ordinary function that may also run inside the compiler (constant expressions, macros)
    bool m_has_body{false};                     ///< false for interface declarations ending in ';'
    bool m_is_forward{false};                   ///< `fn f(a: i32) = g(a, 1);`: the body is that one call (`return g(a, 1);`), always inlined
    bool m_is_ctor{false};                      ///< `ctor name(this &out self, ...)`: builds a value of the owner, the result type is the owner
    bool m_is_dtor{false};                      ///< `dtor(this &self)`: runs when a value of the owner is dropped
    SymbolID m_ctor_self{INVALID_SYMBOL_ID};    ///< a constructor: the name of the object under construction (`self`)
    ReceiverDecl m_receiver;
    std::vector<ParameterDecl> m_params;
    TypeNode* m_return_type{nullptr};           ///< nullptr means void
    ConstraintNode* m_where{nullptr};           ///< `requires Comparable<T>`: callable only when it holds (a method of a generic type exists only then)
    std::vector<StmtNode*> m_body;
    std::vector<ContractClause> m_contracts;    ///< `@pre(...)` / `@post(...)`; a definition takes those of its declaration
    bool m_contracts_applied{false};            ///< the body already checks them (SymbolTablePass0::apply_contracts)

    // 2. Constructors
    FunctionDeclNode() = default;
};

/// One name in a `capture=[a, b]` list.
struct CaptureName {
    SymbolID m_name{INVALID_SYMBOL_ID};
    SourceSpan m_span;
};

/**
 * @class LambdaExpr
 * @brief `(x: i32) -> i32 { ... }` and the trailing block of `task(capture=[a, b]) { ... }`.
 * @details The signature and body live in a synthesized function node (named `<lambda>`, never registered in the
 *          symbol table). The body may only use its parameters, its own locals, the listed captures and
 *          program-wide functions, types and constants.
 */
class LambdaExpr : public ExprNode {
public:
    // 1. Member variables
    FunctionDeclNode* m_function{nullptr};
    std::vector<CaptureName> m_captures;
    bool m_has_capture_list{false};   ///< `capture=[...]` was written (possibly empty)
    bool m_is_trailing{false};        ///< the block after a call's `)`, passed as its last argument
    bool m_is_returned{false};        ///< the value of a `return`: untyped parameters take the function's result type
    const TypeNode* m_declared_type{nullptr}; ///< `const f: fn(i32) -> i32 = (x) => ...`: the declared type untyped parameters take

    // 2. Constructors
    LambdaExpr() = default;
};

/// The type of a lambda parameter written without one (`(x) => x + 1`, `(*x) => ...`), or the result of `(x) => expr` without
/// `-> R`: a path `<infer N>` / `<infer result>` that names nothing. The checker and the lowering give it the type the place the
/// lambda is written expects (a parameter of function type, a declared variable, a function's result).
[[nodiscard]] inline bool is_inferred_type(const TypeNode* type) {
    return type != nullptr && type->m_kind == TypeNodeKind::Path && type->m_path.size() == 1 && type->m_generic_args.empty() &&
           StringInterner::get().resolve(type->m_path.front()).starts_with("<infer ");
}

/// Whether a parameter or the result of a lambda's function has an inferred type.
[[nodiscard]] inline bool has_inferred_types(const FunctionDeclNode* fn) {
    if (fn == nullptr) return false;
    if (is_inferred_type(fn->m_return_type)) return true;
    for (const ParameterDecl& param : fn->m_params) {
        if (is_inferred_type(param.m_type)) return true;
    }
    return false;
}

/// The `return value;` whose type is a lambda's result when nothing around the lambda gives one: the body is that statement alone,
/// after the reads of its `(*x)` parameters (`(x) => expr` is `{ return expr; }`). Null for any other body.
[[nodiscard]] inline const ReturnStmt* lambda_result_statement(const FunctionDeclNode* fn) {
    if (fn == nullptr || fn->m_body.empty()) return nullptr;
    for (size_t i = 0; i + 1 < fn->m_body.size(); ++i) {
        const auto* decl = fast_cast<const DeclStmt*>(fn->m_body[i]);
        const auto* var = decl != nullptr ? fast_cast<const VarDeclNode*>(decl->m_decl) : nullptr;
        const auto* read = var != nullptr ? fast_cast<const UnaryExpr*>(var->m_initializer) : nullptr;
        const auto* reference = read != nullptr && read->m_op == TokenKind::Star ? fast_cast<const IdentifierExpr*>(read->m_operand) : nullptr;
        if (reference == nullptr || !StringInterner::get().resolve(reference->m_identifier).starts_with('*')) return nullptr;
    }
    const auto* ret = fast_cast<const ReturnStmt*>(fn->m_body.back());
    return ret != nullptr && ret->m_value != nullptr ? ret : nullptr;
}

class InterfaceDeclNode : public DeclNode {
public:
    // 1. Member variables
    SymbolID m_name{INVALID_SYMBOL_ID};
    std::vector<GenericParam> m_type_params;
    std::vector<FunctionDeclNode*> m_methods;

    // 2. Constructors
    InterfaceDeclNode() = default;
};

/// One requirement of a `requires (params) { ... }` block: the expression must compile; `-> R` also checks its type (or, if `R` names a
/// ruleset or an interface, that its type meets it).
struct ExprRequirement {
    // 1. Member variables
    ExprNode* m_expr{nullptr};
    TypeNode* m_result{nullptr};
    SourceSpan m_span;
};

/// `requires (c: &const C, i: usize) { c.len() -> usize; c[i]; }`: made-up values of the given types, and expressions that must compile.
struct RequiresBlock {
    // 1. Member variables
    std::vector<ParameterDecl> m_params;
    std::vector<ExprRequirement> m_requirements;
    SourceSpan m_span;
};

/// `field C::capacity: usize;`: the type has a field of that name and type.
struct FieldRequirement {
    // 1. Member variables
    TypeNode* m_owner{nullptr};
    SymbolID m_field{INVALID_SYMBOL_ID};
    TypeNode* m_type{nullptr};
    SourceSpan m_span;
};

/**
 * @class RulesetDeclNode
 * @brief `ruleset Name<T> { ... }`: a compile-time condition on types, met by every type that satisfies it (structural, like a C++
 *        concept); nothing is declared by the types themselves. `ruleset Name<T> = <constraint>;` names a combination.
 */
class RulesetDeclNode : public DeclNode {
public:
    // 1. Member variables
    SymbolID m_name{INVALID_SYMBOL_ID};
    std::vector<GenericParam> m_type_params;
    ConstraintNode* m_alias{nullptr};               ///< `= Hashable<T> && Small<T>`
    std::vector<RequiresBlock> m_blocks;
    std::vector<ConstraintNode*> m_constraints;     ///< `requires Movable<C>;`, `requires (@size_of<C>() <= 64);`, `requires Implements<C, Shape>;`
    std::vector<FieldRequirement> m_fields;
    std::vector<FunctionDeclNode*> m_methods;       ///< `fn len(this &const self) -> usize;`: a member function the first type parameter has (`fn T::name(...)`: that `T` has)

    // 2. Constructors
    RulesetDeclNode() = default;
};

class ClassDeclNode : public DeclNode {
public:
    // 1. Member variables
    SymbolID m_name{INVALID_SYMBOL_ID};
    bool m_is_struct{false};
    std::vector<GenericParam> m_type_params;
    TypeNode* m_base{nullptr};             ///< `class Dog: Animal`: the base class, kept as the first field `super` (private to the file unit)
    std::vector<TypeNode*> m_interfaces;   ///< `class Dog: Animal, Shape`: the interfaces it promises. The parser cannot tell a class from an interface: it
                                           ///< takes the first name for the base, and SymbolTablePass0::resolve_type_paths sorts them
    std::vector<ParameterDecl> m_fields;
    std::vector<FunctionDeclNode*> m_methods;
    std::vector<VarDeclNode*> m_statics;   ///< `static var` / `static const` / `static constx` members: module-level variables named `Class::name`
    /// `@implicit ctor ~fields;`: braces may fill the fields of this type although it has constructors, where this member is visible
    bool m_fields_ctor{false};
    bool m_fields_pub{false};
    bool m_fields_mod{false};
    bool m_fields_pkg{false};

    // 2. Constructors
    ClassDeclNode() = default;
};

/**
 * @class NamespaceDeclNode
 * @brief `namespace name { functions, constants, nested namespaces }`; `pub namespace` makes every member public.
 * @details Members carry the qualified namespace in DeclNode::m_namespace and are registered under `name::member`.
 */
class NamespaceDeclNode : public DeclNode {
public:
    // 1. Member variables
    SymbolID m_name{INVALID_SYMBOL_ID};
    std::vector<DeclNode*> m_declarations;

    // 2. Constructors
    NamespaceDeclNode() = default;
};

class BlueprintDeclNode : public DeclNode {
public:
    // 1. Member variables
    SymbolID m_name{INVALID_SYMBOL_ID};
    std::vector<GenericParam> m_type_params;
    std::vector<DeclNode*> m_declarations;

    // 2. Constructors
    BlueprintDeclNode() = default;
};

struct EnumVariant {
    // 1. Member variables
    SymbolID m_name{INVALID_SYMBOL_ID};
    std::vector<TypeNode*> m_payload; ///< Ready(T) carries one payload type
    ExprNode* m_value{nullptr};       ///< `Read = 2`: the explicit value (a constant integer); null takes the previous value + 1
    SourceSpan m_span;
};

class EnumDeclNode : public DeclNode {
public:
    // 1. Member variables
    SymbolID m_name{INVALID_SYMBOL_ID};
    std::vector<GenericParam> m_type_params;
    TypeNode* m_underlying{nullptr};   ///< `enum Mode: u8 { .. }`: the integer type of the variant values; null when not written
    std::vector<EnumVariant> m_variants;

    // 2. Constructors
    EnumDeclNode() = default;
};

/**
 * @struct ModuleParam
 * @brief Template parameter in a parameterized module declaration (module name<A = 1, B = 0>;).
 */
struct ModuleParam {
    // 1. Member variables
    SymbolID m_name{INVALID_SYMBOL_ID};
    ExprNode* m_default_value{nullptr};

    // 2. Constructors
    ModuleParam() = default;
    ModuleParam(SymbolID name, ExprNode* def_val = nullptr)
        : m_name(name), m_default_value(def_val) {}
};

/// What a macro parameter accepts (section 3.1 of docs/macros.md); the parser of the call site checks it.
enum class MacroKind : uint8_t { Expr, Stmt, Block, Type, Ident, Path, Literal, Item, Tokens, Nested /* `{ {1, 2}, {3, 4} }`: braces nested to any depth */ };

/// How many arguments a macro parameter takes.
enum class MacroArity : uint8_t { One, Many /* `kind...` */, Optional /* `kind?` */ };

/// What a macro produces, and so where its call may stand.
enum class MacroResult : uint8_t { Expr, Stmts, Items, Members, Type };

/// Where a call `$name(...)` was read (the parser knows; the expansion checks it against the macro's result).
enum class MacroPosition : uint8_t { Expr, Stmt, Item, Member, Type };

struct MacroParam {
    SymbolID m_name{INVALID_SYMBOL_ID};
    MacroKind m_kind{MacroKind::Expr};
    MacroArity m_arity{MacroArity::One};
    bool m_has_default{false};
    std::vector<Token> m_default;                ///< the tokens of `= value`
    SourceSpan m_span;
};

/// `[pub] macro name(params) -> result { template }`: the template stays tokens until a call fills its holes.
struct MacroDef {
    SymbolID m_name{INVALID_SYMBOL_ID};
    bool m_is_pub{false};
    bool m_is_pkg{false};   ///< written `pkg`: callable from every module of its package
    bool m_is_mod{false};   ///< written `mod`: callable from every file of its module
    std::vector<MacroParam> m_params;
    MacroResult m_result{MacroResult::Stmts};
    SymbolID m_brace_for{INVALID_SYMBOL_ID};     ///< `... -> expr for Type`: this macro writes the `var x: Type = { ... };` initializers of that type
    std::vector<Token> m_template;               ///< between the braces, braces excluded
    size_t m_begin{0};                           ///< index of the first token of the definition in its file (the `pub` or `macro`)
    size_t m_end{0};                             ///< index after the closing brace
    SourceSpan m_span;
    std::string m_file;                          ///< the file that defines it (set by the module graph)
};

/// A call `$name(args)` as the parser met it: its tokens are [m_begin, m_end) of the file.
struct MacroCallSite {
    SymbolID m_name{INVALID_SYMBOL_ID};
    size_t m_begin{0};
    size_t m_end{0};
    MacroPosition m_position{MacroPosition::Expr};
    SourceSpan m_span;
};

class ModuleAST : public ASTNode {
public:
    // 1. Member variables
    SymbolID m_module_name{INVALID_SYMBOL_ID};   ///< First 'module' line of the file
    SourceSpan m_module_span;                     ///< where that line is (empty when the file has none)
    SymbolID m_module_part{INVALID_SYMBOL_ID};    ///< `module net:http[parse];`: the file is the part `parse` of `net:http`
    std::vector<ModuleParam> m_parameters;
    SymbolID m_prefix{INVALID_SYMBOL_ID};         ///< `#prefix name;`: importers reach the module's names as `name::x`
    SourceSpan m_prefix_span;
    std::vector<SymbolID> m_module_sections;     ///< Every module named in the file, in order
    std::vector<DeclNode*> m_declarations;
    std::vector<TypeNode*> m_type_paths;         ///< every `Path` type node of the file, for resolve_type_paths
    std::vector<PathExpr*> m_expr_paths;         ///< every qualified expression path of the file, for resolve_type_paths
    std::vector<IdentifierExpr*> m_home_names;   ///< every name a macro template wrote (IdentifierExpr::m_home), for bind_macro_names
    std::vector<MacroDef> m_macros;              ///< the `macro` items of the file (they are not declarations: expansion removes them)
    std::vector<MacroCallSite> m_macro_calls;    ///< the calls the parser skipped; present only before the expansion
    std::vector<std::tuple<SourceSpan, std::string, std::string_view>> m_macro_problems;   ///< errors in the definitions (the first parse is silent: the expansion reports them)

    // 2. Constructors
    ModuleAST() = default;
};

} // namespace fool
