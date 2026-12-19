//
// Created by jmbab on 05-11-2026.
//

/**
 * @file main.cpp
 * @brief foolc driver: file mode, project mode and expect-error test mode.
 *
 * Exit codes: 0 = success, 1 = diagnostics with errors (or failed expectations), 2 = usage error.
 */

#if defined(__MINGW64__) || defined(__GNUC__)
#include <algorithm>
#include <cstddef>
#endif
#include <charconv>
#include <cstdint>
#if defined(__MINGW64__) || defined(__GNUC__)
#include <cstdlib>
#endif
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <ranges>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

import fool.common;
import fool.diagnostics;
import fool.lexer;
import fool.ast;
import fool.parser;
import fool.macros;
import fool.sema;
import fool.borrow;
import fool.hir;
import fool.mir;
import fool.llvm;
import fool.bmi;
import fool.manifest;
import fool.resolve;
import fool.buildscript;
import fool.platform;

namespace {

namespace fs = std::filesystem;

/// The LLVM IR of one module, with what the backend could and could not emit.
struct ModuleIR {
    std::string m_name;
    fool::llvm::EmitResult m_result;
};

struct Options {
    fool::TargetConfig m_target;
    std::vector<fs::path> m_files;
    std::vector<fs::path> m_roots;
    fs::path m_std_root{"stdlib"};
    bool m_project{false};
    bool m_graph{false};
    bool m_expand{false};                  ///< `--expand`: print the source of every file that uses macros after expansion
    bool m_show_packages{false};
    fool::ResolveOptions m_resolve;   ///< --locked, --update-lock
    bool m_quiet{false};
    bool m_verbose{false};                 ///< `-v`: also list the platform files left out for the target
    bool m_check_borrow{false};
    bool m_warn_shadow{false};
    bool m_werror{false};
    bool m_dump_calls{false};
    bool m_dump_types{false};
    bool m_dump_reflection{false};
    bool m_dump_hir{false};
    bool m_dump_mir{false};
    bool m_emit_llvm{false};          ///< --emit-llvm: print the LLVM IR
    bool m_build{false};              ///< --build: write the IR, let clang produce the executable
    bool m_keep_ll{false};            ///< --keep-ll: keep `<output>.ll` after a build
    bool m_no_steps{false};           ///< --no-build-steps: do not run the `[build.steps]` of fool.toml before a build
    bool m_allow_all_steps{false};    ///< --allow-build-steps: run the steps of the project and of every package
    std::vector<std::string> m_allowed_steps;   ///< --allow-build-steps=a,b: the packages whose steps may run
    unsigned m_jobs{0};               ///< -j N: build steps that run at the same time at most; 0: [build] jobs, else the processor count
    std::vector<ModuleIR>* m_ir_sink{nullptr};   ///< set by a build: every checked module's IR is collected here instead of printed
    fs::path m_output;                ///< -o
    std::string m_clang;              ///< --clang (else $FOOL_CLANG, else `clang`)
    bool m_mir_selftest{false};
    bool m_use_cache{false};
    fs::path m_cache_dir;
    bool m_bmi_roundtrip{false};
    bool m_bmi_selftest{false};
    bool m_toml_selftest{false};
    /// Parse entry point shared by every mode; a default-constructed manager simply parses.
    std::shared_ptr<fool::BMICacheManager> m_cache{std::make_shared<fool::BMICacheManager>()};
};

/// Prints every call whose arguments were bound: parameters in ABI order, each filled by the argument
/// at the given source position or by the parameter's default.
void dump_resolved_calls(const fool::TypeCheckerPass2& checker) {
    auto& interner = fool::StringInterner::get();
    for (const fool::ResolvedCall& call : checker.resolved_calls()) {
        const auto& start = call.m_call->m_span.m_start;
        std::cout << "call " << call.m_display << " (" << start.m_line << ":" << start.m_column << "):";
        if (call.m_receiver != nullptr) std::cout << " self=receiver";
        for (const auto& [slot, param] : std::views::zip(call.m_slots, call.m_callee->m_params)) {
            std::cout << ' ' << interner.resolve(param.m_name) << '=';
            if (slot.m_is_default) std::cout << "default";
            else std::cout << "arg" << slot.m_source_index;
        }
        std::cout << '\n';
    }
}

/// Prints the inferred type of every checked expression, in source order: `line:col-endcol kind type`
/// (`?` when the type could not be inferred).
void dump_expression_types(const fool::TypeCheckerPass2& checker) {
    struct Entry { const fool::ExprNode* m_expr; const fool::StaticType* m_type; };
    std::vector<Entry> entries;
    for (const auto& [expr, type] : checker.expression_types()) entries.push_back({expr, &type});
    std::ranges::sort(entries, [](const Entry& a, const Entry& b) {
        const auto& sa = a.m_expr->m_span;
        const auto& sb = b.m_expr->m_span;
        if (sa.m_start.m_offset != sb.m_start.m_offset) return sa.m_start.m_offset < sb.m_start.m_offset;
        return sa.m_end.m_offset > sb.m_end.m_offset; // enclosing expression first
    });
    auto kind_of = [](const fool::ExprNode* e) -> const char* {
        if (dynamic_cast<const fool::IntegerLiteralExpr*>(e)) return "int";
        if (dynamic_cast<const fool::FloatLiteralExpr*>(e)) return "float";
        if (dynamic_cast<const fool::StringLiteralExpr*>(e)) return "string";
        if (dynamic_cast<const fool::BooleanLiteralExpr*>(e)) return "bool";
        if (dynamic_cast<const fool::NullLiteralExpr*>(e)) return "null";
        if (dynamic_cast<const fool::LambdaExpr*>(e)) return "lambda";
        if (dynamic_cast<const fool::MatchExpr*>(e)) return "match";
        if (dynamic_cast<const fool::IdentifierExpr*>(e)) return "ident";
        if (dynamic_cast<const fool::PathExpr*>(e)) return "path";
        if (dynamic_cast<const fool::UnaryExpr*>(e)) return "unary";
        if (dynamic_cast<const fool::BinaryExpr*>(e)) return "binary";
        if (dynamic_cast<const fool::CastExpr*>(e)) return "cast";
        if (dynamic_cast<const fool::MemberExpr*>(e)) return "member";
        if (dynamic_cast<const fool::IndexExpr*>(e)) return "index";
        if (dynamic_cast<const fool::CallExpr*>(e)) return "call";
        if (dynamic_cast<const fool::IntrinsicCallExpr*>(e)) return "intrinsic";
        return "struct";
    };
    for (const Entry& entry : entries) {
        const auto& span = entry.m_expr->m_span;
        std::cout << span.m_start.m_line << ':' << span.m_start.m_column << '-';
        if (span.m_end.m_line != span.m_start.m_line) std::cout << span.m_end.m_line << ':';
        std::cout << span.m_end.m_column << ' ' << kind_of(entry.m_expr) << ' '
                  << (entry.m_type->known() ? checker.type_text(*entry.m_type) : std::string("?")) << '\n';
    }
}

/// HIR for the checked module; the errors the drop pass found in the program (use after move, ...) become diagnostics.
fool::hir::Module lower_checked(const fool::TypeCheckerPass2& checker, const fool::SymbolTablePass0& pass0, fool::DiagnosticEngine& diag,
                                std::span<const fool::hir::ModuleContext> imported = {}) {
    fool::hir::Module module = fool::hir::lower_module(checker, pass0, imported);
    for (const fool::hir::Diagnostic& error : module.m_errors) diag.error(error.m_span, error.m_message);
    return module;
}

/// HIR -> MIR for the checked module, verified: a verifier failure is a compiler bug and is reported as an error.
std::string build_mir(const fool::TypeCheckerPass2& checker, const fool::SymbolTablePass0& pass0, fool::DiagnosticEngine& diag,
                      std::span<const fool::hir::ModuleContext> imported = {}) {
    const fool::mir::Module module = fool::mir::lower(lower_checked(checker, pass0, diag, imported));
    for (const std::string& problem : fool::mir::verify(module)) diag.error(fool::SourceSpan{}, "internal error: invalid MIR: " + problem);
    return fool::mir::dump(module);
}

/// HIR -> MIR -> LLVM IR for the checked module. A verifier failure is a compiler bug and is reported as an error.
fool::llvm::EmitResult emit_llvm(const fool::TypeCheckerPass2& checker, const fool::SymbolTablePass0& pass0, fool::DiagnosticEngine& diag,
                                 const std::string& module_name, std::span<const fool::hir::ModuleContext> imported = {},
                                 int init_priority = 1000) {
    const fool::mir::Module module = fool::mir::lower(lower_checked(checker, pass0, diag, imported));
    for (const std::string& problem : fool::mir::verify(module)) diag.error(fool::SourceSpan{}, "internal error: invalid MIR: " + problem);
    fool::llvm::EmitOptions emit_options;
    emit_options.m_module_name = module_name;
    emit_options.m_init_priority = init_priority;
    return fool::llvm::emit(module, emit_options);
}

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

/// `--build`: checks that the program can be built, writes each module's IR next to the output and lets clang compile and link
/// them. Reports why it cannot, and returns success.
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
    // The IR of the modules, then (outside `-x ir`) the C sources and objects, the search folders, the libraries and other arguments.
    std::vector<std::string> arguments{clang, "-O1", "-Wno-override-module"};
    for (size_t i = 0; i < modules.size(); ++i) {
        std::ofstream file(ll_paths[i], std::ios::binary);
        file << modules[i].m_result.m_ir;
        if (!file) {
            diag.error(fool::SourceSpan{}, "cannot build: cannot write '" + ll_paths[i].string() + "'");
            return false;
        }
        arguments.insert(arguments.end(), {"-x", "ir", ll_paths[i].string()});
    }
    if (!link.m_c_sources.empty() || !link.m_objects.empty()) arguments.insert(arguments.end(), {"-x", "none"});   // the files below are typed by their extension
    arguments.insert(arguments.end(), link.m_c_sources.begin(), link.m_c_sources.end());
    arguments.insert(arguments.end(), link.m_objects.begin(), link.m_objects.end());
    for (const std::string& folder : link.m_search) arguments.push_back("-L" + folder);
    for (const std::string& library : link.m_libs) arguments.push_back("-l" + library);
    arguments.insert(arguments.end(), link.m_args.begin(), link.m_args.end());
    arguments.insert(arguments.end(), {"-o", output.string()});

#ifdef _WIN32
    // Started directly, without cmd.exe, which would expand `%VAR%` in a path and cannot quote one that ends in '\'.
    const fool::platform::ProcessResult run = fool::platform::run_process(arguments, {}, {}, {});
    if (!run.m_started) {
        diag.error(fool::SourceSpan{}, "cannot build: " + run.m_error + "; is clang installed? use --clang <path> or FOOL_CLANG");
        return false;
    }
    const int status = run.m_status;
#else
    std::string command;
    for (const std::string& argument : arguments) {
        if (!command.empty()) command += " ";
        if (!fool::quote_argument(argument, command)) {
            diag.error(fool::SourceSpan{}, "cannot build: the argument '" + argument + "' cannot be passed to clang (it contains a line break)");
            return false;
        }
    }
    const int status = std::system(command.c_str());
#endif
    if (!options.m_keep_ll) {
        for (const fs::path& ll_path : ll_paths) {
            std::error_code ignored;
            fs::remove(ll_path, ignored);
        }
    }
    if (status != 0) {
        diag.error(fool::SourceSpan{}, "cannot build: '" + clang + "' failed (status " + std::to_string(status) + "); is clang installed? use --clang <path> or FOOL_CLANG");
        return false;
    }
    if (!options.m_quiet) std::cout << "foolc: built '" << output.string() << "' from " << modules.size() << " module(s)\n";
    return true;
}

