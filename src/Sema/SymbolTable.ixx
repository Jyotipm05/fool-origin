//
// Split out of Sema/SymbolTable.ixx.
//

/**
 * @file SymbolTable.ixx.new
 * @brief Partition fool.sema:symbols: Pass 0, target pruning and out-of-order symbol collection (`SymbolTablePass0`) and
 *        what an import makes visible (`ImportedModule`).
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
#include <tuple>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

export module fool.sema:symbols;

import fool.common;
import fool.diagnostics;
import fool.lexer;
import fool.ast;
import fool.macros;
import :base;
import :const_eval;

export namespace fool {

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
    SymbolID m_alias{INVALID_SYMBOL_ID};                 ///< what code writes before `::`: the `as` prefix, the package prefix, else the last path segment
    bool m_qualified_only{false};                        ///< the names are reached only as `m_alias::name` (another package, or `as p`)
    bool m_strict_alias{false};                          ///< only m_alias names the import (not the module's own name)
    std::set<std::string> m_units;                       ///< privacy units (files) the path named; empty means every file
    bool m_selective{false};                             ///< `{a, b} from`: only `m_only` is visible
    std::set<std::string, std::less<>> m_only;
    std::map<SymbolID, SymbolID> m_aliases;              ///< `#import {a} as {x}`: `x` -> `a` (functions and variables are found under the new name)
    std::set<SymbolID> m_hidden;                         ///< `#import {a} as {x}`: `a` is reached only as `x` (`use a as x` hides nothing)
    bool m_is_pub{false};                                ///< `pub #import`: importers of this module see it too
    bool m_direct{true};
    bool m_macro_home{false};                            ///< added for the names a macro template wrote: only `m_aliases` reach it
    mutable std::unordered_map<std::string_view, bool> m_file_cache;

    // 2. Member functions
    /// The first segment of `key` (`math` for `math::sqrt`) is one of the selected names, or nothing was selected. A name of a
    /// qualified-only import is admitted only `through_prefix` (written `prefix::name`).
    [[nodiscard]] bool admits_name(SymbolID key, bool through_prefix = false) const;
    /// What `name` is called in the imported module: the original of an alias, else `name`.
    [[nodiscard]] bool hides(SymbolID name) const {
        return m_macro_home ? !m_aliases.contains(name) : m_hidden.contains(name) && !m_aliases.contains(name);
    }
    /// (Types and `::` paths are renamed by the parser, which reports a hidden name; functions and globals are hidden here.)
    [[nodiscard]] SymbolID original_of(SymbolID name) const {
        if (m_aliases.empty()) return name;   // nearly every import renames nothing
        const auto found = m_aliases.find(name);
        return found == m_aliases.end() ? name : found->second;
    }
    /// `file` belongs to one of the named files.
    [[nodiscard]] bool admits_file(std::string_view file) const;
    [[nodiscard]] bool admits(SymbolID key, const DeclNode* decl, bool through_prefix = false) const {
        return decl != nullptr && admits_name(key, through_prefix) && admits_file(decl->m_file);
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
    ConstFunctions m_const_functions;          ///< `constx fn` declared so far, for the constant expressions that follow them (imported ones too)
    std::set<SymbolID> m_public_const;
    std::set<SymbolID> m_public_values;        ///< of m_definitions, the imported constants an importer of this module sees too (a `pub #import`)
    /// A constant that waits for the imports (see evaluate_deferred_constants), with the names of this module it could see where it
    /// was declared: the constants and `constx fn` above it (declare before use still holds for it)
    struct DeferredConstant {
        SymbolID m_key{INVALID_SYMBOL_ID};
        const VarDeclNode* m_var{nullptr};
        std::vector<SymbolID> m_constants;
        std::vector<SymbolID> m_functions;
    };
    std::vector<DeferredConstant> m_deferred_constants;
    std::set<SymbolID> m_imported_names;       ///< the constants and `constx fn` add_import brought in         ///< of m_const_functions, those an importer of this module may run: brought in by a `pub #import`
    std::vector<DeclNode*> m_active_decls;     ///< Flattened, pruned declarations in source order
    std::vector<ImportDeclNode*> m_import_decls;
    std::vector<const UseDeclNode*> m_use_decls;
    std::vector<std::pair<SymbolID, const DeclNode*>> m_use_exports;   ///< names a `pub use` re-exports (for the uniqueness check)
    std::vector<ImportedModule> m_imports;     ///< one per resolved `#import` target
    std::vector<ImportedModule> m_views;       ///< what is visible: the imports plus what they re-export
    std::vector<ImportedModule> m_exports;     ///< what importers of this module see through its `pub #import`s
    /// Answers of the lookups through m_views (find_class and the like, table_of), which run thousands of times while a module is
    /// checked and each scan every view. An answer stays right while m_views and every table's declarations stay as they were:
    /// the cache is dropped when m_views grows or any table registers a declaration (s_generation moves).
    /// Assumes one thread checks (s_generation is a plain counter, the cache is mutable state of a const table; foolc's threads
    /// only run clang) and that a view is not changed after it is pushed: add_import, compose and apply_uses fill in m_only,
    /// m_aliases and m_hidden on a local copy before the push_back.
    mutable std::unordered_map<std::uint64_t, const void*> m_view_cache;
    bool m_macro_names_bound{false};
    std::set<SymbolID> m_macro_names;                       ///< the names bind_macro_names gave
    /// file, start, module of what bind_macro_names found. A template's tokens all start where the call does (their span is the
    /// call's) and an argument's never do, so a use that starts there with a declaration of that module is the macro's own.
    std::set<std::tuple<std::string, uint32_t, SymbolID>> m_macro_uses;
    std::map<const SymbolTablePass0*, size_t> m_macro_views;   ///< declaring table -> its view in m_views
    std::map<const SymbolTablePass0*, SymbolID> m_macro_prefixes;   ///< table -> the prefix (`(lib)`) of its qualified-only view, for template paths
    mutable size_t m_view_cache_views{0};
    mutable std::uint64_t m_view_cache_generation{0};
    static inline std::uint64_t s_generation = 1;   ///< moves whenever any table registers a declaration or an import (one thread checks)
    std::unordered_map<SymbolID, std::vector<FunctionDeclNode*>> m_functions; ///< Free functions by name
    std::unordered_map<SymbolID, std::vector<FunctionDeclNode*>> m_methods;   ///< `Owner::name` and class-body methods, keyed by owner
    /// `f` declared with more than one parameter list: the key of each overload (`f(i32)`, `f(f64)`), which is also its name, so a
    /// declaration and its definition still pair by name. Methods keep theirs in the class (`at(usize)`), found through overload_base.
    std::unordered_map<SymbolID, std::vector<SymbolID>> m_overloads;
    std::set<SymbolID> m_sole_namespaces;   ///< `@sole namespace io { ... }`: no name in it (nor in its nested namespaces) is overloaded
    bool m_has_overloads{false};   ///< some name of this module has more than one parameter list (renamed `f(i32)`)
    Arena m_synthesized{64 * 1024};   ///< nodes made after parsing (the `@pre` / `@post` checks), alive as long as the table
    std::unordered_map<SymbolID, ClassDeclNode*> m_classes;
    std::unordered_map<SymbolID, InterfaceDeclNode*> m_interfaces;
    std::unordered_map<SymbolID, RulesetDeclNode*> m_rulesets;   ///< `ruleset Name<T> { ... }`: conditions on types
    std::unordered_map<SymbolID, BlueprintDeclNode*> m_blueprints;
    std::unordered_map<SymbolID, EnumDeclNode*> m_enums;
    std::unordered_map<SymbolID, TypeAliasDeclNode*> m_type_aliases;   ///< `type Grid = ...;`
    mutable std::vector<std::unique_ptr<TypeNode>> m_alias_nodes;     ///< the copies of aliased types that expansion made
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
    std::vector<const ModuleAST*> m_files;                              ///< the files collected, for resolve_type_paths
    SymbolID m_module_prefix{INVALID_SYMBOL_ID};                        ///< the module's `#prefix name;`
    PackageFacts m_facts;                                                ///< package & direct-dependency facts (PK15)
    std::set<SymbolID> m_param_names;                                   ///< the module's `#params`, which an import-controlling `@if` may name
    enum class Marks : uint8_t { Pub, Pkg, Mod };
    /// Another declaration of the same function or constant (in this table or an imported one) carries the mark.
    [[nodiscard]] bool marked_by_twin(const DeclNode* decl, Marks marks) const;

public:
    // 2. Constructors in the MIDDLE
    SymbolTablePass0(TargetConfig target, DiagnosticEngine& diag);
    ~SymbolTablePass0() = default;

    // 3. Member functions LAST at the bottom
    /// Evaluates module parameter defaults (or the caller-supplied overrides) into the definition table.
    void define_parameters(const std::vector<ModuleParam>& params, const ConstTable& overrides = {});
    /// The package options the module's code reads (`option("x")`, keyed `option:x`; see ModuleGraphPass1::option_constants).
    void define_options(const ConstTable& options) { for (const auto& [key, value] : options) m_definitions[key] = value; }
    /// The package and direct-dependency facts (`version`, `info`, `has`, `feature`, `option`).
    void define_facts(PackageFacts facts) { m_facts = std::move(facts); }
    [[nodiscard]] const PackageFacts& facts() const { return m_facts; }
    /// Collects the active declarations of `module`; only those of `section` when it is valid.
    void collect_declarations(const ModuleAST* module, SymbolID section = INVALID_SYMBOL_ID);
    /// Gives each method of an `impl` block that wrote no receiver the receiver of its declaration in the class (or blueprint).
    /// Call it once after every file of the module was collected.
    void resolve_inherited_receivers();
    /// Gives each overload of a name its own name (`f(i32)`) and lists the sets; refuses an overload of a `@sole` name or scope.
    /// resolve_inherited_receivers calls it first.
    void group_overloads();
    /// The overloads of `name` called from inside namespace `current` (the nearest place that has a set; then imports), or none.
    [[nodiscard]] std::vector<FunctionDeclNode*> overloads_from(SymbolID current_namespace, SymbolID name) const;
    /// The names of this module's own functions and variables (an overload set once, by its written name), for "did you mean".
    [[nodiscard]] std::vector<SymbolID> value_names() const;
    /// The overloads of method `name` of `cls` (its own, then its bases'), or none when the name is not overloaded.
    [[nodiscard]] std::vector<FunctionDeclNode*> method_overloads(const ClassDeclNode* cls, SymbolID name) const;
    /// Gives each definition without `@pre` / `@post` those of its declaration (`pub fn f(x: i32) @pre(x > 0);` in the `.fo`, its
    /// body in the `.fl`), and lists the functions with a body and contracts, for Parser::apply_contracts. Call it after
    /// resolve_inherited_receivers.
    [[nodiscard]] std::vector<FunctionDeclNode*> inherit_contracts();
    [[nodiscard]] Arena& synthesized() { return m_synthesized; }
    /// Adds one module an import resolved to. `units` are the privacy units the import's path named (empty: all files).
    /// `prefix`: the package prefix of `module` when it belongs to another package (INVALID when it is this module's package).
    void add_import(const ImportDeclNode* decl, SymbolID module, const SymbolTablePass0* table, std::set<std::string> units,
                    SymbolID prefix = INVALID_SYMBOL_ID);
    /// Checks the names of every `#import {a, b} from path`: each must exist in the imported files and be usable here.
    void check_selective_imports() const;
    /// After the imports: each `use` adds a view of an import without its prefix (`pub use`: importers see it too).
    void apply_uses();
    /// Evaluates the `constx` constants that could not be evaluated while the module was read (they call an imported `constx fn`,
    /// or use a constant that does), now that the imports are added; reports the ones that still fail.
    void evaluate_deferred_constants();
    /// Records in each `Path` type of this module's files the module that declares the class, struct or enum it names, looked
    /// up here. Call it once the imports are added; importers then read the type's module instead of resolving its name again.
    void resolve_type_paths() const;
    /// The names macro templates of other modules wrote (ModuleAST::m_home_names): each found in the macro's module, as that
    /// module sees it, gets a name of its own (`lib::helper`) that a hidden view of the declaring module answers. One not found
    /// there is looked up here, with a warning.
    void bind_macro_names();
    /// `name` (as a use writes it) is one bind_macro_names gave: the declaration is the macro's to use, private or not.
    [[nodiscard]] bool is_macro_name(std::string_view name) const { return m_macro_names.contains(StringInterner::get().intern(name)); }
    /// `decl` is used at `span` of `file` by a type or path a macro template wrote, which bind_macro_names found in the macro's module.
    [[nodiscard]] bool is_macro_use(const DeclNode* decl, SourceSpan span, std::string_view file) const;
    void resolve_array_length(TypeNode* type) const;
    /// `class Dog: Shape, Animal`: the one class of the header is the base (field `super`), the rest are interfaces.
    void sort_class_header(ClassDeclNode* cls) const;
    /// Removes the import prefix from an expression path that names a type of that import (`kit::Stack<i32>::of`), keeping
    /// the type's module in the path.
    void resolve_expr_path(PathExpr* path) const;
    [[nodiscard]] TypeAliasDeclNode* find_local_type_alias(SymbolID name) const { auto it = m_type_aliases.find(name); return it == m_type_aliases.end() ? nullptr : it->second; }
    [[nodiscard]] TypeAliasDeclNode* find_type_alias(SymbolID name) const;
private:
    /// The alias a `Path` type names (`Grid`, `geo::Grid`), or null.
    [[nodiscard]] const TypeAliasDeclNode* alias_named_by(const TypeNode* type) const;
    /// Replaces `type` by what the aliases it names stand for, then resolves the class or enum of each path in it.
    void expand_and_resolve(TypeNode* type, const std::string& file, int depth) const;
    [[nodiscard]] TypeNode* copy_type(const TypeNode* type, const std::map<SymbolID, const TypeNode*>& arguments) const;
public:
    /// The module this table collected, or the one `decl` says it belongs to.
    [[nodiscard]] SymbolID own_module() const { return m_own_module; }
    /// The table of `module`: this one, or one reached through the imports (and their imports). Null when not reachable.
    [[nodiscard]] const SymbolTablePass0* table_of(SymbolID module) const;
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
    /// The method `name` of the type `owner` declared in `module`: looked for in that module first (INVALID: as find_method).
    [[nodiscard]] FunctionDeclNode* find_method(SymbolID owner, SymbolID name, SymbolID module) const;
    [[nodiscard]] FunctionDeclNode* find_method(const ClassDeclNode* cls, SymbolID name) const { return find_method(cls->m_name, name, cls->m_module); }
    [[nodiscard]] ClassDeclNode* find_class(SymbolID name) const;
    /// The class `name` declared in `module` (INVALID: looked up by name, as find_class).
    [[nodiscard]] ClassDeclNode* find_class(SymbolID name, SymbolID module) const;
    [[nodiscard]] InterfaceDeclNode* find_interface(SymbolID name) const;
    /// The interface that an entry of a class's header names (`class Dog: Animal, zoo::Shape`); null when it is not one.
    [[nodiscard]] InterfaceDeclNode* header_interface(const TypeNode* entry) const;
    /// An interface seen from `module` (its own table first): a name a qualified-only import hides from this file.
    [[nodiscard]] InterfaceDeclNode* find_interface(SymbolID name, SymbolID module) const;
    /// The class named by `cls`'s base (`class Dog: Animal`), or nullptr when it has none or the base is not a visible class.
    [[nodiscard]] ClassDeclNode* base_class(const ClassDeclNode* cls) const;
    /// `find_method` that also looks through the base classes; `declared_in` receives the class the method is declared in.
    [[nodiscard]] FunctionDeclNode* find_method_inherited(SymbolID owner, SymbolID name, SymbolID* declared_in = nullptr) const;
    /// The same, starting at the class `cls` (of whichever module declares it).
    [[nodiscard]] FunctionDeclNode* find_method_inherited(const ClassDeclNode* cls, SymbolID name, SymbolID* declared_in = nullptr) const;
    [[nodiscard]] RulesetDeclNode* find_ruleset(SymbolID name) const;
    [[nodiscard]] BlueprintDeclNode* find_blueprint(SymbolID name) const;
    [[nodiscard]] EnumDeclNode* find_enum(SymbolID name) const;
    /// The enum `name` declared in `module` (INVALID: looked up by name, as find_enum).
    [[nodiscard]] EnumDeclNode* find_enum(SymbolID name, SymbolID module) const;
    [[nodiscard]] VarDeclNode* find_global(SymbolID name) const;
    [[nodiscard]] bool is_known_global(SymbolID name) const;
    /// Resolves `alias::function` against the imports (alias = last segment of the module path).
    [[nodiscard]] FunctionDeclNode* find_function_in_import(SymbolID alias, SymbolID name) const;
    [[nodiscard]] bool is_import_alias(SymbolID alias) const;
    /// The module's `#prefix` (INVALID when it has none).
    [[nodiscard]] SymbolID module_prefix() const { return m_module_prefix; }
    /// The top-level `pub` names this module declares (functions, globals, types, namespaces), each with one declaration of it.
    [[nodiscard]] std::vector<std::pair<SymbolID, const DeclNode*>> public_names() const;
    /// `ns::f` or `outer::inner::f` (or `alias::ns::f` through an import): a function declared inside a namespace. From inside
    /// namespace `current` the path may also be relative to it or to an enclosing namespace (`inner::f` inside `outer`).
    [[nodiscard]] FunctionDeclNode* find_namespace_function(const std::vector<SymbolID>& path, SymbolID current = INVALID_SYMBOL_ID) const;
    [[nodiscard]] VarDeclNode* find_namespace_global(const std::vector<SymbolID>& path, SymbolID current = INVALID_SYMBOL_ID) const;
    /// A function called as `name` from inside namespace `current` (innermost first), else the plain lookup.
    [[nodiscard]] FunctionDeclNode* find_function_from(SymbolID current_namespace, SymbolID name) const;
    /// The imported modules that give a function `name` when this module declares none (one entry per module that defines it,
    /// however many imports reach it): two or more make an unqualified call ambiguous.
    [[nodiscard]] std::vector<SymbolID> modules_giving_function(SymbolID current_namespace, SymbolID name) const;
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
    /// module, or it is `pkg` and of this package.
    [[nodiscard]] bool is_accessible(const DeclNode* decl, std::string_view viewing_file) const;
    /// `module` (a declaration's `m_module`) is the module being checked, or a part of the same module (`net:http[parse]` and
    /// `net:http` are one module for `mod`).
    [[nodiscard]] bool is_own_module(SymbolID module) const;
    /// `decl` belongs to the standard library: its module is `std` / `std:...`, or (a file checked alone) it sits in a `stdlib` folder.
    [[nodiscard]] bool is_standard(const DeclNode* decl) const;
    /// `module` belongs to the package of the module being checked (always true when packages are not known: file mode).
    [[nodiscard]] bool is_own_package(SymbolID module) const;
    /// The packages of the modules (`ModuleGraphPass1::module_packages`) and the package of the module this table collects.
    void set_packages(const std::map<SymbolID, std::string>* packages, std::string own) {
        m_module_packages = packages;
        m_own_package = std::move(own);
    }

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
    /// The cached answer of a lookup through the views (`kind` tells the lookups apart), or nullptr when there is none yet.
    [[nodiscard]] const SymbolTablePass0* table_of_uncached(SymbolID module) const;
    [[nodiscard]] const void* const* view_cache_find(std::uint32_t kind, SymbolID name) const;
    void view_cache_store(std::uint32_t kind, SymbolID name, const void* answer) const;
    /// `name` in the `map` of the imported tables, as the views admit it (find_class without the module's own declarations).
    template <class Map>
    [[nodiscard]] typename Map::mapped_type find_in_views(Map SymbolTablePass0::* map, std::uint32_t kind, SymbolID name) const;
    bool evaluate_target_attributes(const DeclNode* decl);
    void collect_one(DeclNode* decl, SymbolID section);
    void register_declaration(DeclNode* decl);
    void validate_attributes(const DeclNode* decl);
    /// `controls_imports`: the block holds `#import` lines, so its conditions may use only what the module graph can see
    /// (package facts, `def`, `#params`, `os`, `arch`).
    bool select_branch_conditions(const std::vector<ExprNode*>& conditions, size_t& chosen, bool controls_imports = false);
};

} // namespace fool
