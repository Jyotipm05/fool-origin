//
// Split out of main.cpp.
//

/**
 * @file Check.cpp
 * @brief The per-module pipeline of every mode (check, drop pass, HIR, MIR, LLVM IR) and the debug dumps.
 */

module;

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <system_error>
#include <unordered_map>
#include <vector>

module fool.driver.check;

import fool.common;
import fool.diagnostics;
import fool.ast;
import fool.parser;
import fool.macros;
import fool.sema;
import fool.modgraph;
import fool.borrow;
import fool.hir;
import fool.mir;
import fool.llvm;
import fool.bmi;
import fool.driver.options;

namespace fool::driver {

namespace {

namespace fs = std::filesystem;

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
        if (fast_cast<const fool::IntegerLiteralExpr*>(e)) return "int";
        if (fast_cast<const fool::FloatLiteralExpr*>(e)) return "float";
        if (fast_cast<const fool::StringLiteralExpr*>(e)) return "string";
        if (fast_cast<const fool::BooleanLiteralExpr*>(e)) return "bool";
        if (fast_cast<const fool::NullLiteralExpr*>(e)) return "null";
        if (fast_cast<const fool::LambdaExpr*>(e)) return "lambda";
        if (fast_cast<const fool::MatchExpr*>(e)) return "match";
        if (fast_cast<const fool::IdentifierExpr*>(e)) return "ident";
        if (fast_cast<const fool::PathExpr*>(e)) return "path";
        if (fast_cast<const fool::UnaryExpr*>(e)) return "unary";
        if (fast_cast<const fool::BinaryExpr*>(e)) return "binary";
        if (fast_cast<const fool::CastExpr*>(e)) return "cast";
        if (fast_cast<const fool::MemberExpr*>(e)) return "member";
        if (fast_cast<const fool::IndexExpr*>(e)) return "index";
        if (fast_cast<const fool::CallExpr*>(e)) return "call";
        if (fast_cast<const fool::IntrinsicCallExpr*>(e)) return "intrinsic";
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
                                std::span<const fool::hir::ModuleContext> imported = {}, bool contracts = true) {
    fool::hir::Module module = fool::hir::lower_module(checker, pass0, imported, contracts);
    for (const fool::hir::Diagnostic& error : module.m_errors) diag.error(error.m_span, error.m_code, error.m_message);
    return module;
}

/// HIR -> MIR for the checked module, verified: a verifier failure is a compiler bug and is reported as an error.
std::string build_mir(const fool::TypeCheckerPass2& checker, const fool::SymbolTablePass0& pass0, fool::DiagnosticEngine& diag,
                      std::span<const fool::hir::ModuleContext> imported = {}) {
    const fool::mir::Module module = fool::mir::lower(lower_checked(checker, pass0, diag, imported));
    for (const std::string& problem : fool::mir::verify(module)) diag.error(fool::SourceSpan{}, "L0004", "internal error: invalid MIR: " + problem);
    return fool::mir::dump(module);
}

/// HIR -> MIR -> LLVM IR for the checked module. A verifier failure is a compiler bug and is reported as an error.
fool::llvm::EmitResult emit_llvm(const fool::TypeCheckerPass2& checker, const fool::SymbolTablePass0& pass0, fool::DiagnosticEngine& diag,
                                 const std::string& module_name, std::span<const fool::hir::ModuleContext> imported = {},
                                 int init_priority = 1000, bool release = false, std::string_view target_os = {}, bool debug_info = false,
                                 const std::filesystem::path& std_root = {}, bool null_check = false) {
    const fool::mir::Module module = fool::mir::lower(lower_checked(checker, pass0, diag, imported, !release));
    for (const std::string& problem : fool::mir::verify(module)) diag.error(fool::SourceSpan{}, "L0005", "internal error: invalid MIR: " + problem);
    fool::llvm::EmitOptions emit_options;
    emit_options.m_module_name = module_name;
    emit_options.m_init_priority = init_priority;
    emit_options.m_release = release;
    emit_options.m_null_check = null_check;
    emit_options.m_target_os = target_os;
    emit_options.m_debug_info = debug_info;
    if (debug_info) {
        std::error_code ignored;
        emit_options.m_compile_dir = std::filesystem::current_path(ignored).string();
        if (!std_root.empty()) {
            std::string root = std::filesystem::absolute(std_root, ignored).lexically_normal().generic_string();
            std::ranges::transform(root, root.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (!root.ends_with('/')) root += '/';
            emit_options.m_std_root = std::move(root);
        }
    }
    return fool::llvm::emit(module, emit_options);
}

/// Whether a file imports anything (also inside top-level `@if` blocks).
bool has_imports(const std::vector<fool::DeclNode*>& decls) {
    for (fool::DeclNode* decl : decls) {
        if (fast_cast<fool::ImportDeclNode*>(decl) != nullptr) return true;
        if (auto* block = fast_cast<fool::ConditionalDeclBlock*>(decl)) {
            for (const fool::ConditionalDeclBranch& branch : block->m_branches) {
                if (has_imports(branch.m_declarations)) return true;
            }
        }
    }
    return false;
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

} // namespace

/// What would stop `--build` once the modules' IR exists: problems of the backend, a missing or second `main`, and functions
/// that `main` reaches but that could not be compiled (with their reason). A plain check runs this too (need_main = false: a
/// file without `main` is a library), so a check that passes means the build gets as far as clang.
bool program_problems(const std::vector<ModuleIR>& modules, fool::DiagnosticEngine& diag, std::string& main_symbol, bool need_main) {
    size_t mains = 0;
    for (const ModuleIR& module : modules) {
        for (const std::string& problem : module.m_result.m_problems) diag.error(fool::SourceSpan{}, "L0002", "cannot build: " + problem);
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
                diag.error(fool::SourceSpan{}, fn.m_code.empty() ? std::string_view("L0002") : fn.m_code, "cannot build: 'fn main()' cannot be compiled to LLVM yet: " + fn.m_reason);
                return false;
            }
        }
        if (!need_main) return true;
        diag.error(fool::SourceSpan{}, "L0002", "cannot build: the program has no 'fn main()' (it takes no parameters and returns nothing or i32)");
        return false;
    }
    if (mains > 1) {
        diag.error(fool::SourceSpan{}, "L0002", "cannot build: " + std::to_string(mains) + " modules of the program define 'fn main()'");
        return false;
    }
    const std::vector<std::string> problems = unreachable_problems(modules, main_symbol);
    for (const std::string& problem : problems) diag.error(fool::SourceSpan{}, "L0002", "cannot build: " + problem);
    return problems.empty();
}