void print_cache_stats(const Options& options) {
    if (options.m_quiet || !options.m_cache->uses_disk()) return;
    const fool::BMIStats& stats = options.m_cache->stats();
    std::cout << "foolc: bmi cache " << options.m_cache->directory().string() << ": " << stats.m_hits << " hit(s), "
              << stats.m_misses << " miss(es), " << stats.m_stores << " stored";
    if (stats.m_rejected != 0) std::cout << ", " << stats.m_rejected << " rejected";
    if (stats.m_store_failures != 0) std::cout << ", " << stats.m_store_failures << " not stored";
    std::cout << "\n";
}

void print_usage() {
    std::cout <<
        "usage: foolc [options] [file.fo|file.fl|file.fex ...]\n"
        "\n"
        "  Without files, checks the whole workspace (stdlib/ and examples/) in project mode.\n"
        "\n"
        "options:\n"
        "  --target <os>-<arch>   target platform (default: linux-x86_64; --build: the host)\n"
        "  --project              check every module below the search roots as a unit\n"
        "  -I <dir>               add a module search root (project mode)\n"
        "  --std-root <dir>       where '@std:' imports look (default: stdlib)\n"
        "  --graph                print the module compilation order (project mode)\n"
        "  --expand               print the source of each file that uses macros, with every call replaced by its expansion\n"
        "  --show-packages        print each project's fool.toml settings and where its packages resolve (project mode)\n"
        "  --locked               never write fool.lock; a resolution that differs from it is an error\n"
        "  --update-lock          ignore the versions in fool.lock, pick the highest compatible ones and write them\n"
        "  --check-borrow         also run the opt-in borrow checker (aliasing XOR mutability)\n"
        "  --warn-shadow          warn when a declaration shadows one from an enclosing scope or a global\n"
        "  -Werror                treat warnings as errors\n"
        "  --dump-calls           print each call's arguments in canonical (ABI) slot order, defaults filled\n"
        "  --dump-types           print the inferred type of every checked expression (line:col-end kind type)\n"
        "  --dump-reflection      print every class, struct and enum with its fields and whether it can be serialized\n"
        "  --dump-hir             lower the checked functions to HIR and print it (unsupported ones are listed with the reason)\n"
        "  --mir-selftest         check that the MIR verifier reports hand-built broken graphs\n"
        "  --dump-mir             build the MIR control-flow graph from the HIR, verify it, and print it\n"
        "  --emit-llvm            compile the MIR to LLVM IR text and print it (functions it cannot emit yet are listed as comments)\n"
        "  --build                compile a program to an executable through clang: foolc --build main.fl [-I root] -o prog\n"
        "                         (main.fl and every module it imports are compiled; -I adds import roots)\n"
        "  -o <path>              output of --build (default: the file's name)\n"
        "  --clang <path>         the clang used by --build (default: $FOOL_CLANG, else `clang` on the PATH)\n"
        "  --keep-ll              keep <output>.ll after --build\n"
        "  --no-build-steps       do not run the [build.steps] of fool.toml (and its dependencies') before --build\n"
        "  --allow-build-steps    let --build run the [build.steps] of the project and of every package it uses (steps run\n"
        "                         any program, so by default only those allowed in the project's fool.toml or overwrite.toml run)\n"
        "  --allow-build-steps=<name>[,<name>...]\n"
        "                         let --build run the steps of these packages (or of the project, by its [package] name)\n"
        "  -j <n>, --jobs <n>     run at most n build steps at the same time (default: [build] jobs, else the processor count)\n"
        "  --cache                reuse parsed files from the .flbmi cache in .fool_cache/bmi\n"
        "  --cache-dir <dir>      like --cache, with an explicit cache directory\n"
        "  --bmi-roundtrip        debug: check every file on the tree decoded from its encoded .flbmi form\n"
        "  --toml-selftest        run the built-in fool.toml reader and version-matching checks\n"
        "  --bmi-selftest         run the built-in cache checks (SHA-256, codec, corruption, disk); extra\n"
        "                         files given on the command line are used as codec samples\n"
        "  -q, --quiet            suppress the summary line\n"
        "  -v, --verbose          list the platform files (name@target.fl) left out for the target\n"
        "  -h, --help             show this help\n"
        "\n"
        "Files containing '// expect-error: <text>' comments are checked in test mode: the run\n"
        "succeeds only if exactly the annotated errors are reported (a comment on its own line\n"
        "applies to the next line).\n";
}

