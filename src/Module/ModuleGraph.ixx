//
// Split out of Sema/SymbolTable.ixx.
//

/**
 * @file ModuleGraph.ixx
 * @brief Module fool.modgraph: Pass 1, the module graph (`ModuleGraphPass1`): indexing source files by module, resolving
 *        imports and packages, expanding macros, and the compilation order.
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

export module fool.modgraph;

import fool.common;
import fool.diagnostics;
import fool.lexer;
import fool.ast;
import fool.bmi;
import fool.macros;
import fool.manifest;
import fool.resolve;
import fool.sema;

export namespace fool {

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
    bool m_local{true};                    ///< one of the projects being built (not a dependency)
    std::filesystem::path m_root;          ///< the package's folder (where its `fool.toml` is)
    std::filesystem::path m_source_root;   ///< where file-module names count from (`src` / `lib` of a package with `fool.toml`, else its root)
    std::string m_key;                     ///< what `pkg` compares: the name for other packages, `local:<project folder>` for a local one
};

/**
 * @class ModuleGraphPass1
 * @brief Pass 1 Module Graph: indexes source files by the module they belong to, resolves
 *        imports (including template arguments), and produces a topological compilation order.
 * @details A unit (the files of one folder with one stem) is a module, named by its import path from its package's source root
 *          (`file_module_name`: `src/net/http.fl` is `net:http`); its parts (`http.parse.fl`) are modules keyed `net:http[parse]`.
 *          A module belongs to its package: other packages' modules are `<package>:<name>` (`std:core:vec`), the local package's
 *          are `<name>`. Imports name units, never folders, so finding a module lists one folder.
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
    std::unordered_map<std::string, std::vector<size_t>> m_files_by_unit;   ///< `unit_key` -> indices in `m_files` (an import looks up its unit)
    mutable std::unordered_map<std::string, std::vector<std::filesystem::path>> m_source_listings;   ///< folder -> its source files, listed once
    mutable std::unordered_map<std::string, std::filesystem::path> m_manifest_dirs;          ///< start folder as written -> find_manifest_dir's answer
    mutable std::unordered_map<std::string, ModulePackage> m_folder_packages;                ///< a file's folder -> package_of's answer
    std::set<std::string> m_loaded;                        ///< normalized paths of those files
    std::map<const ImportDeclNode*, ResolvedImport> m_resolved;
    std::filesystem::path m_std_root{"stdlib"};            ///< what `@std:` means
    bool m_prelude{false};                                 ///< `--prelude` (see set_prelude)
    mutable std::map<std::string, Manifest> m_manifests;   ///< `fool.toml` / `overwrite.toml` of each project folder, loaded on first use
    mutable std::unordered_map<std::string, PackageFacts> m_facts_cache;   ///< manifest dir -> PackageFacts
    ResolveOptions m_resolve_options;                      ///< `--locked`, `--update-lock`
    mutable std::optional<Resolution> m_resolution;        ///< the packages' versions for the workspace, resolved on first use
    std::map<SymbolID, std::string> m_module_packages;     ///< module -> `ModulePackage::m_key` of its files, for `pkg`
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
    void collect_active_imports(const ModuleAST* ast, const std::filesystem::path& file_path,
                                std::vector<ImportDeclNode*>& out) const;

public:
    /// The folder of the nearest `fool.toml` at or above `dir` (empty when there is none): the project a file belongs to.
    [[nodiscard]] std::filesystem::path project_dir_of(const std::filesystem::path& dir) const { return find_manifest_dir(dir); }
    /// The option values of the package `node` belongs to, as the constants `option("name")` reads (keyed `option:name`).
    [[nodiscard]] ConstTable option_constants(const ModuleNode& node) const;
    /// The package and direct-dependency facts (`version`, `info`, `has`, `feature`, `option`) for `file` or `node`.
    [[nodiscard]] const PackageFacts& package_facts(const std::filesystem::path& file) const;
    [[nodiscard]] const PackageFacts& package_facts(const ModuleNode& node) const;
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
    /// Parses one file and registers it under its module (named by its path).
    void add_source_file(const std::filesystem::path& path);
    /// Puts a parsed file in its module: its path's name (with `[part]` for a part file), prefixed with the package unless the
    /// package is local; records the module on the file and its declarations (`assign_source_module`) and returns the full name.
    std::string place_in_module(ModuleAST* ast, const std::filesystem::path& path) const;
    /// How `fool.lock` is treated when the packages are resolved (before `index_search_paths`).
    void set_resolve_options(const ResolveOptions& options) { m_resolve_options = options; }
    /// Where `@std:` points (default `stdlib`).
    void set_std_root(const std::filesystem::path& root) { m_std_root = root; }
    /// `--prelude`: every file outside the standard library imports `* from @std:prelude` (a package can ask for it in fool.toml).
    void set_prelude(bool on) { m_prelude = on; }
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
    /// The prefix the file `importer` writes before the names of `target`, a module of another package: what the importer's
    /// `fool.toml` calls that dependency, else the package's own `[package] prefix`, else its name. INVALID when both are in one package.
    [[nodiscard]] SymbolID import_prefix(std::string_view importer, SymbolID target) const;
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
    /// The project root for a file: the folder with `fool.toml` above it, else the search root holding it.
    [[nodiscard]] std::filesystem::path project_root(const std::filesystem::path& file) const;
    /// The package of a file: `std` under the standard library root; the package folder in the project's `packages` folder or a
    /// collection (its `fool.toml` name when it has one); else the local project, named by its `fool.toml` if it has one.
    [[nodiscard]] ModulePackage package_of(const std::filesystem::path& file) const;
    [[nodiscard]] ModulePackage package_of_uncached(const std::filesystem::path& file) const;
    /// The module of a unit without a `module` line: its import path from the package's source root, folders and stem
    /// (`src/net/util.fl` is `net:util`), without the package.
    [[nodiscard]] std::string file_module_name(const std::filesystem::path& file) const;
    /// Is there a unit `stem` (no part) beside `part_file`, the module a part file belongs to?
    [[nodiscard]] bool has_main_unit(const std::filesystem::path& part_file, const std::string& stem) const;
    /// The source files (`.fo`, `.fl`, `.fex`) in `dir`, listed on first use and kept.
    [[nodiscard]] const std::vector<std::filesystem::path>& source_listing(const std::filesystem::path& dir) const;
    /// The nearest folder holding `fool.toml` at or above `dir`, written the way `dir` is (empty when there is none).
    [[nodiscard]] std::filesystem::path find_manifest_dir(const std::filesystem::path& dir) const;
    [[nodiscard]] std::filesystem::path find_manifest_dir_uncached(const std::filesystem::path& dir) const;
    /// The projects behind the search paths, then those added with add_project, each once.
    [[nodiscard]] std::vector<std::filesystem::path> workspace_projects() const;
    /// Where the package `name` is, for an import in `from`: the version resolved for the workspace when `name` is in the
    /// dependency graph, else (an undeclared package) the importing file's project first, then the workspace projects.
    [[nodiscard]] PackageLocation find_package(std::string_view name, const std::filesystem::path& from) const;
    /// The package `@pack:<written>` means: `written`, or with '_' read as '-' when only that name is declared (`wave_tls` -> `wave-tls`).
    [[nodiscard]] std::string package_key(std::string_view written) const;
};

} // namespace fool
