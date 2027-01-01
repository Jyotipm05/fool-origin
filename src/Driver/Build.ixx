//
// Split out of main.cpp.
//

/**
 * @file Build.ixx
 * @brief `--build`: the `[build.steps]` of the program's projects, then clang turns the modules' IR into an executable
 *        (`-O0` debug, `-O3` release; modules are compiled in parallel chunks, cached with `--cache`, then linked; `--lto`
 *        adds ThinLTO).
 */

module;

#include <filesystem>
#include <vector>

export module fool.driver.build;

import fool.diagnostics;
import fool.sema;
import fool.modgraph;
import fool.manifest;
import fool.driver.options;

export namespace fool::driver {

/// Runs the `[build.steps]` and gathers the `[link]` of the project the entry file belongs to and of its dependencies (a package
/// is built before the projects that use it). Each package is the folder version resolution chose, the one `@pack:` imports
/// compile from (an `overwrite.toml` `path` included); a package resolution does not cover is looked up as the graph looks up
/// an undeclared one. A package that could not be resolved was reported by the resolution and runs nothing.
bool run_project_build_steps(const fool::ModuleGraphPass1& graph, const Options& options, const std::filesystem::path& entry,
                             fool::DiagnosticEngine& diag, fool::LinkConfig& link);

/// Checks that the program can be built (one `main`, everything it reaches emitted), writes each module's IR next to the output
/// and lets clang compile and link them. Reports why it cannot, and returns success.
bool build_program(const Options& options, const std::filesystem::path& source, const std::vector<ModuleIR>& modules,
                   const fool::LinkConfig& link, fool::DiagnosticEngine& diag);

} // namespace fool::driver
