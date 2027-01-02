//
// Created by jmbab on 05-11-2026.
//

/**
 * @file Parser.ixx
 * @brief Pratt & recursive descent parser interface.
 */

module;

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <map>
#include <vector>
#include <string>

export module fool.parser;

import fool.common;
import fool.diagnostics;
import fool.lexer;
import fool.ast;

export namespace fool {

/**
 * @class Parser
 * @brief Parses linear token streams into an Arena-allocated ModuleAST.
 * @details Syntax errors are reported to the DiagnosticEngine; the parser then resynchronizes and
 *          keeps going so that one run reports as many independent errors as possible.
 */
class Parser {
    // 1. Member variables FIRST on top with 'm_' prefix
    std::vector<Token> m_tokens;
    size_t m_cursor{0};
    std::vector<StmtNode*> m_extra_statements;   ///< statements one statement became (a structured binding), added after it to its block
    size_t m_take_count{0};                      ///< numbers the hidden variables of structured bindings
    Arena& m_arena;
    DiagnosticEngine& m_diag;
    ModuleAST* m_current_module{nullptr};
    SymbolID m_current_section{INVALID_SYMBOL_ID}; ///< Module named by the latest 'module' line
    bool m_seen_params{false};                     ///< the file has had its `#params`
    SymbolID m_current_namespace{INVALID_SYMBOL_ID}; ///< Qualified name of the `namespace` being parsed (`a::b`), INVALID outside one
    bool m_namespace_pub{false};                   ///< Some enclosing `namespace` is `pub`: its members are public
    bool m_namespace_pkg{false};                   ///< ... is `pkg`: its members are visible in the package
    bool m_namespace_mod{false};                   ///< ... is `mod`: its members are visible in the module
    int m_speculation_depth{0};                    ///< >0: errors are swallowed and flagged instead
    uint32_t m_last_error_at{UINT32_MAX};           ///< the offset of the last error reported, so a `;` fix is not offered after another error there
    bool m_speculation_failed{false};
    std::map<SymbolID, SymbolID> m_import_aliases;  ///< `#import {a} as {x} from ...`: `x` -> `a` for the names of types and paths of this file
    std::map<SymbolID, SymbolID> m_import_hidden;   ///< `a` -> `x`: the original names the file may not write
    bool m_no_struct_literal{false};               ///< Inside if/while/for headers: '{' opens the body
    bool m_in_angle_list{false};                   ///< Inside '<...>': '>' closes the list, not an operator
    bool m_in_match_guard{false};                  ///< Inside a match arm's `if` guard: `(x) =>` ends the guard, it is no lambda
    bool m_in_impl{false};                         ///< Parsing a method of an `impl` block (its receiver is the declaration's)
    bool m_for_in_failed{false};                   ///< parse_for_in consumed a `for (x in v)` header and reported an error
    bool m_allow_auto{false};                      ///< The return type being parsed may be `&auto T` (a method with a deduced receiver)
    std::vector<CaptureName> m_pending_captures;   ///< `capture=[...]` of the call whose arguments were just parsed
    bool m_pending_has_capture{false};
    int m_nesting{0};                              ///< constructs open around the one being parsed (expressions, statements, types)
    int m_subtree_height{0};                       ///< height of the tallest expression finished inside the one being parsed
    bool m_too_deep{false};                        ///< MAX_NESTING was passed: reported once, the rest of the file is skipped

public:
    /// How deep the tree of a file may nest: open expressions, statements and types around a node, plus the length of chains such as
    /// `a + b + c` or `x.f().g()`, which nest as deeply as brackets do. Every later pass recurses over the tree, and the compiler's
    /// stack (fool::platform::COMPILER_STACK_BYTES) holds this many levels in each of them with room to spare, also in a Debug build.
    static constexpr int MAX_NESTING = 10'000;

    // 2. Constructors and Destructors in the MIDDLE
    Parser(std::vector<Token> tokens, Arena& arena, DiagnosticEngine& diag);
    ~Parser() = default;

    // 3. Member functions LAST at the bottom
    ModuleAST* parse_module();

    /// Whether `tokens` are exactly one fragment of `kind` (a macro argument): `expr` parses as one expression, `type` as one
    /// type, and so on. `problem` says what is wrong when it is not.
    static bool fits_fragment(std::vector<Token> tokens, MacroKind kind, Arena& arena, std::string& problem);

