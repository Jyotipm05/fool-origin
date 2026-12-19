//
// Created by jmbab on 05-11-2026.
//

/**
 * @file SymbolTable.ixx
 * @brief Module interface for the semantic passes:
 *        compile-time evaluation, Pass 0 target pruning / symbol collection,
 *        Pass 1 module graph, and Pass 2 type checking.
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

export module fool.sema;

import fool.common;
import fool.diagnostics;
import fool.lexer;
import fool.ast;
import fool.bmi;
import fool.macros;
import fool.manifest;
import fool.resolve;

export namespace fool {

// =============================================================================================
// Target configuration
// =============================================================================================

/**
 * @struct TargetConfig
 * @brief Platform configuration passed by the compiler build driver flag (--target).
 */
struct TargetConfig {
    // 1. Member variables FIRST on top with 'm_' prefix
    std::string m_os{"linux"};
    std::string m_arch{"x86_64"};
    uint8_t m_pointer_width{64};

    // 2. Constructors in the MIDDLE
    TargetConfig() = default;
    TargetConfig(std::string os, std::string arch, uint8_t ptr_width)
        : m_os(std::move(os)), m_arch(std::move(arch)), m_pointer_width(ptr_width) {}

    // 3. Member functions LAST at the bottom
    /// 'posix' / 'unix' match every POSIX-like OS; any other value must match exactly.
    [[nodiscard]] bool os_matches(std::string_view value) const;
    [[nodiscard]] bool arch_matches(std::string_view value) const;
    /// Is `key` a target a file name may write after `@` (`linux`, `posix`, `x86_64`, `epoll`, ...)?
    [[nodiscard]] static bool is_file_target(std::string_view key);
    /// The known `@target` keys, comma-separated, for messages.
    [[nodiscard]] static std::string file_target_list();
    /// Does the `@target` `key` match this target? (An unknown key matches: the file-name error reports it.)
    [[nodiscard]] bool file_target_matches(std::string_view key) const;
    /// Does this file apply to the target: do all the `@target`s of its name match (`mutex@linux.fex`, `io@posix@x86_64.fl`)?
    [[nodiscard]] bool file_applies(const std::filesystem::path& path) const;
    /// Canonical triple-like text, e.g. `linux-x86_64`.
    [[nodiscard]] std::string to_string() const { return m_os + "-" + m_arch; }
};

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
    int64_t m_int{0};
    double m_float{0.0};
    bool m_bool{false};

    // 2. Constructors
    ConstValue() = default;
    static ConstValue from_int(int64_t v) { ConstValue c; c.m_kind = Kind::Int; c.m_int = v; return c; }
    static ConstValue from_float(double v) { ConstValue c; c.m_kind = Kind::Float; c.m_float = v; return c; }
    static ConstValue from_bool(bool v) { ConstValue c; c.m_kind = Kind::Bool; c.m_bool = v; return c; }

    // 3. Member functions
    [[nodiscard]] bool truthy() const {
        switch (m_kind) {
            case Kind::Int: return m_int != 0;
            case Kind::Float: return m_float != 0.0;
            case Kind::Bool: return m_bool;
        }
        return false;
    }
    [[nodiscard]] double as_double() const {
        return m_kind == Kind::Float ? m_float : (m_kind == Kind::Bool ? (m_bool ? 1.0 : 0.0) : static_cast<double>(m_int));
    }
    [[nodiscard]] int64_t as_int() const {
        return m_kind == Kind::Int ? m_int : (m_kind == Kind::Bool ? (m_bool ? 1 : 0) : static_cast<int64_t>(m_float));
    }
    [[nodiscard]] std::string to_string() const;
};

using ConstTable = std::unordered_map<SymbolID, ConstValue>;

/// The `constx fn` functions a constant expression may call, by qualified name (`ns::name`), as declared so far.
using ConstFunctions = std::unordered_map<SymbolID, const FunctionDeclNode*>;

struct ConstFrame;        ///< the locals of one running `constx fn`
struct ConstRun;          ///< what one constant evaluation shares: its step count, call depth and call chain
class ConstInterpreter;   ///< runs the body of a `constx fn` (ConstEval.cpp)

/**
 * @class ConstEvaluator
 * @brief Evaluates constant expressions: literals, named constants, `def(NAME)`, unary and binary operators, and calls of `constx fn`.
 * @details Replaces the former string-based @if evaluator. Works on the parsed expression tree so
 *          `&&`, `||`, `!`, parentheses and comparisons compose correctly.
 */
class ConstEvaluator {
    // 1. Member variables FIRST on top with 'm_' prefix
    const ConstTable& m_table;
    DiagnosticEngine& m_diag;
    unsigned m_pointer_width{64}; ///< Width of usize/isize on the target, for constant casts
    SymbolID m_namespace{INVALID_SYMBOL_ID}; ///< Qualified namespace the expression sits in: bare names try its constants first
    const ConstFunctions* m_functions{nullptr}; ///< The `constx fn` that calls may reach; nullptr: calls are not constant expressions
    ConstFrame* m_frame{nullptr};            ///< Inside a `constx fn`: its locals, which names find before the constants
    ConstRun* m_run{nullptr};                ///< Inside a call: the limits and the call chain it shares with the calls around it

    friend class ConstInterpreter;

public:
    // 2. Constructors and Destructors in the MIDDLE
    ConstEvaluator(const ConstTable& table, DiagnosticEngine& diag, unsigned pointer_width = 64,
                   SymbolID qualified_namespace = INVALID_SYMBOL_ID, const ConstFunctions* functions = nullptr)
        : m_table(table), m_diag(diag), m_pointer_width(pointer_width), m_namespace(qualified_namespace), m_functions(functions) {}
    /// The evaluator only keeps a reference; binding it to a temporary would leave it dangling.
    ConstEvaluator(const ConstTable&& table, DiagnosticEngine& diag, unsigned pointer_width = 64,
                   SymbolID qualified_namespace = INVALID_SYMBOL_ID, const ConstFunctions* functions = nullptr) = delete;

