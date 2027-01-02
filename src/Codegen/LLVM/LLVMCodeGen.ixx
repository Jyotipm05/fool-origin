//
// LLVM backend: MIR -> textual LLVM IR.
//

/**
 * @file LLVMCodeGen.ixx
 * @brief MIR v1 to LLVM IR text (`.ll`), which `clang` turns into an object file or an executable.
 * @details The backend writes IR as text on purpose. It needs no LLVM libraries to build `foolc` (only a `clang` to run the
 *          result), it works the same on every host, its output can be diffed in golden tests, and a compiler written in Fool
 *          can produce it with plain string building. A native emitter can later be a second backend over the same MIR.
 *
 *          Every MIR local becomes an `alloca` in the entry block and every read and write a `load` / `store`; `clang -O1`
 *          (`mem2reg`) turns those back into registers. Integer arithmetic wraps and division by zero is undefined, as in C.
 *
 *          What is emitted today: functions over integers, floats, bools and pointers/references to them; locals, arithmetic,
 *          comparisons, conversions and casts between those; `if` / `while` / `for` control flow; calls to Fool functions of
 *          the module and to `@extern("C")` functions; `*p`, `p[i]` and `&x`. A function that uses anything else (classes,
 *          enums, optionals, strings, globals, function values, calls into other modules) is *not emitted*: it is listed with
 *          the reason, and a build refuses to link a module that has any.
 */

module;

#include <string>
#include <vector>

export module fool.llvm;

import fool.common;
import fool.mir;

export namespace fool::llvm {

struct EmitOptions {
    // 1. Member variables FIRST
    std::string m_module_name{"main"};    ///< prefix of every Fool symbol (`<module>.<function>`) when a declaration names no module
    std::string m_target_triple;          ///< written as `target triple` when not empty; otherwise clang uses the host's
    std::string m_target_os;              ///< the target's system (`windows`, `linux`, ...; the driver's --target); empty: the host's
    bool m_release{false};                ///< `@unreachable()` is a promise to the optimizer; otherwise reaching it stops the program
    bool m_null_check{false};             ///< --null-check: test every pointer that becomes a reference
    bool m_debug_info{false};             ///< debug metadata: CodeView on Windows, DWARF elsewhere (lines, functions, locals and their types)
    std::string m_compile_dir;            ///< with debug info: the folder relative source paths start from
    std::string m_std_root;               ///< with debug info: the standard library's folder (absolute); its functions are marked artificial,
                                          ///< so stepping into `for (x in view)` lands in the loop body, not in View::forEachWhile
    int m_init_priority{1000};            ///< `@llvm.global_ctors` priority of `__init_globals` (lower runs first; 0-100 are reserved)
};

/// A function the backend could not emit, and why.
struct SkippedFunction {
    // 1. Member variables FIRST
    std::string m_name;
    std::string m_reason;
    std::string m_symbol;                     ///< its symbol, `<module>.<name>`, as another module would call it
    std::string_view m_code;                  ///< the reason's entry in docs/errors.md (empty: a limit of the backend)
};

/// A function that is in the IR and the functions it calls (symbols as written in the IR, without the `@` and the quotes).
struct EmittedFunction {
    // 1. Member variables FIRST
    std::string m_symbol;
    std::vector<std::string> m_calls;         ///< Fool functions only (sorted, no duplicates): this module's and other modules'
};

struct EmitResult {
    // 1. Member variables FIRST
    std::string m_ir;                         ///< the whole `.ll` file
    std::vector<SkippedFunction> m_skipped;   ///< functions MIR did not lower, or the backend does not support yet
    bool m_has_main{false};                   ///< a `fn main` was emitted, together with the C entry point that calls it
    size_t m_emitted{0};                      ///< how many Fool functions are in the IR
    std::vector<EmittedFunction> m_functions; ///< the emitted functions with their callees: what a build follows from `main`
    std::string m_main_symbol;                ///< the Fool `main` that the C entry point calls (empty without one)
    std::string m_init_symbol;                ///< `<module>.__init_globals` when the module has run-time global initial values
    std::vector<std::string> m_problems;      ///< inconsistencies (an extern declared twice with different types, an unsupported entry type)
};

/// Emits `module` as LLVM IR text.
[[nodiscard]] EmitResult emit(const mir::Module& module, const EmitOptions& options);

}  // namespace fool::llvm
