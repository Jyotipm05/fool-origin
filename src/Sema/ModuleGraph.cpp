//
// Created by jmbab on 06-11-2026.
//

/**
 * @file ModuleGraph.cpp
 * @brief Pass 1: module indexing by declared name, import resolution, template argument
 *        validation and topological ordering.
 */

module;

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <ranges>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

module fool.sema;

import fool.lexer;
import fool.macros;
import fool.manifest;
import fool.parser;
import fool.resolve;

namespace fool {

namespace {

std::string_view text_of(SymbolID id) { return StringInterner::get().resolve(id); }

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

/// Imports may sit inside top-level `@if` blocks; the graph conservatively follows all branches.
void collect_imports(const std::vector<DeclNode*>& decls, std::vector<ImportDeclNode*>& out) {
    for (DeclNode* decl : decls) {
        if (auto* imp = dynamic_cast<ImportDeclNode*>(decl)) {
            out.push_back(imp);
        } else if (auto* block = dynamic_cast<ConditionalDeclBlock*>(decl)) {
            for (const ConditionalDeclBranch& branch : block->m_branches) collect_imports(branch.m_declarations, out);
        }
    }
}

/// `#grant` module `pattern` covers `module`: `a:b` itself, `a:*` every module below `a`, `*` any module.
bool grant_covers(std::string_view pattern, std::string_view module) {
    if (pattern == "*") return true;
    if (pattern.size() >= 2 && pattern.ends_with(":*")) return module.starts_with(pattern.substr(0, pattern.size() - 1));
    return pattern == module;
}

void collect_grants(const std::vector<DeclNode*>& decls, std::vector<const GrantDeclNode*>& out) {
    for (const DeclNode* decl : decls) {
        if (const auto* grant = dynamic_cast<const GrantDeclNode*>(decl)) {
            out.push_back(grant);
        } else if (const auto* block = dynamic_cast<const ConditionalDeclBlock*>(decl)) {
            for (const ConditionalDeclBranch& branch : block->m_branches) collect_grants(branch.m_declarations, out);
        }
    }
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
    // Installed packages are not part of the project: they are loaded when something imports them, not indexed up front.
    std::set<std::string> installed;
    for (const std::filesystem::path& project : workspace_projects()) {
        installed.insert(folder_key(manifest_for(project).packages_dir()));   // also reports manifest problems up front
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
            if (entry.is_regular_file() && role_for_extension(entry.path(), role) && m_target.file_applies(entry.path())) {
                files.push_back(entry.path());
            }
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
        m_diag.error(SourceSpan{}, "unsupported file extension (expected .fo, .fl or .fex)");
        return;
    }

    if (!m_loaded.insert(path.lexically_normal().generic_string()).second) return; // already indexed

    std::ifstream in(path, std::ios::binary);
    if (!in) {
        m_diag.set_current_file(path.string());
        m_diag.error(SourceSpan{}, "cannot open file");
        return;
    }
    std::stringstream buffer;
    buffer << in.rdbuf();
    std::string source = buffer.str();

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
    assign_source_file(ast, path.string());
    m_files.push_back(ModuleFile{path, role, ast});
    if (has_macros) {
        for (MacroDef& def : ast->m_macros) def.m_file = path.string();
        m_pending_macros.push_back(PendingMacroFile{m_files.size() - 1, std::move(macro_tokens), ast, {}});
    }

    if (ast->m_module_sections.empty()) {
        m_diag.error(SourceSpan{}, "file does not declare a module (expected 'module name;')");
        return;
    }

    std::set<SymbolID> seen;
    for (SymbolID section : ast->m_module_sections) {
        if (!seen.insert(section).second) continue;
        ModuleNode& node = m_modules[std::string(text_of(section))];
        node.m_name = section;
        node.m_files.push_back(ModuleFile{path, role, ast});

        if (section != ast->m_module_name || ast->m_parameters.empty()) continue;
        if (node.m_parameters.empty()) {
            node.m_parameters = ast->m_parameters;
            continue;
        }
        bool same = node.m_parameters.size() == ast->m_parameters.size();
        for (size_t i = 0; same && i < node.m_parameters.size(); ++i) {
            same = node.m_parameters[i].m_name == ast->m_parameters[i].m_name;
        }
        if (!same) {
            m_diag.error(ast->m_span, "module '" + std::string(text_of(section)) +
                                      "' declares a different template parameter list than its other files");
        }
    }
}

std::filesystem::path ModuleGraphPass1::find_manifest_dir(const std::filesystem::path& start) const {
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
        m_resolution = resolve_packages(roots, [this](const std::filesystem::path& dir) -> const Manifest& { return manifest_for(dir); },
                                        m_resolve_options, m_diag);
    }
    return *m_resolution;
}

PackageLocation ModuleGraphPass1::find_package(std::string_view name, const std::filesystem::path& from) const {
    const std::string package(name);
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
    return locate_package(name, projects, [this](const std::filesystem::path& dir) -> const Manifest& { return manifest_for(dir); });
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
        out << "  packages: " << manifest.packages_dir().lexically_normal().generic_string() << "\n";
        if (!manifest.m_collections.empty()) {
            out << "  collections:\n";
            for (const std::filesystem::path& collection : manifest.m_collections) out << "    " << collection.generic_string() << "\n";
        }
        if (manifest.m_dependencies.empty()) continue;
        out << "  dependencies:\n";
        for (const Dependency& dependency : manifest.m_dependencies) {
            out << "    " << dependency.m_name;
            if (!dependency.m_version.empty()) out << " " << dependency.m_version;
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
            if (!package.m_commit.empty()) out << ", commit " << package.m_commit.substr(0, 12);
            out << ")\n";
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
            const fs::path lib = found.m_root / manifest_for(found.m_root).m_lib;
            base = fs::is_directory(lib, ec) ? lib : found.m_root;
            break;
        }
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
    const std::string key = base.generic_string();
    std::vector<size_t> matched;
    for (size_t i = 0; i < m_files.size(); ++i) {
        if (unit_key(m_files[i].m_path.string()) == key) matched.push_back(i);
    }
    if (!matched.empty()) return matched;
    for (size_t i = 0; i < m_files.size(); ++i) {
        if (m_files[i].m_path.lexically_normal().parent_path().generic_string() == key) matched.push_back(i);
    }
    return matched;
}

bool ModuleGraphPass1::load_from_disk(const std::filesystem::path& base) {
    namespace fs = std::filesystem;
    const std::string key = base.generic_string();
    std::vector<fs::path> found;
    auto scan = [&](const fs::path& dir, bool by_unit) {
        std::error_code ec;
        if (!fs::is_directory(dir.empty() ? fs::path(".") : dir, ec)) return;
        for (const auto& entry : fs::directory_iterator(dir.empty() ? fs::path(".") : dir, ec)) {
            FileRole role;
            if (!entry.is_regular_file(ec) || !role_for_extension(entry.path(), role) || !m_target.file_applies(entry.path())) continue;
            if (by_unit && unit_key(entry.path().string()) != key) continue;
            found.push_back(entry.path());
        }
    };
    scan(base.parent_path(), true);
    if (found.empty()) scan(base, false);
    std::ranges::sort(found);
    for (const fs::path& file : found) add_source_file(file);
    return !found.empty();
}

void ModuleGraphPass1::check_friend_grants(const ImportDeclNode& imp, const std::string& spelled, const std::string& importer,
                                           const std::string& owner, const std::set<std::string>& units) {
    // A unit of another module is befriended only if it grants it: `#grant importer;` (all), `#grant {a, b} to importer;` (some).
    const auto module = m_modules.find(owner);
    if (module == m_modules.end()) return;
    for (const std::string& unit : units) {
        std::vector<const GrantDeclNode*> grants;
        std::string shown;
        for (const ModuleFile& file : module->second.m_files) {
            if (unit_key(file.m_path.string()) != unit) continue;
            collect_grants(file.m_ast->m_declarations, grants);
            if (shown.empty() || file.m_role == FileRole::Interface) shown = file.m_path.filename().string();
        }
        bool whole = false;
        std::set<SymbolID> some;
        for (const GrantDeclNode* grant : grants) {
            const bool covers = std::ranges::any_of(grant->m_modules, [&](SymbolID pattern) { return grant_covers(text_of(pattern), importer); });
            if (!covers) continue;
            if (grant->m_names.empty()) whole = true;
            some.insert(grant->m_names.begin(), grant->m_names.end());
        }
        if (whole) continue;
        if (some.empty()) {
            m_diag.error(imp.m_span, "'" + shown + "' does not grant friend access to module '" + importer + "'; it needs '#grant " + importer +
                                     ";', or use '#import " + spelled + ";' for its public names");
            continue;
        }
        std::string granted;
        for (SymbolID name : some) granted += (granted.empty() ? "" : ", ") + std::string(text_of(name));
        if (!imp.m_selective) {
            m_diag.error(imp.m_span, "'" + shown + "' grants module '" + importer + "' friend access only to {" + granted + "}; write '#friend {" +
                                     granted + "} from " + spelled + ";'");
            continue;
        }
        for (SymbolID name : imp.m_names) {
            if (!some.contains(name)) {
                m_diag.error(imp.m_span, "'" + shown + "' does not grant module '" + importer + "' friend access to '" + std::string(text_of(name)) +
                                         "' (it grants {" + granted + "})");
            }
        }
    }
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
        collect_imports(m_files[i].m_ast->m_declarations, imports);
        for (ImportDeclNode* imp : imports) {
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
            collect_imports(file.m_ast->m_declarations, imports);
            m_diag.set_current_file(file.m_path.string());

            for (ImportDeclNode* imp : imports) {
                if (imp->m_module != node.m_name) continue;
                const std::string spelled(text_of(imp->m_module_path));
                std::string error;
                const std::filesystem::path base = import_base(*imp, file.m_path, error);
                if (base.empty()) {
                    m_diag.error(imp->m_span, "unresolved import '" + spelled + "': " + error);
                    continue;
                }
                const std::vector<size_t> matched = match_files(base);
                if (matched.empty()) {
                    m_diag.error(imp->m_span, "unresolved import '" + spelled + "': no file or folder '" + base.generic_string() +
                                              "' (looked for .fo, .fl and .fex files)");
                    continue;
                }

                // The modules the named files belong to, and which files of each the import covers.
                std::map<std::string, std::set<std::string>> by_module;
                for (size_t index : matched) {
                    for (SymbolID section : m_files[index].m_ast->m_module_sections) {
                        by_module[std::string(text_of(section))].insert(unit_key(m_files[index].m_path.string()));
                    }
                }
                ResolvedImport resolved;
                for (auto& [name, units] : by_module) {
                    if (name == module_name) {
                        // `#friend` of a unit of this module: its names are already visible, only its private ones are opened.
                        if (imp->m_friend) resolved.m_friend_units = std::move(units);
                        continue;
                    }
                    if (imp->m_friend) check_friend_grants(*imp, spelled, module_name, name, units);
                    resolved.m_targets.push_back(ResolvedImportTarget{StringInterner::get().intern(name), std::move(units)});
                    dependencies.insert(name);
                }
                if (resolved.m_targets.empty() && resolved.m_friend_units.empty()) {
                    m_diag.error(imp->m_span, "module '" + module_name + "' imports itself ('" + spelled + "' names only its own files)");
                    continue;
                }
                if (resolved.m_targets.empty()) {
                    if (!imp->m_template_args.empty()) {
                        m_diag.error(imp->m_span, "template arguments need an import of another module, but '" + spelled + "' names only files of '" +
                                                  module_name + "'");
                    }
                    m_resolved[imp] = std::move(resolved);
                    continue;
                }

                // Template arguments belong to one module: names must exist on it, values must be constants.
                if (!imp->m_template_args.empty() && resolved.m_targets.size() != 1) {
                    m_diag.error(imp->m_span, "template arguments need an import that names exactly one module, but '" + spelled +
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
                        m_diag.error(arg.m_span, "module '" + target_name + "' has no template parameter '" +
                                                 std::string(text_of(arg.m_name)) + "'");
                        continue;
                    }
                    if (!given.insert(arg.m_name).second) {
                        m_diag.error(arg.m_span, "template argument '" + std::string(text_of(arg.m_name)) +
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
                const bool exists = std::ranges::any_of(dep.m_instantiations, [&](const ModuleInstantiation& inst) { return inst.m_key == key; });
                if (!exists) dep.m_instantiations.push_back(ModuleInstantiation{key, std::move(overrides)});
            }
        }

        node.m_dependencies.clear();
        for (const std::string& dependency : dependencies) {
            node.m_dependencies.push_back(StringInterner::get().intern(dependency));
        }
    }
    return m_diag.error_count() == errors_before;
}

bool ModuleGraphPass1::expand_macros() {
    if (m_pending_macros.empty()) return true;
    const size_t errors_before = m_diag.error_count();

    // What each file can call: its own macros, the `pub` ones of the other files of its modules, and the `pub` ones of what it imports.
    // A `$( ... )` of a macro may also run the `constx fn` and use the constants of the same files.
    std::map<std::string, std::vector<const ModuleAST*>> const_sources;
    for (const PendingMacroFile& pending : m_pending_macros) {
        const ModuleFile& file = m_files[pending.m_file];
        MacroScope scope;
        auto add = [&](const ModuleAST* ast, bool only_pub, const std::set<SymbolID>* names, const std::map<SymbolID, SymbolID>* aliases = nullptr) {
            for (const MacroDef& def : ast->m_macros) {
                if (only_pub && !def.m_is_pub) continue;
                if (names != nullptr && !names->contains(def.m_name)) continue;
                scope.emplace(def.m_name, &def);
                if (aliases != nullptr) {
                    for (const auto& [alias, original] : *aliases) {
                        if (original == def.m_name) scope.emplace(alias, &def);   // `#import {swap} as {exchange} from ...`
                    }
                }
            }
        };
        add(pending.m_first, false, nullptr);
        std::vector<const ModuleAST*> sources{pending.m_first};
        for (SymbolID section : pending.m_first->m_module_sections) {
            const auto module = m_modules.find(std::string(text_of(section)));
            if (module == m_modules.end()) continue;
            for (const ModuleFile& other : module->second.m_files) {
                if (other.m_ast != pending.m_first) {
                    add(other.m_ast, true, nullptr);
                    sources.push_back(other.m_ast);
                }
            }
        }
        std::vector<ImportDeclNode*> imports;
        collect_imports(pending.m_first->m_declarations, imports);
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
                for (const ModuleFile& other : module->second.m_files) {
                    if (target.m_units.contains(unit_key(other.m_path.string()))) {
                        add(other.m_ast, true, imp->m_selective ? &only : nullptr, &aliases);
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
            case ConstValue::Kind::Int: out.m_kind = MacroValue::Kind::Int; out.m_int = value->m_int; break;
            case ConstValue::Kind::Float: out.m_kind = MacroValue::Kind::Float; out.m_float = value->m_float; break;
            case ConstValue::Kind::Bool: out.m_kind = MacroValue::Kind::Bool; out.m_bool = value->m_bool; break;
        }
        return out;
    };
    MacroExpander expander(m_arena, m_diag, [this](const std::string& path) -> const MacroScope* {
        const auto found = m_macro_scopes.find(path);
        return found == m_macro_scopes.end() ? nullptr : &found->second;
    }, evaluate);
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
        assign_source_file(final_ast, file.m_path.string());

        // The imports of the new tree are the same, in the same order: they keep what `resolve_imports` found.
        std::vector<ImportDeclNode*> before;
        std::vector<ImportDeclNode*> after;
        collect_imports(pending.m_first->m_declarations, before);
        collect_imports(final_ast->m_declarations, after);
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
                    m_graph.m_diag.error(SourceSpan{}, "circular module dependency: " + cycle);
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