    // 3. Member functions LAST at the bottom
    /// Returns nullopt (after reporting, unless `report` is false) if `expr` is not a constant expression.
    [[nodiscard]] std::optional<ConstValue> evaluate(const ExprNode* expr, bool report = true) const;

private:
    [[nodiscard]] std::optional<ConstValue> eval_unary(const UnaryExpr* expr, bool report) const;
    [[nodiscard]] std::optional<ConstValue> eval_binary(const BinaryExpr* expr, bool report) const;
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

/// Renders a type for diagnostics and signature comparison, e.g. `&const Span<u8>`.
std::string type_to_string(const TypeNode* type);
/// An expression as source-like text (`(a + b)`, `x.len()`): how `@type_of(...)` appears in a type's text.
std::string expression_to_string(const ExprNode* expr);

/// A source file name read by the grammar `stem [.part] [@target]... .fo|.fl|.fex` (`http.parse@linux.fl`).
struct SourceFileName {
    std::string m_stem;                    ///< `http`
    std::string m_part;                    ///< `parse`; empty when the file is not a part
    std::vector<std::string> m_targets;    ///< `linux`, in the order written
    std::string m_error;                   ///< why the name breaks the grammar; empty when it does not
};
/// Reads a file name by the grammar (an unknown or repeated `@target` is an error too).
SourceFileName parse_source_file_name(const std::filesystem::path& path);
/// For a name in the old platform style (`file_posix.fl`), the name it now needs (`file@posix.fl`); empty otherwise.
std::string old_platform_file_rename(const std::filesystem::path& path);

/// The privacy unit of a source file: directory, stem and part, without the `@target`s. `a/mutex.fo`, `a/mutex.fl` and
/// `a/mutex@linux.fex` all give `a/mutex`, so they see each other's private declarations; `a/mutex.lock.fl` gives `a/mutex.lock`.
std::string unit_key(std::string_view file);

/// Records the defining file on every declaration of `module` (including inside top-level @if blocks)
/// so diagnostics point at the right file even when several files are analysed together.
void assign_source_file(ModuleAST* module, std::string_view path);

/// Records the module a file belongs to (its full name, see `ModuleGraphPass1::place_in_module`) on the file and on every
/// declaration in it.
void assign_source_module(ModuleAST* module, SymbolID name);

// =============================================================================================
// Pass 0: target pruning and out-of-order symbol collection
// =============================================================================================

class SymbolTablePass0;

/**
 * @struct ImportedModule
 * @brief What one `#import` makes visible: a module's symbol table, narrowed to the files the import's path named and,
 *        for `#import {a, b} from path`, to those names.
 * @details A module reached through a `pub #import` of an imported module is a *re-export*: it appears as a view of its
 *          own (`m_direct` false) with the importing module's alias and selection applied.
 */
struct ImportedModule {
    // 1. Member variables
    SymbolID m_name{INVALID_SYMBOL_ID};                  ///< the imported module
    const SymbolTablePass0* m_table{nullptr};
    const ImportDeclNode* m_decl{nullptr};               ///< the import that brought this in
    SymbolID m_alias{INVALID_SYMBOL_ID};                 ///< the last segment of the import path: `io::print`
    std::set<std::string> m_units;                       ///< privacy units (files) the path named; empty means every file
    bool m_selective{false};                             ///< `{a, b} from`: only `m_only` is visible
    std::set<std::string, std::less<>> m_only;
    std::map<SymbolID, SymbolID> m_aliases;              ///< `#import {a} as {x}`: `x` -> `a` (functions and variables are found under the new name)
    bool m_is_pub{false};                                ///< `pub #import`: importers of this module see it too
    bool m_direct{true};
    mutable std::unordered_map<std::string_view, bool> m_file_cache;