    /// The expression that `tokens` are, or nullptr (and the reason in `problem`): for `$( ... )`, which a macro evaluates while it expands.
    [[nodiscard]] static ExprNode* parse_expression_fragment(std::vector<Token> tokens, Arena& arena, std::string& problem);
    /// Puts a function's `@pre` / `@post` checks in its body (once): each `@pre` at the start, each `@post` before every `return`
    /// (`const result: R = value;` first) and at the end of a function that gives nothing. The checks are the hidden intrinsic
    /// `contract check`(condition, message), which a release build drops.
    static void apply_contracts(FunctionDeclNode* fn, Arena& arena, DiagnosticEngine& diag);

private:
    /// A new `Path` type node, recorded in the file's list so that its module resolves it (resolve_type_paths).
    TypeNode* new_path_type() {
        auto* type = m_arena.create<TypeNode>(TypeNodeKind::Path);
        if (m_current_module != nullptr) m_current_module->m_type_paths.push_back(type);
        return type;
    }

    // --- token cursor (Parser.cpp)
    // (`inline`: the parser asks for the current token about ten times a token, from both of its source files)
    [[nodiscard]] inline const Token& current() const { return m_tokens[m_cursor < m_tokens.size() ? m_cursor : m_tokens.size() - 1]; }
    [[nodiscard]] inline const Token& peek(size_t ahead = 1) const {
        const size_t idx = m_cursor + ahead;
        return m_tokens[idx < m_tokens.size() ? idx : m_tokens.size() - 1];
    }
    [[nodiscard]] SourceLocation previous_end() const;
    inline Token advance() {
        Token tok = current();
        if (!is_at_end()) ++m_cursor;
        return tok;
    }
    [[nodiscard]] inline bool check(TokenKind k) const { return current().m_kind == k; }
    [[nodiscard]] bool check_identifier(std::string_view text) const;
    inline bool match(TokenKind k) {
        if (!check(k)) return false;
        advance();
        return true;
    }
    [[nodiscard]] inline bool is_at_end() const { return current().m_kind == TokenKind::Eof; }
    Token consume(TokenKind k, std::string_view err_msg);
    void error(const SourceSpan& span, std::string_view code, std::string message);   ///< `code`: its entry in docs/errors.md (`P0012`)
    void error_here(std::string_view code, std::string message);
    [[nodiscard]] SourceSpan span_from(SourceLocation start) const;
    void begin_speculation();
    bool end_speculation(); ///< Returns true if the speculative parse had no error

    // --- nesting limit (Parser.cpp)
    /// Reports that the file nests deeper than MAX_NESTING (once) and moves to the end of the file, so that every open construct
    /// returns at once; the errors that would follow are not reported.
    void too_deep();
    /// False (after too_deep) when `extra` more levels below the open constructs would pass MAX_NESTING.
    [[nodiscard]] bool fits_nesting(int extra);
    /// Counts one open construct for the length of a scope.
    class NestingScope {
        Parser& m_parser;

    public:
        explicit NestingScope(Parser& parser) : m_parser(parser) {
            if (++m_parser.m_nesting > MAX_NESTING) m_parser.too_deep();
        }
        NestingScope(const NestingScope&) = delete;
        NestingScope& operator=(const NestingScope&) = delete;
        ~NestingScope() { --m_parser.m_nesting; }
    };

    // --- expressions (Parser.cpp)
    static int get_precedence(TokenKind k);
    ExprNode* parse_expression(int min_precedence = 0);
    ExprNode* parse_unary();
    ExprNode* parse_postfix(ExprNode* base);
    ExprNode* parse_primary();
    StructLiteralExpr* parse_braces(SourceLocation start, std::vector<SymbolID> segments, std::vector<GenericArg> generic_args, uint32_t generic_at,
                                    SymbolID home = INVALID_SYMBOL_ID);
    ExprNode* parse_path_expression();
    ExprNode* parse_intrinsic_call();
    ExprNode* parse_match_expression();                                ///< `match v { Enum::Variant(a) => expr, _ => expr }`
    ExprNode* parse_named_cast(SourceLocation start, std::string_view name, CastKind kind);
    ExprNode* parse_number();
    /// Is the '{' here the start of `{}` or `{ field: value }`? Any other '{' after a type's name starts a list of values.
    [[nodiscard]] bool looks_like_struct_body() const;
    void parse_call_arguments(CallExpr* call);
    /// `(` at peek(offset) starts `(name: T`, `() ->` / `() {` / `() =>`, or names followed by `)` and `=>` / `->` (`(x, *y) => ...`)
    [[nodiscard]] bool looks_like_lambda(size_t paren_offset) const;
    void parse_capture_list(std::vector<CaptureName>& out);            ///< `[a, b]`
    LambdaExpr* parse_lambda();                                        ///< `(params) -> R capture=[...] { body }` / `(params) => expr`
    /// A lambda's parameters: `x: T`, `x` (its type inferred) and `*x` (the value read through the reference passed); `reads`
    /// gets `const x = *<*x>;` for each `*x`, the statements the body starts with
    void parse_lambda_parameters(FunctionDeclNode* fn, std::vector<StmtNode*>& reads);
    TypeNode* inferred_type(std::string_view what, SourceSpan span);   ///< the placeholder `<infer what>` (see is_inferred_type)
    FunctionDeclNode* make_lambda_function(SourceLocation start);
    FunctionDeclNode* parse_lambda_function_decl();                    ///< `name = (params) -> R { body };` at module level

