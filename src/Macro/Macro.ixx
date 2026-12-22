//
// Declarative macros (step B of docs/macros.md).
//

/**
 * @file Macro.ixx
 * @brief Expansion of declarative macros: `macro name(params) -> result { template }` and the calls `$name(args)`.
 * @details Macros work on tokens, before the file is parsed for good. The parser only records the definitions and skips the calls;
 *          this module binds each call's arguments to the parameters (checking their kinds with the parser), fills the holes of the
 *          template, and returns the token stream of the file with every call replaced. The file is then parsed again, so
 *          that everything after the parser (symbol table, checker, lowering) sees ordinary code and never a macro.
 */

module;

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

export module fool.macros;

import fool.common;
import fool.diagnostics;
import fool.lexer;
import fool.ast;
import fool.parser;

export namespace fool {

/// The macros a file can call, by name: its own, and the `pub` ones of its module and of the modules it imports.
using MacroScope = std::map<SymbolID, const MacroDef*>;

/// The tokens written as source text: single spaces, brackets and commas tightened, a new line after `;`, `{` and `}`.
[[nodiscard]] std::string render_tokens(const std::vector<Token>& tokens);

/// The source text of a macro fragment (`$str(x)`): the tokens with single spaces, brackets and commas tightened.
[[nodiscard]] std::string spell_tokens(const std::vector<Token>& tokens);

/// Whether a source text may define or call a macro: the word `macro`, or a `$name` that is not the `$serialize` directive.
/// (A false alarm only costs a second parse.)
[[nodiscard]] bool mentions_macros(std::string_view source);

/// Whether the tokens hold a `var name: Type = { ... }` declaration (its braces are written by a macro declared `for Type`).
[[nodiscard]] bool uses_brace_init(const std::vector<Token>& tokens);

/// The value of a `$( ... )`: what a constant evaluation gives back to a macro.
struct MacroValue {
    enum class Kind : uint8_t { Int, Float, Bool };
    Kind m_kind{Kind::Int};
    int64_t m_int{0};
    bool m_unsigned{false};   ///< Int: `m_int` holds the bits of an unsigned value
    double m_float{0.0};
    bool m_bool{false};

    [[nodiscard]] bool is_negative() const { return m_kind == Kind::Float ? m_float < 0 : m_kind == Kind::Int && !m_unsigned && m_int < 0; }
};

/// Runs a `$( ... )` expression of a macro defined in `file` (its `constx fn` and constants are what the expression may use). On failure the
/// result is empty and `problem` says why.
using MacroEvaluator = std::function<std::optional<MacroValue>(const std::string& file, const ExprNode* expression, std::string& problem)>;

/// Parses one file on its own (the single-file check): its own macros are expanded, imports are not followed. Returns null when
/// the file has no macros, so that the caller parses it the usual way. `expanded` receives the source after expansion.
[[nodiscard]] ModuleAST* parse_with_local_macros(std::string_view source, const std::string& path, Arena& arena, DiagnosticEngine& diag,
                                                 std::string* expanded = nullptr, const std::function<MacroEvaluator(const ModuleAST&)>& evaluator_for = {});

class MacroExpander {
    // 1. Member variables FIRST on top with 'm_' prefix
    Arena& m_arena;
    DiagnosticEngine& m_diag;
    std::function<const MacroScope*(const std::string&)> m_scope_of;   ///< the scope of the file that defines a macro
    MacroEvaluator m_evaluator;                                        ///< runs `$( ... )`; empty: not available
    uint32_t m_expansions{0};                                          ///< fresh-name counter
    std::set<std::pair<uint32_t, uint32_t>> m_reported;                ///< unknown-macro errors already given (by position)
    size_t m_budget{0};                                                ///< tokens that may still be produced for the current file

public:
    // 2. Constructors and Destructors in the MIDDLE
    MacroExpander(Arena& arena, DiagnosticEngine& diag, std::function<const MacroScope*(const std::string&)> scope_of, MacroEvaluator evaluator = {});

    // 3. Member functions LAST at the bottom
    /// The tokens of the file `first` was parsed from, with its macro definitions removed and its calls replaced by their expansions.
    [[nodiscard]] std::vector<Token> expand_file(const ModuleAST& first, const std::vector<Token>& tokens, const MacroScope& scope);

    /// Expands the calls in `tokens[begin, end)` (`positions`: where the parser read the calls of the file itself, by token index).
    void expand_range(const std::vector<Token>& tokens, size_t begin, size_t end, const MacroScope& scope, int depth,
                      const std::map<size_t, const MacroCallSite*>* sites, const std::map<size_t, size_t>* removed, std::vector<Token>& out);

private:
    /// Replaces one call: `tokens[name_at]` is the macro's name, its arguments are `tokens[args_begin, args_end)`, `next` is the index after the
    /// call. `target` is the declaration an attribute `$[name(args)]` is attached to (it becomes the first argument). Returns the index after
    /// what was consumed.
    size_t expand_call(const std::vector<Token>& tokens, size_t name_at, size_t args_begin, size_t args_end, size_t next, const SourceSpan& call_span,
                       const MacroScope& scope, int depth, const MacroCallSite* site, const std::vector<Token>* target, std::vector<Token>& out);

    /// `var name: Type = { ... }` at `tokens[begin]` (its `=` is `equal`): the macro declared `for Type` writes the initializer. Returns the index after the braces.
    size_t expand_brace_init(const std::vector<Token>& tokens, size_t begin, size_t equal, size_t end, const MacroScope& scope, int depth, bool report,
                             std::vector<Token>& out);

    /// Replaces `$[name(args)]` and the declaration after it: the declaration stays, what the macro adds follows it.
    size_t expand_attribute(const std::vector<Token>& tokens, size_t begin, size_t end, const MacroScope& scope, int depth,
                            const std::map<size_t, const MacroCallSite*>* sites, const std::map<size_t, size_t>* removed, std::vector<Token>& out);
};

} // namespace fool
