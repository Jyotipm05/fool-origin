//
// Mid-level intermediate representation (MIR).
//

/**
 * @file MIR.ixx
 * @brief MIR v1: a control-flow graph of basic blocks over typed locals, built from HIR.
 *
 * What MIR fixes that HIR leaves open:
 *   - control flow is explicit: `if`, `while`, `for`, `break`, `continue`, `&&` and `||` are blocks and jumps
 *   - evaluation order is explicit: every compound expression is a sequence of simple statements writing temporaries
 *   - every statement does one thing: `place = rvalue`, or a call whose result is discarded
 *   - memory access is explicit: a place is a local (or global) plus a chain of projections (`*p`, `.field`, `[i]`)
 *
 * A function is a vector of blocks; block 0 is the entry. A block is straight-line statements followed by exactly one
 * terminator (goto, branch, return, unreachable). There are no phi nodes: locals are mutable slots. The LLVM backend
 * builds SSA form from them (Braun et al.): a local whose address is never taken becomes SSA values with phi nodes, the
 * others (async frame, captured, address-taken, projected, pinned) stay in memory. Calls are ordinary rvalues (there is no unwinding yet).
 *
 * MIR shares the HIR type table, so a type id means the same thing in both. Functions HIR could not lower, and generic
 * templates (only their instantiations exist), are not lowered again: MIR lists them as not lowered with the reason.
 */

module;

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

export module fool.mir;

import fool.common;
import fool.lexer;
import fool.ast;
import fool.hir;

export namespace fool::mir {

using hir::LocalId;
using hir::NO_LOCAL;
using hir::NO_TYPE;
using hir::TypeId;

using BlockId = uint32_t;
inline constexpr BlockId NO_BLOCK = static_cast<BlockId>(-1);

enum class ProjectionKind : uint8_t {
    Deref,   ///< `*place`: the place holds a pointer or reference; the result is what it points to
    Field,   ///< `place.name`: m_index in declaration order; the place holds a class value
    Index,   ///< `place[local]`: the place holds a pointer; the result is the element m_local steps away
    Payload, ///< `place.Variant.slot`: the place holds an enum value; m_variant and m_index (the slot) pick one payload value of that variant
    Unwrap,  ///< the value inside the optional the place holds (`T?` -> `T`, where it is stored); the checker proved it is there
    Element  ///< `place[local]` of an array the place holds: element m_local, checked against the length (m_index) unless m_checked is false
};

struct Projection {
    // 1. Member variables
    ProjectionKind m_kind{ProjectionKind::Deref};
    TypeId m_type{NO_TYPE};                  ///< the type after applying this projection
    size_t m_index{0};                       ///< Field: the field; Payload: the slot in the variant's payload
    size_t m_variant{0};                     ///< Payload
    SymbolID m_name{INVALID_SYMBOL_ID};      ///< Field
    LocalId m_local{NO_LOCAL};               ///< Index, Element: a local holding the index
    bool m_checked{true};                    ///< Element: the index is compared with the length first (false: proven in range)
    bool m_must{false};                      ///< Unwrap: written `opt!`, so the program stops when the optional holds no value
    SourceSpan m_span;                       ///< Element: where the index is written, for the message when it is out of range; Unwrap: where `!` is
};

/// Somewhere a value can be read from or written to: a local or a global, and a chain of projections.
struct Place {
    // 1. Member variables
    LocalId m_local{NO_LOCAL};               ///< the base, unless it is a global
    SymbolID m_global{INVALID_SYMBOL_ID};    ///< the base when it is a global (m_local is NO_LOCAL)
    TypeId m_base_type{NO_TYPE};
    std::vector<Projection> m_projections;