    // 2. Member functions
    /// The first segment of `key` (`math` for `math::sqrt`) is one of the selected names, or nothing was selected.
    [[nodiscard]] bool admits_name(SymbolID key) const;
    /// What `name` is called in the imported module: the original of an alias, else `name`.
    [[nodiscard]] SymbolID original_of(SymbolID name) const {
        const auto found = m_aliases.find(name);
        return found == m_aliases.end() ? name : found->second;
    }
    /// `file` belongs to one of the named files.
    [[nodiscard]] bool admits_file(std::string_view file) const;
    [[nodiscard]] bool admits(SymbolID key, const DeclNode* decl) const {
        return decl != nullptr && admits_name(key) && admits_file(decl->m_file);
    }
};

/**
 * @class SymbolTablePass0
 * @brief Pass 0 symbol engine responsible for target filtering and out-of-order symbol collection.
 * @details Never mutates the AST: the set of active declarations (after `@target` pruning and
 *          top-level `@if` selection) is kept in the table, so one AST can be analysed under several
 *          module-parameter instantiations.
 */
class SymbolTablePass0 {
    // 1. Member variables FIRST on top with 'm_' prefix
    TargetConfig m_target;
    DiagnosticEngine& m_diag;
    ConstTable m_definitions;                  ///< Module parameters and top-level `constx` values
    ConstFunctions m_const_functions;          ///< `constx fn` declared so far, for the constant expressions that follow them
    std::vector<DeclNode*> m_active_decls;     ///< Flattened, pruned declarations in source order
    std::vector<ImportDeclNode*> m_import_decls;
    std::vector<ImportedModule> m_imports;     ///< one per resolved `#import` target
    std::vector<ImportedModule> m_views;       ///< what is visible: the imports plus what they re-export
    std::vector<ImportedModule> m_exports;     ///< what importers of this module see through its `pub #import`s
    std::unordered_map<SymbolID, std::vector<FunctionDeclNode*>> m_functions; ///< Free functions by name
    std::unordered_map<SymbolID, std::vector<FunctionDeclNode*>> m_methods;   ///< `Owner::name` and class-body methods, keyed by owner
    std::unordered_map<SymbolID, ClassDeclNode*> m_classes;
    std::unordered_map<SymbolID, InterfaceDeclNode*> m_interfaces;
    std::unordered_map<SymbolID, RulesetDeclNode*> m_rulesets;   ///< `ruleset Name<T> { ... }`: conditions on types
    std::vector<ImplDeclNode*> m_impls;                      ///< every `impl Interface for Type` of this module
    std::unordered_map<SymbolID, BlueprintDeclNode*> m_blueprints;
    std::unordered_map<SymbolID, EnumDeclNode*> m_enums;
    std::unordered_map<SymbolID, VarDeclNode*> m_globals;
    std::map<SymbolID, std::vector<const MacroDef*>> m_macros; ///< the macros of the module's files (already expanded: kept to check selective imports)
    std::set<SymbolID> m_namespaces;                           ///< qualified names (`a`, `a::b`) of the namespaces of this module
    std::set<std::pair<SymbolID, SymbolID>> m_pub_functions;   ///< (owner, qualified name) of every function some declaration marks `pub`
    std::set<SymbolID> m_pub_globals;                          ///< qualified names of the globals some declaration marks `pub`
    std::set<std::pair<SymbolID, SymbolID>> m_pkg_functions;   ///< ... marks `pkg`
    std::set<SymbolID> m_pkg_globals;
    std::set<std::pair<SymbolID, SymbolID>> m_mod_functions;   ///< ... marks `mod`
    std::set<SymbolID> m_mod_globals;
    size_t m_pruned_count{0};
    SymbolID m_own_module{INVALID_SYMBOL_ID};   ///< the module collected (project mode); INVALID: every declaration counts as this module's
    const std::map<SymbolID, std::string>* m_module_packages{nullptr};   ///< module -> its package (project mode); null: one package
    std::string m_own_package;                                           ///< the package of the module collected
    enum class Marks : uint8_t { Pub, Pkg, Mod };
    /// Another declaration of the same function or constant (in this table or an imported one) carries the mark.
    [[nodiscard]] bool marked_by_twin(const DeclNode* decl, Marks marks) const;

    /// A `#friend`: the unit that wrote it sees the private declarations of `m_units` (of `m_names` and their members when selective).
    struct FriendAccess {
        const ImportDeclNode* m_decl{nullptr};
        std::string m_viewer;                 ///< `unit_key` of the file that wrote it
        std::set<std::string> m_units;        ///< `unit_key` of the befriended files
        bool m_own_module{false};             ///< the befriended files belong to this module
    };
    std::vector<FriendAccess> m_friends;

public:
    // 2. Constructors in the MIDDLE
    SymbolTablePass0(TargetConfig target, DiagnosticEngine& diag);
    ~SymbolTablePass0() = default;

    // 3. Member functions LAST at the bottom
    /// Evaluates module parameter defaults (or the caller-supplied overrides) into the definition table.
    void define_parameters(const std::vector<ModuleParam>& params, const ConstTable& overrides = {});
    /// Collects the active declarations of `module`; only those of `section` when it is valid.
    void collect_declarations(const ModuleAST* module, SymbolID section = INVALID_SYMBOL_ID);
    /// Gives each method of an `impl` block that wrote no receiver the receiver of its declaration in the class (or blueprint).
    /// Call it once after every file of the module was collected.
    void resolve_inherited_receivers();
    /// Adds one module an import resolved to. `units` are the privacy units the import's path named (empty: all files).
    void add_import(const ImportDeclNode* decl, SymbolID module, const SymbolTablePass0* table, std::set<std::string> units);
    /// Checks the names of every `#import {a, b} from path`: each must exist in the imported files and be usable here.
    void check_selective_imports() const;
    /// Records a `#friend`: the unit that wrote `decl` may use the private declarations of `units` (of this module when `own_module`).
    void add_friend(const ImportDeclNode* decl, std::set<std::string> units, bool own_module);
    /// Checks the names of every `#friend {a, b} from path` of files of this module: each must be declared in the befriended files.
    void check_friend_names() const;
    void define(const SymbolID name, const ConstValue &value) { m_definitions[name] = value; }