    // --- types and generics (Parser.cpp)
    [[nodiscard]] bool starts_error_type() const;
    TypeNode* parse_type(bool allow_generic_args = true);
    TypeNode* parse_type_without_optional(bool allow_generic_args);
    TypeNode* parse_computed_type(bool allow_generic_args);
    std::vector<GenericArg> parse_generic_args();
    /// `<T, U: Bound, N: usize = 4>`; `packs` allows a type pack last (`Ts...`, `Ts: Bound...`), which only functions have.
    std::vector<GenericParam> parse_generic_params(bool packs = false);
    ExprNode* parse_angle_expression();

    void collect_import_aliases();                                    ///< reads every `#import {..} as {..}` of the file before it is parsed
    /// The imported name an alias stands for (or `name` itself). A name renamed by `#import {a} as {x}` is written `x`: `a` is an error.
    [[nodiscard]] SymbolID unaliased(SymbolID name, const SourceSpan& span);

    // --- macros (ParserDecl.cpp): a definition is recorded in the module, a call is skipped (the expansion replaces its tokens later)
    [[nodiscard]] bool at_macro_call() const;                          ///< `$name` that is not the `$serialize` directive
    [[nodiscard]] bool at_macro_attribute() const;                    ///< `$[name(args)]` before a declaration
    void skip_macro_attribute(MacroPosition position);                 ///< `$[ ... ]`: balanced, recorded in the module
    void skip_macro_call(MacroPosition position);                      ///< `$name(...)`: balanced tokens, recorded in the module
    [[nodiscard]] bool at_macro_definition() const;                    ///< `macro name(`
    void parse_macro_definition(bool is_pub, size_t begin, bool is_pkg = false, bool is_mod = false);

