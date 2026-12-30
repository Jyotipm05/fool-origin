//
// Split out of Sema/SymbolTable.ixx.
//

/**
 * @file ConstEval.ixx
 * @brief Partition fool.sema:const_eval: compile-time evaluation (`ConstValue`, `ConstEvaluator`, `ConstEnvironment`) and
 *        enum variant values.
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
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

export module fool.sema:const_eval;

import fool.common;
import fool.diagnostics;
import fool.lexer;
import fool.ast;
import :base;

export namespace fool {


// =============================================================================================
// Compile-time evaluation
// =============================================================================================

/**
 * @struct ConstValue
 * @brief Result of compile-time evaluation.
 */
struct ConstValue {
    // 1. Member variables
    enum class Kind : uint8_t { Int, Float, Bool };
    Kind m_kind{Kind::Int};
    int64_t m_int{0};             ///< Int: the value, or the bits of it when `m_unsigned`; the low 64 bits when `m_wide`
    bool m_unsigned{false};       ///< Int: `m_int` is read as a uint64_t (with `m_wide`: the 128 bits are read as unsigned)
    bool m_wide{false};           ///< Int: a value no 64-bit integer holds (of `i128` / `u128`): `m_high` holds bits 64..127
    uint64_t m_high{0};           ///< Int, `m_wide`: bits 64..127
    uint8_t m_bits{0};            ///< Int: width of its type; 0: a literal, or arithmetic that left the range of its type
    double m_float{0.0};
    bool m_bool{false};
    SymbolID m_text{INVALID_SYMBOL_ID};   ///< text (`option`, `info`, `version`): its interned text; `m_kind` stays Int (0)
    bool m_is_version{false};             ///< `m_text` holds a package version (compared as MAJOR.MINOR.PATCH, and with `~`)

    // 2. Constructors
    ConstValue() = default;
    static ConstValue from_int(int64_t v) { ConstValue c; c.m_kind = Kind::Int; c.m_int = v; return c; }
    /// `bits` of an integer type `width` wide: cut to the width, then read as signed or unsigned.
    static ConstValue from_bits(uint64_t bits, unsigned width, bool is_signed);
    /// A 128-bit value, read as unsigned or signed; one a 64-bit integer holds is stored as before (not `m_wide`).
    static ConstValue from_wide(Wide128 value, bool is_unsigned);
    /// `bits` cut to an integer type `width` wide (at most 128) and read as signed or unsigned, typed.
    static ConstValue from_wide_bits(Wide128 bits, unsigned width, bool is_signed);
    static ConstValue from_float(double v) { ConstValue c; c.m_kind = Kind::Float; c.m_float = v; return c; }
    static ConstValue from_bool(bool v) { ConstValue c; c.m_kind = Kind::Bool; c.m_bool = v; return c; }
    /// Text, as a package option or `[info]` fact has it: compared with `==` / `!=` against a string literal, in `@if`.
    static ConstValue from_text(SymbolID text) { ConstValue c; c.m_text = text; return c; }
    /// A package version (`version()` / `version("kit")`): compared semantically and tested with `~` against a requirement.
    static ConstValue from_version(SymbolID text) { ConstValue c; c.m_text = text; c.m_is_version = true; return c; }
    [[nodiscard]] bool is_text() const { return m_text != INVALID_SYMBOL_ID; }
    [[nodiscard]] bool is_version() const { return m_is_version && m_text != INVALID_SYMBOL_ID; }