    [[nodiscard]] FunctionDeclNode* find_function(SymbolID name) const;
    // This module's own declarations only (no imports).
    [[nodiscard]] ClassDeclNode* find_local_class(SymbolID name) const { auto it = m_classes.find(name); return it == m_classes.end() ? nullptr : it->second; }
    [[nodiscard]] EnumDeclNode* find_local_enum(SymbolID name) const { auto it = m_enums.find(name); return it == m_enums.end() ? nullptr : it->second; }
    [[nodiscard]] InterfaceDeclNode* find_local_interface(SymbolID name) const { auto it = m_interfaces.find(name); return it == m_interfaces.end() ? nullptr : it->second; }
    [[nodiscard]] RulesetDeclNode* find_local_ruleset(SymbolID name) const { auto it = m_rulesets.find(name); return it == m_rulesets.end() ? nullptr : it->second; }
    [[nodiscard]] BlueprintDeclNode* find_local_blueprint(SymbolID name) const { auto it = m_blueprints.find(name); return it == m_blueprints.end() ? nullptr : it->second; }
    [[nodiscard]] VarDeclNode* find_local_global(SymbolID name) const { auto it = m_globals.find(name); return it == m_globals.end() ? nullptr : it->second; }
    [[nodiscard]] FunctionDeclNode* find_method(SymbolID owner, SymbolID name) const;
    [[nodiscard]] ClassDeclNode* find_class(SymbolID name) const;
    [[nodiscard]] InterfaceDeclNode* find_interface(SymbolID name) const;
    /// The class named by `cls`'s base (`class Dog: Animal`), or nullptr when it has none or the base is not a visible class.
    [[nodiscard]] ClassDeclNode* base_class(const ClassDeclNode* cls) const;
    /// `find_method` that also looks through the base classes; `declared_in` receives the class the method is declared in.
    [[nodiscard]] FunctionDeclNode* find_method_inherited(SymbolID owner, SymbolID name, SymbolID* declared_in = nullptr) const;
    [[nodiscard]] RulesetDeclNode* find_ruleset(SymbolID name) const;
    [[nodiscard]] const std::vector<ImplDeclNode*>& impls() const { return m_impls; }
    [[nodiscard]] BlueprintDeclNode* find_blueprint(SymbolID name) const;
    [[nodiscard]] EnumDeclNode* find_enum(SymbolID name) const;
    [[nodiscard]] VarDeclNode* find_global(SymbolID name) const;
    [[nodiscard]] bool is_known_global(SymbolID name) const;
    /// Resolves `alias::function` against the imports (alias = last segment of the module path).
    [[nodiscard]] FunctionDeclNode* find_function_in_import(SymbolID alias, SymbolID name) const;
    [[nodiscard]] bool is_import_alias(SymbolID alias) const;
    /// `ns::f` or `outer::inner::f` (or `alias::ns::f` through an import): a function declared inside a namespace. From inside
    /// namespace `current` the path may also be relative to it or to an enclosing namespace (`inner::f` inside `outer`).
    [[nodiscard]] FunctionDeclNode* find_namespace_function(const std::vector<SymbolID>& path, SymbolID current = INVALID_SYMBOL_ID) const;
    [[nodiscard]] VarDeclNode* find_namespace_global(const std::vector<SymbolID>& path, SymbolID current = INVALID_SYMBOL_ID) const;
    /// A function called as `name` from inside namespace `current` (innermost first), else the plain lookup.
    [[nodiscard]] FunctionDeclNode* find_function_from(SymbolID current_namespace, SymbolID name) const;
    [[nodiscard]] VarDeclNode* find_global_from(SymbolID current_namespace, SymbolID name) const;
    [[nodiscard]] bool is_namespace(SymbolID qualified) const;
    /// Is `first` the name of a namespace visible from inside `current` (itself, or nested in an enclosing one)?
    [[nodiscard]] bool is_namespace_from(SymbolID current, SymbolID first) const;
    /// Is the declaration marked `pub`, or does another declaration of the same function or constant (the `.fo` side of a `.fl`
    /// definition, say) mark it?
    [[nodiscard]] bool is_public(const DeclNode* decl) const;
    /// Is the declaration marked `pkg` / `mod`, by itself or by another declaration of the same function or constant?
    [[nodiscard]] bool is_package_visible(const DeclNode* decl) const;
    [[nodiscard]] bool is_module_visible(const DeclNode* decl) const;
    /// Whether code in `viewing_file` may use `decl`: it is public, both live in the same privacy unit, it is `mod` and of this
    /// module, it is `pkg` and of this package, or the viewing unit is a `#friend` of the declaring one.
    [[nodiscard]] bool is_accessible(const DeclNode* decl, std::string_view viewing_file) const;
    /// `module` (a declaration's `m_module`) is the module being checked, or a part of the same module (`net:http[parse]` and
    /// `net:http` are one module for `mod`).
    [[nodiscard]] bool is_own_module(SymbolID module) const;
    /// `module` belongs to the package of the module being checked (always true when packages are not known: file mode).
    [[nodiscard]] bool is_own_package(SymbolID module) const;
    /// The packages of the modules (`ModuleGraphPass1::module_packages`) and the package of the module this table collects.
    void set_packages(const std::map<SymbolID, std::string>* packages, std::string own) {
        m_module_packages = packages;
        m_own_package = std::move(own);
    }
    /// The unit of `viewing_file` is a `#friend` of the unit of `declared_in` for the declaration (or member of the type) `name`.
    [[nodiscard]] bool friend_sees(std::string_view declared_in, SymbolID name, std::string_view viewing_file) const;