    // --- declarations (ParserDecl.cpp)
    DeclNode* parse_declaration();
    AttributeNode parse_attribute();
    void parse_module_header();
    /// `#params A = 0, B = 1;`: the module's template parameters, written once in its main unit.
    /// `record` false: an already reported misplaced `#params`, read only to skip it.
    void parse_params_directive(bool record = true);
    /// `#str NAME = "text", ...;`: string parameters of the file (private constants the command line may replace).
    void parse_str_directive();
    void parse_prefix_directive();
    /// `NAME [= default], ...` up to `close` (not consumed): `>` after a `module` line, `;` after `#params`.
    std::vector<ModuleParam> parse_param_list(TokenKind close);
    /// `[name]` after a module name or `#import`: the name of a part (one identifier). `before` is what precedes it, for messages.
    SymbolID parse_part_name(const std::string& before);
    ImportDeclNode* parse_import();
    /// Parses `[@root:]a:b:c` into `imp` and returns it as written; empty after a reported error.
    std::string parse_import_path(ImportDeclNode& imp);
    std::string parse_module_path();
    DeclNode* parse_conditional_decl(std::vector<AttributeNode> attrs);
    FunctionDeclNode* parse_function(bool is_async);
    [[nodiscard]] TypeNode* parse_tuple_type(bool c_layout, bool allow_generic_args, SourceLocation start);   ///< `(A, B)` / `@c(A, B)`, at the '('
    void mark_literal_function(FunctionDeclNode* fn, bool is_pre);   ///< `post literal fn ms(n: i64)`: checked, renamed `literal ms` (`literal ms f64` for the f64 form); `pre literal fn re(text: StringView)`: `literal pre re`
    [[nodiscard]] ExprNode* literal_suffix_call(ExprNode* literal, const Token& number);   ///< `250ms`: the call of the suffix's literal fn
    /// `@noalias` or `@noalias(n)` before a parameter, if it is there; `count` is the text between the parentheses.
    bool parse_noalias(SymbolID& count);
    void check_noalias_parameters(const FunctionDeclNode* fn);
    void parse_parameters(FunctionDeclNode* fn);
    /// A pack parameter `args: Ts...` is the last one, has no default and names the function's type pack, which nothing else names.
    void check_pack_parameters(FunctionDeclNode* fn);
    SymbolID parse_function_name_token();
    InterfaceDeclNode* parse_interface();
    RulesetDeclNode* parse_ruleset();                                  ///< `ruleset Name<T> { requires ...; }` / `ruleset Name<T> = ...;`
    [[nodiscard]] bool looks_like_requires_params() const;            ///< `requires (name: T, ...)` rather than `requires (N > 0)`
    /// `requires <condition>` after a signature or a field; null when there is none.
    ConstraintNode* parse_condition_clause();
    ConstraintNode* parse_constraint();                                ///< `A<T> || B<T>`, `&&`, `!`, `T: Shape`, `(const expr)`
    ConstraintNode* parse_constraint_and();
    ConstraintNode* parse_constraint_unary();
    ClassDeclNode* parse_class(bool is_struct);
    void parse_impl(ModuleAST* module_ast);
    FunctionDeclNode* parse_ctor_or_dtor(SymbolID owner, const std::vector<GenericArg>& owner_args, bool in_impl);
    BlueprintDeclNode* parse_blueprint();
    NamespaceDeclNode* parse_namespace(bool is_pub, bool is_pkg = false, bool is_mod = false);
    UseDeclNode* parse_use();
    void parse_forwarding_body(FunctionDeclNode* fn);
    /// `@pre(cond) @post(cond)` after a function's signature, before its `;` or body.
    void parse_contracts(FunctionDeclNode* fn);
    TypeAliasDeclNode* parse_type_alias();
    EnumDeclNode* parse_enum();
    VarDeclNode* parse_var_decl();
    void synchronize_declaration();

    // --- statements (ParserDecl.cpp)
    BlockStmt* parse_block();
    StmtNode* parse_statement();
    StmtNode* parse_binding(SourceLocation start);   ///< `var (a, b) = e;` / `var { x, y } = p;`: the hidden variable; the named ones wait in m_extra_statements
    StmtNode* parse_if();
    StmtNode* parse_while();
    /// `(var x = f(); ...)` after `if`, `while` or `match`: does the clause start with a declaration?
    [[nodiscard]] bool at_init_clause() const;
    /// `(var x = f(); x > 2)`: the declaration (it consumes its ';'), then the condition (or the value matched) up to the ')'.
    bool parse_init_clause(DeclStmt*& init, ExprNode*& condition);
    /// `{ first; second }`: the scope an init clause lives in, spanning `span`.
    BlockStmt* scope_of(StmtNode* first, StmtNode* second, SourceSpan span);
    StmtNode* parse_for();
    /// The rest of `for (i in a..b)` / `for (i in a..=b)`, from the '..' on: written as a loop over a counter.
    StmtNode* parse_for_range(SourceLocation start, ForStmt* stmt, ExprNode* low, SymbolID name, SourceSpan name_span, bool read_only);
    ExprNode* parse_list_literal(SourceLocation start);   ///< `@list(3, 1, 4)`: braces with the type `[@type_of(v); 3]`
    StmtNode* parse_for_in(SourceLocation start, ForStmt* stmt);   ///< the `for (x in v)` forms, written as a loop over an iterator; null when not one
    StmtNode* parse_match();
    bool parse_match_pattern(MatchArm& arm);
    bool parse_match_pattern_head(MatchArm& arm);   ///< `_`, a name, scalar values or `Enum::Variant(...)`
    bool parse_variant_pattern(MatchArm& arm);      ///< `Enum::Variant` with an optional `(a, _, 0)`
    bool parse_match_guard(MatchArm& arm);          ///< an optional `if condition`                           ///< the pattern of one arm; false after a reported error
    StmtNode* parse_conditional_stmt();
    /// `@for (x in args) { ... }`: the body once per value of a pack.
    StmtNode* parse_pack_for_stmt();
    [[nodiscard]] static bool mentions_pack_length(const ExprNode* expr);
    void synchronize_statement();
};

} // namespace fool