    // 3. Member functions
    [[nodiscard]] bool truthy() const {
        switch (m_kind) {
            case Kind::Int: return m_int != 0 || (m_wide && m_high != 0);
            case Kind::Float: return m_float != 0.0;
            case Kind::Bool: return m_bool;
        }
        return false;
    }
    /// An integer value (or a bool's 0 / 1) as 128 bits: zero- or sign-extended from 64 bits unless `m_wide`.
    [[nodiscard]] Wide128 wide() const {
        if (m_kind == Kind::Bool) return Wide128::of(m_bool ? 1 : 0);
        if (m_wide) return Wide128::words(m_high, static_cast<uint64_t>(m_int));
        return m_unsigned ? Wide128::of_unsigned(static_cast<uint64_t>(m_int)) : Wide128::of(m_int);
    }
    [[nodiscard]] double as_double() const {
        if (m_kind == Kind::Int && m_wide) {
            Wide128 magnitude = wide();
            const bool minus = !m_unsigned && magnitude.negative();
            if (minus) magnitude = -magnitude;
            const double value = static_cast<double>(magnitude.m_high) * 18446744073709551616.0 + static_cast<double>(magnitude.m_low);
            return minus ? -value : value;
        }
        return m_kind == Kind::Float ? m_float : (m_kind == Kind::Bool ? (m_bool ? 1.0 : 0.0) : (m_unsigned ? static_cast<double>(static_cast<uint64_t>(m_int)) : static_cast<double>(m_int)));
    }
    [[nodiscard]] int64_t as_int() const {
        if (m_kind == Kind::Int) return m_int;
        if (m_kind == Kind::Bool) return m_bool ? 1 : 0;
        // a float outside the range of i64 (or NaN) has no i64: converting it is undefined in C++, so it saturates
        constexpr double LIMIT = 9223372036854775808.0;   // 2^63
        if (!(m_float == m_float)) return 0;
        if (m_float >= LIMIT) return INT64_MAX;
        if (m_float < -LIMIT) return INT64_MIN;
        return static_cast<int64_t>(m_float);
    }
    /// Whether an integer value is in the range of an integer type.
    [[nodiscard]] bool fits(unsigned bits, bool is_signed) const {
        if (m_wide || bits > 64) return wide().fits(bits, !m_unsigned, is_signed);
        if (m_unsigned && m_int < 0) return !is_signed && bits >= 64;   // above INT64_MAX
        if (bits >= 64) return is_signed || m_int >= 0;
        if (is_signed) return m_int >= -(int64_t{1} << (bits - 1)) && m_int <= (int64_t{1} << (bits - 1)) - 1;
        return m_int >= 0 && m_int <= (int64_t{1} << bits) - 1;
    }
    [[nodiscard]] std::string to_string() const;
};

/// `value` as a constant declared with `type` holds it: an integer that fits takes the declared integer type, anything else stays as it is.
ConstValue with_declared_type(ConstValue value, const TypeNode* type, unsigned pointer_width);

using ConstTable = std::unordered_map<SymbolID, ConstValue>;

/// The `constx fn` functions a constant expression may call, by qualified name (`ns::name`), as declared so far.
using ConstFunctions = std::unordered_map<SymbolID, const FunctionDeclNode*>;

/// The `constx fn` table of the module that defines `fn`: what the calls inside its body reach (its private helpers, its own
/// imports), wherever it is called from. Set by the symbol table as the definition is read.
struct ConstHome {
    const ConstTable* m_constants{nullptr};
    const ConstFunctions* m_functions{nullptr};
};
void set_const_home(const FunctionDeclNode* fn, ConstHome home);
[[nodiscard]] ConstHome const_home(const FunctionDeclNode* fn);

struct ConstFrame;        ///< the locals of one running `constx fn`
struct ConstRun;          ///< what one constant evaluation shares: its step count, call depth and call chain
class ConstInterpreter;   ///< runs the body of a `constx fn` (ConstEval.cpp)

/**
 * @class ConstEvaluator
 * @brief Evaluates constant expressions: literals, named constants, `def(NAME)`, unary and binary operators, and calls of `constx fn`.
 * @details Replaces the former string-based @if evaluator. Works on the parsed expression tree so
 *          `&&`, `||`, `!`, parentheses and comparisons compose correctly.
 */