    // 2. Member functions
    [[nodiscard]] TypeId type() const { return m_projections.empty() ? m_base_type : m_projections.back().m_type; }
    [[nodiscard]] bool is_global() const { return m_local == NO_LOCAL; }
};

enum class OperandKind : uint8_t {
    Unit,    ///< the value of a call to a function that returns nothing; never stored
    Int,     ///< m_int
    Float,   ///< m_float
    Bool,    ///< m_int (0 / 1)
    Str,     ///< m_text: the literal including its quotes
    Null,    ///< the empty optional of type m_type
    Read     ///< the current value of m_place
};

struct Operand {
    // 1. Member variables
    OperandKind m_kind{OperandKind::Unit};
    TypeId m_type{NO_TYPE};
    int64_t m_int{0};
    uint64_t m_high{0};      ///< Int of a 128-bit type: bits 64..127 (m_int holds bits 0..63)
    double m_float{0.0};
    std::string m_text;
    Place m_place;
};

enum class RvalueKind : uint8_t {
    Use,        ///< operands[0]
    Unary,      ///< m_op (Minus, Bang, Tilde) ; operands[0]
    Binary,     ///< m_op ; operands[0], operands[1] (never `&&` / `||`: those became branches)
    Convert,    ///< implicit conversion of operands[0] to the destination type
    Cast,       ///< explicit cast, m_cast ; operands[0]
    AddrOf,     ///< `&m_place`
    Unwrap,     ///< `T?` -> `T`; m_index 1 (`opt!`): the program stops when it holds no value
    Wrap,       ///< `T` -> `T?`
    Aggregate,  ///< a class value; operands in field declaration order
    ListItems,  ///< the operands stored in slots of this function's frame, one after the other; the value is the address of the first (`*T`)
    Variant,    ///< an enum value: m_index is the variant, m_text `Enum::Variant`; operands are the payload
    Call,       ///< m_text callee display name, m_callee when known; operands in parameter order, receiver first
    FuncRef,    ///< a named function as a value (m_text, m_callee as in Call): a function value with no captures
    Closure,    ///< a function value made from the lambda function m_text; m_captures are the variables it refers to (by address)
    CallValue,  ///< a call through a function value: operands[0] is the function value, then the arguments
    SimdOp,     ///< a method of `Simd<T, N>` / `Mask<N>`: m_text names it, m_index the lanes of `rotateLanes`
    SizeOf      ///< `@size_of<T>()` (m_index 0) or `@align_of<T>()` (m_index 1) of m_subject: a `usize`
};

struct Rvalue {
    // 1. Member variables
    RvalueKind m_kind{RvalueKind::Use};
    TypeId m_type{NO_TYPE};
    TokenKind m_op{TokenKind::Invalid};
    CastKind m_cast{CastKind::Unchecked};
    size_t m_index{0};
    TypeId m_subject{NO_TYPE};           ///< SizeOf: the type asked about
    std::string m_text;
    const FunctionDeclNode* m_callee{nullptr};
    Place m_place;                       ///< AddrOf
    std::vector<Place> m_captures;       ///< Closure: the captured variables, in the order the lambda's captured locals expect them
    std::vector<Operand> m_operands;
};

enum class StatementKind : uint8_t {
    Assign,   ///< m_place = m_value
    Eval      ///< m_value evaluated and its result discarded (a call that returns nothing, or whose result is unused)
};

struct Statement {
    // 1. Member variables
    StatementKind m_kind{StatementKind::Assign};
    SourceSpan m_span;
    Place m_place;
    Rvalue m_value;
};

enum class TerminatorKind : uint8_t {
    Goto,          ///< m_target
    Branch,        ///< m_value is a bool: true -> m_target, false -> m_else
    Return,        ///< m_value when m_has_value
    Switch,        ///< m_value is an enum value: the variant picks the case's target (m_cases); any other variant goes to m_else.
                   ///< On an integer (an async fn's state) a case's m_variant is the value itself
    Unreachable    ///< control cannot get here (the end of a function whose every path returned)
};

/// One arm of a Switch: values holding this variant continue at m_target.
struct SwitchCase {
    // 1. Member variables
    size_t m_variant{0};
    BlockId m_target{NO_BLOCK};
};

struct Terminator {
    // 1. Member variables
    TerminatorKind m_kind{TerminatorKind::Unreachable};
    SourceSpan m_span;
    Operand m_value;
    bool m_has_value{false};
    BlockId m_target{NO_BLOCK};
    BlockId m_else{NO_BLOCK};
    std::vector<SwitchCase> m_cases;   ///< Switch
    bool m_trap{false};                ///< Unreachable: written as `@unreachable()`, so a debug build stops there
};

struct Block {
    // 1. Member variables
    std::vector<Statement> m_statements;
    Terminator m_terminator;
    bool m_terminated{false};
};

struct Local {
    // 1. Member variables
    SymbolID m_name{INVALID_SYMBOL_ID};   ///< INVALID for a temporary
    TypeId m_type{NO_TYPE};
    bool m_mutable{true};
    bool m_is_param{false};
    int m_capture{-1};                    ///< in a lambda: the position in the environment of the variable this local stands for, else -1
};

struct Function {
    // 1. Member variables
    std::string m_name;
    const FunctionDeclNode* m_decl{nullptr};
    uint8_t m_inline{0};                  ///< from hir::Function: 1 `@inline`, 2 `@inline(always)`, 3 `@inline(never)`
    bool m_is_instance{false};            ///< an instantiation of a generic: defined by every module that uses it
    bool m_is_private_copy{false};        ///< internal linkage: an async fn's copy for this module (see hir::Function)
    bool m_is_lambda{false};              ///< the body of a lambda: called with a closure environment before its parameters
    std::vector<Local> m_locals;          ///< the HIR locals with the same indices (parameters first), then temporaries
    size_t m_param_count{0};
    std::vector<hir::NoAliasParam> m_noalias;   ///< the `@noalias` parameters
    LocalId m_ctor_self{NO_LOCAL};   ///< a constructor: the local of the object it builds (a @pinned type's is the caller's place)
    TypeId m_return{NO_TYPE};
    // An async fn: every local but m_cx lives in its frame (the frame type `future<m_name>`), and the function is its `poll`: block 0
    // jumps on the local m_state to where the last poll stopped; m_return is `Poll<T>`. Codegen also makes the function that builds
    // the frame from the parameters (state 0).
    bool m_async{false};
    LocalId m_cx{NO_LOCAL};
    LocalId m_state{NO_LOCAL};
    std::vector<bool> m_in_frame;         ///< async: the locals kept in the frame (live across a suspension); the rest are stack slots of the poll
    std::vector<Block> m_blocks;          ///< block 0 is the entry
    bool m_lowered{false};
    std::string m_reason;                 ///< why it is not lowered (when !m_lowered)
    std::string_view m_reason_code;       ///< the reason's entry in docs/errors.md
    SourceSpan m_reason_span;
};

struct Module {
    // 1. Member variables
    hir::TypeTable m_types;               ///< a copy of the HIR table: type ids are the same
    std::vector<hir::EnumInfo> m_enums;
    std::vector<hir::ClassInfo> m_classes;   ///< the classes and structs of the HIR module, with their field types
    std::vector<hir::GlobalInfo> m_globals;  ///< the module-level variables the functions mention, with their initial values
    std::vector<Function> m_functions;    ///< the lowered and not-lowerable functions of the HIR module; generic templates are omitted
    size_t m_templates{0};                ///< how many generic templates the HIR module had