    [[nodiscard]] const std::vector<DeclNode*>& active_declarations() const { return m_active_decls; }
    [[nodiscard]] const std::vector<ImportDeclNode*>& import_declarations() const { return m_import_decls; }
    [[nodiscard]] const std::unordered_map<SymbolID, std::vector<FunctionDeclNode*>>& functions() const { return m_functions; }
    [[nodiscard]] const std::unordered_map<SymbolID, std::vector<FunctionDeclNode*>>& methods() const { return m_methods; }
    [[nodiscard]] const ConstTable& definitions() const { return m_definitions; }
    [[nodiscard]] const ConstFunctions& const_functions() const { return m_const_functions; }
    [[nodiscard]] const TargetConfig& target() const { return m_target; }
    [[nodiscard]] size_t pruned_count() const { return m_pruned_count; }
    [[nodiscard]] DiagnosticEngine& diagnostics() const { return m_diag; }

private:
    bool evaluate_target_attributes(const DeclNode* decl);
    void collect_one(DeclNode* decl, SymbolID section);
    void register_declaration(DeclNode* decl);
    void validate_attributes(const DeclNode* decl);
    bool select_branch_conditions(const std::vector<ExprNode*>& conditions, size_t& chosen);
};

// =============================================================================================
// Pass 1: module graph
// =============================================================================================

/**
 * @struct ModuleFile
 * @brief One parsed source file contributing declarations to a module.
 */
struct ModuleFile {
    // 1. Member variables
    std::filesystem::path m_path;
    FileRole m_role{FileRole::Implementation};
    ModuleAST* m_ast{nullptr};
};

/**
 * @struct ModuleInstantiation
 * @brief A distinct set of template arguments an importer requested for a parameterized module.
 */
struct ModuleInstantiation {
    // 1. Member variables
    std::string m_key;      ///< Canonical text such as `examples::import_templates<ASIO_IOURING_ON=1>@linux-x86_64`
    ConstTable m_overrides;
    std::vector<std::pair<SymbolID, std::string>> m_requested_by;   ///< each import that asked for it: its module and `file:line`
};

/// One module an import brings in, with the privacy units (files) the import's path named in it.
struct ResolvedImportTarget {
    // 1. Member variables
    SymbolID m_module{INVALID_SYMBOL_ID};
    std::set<std::string> m_units;        ///< `unit_key` of each named file; the import sees only declarations from these
};

/// What an `#import` resolved to: a path can name several files, and those can belong to several modules.
struct ResolvedImport {
    // 1. Member variables
    std::vector<ResolvedImportTarget> m_targets;
    std::set<std::string> m_friend_units;   ///< `#friend` of files of the importing module: their `unit_key` (nothing is imported from them)
};

/**
 * @struct ModuleNode
 * @brief Represents a module within the Pass 1 dependency graph.
 */
struct ModuleNode {
    // 1. Member variables FIRST on top with 'm_' prefix
    SymbolID m_name{INVALID_SYMBOL_ID};
    std::vector<ModuleFile> m_files;
    std::vector<ModuleParam> m_parameters;
    std::filesystem::path m_parameters_file;   ///< the one file whose `module` line wrote `m_parameters`
    std::vector<SymbolID> m_dependencies;
    std::vector<ModuleInstantiation> m_instantiations;

    // 2. Constructors in the MIDDLE
    ModuleNode() = default;
};

/**
 * @struct ModulePackage
 * @brief The package a source file belongs to, as far as module names are concerned.
 */
struct ModulePackage {
    std::string m_name;                    ///< `std`, the `fool.toml` name or the installed folder; empty for a local root without `fool.toml`
    bool m_local{true};                    ///< the project being built: its module names are printed without the package
    std::filesystem::path m_source_root;   ///< where file-module names count from (`src` / `lib` of a package with `fool.toml`, else its root)
    std::string m_key;                     ///< what `pkg` compares: the name for other packages, `local:<project folder>` for a local one
};

/**
 * @class ModuleGraphPass1
 * @brief Pass 1 Module Graph: indexes source files by the module they belong to, resolves
 *        imports (including template arguments), and produces a topological compilation order.
 * @details A file's `module net:http;` line names its module; units of any folders of one package that name the same module form
 *          it. A unit with no `module` line is a module of its own, named by its import path (`file_module_name`). A module
 *          belongs to its package: other packages' modules are `<package>:<name>` (`std:core`), the local package's are `<name>`.
 *          Units (same stem) are the privacy boundary inside a module.
 */
class ModuleGraphPass1 {
    // 1. Member variables FIRST on top with 'm_' prefix
    Arena& m_arena;
    DiagnosticEngine& m_diag;
    TargetConfig m_target;
    std::vector<std::filesystem::path> m_search_paths;
    std::vector<std::filesystem::path> m_extra_projects;   ///< projects compiled without being search roots (the `--build` entry's)
    std::map<std::string, ModuleNode> m_modules;   ///< Ordered by name for deterministic output
    std::vector<SymbolID> m_topological_order;
    std::vector<ModuleFile> m_files;                       ///< every parsed file, in the order it was added
    std::set<std::string> m_loaded;                        ///< normalized paths of those files
    std::map<const ImportDeclNode*, ResolvedImport> m_resolved;
    std::filesystem::path m_std_root{"stdlib"};            ///< what `@std:` means
    mutable std::map<std::string, Manifest> m_manifests;   ///< `fool.toml` / `overwrite.toml` of each project folder, loaded on first use
    ResolveOptions m_resolve_options;                      ///< `--locked`, `--update-lock`
    mutable std::optional<Resolution> m_resolution;        ///< the packages' versions for the workspace, resolved on first use
    std::map<std::string, std::string> m_unit_modules;     ///< unit (`unit_key`) -> its module, so a unit's files agree
    std::map<std::string, std::filesystem::path> m_file_modules;    ///< modules of units without a `module` line -> one of their files
    std::map<std::string, std::filesystem::path> m_named_modules;   ///< modules named by a `module` line -> the first file naming it
    std::map<SymbolID, std::string> m_module_packages;     ///< module -> `ModulePackage::m_key` of its files, for `pkg`
    std::map<std::string, std::vector<std::pair<std::filesystem::path, std::string>>> m_module_lines;   ///< package source root -> its files' `module` lines (read on demand)
    std::set<std::string> m_skipped_files;                 ///< platform files whose `@target`s do not match the target
    size_t m_indexed_files{0};
    BMICacheManager* m_cache{nullptr};   ///< optional `.flbmi` cache used instead of re-parsing unchanged files

    /// A file that defines or calls macros: parsed once without them (to read its imports), and again once they are expanded.
    struct PendingMacroFile {
        size_t m_file{0};                ///< index in `m_files`
        std::vector<Token> m_tokens;     ///< the whole file; lexemes are interned, so they outlive the source text
        ModuleAST* m_first{nullptr};
        std::string m_expanded;          ///< the source text after expansion (`--expand`)
    };
    std::vector<PendingMacroFile> m_pending_macros;
    std::map<std::string, MacroScope> m_macro_scopes;   ///< by file path: the macros each pending file can call

public:
    /// The folder of the nearest `fool.toml` at or above `dir` (empty when there is none): the project a file belongs to.
    [[nodiscard]] std::filesystem::path project_dir_of(const std::filesystem::path& dir) const { return find_manifest_dir(dir); }
    // 2. Constructors and Destructors in the MIDDLE
    ModuleGraphPass1(Arena& arena, DiagnosticEngine& diag, TargetConfig target);
    ~ModuleGraphPass1() = default;