/// Facts exposed by one direct dependency (`version`, `info`, `feature`, `option`).
struct DepFacts {
    // 1. Member variables FIRST
    std::string m_version;                       ///< empty when the dependency states no version
    std::map<std::string, ConstValue> m_info;    ///< `[info]` values
    std::map<std::string, ConstValue> m_options; ///< resolved `[options]` values
    std::set<std::string> m_features;            ///< enabled features
    std::set<std::string> m_declared_features;   ///< declared features (for error messages)
};

/// Facts a package and its direct dependencies expose to compile-time code.
struct PackageFacts {
    // 1. Member variables FIRST
    bool m_known{false};                         ///< true when backed by a manifest
    std::string m_name;                          ///< this package's name
    std::string m_version;                       ///< this package's version (empty when undeclared)
    std::string m_os;                            ///< target OS (for `os == "linux"` in `@if`)
    std::string m_arch;                          ///< target arch (for `arch == "x86_64"` in `@if`)
    std::map<std::string, ConstValue> m_info;    ///< this package's own `[info]`
    std::map<std::string, ConstValue> m_options; ///< this package's own resolved `[options]`
    std::set<std::string> m_features;            ///< this package's own enabled features
    std::set<std::string> m_declared_features;   ///< this package's own declared features
    std::map<std::string, DepFacts> m_deps;      ///< direct dependencies present in this build
    std::set<std::string> m_declared_deps;       ///< all direct dependencies listed in fool.toml (for absent vs unknown)
};

/// Evaluates `version`, `info`, `has`, `feature`, `option` from `facts` / `table`. Returns false with `error` set on bad usage.
[[nodiscard]] bool resolve_package_fact(std::string_view name, std::span<const ExprNode* const> args,
                                        const PackageFacts* facts, const ConstTable& table,
                                        ConstValue& out, std::string& error);

class ConstEvaluator {
    // 1. Member variables FIRST on top with 'm_' prefix
    const ConstTable& m_table;
    DiagnosticEngine& m_diag;
    unsigned m_pointer_width{64}; ///< Width of usize/isize on the target, for constant casts
    SymbolID m_namespace{INVALID_SYMBOL_ID}; ///< Qualified namespace the expression sits in: bare names try its constants first
    const ConstFunctions* m_functions{nullptr}; ///< The `constx fn` that calls may reach; nullptr: calls are not constant expressions
    const PackageFacts* m_facts{nullptr};       ///< Package and direct-dependency facts (`version`, `info`, `has`, `feature`, `option`)
    bool m_import_condition{false};             ///< True when evaluating a top-level `@if` controlling `#import` lines
    const std::set<SymbolID>* m_import_params{nullptr};   ///< With m_import_condition: the `#params` such a condition may name
    bool m_facts_only{false};                   ///< The module graph's pass: `def` and `#params` are left for the module's check
    ConstFrame* m_frame{nullptr};            ///< Inside a `constx fn`: its locals, which names find before the constants
    ConstRun* m_run{nullptr};                ///< Inside a call: the limits and the call chain it shares with the calls around it

    friend class ConstInterpreter;

public:
    // 2. Constructors and Destructors in the MIDDLE
    ConstEvaluator(const ConstTable& table, DiagnosticEngine& diag, unsigned pointer_width = 64,
                   SymbolID qualified_namespace = INVALID_SYMBOL_ID, const ConstFunctions* functions = nullptr,
                   const PackageFacts* facts = nullptr)
        : m_table(table), m_diag(diag), m_pointer_width(pointer_width), m_namespace(qualified_namespace), m_functions(functions), m_facts(facts) {}
    /// The evaluator only keeps a reference; binding it to a temporary would leave it dangling.
    ConstEvaluator(const ConstTable&& table, DiagnosticEngine& diag, unsigned pointer_width = 64,
                   SymbolID qualified_namespace = INVALID_SYMBOL_ID, const ConstFunctions* functions = nullptr,
                   const PackageFacts* facts = nullptr) = delete;

