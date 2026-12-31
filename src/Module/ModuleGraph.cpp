//
// Created by jmbab on 06-11-2026.
//

/**
 * @file ModuleGraph.cpp
 * @brief Pass 1 (module fool.modgraph): module indexing by path, import resolution, template argument
 *        validation and topological ordering.
 */

module;

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

module fool.modgraph;

import fool.common;
import fool.diagnostics;
import fool.ast;
import fool.bmi;
import fool.sema;
import fool.lexer;
import fool.macros;
import fool.manifest;
import fool.platform;
import fool.parser;
import fool.resolve;

namespace fool {

namespace {

std::string_view text_of(SymbolID id) { return StringInterner::get().resolve(id); }

/// The module a part belongs to: `net:http[parse]` -> `net:http`; any other name is its own owner.
std::string_view owner_of(std::string_view module) {
    const size_t bracket = module.find('[');
    return bracket == std::string_view::npos ? module : module.substr(0, bracket);
}

/// The same folder written differently (relative, absolute, with `..`) gets the same key.
std::string folder_key(const std::filesystem::path& dir) {
    std::error_code ec;
    std::filesystem::path absolute = std::filesystem::absolute(dir.empty() ? std::filesystem::path(".") : dir, ec).lexically_normal();
    if (absolute.filename().empty() && absolute.has_parent_path() && absolute != absolute.parent_path()) absolute = absolute.parent_path();
    return absolute.generic_string();
}

bool role_for_extension(const std::filesystem::path& path, FileRole& role) {
    std::string ext = path.extension().string();
    if (ext == ".fo") { role = FileRole::Interface; return true; }
    if (ext == ".fl") { role = FileRole::Implementation; return true; }
    if (ext == ".fex") { role = FileRole::ExternalOverlay; return true; }
    return false;
}

/// True if `decls` contain an `#import` (directly or nested inside a `@if` block).
bool decls_contain_import(const std::vector<DeclNode*>& decls) {
    for (const DeclNode* decl : decls) {
        if (fast_cast<const ImportDeclNode*>(decl) != nullptr) return true;
        if (const auto* block = fast_cast<const ConditionalDeclBlock*>(decl)) {
            for (const ConditionalDeclBranch& branch : block->m_branches) {
                if (decls_contain_import(branch.m_declarations)) return true;
            }
        }
    }
    return false;
}

ConstValue option_to_const(const OptionValue& value) {
    if (value.m_kind == OptionValue::Kind::Bool) return ConstValue::from_bool(value.m_bool);
    if (value.m_kind == OptionValue::Kind::Int) return ConstValue::from_int(value.m_int);
    return ConstValue::from_text(StringInterner::get().intern(value.m_text));
}

} // namespace

ModuleGraphPass1::ModuleGraphPass1(Arena& arena, DiagnosticEngine& diag, TargetConfig target)
    : m_arena(arena), m_diag(diag), m_target(std::move(target)) {}

void ModuleGraphPass1::add_search_path(const std::filesystem::path& path) {
    m_search_paths.push_back(path);
}

void ModuleGraphPass1::add_project(const std::filesystem::path& dir) {
    if (!dir.empty()) m_extra_projects.push_back(dir);
}

void ModuleGraphPass1::index_search_paths() {
    // Installed packages are not part of the project: they are loaded when something imports them, not indexed up front. That
    // holds for the project's `packages` folder and for its collections, which may sit inside the project too.
    std::set<std::string> installed;
    for (const std::filesystem::path& project : workspace_projects()) {
        const Manifest& manifest = manifest_for(project);   // also reports manifest problems up front
        installed.insert(folder_key(manifest.packages_dir()));
        for (const std::filesystem::path& collection : manifest.m_collections) installed.insert(folder_key(collection));
    }
    (void)resolution();   // conflicts are reported even for packages nothing imports
    std::vector<std::filesystem::path> files;
    for (const auto& root : m_search_paths) {
        std::error_code ec;
        if (!std::filesystem::is_directory(root, ec)) continue;
        std::filesystem::recursive_directory_iterator it(root, ec);
        for (const std::filesystem::recursive_directory_iterator end; it != end; it.increment(ec)) {
            const auto& entry = *it;
            if (entry.is_directory(ec)) {
                if (installed.contains(folder_key(entry.path()))) it.disable_recursion_pending();
                continue;
            }
            FileRole role;
            if (!entry.is_regular_file() || !role_for_extension(entry.path(), role)) continue;
            if (m_target.file_applies(entry.path())) files.push_back(entry.path());
            else m_skipped_files.insert(entry.path().generic_string());
        }
    }
    std::ranges::sort(files);
    const auto [duplicates_begin, duplicates_end] = std::ranges::unique(files);
    files.erase(duplicates_begin, duplicates_end);
    for (const auto& file : files) add_source_file(file);
}

void ModuleGraphPass1::add_source_file(const std::filesystem::path& path) {
    FileRole role;
    if (!role_for_extension(path, role)) {
        m_diag.set_current_file(path.string());
        m_diag.error(SourceSpan{}, "L0092", "unsupported file extension (expected .fo, .fl or .fex)");
        return;
    }

    if (!m_loaded.insert(folder_key(path)).second) return; // already indexed (however the path is written)

    const SourceFileName file_name = parse_source_file_name(path);
    if (!file_name.m_error.empty()) {
        m_diag.set_current_file(path.string());
        m_diag.error(SourceSpan{}, "L0092", file_name.m_error);
        return;
    }
    if (const std::string renamed = old_platform_file_rename(path); !renamed.empty()) {
        m_diag.set_current_file(path.string());
        m_diag.warning(SourceSpan{}, "platform files are marked with '@': rename '" + path.filename().string() + "' to '" + renamed +
                                     "' to compile it only for that target (as it is named, it is compiled for every target)");
    }
    if (!file_name.m_part.empty() && !has_main_unit(path, file_name.m_stem)) {
        m_diag.set_current_file(path.string());
        m_diag.error(SourceSpan{}, "L0092", "'" + path.filename().string() + "' is the part '" + file_name.m_part + "' of a module '" + file_name.m_stem +
                                   "', but this folder has no '" + file_name.m_stem + ".fo'");
        return;
    }
    // Every module has a main `.fo` (its declarations, and bodies too if it likes); a `.fl`, a `.fex`, a platform file or a
    // part only extends it.
    // A module that exists only for some targets may have only platform `.fo` files (`ffi@posix.fo`).
    if (role != FileRole::Interface && file_name.m_part.empty()) {
        if (!has_main_unit(path, file_name.m_stem)) {
            m_diag.set_current_file(path.string());
            m_diag.error(SourceSpan{}, "L0092", "'" + path.filename().string() + "' belongs to the module '" + file_name.m_stem + "', which has no main file '" +
                                       file_name.m_stem + ".fo': every module has one (its declarations, and its bodies too if you like)");
            return;
        }
    }

    // one open and one read at the file's size (a stream costs about twice as much per file)
    std::string source;
    if (platform::read_file(path, source) != platform::ReadStatus::Ok) {
        m_diag.set_current_file(path.string());
        m_diag.error(SourceSpan{}, "L0092", "cannot open file");
        return;
    }

    m_diag.set_current_file(path.string());
    ModuleAST* ast = nullptr;
    std::vector<Token> macro_tokens;
    bool has_macros = false;
    if (mentions_macros(source)) {
        // The first parse skips the macro calls and records the definitions: it is only there to read the imports.
        Lexer lexer(source, path.string(), m_diag);
        macro_tokens = lexer.tokenize_all();
        for (Token& token : macro_tokens) {
            auto& interner = StringInterner::get();
            token.m_raw_lexeme = interner.resolve(interner.intern(token.m_raw_lexeme));   // the source text goes away, the lexemes stay
        }
        DiagnosticEngine scratch;
        scratch.set_echo(false);
        Parser first(macro_tokens, m_arena, scratch);
        ast = first.parse_module();
        has_macros = !ast->m_macros.empty() || !ast->m_macro_calls.empty() || uses_brace_init(macro_tokens);
        if (!has_macros) {
            Parser plain(macro_tokens, m_arena, m_diag);
            ast = plain.parse_module();
        }
    } else if (m_cache != nullptr) {
        ast = m_cache->parse_cached(source, path, m_target.to_string(), m_arena, m_diag);
    } else {
        Lexer lexer(source, path.string(), m_diag);
        Parser parser(lexer.tokenize_all(), m_arena, m_diag);
        ast = parser.parse_module();
    }
    ++m_indexed_files;
    // The prelude is off by default: `--prelude`, or `[package] prelude = true` in the file's own package, adds
    // `#import * from @std:prelude;` to every file outside the standard library.
    if (ast != nullptr && package_of(path).m_name != "std" && (m_prelude || manifest_for(project_root(path)).m_prelude)) {
        static const std::string prelude_import = "#import * from @std:prelude;";
        Lexer lexer(prelude_import, path.string(), m_diag);
        Parser parser(lexer.tokenize_all(), m_arena, m_diag);
        if (const ModuleAST* line = parser.parse_module(); line != nullptr && !line->m_declarations.empty()) {
            ast->m_declarations.insert(ast->m_declarations.begin(), line->m_declarations.front());
        }
    }
    // `#str NAME = "text";` declares a private `const NAME: StringView`: the file imports StringView's module for it, so a
    // lone `main.fo` needs no import of its own for its string parameters.
    if (ast != nullptr && package_of(path).m_name != "std" && std::ranges::any_of(ast->m_declarations, [](const DeclNode* decl) {
            const auto* var = fast_cast<const VarDeclNode*>(decl);
            return var != nullptr && var->m_str_param;
        })) {
        static const std::string view_import = "#import @std:core:string_view;";
        Lexer lexer(view_import, path.string(), m_diag);
        Parser parser(lexer.tokenize_all(), m_arena, m_diag);
        if (const ModuleAST* line = parser.parse_module(); line != nullptr && !line->m_declarations.empty()) {
            ast->m_declarations.insert(ast->m_declarations.begin(), line->m_declarations.front());
        }
    }
    assign_source_file(ast, path.string());
    m_files_by_unit[unit_key(path.string())].push_back(m_files.size());
    m_files.push_back(ModuleFile{path, role, ast});
    if (has_macros) {
        for (MacroDef& def : ast->m_macros) def.m_file = path.string();
        m_pending_macros.push_back(PendingMacroFile{m_files.size() - 1, std::move(macro_tokens), ast, {}});
    }

    const std::string module_name = place_in_module(ast, path);
    const SymbolID module_id = ast->m_module_name;
    m_module_packages.try_emplace(module_id, package_of(path).m_key);
    ModuleNode& node = m_modules[module_name];
    node.m_name = module_id;
    node.m_files.push_back(ModuleFile{path, role, ast});
    if (ast->m_prefix != INVALID_SYMBOL_ID) {
        // `#prefix` is written once per module, in its main `.fo` (not a `.fl`, a platform file or a part).
        const std::string file = path.filename().string();
        const std::string main_file = file_name.m_stem + ".fo";
        if (file != main_file || !file_name.m_part.empty() || !file_name.m_targets.empty()) {
            m_diag.error(ast->m_prefix_span, "L0092", "'#prefix' is written in the module's main '.fo' file ('" + main_file + "'), not in '" + file + "'");
            ast->m_prefix = INVALID_SYMBOL_ID;
        }
    }
    if (!ast->m_parameters.empty()) {
        // `#params` is written once per module, in its main unit: the `.fo` when there is one, else the `.fl`.
        const std::string file = path.filename().string();
        std::string main_file = file_name.m_stem + ".fo";
        std::error_code ec;
        if (!std::filesystem::exists(path.parent_path() / main_file, ec)) main_file = file_name.m_stem + ".fl";
        std::string problem;
        if (!file_name.m_part.empty()) {
            problem = "'" + file + "' is a part: a part takes the template parameters of its module";
        } else if (!file_name.m_targets.empty()) {
            problem = "'" + file + "' is a platform file: the parameters are the same for every target";
        } else if (file != main_file) {
            problem = "'" + file + "' is not the module's main file";
        }
        if (!problem.empty()) {
            m_diag.error(ast->m_module_span, "L0092", problem + "; write '#params' once, in '" + main_file + "'");
            return;
        }
    }
    if (!ast->m_parameters.empty()) {
        if (node.m_parameters.empty()) {
            node.m_parameters = ast->m_parameters;
            node.m_parameters_file = path;
        } else if (unit_key(node.m_parameters_file.string()) != unit_key(path.string())) {
            m_diag.error(ast->m_module_span, "L0092", "module '" + module_name + "' already has template parameters, written in '" +
                                             node.m_parameters_file.generic_string() + "'; only one unit of a module may write them");
        } else {
            // The `.fo` and `.fl` of that unit both write the line: they must agree.
            bool same = node.m_parameters.size() == ast->m_parameters.size();
            for (size_t i = 0; same && i < node.m_parameters.size(); ++i) same = node.m_parameters[i].m_name == ast->m_parameters[i].m_name;
            if (!same) {
                m_diag.error(ast->m_module_span, "L0092", "module '" + module_name + "' declares a different template parameter list than '" +
                                                 node.m_parameters_file.generic_string() + "'");
            }
        }
    }
}

const std::vector<std::filesystem::path>& ModuleGraphPass1::source_listing(const std::filesystem::path& dir) const {
    namespace fs = std::filesystem;
    // A folder is listed once (the standard library's folders are asked for again and again); its source files are kept.
    auto listing = m_source_listings.find(dir.generic_string());
    if (listing == m_source_listings.end()) {
        std::vector<fs::path> sources;
        std::error_code ec;
        if (fs::is_directory(dir, ec)) {
            for (const auto& entry : fs::directory_iterator(dir, ec)) {
                FileRole role;
                if (entry.is_regular_file(ec) && role_for_extension(entry.path(), role)) sources.push_back(entry.path());
            }
        }
        listing = m_source_listings.emplace(dir.generic_string(), std::move(sources)).first;
    }
    return listing->second;
}

bool ModuleGraphPass1::has_main_unit(const std::filesystem::path& part_file, const std::string& stem) const {
    const std::filesystem::path dir = part_file.parent_path().empty() ? std::filesystem::path(".") : part_file.parent_path();
    for (const std::filesystem::path& file : source_listing(dir)) {
        FileRole role;
        if (!role_for_extension(file, role)) continue;
        const SourceFileName name = parse_source_file_name(file);
        if (name.m_error.empty() && name.m_part.empty() && role == FileRole::Interface && name.m_stem == stem) return true;
    }
    return false;
}

std::filesystem::path ModuleGraphPass1::find_manifest_dir(const std::filesystem::path& start) const {
    // every file of a folder asks the same question, and each answer costs a file-system query per folder up to the root:
    // answered once per folder (as written: the answer is written the same way)
    const std::string key = start.generic_string();
    if (const auto known = m_manifest_dirs.find(key); known != m_manifest_dirs.end()) return known->second;
    return m_manifest_dirs.emplace(key, find_manifest_dir_uncached(start)).first->second;
}

std::filesystem::path ModuleGraphPass1::find_manifest_dir_uncached(const std::filesystem::path& start) const {
    namespace fs = std::filesystem;
    std::error_code ec;
    auto trimmed = [](fs::path p) {
        p = p.lexically_normal();
        if (p == ".") p.clear();
        if (!p.empty() && p.filename().empty() && p != p.parent_path()) p = p.parent_path();
        return p;
    };
    // `relative` climbs in step with `absolute`, so the result is written the way `start` was (files are matched by path).
    fs::path relative = trimmed(start);
    fs::path absolute = trimmed(fs::absolute(relative.empty() ? fs::path(".") : relative, ec));
    for (;;) {
        if (fs::exists(absolute / "fool.toml", ec)) return relative.empty() ? fs::path(".") : relative;
        if (absolute == absolute.parent_path()) return {};
        absolute = absolute.parent_path();
        if (relative.is_absolute()) relative = relative.parent_path();
        else if (relative.empty() || relative.filename() == "..") relative /= "..";
        else relative = relative.parent_path();
    }
}

std::filesystem::path ModuleGraphPass1::project_root(const std::filesystem::path& file) const {
    namespace fs = std::filesystem;
    const fs::path normal = file.lexically_normal();
    const fs::path manifest_dir = find_manifest_dir(normal.parent_path());
    if (!manifest_dir.empty()) return manifest_dir;
    const std::string text = normal.generic_string();
    for (const fs::path& root : m_search_paths) {
        const std::string prefix = root.lexically_normal().generic_string();
        if (text.starts_with(prefix)) return root.lexically_normal();
    }
    return normal.parent_path();
}

const Manifest& ModuleGraphPass1::manifest_for(const std::filesystem::path& dir) const {
    const std::string key = folder_key(dir);
    auto it = m_manifests.find(key);
    if (it == m_manifests.end()) it = m_manifests.emplace(key, load_manifest(dir, m_diag)).first;
    return it->second;
}

namespace {

/// A folder or package name as one segment of a module name: characters that cannot be in a name become `_`.
std::string name_segment(std::string_view text) {
    std::string out;
    for (const char c : text) out += (std::isalnum(static_cast<unsigned char>(c)) || c == '_') ? c : '_';
    if (out.empty() || std::isdigit(static_cast<unsigned char>(out.front()))) out.insert(out.begin(), '_');
    return out;
}

std::filesystem::path absolute_normal(const std::filesystem::path& path) {
    std::error_code ec;
    std::filesystem::path out = std::filesystem::absolute(path.empty() ? std::filesystem::path(".") : path, ec).lexically_normal();
    if (out.filename().empty() && out.has_parent_path() && out != out.parent_path()) out = out.parent_path();
    return out;
}

/// `dir` relative to `root` when it is `root` or inside it.
std::optional<std::filesystem::path> inside(const std::filesystem::path& dir, const std::filesystem::path& root) {
    const std::filesystem::path relative = dir.lexically_relative(root);
    if (relative.empty()) return std::nullopt;
    if (relative == ".") return std::filesystem::path{};
    if (*relative.begin() == "..") return std::nullopt;
    return relative;
}


} // namespace

ModulePackage ModuleGraphPass1::package_of(const std::filesystem::path& file) const {
    // the same for every file of a folder
    const std::string key = file.parent_path().generic_string();
    if (const auto known = m_folder_packages.find(key); known != m_folder_packages.end()) return known->second;
    return m_folder_packages.emplace(key, package_of_uncached(file)).first->second;
}

ModulePackage ModuleGraphPass1::package_of_uncached(const std::filesystem::path& file) const {
    namespace fs = std::filesystem;
    const fs::path dir = absolute_normal(file).parent_path();
    std::error_code ec;

    ModulePackage out;
    fs::path root;   // the package root
    if (inside(dir, absolute_normal(m_std_root))) {
        out.m_name = "std";
        out.m_local = false;
        root = absolute_normal(m_std_root);
    } else {
        const fs::path project = absolute_normal(project_root(file));
        const Manifest& manifest = manifest_for(project_root(file));
        if (manifest.m_has_manifest) out.m_name = manifest.m_name;
        root = project;
        // A package installed in the project's `packages` folder or a collection.
        std::vector<fs::path> installs{absolute_normal(manifest.packages_dir())};
        // Collections are already joined to the project folder by load_manifest: joining again doubles a relative path.
        for (const fs::path& collection : manifest.m_collections) installs.push_back(absolute_normal(collection));
        for (const fs::path& install : installs) {
            const auto relative = inside(dir, install);
            if (!relative || relative->empty()) continue;
            std::string folder = relative->begin()->string();
            root = install / folder;
            if (const size_t at = folder.find('@'); at != std::string::npos) folder.resize(at);   // `shapes@1.4.2` is the package `shapes`
            out.m_name = folder;
            out.m_local = false;
            const Manifest& installed = manifest_for(root);
            if (installed.m_has_manifest && !installed.m_name.empty()) out.m_name = installed.m_name;
            break;
        }
        // A package with its own `fool.toml` that is not one of the projects being built (a path dependency, an override
        // checkout, a collection) is a dependency too. In file mode there are no such projects: everything is local.
        if (out.m_local && manifest.m_has_manifest) {
            const std::vector<fs::path> projects = workspace_projects();
            const std::string key = folder_key(project_root(file));
            if (!projects.empty() && std::ranges::none_of(projects, [&](const fs::path& dir) { return folder_key(dir) == key; })) {
                out.m_local = false;
                if (out.m_name.empty()) out.m_name = project.filename().string();
            }
        }
    }
    if (!out.m_name.empty()) out.m_name = name_segment(out.m_name);
    out.m_key = out.m_local ? "local:" + folder_key(project_root(file)) : out.m_name;

    // File-module names count from the package's `src` or `lib` folder when the file is inside it (only a package with a
    // `fool.toml` has that convention), else from the package root.
    out.m_root = root;
    out.m_source_root = root;
    const Manifest& manifest = manifest_for(root);
    for (const std::string& name : {manifest.m_src, manifest.m_lib}) {
        if (!manifest.m_has_manifest) break;
        const fs::path candidate = (root / name).lexically_normal();
        if (fs::is_directory(candidate, ec) && inside(dir, candidate)) {
            out.m_source_root = candidate;
            break;
        }
    }
    return out;
}

ConstTable ModuleGraphPass1::option_constants(const ModuleNode& node) const {
    ConstTable table;
    if (node.m_files.empty()) return table;
    const auto values = resolution().m_options.find(package_of(node.m_files.front().m_path).m_name);
    if (values == resolution().m_options.end()) return table;
    auto& interner = StringInterner::get();
    for (const auto& [name, value] : values->second) {
        table[interner.intern("option:" + name)] = option_to_const(value);
    }
    return table;
}

const PackageFacts& ModuleGraphPass1::package_facts(const std::filesystem::path& file) const {
    const std::filesystem::path dir = find_manifest_dir(file.parent_path());
    const std::string key = dir.generic_string();
    if (const auto cached = m_facts_cache.find(key); cached != m_facts_cache.end()) return cached->second;

    PackageFacts facts;
    facts.m_os = m_target.m_os;
    facts.m_arch = m_target.m_arch;
    if (!dir.empty()) {
        const Manifest& manifest = manifest_for(dir);
        if (manifest.m_has_manifest) {
            facts.m_known = true;
            facts.m_name = manifest.m_name;
            facts.m_version = manifest.m_version;
            const Resolution& resolved = resolution();
            const std::string pkg_name = package_of(file).m_name;
            if (const auto* pkg = resolved.find(pkg_name)) {
                if (!pkg->m_version.empty()) facts.m_version = pkg->m_version;
                facts.m_features = pkg->m_features;
            } else if (const auto root = resolved.m_root_features.find(manifest.m_name); root != resolved.m_root_features.end()) {
                facts.m_features = root->second;   // a project's own features: its defaults and its profile's
            }
            for (const Feature& feat : manifest.m_features) facts.m_declared_features.insert(feat.m_name);
            for (const auto& [name, value] : manifest.m_info) facts.m_info[name] = option_to_const(value);
            for (const OptionDecl& opt : manifest.m_options) facts.m_options[opt.m_name] = option_to_const(opt.m_default);
            if (const auto opts = resolved.m_options.find(pkg_name); opts != resolved.m_options.end()) {
                for (const auto& [name, value] : opts->second) facts.m_options[name] = option_to_const(value);
            }
            for (const Dependency& dep : manifest.m_dependencies) {
                facts.m_declared_deps.insert(dep.m_name);
                if (resolved.absent(dir, dep.m_name) != nullptr) continue;   // optional and off, or not for this target: @has is false
                const ResolvedPackage* target = resolved.find(dep.m_name);
                if (target == nullptr) continue;
                const Manifest& dep_manifest = manifest_for(target->m_root);
                DepFacts dep_facts;
                dep_facts.m_version = target->m_version.empty() ? dep_manifest.m_version : target->m_version;
                dep_facts.m_features = target->m_features;
                for (const Feature& feat : dep_manifest.m_features) dep_facts.m_declared_features.insert(feat.m_name);
                for (const auto& [name, value] : dep_manifest.m_info) dep_facts.m_info[name] = option_to_const(value);
                for (const OptionDecl& opt : dep_manifest.m_options) dep_facts.m_options[opt.m_name] = option_to_const(opt.m_default);
                if (const auto opts = resolved.m_options.find(dep.m_name); opts != resolved.m_options.end()) {
                    for (const auto& [name, value] : opts->second) dep_facts.m_options[name] = option_to_const(value);
                }
                facts.m_deps.emplace(dep.m_name, std::move(dep_facts));
            }
        }
    }
    return m_facts_cache.emplace(key, std::move(facts)).first->second;
}

const PackageFacts& ModuleGraphPass1::package_facts(const ModuleNode& node) const {
    if (!node.m_files.empty()) return package_facts(node.m_files.front().m_path);
    static const PackageFacts empty;
    return empty;
}

void ModuleGraphPass1::collect_active_imports(const ModuleAST* ast, const std::filesystem::path& file_path,
                                              std::vector<ImportDeclNode*>& out) const {
    if (ast == nullptr) return;
    // Fast path: most files have only unconditional top-level `#import` lines and never need package facts or ConstEvaluator.
    bool needs_eval = false;
    for (const DeclNode* decl : ast->m_declarations) {
        if (const auto* block = fast_cast<const ConditionalDeclBlock*>(decl)) {
            for (const ConditionalDeclBranch& branch : block->m_branches) {
                if (decls_contain_import(branch.m_declarations)) { needs_eval = true; break; }
            }
            if (needs_eval) break;
        }
    }
    if (!needs_eval) {
        for (DeclNode* decl : ast->m_declarations) {
            if (auto* imp = fast_cast<ImportDeclNode*>(decl)) out.push_back(imp);
        }
        return;
    }

    // Only conditions on package facts are decided here. One that names a `#params` value or uses `def` depends on the
    // template arguments of each import of the module, which the graph does not know yet: every branch is followed, and
    // the module's check (SymbolTablePass0, which also reports the errors) chooses one.
    const PackageFacts& facts = package_facts(file_path);
    const ConstTable none;
    DiagnosticEngine quiet;
    quiet.set_echo(false);
    ConstEvaluator evaluator(none, quiet, m_target.m_pointer_width, INVALID_SYMBOL_ID, nullptr, &facts);
    evaluator.set_import_condition(nullptr, /*facts_only=*/true);
    auto walk = [&](auto&& self, const std::vector<DeclNode*>& decls) -> void {
        for (DeclNode* decl : decls) {
            if (auto* imp = fast_cast<ImportDeclNode*>(decl)) {
                out.push_back(imp);
            } else if (auto* block = fast_cast<ConditionalDeclBlock*>(decl)) {
                if (!std::ranges::any_of(block->m_branches, [](const ConditionalDeclBranch& branch) { return decls_contain_import(branch.m_declarations); })) continue;
                for (const ConditionalDeclBranch& branch : block->m_branches) {
                    if (branch.m_condition == nullptr) {
                        self(self, branch.m_declarations);
                        break;
                    }
                    const auto value = evaluator.evaluate(branch.m_condition, false);
                    if (!value) {
                        for (const ConditionalDeclBranch& any : block->m_branches) self(self, any.m_declarations);
                        break;
                    }
                    if (value->truthy()) {
                        self(self, branch.m_declarations);
                        break;
                    }
                }
            }
        }
    };
    walk(walk, ast->m_declarations);
}

SymbolID ModuleGraphPass1::import_prefix(std::string_view importer, SymbolID target) const {
    const ModuleNode* node = get_module(target);
    if (node == nullptr || node->m_files.empty() || importer.empty()) return INVALID_SYMBOL_ID;
    const ModulePackage from = package_of(std::filesystem::path(importer));
    const ModulePackage to = package_of(node->m_files.front().m_path);
    if (from.m_key == to.m_key || to.m_name.empty()) return INVALID_SYMBOL_ID;
    if (const Dependency* dependency = manifest_for(project_root(std::filesystem::path(importer))).find_dependency(to.m_name);
        dependency != nullptr && !dependency->m_prefix.empty()) {
        return StringInterner::get().intern(dependency->m_prefix);
    }
    if (const Manifest& own = manifest_for(to.m_root); own.m_has_manifest && !own.m_prefix.empty()) return StringInterner::get().intern(own.m_prefix);
    std::string name = to.m_name;   // `wave-tls` is `wave_tls` in code
    std::ranges::replace(name, '-', '_');
    return StringInterner::get().intern(name);
}

std::string ModuleGraphPass1::file_module_name(const std::filesystem::path& file) const {
    namespace fs = std::filesystem;
    const fs::path dir = absolute_normal(file).parent_path();
    std::string name;
    if (const auto relative = inside(dir, package_of(file).m_source_root)) {
        for (const fs::path& segment : *relative) name += name_segment(segment.string()) + ":";
    }
    // The stem, without a part or `@target`s: `store@linux.fex` belongs to the module `store`, `http.parse.fl` to `http`.
    return name + name_segment(parse_source_file_name(file).m_stem);
}

std::string ModuleGraphPass1::place_in_module(ModuleAST* ast, const std::filesystem::path& path) const {
    // The module is the path: `net/http.fl` is `net:http`, its part `net/http.parse.fl` is `net:http[parse]` (a module of its own
    // in the graph; `mod` and part imports treat it as `net:http`). Other packages' modules carry the package (`std:core:vec`).
    const ModulePackage package = package_of(path);
    std::string declared = file_module_name(path);
    if (const std::string part = parse_source_file_name(path).m_part; !part.empty()) declared += "[" + part + "]";
    // A project's own modules carry its package too, so `src/shapes/geo.fl` and the module `geo` of a dependency `shapes` stay
    // two modules. Only a loose file outside any package (no `fool.toml`) has none.
    const std::string full = package.m_name.empty() ? declared : package.m_name + ":" + declared;
    assign_source_module(ast, StringInterner::get().intern(full));
    return full;
}

std::vector<std::filesystem::path> ModuleGraphPass1::workspace_projects() const {
    std::vector<std::filesystem::path> projects;
    std::set<std::string> seen;
    for (const std::filesystem::path& root : m_search_paths) {
        std::error_code ec;
        if (!std::filesystem::is_directory(root, ec)) continue;
        std::filesystem::path dir = find_manifest_dir(root);
        if (dir.empty()) dir = root;
        if (seen.insert(folder_key(dir)).second) projects.push_back(dir);
    }
    for (const std::filesystem::path& dir : m_extra_projects) {
        if (seen.insert(folder_key(dir)).second) projects.push_back(dir);
    }
    return projects;
}

const Resolution& ModuleGraphPass1::resolution() const {
    if (!m_resolution) {
        std::vector<const Manifest*> roots;
        for (const std::filesystem::path& dir : workspace_projects()) roots.push_back(&manifest_for(dir));
        ResolveOptions options = m_resolve_options;   // `os = [...]` and `arch = [...]` on a dependency are about the target
        options.m_os = m_target.m_os;
        options.m_arch = m_target.m_arch;
        m_resolution = resolve_packages(roots, [this](const std::filesystem::path& dir) -> const Manifest& { return manifest_for(dir); },
                                        options, m_diag);
    }
    return *m_resolution;
}

std::string ModuleGraphPass1::package_key(std::string_view written) const {
    // `@pack:wave_tls` names the package `wave-tls` (a name with '-' cannot be written in code), as in Cargo
    std::string name(written);
    if (resolution().find(name) != nullptr || resolution().failure(name) != nullptr || name.find('_') == std::string::npos) return name;
    std::string hyphened = name;
    std::ranges::replace(hyphened, '_', '-');
    return resolution().find(hyphened) != nullptr || resolution().failure(hyphened) != nullptr ? hyphened : name;
}

PackageLocation ModuleGraphPass1::find_package(std::string_view name, const std::filesystem::path& from) const {
    const std::string package = package_key(name);
    // what the importing project says of the package: absent from this build, or a dev-dependency (for its tests, not its code)
    if (const std::filesystem::path owner = project_root(from); !owner.empty()) {
        const Manifest& manifest = manifest_for(owner);
        if (const std::string* why = resolution().absent(owner, package)) {
            return PackageLocation{{}, "the dependency '" + package + "' of " + (manifest.m_name.empty() ? std::string("this project") : "'" + manifest.m_name + "'") +
                                           " is not in this build: it is " + *why};
        }
        bool only_dev = false;
        for (const Dependency& dep : manifest.m_dependencies) {
            if (dep.m_name != package) continue;
            if (dep.m_kind != DependencyKind::Dev) {
                only_dev = false;
                break;
            }
            only_dev = true;
        }
        if (only_dev) {
            const std::string file = folder_key(from.parent_path()) + "/";
            for (const std::string& code : {manifest.m_src, manifest.m_lib}) {
                if (file.starts_with(folder_key(owner / code) + "/")) {
                    return PackageLocation{{}, "'" + package + "' is a dev-dependency: only the project's tests, examples and benchmarks import it, not its " +
                                                   code + "/ files (move it to [dependencies] if the code needs it)"};
                }
            }
        }
    }
    if (const ResolvedPackage* resolved = resolution().find(package)) return PackageLocation{resolved->m_root, {}};
    if (const std::string* failure = resolution().failure(package)) return PackageLocation{{}, *failure};
    // A package nothing declares: the first installed copy, without a version check.
    std::vector<const Manifest*> projects;
    std::set<std::string> seen;
    auto add = [&](const std::filesystem::path& dir) {
        if (seen.insert(folder_key(dir)).second) projects.push_back(&manifest_for(dir));
    };
    add(project_root(from));
    for (const std::filesystem::path& dir : workspace_projects()) add(dir);
    return locate_package(package, projects, [this](const std::filesystem::path& dir) -> const Manifest& { return manifest_for(dir); });
}

std::string ModuleGraphPass1::describe_projects() const {
    std::ostringstream out;
    for (const std::filesystem::path& dir : workspace_projects()) {
        const Manifest& manifest = manifest_for(dir);
        out << "project " << (manifest.m_name.empty() ? "(unnamed)" : manifest.m_name);
        if (!manifest.m_version.empty()) out << " " << manifest.m_version;
        out << " (" << dir.generic_string() << ")\n";
        out << "  fool.toml:      " << (manifest.m_has_manifest ? "found" : "none") << "\n";
        out << "  overwrite.toml: " << (manifest.m_has_overwrite ? "found" : "none") << "\n";
        out << "  src: " << manifest.m_src << ", lib: " << manifest.m_lib << "\n";
        if (!manifest.m_fool.empty()) out << "  needs foolc: " << manifest.m_fool << " (this is " << compiler_version() << ")\n";
        const PackageMetadata& meta = manifest.m_metadata;
        const auto line = [&](const char* label, const std::string& text) { if (!text.empty()) out << "  " << label << ": " << text << "\n"; };
        const auto list = [&](const char* label, const std::vector<std::string>& items) {
            if (items.empty()) return;
            out << "  " << label << ":";
            for (size_t i = 0; i < items.size(); ++i) out << (i == 0 ? " " : ", ") << items[i];
            out << "\n";
        };
        line("description", meta.m_description);
        list("authors", meta.m_authors);
        line("license", meta.m_license);
        line("repository", meta.m_repository);
        line("homepage", meta.m_homepage);
        line("documentation", meta.m_documentation);
        line("readme", meta.m_readme);
        list("keywords", meta.m_keywords);
        list("categories", meta.m_categories);
        list("include", meta.m_include);
        list("exclude", meta.m_exclude);
        out << "  packages: " << manifest.packages_dir().lexically_normal().generic_string() << "\n";
        if (!manifest.m_collections.empty()) {
            out << "  collections:\n";
            for (const std::filesystem::path& collection : manifest.m_collections) out << "    " << collection.generic_string() << "\n";
        }
        if (const auto on = resolution().m_root_features.find(manifest.m_name); on != resolution().m_root_features.end() && !on->second.empty()) {
            out << "  features on:";
            for (const std::string& feature : on->second) out << " " << feature;
            out << "\n";
        }
        if (manifest.m_dependencies.empty()) continue;
        out << "  dependencies:\n";
        for (const Dependency& dependency : manifest.m_dependencies) {
            out << "    " << dependency.m_name;
            if (!dependency.m_version.empty()) out << " " << dependency.m_version;
            std::string notes;
            if (dependency.m_kind != DependencyKind::Normal) notes += std::string(Manifest::kind_name(dependency.m_kind));
            if (dependency.m_optional) notes += std::string(notes.empty() ? "" : ", ") + "optional";
            if (!dependency.m_default_features) notes += std::string(notes.empty() ? "" : ", ") + "no default features";
            if (!notes.empty()) out << " (" << notes << ")";
            if (const std::string* why = resolution().absent(dir, dependency.m_name)) {
                out << " -> absent: " << *why << "\n";
                continue;
            }
            const PackageLocation found = find_package(dependency.m_name, dir / "fool.toml");
            if (found.m_root.empty()) out << " -> not found: " << found.m_error << "\n";
            else out << " -> " << found.m_root.generic_string() << "\n";
        }
    }
    const Resolution& resolved = resolution();
    if (!resolved.m_packages.empty()) {
        out << "resolved packages:\n";
        for (const auto& [name, package] : resolved.m_packages) {
            out << "  " << name << " " << (package.m_version.empty() ? std::string("(unversioned)") : package.m_version) << " -> "
                << package.m_root.generic_string() << " (" << package.m_source;
            if (package.m_override) out << ", override";
            if (package.m_locked) out << ", locked";
            if (package.m_retracted) out << ", retracted by " << package.m_retracted_by;
            if (package.m_yanked) out << ", yanked";
            if (!package.m_commit.empty()) out << ", commit " << package.m_commit.substr(0, 12);
            out << ")";
            if (!package.m_features.empty()) {
                out << " features:";
                for (const std::string& feature : package.m_features) out << " " << feature;
            }
            out << "\n";
        }
    }
    return out.str();
}

std::filesystem::path ModuleGraphPass1::import_base(const ImportDeclNode& imp, const std::filesystem::path& from,
                                                    std::string& error) const {
    namespace fs = std::filesystem;
    const fs::path dir = from.lexically_normal().parent_path();
    fs::path base;
    // The nearest enclosing folder called `name` (`src`, `lib` unless fool.toml renames them), else `<project root>/name`, else the project root.
    auto anchored = [&](bool source) {
        const fs::path root = project_root(from);
        const Manifest& manifest = manifest_for(root);
        const std::string& name = source ? manifest.m_src : manifest.m_lib;
        if (name.find('/') == std::string::npos && name.find('\\') == std::string::npos) {
            for (fs::path p = dir; !p.empty(); p = p.parent_path()) {
                if (p.filename() == name) return p;
                if (p == p.parent_path()) break;
            }
        }
        std::error_code ec;
        return fs::is_directory(root / name, ec) ? root / name : root;
    };
    switch (imp.m_root) {
        case ImportRoot::Relative: base = dir; break;
        case ImportRoot::Std: base = m_std_root; break;
        case ImportRoot::Src: base = anchored(true); break;
        case ImportRoot::Lib: base = anchored(false); break;
        case ImportRoot::Sup:
            base = dir;
            for (uint32_t i = 0; i < imp.m_up; ++i) base /= "..";
            break;
        case ImportRoot::Pack: {
            const PackageLocation found = find_package(text_of(imp.m_pack), from);
            if (found.m_root.empty()) {
                error = found.m_error;
                return {};
            }
            std::error_code ec;
            const Manifest& manifest = manifest_for(found.m_root);
            const fs::path lib = found.m_root / manifest.m_lib;
            base = fs::is_directory(lib, ec) ? lib : found.m_root;
            if (imp.m_segments.empty()) {
                // `#import @pack:name;` imports the package's entry file, `lib.fo` unless its fool.toml names another.
                if (!fs::is_regular_file(base / manifest.m_lib_file, ec)) {
                    error = "the package '" + std::string(text_of(imp.m_pack)) + "' has no entry file '" + manifest.m_lib_file +
                            "' in '" + base.filename().string() + "/'; import one of its files ('@pack:" + std::string(text_of(imp.m_pack)) +
                            ":name') or give it one";
                    return {};
                }
                base /= fs::path(manifest.m_lib_file).stem();
            } else if (folder_key(project_root(from)) != folder_key(found.m_root)) {
                // Its other files are closed to dependents unless `[package] export` lists them (`geo/solid`) or their folder (`geo/*`).
                std::string path;
                for (SymbolID segment : imp.m_segments) path += (path.empty() ? "" : "/") + std::string(text_of(segment));
                const size_t slash = path.rfind('/');
                const std::string folder = slash == std::string::npos ? "*" : path.substr(0, slash) + "/*";
                const bool entry = path == fs::path(manifest.m_lib_file).stem().string();
                const auto lists = [&](const std::vector<std::string>& exports) { return std::ranges::contains(exports, path) || std::ranges::contains(exports, folder); };
                // a file of a feature: open only while the feature is on (a dependent turns it on: `features = ["tls"]`)
                const Feature* gate = nullptr;
                for (const Feature& feature : manifest.m_features) {
                    if (lists(feature.m_export)) {
                        gate = &feature;
                        break;
                    }
                }
                if (gate != nullptr) {
                    const ResolvedPackage* resolved = resolution().find(package_key(text_of(imp.m_pack)));
                    if (resolved != nullptr && resolved->m_features.contains(gate->m_name)) break;
                    error = "'" + path + "' of the package '" + std::string(text_of(imp.m_pack)) + "' belongs to its feature '" + gate->m_name +
                            "', which is off: turn it on in the dependency, '" + std::string(text_of(imp.m_pack)) + " = { ..., features = [\"" +
                            gate->m_name + "\"] }'";
                    return {};
                }
                if (!entry && !lists(manifest.m_export)) {
                    std::string listed;
                    for (const std::string& item : manifest.m_export) listed += (listed.empty() ? "" : ", ") + item;
                    error = "'" + path + "' is not exported by the package '" + std::string(text_of(imp.m_pack)) + "'; " +
                            (listed.empty() ? "its fool.toml exports none of its files, so import the package itself ('@pack:" +
                                                  std::string(text_of(imp.m_pack)) + "')"
                                            : "its fool.toml 'export' lists: " + listed);
                    return {};
                }
            }
            break;
        }
        case ImportRoot::Part:
            error = "a part is not a path";   // resolved by module, before any path is made
            return {};
        case ImportRoot::Drive: {
            std::string drive(text_of(imp.m_drive));
            for (char& c : drive) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            base = fs::path(drive + ":/");
            break;
        }
    }
    for (SymbolID segment : imp.m_segments) base /= std::string(text_of(segment));
    base = base.lexically_normal();
    if (base.filename().empty()) base = base.parent_path();
    if (base.empty()) base = ".";
    return base;
}

std::vector<size_t> ModuleGraphPass1::match_files(const std::filesystem::path& base) const {
    // a path names a unit, never a folder; each file's unit is computed once, when it is added
    const auto found = m_files_by_unit.find(base.generic_string());
    return found == m_files_by_unit.end() ? std::vector<size_t>{} : found->second;
}

bool ModuleGraphPass1::load_from_disk(const std::filesystem::path& base) {
    namespace fs = std::filesystem;
    const std::string key = base.generic_string();
    std::vector<fs::path> found;
    // The files of the unit `base` names: one folder is listed, nothing else is searched.
    const fs::path dir = base.parent_path().empty() ? fs::path(".") : base.parent_path();
    for (const fs::path& file : source_listing(dir)) {
        if (unit_key(file.string()) != key) continue;
        if (!m_target.file_applies(file)) {
            m_skipped_files.insert(file.generic_string());
            continue;
        }
        found.push_back(file);
    }
    std::ranges::sort(found);
    for (const fs::path& file : found) add_source_file(file);
    return !found.empty();
}


const ResolvedImport* ModuleGraphPass1::resolved_import(const ImportDeclNode* decl) const {
    auto it = m_resolved.find(decl);
    return it == m_resolved.end() ? nullptr : &it->second;
}

bool ModuleGraphPass1::resolve_imports() {
    size_t errors_before = m_diag.error_count();
    TargetConfig target = m_target;

    // Files an import names that were not indexed yet are loaded now; their own imports are followed in turn.
    for (size_t i = 0; i < m_files.size(); ++i) {
        const std::filesystem::path from = m_files[i].m_path;
        std::vector<ImportDeclNode*> imports;
        collect_active_imports(m_files[i].m_ast, from, imports);
        for (ImportDeclNode* imp : imports) {
            if (imp->m_root == ImportRoot::Part) {
                // `#import [parse];` in `net/http.fl` (or in another part, `net/http.lex.fl`): the files `net/http.parse.*`.
                const SourceFileName name = parse_source_file_name(from);
                if (name.m_stem.empty() || imp->m_segments.empty()) continue;
                const std::filesystem::path base = from.lexically_normal().parent_path() / (name.m_stem + "." + std::string(text_of(imp->m_segments.front())));
                if (match_files(base).empty()) load_from_disk(base);
                continue;
            }
            std::string ignored;
            const std::filesystem::path base = import_base(*imp, from, ignored);
            if (base.empty() || !match_files(base).empty()) continue;
            load_from_disk(base);
        }
    }

    for (auto& [module_name, node] : m_modules) {
        std::set<std::string> dependencies;
        for (const ModuleFile& file : node.m_files) {
            std::vector<ImportDeclNode*> imports;
            collect_active_imports(file.m_ast, file.m_path, imports);
            m_diag.set_current_file(file.m_path.string());

            for (ImportDeclNode* imp : imports) {
                if (imp->m_module != node.m_name) continue;
                const std::string spelled(text_of(imp->m_module_path));
                if (imp->m_root == ImportRoot::Part) {
                    resolve_part_import(*imp, module_name, spelled, dependencies);
                    continue;
                }
                std::string error;
                const std::filesystem::path base = import_base(*imp, file.m_path, error);
                if (base.empty()) {
                    m_diag.error(imp->m_span, "L0093", "unresolved import '" + spelled + "': " + error);
                    continue;
                }
                const std::vector<size_t> matched = match_files(base);
                if (matched.empty()) {
                    const auto skipped = std::ranges::find_if(m_skipped_files, [&](const std::string& file) { return unit_key(file) == base.generic_string(); });
                    if (skipped != m_skipped_files.end()) {
                        m_diag.error(imp->m_span, "L0093", "unresolved import '" + spelled + "': its files are for other targets ('" +
                                                  std::filesystem::path(*skipped).filename().string() + "' does not match " + target.to_string() + ")");
                        continue;
                    }
                    std::error_code ec;
                    if (std::filesystem::is_directory(base, ec)) {
                        m_diag.error(imp->m_span, "L0093", "unresolved import '" + spelled + "': '" + base.generic_string() + "' is a folder, and an "
                                                  "import names a file; import one of its modules ('" + spelled + ":name'), or write '" +
                                                  base.filename().string() + ".fo' beside the folder to re-export them ('pub #import " +
                                                  base.filename().string() + ":name;')");
                        continue;
                    }
                    m_diag.error(imp->m_span, "L0093", "unresolved import '" + spelled + "': no file '" + base.generic_string() +
                                              ".fo', '.fl' or '.fex'");
                    continue;
                }
                // A path names a unit (file stem) before a folder: `core` is `core.fo` even beside a folder `core/` (`match_files`).

                // The modules the named files belong to, and which files of each the import covers.
                std::map<std::string, std::set<std::string>> by_module;
                for (size_t index : matched) {
                    for (SymbolID section : m_files[index].m_ast->m_module_sections) {
                        by_module[std::string(text_of(section))].insert(unit_key(m_files[index].m_path.string()));
                    }
                }
                // A part's files may be named by path only from files of the part's own module.
                const std::string_view own_owner = owner_of(module_name);
                std::vector<std::string> foreign_parts;
                for (const auto& [name, units] : by_module) {
                    if (name != owner_of(name) && owner_of(name) != own_owner) foreign_parts.push_back(name);
                }
                if (!foreign_parts.empty() && foreign_parts.size() == by_module.size()) {
                    const std::string& part = foreign_parts.front();
                    m_diag.error(imp->m_span, "L0093", "'" + spelled + "' is the part '" + part.substr(owner_of(part).size() + 1, part.size() - owner_of(part).size() - 2) +
                                              "' of module '" + std::string(owner_of(part)) + "': only files of that module may import it; import the module instead");
                    continue;
                }
                for (const std::string& part : foreign_parts) by_module.erase(part);   // a folder import skips the parts in it

                ResolvedImport resolved;
                for (auto& [name, units] : by_module) {
                    if (name == module_name) continue;   // files of this module: their names are already visible
                    resolved.m_targets.push_back(ResolvedImportTarget{StringInterner::get().intern(name), std::move(units)});
                    dependencies.insert(name);
                }
                if (resolved.m_targets.empty()) {
                    m_diag.error(imp->m_span, "L0093", "module '" + module_name + "' imports itself ('" + spelled + "' names only its own files)");
                    continue;
                }

                // Template arguments belong to one module: names must exist on it, values must be constants.
                if (!imp->m_template_args.empty() && resolved.m_targets.size() != 1) {
                    m_diag.error(imp->m_span, "L0093", "template arguments need an import that names exactly one module, but '" + spelled +
                                              "' names " + std::to_string(resolved.m_targets.size()));
                    m_resolved[imp] = std::move(resolved);
                    continue;
                }
                const std::string target_name(text_of(resolved.m_targets.front().m_module));
                ModuleNode& dep = m_modules.at(target_name);
                m_resolved[imp] = std::move(resolved);
                ConstTable overrides;
                ConstTable empty;
                ConstEvaluator evaluator(empty, m_diag);
                std::set<SymbolID> given;
                for (const ImportArg& arg : imp->m_template_args) {
                    const bool known = std::ranges::any_of(dep.m_parameters, [&](const ModuleParam& p) { return p.m_name == arg.m_name; });
                    if (!known) {
                        const bool is_str = std::ranges::any_of(dep.m_files, [&](const ModuleFile& f) {
                            return f.m_ast != nullptr && std::ranges::any_of(f.m_ast->m_declarations, [&](const DeclNode* decl) {
                                const auto* var = fast_cast<const VarDeclNode*>(decl);
                                return var != nullptr && var->m_str_param && var->m_name == arg.m_name;
                            });
                        });
                        if (is_str) {
                            m_diag.error(arg.m_span, "L0093", "'" + std::string(text_of(arg.m_name)) + "' of module '" + target_name +
                                                     "' is a '#str' parameter, which an import cannot set: pass the text at run time (a "
                                                     "constructor argument or a 'const'), or set it on the program's entry with 'foolc -D " +
                                                     std::string(text_of(arg.m_name)) + "=...'");
                        } else {
                            m_diag.error(arg.m_span, "L0093", "module '" + target_name + "' has no template parameter '" +
                                                     std::string(text_of(arg.m_name)) + "'");
                        }
                        continue;
                    }
                    if (!given.insert(arg.m_name).second) {
                        m_diag.error(arg.m_span, "L0093", "template argument '" + std::string(text_of(arg.m_name)) +
                                                 "' is specified more than once");
                        continue;
                    }
                    if (auto value = evaluator.evaluate(arg.m_value)) overrides[arg.m_name] = *value;
                }

                if (overrides.empty()) continue;
                std::vector<std::pair<std::string, std::string>> rendered;
                for (const auto& [name, value] : overrides) {
                    rendered.emplace_back(std::string(text_of(name)), value.to_string());
                }
                std::ranges::sort(rendered);
                std::string key = target_name + "<" +
                                  join(rendered, ",", [](const auto& entry) { return entry.first + "=" + entry.second; }) +
                                  ">@" + target.to_string();
                const std::string where = file.m_path.generic_string() + ":" + std::to_string(imp->m_span.m_start.m_line);
                const auto existing = std::ranges::find_if(dep.m_instantiations, [&](const ModuleInstantiation& inst) { return inst.m_key == key; });
                if (existing != dep.m_instantiations.end()) existing->m_requested_by.emplace_back(node.m_name, where);
                else dep.m_instantiations.push_back(ModuleInstantiation{key, std::move(overrides), {{node.m_name, where}}});
            }
        }

        node.m_dependencies.clear();
        for (const std::string& dependency : dependencies) {
            node.m_dependencies.push_back(StringInterner::get().intern(dependency));
        }
    }

    // Parts take the template parameters of their module, and every set of arguments an import gives the module: a part is
    // checked with the same arguments, under the module's instantiation key, so the module's check can find the part's.
    for (auto& [module_name, node] : m_modules) {
        const std::string_view owner = owner_of(module_name);
        if (owner == module_name) continue;
        const auto found = m_modules.find(std::string(owner));
        if (found == m_modules.end()) continue;
        node.m_parameters = found->second.m_parameters;
        node.m_instantiations = found->second.m_instantiations;
    }
    return m_diag.error_count() == errors_before;
}

void ModuleGraphPass1::resolve_part_import(ImportDeclNode& imp, const std::string& module_name, const std::string& spelled,
                                           std::set<std::string>& dependencies) {
    const std::string part(text_of(imp.m_segments.front()));
    const std::string owner(owner_of(module_name));
    const std::string target = owner + "[" + part + "]";
    if (target == module_name) {
        m_diag.error(imp.m_span, "L0094", "part '" + part + "' of module '" + owner + "' imports itself");
        return;
    }
    if (!m_modules.contains(target)) {
        const std::string stem = parse_source_file_name(std::filesystem::path(std::string(m_diag.current_file()))).m_stem;
        m_diag.error(imp.m_span, "L0094", "module '" + owner + "' has no part '" + part + "' (no file '" + stem + "." + part + ".fo' or '" + stem + "." +
                                 part + ".fl' beside this one)");
        return;
    }
    if (!imp.m_template_args.empty()) {
        m_diag.error(imp.m_span, "L0094", "a part takes the template parameters of its module: remove the template arguments from '#import " + spelled + "'");
    }
    ResolvedImport resolved;
    resolved.m_targets.push_back(ResolvedImportTarget{StringInterner::get().intern(target), {}});
    m_resolved[&imp] = std::move(resolved);
    dependencies.insert(target);
}

bool ModuleGraphPass1::expand_macros() {
    if (m_pending_macros.empty()) return true;
    const size_t errors_before = m_diag.error_count();

    // What each file can call: its own macros, the `pub`, `pkg` and `mod` ones of the other files of its module, and from what it
    // imports the `pub` ones (and the `pkg` ones when that module is in the same package).
    // A `$( ... )` of a macro may also run the `constx fn` and use the constants of the same files.
    std::map<std::string, std::vector<const ModuleAST*>> const_sources;
    for (const PendingMacroFile& pending : m_pending_macros) {
        const ModuleFile& file = m_files[pending.m_file];
        MacroScope scope;
        enum class Reach : uint8_t { File, Module, Package, Outside };
        const auto package_of_module = [&](SymbolID module) {
            const auto found = m_module_packages.find(module);
            return found == m_module_packages.end() ? std::string() : found->second;
        };
        const std::string own_package = pending.m_first->m_module_sections.empty() ? std::string() : package_of_module(pending.m_first->m_module_sections.front());
        auto add = [&](const ModuleAST* ast, Reach reach, const std::set<SymbolID>* names, const std::map<SymbolID, SymbolID>* aliases = nullptr) {
            for (const MacroDef& def : ast->m_macros) {
                const bool visible = reach == Reach::File || def.m_is_pub || (def.m_is_pkg && reach != Reach::Outside) ||
                                     (def.m_is_mod && reach == Reach::Module);
                if (!visible) continue;
                if (names != nullptr && !names->contains(def.m_name)) continue;
                scope.emplace(def.m_name, &def);
                if (aliases != nullptr) {
                    for (const auto& [alias, original] : *aliases) {
                        if (original == def.m_name) scope.emplace(alias, &def);   // `#import {swap} as {exchange} from ...`
                    }
                }
            }
        };
        add(pending.m_first, Reach::File, nullptr);
        std::vector<const ModuleAST*> sources{pending.m_first};
        for (SymbolID section : pending.m_first->m_module_sections) {
            const auto module = m_modules.find(std::string(text_of(section)));
            if (module == m_modules.end()) continue;
            for (const ModuleFile& other : module->second.m_files) {
                if (other.m_ast != pending.m_first) {
                    add(other.m_ast, Reach::Module, nullptr);
                    sources.push_back(other.m_ast);
                }
            }
        }
        std::vector<ImportDeclNode*> imports;
        collect_active_imports(pending.m_first, file.m_path, imports);
        for (const ImportDeclNode* imp : imports) {
            const ResolvedImport* resolved = resolved_import(imp);
            if (resolved == nullptr) continue;
            std::set<SymbolID> only(imp->m_names.begin(), imp->m_names.end());
            std::map<SymbolID, SymbolID> aliases;
            for (size_t i = 0; i < imp->m_aliases.size() && i < imp->m_names.size(); ++i) {
                if (imp->m_aliases[i] != INVALID_SYMBOL_ID) aliases[imp->m_aliases[i]] = imp->m_names[i];
            }
            for (const ResolvedImportTarget& target : resolved->m_targets) {
                const auto module = m_modules.find(std::string(text_of(target.m_module)));
                if (module == m_modules.end()) continue;
                // An imported part of this file's own module (or the module of this part) is in the module: its `mod` macros reach here.
                const bool same_module = !pending.m_first->m_module_sections.empty() &&
                                         owner_of(text_of(target.m_module)) == owner_of(text_of(pending.m_first->m_module_sections.front()));
                const Reach reach = same_module ? Reach::Module
                                  : !own_package.empty() && package_of_module(target.m_module) == own_package ? Reach::Package : Reach::Outside;
                for (const ModuleFile& other : module->second.m_files) {
                    // A part import names no units: it takes the whole part.
                    if (target.m_units.empty() || target.m_units.contains(unit_key(other.m_path.string()))) {
                        add(other.m_ast, reach, imp->m_selective ? &only : nullptr, &aliases);
                        sources.push_back(other.m_ast);
                    }
                }
            }
        }
        m_macro_scopes[file.m_path.string()] = std::move(scope);
        const_sources[file.m_path.string()] = std::move(sources);
    }

    std::map<std::string, std::unique_ptr<ConstEnvironment>> environments;
    const MacroEvaluator evaluate = [&](const std::string& path, const ExprNode* expression, std::string& problem) -> std::optional<MacroValue> {
        const auto sources = const_sources.find(path);
        if (sources == const_sources.end()) {
            problem = "the file of the macro is not known";
            return std::nullopt;
        }
        auto& environment = environments[path];
        if (!environment) environment = std::make_unique<ConstEnvironment>(sources->second, m_target.m_pointer_width);
        const auto value = environment->evaluate(expression, problem);
        if (!value) return std::nullopt;
        MacroValue out;
        switch (value->m_kind) {
            case ConstValue::Kind::Int: out.m_kind = MacroValue::Kind::Int; out.m_int = value->m_int; out.m_unsigned = value->m_unsigned; break;
            case ConstValue::Kind::Float: out.m_kind = MacroValue::Kind::Float; out.m_float = value->m_float; break;
            case ConstValue::Kind::Bool: out.m_kind = MacroValue::Kind::Bool; out.m_bool = value->m_bool; break;
        }
        return out;
    };
    MacroExpander expander(m_arena, m_diag, [this](const std::string& path) -> const MacroScope* {
        const auto found = m_macro_scopes.find(path);
        return found == m_macro_scopes.end() ? nullptr : &found->second;
    }, evaluate);
    // A name a template writes is looked up in the module of the macro (SymbolTablePass0::bind_macro_names): the tokens carry
    // the macro's file, the parse tree its module.
    std::unordered_map<std::string, SymbolID> module_of_file;
    for (const auto& [name, node] : m_modules) {
        for (const ModuleFile& other : node.m_files) module_of_file.emplace(other.m_path.string(), StringInterner::get().intern(name));
    }
    for (PendingMacroFile& pending : m_pending_macros) {
        ModuleFile& file = m_files[pending.m_file];
        m_diag.set_current_file(file.m_path.string());
        const std::vector<Token> expanded = expander.expand_file(*pending.m_first, pending.m_tokens, m_macro_scopes[file.m_path.string()]);
        pending.m_expanded = render_tokens(expanded);

        // A call that failed is reported once, at the call: the code left around it is not parsed for more errors.
        DiagnosticEngine silent;
        silent.set_echo(false);
        Parser parser(expanded, m_arena, m_diag.error_count() != errors_before ? silent : m_diag);
        ModuleAST* final_ast = parser.parse_module();
        final_ast->m_macros = pending.m_first->m_macros;
        const auto to_module = [&](SymbolID& home) {   // a macro of the file's own module: its names are found as they are
            if (home == INVALID_SYMBOL_ID) return true;
            const auto found = module_of_file.find(std::string(StringInterner::get().resolve(home)));
            home = found == module_of_file.end() || found->second == pending.m_first->m_module_name ? INVALID_SYMBOL_ID : found->second;
            return home == INVALID_SYMBOL_ID;
        };
        std::erase_if(final_ast->m_home_names, [&](IdentifierExpr* id) { return to_module(id->m_home); });
        for (TypeNode* type : final_ast->m_type_paths) to_module(type->m_home);
        for (PathExpr* path : final_ast->m_expr_paths) to_module(path->m_home);
        assign_source_file(final_ast, file.m_path.string());
        assign_source_module(final_ast, pending.m_first->m_module_name);

        // The imports of the new tree are the same, in the same order: they keep what `resolve_imports` found.
        std::vector<ImportDeclNode*> before;
        std::vector<ImportDeclNode*> after;
        collect_active_imports(pending.m_first, file.m_path, before);
        collect_active_imports(final_ast, file.m_path, after);
        if (before.size() == after.size()) {
            for (size_t i = 0; i < before.size(); ++i) {
                const auto resolved = m_resolved.find(before[i]);
                if (resolved == m_resolved.end()) continue;
                m_resolved[after[i]] = std::move(resolved->second);
                m_resolved.erase(before[i]);
            }
        }

        for (auto& [name, node] : m_modules) {
            for (ModuleFile& other : node.m_files) {
                if (other.m_ast == pending.m_first) other.m_ast = final_ast;
            }
        }
        file.m_ast = final_ast;
        pending.m_first = final_ast;
    }
    return m_diag.error_count() == errors_before;
}

std::string ModuleGraphPass1::expanded_sources() const {
    std::string out;
    for (const PendingMacroFile& pending : m_pending_macros) {
        out += "/* ---- " + m_files[pending.m_file].m_path.generic_string() + " (macros expanded) ---- */\n" + pending.m_expanded + "\n";
    }
    return out;
}

bool ModuleGraphPass1::sort_topological() {
    enum class Mark { Unvisited, InProgress, Done };
    std::map<std::string, Mark> marks;
    for (const auto& [name, node] : m_modules) marks[name] = Mark::Unvisited;
    std::vector<std::string> stack;
    bool ok = true;
    m_topological_order.clear();
    m_diag.set_current_file("");

    // Recursive lambda via std::function-free explicit helper struct.
    struct Visitor {
        ModuleGraphPass1& m_graph;
        std::map<std::string, Mark>& m_marks;
        std::vector<std::string>& m_stack;
        bool& m_ok;

        void visit(const std::string& name) {
            m_marks[name] = Mark::InProgress;
            m_stack.push_back(name);
            const ModuleNode& node = m_graph.m_modules.at(name);
            for (SymbolID dep_id : node.m_dependencies) {
                std::string dep(StringInterner::get().resolve(dep_id));
                if (!m_graph.m_modules.contains(dep)) continue;
                if (m_marks[dep] == Mark::Unvisited) {
                    visit(dep);
                } else if (m_marks[dep] == Mark::InProgress) {
                    std::string cycle;
                    const auto start = std::ranges::find(m_stack, dep);
                    for (auto it = start; it != m_stack.end(); ++it) cycle += *it + " -> ";
                    cycle += dep;
                    m_graph.m_diag.error(SourceSpan{}, "L0095", "circular module dependency: " + cycle);
                    m_ok = false;
                }
            }
            m_stack.pop_back();
            m_marks[name] = Mark::Done;
            m_graph.m_topological_order.push_back(node.m_name);
        }
    };

    Visitor visitor{*this, marks, stack, ok};
    for (const auto& [name, node] : m_modules) {
        if (marks[name] == Mark::Unvisited) visitor.visit(name);
    }
    return ok;
}

const ModuleNode* ModuleGraphPass1::get_module(SymbolID name) const {
    auto it = m_modules.find(std::string(text_of(name)));
    return it == m_modules.end() ? nullptr : &it->second;
}

} // namespace fool