uint8_t pointer_width_for(std::string_view arch) {
    if (arch == "wasm32" || arch == "i386" || arch == "x86" || arch == "arm" || arch == "riscv32") return 32;
    return 64;
}

/// The platform foolc runs on: what `--build` targets unless `--target` says otherwise, because clang links for the host. Checking
/// keeps the fixed default (linux-x86_64) so that a check gives the same answer on every machine.
fool::TargetConfig host_target() {
#if defined(_WIN32)
    const char* os = "windows";
#elif defined(__APPLE__)
    const char* os = "darwin";
#elif defined(__FreeBSD__)
    const char* os = "freebsd";
#else
    const char* os = "linux";
#endif
#if defined(__aarch64__) || defined(_M_ARM64)
    const char* arch = "aarch64";
#else
    const char* arch = "x86_64";
#endif
    return fool::TargetConfig(os, arch, pointer_width_for(arch));
}

bool parse_target(std::string_view text, fool::TargetConfig& out) {
    size_t dash = text.find('-');
    if (dash == std::string_view::npos || dash == 0 || dash + 1 == text.size()) return false;
    std::string os(text.substr(0, dash));
    std::string arch(text.substr(dash + 1));
    out = fool::TargetConfig(os, arch, pointer_width_for(arch));
    return true;
}

