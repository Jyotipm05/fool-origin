//
// Created by jmbab on 05-11-2026.
//

/**
 * @file main.cpp
 * @brief foolc driver entry: file mode, project mode and build mode. The pieces live in src/Driver: the command line
 *        (fool.driver.options), checking a module or a file (fool.driver.check), building with clang (fool.driver.build) and
 *        the expect-error test mode (fool.driver.expect).
 *
 * Exit codes: 0 = success, 1 = diagnostics with errors (or failed expectations), 2 = usage error.
 */

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

import fool.common;
import fool.ast;
import fool.diagnostics;
import fool.sema;
import fool.modgraph;
import fool.mir;
import fool.bmi;
import fool.manifest;
import fool.resolve;
import fool.platform;
import fool.driver.options;
import fool.driver.check;
import fool.driver.build;
import fool.driver.expect;

namespace {

namespace fs = std::filesystem;
using namespace fool::driver;

bool read_file(const fs::path& path, std::string& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::stringstream buffer;
    buffer << in.rdbuf();
    out = buffer.str();
    return true;
}

// ---------------------------------------------------------------------------------------------
// File mode
// ---------------------------------------------------------------------------------------------

/// The target a file is checked for: --target, else the host, else (a platform file the host never builds, `fs@posix.fl` on
/// Windows) the first common target the file belongs to.
fool::TargetConfig file_target(const Options& options, const fs::path& path) {
    if (options.m_target_given || options.m_target.file_applies(path)) return options.m_target;
    for (const std::string_view candidate : {"linux-x86_64", "darwin-aarch64", "windows-x86_64", "wasi-wasm32", "freebsd-x86_64", "linux-aarch64"}) {
        fool::TargetConfig target;
        if (parse_target(candidate, target) && target.file_applies(path)) return target;
    }
    return options.m_target;
}

int run_file_mode(const Options& options) {
    int failures = 0;
    size_t checked = 0;
    for (const fs::path& path : options.m_files) {
        std::string source;
        if (!read_file(path, source)) {
            std::cerr << "foolc: cannot open '" << path.string() << "'\n";
            ++failures;
            continue;
        }
        ++checked;
        std::vector<Expectation> expectations = parse_expectations(source);
        fool::DiagnosticEngine diag;
        diag.set_echo(expectations.empty());
        if (const fool::TargetConfig target = file_target(options, path); target.m_os != options.m_target.m_os || target.m_arch != options.m_target.m_arch) {
            Options for_file = options;   // the imports are resolved for the file's target too
            for_file.m_target = target;
            check_single_file(path, source, target, diag, for_file);
        } else {
            check_single_file(path, source, options.m_target, diag, options);
        }

        if (expectations.empty()) {
            if (diag.has_errors() || (options.m_werror && diag.warning_count() > 0)) ++failures;
        } else if (!verify_expectations(path, expectations, diag)) {
            ++failures;
        }
    }
    if (!options.m_quiet) {
        std::cout << "foolc: checked " << checked << " file(s) for " << options.m_target.to_string() << ", "
                  << failures << " failed\n";
    }
    print_cache_stats(options);
    return failures == 0 ? 0 : 1;
}

// ---------------------------------------------------------------------------------------------
// Project mode
// ---------------------------------------------------------------------------------------------

/// The module a part belongs to (`net:http[parse]` -> `net:http`); any other module is its own.
std::string_view module_owner(fool::SymbolID module) {
    const std::string_view text = fool::StringInterner::get().resolve(module);
    return text.substr(0, text.find('['));
}

/// `engine<FAST=1>@linux-x86_64` -> `<FAST=1>`: the arguments of an instantiation key, for messages.
std::string_view instantiation_arguments(std::string_view key) {
    const size_t open = key.find('<');
    const size_t at = key.rfind('@');
    return open == std::string_view::npos ? key : key.substr(open, (at == std::string_view::npos || at < open ? key.size() : at) - open);
}

int run_project_mode(const Options& options) {
    fool::Arena arena;
    fool::DiagnosticEngine diag;
    fool::ModuleGraphPass1 graph(arena, diag, options.m_target);
    for (const fs::path& root : options.m_roots) graph.add_search_path(root);
    graph.set_cache(options.m_cache.get());
    graph.set_std_root(options.m_std_root);
    graph.set_prelude(options.m_prelude);
    graph.set_resolve_options(options.m_resolve);

    graph.index_search_paths();
    if (options.m_show_packages) std::cout << graph.describe_projects();
    bool graph_ok = !diag.has_errors();
    graph_ok = graph.resolve_imports() && graph_ok;
    graph_ok = graph.expand_macros() && graph_ok;
    if (options.m_expand) std::cout << graph.expanded_sources();
    graph_ok = graph.sort_topological() && graph_ok;
    if (options.m_verbose) print_skipped_files(graph, options.m_target);
    if (!graph_ok) {
        std::cerr << "foolc: module graph has errors; skipping semantic checks\n";
        return 1;
    }

    if (options.m_graph) {
        std::cout << "module compilation order (" << options.m_target.to_string() << "):\n";
        for (fool::SymbolID id : graph.get_compilation_order()) {
            const fool::ModuleNode* node = graph.get_module(id);
            std::cout << "  " << fool::StringInterner::get().resolve(id) << "  [" << node->m_files.size() << " file(s)";
            if (!node->m_dependencies.empty()) {
                std::cout << "; imports";
                for (fool::SymbolID dep : node->m_dependencies) std::cout << " " << fool::StringInterner::get().resolve(dep);
            }
            std::cout << "]\n";
        }
    }

    std::vector<std::unique_ptr<CheckedModule>> owned;
    std::unordered_map<fool::SymbolID, const CheckedModule*> built;
    // A part checked with a set of its module's template arguments, by (part, instantiation key).
    std::map<std::pair<fool::SymbolID, std::string>, const CheckedModule*> part_instances;
    // Every instantiation of a module, by (module, instantiation key): an importer sees the one its import asked for.
    std::map<std::pair<fool::SymbolID, std::string>, const CheckedModule*> instances;
    const auto owner_of = module_owner;
    size_t instantiations = 0;
    for (fool::SymbolID id : graph.get_compilation_order()) {
        const fool::ModuleNode* node = graph.get_module(id);
        std::unordered_map<fool::SymbolID, const CheckedModule*> seen = built;
        for (fool::SymbolID dependency : node->m_dependencies) {
            for (const fool::ModuleInstantiation& inst : graph.get_module(dependency)->m_instantiations) {
                const bool asked = std::ranges::any_of(inst.m_requested_by, [&](const auto& request) { return request.first == id; });
                if (const auto found = instances.find({dependency, inst.m_key}); asked && found != instances.end()) seen[dependency] = found->second;
            }
        }
        owned.push_back(check_module_group(graph, *node, {}, options.m_target, diag, options, seen));
        built[id] = owned.back().get();

        // Each distinct set of import template arguments is checked as its own instantiation, so
        // @if branches that only become active for that configuration are verified too. The module and its parts share the
        // sets: in one instantiation the module (or a part) sees its parts checked with the same arguments.
        for (const fool::ModuleInstantiation& inst : node->m_instantiations) {
            ++instantiations;
            size_t before = diag.error_count();
            std::unordered_map<fool::SymbolID, const CheckedModule*> scoped = built;
            for (fool::SymbolID dependency : node->m_dependencies) {
                if (owner_of(dependency) != owner_of(id)) continue;
                if (const auto found = part_instances.find({dependency, inst.m_key}); found != part_instances.end()) scoped[dependency] = found->second;
            }
            owned.push_back(check_module_group(graph, *node, inst.m_overrides, options.m_target, diag, options, scoped));
            instances[{id, inst.m_key}] = owned.back().get();
            if (owner_of(id) != fool::StringInterner::get().resolve(id)) part_instances[{id, inst.m_key}] = owned.back().get();
            if (diag.error_count() != before) {
                std::cerr << "note: errors above occurred in instantiation '" << inst.m_key << "'";
                if (owner_of(id) != fool::StringInterner::get().resolve(id)) std::cerr << " (in its part '" << fool::StringInterner::get().resolve(id) << "')";
                std::cerr << "\n";
            }
        }
    }

    check_prefix_uniqueness(graph, built, diag);
    if (!options.m_quiet) {
        std::cout << "foolc: checked " << graph.modules().size() << " module(s) from " << graph.indexed_file_count()
                  << " file(s) for " << options.m_target.to_string() << " (" << instantiations
                  << " instantiation(s)), " << diag.error_count() << " error(s), " << diag.warning_count()
                  << " warning(s)\n";
    }
    print_cache_stats(options);
    return (diag.has_errors() || (options.m_werror && diag.warning_count() > 0)) ? 1 : 0;
}

/// `--build entry.fl`: loads the entry's module with everything it imports (through `#import` and the `-I` roots), checks each
/// module in dependency order, emits one IR file per module and links them. Only the entry file is read unless it imports.
/// `-D NAME=value` for the program's entry: sets one of its `#params` (into `arguments`) or replaces the text of one of its
/// `#str` constants. Package options (`-D pkg/NAME=value`) are applied with the packages' manifests. False after an error.
bool apply_entry_defines(const Options& options, const fool::ModuleNode& entry, fool::ConstTable& arguments) {
    auto& interner = fool::StringInterner::get();
    bool ok = true;
    for (const auto& [name, value] : options.m_defines) {
        if (name.find('/') != std::string::npos) continue;
        const fool::SymbolID id = interner.intern(name);
        if (options.m_option_defines.contains(name)) {   // the project's option; the entry may not have a parameter of that name too
            if (std::ranges::any_of(entry.m_parameters, [&](const fool::ModuleParam& p) { return p.m_name == id; })) {
                std::cerr << "foolc: -D " << name << ": both an option of the project and a '#params' of the entry file; rename one\n";
                ok = false;
            }
            continue;
        }
        if (std::ranges::any_of(entry.m_parameters, [&](const fool::ModuleParam& p) { return p.m_name == id; })) {
            int64_t number = 0;
            const char* end = value.data() + value.size();
            if (value == "true" || value == "false") {
                number = value == "true" ? 1 : 0;
            } else if (const auto [at, error] = std::from_chars(value.data(), end, number); error != std::errc{} || at != end) {
                std::cerr << "foolc: -D " << name << "=" << value << ": '#params " << name << "' takes a number (or true / false); "
                          << "text goes in a '#str' parameter\n";
                ok = false;
                continue;
            }
            arguments[id] = fool::ConstValue::from_int(number);
            continue;
        }
        fool::VarDeclNode* str = nullptr;
        for (const fool::ModuleFile& file : entry.m_files) {
            if (file.m_ast == nullptr) continue;
            for (fool::DeclNode* decl : file.m_ast->m_declarations) {
                auto* var = fool::fast_cast<fool::VarDeclNode*>(decl);
                if (var != nullptr && var->m_str_param && var->m_name == id) str = var;
            }
        }
        if (str == nullptr) {
            std::string known;
            for (const fool::ModuleParam& p : entry.m_parameters) known += (known.empty() ? "" : ", ") + std::string(interner.resolve(p.m_name));
            for (const fool::ModuleFile& file : entry.m_files) {
                if (file.m_ast == nullptr) continue;
                for (const fool::DeclNode* decl : file.m_ast->m_declarations) {
                    const auto* var = fool::fast_cast<const fool::VarDeclNode*>(decl);
                    if (var != nullptr && var->m_str_param) known += (known.empty() ? "" : ", ") + std::string(interner.resolve(var->m_name));
                }
            }
            std::cerr << "foolc: -D " << name << ": the entry file has no '#params' or '#str' named '" << name << "' ("
                      << (known.empty() ? std::string("it declares none") : "its parameters: " + known) << ")\n";
            ok = false;
            continue;
        }
        // the value as a Fool string literal: quotes, backslashes and control characters escaped
        std::string literal = "\"";
        for (const char c : value) {
            if (c == '"' || c == '\\') literal += '\\';
            if (c == '\n') literal += "\\n";
            else if (c == '\t') literal += "\\t";
            else if (c == '\r') literal += "\\r";
            else literal += c;
        }
        literal += '"';
        const fool::SourceSpan span = str->m_initializer->m_span;
        auto* replaced = static_cast<fool::StringLiteralExpr*>(str->m_initializer);
        replaced->m_value = interner.resolve(interner.intern(literal));
        replaced->m_span = span;
    }
    return ok;
}

int run_build_mode(Options& options) {
    const fs::path entry = options.m_files.front();
    fool::Arena arena;
    fool::DiagnosticEngine diag;
    fool::ModuleGraphPass1 graph(arena, diag, options.m_target);
    for (const fs::path& root : options.m_roots) graph.add_search_path(root);
    graph.set_cache(options.m_cache.get());
    graph.set_std_root(options.m_std_root);
    graph.set_prelude(options.m_prelude);
    graph.set_resolve_options(options.m_resolve);

    // The build steps of the entry's project and of its declared dependencies run first: a step may make sources the graph loads.
    // The entry's project is resolved with the search roots' projects (without being indexed), so its packages are the versions
    // its fool.toml and fool.lock ask for, both for the steps and for the `@pack:` imports compiled after them.
    {
        std::error_code ignored;
        graph.add_project(graph.project_dir_of(fs::absolute(entry, ignored).parent_path()));
    }
    fool::LinkConfig link;
    if (!options.m_no_steps && !run_project_build_steps(graph, options, entry, diag, link)) return 1;

    graph.index_search_paths();
    if (options.m_show_packages) std::cout << graph.describe_projects();
    // The entry is one privacy unit with the files that share its stem (`app.fo` declares what `app.fl` defines).
    for (const char* extension : {".fo", ".fl"}) {
        fs::path partner = entry;
        partner.replace_extension(extension);
        std::error_code ignored;
        if (fs::exists(partner, ignored)) graph.add_source_file(partner);
    }
    bool graph_ok = !diag.has_errors();
    {
        const fool::driver::PhaseTimer phase("load + parse");
        graph.add_source_file(entry);
        graph_ok = !diag.has_errors();
        graph_ok = graph.resolve_imports() && graph_ok;
    }
    {
        const fool::driver::PhaseTimer phase("macros + order");
        graph_ok = graph.expand_macros() && graph_ok;
        if (options.m_expand) std::cout << graph.expanded_sources();
        graph_ok = graph.sort_topological() && graph_ok;
    }
    if (options.m_verbose) print_skipped_files(graph, options.m_target);
    if (!graph_ok) {
        std::cerr << "foolc: module graph has errors; skipping semantic checks\n";
        return 1;
    }

    // The entry's module, and the modules it needs.
    const fool::ModuleNode* entry_module = nullptr;
    for (fool::SymbolID id : graph.get_compilation_order()) {
        const fool::ModuleNode* node = graph.get_module(id);
        for (const fool::ModuleFile& file : node->m_files) {
            std::error_code ignored;
            if (fs::equivalent(file.m_path, entry, ignored)) entry_module = node;
        }
    }
    if (entry_module == nullptr) {
        std::cerr << "foolc: '" << entry.string() << "' declares no module\n";
        return 1;
    }
    fool::ConstTable entry_arguments;   // -D NAME=value
    if (!apply_entry_defines(options, *entry_module, entry_arguments)) return 1;
    std::set<fool::SymbolID> needed{entry_module->m_name};
    std::vector<fool::SymbolID> pending{entry_module->m_name};
    while (!pending.empty()) {
        const fool::ModuleNode* node = graph.get_module(pending.back());
        pending.pop_back();
        for (fool::SymbolID dependency : node->m_dependencies) {
            if (needed.insert(dependency).second) pending.push_back(dependency);
        }
    }

    // A program holds one copy of each module (its symbols are `<module>.<function>`), built with the template arguments the
    // program's imports give it; its parts get the same ones. Imports that ask for different arguments cannot both be met.
    std::map<std::string, const fool::ModuleInstantiation*> chosen;   // module -> the arguments it is built with
    for (fool::SymbolID id : graph.get_compilation_order()) {
        if (!needed.contains(id) || module_owner(id) != fool::StringInterner::get().resolve(id)) continue;
        const fool::ModuleInstantiation* pick = nullptr;
        for (const fool::ModuleInstantiation& inst : graph.get_module(id)->m_instantiations) {
            const auto from_program = std::ranges::find_if(inst.m_requested_by, [&](const auto& request) { return needed.contains(request.first); });
            if (from_program == inst.m_requested_by.end()) continue;   // asked for only by modules this program does not use
            if (pick == nullptr) {
                pick = &inst;
                continue;
            }
            const auto first = std::ranges::find_if(pick->m_requested_by, [&](const auto& request) { return needed.contains(request.first); });
            diag.set_current_file(entry.string());
            diag.error(fool::SourceSpan{}, "L0099", "module '" + std::string(fool::StringInterner::get().resolve(id)) +
                                           "' is imported with different template arguments in one program: " +
                                           std::string(instantiation_arguments(pick->m_key)) + " (" + first->second + ") and " +
                                           std::string(instantiation_arguments(inst.m_key)) + " (" + from_program->second +
                                           "); a build compiles one copy of each module, so its imports must agree");
        }
        if (pick != nullptr) chosen[std::string(fool::StringInterner::get().resolve(id))] = pick;
    }
    if (diag.has_errors()) return 1;

    std::vector<ModuleIR> modules;
    options.m_ir_sink = &modules;
    std::vector<std::unique_ptr<CheckedModule>> owned;
    std::unordered_map<fool::SymbolID, const CheckedModule*> built;
    for (fool::SymbolID id : graph.get_compilation_order()) {
        if (!needed.contains(id)) continue;
        const auto picked = chosen.find(std::string(module_owner(id)));
        const fool::ConstTable no_arguments;
        const fool::ConstTable* arguments = picked != chosen.end() ? &picked->second->m_overrides : &no_arguments;
        fool::ConstTable with_defines;
        if (!entry_arguments.empty() && module_owner(id) == module_owner(entry_module->m_name)) {   // the entry module and its parts
            with_defines = *arguments;
            for (const auto& [name, value] : entry_arguments) with_defines[name] = value;
            arguments = &with_defines;
        }
        owned.push_back(check_module_group(graph, *graph.get_module(id), *arguments, options.m_target, diag, options, built));
        built[id] = owned.back().get();
    }
    if (diag.has_errors() || (options.m_werror && diag.warning_count() > 0)) return 1;
    return build_program(options, entry, modules, link, diag) && !diag.has_errors() ? 0 : 1;
}

/// `--build` of a file inside a project: picks the profile (`--profile`, else `release` with --release, else `debug`), applies what
/// no flag set, and points the build at `<project>/.fool_build/<target>/<profile>/`. False (after saying why) for an unknown profile.
bool apply_profile(Options& options, const fs::path& entry) {
    std::error_code ec;
    fs::path dir = fs::absolute(entry, ec).parent_path();
    while (!dir.empty() && !fs::is_regular_file(dir / "fool.toml", ec)) {
        if (dir.parent_path() == dir) dir.clear();
        else dir = dir.parent_path();
    }
    const std::string name = !options.m_profile.empty() ? options.m_profile : options.m_release ? "release" : "debug";
    // `-D package/name=value`: an option of a package (checked by the resolver against its fool.toml)
    const auto package_define = [&](const std::string& key, const std::string& value) {
        fool::OptionOverride over;
        const size_t slash = key.find('/');
        over.m_package = key.substr(0, slash);
        over.m_name = key.substr(slash + 1);
        over.m_text = value;
        over.m_from_text = true;
        over.m_source = "-D " + key + "=" + value;
        return over;
    };
    if (dir.empty()) {
        for (const auto& [key, value] : options.m_defines) {
            if (key.find('/') != std::string::npos) options.m_resolve.m_option_overrides.push_back(package_define(key, value));
        }
        if (!options.m_profile.empty()) {
            std::cerr << "foolc: --profile needs a project (a fool.toml beside the program or above it)\n";
            return false;
        }
        return true;
    }
    fool::DiagnosticEngine quiet;   // the build loads the manifest again and reports its problems there
    const fool::Manifest manifest = fool::load_manifest(dir, quiet);
    const std::optional<fool::Profile> profile = manifest.profile(name);
    if (!profile) {
        std::string known = "debug, release";
        for (const fool::Profile& declared : manifest.m_profiles) {
            if (declared.m_name != "debug" && declared.m_name != "release") known += ", " + declared.m_name;
        }
        std::cerr << "foolc: the project has no profile '" << name << "' (its profiles: " << known << ")\n";
        return false;
    }
    if (!options.m_release_given && profile->m_release) options.m_release = *profile->m_release;
    if (!options.m_lto && profile->m_lto.value_or(false)) options.m_release = options.m_lto = true;
    if (options.m_debug_info < 0 && profile->m_debug_info) options.m_debug_info = *profile->m_debug_info ? 1 : 0;
    if (!options.m_target_given && !profile->m_target.empty()) {
        if (!parse_target(profile->m_target, options.m_target)) {
            std::cerr << "foolc: the profile '" << name << "' has an invalid target '" << profile->m_target << "' (expected <os>-<arch>, e.g. linux-x86_64)\n";
            return false;
        }
        options.m_target_given = true;
    }
    options.m_resolve.m_features = profile->m_features;   // features are chosen by projects and profiles, never on the command line
    options.m_resolve.m_features_source = "the profile '" + name + "'";
    for (const auto& [key, value] : profile->m_options) {   // the profile's options, then -D (the strongest)
        fool::OptionOverride over;
        const size_t slash = key.find('/');
        if (slash != std::string::npos) over.m_package = key.substr(0, slash);
        over.m_name = slash == std::string::npos ? key : key.substr(slash + 1);
        over.m_value = value;
        over.m_source = "profile '" + name + "'";
        options.m_resolve.m_option_overrides.push_back(std::move(over));
    }
    for (const auto& [key, value] : options.m_defines) {
        if (key.find('/') != std::string::npos) {
            options.m_resolve.m_option_overrides.push_back(package_define(key, value));
        } else if (manifest.find_option(key) != nullptr) {   // a bare name: the project's option, else the entry's parameter
            fool::OptionOverride over = package_define("/" + key, value);
            over.m_package.clear();
            options.m_resolve.m_option_overrides.push_back(std::move(over));
            options.m_option_defines.insert(key);
        }
    }
    options.m_profile = name;
    options.m_build_dir = dir / ".fool_build" / (options.m_target.m_os + "-" + options.m_target.m_arch) / name;
    if (options.m_output.empty()) {
        options.m_output = fool::program_path(manifest, dir, options.m_target.m_os + "-" + options.m_target.m_arch, name,
                                              entry.stem().string()).string();
    }
    fs::create_directories(fs::path(options.m_output).parent_path(), ec);
    return true;
}

/// Checks or builds what the options name: one of the three modes (--build, --project, files).
int run_checks(Options& options) {
    if (!options.m_build && !options.m_defines.empty()) {
        std::cerr << "foolc: -D is for --build (it sets the program entry's '#params' / '#str')\n";
        return 2;
    }
    if (options.m_build) {
        if (options.m_project || options.m_files.size() != 1) {
            std::cerr << "foolc: --build takes exactly one source file, the program's entry: foolc --build main.fl [-I root] -o prog\n";
            return 2;
        }
        // `foolc --build <project folder>`: the program's entry is `main.fo` in its src folder (`[package] main_file`).
        if (std::error_code ec; fs::is_directory(options.m_files.front(), ec)) {
            const fs::path project = options.m_files.front();
            fool::DiagnosticEngine manifest_diag;
            const fool::Manifest manifest = fool::load_manifest(project, manifest_diag);
            if (manifest_diag.has_errors()) return 1;
            const fs::path src = fs::is_directory(project / manifest.m_src, ec) ? project / manifest.m_src : project;
            fs::path entry = src / manifest.m_main_file;
            if (!fs::is_regular_file(entry, ec)) {
                // the profile decides the target and the features before apply_profile (which needs the entry) has run
                const std::optional<fool::Profile> profile = manifest.profile(
                    !options.m_profile.empty() ? options.m_profile : options.m_release ? "release" : "debug");
                std::string target_os = options.m_target.m_os;
                if (!options.m_target_given && profile && !profile->m_target.empty()) {
                    target_os = profile->m_target.substr(0, profile->m_target.find('-'));
                }
                if (const auto generated = !options.m_no_steps
                                               ? fool::generated_entry_path(manifest, project, target_os,
                                                                            profile ? profile->m_features : std::vector<std::string>{})
                                               : std::nullopt) {
                    entry = *generated;
                } else {
                    std::cerr << "foolc: the project '" << project.generic_string() << "' has no entry file '" << entry.generic_string()
                              << "' (set [package] main_file in fool.toml, or name the file: foolc --build file.fo)\n";
                    return 2;
                }
            }
            options.m_files.front() = entry.string();
        }
        if (!apply_profile(options, options.m_files.front())) return 2;
        return run_build_mode(options);
    }
    if (options.m_files.empty()) options.m_project = true; // default: check the whole workspace
    if (options.m_project) {
        if (options.m_roots.empty()) {
            options.m_roots.emplace_back("stdlib");
            options.m_roots.emplace_back("examples");
        }
        return run_project_mode(options);
    }
    return run_file_mode(options);
}

int run_compiler(const int argc, char** argv) {
    Options options;
    if (const std::optional<int> stop = parse_options(argc, argv, options)) return *stop;

    if (options.m_mir_selftest) {
        const std::vector<std::string> failures = fool::mir::selftest();
        for (const std::string& failure : failures) std::cerr << "mir selftest: " << failure << "\n";
        std::cout << (failures.empty() ? "mir selftest: ok\n" : "mir selftest: FAILED\n");
        return failures.empty() ? 0 : 1;
    }
    if (options.m_toml_selftest) return fool::run_manifest_selftest(std::cout) ? 0 : 1;
    if (options.m_bmi_selftest) return fool::run_bmi_selftest(std::cout, options.m_files) ? 0 : 1;

    if (options.m_use_cache || options.m_bmi_roundtrip) {
        fs::path dir;
        if (options.m_use_cache) dir = options.m_cache_dir.empty() ? fool::BMICacheManager::default_directory() : options.m_cache_dir;
        options.m_cache = std::make_shared<fool::BMICacheManager>(dir, options.m_bmi_roundtrip);
    }

    // Without --target, checking and building both mean the machine foolc runs on, so a check that passes on Windows is not a
    // check for Linux that then fails to build.
    if (!options.m_target_given) options.m_target = host_target();
    if (!options.m_fix) return run_checks(options);
    // `--fix`: the run's fixes are collected as they are reported and applied, and the files checked again, which may show more
    // (a misspelled name is found once the parse errors before it are gone): a few rounds, until a check has nothing to fix
    constexpr int MAX_ROUNDS = 8;
    for (int round = 1;; ++round) {
        std::vector<fool::Fix> fixes;
        fool::g_fix_sink = &fixes;
        const int status = run_checks(options);
        fool::g_fix_sink = nullptr;
        if (fixes.empty()) {
            if (round == 1) std::cout << "foolc: nothing to fix\n";
            return status;
        }
        const size_t applied = fool::driver::apply_fixes(fixes, options.m_dry_run, std::cout);
        if (options.m_dry_run || applied == 0) return status;
        if (round == MAX_ROUNDS) {
            std::cout << "foolc: stopped after " << MAX_ROUNDS << " rounds of fixes; run it again to go on\n";
            return status;
        }
        std::cout << "foolc: checking again\n";
    }
}

struct CommandLine {
    int m_argc;
    char** m_argv;
};

int run_compiler_on_thread(void* context) {
    const auto* command = static_cast<const CommandLine*>(context);
    const int status = run_compiler(command->m_argc, command->m_argv);
    fool::driver::print_phase_times();
    return status;
}

} // namespace

/// Every pass recurses over the tree, so the compiler runs on a thread whose stack is large enough for the deepest program the
/// parser accepts (Parser::MAX_NESTING), not on the main thread (1 MiB on Windows, `ulimit -s` elsewhere).
int main(const int argc, char** argv) {
    CommandLine command{argc, argv};
    return fool::platform::run_with_stack(fool::platform::COMPILER_STACK_BYTES, run_compiler_on_thread, &command);
}