namespace {

/// `foolc file.fl` for a file that imports: the file's module is loaded with everything it imports, as `--build` does (without
/// its build steps), the imported modules are checked first, then the file's module with the options asked for.
void check_file_with_imports(const fs::path& path, fool::DiagnosticEngine& diag, const Options& options) {
    fool::Arena arena;
    fool::ModuleGraphPass1 graph(arena, diag, options.m_target);
    for (const fs::path& root : options.m_roots) graph.add_search_path(root);
    graph.set_cache(options.m_cache.get());
    graph.set_std_root(options.m_std_root);
    graph.set_prelude(options.m_prelude);
    graph.set_resolve_options(options.m_resolve);
    {
        std::error_code ignored;
        graph.add_project(graph.project_dir_of(fs::absolute(path, ignored).parent_path()));
    }
    graph.index_search_paths();
    if (options.m_show_packages) std::cout << graph.describe_projects();
    // The unit's main files (`file.fo`, `file.fl` for `file@posix.fl`); a part (`m.p.fl`) is checked without them.
    if (const fool::SourceFileName name = fool::parse_source_file_name(path); name.m_error.empty() && name.m_part.empty()) {
        for (const char* extension : {".fo", ".fl"}) {
            const fs::path partner = path.parent_path() / (name.m_stem + extension);
            std::error_code ignored;
            if (!fs::equivalent(partner, path, ignored) && fs::exists(partner, ignored)) graph.add_source_file(partner);
        }
    }
    bool graph_ok = true;
    {
        const PhaseTimer phase("load + parse");
        graph.add_source_file(path);
        graph_ok = !diag.has_errors();
        graph_ok = graph.resolve_imports() && graph_ok;
    }
    {
        const PhaseTimer phase("macros + order");
        graph_ok = graph.expand_macros() && graph_ok;
        graph_ok = graph.sort_topological() && graph_ok;
    }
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
    // A plain check also compiles each module to LLVM IR (without debug info, nothing written) and asks what `--build` asks
    // (program_problems), so that a check that passes is a build that gets as far as clang.
    const bool plain = !options.m_dump_hir && !options.m_dump_mir && !options.m_emit_llvm && options.m_ir_sink == nullptr;
    std::vector<ModuleIR> program;
    Options entry_options = options;
    Options quiet = options;
    quiet.m_dump_calls = quiet.m_dump_types = quiet.m_dump_reflection = false;
    quiet.m_dump_hir = quiet.m_dump_mir = quiet.m_emit_llvm = false;
    quiet.m_ir_sink = plain ? &program : nullptr;
    if (plain) {
        entry_options.m_ir_sink = &program;
        entry_options.m_debug_info = quiet.m_debug_info = 0;
    }
    std::vector<std::unique_ptr<CheckedModule>> owned;
    std::unordered_map<fool::SymbolID, const CheckedModule*> built;
    for (fool::SymbolID id : graph.get_compilation_order()) {
        if (!needed.contains(id)) continue;
        const bool is_entry = id == entry_module->m_name;
        owned.push_back(check_module_group(graph, *graph.get_module(id), {}, options.m_target, diag, is_entry ? entry_options : quiet, built));
        built[id] = owned.back().get();
        if (diag.has_errors()) return;
    }
    if (plain) {
        std::string main_symbol;
        (void)program_problems(program, diag, main_symbol, false);
    }
}

} // namespace

