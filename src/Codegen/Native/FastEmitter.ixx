//
// Native backend (planned): MIR -> machine code -> object file, with no LLVM.
//

/**
 * @file FastEmitter.ixx
 * @brief Placeholder for the native backend (docs/roadmap.md section 3, step 6). NOT part of the build: add it to
 *        CMakeLists.txt (FILE_SET CXX_MODULES, and FastEmitter.cpp to the sources) when work on it starts.
 * @details The plan: a second backend over the same MIR as `fool.llvm`, for fast debug builds; LLVM stays for release builds.
 *          MIR -> x86-64 / AArch64 instructions -> a COFF / ELF / Mach-O object that the system linker (or `lld`) links with
 *          the objects of the other modules. It is meant to be written in Fool once the compiler hosts itself; this interface
 *          fixes the shape it should have so that the driver can choose a backend per build (`--build` debug: native,
 *          `--release`: LLVM) without other changes.
 *
 *          Order of work, each step testable on its own:
 *          1. Object writer: sections, symbols and relocations for one format (COFF on Windows first, as CI builds there).
 *          2. Instruction encoder for x86-64: the subset MIR needs (moves, integer arithmetic, compares, jumps, calls).
 *          3. Lowering of MIR: every local in a stack slot (as the LLVM backend's `alloca`s), the platform calling convention,
 *             then the same `SkippedFunction` reporting as `fool.llvm` for what is not supported yet.
 *          4. ELF and Mach-O, then AArch64.
 *          5. A simple register allocator (linear scan) once the output is correct.
 */

module;

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

export module fool.fastemitter;

import fool.mir;

export namespace fool::native {

/// The machine the code is for.
enum class Arch : std::uint8_t { X86_64, AArch64 };

/// The object file format, which follows the target OS (COFF: Windows, ELF: Linux and the BSDs, Mach-O: macOS).
enum class ObjectFormat : std::uint8_t { Coff, Elf, MachO };

struct EmitOptions {
    // 1. Member variables FIRST
    std::string m_module_name{"main"};    ///< prefix of every Fool symbol (`<module>.<function>`), as in `fool::llvm::EmitOptions`
    Arch m_arch{Arch::X86_64};
    ObjectFormat m_format{ObjectFormat::Coff};
    int m_init_priority{1000};            ///< order of the module's `__init_globals` before `main` (lower runs first)
};

/// A function the backend could not emit, and why (as `fool::llvm::SkippedFunction`).
struct SkippedFunction {
    // 1. Member variables FIRST
    std::string m_name;
    std::string m_reason;
    std::string m_symbol;
};

struct EmitResult {
    // 1. Member variables FIRST
    std::vector<std::uint8_t> m_object;       ///< the whole object file, ready to be written and linked
    std::vector<SkippedFunction> m_skipped;   ///< functions the backend does not support yet; a build refuses to link with any
    bool m_has_main{false};                   ///< a `fn main` was emitted, together with the C entry point that calls it
    size_t m_emitted{0};                      ///< how many Fool functions are in the object
    std::vector<std::string> m_problems;      ///< inconsistencies found while emitting
};

/// Emits `module` as an object file. Not implemented yet: every function is reported as skipped.
[[nodiscard]] EmitResult emit(const mir::Module& module, const EmitOptions& options);

} // namespace fool::native