/// `-v`: the platform files the target left out, so that no file is dropped without a trace.
void print_skipped_files(const fool::ModuleGraphPass1& graph, const fool::TargetConfig& target) {
    for (const std::string& file : graph.skipped_files()) {
        std::cout << "foolc: skipped '" << file << "': its @targets do not match " << target.to_string() << "\n";
    }
}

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

/// Whether a file imports anything (also inside top-level `@if` blocks).
bool has_imports(const std::vector<fool::DeclNode*>& decls) {
    for (fool::DeclNode* decl : decls) {
        if (dynamic_cast<fool::ImportDeclNode*>(decl) != nullptr) return true;
        if (auto* block = dynamic_cast<fool::ConditionalDeclBlock*>(decl)) {
            for (const fool::ConditionalDeclBranch& branch : block->m_branches) {
                if (has_imports(branch.m_declarations)) return true;
            }
        }
    }
    return false;
}

void check_file_with_imports(const fs::path& path, fool::DiagnosticEngine& diag, const Options& options);

/// Lex, parse, prune and check one file on its own. A file that imports is checked as `--build` loads it: with the modules
/// it imports (and its `.fo`/`.fl` partner), so calls on their classes are checked too.
void check_single_file(const fs::path& path, const std::string& source, const fool::TargetConfig& target,
                       fool::DiagnosticEngine& diag, const Options& options) {
    diag.set_current_file(path.string());
    fool::Arena arena;
    std::string expanded;
    // `$( ... )` of the file's own macros runs the file's own `constx fn` and constants
    std::unique_ptr<fool::ConstEnvironment> environment;
    const auto evaluator_for = [&](const fool::ModuleAST& ast) -> fool::MacroEvaluator {
        environment = std::make_unique<fool::ConstEnvironment>(std::vector<const fool::ModuleAST*>{&ast}, target.m_pointer_width);
        return [&environment](const std::string&, const fool::ExprNode* expression, std::string& problem) -> std::optional<fool::MacroValue> {
            const auto value = environment->evaluate(expression, problem);
            if (!value) return std::nullopt;
            fool::MacroValue out;
            switch (value->m_kind) {
                case fool::ConstValue::Kind::Int: out.m_kind = fool::MacroValue::Kind::Int; out.m_int = value->m_int; break;
                case fool::ConstValue::Kind::Float: out.m_kind = fool::MacroValue::Kind::Float; out.m_float = value->m_float; break;
                case fool::ConstValue::Kind::Bool: out.m_kind = fool::MacroValue::Kind::Bool; out.m_bool = value->m_bool; break;
            }
            return out;
        };
    };
    fool::ModuleAST* module = fool::parse_with_local_macros(source, path.string(), arena, diag, &expanded, evaluator_for);   // null: the file has no macros
    if (module != nullptr && options.m_expand) std::cout << "/* ---- " << path.generic_string() << " (macros expanded) ---- */\n" << expanded << "\n";
    if (module == nullptr) module = options.m_cache->parse_cached(source, path, target.to_string(), arena, diag);
    fool::assign_source_file(module, path.string());
    {
        // The file's module is its folder, as in project mode; only the folder's place is looked up, no other file is read.
        fool::ModuleGraphPass1 graph(arena, diag, target);
        graph.set_std_root(options.m_std_root);
        graph.place_in_module(module, path);
    }
    if (diag.has_errors()) return; // do not run semantic checks on a broken tree
    // A platform file for another target (`ffi@darwin.fex` checked for linux) is checked alone: its target-gated externs are
    // pruned, so with its imports loaded its calls would look undeclared.
    if (has_imports(module->m_declarations) && target.file_applies(path)) {
        check_file_with_imports(path, diag, options);
        return;
    }

    fool::SymbolTablePass0 pass0(target, diag);
    pass0.define_parameters(module->m_parameters);
    pass0.collect_declarations(module);
    pass0.resolve_inherited_receivers();

    fool::TypeCheckerPass2 checker(pass0, diag);
    checker.set_warn_shadow(options.m_warn_shadow);
    if (checker.check_module() && options.m_check_borrow) fool::BorrowCheckerPass(pass0, diag).check_module();
    if (options.m_dump_calls && !diag.has_errors()) dump_resolved_calls(checker);
    if (options.m_dump_types && !diag.has_errors()) dump_expression_types(checker);
    if (options.m_dump_reflection && !diag.has_errors()) std::cout << checker.reflection_report();
    if (options.m_dump_hir && !diag.has_errors()) std::cout << fool::hir::dump(lower_checked(checker, pass0, diag));
    // A plain check also runs the drop pass (use after move, move out of a field, ...): those errors are found on the way to HIR.
    if (!diag.has_errors() && !options.m_dump_hir && !options.m_dump_mir && !options.m_emit_llvm) (void)lower_checked(checker, pass0, diag);
    if (options.m_dump_mir && !diag.has_errors()) std::cout << build_mir(checker, pass0, diag);
    if (options.m_emit_llvm && !diag.has_errors()) {
        const fool::llvm::EmitResult result = emit_llvm(checker, pass0, diag, std::string(fool::StringInterner::get().resolve(module->m_module_name)));
        if (!diag.has_errors()) std::cout << result.m_ir;
    }
}