    // 3. Member functions LAST at the bottom
    void add_search_path(const std::filesystem::path& path);
    /// The platform files left out because their `@target`s do not match (for `--verbose`).
    [[nodiscard]] const std::set<std::string>& skipped_files() const { return m_skipped_files; }
    /// Adds a project that is compiled but not indexed (the project of the `--build` entry): its dependencies are resolved with
    /// those of the search roots' projects. Call before anything resolves packages.
    void add_project(const std::filesystem::path& dir);
    /// Parses files through `cache` (nullptr: always parse). The cache must outlive the graph.
    void set_cache(BMICacheManager* cache) { m_cache = cache; }
    /// Parses every source file below the search paths that applies to the target.
    void index_search_paths();
    /// Parses one file and registers it under its module (its `module` line, else its own file module).
    void add_source_file(const std::filesystem::path& path);
    /// Puts a parsed file in its module: the name its `module` line declares, or its file-module name, prefixed with the package
    /// unless the package is local. Reports a line that repeats its own package's name, records the module on the file and its
    /// declarations (`assign_source_module`), and returns the full name; `named` says whether a `module` line chose it.
    std::string place_in_module(ModuleAST* ast, const std::filesystem::path& path, bool* named = nullptr) const;
    /// How `fool.lock` is treated when the packages are resolved (before `index_search_paths`).
    void set_resolve_options(const ResolveOptions& options) { m_resolve_options = options; }
    /// Where `@std:` points (default `stdlib`).
    void set_std_root(const std::filesystem::path& root) { m_std_root = root; }
    /// Resolves imports (loading the files they name that were not indexed yet), validates template arguments and
    /// records instantiations.
    bool resolve_imports();
    /// Expands the macro calls of the files that have any (after `resolve_imports`, which tells which macros each file can see)
    /// and parses those files again. Everything after this sees ordinary code.
    bool expand_macros();
    /// The expanded source of every file that uses macros, for `foolc --expand`.
    [[nodiscard]] std::string expanded_sources() const;
    /// The modules and files an import resolved to (null before `resolve_imports`, or when it did not resolve).
    [[nodiscard]] const ResolvedImport* resolved_import(const ImportDeclNode* decl) const;
    /// A `#friend` of `units` of the module `owner`, written in the module `importer`: reports what `owner`'s `#grant`s do not allow.
    void check_friend_grants(const ImportDeclNode& imp, const std::string& spelled, const std::string& importer, const std::string& owner,
                             const std::set<std::string>& units);
    /// A report of the projects behind the search paths: their manifests, folders, collections and where each dependency resolves.
    [[nodiscard]] std::string describe_projects() const;
    /// Orders modules so dependencies come first; reports import cycles.
    bool sort_topological();
    /// The manifest of the project in `dir` (defaults when it has no `fool.toml`); loaded once, so its problems are reported once.
    [[nodiscard]] const Manifest& manifest_for(const std::filesystem::path& dir) const;
    /// The versions resolved for the dependency graph of the workspace projects (resolved, and reported, on first use).
    [[nodiscard]] const Resolution& resolution() const;

    [[nodiscard]] const std::vector<SymbolID>& get_compilation_order() const { return m_topological_order; }
    [[nodiscard]] const ModuleNode* get_module(SymbolID name) const;
    [[nodiscard]] const std::map<std::string, ModuleNode>& modules() const { return m_modules; }
    /// The package of each module (what `pkg` visibility compares).
    [[nodiscard]] const std::map<SymbolID, std::string>& module_packages() const { return m_module_packages; }
    [[nodiscard]] size_t indexed_file_count() const { return m_indexed_files; }
    [[nodiscard]] const TargetConfig& target() const { return m_target; }

private:
    /// The file-system location (without extension) an import path names, or empty with `error` set.
    [[nodiscard]] std::filesystem::path import_base(const ImportDeclNode& imp, const std::filesystem::path& from, std::string& error) const;
    /// Indexed files named by `base`: those of the unit `base`, else those directly inside the folder `base`.
    [[nodiscard]] std::vector<size_t> match_files(const std::filesystem::path& base) const;
    /// Loads the files `base` names from disk (a unit, else a folder); true when it found any.
    bool load_from_disk(const std::filesystem::path& base);
    /// `#import [part];` in a file of `module_name`: the part `owner[part]` of the same module, which must exist.
    void resolve_part_import(ImportDeclNode& imp, const std::string& module_name, const std::string& spelled, std::set<std::string>& dependencies);
    /// After a unit with a `module` line was loaded from disk: loads the other units of its package that write the same line,
    /// since a named module's units use each other without imports.
    void load_module_units(const std::filesystem::path& file);
    /// The project root for a file: the folder with `fool.toml` above it, else the search root holding it.
    [[nodiscard]] std::filesystem::path project_root(const std::filesystem::path& file) const;
    /// The package of a file: `std` under the standard library root; the package folder in the project's `packages` folder or a
    /// collection (its `fool.toml` name when it has one); else the local project, named by its `fool.toml` if it has one.
    [[nodiscard]] ModulePackage package_of(const std::filesystem::path& file) const;
    /// The module of a unit without a `module` line: its import path from the package's source root, folders and stem
    /// (`src/net/util.fl` is `net:util`), without the package.
    [[nodiscard]] std::string file_module_name(const std::filesystem::path& file) const;
    /// The module a part file belongs to: its main unit's (the `module` line of `http.fo` / `http.fl` if one has it, else the path).
    [[nodiscard]] std::string main_unit_module(const std::filesystem::path& part_file) const;
    /// Is there a unit `stem` (no part) beside `part_file`, the module a part file belongs to?
    [[nodiscard]] bool has_main_unit(const std::filesystem::path& part_file, const std::string& stem) const;
    /// The nearest folder holding `fool.toml` at or above `dir`, written the way `dir` is (empty when there is none).
    [[nodiscard]] std::filesystem::path find_manifest_dir(const std::filesystem::path& dir) const;
    /// The projects behind the search paths, then those added with add_project, each once.
    [[nodiscard]] std::vector<std::filesystem::path> workspace_projects() const;
    /// Where the package `name` is, for an import in `from`: the version resolved for the workspace when `name` is in the
    /// dependency graph, else (an undeclared package) the importing file's project first, then the workspace projects.
    [[nodiscard]] PackageLocation find_package(std::string_view name, const std::filesystem::path& from) const;
};

// =============================================================================================
// Pass 2: type checking
// =============================================================================================

/**
 * @struct StaticType
 * @brief Lightweight static type used to validate casts. `Unknown` means the type could not be
 * inferred (generics, calls into other modules, ...); checks that need it are skipped, never guessed.
 */
struct StaticType {
    enum class Kind : uint8_t { Unknown, Int, Float, Bool, Void, Pointer, Reference, Named, Optional, Null, Function };