namespace {
std::vector<std::pair<const char*, std::chrono::steady_clock::duration>> g_phase_times;   // in first-seen order
}

bool phase_times_on() {
    static const bool on = [] {
#ifdef _MSC_VER
        char* env = nullptr;
        size_t size = 0;
        const bool set = _dupenv_s(&env, &size, "FOOL_TIME") == 0 && env != nullptr && *env != '\0' && *env != '0';
        std::free(env);
        return set;
#else
        const char* env = std::getenv("FOOL_TIME");
        return env != nullptr && *env != '\0' && *env != '0';
#endif
    }();
    return on;
}

void add_phase_time(const char* phase, std::chrono::steady_clock::duration spent) {
    for (auto& [name, total] : g_phase_times) {
        if (std::string_view(name) == phase) {
            total += spent;
            return;
        }
    }
    g_phase_times.emplace_back(phase, spent);
}

void print_phase_times() {
    if (!phase_times_on()) return;
    for (const auto& [name, total] : g_phase_times) {
        std::fprintf(stderr, "foolc time: %-22s %8.1f ms\n", name, std::chrono::duration<double, std::milli>(total).count());
    }
}

std::unique_ptr<CheckedModule> check_module_group(const fool::ModuleGraphPass1& graph, const fool::ModuleNode& node,
                                                  const fool::ConstTable& overrides, const fool::TargetConfig& target,
                                                  fool::DiagnosticEngine& diag, const Options& options,
                                                  const std::unordered_map<fool::SymbolID, const CheckedModule*>& built) {
    std::optional<PhaseTimer> phase(std::in_place, "symbols + imports");
    auto table = std::make_unique<fool::SymbolTablePass0>(target, diag);
    const auto package = graph.module_packages().find(node.m_name);
    table->set_packages(&graph.module_packages(), package != graph.module_packages().end() ? package->second : std::string());
    table->define_facts(graph.package_facts(node));   // first: a `#params` default may read them
    table->define_parameters(node.m_parameters, overrides);
    table->define_options(graph.option_constants(node));
    for (const fool::ModuleFile& file : node.m_files) {
        table->collect_declarations(file.m_ast, node.m_name);
    }
    table->resolve_inherited_receivers();
    for (fool::FunctionDeclNode* fn : table->inherit_contracts()) fool::Parser::apply_contracts(fn, table->synthesized(), diag);
    for (fool::ImportDeclNode* imp : table->import_declarations()) {
        const fool::ResolvedImport* resolved = graph.resolved_import(imp);
        if (resolved == nullptr) continue;   // did not resolve: the graph already reported it
        for (const fool::ResolvedImportTarget& target_module : resolved->m_targets) {
            auto it = built.find(target_module.m_module);
            table->add_import(imp, target_module.m_module, it != built.end() ? it->second->m_table.get() : nullptr, target_module.m_units,
                              graph.import_prefix(imp->m_file, target_module.m_module));
        }
    }
    table->apply_uses();
    table->evaluate_deferred_constants();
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
    {
        // the `[checks]` of the package this module belongs to (its own code only), then the command line over them
        fool::CheckLevels checks;
        if (!node.m_files.empty()) checks = graph.manifest_for(graph.project_dir_of(node.m_files.front().m_path.parent_path())).m_checks;
        checks.add(options.m_checks);
        checker.set_checks(std::move(checks));
    }
    phase.emplace("type check");
    const bool checked_ok = checker.check_module();
    phase.emplace("borrow check");
    if (checked_ok && options.m_check_borrow) fool::BorrowCheckerPass(*table, diag).check_module();
    phase.emplace("lower + emit IR");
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
        fool::llvm::EmitResult result = emit_llvm(checker, *table, diag, name, imported, 1000 + static_cast<int>(options.m_ir_sink->size()), options.m_release, options.m_target.m_os,
                                                        options.wants_debug_info(true), options.m_std_root, options.m_null_check);
        if (!diag.has_errors()) options.m_ir_sink->push_back({std::move(name), std::move(result)});
    }
    if (options.m_emit_llvm && !diag.has_errors()) {
        const fool::llvm::EmitResult result = emit_llvm(checker, *table, diag, std::string(fool::StringInterner::get().resolve(node.m_name)), imported, 1000, options.m_release, options.m_target.m_os,
                                                        options.wants_debug_info(false), options.m_std_root, options.m_null_check);
        if (!diag.has_errors()) {
            std::cout << "module " << fool::StringInterner::get().resolve(node.m_name) << " llvm:\n" << result.m_ir;
        }
    }
    checked->m_table = std::move(table);
    return checked;
}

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
                case fool::ConstValue::Kind::Int: out.m_kind = fool::MacroValue::Kind::Int; out.m_int = value->m_int; out.m_unsigned = value->m_unsigned; break;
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
    bool uses_prelude = false;
    {
        // The file's module is its folder, as in project mode; only the folder's place is looked up, no other file is read.
        fool::ModuleGraphPass1 graph(arena, diag, target);
        graph.set_std_root(options.m_std_root);
        graph.place_in_module(module, path);
        std::error_code ignored;
        uses_prelude = options.m_prelude || graph.manifest_for(graph.project_dir_of(fs::absolute(path, ignored).parent_path())).m_prelude;
    }
    if (diag.has_errors()) return; // do not run semantic checks on a broken tree
    // A platform file for another target (`ffi@darwin.fex` checked for linux) is checked alone: its target-gated externs are
    // pruned, so with its imports loaded its calls would look undeclared.
    // With the prelude on, the file imports `@std:prelude` too, so it is checked with its imports.
    if ((uses_prelude || has_imports(module->m_declarations)) && target.file_applies(path)) {
        check_file_with_imports(path, diag, options);
        return;
    }

    fool::SymbolTablePass0 pass0(target, diag);
    pass0.define_parameters(module->m_parameters);
    pass0.collect_declarations(module);
    pass0.resolve_inherited_receivers();
    for (fool::FunctionDeclNode* fn : pass0.inherit_contracts()) fool::Parser::apply_contracts(fn, pass0.synthesized(), diag);
    pass0.evaluate_deferred_constants();

    fool::TypeCheckerPass2 checker(pass0, diag);
    // A `.fo` alone is a whole program (or a module with nothing to import): a name that resolves nowhere is an error, as in a
    // module with imports. A `.fl` or `.fex` alone is a part of a module whose imports are in its `.fo`, so its names are not known.
    checker.set_strict_names(path.extension() == ".fo" && target.file_applies(path));
    checker.set_warn_shadow(options.m_warn_shadow);
    checker.set_checks(options.m_checks);
    if (checker.check_module() && options.m_check_borrow) fool::BorrowCheckerPass(pass0, diag).check_module();
    if (options.m_dump_calls && !diag.has_errors()) dump_resolved_calls(checker);
    if (options.m_dump_types && !diag.has_errors()) dump_expression_types(checker);
    if (options.m_dump_reflection && !diag.has_errors()) std::cout << checker.reflection_report();
    if (options.m_dump_hir && !diag.has_errors()) std::cout << fool::hir::dump(lower_checked(checker, pass0, diag));
    // A plain check also compiles the module to LLVM IR (the drop pass, use after move, ..., runs on the way) and asks what
    // `--build` asks (program_problems), so that a check that passes is a build that gets as far as clang.
    if (!diag.has_errors() && !options.m_dump_hir && !options.m_dump_mir && !options.m_emit_llvm) {
        std::vector<ModuleIR> program(1);
        program[0].m_name = std::string(fool::StringInterner::get().resolve(module->m_module_name));
        program[0].m_result = emit_llvm(checker, pass0, diag, program[0].m_name, {}, 1000, options.m_release, options.m_target.m_os, false, {}, options.m_null_check);
        std::string main_symbol;
        if (!diag.has_errors()) (void)program_problems(program, diag, main_symbol, false);
    }
    if (options.m_dump_mir && !diag.has_errors()) std::cout << build_mir(checker, pass0, diag);
    if (options.m_emit_llvm && !diag.has_errors()) {
        const fool::llvm::EmitResult result = emit_llvm(checker, pass0, diag, std::string(fool::StringInterner::get().resolve(module->m_module_name)), {}, 1000, options.m_release, options.m_target.m_os,
                                                        options.wants_debug_info(false), options.m_std_root, options.m_null_check);
        if (!diag.has_errors()) std::cout << result.m_ir;
    }
}