struct Expectation {
    fool::Severity m_severity{fool::Severity::Error};
    size_t m_line{0};
    std::string m_text;
    bool m_matched{false};
};

std::vector<Expectation> parse_expectations(const std::string& source) {
    struct Marker { std::string_view m_text; fool::Severity m_severity; };
    static constexpr Marker markers[] = {{"// expect-error:", fool::Severity::Error},
                                         {"// expect-warning:", fool::Severity::Warning}};
    std::vector<Expectation> expectations;
    std::istringstream stream(source);
    std::string line;
    size_t line_number = 0;
    std::vector<Expectation> pending; // standalone markers apply to the next line
    while (std::getline(stream, line)) {
        ++line_number;
        const Marker* found = nullptr;
        size_t pos = std::string::npos;
        for (const Marker& marker : markers) {
            if (size_t at = line.find(marker.m_text); at != std::string::npos) {
                found = &marker;
                pos = at;
            }
        }
        if (found == nullptr) {
            for (Expectation& e : pending) {
                e.m_line = line_number;
                expectations.push_back(std::move(e));
            }
            pending.clear();
            continue;
        }
        std::string text = line.substr(pos + found->m_text.size());
        size_t first = text.find_first_not_of(" \t\r");
        size_t last = text.find_last_not_of(" \t\r");
        text = first == std::string::npos ? std::string() : text.substr(first, last - first + 1);
        Expectation expectation{found->m_severity, line_number, std::move(text), false};
        if (line.find_first_not_of(" \t") == pos) pending.push_back(std::move(expectation));
        else expectations.push_back(std::move(expectation));
    }
    return expectations;
}

