//
// Split out of Sema/SymbolTable.ixx.
//

/**
 * @file SemaBase.ixx
 * @brief Partition fool.sema:base: the target platform (`TargetConfig`), source file names and privacy units, and the
 *        text of types and expressions for diagnostics.
 */

module;

#if defined(__MINGW64__) || defined(__GNUC__)
#include <cstddef>
#endif
#include <cstdint>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

export module fool.sema:base;

import fool.common;
import fool.diagnostics;
import fool.lexer;
import fool.ast;

export namespace fool {


// =============================================================================================
// Target configuration
// =============================================================================================

/**
 * @struct TargetConfig
 * @brief Platform configuration passed by the compiler build driver flag (--target).
 */
struct TargetConfig {
    // 1. Member variables FIRST on top with 'm_' prefix
    std::string m_os{"linux"};
    std::string m_arch{"x86_64"};
    uint8_t m_pointer_width{64};

    // 2. Constructors in the MIDDLE
    TargetConfig() = default;
    TargetConfig(std::string os, std::string arch, uint8_t ptr_width)
        : m_os(std::move(os)), m_arch(std::move(arch)), m_pointer_width(ptr_width) {}

    // 3. Member functions LAST at the bottom
    /// 'posix' / 'unix' match every POSIX-like OS; any other value must match exactly.
    [[nodiscard]] bool os_matches(std::string_view value) const;
    [[nodiscard]] bool arch_matches(std::string_view value) const;
    /// Is `key` a target a file name may write after `@` (`linux`, `posix`, `x86_64`, `epoll`, ...)?
    [[nodiscard]] static bool is_file_target(std::string_view key);
    /// The known `@target` keys, comma-separated, for messages.
    [[nodiscard]] static std::string file_target_list();
    /// Does the `@target` `key` match this target? (An unknown key matches: the file-name error reports it.)
    [[nodiscard]] bool file_target_matches(std::string_view key) const;
    /// Does this file apply to the target: do all the `@target`s of its name match (`mutex@linux.fex`, `io@posix@x86_64.fl`)?
    [[nodiscard]] bool file_applies(const std::filesystem::path& path) const;
    /// Canonical triple-like text, e.g. `linux-x86_64`.
    [[nodiscard]] std::string to_string() const { return m_os + "-" + m_arch; }
};

/// Renders a type for diagnostics and signature comparison, e.g. `&const Span<u8>`.
std::string type_to_string(const TypeNode* type);
/// The name a program wrote for an overload: `f` of `f(i32)`, `at const` of `at(usize) const`; any other name is itself.
SymbolID overload_base(SymbolID name);
/// An expression as source-like text (`(a + b)`, `x.len()`): how `@type_of(...)` appears in a type's text.
std::string expression_to_string(const ExprNode* expr);

/// A ruleset the compiler knows by itself: `IsSame<T, U>`, `IsInteger<T>`, `IsFloat<T>`, `IsChar<T>`, `IsBool<T>`, `IsPointer<T>` and
/// `Implements<T, Interface>`. A ruleset of the program with the same name wins. Gives the number of its arguments, 0 for any other name.
size_t builtin_ruleset_arity(std::string_view name);

/// A source file name read by the grammar `stem [.part] [@target]... .fo|.fl|.fex` (`http.parse@linux.fl`).
struct SourceFileName {
    std::string m_stem;                    ///< `http`
    std::string m_part;                    ///< `parse`; empty when the file is not a part
    std::vector<std::string> m_targets;    ///< `linux`, in the order written
    std::string m_error;                   ///< why the name breaks the grammar; empty when it does not
};
/// Reads a file name by the grammar (an unknown or repeated `@target` is an error too).
SourceFileName parse_source_file_name(const std::filesystem::path& path);
/// For a name in the old platform style (`file_posix.fl`), the name it now needs (`file@posix.fl`); empty otherwise.
std::string old_platform_file_rename(const std::filesystem::path& path);

/// The privacy unit of a source file: directory, stem and part, without the `@target`s. `a/mutex.fo`, `a/mutex.fl` and
/// `a/mutex@linux.fex` all give `a/mutex`, so they see each other's private declarations; `a/mutex.lock.fl` gives `a/mutex.lock`.
std::string unit_key(std::string_view file);

/// Records the defining file on every declaration of `module` (including inside top-level @if blocks)
/// so diagnostics point at the right file even when several files are analysed together.
void assign_source_file(ModuleAST* module, std::string_view path);

/// Records the module a file belongs to (its full name, see `ModuleGraphPass1::place_in_module`) on the file and on every
/// declaration in it.
void assign_source_module(ModuleAST* module, SymbolID name);

} // namespace fool