void check_prefix_uniqueness(const fool::ModuleGraphPass1& graph, const std::unordered_map<fool::SymbolID, const CheckedModule*>& modules,
                             fool::DiagnosticEngine& diag) {
    struct First { std::string m_module; const fool::DeclNode* m_decl; };
    std::map<std::string, std::map<fool::SymbolID, First>> groups;   // "package|prefix" -> name -> its first module
    std::vector<std::pair<std::string, fool::SymbolID>> order;
    for (const auto& [id, checked] : modules) order.emplace_back(std::string(fool::StringInterner::get().resolve(id)), id);
    std::ranges::sort(order);   // a stable report, whatever the map's order
    for (const auto& [text, id] : order) {
        const CheckedModule* checked = modules.at(id);
        if (checked == nullptr || checked->m_table == nullptr) continue;
        const auto package = graph.module_packages().find(id);
        if (package == graph.module_packages().end() || package->second == "std") continue;
        const std::string owner = text.substr(0, text.find('['));   // a part belongs to its module
        const fool::SymbolID prefix = checked->m_table->module_prefix();
        const std::string prefix_text = prefix == fool::INVALID_SYMBOL_ID ? "" : std::string(fool::StringInterner::get().resolve(prefix));
        auto& names = groups[package->second + "|" + prefix_text];
        for (const auto& [name, decl] : checked->m_table->public_names()) {
            const auto [first, fresh] = names.try_emplace(name, First{owner, decl});
            if (fresh || first->second.m_module == owner) continue;
            const std::string spelled(fool::StringInterner::get().resolve(name));
            const std::string under = prefix_text.empty() ? "of its package" : "under the prefix '" + prefix_text + "'";
            diag.set_current_file(std::string(decl->m_file));
            diag.error(decl->m_span, "L0006", "'" + spelled + "' is exported by two modules " + under + ": '" + first->second.m_module + "' and '" + owner +
                                     "'; an importer would not know which one it names, so rename one or give a module its own '#prefix'");
            diag.set_current_file(std::string(first->second.m_decl->m_file));
            diag.note(first->second.m_decl->m_span, "'" + spelled + "' of '" + first->second.m_module + "' is declared here");
        }
    }
}

void print_skipped_files(const fool::ModuleGraphPass1& graph, const fool::TargetConfig& target) {
    for (const std::string& file : graph.skipped_files()) {
        std::cout << "foolc: skipped '" << file << "': its @targets do not match " << target.to_string() << "\n";
    }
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

} // namespace fool::driver