/// Returns true when the reported diagnostics match the annotations exactly. Errors must always be
/// annotated; warnings only when the file contains at least one `expect-warning` marker.
bool verify_expectations(const fs::path& path, std::vector<Expectation>& expectations,
                         const fool::DiagnosticEngine& diag) {
    bool ok = true;
    const bool tracks_warnings = std::ranges::any_of(expectations, [](const Expectation& e) { return e.m_severity == fool::Severity::Warning; });
    std::vector<bool> used(diag.diagnostics().size(), false);
    for (Expectation& expected : expectations) {
        for (size_t i = 0; i < diag.diagnostics().size(); ++i) {
            const fool::Diagnostic& d = diag.diagnostics()[i];
            if (used[i] || d.m_severity != expected.m_severity) continue;
            if (d.m_span.m_start.m_line == expected.m_line && d.m_message.find(expected.m_text) != std::string::npos) {
                used[i] = true;
                expected.m_matched = true;
                break;
            }
        }
        if (!expected.m_matched) {
            std::cerr << path.string() << ":" << expected.m_line << ": expected "
                      << (expected.m_severity == fool::Severity::Warning ? "warning" : "error") << " containing '"
                      << expected.m_text << "' was not reported\n";
            ok = false;
        }
    }
    for (size_t i = 0; i < diag.diagnostics().size(); ++i) {
        const fool::Diagnostic& d = diag.diagnostics()[i];
        const bool relevant = d.m_severity == fool::Severity::Error || (tracks_warnings && d.m_severity == fool::Severity::Warning);
        if (relevant && !used[i]) {
            std::cerr << "unexpected " << d.format() << "\n";
            ok = false;
        }
    }
    return ok;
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
        check_single_file(path, source, options.m_target, diag, options);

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

/// A checked module: its symbol table and the checker that holds the results for its function bodies. Both stay alive while
/// later modules are lowered, because a generic function declared here is instantiated from them by the modules that call it.
struct CheckedModule {
    std::unique_ptr<fool::SymbolTablePass0> m_table;
    std::unique_ptr<fool::TypeCheckerPass2> m_checker;
};

/// Builds the symbol table of one module (all of its files, filtered to the module's own section)
/// and runs the type checker over it with strict name resolution.
std::unique_ptr<CheckedModule>
check_module_group(const fool::ModuleGraphPass1& graph, const fool::ModuleNode& node, const fool::ConstTable& overrides,
                   const fool::TargetConfig& target, fool::DiagnosticEngine& diag, const Options& options,
                   const std::unordered_map<fool::SymbolID, const CheckedModule*>& built) {
    auto table = std::make_unique<fool::SymbolTablePass0>(target, diag);
    const auto package = graph.module_packages().find(node.m_name);
    table->set_packages(&graph.module_packages(), package != graph.module_packages().end() ? package->second : std::string());
    table->define_parameters(node.m_parameters, overrides);
    for (const fool::ModuleFile& file : node.m_files) {
        table->collect_declarations(file.m_ast, node.m_name);
    }
    table->resolve_inherited_receivers();
    for (fool::ImportDeclNode* imp : table->import_declarations()) {
        const fool::ResolvedImport* resolved = graph.resolved_import(imp);
        if (resolved == nullptr) continue;   // did not resolve: the graph already reported it
        for (const fool::ResolvedImportTarget& target_module : resolved->m_targets) {
            auto it = built.find(target_module.m_module);
            table->add_import(imp, target_module.m_module, it != built.end() ? it->second->m_table.get() : nullptr, target_module.m_units);
        }
    }
    table->check_selective_imports();
    auto checked = std::make_unique<CheckedModule>();
    checked->m_checker = std::make_unique<fool::TypeCheckerPass2>(*table, diag);
    fool::TypeCheckerPass2& checker = *checked->m_checker;
    // The modules checked before this one: generic functions and classes they declare are lowered from their own context.
    std::vector<fool::hir::ModuleContext> imported;
    for (const auto& [name, module] : built) imported.push_back({module->m_table.get(), module->m_checker.get()});
    checker.set_strict_names(true);
    checker.set_strict_types(true);
    checker.set_warn_shadow(options.m_warn_shadow);
    if (checker.check_module() && options.m_check_borrow) fool::BorrowCheckerPass(*table, diag).check_module();
    if (options.m_dump_calls && !diag.has_errors()) {
        std::cout << "module " << fool::StringInterner::get().resolve(node.m_name) << ":\n";
        dump_resolved_calls(checker);
    }
    if (options.m_dump_types && !diag.has_errors()) {
        std::cout << "module " << fool::StringInterner::get().resolve(node.m_name) << " types:\n";
        dump_expression_types(checker);
    }
    if (options.m_dump_reflection && !diag.has_errors()) {
        std::cout << "module " << fool::StringInterner::get().resolve(node.m_name) << " reflection:\n";
        std::cout << checker.reflection_report();
    }
    if (!diag.has_errors() && !options.m_dump_hir && !options.m_dump_mir && !options.m_emit_llvm && options.m_ir_sink == nullptr) {
        (void)lower_checked(checker, *table, diag, imported);   // a plain check also runs the drop pass: its errors are the program's
    }
    if (options.m_dump_hir && !diag.has_errors()) {
        std::cout << "module " << fool::StringInterner::get().resolve(node.m_name) << " hir:\n";
        std::cout << fool::hir::dump(lower_checked(checker, *table, diag, imported));
    }
    if (options.m_dump_mir && !diag.has_errors()) {
        std::cout << "module " << fool::StringInterner::get().resolve(node.m_name) << " mir:\n";
        std::cout << build_mir(checker, *table, diag, imported);
    }
    if (options.m_ir_sink != nullptr && !diag.has_errors()) {
        std::string name(fool::StringInterner::get().resolve(node.m_name));
        // Modules arrive in build order, so a module's global initializers run after those of the modules it imports.
        fool::llvm::EmitResult result = emit_llvm(checker, *table, diag, name, imported, 1000 + static_cast<int>(options.m_ir_sink->size()));
        if (!diag.has_errors()) options.m_ir_sink->push_back({std::move(name), std::move(result)});
    }
    if (options.m_emit_llvm && !diag.has_errors()) {
        const fool::llvm::EmitResult result = emit_llvm(checker, *table, diag, std::string(fool::StringInterner::get().resolve(node.m_name)), imported);
        if (!diag.has_errors()) {
            std::cout << "module " << fool::StringInterner::get().resolve(node.m_name) << " llvm:\n" << result.m_ir;
        }
    }
    checked->m_table = std::move(table);
    return checked;
}

/// `foolc file.fl` for a file that imports: the file's module is loaded with everything it imports, as `--build` does (without
/// its build steps), the imported modules are checked first, then the file's module with the options asked for.
void check_file_with_imports(const fs::path& path, fool::DiagnosticEngine& diag, const Options& options) {
    fool::Arena arena;
    fool::ModuleGraphPass1 graph(arena, diag, options.m_target);
    for (const fs::path& root : options.m_roots) graph.add_search_path(root);
    graph.set_cache(options.m_cache.get());
    graph.set_std_root(options.m_std_root);
    graph.set_resolve_options(options.m_resolve);
    {
        std::error_code ignored;
        graph.add_project(graph.project_dir_of(fs::absolute(path, ignored).parent_path()));
    }
    graph.index_search_paths();
    // The unit's main files (`file.fo`, `file.fl` for `file@posix.fl`); a part (`m.p.fl`) is checked without them.
    if (const fool::SourceFileName name = fool::parse_source_file_name(path); name.m_error.empty() && name.m_part.empty()) {
        for (const char* extension : {".fo", ".fl"}) {
            const fs::path partner = path.parent_path() / (name.m_stem + extension);
            std::error_code ignored;
            if (!fs::equivalent(partner, path, ignored) && fs::exists(partner, ignored)) graph.add_source_file(partner);
        }
    }
    graph.add_source_file(path);
    bool graph_ok = !diag.has_errors();
    graph_ok = graph.resolve_imports() && graph_ok;
    graph_ok = graph.expand_macros() && graph_ok;
    graph_ok = graph.sort_topological() && graph_ok;
    if (!graph_ok) return;

    const fool::ModuleNode* entry_module = nullptr;
    for (fool::SymbolID id : graph.get_compilation_order()) {
        for (const fool::ModuleFile& file : graph.get_module(id)->m_files) {
            std::error_code ignored;
            if (fs::equivalent(file.m_path, path, ignored)) entry_module = graph.get_module(id);
        }
    }
    if (entry_module == nullptr) return;
    std::set<fool::SymbolID> needed{entry_module->m_name};
    std::vector<fool::SymbolID> pending{entry_module->m_name};
    while (!pending.empty()) {
        const fool::ModuleNode* node = graph.get_module(pending.back());
        pending.pop_back();
        for (fool::SymbolID dependency : node->m_dependencies) {
            if (needed.insert(dependency).second) pending.push_back(dependency);
        }
    }

    // The imported modules are only checked: what was asked for (dumps, IR) is printed for the file's own module.
    Options quiet = options;
    quiet.m_dump_calls = quiet.m_dump_types = quiet.m_dump_reflection = false;
    quiet.m_dump_hir = quiet.m_dump_mir = quiet.m_emit_llvm = false;
    quiet.m_ir_sink = nullptr;
    std::vector<std::unique_ptr<CheckedModule>> owned;
    std::unordered_map<fool::SymbolID, const CheckedModule*> built;
    for (fool::SymbolID id : graph.get_compilation_order()) {
        if (!needed.contains(id)) continue;
        const bool is_entry = id == entry_module->m_name;
        owned.push_back(check_module_group(graph, *graph.get_module(id), {}, options.m_target, diag, is_entry ? options : quiet, built));
        built[id] = owned.back().get();
        if (diag.has_errors()) return;
    }
}

int run_project_mode(const Options& options) {
    fool::Arena arena;
    fool::DiagnosticEngine diag;
    fool::ModuleGraphPass1 graph(arena, diag, options.m_target);
    for (const fs::path& root : options.m_roots) graph.add_search_path(root);
    graph.set_cache(options.m_cache.get());
    graph.set_std_root(options.m_std_root);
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
    const auto owner_of = module_owner;
    size_t instantiations = 0;
    for (fool::SymbolID id : graph.get_compilation_order()) {
        const fool::ModuleNode* node = graph.get_module(id);
        owned.push_back(check_module_group(graph, *node, {}, options.m_target, diag, options, built));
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
            if (owner_of(id) != fool::StringInterner::get().resolve(id)) part_instances[{id, inst.m_key}] = owned.back().get();
            if (diag.error_count() != before) {
                std::cerr << "note: errors above occurred in instantiation '" << inst.m_key << "'";
                if (owner_of(id) != fool::StringInterner::get().resolve(id)) std::cerr << " (in its part '" << fool::StringInterner::get().resolve(id) << "')";
                std::cerr << "\n";
            }
        }
    }

    if (!options.m_quiet) {
        std::cout << "foolc: checked " << graph.modules().size() << " module(s) from " << graph.indexed_file_count()
                  << " file(s) for " << options.m_target.to_string() << " (" << instantiations
                  << " instantiation(s)), " << diag.error_count() << " error(s), " << diag.warning_count()
                  << " warning(s)\n";
    }
    print_cache_stats(options);
    return (diag.has_errors() || (options.m_werror && diag.warning_count() > 0)) ? 1 : 0;
}