    // 1. Member variables
    Kind m_kind{Kind::Unknown};
    SymbolID m_name{INVALID_SYMBOL_ID};     ///< Primitive or nominal type name
    unsigned m_bits{0};                     ///< Int/Float width in bits; 0 for an untyped literal
    bool m_signed{false};
    bool m_char{false};                     ///< Int that is a character (`char8`, `char`): not an integer for conversions and arithmetic
    bool m_literal{false};                  ///< Type of a literal: adapts to its context
    bool m_const{false};                    ///< Pointer/Reference: the pointee is read-only
    std::shared_ptr<StaticType> m_pointee;  ///< Pointer/Reference target, the wrapped type of an Optional, the result of a Function (Void when none)
    std::vector<StaticType> m_params;       ///< Parameter types of a Function

    // 2. Member functions
    [[nodiscard]] bool known() const { return m_kind != Kind::Unknown; }
    [[nodiscard]] bool is_numeric() const { return m_kind == Kind::Int || m_kind == Kind::Float; }
    [[nodiscard]] bool is_view() const { return m_kind == Kind::Pointer || m_kind == Kind::Reference; }
    [[nodiscard]] bool is_optional() const { return m_kind == Kind::Optional; }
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
    const LambdaExpr* m_lambda{nullptr}; ///< The lambda this variable was initialized with (calls may use its parameter names)
    SourceSpan m_span;

    // 2. Constructors in the MIDDLE
    SymbolBinding() = default;
};

/// One filled parameter slot of a resolved call: the caller's argument or the parameter's default.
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
    std::vector<ResolvedArgument> m_slots;  ///< one per parameter, canonical order
};

/// A name used in a function body that resolves nowhere (yet): if the same scope declares it afterwards, that is a use before its declaration.
struct UnresolvedUse {
    // 1. Member variables
    SymbolID m_name{INVALID_SYMBOL_ID};
    SourceSpan m_span;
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
    const FunctionDeclNode* m_member_fn{nullptr};   ///< the named function being checked; a lambda inside it keeps it (member privacy)
    const ClassDeclNode* m_member_owner{nullptr};   ///< the class whose own code is being checked (its methods, or a static's initializer)
    SymbolID m_namespace{INVALID_SYMBOL_ID};   ///< qualified namespace of the function or global being checked
    int m_loop_depth{0};
    int m_unevaluated{0};   ///< inside `@type_of(...)` / a ruleset requirement: nothing runs, `@declval` is allowed
    std::vector<SymbolID> m_narrow_log;   ///< names narrowed so far, undone in LIFO order when their scope ends
    std::vector<size_t> m_narrow_marks;   ///< m_narrow_log size at the start of each open scope
    bool m_strict_names{false};
    bool m_strict_types{false};
    bool m_warn_shadow{false};
    std::unordered_map<const ExprNode*, StaticType> m_expr_types;     ///< inferred type of every expression checked
    std::unordered_map<const TypeNode*, StaticType> m_computed_types; ///< `@type_of(...)` / `@ref_type_of(...)` checked with the names in scope
    std::vector<ResolvedCall> m_resolved_calls;                       ///< in the order the calls were checked
    std::unordered_map<const CallExpr*, size_t> m_resolved_call_index;
    std::deque<CallExpr> m_operator_calls;                            ///< `a + b` of a class read as `a.operator+(b)`: the calls the checker builds (stable addresses)
    std::deque<MemberExpr> m_operator_callees;                        ///< their callees
    std::deque<UnaryExpr> m_operator_references;                      ///< `&b` of an argument whose parameter is a reference
    std::unordered_map<const ExprNode*, const CallExpr*> m_operator_call_of;   ///< operator expression -> the call it means
    std::unordered_set<const CallExpr*> m_mutable_deduced_calls;      ///< calls of a `this &auto self` method on an object that can be modified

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
    /// A call of a `this &auto self` method: true when its receiver is a mutable object, so its `&auto T` result is `&T` (else `&const T`).
    [[nodiscard]] bool deduced_call_is_mutable(const CallExpr* call) const { return m_mutable_deduced_calls.contains(call); }
    /// The branch of a compile-time `@if` / `@elif` / `@else` statement that is active for the target, or nullptr when none is.
    [[nodiscard]] const ConditionalBranch* active_branch(const ConditionalStmt* stmt) const { return select_branch(stmt, false); }
    /// Inferred type of every expression the checker visited (Unknown entries are kept: "could not tell").
    [[nodiscard]] const std::unordered_map<const ExprNode*, StaticType>& expression_types() const { return m_expr_types; }
    /// Metadata of every class, struct and enum of the module: serialization attribute, fields, and whether each can be serialized.
    [[nodiscard]] std::string reflection_report() const;
    [[nodiscard]] const StaticType* type_of(const ExprNode* expr) const;
    /// Source-like spelling of a type (`i32`, `&const Buffer`, `integer literal`).
    [[nodiscard]] std::string type_text(const StaticType& type) const { return describe(type); }

private:
    // scopes
    void push_scope();
    void pop_scope();
    SymbolBinding* lookup(SymbolID name);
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
    /// The rules every method of a class, struct or enum follows before its own mark: not more visible than its type, and a function
    /// of `impl Interface for Type` as visible as the interface. Reports and returns true when one of them refuses the use; sets
    /// `settled` when a rule allowed it and the method's own mark must not be checked.
    bool check_method_ceiling(const FunctionDeclNode* method, const DeclNode* type, const std::string& method_name, SourceSpan span,
                              bool& settled) const;
    void check_method_access(const FunctionDeclNode* method, SymbolID owner, SourceSpan span) const;
    /// The own code of `cls`: its methods, constructors and destructor (in the class body or any `impl` of it), the lambdas inside
    /// them and the initializers of its statics. Only there are its members without `pub` usable.
    [[nodiscard]] bool is_own_code(const ClassDeclNode* cls) const;
    [[nodiscard]] bool is_known_name(SymbolID name) const;
    [[nodiscard]] std::vector<SymbolID> path_segments(const PathExpr* path) const;

