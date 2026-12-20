//
// Native backend (planned): MIR -> machine code -> object file, with no LLVM.
//

/**
 * @file FastEmitter.cpp
 * @brief Placeholder implementation of `fool.fastemitter`; NOT part of the build (see FastEmitter.ixx for the plan).
 */

module;

#include <string>

module fool.fastemitter;

import fool.mir;

namespace fool::native {

EmitResult emit(const mir::Module& module, const EmitOptions& options) {
    EmitResult result;
    for (const mir::Function& fn : module.m_functions) {
        result.m_skipped.push_back({fn.m_name, "the native backend is not implemented yet; build with LLVM", options.m_module_name + "." + fn.m_name});
    }
    return result;
}

} // namespace fool::native