/// Runs the `[build.steps]` and gathers the `[link]` of the project the entry file belongs to and of its dependencies (a package
/// is built before the projects that use it). Each package is the folder version resolution chose, the one `@pack:` imports
/// compile from (an `overwrite.toml` `path` included); a package resolution does not cover is looked up as the graph looks up
/// an undeclared one. A package that could not be resolved was reported by the resolution and runs nothing.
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

/// `--build entry.fl`: loads the entry's module with everything it imports (through `#import` and the `-I` roots), checks each
/// module in dependency order, emits one IR file per module and links them. Only the entry file is read unless it imports.
int run_build_mode(Options& options) {
    const fs::path entry = options.m_files.front();
    fool::Arena arena;
    fool::DiagnosticEngine diag;
    fool::ModuleGraphPass1 graph(arena, diag, options.m_target);
    for (const fs::path& root : options.m_roots) graph.add_search_path(root);
    graph.set_cache(options.m_cache.get());
    graph.set_std_root(options.m_std_root);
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
    // The entry is one privacy unit with the files that share its stem (`app.fo` declares what `app.fl` defines).
    for (const char* extension : {".fo", ".fl"}) {
        fs::path partner = entry;
        partner.replace_extension(extension);
        std::error_code ignored;
        if (fs::exists(partner, ignored)) graph.add_source_file(partner);
    }
    graph.add_source_file(entry);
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
            diag.error(fool::SourceSpan{}, "module '" + std::string(fool::StringInterner::get().resolve(id)) +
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
        const fool::ConstTable& arguments = picked != chosen.end() ? picked->second->m_overrides : no_arguments;
        owned.push_back(check_module_group(graph, *graph.get_module(id), arguments, options.m_target, diag, options, built));
        built[id] = owned.back().get();
    }
    if (diag.has_errors() || (options.m_werror && diag.warning_count() > 0)) return 1;
    return build_program(options, entry, modules, link, diag) && !diag.has_errors() ? 0 : 1;
}

