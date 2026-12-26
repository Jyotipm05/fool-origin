/**
 * @file IRMerge.ixx
 * @brief Merging the textual LLVM IR of several modules into one module, so that one clang run (one cc1) compiles them all.
 */

module;

#include <optional>
#include <string>
#include <string_view>
#include <vector>

export module fool.driver.irmerge;

export namespace fool::driver {

/// One module made of the IR the emitter wrote for `modules`: types, comdats and declarations once, each `linkonce_odr`
/// instance once (the first), the private and internal symbols renamed where two modules use the same name, an `external`
/// global dropped where a module defines it, and every module's `@llvm.global_ctors` entry in one array. Returns nothing for
/// IR it does not understand, or when two modules define the same symbol, and the modules are then compiled one by one.
std::optional<std::string> merge_ir(const std::vector<std::string_view>& modules);

} // namespace fool::driver