    // 2. Member functions
    [[nodiscard]] size_t lowered_count() const;
    [[nodiscard]] const hir::EnumInfo* find_enum(SymbolID name, SymbolID module = INVALID_SYMBOL_ID) const;
    [[nodiscard]] const hir::ClassInfo* find_class(SymbolID name, SymbolID module = INVALID_SYMBOL_ID) const;
    [[nodiscard]] const hir::EnumInfo* find_enum(const hir::Type& named) const { return find_enum(named.m_name, named.m_module); }
    [[nodiscard]] const hir::ClassInfo* find_class(const hir::Type& named) const { return find_class(named.m_name, named.m_module); }
};

/// Builds the control-flow graph of every function HIR lowered.
[[nodiscard]] Module lower(const hir::Module& module);

/// Structural and type checks on a built module (every block ends in a terminator, jumps and locals exist, branch
/// conditions are bool, assigned values have their place's type, returns match the function). Empty when it is sound.
[[nodiscard]] std::vector<std::string> verify(const Module& module);

/// Feeds the verifier hand-built broken graphs and checks that each defect is reported (and a sound graph is not).
/// Returns a description of every expectation that failed; empty when the verifier behaves.
[[nodiscard]] std::vector<std::string> selftest();

/// Text form (what `--dump-mir` prints).
[[nodiscard]] std::string dump(const Module& module);

} // namespace fool::mir