int run_compiler(const int argc, char** argv) {
    Options options;
    bool target_given = false;
    for (int i = 1; i < argc; ++i) {
        if (std::string arg = argv[i]; arg == "-h" || arg == "--help") {
            print_usage();
            return 0;
        } else if (arg == "--target" && i + 1 < argc) {
            target_given = true;
            if (!parse_target(argv[++i], options.m_target)) {
                std::cerr << "foolc: invalid --target '" << argv[i] << "' (expected <os>-<arch>, e.g. linux-x86_64)\n";
                return 2;
            }
        } else if (arg == "-I" && i + 1 < argc) {
            options.m_roots.emplace_back(argv[++i]);
        } else if (arg == "--std-root" && i + 1 < argc) {
            options.m_std_root = argv[++i];
        } else if (arg == "--project") {
            options.m_project = true;
        } else if (arg == "--dump-calls") {
            options.m_dump_calls = true;
        } else if (arg == "--dump-types") {
            options.m_dump_types = true;
        } else if (arg == "--dump-reflection") {
            options.m_dump_reflection = true;
        } else if (arg == "--dump-hir") {
            options.m_dump_hir = true;
        } else if (arg == "--mir-selftest") {
            options.m_mir_selftest = true;
        } else if (arg == "--dump-mir") {
            options.m_dump_mir = true;
        } else if (arg == "--emit-llvm") {
            options.m_emit_llvm = true;
        } else if (arg == "--build") {
            options.m_build = true;
        } else if (arg == "--keep-ll") {
            options.m_keep_ll = true;
        } else if (arg == "--no-build-steps") {
            options.m_no_steps = true;
        } else if (arg == "--allow-build-steps") {
            options.m_allow_all_steps = true;
        } else if (arg.starts_with("--allow-build-steps=")) {
            std::string_view names = std::string_view(arg).substr(std::string_view("--allow-build-steps=").size());
            while (!names.empty()) {
                const size_t comma = names.find(',');
                if (const std::string_view name = names.substr(0, comma); !name.empty()) options.m_allowed_steps.emplace_back(name);
                names = comma == std::string_view::npos ? std::string_view() : names.substr(comma + 1);
            }
            if (options.m_allowed_steps.empty()) {
                std::cerr << "foolc: --allow-build-steps= needs package names (--allow-build-steps=openssl,zlib), or no '=' for all\n";
                return 2;
            }
        } else if (arg == "-j" || arg == "--jobs" || (arg.starts_with("-j") && arg.size() > 2)) {
            const std::string value = arg.size() > 2 && arg[1] == 'j' ? arg.substr(2) : (i + 1 < argc ? std::string(argv[++i]) : std::string());
            unsigned jobs = 0;
            const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), jobs);
            if (value.empty() || error != std::errc() || end != value.data() + value.size() || jobs < 1 || jobs > 1024) {
                std::cerr << "foolc: " << arg.substr(0, arg.starts_with("--") ? std::string::npos : 2) << " needs a number from 1 to 1024 (build steps run at the same time)\n";
                return 2;
            }
            options.m_jobs = jobs;
        } else if (arg == "-o" && i + 1 < argc) {
            options.m_output = argv[++i];
        } else if (arg == "--clang" && i + 1 < argc) {
            options.m_clang = argv[++i];
        } else if (arg == "--locked") {
            options.m_resolve.m_locked = true;
        } else if (arg == "--update-lock") {
            options.m_resolve.m_update_lock = true;
        } else if (arg == "--show-packages") {
            options.m_show_packages = true;
        } else if (arg == "--graph") {
            options.m_graph = true;
            options.m_project = true;
        } else if (arg == "--expand") {
            options.m_expand = true;
        } else if (arg == "--warn-shadow") {
            options.m_warn_shadow = true;
        } else if (arg == "-Werror") {
            options.m_werror = true;
        } else if (arg == "--cache") {
            options.m_use_cache = true;
        } else if (arg == "--cache-dir" && i + 1 < argc) {
            options.m_use_cache = true;
            options.m_cache_dir = argv[++i];
        } else if (arg == "--bmi-roundtrip") {
            options.m_bmi_roundtrip = true;
        } else if (arg == "--toml-selftest") {
            options.m_toml_selftest = true;
        } else if (arg == "--bmi-selftest") {
            options.m_bmi_selftest = true;
        } else if (arg == "--check-borrow") {
            options.m_check_borrow = true;
        } else if (arg == "-v" || arg == "--verbose") {
            options.m_verbose = true;
        } else if (arg == "-q" || arg == "--quiet") {
            options.m_quiet = true;
        } else if (!arg.empty() && arg[0] == '-') {
            std::cerr << "foolc: unknown option '" << arg << "' (see --help)\n";
            return 2;
        } else {
            options.m_files.emplace_back(arg);
        }
    }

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

    if (options.m_build) {
        if (!target_given) options.m_target = host_target();
        if (options.m_project || options.m_files.size() != 1) {
            std::cerr << "foolc: --build takes exactly one source file, the program's entry: foolc --build main.fl [-I root] -o prog\n";
            return 2;
        }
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

struct CommandLine {
    int m_argc;
    char** m_argv;
};

int run_compiler_on_thread(void* context) {
    const auto* command = static_cast<const CommandLine*>(context);
    return run_compiler(command->m_argc, command->m_argv);
}

} // namespace

/// Every pass recurses over the tree, so the compiler runs on a thread whose stack is large enough for the deepest program the
/// parser accepts (Parser::MAX_NESTING), not on the main thread (1 MiB on Windows, `ulimit -s` elsewhere).
int main(const int argc, char** argv) {
    CommandLine command{argc, argv};
    return fool::platform::run_with_stack(fool::platform::COMPILER_STACK_BYTES, run_compiler_on_thread, &command);
}
