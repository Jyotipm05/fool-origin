//
// Split out of main.cpp.
//

/**
 * @file Check.ixx
 * @brief Checking a module or a single file: symbol table, type checker, the optional borrow checker, the drop pass, and the
 *        dumps the options ask for (calls, types, reflection, HIR, MIR, LLVM IR); a build collects each module's IR instead.
 */

module;

#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

export module fool.driver.check;

import fool.common;
import fool.diagnostics;
import fool.sema;
import fool.modgraph;
import fool.driver.options;

export namespace fool::driver {

/// `FOOL_TIME=1`: how long each phase took, summed over modules, printed to stderr when foolc ends.
void add_phase_time(const char* phase, std::chrono::steady_clock::duration spent);
void print_phase_times();
[[nodiscard]] bool phase_times_on();

/// Times the rest of its scope as `phase` (nothing when FOOL_TIME is not set).
class PhaseTimer {
    const char* m_phase;
    std::chrono::steady_clock::time_point m_start;
    bool m_on;

public:
    explicit PhaseTimer(const char* phase) : m_phase(phase), m_on(phase_times_on()) {
        if (m_on) m_start = std::chrono::steady_clock::now();
    }
    PhaseTimer(const PhaseTimer&) = delete;
    PhaseTimer& operator=(const PhaseTimer&) = delete;
    ~PhaseTimer() {
        if (m_on) add_phase_time(m_phase, std::chrono::steady_clock::now() - m_start);
    }
};

/// A checked module: its symbol table and the checker that holds the results for its function bodies. Both stay alive while
/// later modules are lowered, because a generic function declared here is instantiated from them by the modules that call it.
struct CheckedModule {
    // 1. Member variables FIRST
    std::unique_ptr<fool::SymbolTablePass0> m_table;
    std::unique_ptr<fool::TypeCheckerPass2> m_checker;
};

/// Builds the symbol table of one module (all of its files, filtered to the module's own section), with the modules in `built`
/// as its imports, and runs the type checker over it with strict name resolution, then what the options ask for.
std::unique_ptr<CheckedModule> check_module_group(const fool::ModuleGraphPass1& graph, const fool::ModuleNode& node,
                                                  const fool::ConstTable& overrides, const fool::TargetConfig& target,
                                                  fool::DiagnosticEngine& diag, const Options& options,
                                                  const std::unordered_map<fool::SymbolID, const CheckedModule*>& built);

/// Lex, parse, prune and check one file on its own. A file that imports is checked as `--build` loads it: with the modules
/// it imports (and its `.fo`/`.fl` partner), so calls on their classes are checked too.
void check_single_file(const std::filesystem::path& path, const std::string& source, const fool::TargetConfig& target,
                       fool::DiagnosticEngine& diag, const Options& options);

/// Within one package, two modules under the same prefix (the package's own, or a `#prefix`) may not both export a top-level
/// `pub` name: an importer would meet an ambiguous `shapes::area`. The standard library is not checked.
void check_prefix_uniqueness(const fool::ModuleGraphPass1& graph, const std::unordered_map<fool::SymbolID, const CheckedModule*>& modules,
                             fool::DiagnosticEngine& diag);

/// What would stop `--build` once every module's IR exists (backend problems, `main`, functions `main` reaches that could not
/// be compiled). need_main: a program without `main` is an error (a plain check passes false: the file may be a library).
[[nodiscard]] bool program_problems(const std::vector<ModuleIR>& modules, fool::DiagnosticEngine& diag, std::string& main_symbol,
                                    bool need_main);

/// `-v`: the platform files the target left out, so that no file is dropped without a trace.
void print_skipped_files(const fool::ModuleGraphPass1& graph, const fool::TargetConfig& target);

/// The `.flbmi` cache's hits and misses, unless quiet or the cache is not on disk.
void print_cache_stats(const Options& options);

} // namespace fool::driver
