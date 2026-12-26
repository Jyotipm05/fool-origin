//
// Split out of main.cpp.
//

/**
 * @file Build.cpp
 * @brief Build steps, the reachability check from `main`, running clang (per module in parallel, or once for a release build),
 *        the object cache and the link.
 */

module;

#include <algorithm>
#include <functional>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

module fool.driver.build;

import fool.common;
import fool.diagnostics;
import fool.sema;
import fool.modgraph;
import fool.llvm;
import fool.bmi;
import fool.manifest;
import fool.resolve;
import fool.buildscript;
import fool.platform;
import fool.driver.options;

namespace fool::driver {

namespace {

namespace fs = std::filesystem;

/// The program's functions that `main` can reach and the backend did not emit, and the callees nobody defines: what stops a build.
/// Functions that nothing reaches are fine to leave out.
std::vector<std::string> unreachable_problems(const std::vector<ModuleIR>& modules, const std::string& main_symbol) {
    std::map<std::string, const std::vector<std::string>*> calls;
    std::map<std::string, const fool::llvm::SkippedFunction*> skipped;
    for (const ModuleIR& module : modules) {
        for (const fool::llvm::EmittedFunction& fn : module.m_result.m_functions) calls[fn.m_symbol] = &fn.m_calls;
        for (const fool::llvm::SkippedFunction& fn : module.m_result.m_skipped) skipped[fn.m_symbol] = &fn;
    }
    std::set<std::string> seen{main_symbol};
    std::vector<std::string> pending{main_symbol};
    std::vector<std::string> not_emitted;
    std::vector<std::string> undefined;
    // Each module's run-time global initializers run before `main`: they and what they call must be emitted too.
    for (const ModuleIR& module : modules) {
        const std::string& init = module.m_result.m_init_symbol;
        if (init.empty() || !seen.insert(init).second) continue;
        if (const auto it = skipped.find(init); it != skipped.end()) not_emitted.push_back("\n  " + init + ": " + it->second->m_reason);
        else pending.push_back(init);
    }
    while (!pending.empty()) {
        const std::string symbol = pending.back();
        pending.pop_back();
        const auto defined = calls.find(symbol);
        if (defined == calls.end()) continue;
        for (const std::string& callee : *defined->second) {
            if (!seen.insert(callee).second) continue;
            if (calls.contains(callee)) {
                pending.push_back(callee);
            } else if (const auto it = skipped.find(callee); it != skipped.end()) {
                not_emitted.push_back("\n  " + callee + ": " + it->second->m_reason);
            } else {
                undefined.push_back("'" + callee + "' is called but no module of the program defines it");
            }
        }
    }
    std::ranges::sort(not_emitted);
    std::ranges::sort(undefined);
    std::vector<std::string> problems;
    if (!not_emitted.empty()) {
        std::string list;
        for (const std::string& entry : not_emitted) list += entry;
        problems.push_back(std::to_string(not_emitted.size()) + " function(s) that 'main' reaches cannot be compiled to LLVM yet:" + list);
    }
    for (std::string& problem : undefined) problems.push_back(std::move(problem));
    return problems;
}

/// The clang that links a build: `--clang`, else `$FOOL_CLANG`, else `clang` on the PATH.
std::string resolve_clang(const Options& options) {
    std::string clang = !options.m_clang.empty() ? options.m_clang : std::string();
    if (clang.empty()) {
        // std::getenv is flagged as unsafe by the MSVC runtime (-Wdeprecated-declarations); _dupenv_s is its replacement.
#ifdef _MSC_VER
        char* env = nullptr;
        size_t env_size = 0;
        if (_dupenv_s(&env, &env_size, "FOOL_CLANG") == 0 && env != nullptr && *env != '\0') clang = env;
        std::free(env);
#else
        if (const char* env = std::getenv("FOOL_CLANG"); env != nullptr && *env != '\0') clang = env;
#endif
        if (clang.empty()) clang = "clang";
    }
    return clang;
}

/// Runs a command (the first argument is the program) and returns its exit status, or nullopt with `error` set when it could not be
/// started or an argument cannot be passed.
std::optional<int> run_command(const std::vector<std::string>& arguments, std::string& error, const fs::path& cwd = {}) {
    // Started directly, without a shell (cmd.exe would expand `%VAR%` in a path and cannot quote one that ends in '\').
    // CLANG_SPAWN_CC1=0: the clang driver compiles in its own process instead of starting a second one per input file
    // (some builds of clang, such as the Windows one, start one by default).
    const fool::platform::ProcessResult run = fool::platform::run_process(arguments, cwd, {{"CLANG_SPAWN_CC1", "0"}}, {}, {});
    if (!run.m_started) {
        error = run.m_error;
        return std::nullopt;
    }
    return run.m_status;
}

/// Whether lld, which ThinLTO links with, is beside `clang` or on the PATH.
bool has_lld(const std::string& clang) {
#ifdef _WIN32
    const char* const names[] = {"lld-link.exe", "ld.lld.exe"};
    const char separator = ';';
#else
    const char* const names[] = {"ld.lld", "lld"};
    const char separator = ':';
#endif
    std::vector<fs::path> folders;
    if (const fs::path given(clang); given.has_parent_path()) folders.push_back(given.parent_path());
    std::string path;
#ifdef _MSC_VER
    char* env = nullptr;
    size_t env_size = 0;
    if (_dupenv_s(&env, &env_size, "PATH") == 0 && env != nullptr) path = env;
    std::free(env);
#else
    if (const char* env = std::getenv("PATH"); env != nullptr) path = env;
#endif
    for (size_t start = 0; start <= path.size();) {
        const size_t end = std::min(path.find(separator, start), path.size());
        if (end > start) folders.emplace_back(path.substr(start, end - start));
        start = end + 1;
    }
    std::error_code ignored;
    for (const fs::path& folder : folders) {
        for (const char* name : names) {
            if (fs::exists(folder / name, ignored)) return true;
        }
    }
    return false;
}

/// 64-bit FNV-1a, for the names of cached objects.
std::uint64_t fnv1a(std::string_view text, std::uint64_t hash = 14695981039346656037ull) {
    for (const char c : text) hash = (hash ^ static_cast<unsigned char>(c)) * 1099511628211ull;
    return hash;
}

/// Every module's IR becomes an object file with `clang <flags> -c`, the modules at the same time (at most `jobs` of them); the
/// objects are linked afterwards. With the disk cache on (`--cache`), an object is kept under the hash of its IR and the flags, in a
/// folder of its mode (obj/debug, obj/release, obj/lto), so a module whose IR did not change is not compiled again. Returns the
/// objects, or an empty list after reporting the failure.
std::vector<fs::path> compile_modules(const Options& options, const std::string& clang, const std::vector<std::string>& flags,
                                      std::string_view mode, const std::vector<ModuleIR>& modules, const std::vector<fs::path>& ll_paths,
                                      std::vector<fs::path>& temporary, fool::DiagnosticEngine& diag) {
    std::string flag_text;
    for (const std::string& flag : flags) flag_text += flag + " ";
    fs::path object_dir;
    if (options.m_cache->uses_disk()) {
        object_dir = options.m_cache->directory() / "obj" / mode;
        std::error_code ignored;
        fs::create_directories(object_dir, ignored);
        if (ignored) object_dir.clear();
    }
    std::vector<fs::path> objects(modules.size());
    std::vector<bool> cached(modules.size(), false);
    for (size_t i = 0; i < modules.size(); ++i) {
        if (!object_dir.empty()) {
            const std::uint64_t key = fnv1a(modules[i].m_result.m_ir, fnv1a(flag_text, fnv1a(clang)));
            objects[i] = object_dir / std::format("{:016x}.o", key);
            std::error_code ignored;
            if (fs::exists(objects[i], ignored)) {
                cached[i] = true;
                continue;
            }
        } else {
            objects[i] = fs::path(ll_paths[i]).concat(".o");
            temporary.push_back(objects[i]);
        }
    }
    // The modules to compile go into one chunk per job, balanced by the size of their IR (largest first, each into the
    // lightest chunk), and each chunk is one clang run over all of its files: starting clang and setting it up costs about as
    // much as compiling a small module, and a program has many small modules.
    const unsigned jobs = options.m_jobs != 0 ? options.m_jobs : std::max(1u, std::thread::hardware_concurrency());
    std::vector<size_t> pending;
    for (size_t i = 0; i < modules.size(); ++i) {
        if (!cached[i]) pending.push_back(i);
    }
    std::ranges::stable_sort(pending, std::ranges::greater{}, [&](size_t i) { return modules[i].m_result.m_ir.size(); });
    std::vector<std::vector<size_t>> chunks(std::min<size_t>(jobs, pending.size()));
    std::vector<size_t> load(chunks.size(), 0);
    for (const size_t i : pending) {
        const size_t lightest = static_cast<size_t>(std::ranges::min_element(load) - load.begin());
        chunks[lightest].push_back(i);
        load[lightest] += modules[i].m_result.m_ir.size() + 4096;   // a small module still costs its own setup
    }
    std::string program = clang;
    if (fs::path(clang).has_parent_path()) program = fs::absolute(clang).string();   // the runs start in their own folders
    std::atomic<size_t> next{0};
    std::atomic<bool> failed{false};
    std::mutex report_mutex;
    std::string failure;
    auto worker = [&] {
        for (size_t c = next++; c < chunks.size() && !failed; c = next++) {
            // clang writes `<input stem>.o` for each input into the folder it runs in: a fresh folder per chunk, and every object
            // is then renamed into place, so a build that is killed never leaves a half object in the cache.
            std::error_code ignored;
            const fs::path folder = fs::absolute(ll_paths[chunks[c].front()]).concat(".chunk");
            fs::remove_all(folder, ignored);
            fs::create_directories(folder, ignored);
            std::vector<std::string> arguments{program};
            arguments.insert(arguments.end(), flags.begin(), flags.end());
            arguments.insert(arguments.end(), {"-Wno-override-module", "-c", "-x", "ir"});
            for (const size_t i : chunks[c]) arguments.push_back(fs::absolute(ll_paths[i]).string());
            std::string error;
            const std::optional<int> status = run_command(arguments, error, folder);
            if (status && *status == 0) {
                for (const size_t i : chunks[c]) {
                    const fs::path made = folder / fs::path(ll_paths[i]).filename().replace_extension(".o");
                    fs::rename(made, objects[i], ignored);   // fails harmlessly when a module with the same IR got there first
                    if (!fs::exists(objects[i], ignored)) {
                        error = "cannot write '" + objects[i].string() + "'";
                        break;
                    }
                }
            } else if (status) {
                error = "'" + clang + "' failed (status " + std::to_string(*status) + ")";
            }
            fs::remove_all(folder, ignored);
            if (error.empty()) continue;
            std::lock_guard lock(report_mutex);
            failed = true;
            if (failure.empty()) failure = error;
            return;
        }
    };
    std::vector<std::thread> threads;
    for (size_t t = 1; t < chunks.size(); ++t) threads.emplace_back(worker);
    worker();
    for (std::thread& thread : threads) thread.join();
    if (failed) {
        diag.error(fool::SourceSpan{}, "cannot build: " + failure + "; is clang installed? use --clang <path> or FOOL_CLANG");
        return {};
    }
    return objects;
}

} // namespace

bool run_project_build_steps(const fool::ModuleGraphPass1& graph, const Options& options, const fs::path& entry, fool::DiagnosticEngine& diag,
                             fool::LinkConfig& link) {
    std::error_code ignored;
    const fs::path entry_dir = fs::absolute(entry, ignored).parent_path();
    const fs::path project_dir = graph.project_dir_of(entry_dir);
    if (project_dir.empty()) return true;   // no fool.toml: nothing to run

    // The graph's manifests and resolution: the same folders and versions the build compiles, each manifest loaded (and its
    // problems reported) once.
    auto manifest_of = [&](const fs::path& dir) -> const fool::Manifest& { return graph.manifest_for(dir); };
    const fool::Resolution& resolution = graph.resolution();

    std::vector<fool::BuildProject> order;   // dependencies first, the project last
    std::set<const fool::Manifest*> visited;
    auto visit = [&](auto&& self, const fool::Manifest& manifest, const std::string& name, std::vector<const fool::Manifest*> chain) -> void {
        if (!visited.insert(&manifest).second) return;
        chain.insert(chain.begin(), &manifest);
        for (const fool::Dependency& dependency : manifest.m_dependencies) {
            fs::path root;
            if (const fool::ResolvedPackage* resolved = resolution.find(dependency.m_name)) root = resolved->m_root;
            else if (resolution.failure(dependency.m_name) == nullptr) root = fool::locate_package(dependency.m_name, chain, manifest_of).m_root;
            if (!root.empty()) self(self, manifest_of(root), dependency.m_name, chain);
        }
        order.push_back(fool::BuildProject{&manifest, name, chain.size() == 1});
    };
    const fool::Manifest& project = manifest_of(project_dir);
    visit(visit, project, project.m_name, {});
    if (diag.has_errors()) return false;

    fool::BuildEnvironment environment;
    environment.m_clang = resolve_clang(options);
    environment.m_os = options.m_target.m_os;
    environment.m_arch = options.m_target.m_arch;
    environment.m_quiet = options.m_quiet;
    environment.m_allow_all = options.m_allow_all_steps;
    environment.m_allowed = options.m_allowed_steps;
    environment.m_jobs = options.m_jobs;
    return fool::run_build_steps(order, environment, diag, link);
}

bool build_program(const Options& options, const fs::path& source, const std::vector<ModuleIR>& modules, const fool::LinkConfig& link,
                   fool::DiagnosticEngine& diag) {
    std::string main_symbol;
    size_t mains = 0;
    for (const ModuleIR& module : modules) {
        for (const std::string& problem : module.m_result.m_problems) diag.error(fool::SourceSpan{}, "cannot build: " + problem);
        if (module.m_result.m_has_main) {
            ++mains;
            if (main_symbol.empty()) main_symbol = module.m_result.m_main_symbol;
        }
    }
    if (diag.has_errors()) return false;
    if (mains == 0) {
        // A `main` that the compiler cannot lower or emit yet is reported with its reason, not as missing.
        for (const ModuleIR& module : modules) {
            for (const fool::llvm::SkippedFunction& fn : module.m_result.m_skipped) {
                if (fn.m_symbol != "main" && !fn.m_symbol.ends_with(".main") && !fn.m_symbol.ends_with("::main")) continue;
                diag.error(fool::SourceSpan{}, "cannot build: 'fn main()' cannot be compiled to LLVM yet: " + fn.m_reason);
                return false;
            }
        }
        diag.error(fool::SourceSpan{}, "cannot build: the program has no 'fn main()' (it takes no parameters and returns nothing or i32)");
        return false;
    }
    if (mains > 1) {
        diag.error(fool::SourceSpan{}, "cannot build: " + std::to_string(mains) + " modules of the program define 'fn main()'");
        return false;
    }
    const std::vector<std::string> problems = unreachable_problems(modules, main_symbol);
    for (const std::string& problem : problems) diag.error(fool::SourceSpan{}, "cannot build: " + problem);
    if (!problems.empty()) return false;

    fs::path output = options.m_output;
    if (output.empty()) {
        output = source.stem();
#ifdef _WIN32
        output.replace_extension(".exe");
#endif
    }
    std::vector<fs::path> ll_paths;
    for (size_t i = 0; i < modules.size(); ++i) {
        ll_paths.emplace_back(output.string() + (modules.size() == 1 ? std::string() : "." + std::to_string(i)) + ".ll");
    }
    const std::string clang = resolve_clang(options);
    for (size_t i = 0; i < modules.size(); ++i) {
        std::ofstream file(ll_paths[i], std::ios::binary);
        file << modules[i].m_result.m_ir;
        if (!file) {
            diag.error(fool::SourceSpan{}, "cannot build: cannot write '" + ll_paths[i].string() + "'");
            return false;
        }
    }
    std::vector<fs::path> temporary;   // the objects of modules not kept in the cache
    auto clean_up = [&] {
        std::error_code ignored;
        for (const fs::path& file : temporary) fs::remove(file, ignored);
        if (!options.m_keep_ll) {
            for (const fs::path& ll_path : ll_paths) fs::remove(ll_path, ignored);
        }
    };
    // Each module on its own (a clang run of one module's IR does not inline across modules either: that is what --lto adds).
    std::vector<std::string> flags{options.m_release ? "-O1" : "-O0"};
    if (options.m_lto) {
        if (!has_lld(clang)) {
            diag.error(fool::SourceSpan{}, "cannot build: --lto needs the lld linker (ld.lld, or lld-link on Windows) beside clang or on the PATH");
            clean_up();
            return false;
        }
        flags.push_back("-flto=thin");   // the objects are LLVM bitcode, optimized together by the linker
    }
    const std::vector<fs::path> objects =
        compile_modules(options, clang, flags, options.m_lto ? "lto" : options.m_release ? "release" : "debug", modules, ll_paths, temporary, diag);
    if (objects.empty()) {
        clean_up();
        return false;
    }
    std::vector<std::string> arguments{clang, flags.front()};
    if (options.m_lto) arguments.insert(arguments.end(), {"-flto=thin", "-fuse-ld=lld"});
    for (const fs::path& object : objects) arguments.push_back(object.string());
    if (!link.m_c_sources.empty() || !link.m_objects.empty()) arguments.insert(arguments.end(), {"-x", "none"});   // the files below are typed by their extension
    arguments.insert(arguments.end(), link.m_c_sources.begin(), link.m_c_sources.end());
    arguments.insert(arguments.end(), link.m_objects.begin(), link.m_objects.end());
    for (const std::string& folder : link.m_search) arguments.push_back("-L" + folder);
    for (const std::string& library : link.m_libs) arguments.push_back("-l" + library);
    // what the standard library calls on each system beyond its C library: WaitOnAddress (sync) on Windows; threads elsewhere
    if (options.m_target.m_os == "windows") arguments.push_back("-lsynchronization");
    else if (options.m_target.m_os != "wasi" && options.m_target.m_arch != "wasm32") arguments.push_back("-pthread");
    arguments.insert(arguments.end(), link.m_args.begin(), link.m_args.end());
    arguments.insert(arguments.end(), {"-o", output.string()});

    std::string run_error;
    const std::optional<int> run = run_command(arguments, run_error);
    clean_up();
    if (!run) {
        diag.error(fool::SourceSpan{}, "cannot build: " + run_error + "; is clang installed? use --clang <path> or FOOL_CLANG");
        return false;
    }
    const int status = *run;
    if (status != 0) {
        diag.error(fool::SourceSpan{}, "cannot build: '" + clang + "' failed (status " + std::to_string(status) + "); is clang installed? use --clang <path> or FOOL_CLANG");
        return false;
    }
    if (!options.m_quiet) std::cout << "foolc: built '" << output.string() << "' from " << modules.size() << " module(s)\n";
    return true;
}

} // namespace fool::driver