    // declarations
    void check_declaration_consistency() const;
    void check_interface_impls() const;
    /// `impl I for T` coherence: `.fo` declarations against `.fl` blocks, one `impl` per pair in a module, and the orphan rule.
    void check_impl_coherence() const;
    void check_type_declarations() const;
    void check_base_class(const ClassDeclNode* cls) const;
    void check_global_variable(const VarDeclNode* var);
    void check_extern_rules(const FunctionDeclNode* fn) const;

    // statements
    void check_statements(const std::vector<StmtNode*>& stmts);
    void check_statement(const StmtNode* stmt);
    void check_var_decl(const VarDeclNode* var);
    /// `for (x in v)` (a loop with a `m_each` form): the read-only forms walk with `constIter()` when `v` has it; `&x` needs `iter()`
    /// on a mutable `v` and an iterator whose `next()` can change the element.
    void choose_for_each_iterator(const ForStmt* loop);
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
    [[nodiscard]] bool stmt_always_exits(const StmtNode* stmt) const;   ///< returns, breaks, continues or calls a `-> !` function

    // Optional types: flow narrowing (TypeCheckerOptional.cpp)
    /// Names that are known to hold a value when `condition` evaluated to `when_true`.
    void collect_narrowing(const ExprNode* condition, bool when_true, std::vector<SymbolID>& out);
    void narrow(const std::vector<SymbolID>& names);
    void unnarrow_to(size_t log_size);
    void kill_narrowing(SymbolID name);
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

    // Static types and named casts (TypeCheckerCasts.cpp)
    [[nodiscard]] StaticType static_type_of(const TypeNode* node) const;
    [[nodiscard]] StaticType infer_type(const ExprNode* expr);       ///< memoized in m_expr_types
    [[nodiscard]] StaticType compute_type(const ExprNode* expr);
    /// Reason `from` cannot be implicitly converted to `to`, or an empty string when it can (or when either is unknown).
    [[nodiscard]] std::string conversion_error(const StaticType& to, const StaticType& from) const;
    void check_assignable(const StaticType& to, const ExprNode* value, std::string_view what);
    void check_condition(const ExprNode* condition, std::string_view what);
    void check_operands(const BinaryExpr* binary);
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
    void check_mutable_receiver_chain(const MemberExpr* call_member, const std::string& display);
    /// Whether the object an expression designates can be modified: its variable is mutable and no const pointer or reference is on the way.
    [[nodiscard]] bool receiver_is_mutable(const ExprNode* expr);
    /// Builds `lhs.operator<op>(rhs)` when the class of `lhs` declares it (`rhs` is null for no argument); null otherwise.
    const CallExpr* make_operator_call(const ExprNode* expr, ExprNode* lhs, ExprNode* rhs, std::string_view operator_name);
    // Lambdas and function values (TypeCheckerLambda.cpp)
    void check_lambda(const LambdaExpr* lambda);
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
    void check_slice(const IntrinsicCallExpr* intrinsic);   ///< `@slice<Base>(derived)`: the argument must derive from the type
    /// The type an intrinsic argument stands for: a type name (`Player`, `i32`) or the type of a value.
    [[nodiscard]] StaticType intrinsic_subject(const ExprNode* arg);
    [[nodiscard]] StaticType reflection_result_type(const IntrinsicCallExpr* intrinsic);
    void check_member_access(const MemberExpr* member);
    /// The code being checked may use the private members of `cls`: its own code, its file unit, or a unit that `#friend`s it.
    [[nodiscard]] bool sees_private_members(const ClassDeclNode* cls) const;
    /// The end of the message for a private member of `cls` used outside: where it is private and how to open it.
    [[nodiscard]] std::string private_member_advice(const ClassDeclNode* cls, std::string_view use) const;
    void check_struct_literal(const StructLiteralExpr* lit);
    void bind_arguments(const FunctionDeclNode* fn, const CallExpr* call, std::string_view display_name,
                        const ExprNode* receiver);
    [[nodiscard]] const SymbolBinding* root_binding(const ExprNode* expr);
    [[nodiscard]] ConstTable visible_constants() const;
    void check_const_fits_type(const TypeNode* type, const ConstValue& value, const SourceSpan &span, std::string_view what) const;
    [[nodiscard]] ClassDeclNode* class_of_binding(const SymbolBinding& binding) const;
};

} // namespace fool