    // 3. Member functions LAST at the bottom
    /// Restricts evaluation to what a top-level `@if` controlling `#import` lines may use:
    /// `version`, `info`, `has`, `feature`, `option`, `def`, `#params` (the names in `params`), `os`, `arch`.
    /// `facts_only` (the module graph, which does not know an import's template arguments) fails on `def` and `#params`
    /// instead of deciding them, so the graph follows every branch of such a block.
    void set_import_condition(const std::set<SymbolID>* params, bool facts_only = false) {
        m_import_condition = true;
        m_import_params = params;
        m_facts_only = facts_only;
    }
    /// Returns nullopt (after reporting, unless `report` is false) if `expr` is not a constant expression.
    [[nodiscard]] std::optional<ConstValue> evaluate(const ExprNode* expr, bool report = true) const;

private:
    [[nodiscard]] std::optional<ConstValue> eval_unary(const UnaryExpr* expr, bool report) const;
    [[nodiscard]] std::optional<ConstValue> eval_binary(const BinaryExpr* expr, bool report) const;
    [[nodiscard]] std::optional<ConstValue> eval_requirement(const BinaryExpr* expr, bool report) const;
    [[nodiscard]] std::optional<ConstValue> eval_literal_compare(const BinaryExpr* expr, bool report) const;
    [[nodiscard]] std::optional<ConstValue> eval_text_values(const BinaryExpr* expr, const ConstValue& lhs, const ConstValue& rhs, bool report) const;
    [[nodiscard]] std::optional<ConstValue> eval_package_fact(const ExprNode* expr, std::string_view name, std::span<const ExprNode* const> args,
                                                              bool report, size_t bad_count = 0) const;
    void warn_bare_option(const ExprNode* expr) const;
    [[nodiscard]] std::optional<ConstValue> eval_cast(const CastExpr* expr, bool report) const;
    [[nodiscard]] std::optional<ConstValue> eval_call(const CallExpr* expr, bool report) const;
    [[nodiscard]] std::optional<ConstValue> fail(const ExprNode* expr, bool report, std::string message) const;
};

/**
 * @class ConstEnvironment
 * @brief The constants and `constx fn` of some modules, for an evaluation that happens before symbol tables exist (a macro's `$( ... )`).
 * @details Every top-level (and namespace) `constx` of the given modules is evaluated in order, every `constx fn` is available to calls.
 */
class ConstEnvironment {
    ConstTable m_table;
    ConstFunctions m_functions;
    unsigned m_pointer_width{64};

public:
    ConstEnvironment(const std::vector<const ModuleAST*>& modules, unsigned pointer_width);

    /// Nullopt, with the reason in `problem`, when `expression` is not a constant expression (or its evaluation fails).
    [[nodiscard]] std::optional<ConstValue> evaluate(const ExprNode* expression, std::string& problem) const;
};

/// One problem found in the values of an enum, with where to report it.
struct EnumValueProblem {
    // 1. Member variables FIRST
    SourceSpan m_span;
    std::string m_message;
};

/// The value of every variant of an enum, in declaration order (see `evaluate_enum_values`).
struct EnumValues {
    // 1. Member variables FIRST
    std::vector<int64_t> m_values;            ///< the variant's value; 0 where `m_known` is false
    bool m_unsigned{false};                   ///< the underlying type is unsigned: read the values as uint64_t
    std::vector<bool> m_known;                ///< false after a problem with that variant's value
    std::vector<EnumValueProblem> m_problems;
};

/**
 * Works out the values of an enum's variants: `Read = 2` takes its constant integer, a variant without one takes the
 * previous value plus one (0 for the first). Every value must fit the underlying type (`i32` when none is written) and
 * be unique; a variant with a payload may only have a value when the underlying type is written. Nothing is reported
 * here: the problems are returned, so the checker can report them and HIR lowering can refuse them.
 */
EnumValues evaluate_enum_values(const EnumDeclNode& en, const ConstTable& constants, unsigned pointer_width, DiagnosticEngine& diag,
                                SymbolID qualified_namespace = INVALID_SYMBOL_ID);

} // namespace fool
