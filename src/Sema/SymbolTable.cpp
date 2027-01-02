//
// Created by jmbab on 05-11-2026.
//

/**
 * @file SymbolTable.cpp
 * @brief Pass 0: target configuration, @target pruning, top-level @if selection, symbol collection.
 */

module;

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <memory>
#include <ranges>
#include <set>
#include <unordered_map>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

module fool.sema;

namespace fool {

namespace {

std::string_view text_of(SymbolID id) { return StringInterner::get().resolve(id); }

/// Whether any branch holds an `#import` line, directly or in a nested `@if` block.
bool holds_import(const std::vector<ConditionalDeclBranch>& branches) {
    return std::ranges::any_of(branches, [](const ConditionalDeclBranch& branch) {
        return std::ranges::any_of(branch.m_declarations, [](const DeclNode* decl) {
            if (fast_cast<const ImportDeclNode*>(decl) != nullptr) return true;
            const auto* block = fast_cast<const ConditionalDeclBlock*>(decl);
            return block != nullptr && holds_import(block->m_branches);
        });
    });
}

std::string_view last_segment(std::string_view module_path) {
    const size_t pos = module_path.rfind(':');
    return pos == std::string_view::npos ? module_path : module_path.substr(pos + 1);
}

} // namespace

// ---------------------------------------------------------------------------------------------
// TargetConfig
// ---------------------------------------------------------------------------------------------

bool TargetConfig::os_matches(std::string_view value) const {
    if (value == m_os || (value == "macos" && m_os == "darwin")) return true;   // fool.toml's name for it
    if (value == "posix" || value == "unix") {
        return m_os == "linux" || m_os == "darwin" || m_os == "freebsd" || m_os == "openbsd" ||
               m_os == "netbsd" || m_os == "android";
    }
    return false;
}

bool TargetConfig::arch_matches(std::string_view value) const { return value == m_arch; }

namespace {

/// The `@target` keys of file names. An operating system or architecture matches when the target's is the same; `posix` / `unix`
/// match every POSIX-like system; a backend matches the systems that have it.
constexpr std::string_view FILE_OS_TARGETS[] = {"linux", "darwin", "windows", "wasi", "freebsd", "openbsd", "netbsd", "android"};
constexpr std::string_view FILE_ARCH_TARGETS[] = {"x86_64", "aarch64", "arm", "i686", "riscv64", "wasm32"};
constexpr std::string_view FILE_OTHER_TARGETS[] = {"posix", "unix", "macos", "epoll", "kqueue", "iocp", "wasm"};

bool is_name_piece(std::string_view text) {
    return !text.empty() && std::ranges::all_of(text, [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; });
}

} // namespace

bool TargetConfig::is_file_target(std::string_view key) {
    return std::ranges::find(FILE_OS_TARGETS, key) != std::end(FILE_OS_TARGETS) ||
           std::ranges::find(FILE_ARCH_TARGETS, key) != std::end(FILE_ARCH_TARGETS) ||
           std::ranges::find(FILE_OTHER_TARGETS, key) != std::end(FILE_OTHER_TARGETS);
}

std::string TargetConfig::file_target_list() {
    std::string out;
    const auto add = [&out](std::span<const std::string_view> keys) {
        for (std::string_view key : keys) out += (out.empty() ? "" : ", ") + std::string(key);
    };
    add(FILE_OS_TARGETS);
    add(FILE_OTHER_TARGETS);
    add(FILE_ARCH_TARGETS);
    return out;
}

bool TargetConfig::file_target_matches(std::string_view key) const {
    if (key == "posix" || key == "unix") return os_matches("posix");
    if (key == "macos") return os_matches(key);
    if (key == "epoll") return m_os == "linux" || m_os == "android";
    if (key == "kqueue") return m_os == "darwin" || m_os == "freebsd" || m_os == "openbsd" || m_os == "netbsd";
    if (key == "iocp") return m_os == "windows";
    if (key == "wasm") return m_arch == "wasm32";
    if (std::ranges::find(FILE_OS_TARGETS, key) != std::end(FILE_OS_TARGETS)) return m_os == key;
    if (std::ranges::find(FILE_ARCH_TARGETS, key) != std::end(FILE_ARCH_TARGETS)) return m_arch == key;
    return true;   // unknown: the file is loaded so that the file-name error is reported
}

bool TargetConfig::file_applies(const std::filesystem::path& path) const {
    const SourceFileName name = parse_source_file_name(path);
    return std::ranges::all_of(name.m_targets, [&](const std::string& key) { return file_target_matches(key); });
}

SourceFileName parse_source_file_name(const std::filesystem::path& path) {
    SourceFileName out;
    const std::string file = path.filename().string();
    const std::string grammar = "a source file is named 'stem[.part][@target]...' plus '.fo', '.fl' or '.fex' (as in 'http.fl', "
                                "'http.parse.fl', 'file@posix.fl')";
    const std::string name = path.stem().string();
    const size_t at = name.find('@');
    const std::string base = name.substr(0, at);
    const size_t dot = base.find('.');
    out.m_stem = base.substr(0, dot);
    if (dot != std::string::npos) out.m_part = base.substr(dot + 1);
    if (at != std::string::npos) {
        std::string_view rest = std::string_view(name).substr(at + 1);
        for (;;) {
            const size_t next = rest.find('@');
            out.m_targets.emplace_back(rest.substr(0, next));
            if (next == std::string_view::npos) break;
            rest = rest.substr(next + 1);
        }
    }
    if (!is_name_piece(out.m_stem) || (dot != std::string::npos && !is_name_piece(out.m_part))) {
        const bool two_parts = out.m_part.find('.') != std::string::npos;
        out.m_error = "'" + file + "' does not follow the file-name grammar" +
                      (two_parts ? std::string(": a file has at most one part") : std::string()) + "; " + grammar;
        return out;
    }
    std::set<std::string_view> seen;
    for (const std::string& target : out.m_targets) {
        if (target.empty()) {
            out.m_error = "'" + file + "' has an empty '@target'; " + grammar;
        } else if (!TargetConfig::is_file_target(target)) {
            out.m_error = "'" + file + "': unknown target '@" + target + "' (known targets: " + TargetConfig::file_target_list() + ")";
        } else if (!seen.insert(target).second) {
            out.m_error = "'" + file + "' names the target '@" + target + "' twice";
        }
        if (!out.m_error.empty()) return out;
    }
    return out;
}

std::string old_platform_file_rename(const std::filesystem::path& path) {
    const std::string stem = path.stem().string();
    if (stem.find('@') != std::string::npos || stem.find('.') != std::string::npos) return {};
    const size_t underscore = stem.rfind('_');
    if (underscore == std::string::npos || underscore == 0) return {};
    const std::string_view suffix = std::string_view(stem).substr(underscore + 1);
    for (std::string_view platform : {"linux", "epoll", "darwin", "kqueue", "windows", "iocp", "posix", "wasi", "wasm"}) {
        if (suffix == platform) return stem.substr(0, underscore) + "@" + std::string(suffix) + path.extension().string();
    }
    return {};
}

// ---------------------------------------------------------------------------------------------
// type_to_string
// ---------------------------------------------------------------------------------------------

size_t builtin_ruleset_arity(std::string_view name) {
    if (name == "IsSame" || name == "Implements") return 2;
    if (name == "IsInteger" || name == "IsFloat" || name == "IsChar" || name == "IsBool" || name == "IsPointer") return 1;
    return 0;
}

std::string expression_to_string(const ExprNode* expr) {
    if (expr == nullptr) return "";
    if (const auto* id = fast_cast<const IdentifierExpr*>(expr)) return std::string(text_of(id->m_identifier));
    if (const auto* path = fast_cast<const PathExpr*>(expr)) {
        return join(path->m_segments, "::", [](SymbolID segment) { return std::string(text_of(segment)); });
    }
    if (const auto* integer = fast_cast<const IntegerLiteralExpr*>(expr)) return std::to_string(integer->m_value);
    if (const auto* real = fast_cast<const FloatLiteralExpr*>(expr)) return std::to_string(real->m_value);
    if (const auto* boolean = fast_cast<const BooleanLiteralExpr*>(expr)) return boolean->m_value ? "true" : "false";
    if (const auto* text = fast_cast<const StringLiteralExpr*>(expr)) return std::string(text->m_value);
    if (fast_cast<const NullLiteralExpr*>(expr) != nullptr) return "null";
    if (const auto* unary = fast_cast<const UnaryExpr*>(expr)) return std::string(token_kind_to_str(unary->m_op)) + expression_to_string(unary->m_operand);
    if (const auto* binary = fast_cast<const BinaryExpr*>(expr)) {
        return "(" + expression_to_string(binary->m_lhs) + " " + token_kind_to_str(binary->m_op) + " " + expression_to_string(binary->m_rhs) + ")";
    }
    if (const auto* member = fast_cast<const MemberExpr*>(expr)) return expression_to_string(member->m_object) + "." + std::string(text_of(member->m_member));
    if (const auto* index = fast_cast<const IndexExpr*>(expr)) return expression_to_string(index->m_base) + "[" + expression_to_string(index->m_index) + "]";
    if (const auto* call = fast_cast<const CallExpr*>(expr)) {
        return expression_to_string(call->m_callee) + "(" + join(call->m_args, ", ", [](const CallArg& arg) {
            return (arg.m_label != INVALID_SYMBOL_ID ? std::string(text_of(arg.m_label)) + ": " : std::string()) + expression_to_string(arg.m_expr);
        }) + ")";
    }
    if (const auto* cast = fast_cast<const CastExpr*>(expr)) return expression_to_string(cast->m_operand) + " as " + type_to_string(cast->m_target);
    if (const auto* intrinsic = fast_cast<const IntrinsicCallExpr*>(expr)) {
        std::string out = "@" + std::string(text_of(intrinsic->m_name));
        if (intrinsic->m_type != nullptr) out += "<" + type_to_string(intrinsic->m_type) + ">";
        return out + "(" + join(intrinsic->m_args, ", ", [](const ExprNode* arg) { return expression_to_string(arg); }) + ")";
    }
    return "<expression>";
}

SymbolID overload_base(SymbolID name) {
    const std::string_view text = StringInterner::get().resolve(name);
    const size_t open = text.find('(', text.starts_with("operator()") ? 10 : 0);   // `operator()` has parentheses of its own
    const size_t close = text.rfind(')');
    if (open == std::string_view::npos || close == std::string_view::npos || close < open) return name;
    return StringInterner::get().intern(std::string(text.substr(0, open)) + std::string(text.substr(close + 1)));
}

namespace {

/// The parameter types of an overload, as its name shows them: `(i32, &const String)`.
std::string parameter_key(const FunctionDeclNode* fn) {
    std::string key = "(";
    for (size_t i = 0; i < fn->m_params.size(); ++i) {
        if (i != 0) key += ", ";
        key += type_to_string(fn->m_params[i].m_type);
        if (fn->m_params[i].m_pack) key += "...";
    }
    return key + ")";
}

bool is_sole(const DeclNode* decl) {
    return decl != nullptr && std::ranges::any_of(decl->m_attributes, [](const AttributeNode& attr) { return StringInterner::get().resolve(attr.m_name) == "sole"; });
}

bool is_c_function(const DeclNode* decl) {
    return std::ranges::any_of(decl->m_attributes, [](const AttributeNode& attr) { return StringInterner::get().resolve(attr.m_name) == "extern"; });
}

} // namespace

std::string type_to_string(const TypeNode* type) {
    if (type == nullptr) return "void";
    switch (type->m_kind) {
        case TypeNodeKind::TypeOf:
            return std::string(type->m_keep_ref ? "@ref_type_of(" : "@type_of(") + expression_to_string(type->m_expr) + ")";
        case TypeNodeKind::Intrinsic:
            return "@" + std::string(type->m_path.empty() ? "?" : text_of(type->m_path.front())) + "<" +
                   join(type->m_generic_args, ", ", [](const GenericArg& arg) {
                       return arg.m_type != nullptr ? type_to_string(arg.m_type) : "(" + expression_to_string(arg.m_value) + ")";
                   }) + ">";
        case TypeNodeKind::Never:
            return "!";
        case TypeNodeKind::Optional:
            return type_to_string(type->m_inner) + "?";
        case TypeNodeKind::Array:
            return std::string(type->m_is_simd ? "simd[" : "[") + type_to_string(type->m_inner) + "; " +
                   (type->m_array_length != 0 ? std::to_string(type->m_array_length) : expression_to_string(type->m_expr)) + "]";
        case TypeNodeKind::Tuple:
            return std::string(type->m_is_const ? "@c(" : "(") + join(type->m_param_types, ", ", [](const TypeNode* element) { return type_to_string(element); }) +
                   (type->m_param_types.size() == 1 ? ",)" : ")");
        case TypeNodeKind::Function: {
            std::string text = "fn(";
            text += join(type->m_param_types, ", ", [](const TypeNode* param) { return type_to_string(param); });
            text += ")";
            if (type->m_inner != nullptr) text += " -> " + type_to_string(type->m_inner);
            return text;
        }
        case TypeNodeKind::Pointer:
            return std::string(type->m_is_const ? "*const " : "*") + type_to_string(type->m_inner);
        case TypeNodeKind::Reference:
            return std::string(type->m_is_auto ? "&auto " : type->m_is_const ? "&const " : "&") + type_to_string(type->m_inner);
        case TypeNodeKind::Path: {
            std::string out = join(type->m_path, "::", [](SymbolID segment) { return std::string(text_of(segment)); });
            if (!type->m_generic_args.empty()) {
                out += "<";
                out += join(type->m_generic_args, ", ", [](const GenericArg& arg) {
                    return arg.m_type != nullptr ? type_to_string(arg.m_type) : std::string(text_of(arg.m_name)) + "=_";
                });
                out += ">";
            }
            if (type->m_expr != nullptr) out += "[" + expression_to_string(type->m_expr) + "]";   // `Ts[0]`
            return out;
        }
    }
    return "?";
}

std::string unit_key(std::string_view file) {
    const std::filesystem::path path = std::filesystem::path(std::string(file)).lexically_normal();
    std::string stem = path.stem().string();
    if (const size_t at = stem.find('@'); at != std::string::npos) stem.resize(at);
    return (path.parent_path() / stem).generic_string();
}

namespace {

SymbolID qualify(SymbolID ns, SymbolID name) {
    if (ns == INVALID_SYMBOL_ID) return name;
    return StringInterner::get().intern(std::string(text_of(ns)) + "::" + std::string(text_of(name)));
}

SymbolID join_path(const std::vector<SymbolID>& path, size_t from) {
    std::string text;
    for (size_t i = from; i < path.size(); ++i) {
        if (i != from) text += "::";
        text += std::string(text_of(path[i]));
    }
    return StringInterner::get().intern(text);
}

SymbolID parent_namespace(SymbolID ns) {
    const std::string_view text = text_of(ns);
    const size_t cut = text.rfind("::");
    if (cut == std::string_view::npos) return INVALID_SYMBOL_ID;
    return StringInterner::get().intern(std::string(text.substr(0, cut)));
}

void assign_file_recursive(const std::vector<DeclNode*>& decls, std::string_view file) {
    for (DeclNode* decl : decls) {
        if (decl == nullptr) continue;
        decl->m_file = file;
        if (auto* ns = fast_cast<NamespaceDeclNode*>(decl)) assign_file_recursive(ns->m_declarations, file);
        if (auto* cls = fast_cast<ClassDeclNode*>(decl)) {
            for (FunctionDeclNode* method : cls->m_methods) method->m_file = file;
        }
        if (auto* block = fast_cast<ConditionalDeclBlock*>(decl)) {
            for (const ConditionalDeclBranch& branch : block->m_branches) {
                assign_file_recursive(branch.m_declarations, file);
            }
        }
    }
}

void assign_module_recursive(const std::vector<DeclNode*>& decls, SymbolID module) {
    for (DeclNode* decl : decls) {
        if (decl == nullptr) continue;
        decl->m_module = module;
        if (auto* ns = fast_cast<NamespaceDeclNode*>(decl)) assign_module_recursive(ns->m_declarations, module);
        if (auto* blueprint = fast_cast<BlueprintDeclNode*>(decl)) assign_module_recursive(blueprint->m_declarations, module);
        if (auto* cls = fast_cast<ClassDeclNode*>(decl)) {
            for (FunctionDeclNode* method : cls->m_methods) method->m_module = module;
        }
        if (auto* iface = fast_cast<InterfaceDeclNode*>(decl)) {
            for (FunctionDeclNode* method : iface->m_methods) method->m_module = module;
        }
        if (auto* block = fast_cast<ConditionalDeclBlock*>(decl)) {
            for (const ConditionalDeclBranch& branch : block->m_branches) assign_module_recursive(branch.m_declarations, module);
        }
    }
}

} // namespace

void assign_source_file(ModuleAST* module, std::string_view path) {
    auto& interner = StringInterner::get();
    assign_file_recursive(module->m_declarations, interner.resolve(interner.intern(path)));
}

void assign_source_module(ModuleAST* module, SymbolID name) {
    module->m_module_name = name;
    module->m_module_sections.assign(1, name);
    assign_module_recursive(module->m_declarations, name);
}

// ---------------------------------------------------------------------------------------------
// SymbolTablePass0
// ---------------------------------------------------------------------------------------------

SymbolTablePass0::SymbolTablePass0(TargetConfig target, DiagnosticEngine& diag)
    : m_target(std::move(target)), m_diag(diag) {
    m_facts.m_os = m_target.m_os;
    m_facts.m_arch = m_target.m_arch;
}

void SymbolTablePass0::define_parameters(const std::vector<ModuleParam>& params, const ConstTable& overrides) {
    ConstEvaluator evaluator(m_definitions, m_diag, m_target.m_pointer_width, INVALID_SYMBOL_ID, nullptr, &m_facts);
    for (const ModuleParam& param : params) {
        m_param_names.insert(param.m_name);
        auto override_it = overrides.find(param.m_name);
        if (override_it != overrides.end()) {
            m_definitions[param.m_name] = override_it->second;
            continue;
        }
        if (param.m_default_value == nullptr) {
            m_diag.error(SourceSpan{}, "T0009", "module parameter '" + std::string(text_of(param.m_name)) +
                                       "' has no default value and no argument was supplied");
            continue;
        }
        if (auto value = evaluator.evaluate(param.m_default_value)) m_definitions[param.m_name] = *value;
    }
}

void SymbolTablePass0::validate_attributes(const DeclNode* decl) {
    for (const AttributeNode& attr : decl->m_attributes) {
        std::string_view name = text_of(attr.m_name);
        if (name == "target") {
            for (const AttributeArg& arg : attr.m_args) {
                if (arg.m_key == INVALID_SYMBOL_ID) {
                    m_diag.error(attr.m_span, "T0010", "@target arguments must be 'key = \"value\"' pairs");
                    continue;
                }
                std::string_view key = text_of(arg.m_key);
                if (key != "os" && key != "arch" && key != "pointer_width") {
                    m_diag.error(attr.m_span, "T0010", "unknown @target key '" + std::string(key) +
                                              "' (expected os, arch or pointer_width)");
                }
            }
        } else if (name == "extern") {
            if (attr.m_args.empty()) {
                m_diag.error(attr.m_span, "T0010", "@extern requires an ABI name, e.g. @extern(\"C\")");
            }
            if (const auto* fn = fast_cast<const FunctionDeclNode*>(decl)) {
                // C never passes an array by value: an `int a[16]` parameter is an `int*`, and a C function cannot return one
                for (const ParameterDecl& param : fn->m_params) {
                    if (param.m_type != nullptr && param.m_type->m_kind == TypeNodeKind::Array) {
                        m_diag.error(param.m_type->m_span, "T0010", "C takes an array as a pointer to its first element: declare '*" + type_to_string(param.m_type->m_inner) +
                                                               "' (and the length if the function needs it), and pass 'a.data()'");
                    }
                }
                if (fn->m_return_type != nullptr && fn->m_return_type->m_kind == TypeNodeKind::Array) {
                    m_diag.error(fn->m_return_type->m_span, "T0010", "a C function cannot return an array; return a pointer, or a struct that holds the array");
                }
            }
        } else if (name == "intrinsic") {
            // `@intrinsic("llvm.sqrt") pub constx fn sqrt<T: IsFloat>(x: T) -> T;`: the backend emits LLVM's own operation, and a
            // constant evaluation runs foolc's portable one. Only the standard library declares them (they bind the compiler's names).
            if (!is_standard(decl)) {
                m_diag.error(attr.m_span, "T0010", "'@intrinsic' is for the standard library: call the functions of '@std:math' instead");
            }
            if (attr.m_args.size() != 1 || attr.m_args[0].m_key != INVALID_SYMBOL_ID || !(attr.m_args[0].m_value.starts_with("llvm.") || attr.m_args[0].m_value.starts_with("libm."))) {
                m_diag.error(attr.m_span, "T0010", "'@intrinsic' takes an LLVM intrinsic ('@intrinsic(\"llvm.sqrt\")') or a C math function ('@intrinsic(\"libm.atan2\")')");
            }
            const auto* fn = fast_cast<const FunctionDeclNode*>(decl);
            if (fn == nullptr || fn->m_has_body) m_diag.error(attr.m_span, "T0010", "'@intrinsic' applies to a function declared without a body");
        } else if (name == "serialize") {
            if (fast_cast<const ClassDeclNode*>(decl) == nullptr && fast_cast<const EnumDeclNode*>(decl) == nullptr) {
                m_diag.error(attr.m_span, "T0010", "$serialize applies to classes, structs and enums");
            }
            for (const AttributeArg& arg : attr.m_args) {
                if (arg.m_key == INVALID_SYMBOL_ID || text_of(arg.m_key) != "format") {
                    m_diag.error(attr.m_span, "T0010", "$serialize accepts only 'format = \"json\"', 'format = \"binary\"' or 'format = \"text\"'");
                } else if (arg.m_value != "json" && arg.m_value != "binary" && arg.m_value != "text") {
                    m_diag.error(attr.m_span, "T0010", "unknown $serialize format '" + std::string(arg.m_value) + "' (expected json, binary or text)");
                }
            }
        } else if (name == "pinned") {
            // `@pinned class S { ... }`: a value of S stays where it was built (it points into itself)
            if (fast_cast<const ClassDeclNode*>(decl) == nullptr) m_diag.error(attr.m_span, "T0010", "'@pinned' applies to classes and structs");
            if (!attr.m_args.empty()) m_diag.error(attr.m_span, "T0010", "'@pinned' takes no arguments");
        } else if (name == "no_copy") {
            // `@no_copy struct Handle { ... }`: a value of Handle is moved, never copied, though it has no destructor
            if (fast_cast<const ClassDeclNode*>(decl) == nullptr) m_diag.error(attr.m_span, "T0010", "'@no_copy' applies to classes and structs");
            if (!attr.m_args.empty()) m_diag.error(attr.m_span, "T0010", "'@no_copy' takes no arguments");
        } else if (name == "unsafe_sendable") {
            // `@unsafe_sendable class Handle { ... }`: the programmer vouches that a Handle (and a `*Handle`) may move to another thread
            if (fast_cast<const ClassDeclNode*>(decl) == nullptr) m_diag.error(attr.m_span, "T0010", "'@unsafe_sendable' applies to classes and structs");
            if (!attr.m_args.empty()) m_diag.error(attr.m_span, "T0010", "'@unsafe_sendable' takes no arguments");
        } else if (name == "format_pattern") {
            // `@format_pattern struct FormatPattern { ... }`: a value of the type is a format pattern, made from a string literal (checked
            // while compiling, against the values that follow it in a call) or from text named as a run-time pattern
            if (fast_cast<const ClassDeclNode*>(decl) == nullptr) m_diag.error(attr.m_span, "T0010", "'@format_pattern' applies to classes and structs");
            if (!attr.m_args.empty()) m_diag.error(attr.m_span, "T0010", "'@format_pattern' takes no arguments");
        } else if (name == "inline") {
            // `@inline` (a hint), `@inline(always)`, `@inline(never)`
            if (fast_cast<const FunctionDeclNode*>(decl) == nullptr) m_diag.error(attr.m_span, "T0010", "'@inline' applies to functions");
            if (attr.m_args.size() > 1 || (attr.m_args.size() == 1 && (attr.m_args[0].m_key != INVALID_SYMBOL_ID ||
                                                                       (attr.m_args[0].m_value != "always" && attr.m_args[0].m_value != "never")))) {
                m_diag.error(attr.m_span, "T0010", "'@inline' takes nothing (a hint), 'always' or 'never': '@inline(always)'");
            }
        } else if (name == "sole") {
            // `@sole fn parse(...)`, `@sole class Matrix`, `@sole namespace io`: the name, or every name in the scope, has one parameter list
            const auto* fn = fast_cast<const FunctionDeclNode*>(decl);
            if ((fn == nullptr || fn->m_is_ctor || fn->m_is_dtor) && fast_cast<const ClassDeclNode*>(decl) == nullptr && fast_cast<const NamespaceDeclNode*>(decl) == nullptr) {
                m_diag.error(attr.m_span, "T0010", "'@sole' applies to functions, operators, classes, structs and namespaces");
            }
            if (!attr.m_args.empty()) m_diag.error(attr.m_span, "T0010", "'@sole' takes no arguments");
        } else if (name != "align_as") {
            m_diag.error(attr.m_span, "T0010", "unknown attribute '@" + std::string(name) +
                                      "' (expected target, extern, intrinsic, inline, align_as, pinned, no_copy, unsafe_sendable, format_pattern or sole)");
        }
    }
}

/// Several `@target` attributes are alternatives (OR); the keys inside one `@target` must all match (AND).
bool SymbolTablePass0::evaluate_target_attributes(const DeclNode* decl) {
    bool saw_target = false;
    for (const AttributeNode& attr : decl->m_attributes) {
        if (text_of(attr.m_name) != "target") continue;
        saw_target = true;
        bool all_match = true;
        for (const AttributeArg& arg : attr.m_args) {
            if (arg.m_key == INVALID_SYMBOL_ID) continue; // already reported by validate_attributes
            std::string_view key = text_of(arg.m_key);
            if (key == "os") all_match = all_match && m_target.os_matches(arg.m_value);
            else if (key == "arch") all_match = all_match && m_target.arch_matches(arg.m_value);
            else if (key == "pointer_width")
                all_match = all_match && (std::strtol(std::string(arg.m_value).c_str(), nullptr, 10) == m_target.m_pointer_width);
        }
        if (all_match) return true;
    }
    return !saw_target;
}

bool SymbolTablePass0::select_branch_conditions(const std::vector<ExprNode*>& conditions, size_t& chosen, bool controls_imports) {
    ConstEvaluator evaluator(m_definitions, m_diag, m_target.m_pointer_width, INVALID_SYMBOL_ID, nullptr, &m_facts);
    if (controls_imports) evaluator.set_import_condition(&m_param_names);
    for (size_t i = 0; i < conditions.size(); ++i) {
        if (conditions[i] == nullptr) { // @else
            chosen = i;
            return true;
        }
        auto value = evaluator.evaluate(conditions[i]);
        if (!value) return false; // error already reported: do not guess a branch
        if (value->truthy()) {
            chosen = i;
            return true;
        }
    }
    chosen = conditions.size();
    return true;
}

void SymbolTablePass0::collect_declarations(const ModuleAST* module, SymbolID section) {
    if (section != INVALID_SYMBOL_ID) m_own_module = section;
    m_files.push_back(module);
    if (module->m_prefix != INVALID_SYMBOL_ID) m_module_prefix = module->m_prefix;   // only the main `.fo` keeps one (module graph)
    for (const MacroDef& macro : module->m_macros) m_macros[macro.m_name].push_back(&macro);
    for (DeclNode* decl : module->m_declarations) {
        collect_one(decl, section);
    }
}

void SymbolTablePass0::group_overloads() {
    StringInterner& interner = StringInterner::get();
    const auto renamed = [&](SymbolID name, const std::string& params) {   // `at const` with `(usize)`: `at(usize) const`
        std::string_view text = interner.resolve(name);
        const bool paired = text.ends_with(" const");
        if (paired) text.remove_suffix(6);
        return interner.intern(std::string(text) + params + (paired ? " const" : ""));
    };
    // a conversion `ctor ~From<T>` is named by its source type already; a destructor is one per class
    const auto takes_part = [](const FunctionDeclNode* fn) {
        return fn->m_owner_args.empty() && !fn->m_is_dtor && !(fn->m_is_ctor && StringInterner::get().resolve(fn->m_name).starts_with('~'));
    };
    // the parameter lists of a group in order, when it has two or more (a declaration and its definition share one)
    const auto overloaded = [&](const std::vector<FunctionDeclNode*>& group) {
        std::vector<std::string> keys;
        std::vector<std::string> declared;
        std::vector<std::string> defined;
        for (const FunctionDeclNode* fn : group) {
            if (!takes_part(fn)) continue;
            std::string key = parameter_key(fn);
            std::vector<std::string>& side = fn->m_has_body ? defined : declared;
            if (!std::ranges::contains(side, key) && (fn->m_has_body || !is_c_function(fn))) side.push_back(key);   // C defines its own
            if (!std::ranges::contains(keys, key)) keys.push_back(std::move(key));
        }
        // a declaration nothing defines beside a definition nothing declares: one function written two ways (the checker says
        // they do not match), not two overloads
        const auto unmatched = [](const std::vector<std::string>& these, const std::vector<std::string>& those) {
            return std::ranges::any_of(these, [&](const std::string& key) { return !std::ranges::contains(those, key); });
        };
        if (keys.size() < 2 || (unmatched(declared, defined) && unmatched(defined, declared))) keys.clear();
        return keys;
    };
    // `@sole` on the name, on its class or on a namespace around it: each other parameter list is refused where it first appears
    const auto refuse_sole = [&](const std::vector<FunctionDeclNode*>& group, const ClassDeclNode* cls) {
        const auto marked = std::ranges::find_if(group, [](const FunctionDeclNode* fn) { return is_sole(fn); });
        std::string why;
        if (marked != group.end()) {
            why = "'" + std::string(interner.resolve(overload_base((*marked)->m_name))) + "' is '@sole'";
        } else if (is_sole(cls)) {
            why = "'" + std::string(interner.resolve(cls->m_name)) + "' is '@sole'";
        } else {
            for (SymbolID ns = group.front()->m_namespace; ns != INVALID_SYMBOL_ID && why.empty(); ns = parent_namespace(ns)) {
                if (m_sole_namespaces.contains(ns)) why = "namespace '" + std::string(interner.resolve(ns)) + "' is '@sole'";
            }
        }
        if (why.empty()) return;
        const FunctionDeclNode* first = marked != group.end() ? *marked : group.front();
        std::vector<std::string> seen{parameter_key(first)};
        for (const FunctionDeclNode* fn : group) {
            std::string key = parameter_key(fn);
            if (!takes_part(fn) || std::ranges::contains(seen, key)) continue;
            if (!fn->m_file.empty()) m_diag.set_current_file(std::string(fn->m_file));
            m_diag.error(fn->m_span, "T0080", why + ", so '" + std::string(interner.resolve(overload_base(fn->m_name))) + "' has one parameter list, " + seen.front() +
                                         ": this declaration adds " + key + " (give it a name of its own)");
            seen.push_back(std::move(key));
        }
    };

    std::vector<std::pair<SymbolID, FunctionDeclNode*>> moved;
    for (auto& [key, group] : m_functions) {
        if (overloaded(group).empty()) continue;
        refuse_sole(group, nullptr);
        if (const auto c = std::ranges::find_if(group, [](const FunctionDeclNode* fn) { return is_c_function(fn); }); c != group.end()) {
            if (!(*c)->m_file.empty()) m_diag.set_current_file(std::string((*c)->m_file));
            m_diag.error((*c)->m_span, "T0031", "'" + std::string(interner.resolve((*c)->m_name)) + "' is a C function ('@extern'), which has one parameter list: "
                                                "give the other declarations of the name names of their own");
        }
        std::vector<SymbolID>& set = m_overloads[key];
        for (FunctionDeclNode* fn : group) {
            const std::string params = parameter_key(fn);
            const SymbolID own = renamed(key, params);
            fn->m_name = renamed(fn->m_name, params);
            if (fn->m_is_pub) m_pub_functions.emplace(INVALID_SYMBOL_ID, own);
            if (fn->m_is_pkg) m_pkg_functions.emplace(INVALID_SYMBOL_ID, own);
            if (fn->m_is_mod) m_mod_functions.emplace(INVALID_SYMBOL_ID, own);
            if (fn->m_is_constx) {
                const auto [entry, added] = m_const_functions.emplace(own, fn);
                if (!added && fn->m_has_body) entry->second = fn;
            }
            if (!std::ranges::contains(set, own)) set.push_back(own);
            moved.emplace_back(own, fn);
        }
        m_const_functions.erase(key);
        group.clear();
    }
    for (const auto& [own, fn] : moved) m_functions[own].push_back(fn);

    // methods: those declared in the class and those defined outside it (`fn Owner::name`), by the name the program wrote
    const auto group_methods = [&](SymbolID owner, const ClassDeclNode* cls) {
        std::vector<FunctionDeclNode*> all;
        if (cls != nullptr) all = cls->m_methods;
        if (const auto it = m_methods.find(owner); it != m_methods.end()) {
            for (FunctionDeclNode* fn : it->second) {
                if (!std::ranges::contains(all, fn)) all.push_back(fn);
            }
        }
        std::unordered_map<SymbolID, std::vector<FunctionDeclNode*>> by_name;
        for (FunctionDeclNode* fn : all) {
            std::string_view text = interner.resolve(fn->m_name);
            if (text.ends_with(" const")) text.remove_suffix(6);   // a const pair is one name
            by_name[interner.intern(std::string(text))].push_back(fn);
        }
        for (auto& members : by_name | std::views::values) {
            if (overloaded(members).empty()) continue;
            refuse_sole(members, cls);
            m_has_overloads = true;
            for (FunctionDeclNode* fn : members) {
                if (takes_part(fn)) fn->m_name = renamed(fn->m_name, parameter_key(fn));
            }
        }
    };
    for (const auto& [name, cls] : m_classes) group_methods(name, cls);
    for (const auto& owner : m_methods | std::views::keys) {
        if (!m_classes.contains(owner)) group_methods(owner, nullptr);
    }
    if (!m_overloads.empty()) m_has_overloads = true;
    ++s_generation;   // the lookups through views may answer differently now
}

std::vector<SymbolID> SymbolTablePass0::value_names() const {
    std::vector<SymbolID> out;
    out.reserve(m_functions.size() + m_globals.size());
    for (const auto& entry : m_functions) out.push_back(overload_base(entry.first));
    for (const auto& entry : m_globals) out.push_back(entry.first);
    std::ranges::sort(out);
    out.erase(std::ranges::unique(out).begin(), out.end());
    return out;
}

std::vector<FunctionDeclNode*> SymbolTablePass0::overloads_from(SymbolID current_namespace, SymbolID name) const {
    // one entry per parameter list: the declaration when there is one (its marks), else the definition
    const auto collect = [](const SymbolTablePass0& table, SymbolID key, const ImportedModule* view, SymbolID original) {
        std::vector<FunctionDeclNode*> found;
        const auto set = table.m_overloads.find(key);
        if (set == table.m_overloads.end()) return found;
        for (const SymbolID overload : set->second) {
            const auto it = table.m_functions.find(overload);
            if (it == table.m_functions.end()) continue;
            FunctionDeclNode* chosen = nullptr;
            for (FunctionDeclNode* fn : it->second) {
                if (view != nullptr && !view->admits(original, fn)) continue;
                if (chosen == nullptr || (chosen->m_has_body && !fn->m_has_body)) chosen = fn;
            }
            if (chosen != nullptr) found.push_back(chosen);
        }
        return found;
    };
    // the nearest place that has the name decides: a plain function of this module hides an imported set
    const auto plain = [&](SymbolID key) { const auto it = m_functions.find(key); return it != m_functions.end() && !it->second.empty(); };
    for (SymbolID ns = current_namespace; ns != INVALID_SYMBOL_ID; ns = parent_namespace(ns)) {
        if (auto found = collect(*this, qualify(ns, name), nullptr, name); !found.empty()) return found;
        if (plain(qualify(ns, name))) return {};
    }
    if (auto found = collect(*this, name, nullptr, name); !found.empty()) return found;
    if (plain(name) || m_views.empty()) return {};
    for (const ImportedModule& imp : m_views) {
        if (imp.m_table == nullptr || imp.hides(name)) continue;
        const SymbolID original = imp.original_of(name);
        if (auto found = collect(*imp.m_table, original, &imp, original); !found.empty()) return found;
    }
    return {};
}

std::vector<FunctionDeclNode*> SymbolTablePass0::method_overloads(const ClassDeclNode* cls, SymbolID name) const {
    // A class and its bases are one set: a derived class's method with another parameter list adds to the name, one with the same
    // list replaces the base's (an override or a shadow). The methods of the name along the chain, nearest first.
    std::vector<FunctionDeclNode*> found;
    constexpr int MAX_DEPTH = 64;   // a cycle of bases is reported elsewhere; this only stops the walk
    for (int depth = 0; depth < MAX_DEPTH && cls != nullptr; ++depth, cls = base_class(cls)) {
        const SymbolTablePass0* table = table_of(cls->m_module);
        if (table == nullptr) table = this;
        const auto consider = [&](FunctionDeclNode* method) {
            if (method->m_name != name && !(table->m_has_overloads && overload_base(method->m_name) == name)) return;
            if (!std::ranges::contains(found, method)) found.push_back(method);
        };
        for (FunctionDeclNode* method : cls->m_methods) consider(method);
        if (const auto impls = table->m_methods.find(cls->m_name); impls != table->m_methods.end()) {
            for (FunctionDeclNode* method : impls->second) consider(method);
        }
        if (cls->m_base == nullptr) break;
    }
    if (found.size() < 2) return {};   // nearly every call: one method of the name, which the ordinary lookup finds
    // one per parameter list, the nearest (a declaration in the class before an `impl` definition of the same list)
    std::vector<FunctionDeclNode*> distinct;
    std::vector<std::string> keys;
    for (FunctionDeclNode* method : found) {
        std::string key = parameter_key(method);
        if (std::ranges::contains(keys, key)) continue;
        keys.push_back(std::move(key));
        distinct.push_back(method);
    }
    if (distinct.size() < 2) return {};
    return distinct;
}

void SymbolTablePass0::resolve_inherited_receivers() {
    group_overloads();
    for (auto& [owner, group] : m_methods) {
        const ClassDeclNode* cls = find_class(owner);
        const BlueprintDeclNode* blueprint = find_blueprint(owner);
        for (FunctionDeclNode* fn : group) {
            // the definition of a const pair's `this &const self` method is `name const`, like its declaration
            if (cls != nullptr && fn->m_receiver.m_kind != ReceiverKind::None) {
                const SymbolID paired = StringInterner::get().intern(std::string(StringInterner::get().resolve(fn->m_name)) + " const");
                const bool has_pair = std::ranges::any_of(cls->m_methods, [&](const FunctionDeclNode* method) { return method->m_name == paired; });
                if (has_pair && fn->m_receiver.m_kind == ReceiverKind::Inherited) {
                    if (!fn->m_file.empty()) m_diag.set_current_file(std::string(fn->m_file));
                    m_diag.error(fn->m_span, "T0011", "'" + std::string(StringInterner::get().resolve(fn->m_name)) +
                                                 "' is a const pair: write the receiver of this definition ('this &self' or 'this &const self')");
                    fn->m_receiver = ReceiverDecl{ReceiverKind::ByMutRef, StringInterner::get().intern("self")};
                    continue;
                }
                if (has_pair && fn->m_receiver.m_kind == ReceiverKind::ByConstRef) fn->m_name = paired;
            }
            if (fn->m_receiver.m_kind != ReceiverKind::Inherited) continue;
            const FunctionDeclNode* declared = nullptr;
            if (cls != nullptr) {
                for (const FunctionDeclNode* method : cls->m_methods) {
                    if (method->m_name == fn->m_name) { declared = method; break; }
                }
            } else if (blueprint != nullptr) {
                for (const DeclNode* member : blueprint->m_declarations) {
                    const auto* member_fn = fast_cast<const FunctionDeclNode*>(member);
                    if (member_fn != nullptr && member_fn->m_name == fn->m_name) { declared = member_fn; break; }
                }
            }
            // Not declared: the checker reports that; a plain `this &self` lets it go on meanwhile.
            fn->m_receiver = declared != nullptr ? declared->m_receiver : ReceiverDecl{ReceiverKind::ByMutRef, StringInterner::get().intern("self")};
        }
    }
}

std::vector<FunctionDeclNode*> SymbolTablePass0::inherit_contracts() {
    std::vector<FunctionDeclNode*> out;
    const auto take = [&](FunctionDeclNode* definition, const std::vector<FunctionDeclNode*>& group, const ClassDeclNode* cls) {
        if (!definition->m_has_body) return;
        // `@noalias` written on a declaration holds for its definition (the parameter names tell overloads apart)
        const auto take_noalias = [&](const FunctionDeclNode* declared) {
            if (declared == definition || declared->m_has_body || declared->m_name != definition->m_name || declared->m_namespace != definition->m_namespace ||
                !std::ranges::equal(declared->m_params, definition->m_params, [](const ParameterDecl& a, const ParameterDecl& b) {
                    return a.m_name == b.m_name && type_to_string(a.m_type) == type_to_string(b.m_type);   // the same overload
                })) {
                return;
            }
            definition->m_receiver.m_noalias = definition->m_receiver.m_noalias || declared->m_receiver.m_noalias;
            for (size_t i = 0; i < definition->m_params.size(); ++i) {
                if (!declared->m_params[i].m_noalias) continue;
                ParameterDecl& param = definition->m_params[i];
                if (param.m_noalias && param.m_noalias_count != declared->m_params[i].m_noalias_count) {
                    m_diag.error(param.m_span, "P0046", "'@noalias' gives another count here than on the declaration: write it once, or the same on both");
                }
                param.m_noalias = true;
                param.m_noalias_count = declared->m_params[i].m_noalias_count;
            }
        };
        std::ranges::for_each(group, take_noalias);
        if (cls != nullptr) std::ranges::for_each(cls->m_methods, take_noalias);
        if (definition->m_contracts.empty()) {
            const auto matches = [&](const FunctionDeclNode* declared) {
                return declared != definition && !declared->m_has_body && !declared->m_contracts.empty() && declared->m_name == definition->m_name &&
                       declared->m_params.size() == definition->m_params.size() && declared->m_namespace == definition->m_namespace;
            };
            for (const FunctionDeclNode* declared : group) {
                if (matches(declared)) { definition->m_contracts = declared->m_contracts; break; }
            }
            if (definition->m_contracts.empty() && cls != nullptr) {
                for (const FunctionDeclNode* declared : cls->m_methods) {
                    if (matches(declared)) { definition->m_contracts = declared->m_contracts; break; }
                }
            }
        }
        if (!definition->m_contracts.empty() && !definition->m_contracts_applied) out.push_back(definition);
    };
    for (auto& [name, group] : m_functions) {
        for (FunctionDeclNode* fn : group) take(fn, group, nullptr);
    }
    for (auto& [owner, group] : m_methods) {
        const ClassDeclNode* cls = find_class(owner);
        for (FunctionDeclNode* fn : group) take(fn, group, cls);
    }
    // one function may be listed under two names: keep the first
    std::ranges::sort(out);
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

void SymbolTablePass0::collect_one(DeclNode* decl, SymbolID section) {
    if (decl == nullptr) return;
    if (section != INVALID_SYMBOL_ID && decl->m_module != section) return;
    if (!decl->m_file.empty()) m_diag.set_current_file(std::string(decl->m_file));

    validate_attributes(decl);

    if (auto* block = fast_cast<ConditionalDeclBlock*>(decl)) {
        if (!evaluate_target_attributes(block)) {
            ++m_pruned_count;
            return;
        }
        std::vector<ExprNode*> conditions;
        for (const ConditionalDeclBranch& branch : block->m_branches) conditions.push_back(branch.m_condition);
        size_t chosen = conditions.size();
        if (!select_branch_conditions(conditions, chosen, holds_import(block->m_branches))) return;
        for (size_t i = 0; i < block->m_branches.size(); ++i) {
            if (i == chosen) {
                for (DeclNode* child : block->m_branches[i].m_declarations) collect_one(child, INVALID_SYMBOL_ID);
            } else {
                m_pruned_count += block->m_branches[i].m_declarations.size();
            }
        }
        return;
    }

    if (!evaluate_target_attributes(decl)) {
        ++m_pruned_count;
        return;
    }
    if (auto* ns = fast_cast<NamespaceDeclNode*>(decl)) {
        // A namespace is only a scope: its functions and constants join the module under `ns::name`.
        m_namespaces.insert(qualify(ns->m_namespace, ns->m_name));
        if (is_sole(ns)) m_sole_namespaces.insert(qualify(ns->m_namespace, ns->m_name));
        for (DeclNode* child : ns->m_declarations) collect_one(child, INVALID_SYMBOL_ID);
        return;
    }
    m_active_decls.push_back(decl);
    register_declaration(decl);
}

void SymbolTablePass0::register_declaration(DeclNode* decl) {
    ++s_generation;   // the lookups through views may answer differently now
    auto redefinition = [&](const char* what, SymbolID name) {
        m_diag.error(decl->m_span, "T0012", std::string("redefinition of ") + what + " '" + std::string(text_of(name)) + "'");
    };

    if (auto* fn = fast_cast<FunctionDeclNode*>(decl)) {
        // A literal suffix of the program's own starts with `_` (`10_km`), as in C++: the bare ones (`250ms`) are the standard
        // library's, and a number followed by `e` and digits is an exponent (`2e10`), never a suffix
        if (const std::string_view name = text_of(fn->m_name); name.starts_with("literal ") && !name.starts_with("literal pre ")) {
            std::string_view suffix = name.substr(8);
            if (suffix.ends_with(" f64")) suffix.remove_suffix(4);
            static constexpr std::string_view NUMBER_TYPES[] = {"i8", "i16", "i32", "i64", "i128", "isize", "u8", "u16", "u32", "u64", "u128", "usize", "f32", "f64", "f128"};
            if (!suffix.starts_with('_') && !std::ranges::contains(NUMBER_TYPES, suffix) && !is_standard(fn)) {   // (a number type is reported already)
                m_diag.error(fn->m_span, "T0012", "a literal suffix of your own starts with '_': 'post literal fn _" + std::string(suffix) +
                                             "(...)', written '10_" + std::string(suffix) + "' (the suffixes without one belong to the standard library)");
            }
        }
        const SymbolID key = fn->m_owner != INVALID_SYMBOL_ID ? fn->m_name : qualify(fn->m_namespace, fn->m_name);
        if (fn->m_is_pub) m_pub_functions.emplace(fn->m_owner, key);
        if (fn->m_is_pkg) m_pkg_functions.emplace(fn->m_owner, key);
        if (fn->m_is_mod) m_mod_functions.emplace(fn->m_owner, key);
        if (fn->m_owner != INVALID_SYMBOL_ID) m_methods[fn->m_owner].push_back(fn);
        else m_functions[key].push_back(fn);
        if (fn->m_is_constx && fn->m_owner == INVALID_SYMBOL_ID) {
            // calls in the constant expressions that follow may run it: the definition (the one with the body) is what runs
            const auto [entry, added] = m_const_functions.emplace(key, fn);
            if (!added && fn->m_has_body) entry->second = fn;
            set_const_home(fn, ConstHome{&m_definitions, &m_const_functions});
        }
    } else if (auto* cls = fast_cast<ClassDeclNode*>(decl)) {
        if (!m_classes.emplace(cls->m_name, cls).second) redefinition(cls->m_is_struct ? "struct" : "class", cls->m_name);
        for (VarDeclNode* member : cls->m_statics) register_declaration(member);   // `Class::name`, like a variable of a namespace `Class`
    } else if (auto* interface = fast_cast<InterfaceDeclNode*>(decl)) {
        if (!m_interfaces.emplace(interface->m_name, interface).second) redefinition("interface", interface->m_name);
    } else if (auto* ruleset = fast_cast<RulesetDeclNode*>(decl)) {
        if (!m_rulesets.emplace(ruleset->m_name, ruleset).second) redefinition("ruleset", ruleset->m_name);
    } else if (auto* blueprint = fast_cast<BlueprintDeclNode*>(decl)) {
        if (!m_blueprints.emplace(blueprint->m_name, blueprint).second) redefinition("blueprint", blueprint->m_name);
    } else if (auto* en = fast_cast<EnumDeclNode*>(decl)) {
        if (!m_enums.emplace(en->m_name, en).second) redefinition("enum", en->m_name);
    } else if (auto* alias = fast_cast<TypeAliasDeclNode*>(decl)) {
        if (alias->m_namespace != INVALID_SYMBOL_ID) {
            m_diag.error(alias->m_span, "T0012", "'type' is written at the top level of a file for now, not inside a namespace");
        } else if (!m_type_aliases.try_emplace(alias->m_name, alias).second) {
            m_diag.error(alias->m_span, "T0012", "the type alias '" + std::string(text_of(alias->m_name)) + "' is declared twice");
        }
    } else if (auto* use_decl = fast_cast<UseDeclNode*>(decl)) {
        if (use_decl->m_namespace != INVALID_SYMBOL_ID) {
            m_diag.error(use_decl->m_span, "T0012", "'use' is written at the top level of a file for now, not inside a namespace");
        } else {
            m_use_decls.push_back(use_decl);
        }
    } else if (auto* import_decl = fast_cast<ImportDeclNode*>(decl)) {
        m_import_decls.push_back(import_decl);
    } else if (auto* var = fast_cast<VarDeclNode*>(decl)) {
        const SymbolID key = qualify(var->m_namespace, var->m_name);
        if (var->m_is_pub) m_pub_globals.insert(key);
        if (var->m_is_pkg) m_pkg_globals.insert(key);
        if (var->m_is_mod) m_mod_globals.insert(key);
        auto existing = m_globals.find(key);
        if (existing != m_globals.end()) {
            // A constant may be repeated in the interface (.fo) and the implementation (.fl) as
            // long as both declarations agree on kind, type and value.
            const VarDeclNode* first = existing->second;
            bool same = first->m_kind == var->m_kind && type_to_string(first->m_type) == type_to_string(var->m_type);
            if (same && var->m_kind == BindingKind::Constx && var->m_initializer != nullptr) {
                DiagnosticEngine scratch;
                scratch.set_echo(false);
                ConstEvaluator evaluator(m_definitions, scratch, m_target.m_pointer_width, var->m_namespace, nullptr, &m_facts);
                auto value = evaluator.evaluate(var->m_initializer);
                auto previous = m_definitions.find(key);
                same = value.has_value() && previous != m_definitions.end() &&
                       value->to_string() == previous->second.to_string();
            } else if (same) {
                same = false; // only constants may be declared twice
            }
            if (!same) redefinition("variable", key);
            return;
        }
        m_globals.emplace(key, var);
        if (var->m_kind == BindingKind::Constx && var->m_initializer != nullptr) {
            // Quietly first: a constant that calls an imported `constx fn` (or uses one that does) waits for the imports
            DiagnosticEngine scratch;
            scratch.set_echo(false);
            ConstEvaluator evaluator(m_definitions, scratch, m_target.m_pointer_width, var->m_namespace, &m_const_functions, &m_facts);
            if (auto value = evaluator.evaluate(var->m_initializer)) {
                m_definitions[key] = with_declared_type(*value, var->m_type, m_target.m_pointer_width);
            } else {
                DeferredConstant deferred{key, var, {}, {}};
                for (const auto& entry : m_definitions) deferred.m_constants.push_back(entry.first);
                for (const auto& entry : m_const_functions) deferred.m_functions.push_back(entry.first);
                m_deferred_constants.push_back(std::move(deferred));
            }
        }
    }
}

void SymbolTablePass0::evaluate_deferred_constants() {
    std::vector<SymbolID> evaluated;   // the deferred constants done so far: each is above the ones after it
    for (const DeferredConstant& deferred : m_deferred_constants) {
        const VarDeclNode* var = deferred.m_var;
        if (!var->m_file.empty()) m_diag.set_current_file(std::string(var->m_file));
        // what it may see: the names above it, the imported ones, and the deferred constants above it
        ConstTable constants;
        ConstFunctions functions;
        const auto take = [](const auto& from, auto& to, SymbolID name) {
            if (const auto found = from.find(name); found != from.end()) to.emplace(name, found->second);
        };
        for (const SymbolID name : deferred.m_constants) take(m_definitions, constants, name);
        for (const SymbolID name : evaluated) take(m_definitions, constants, name);
        for (const SymbolID name : deferred.m_functions) take(m_const_functions, functions, name);
        for (const SymbolID name : m_imported_names) {
            take(m_definitions, constants, name);
            take(m_const_functions, functions, name);
        }
        ConstEvaluator evaluator(constants, m_diag, m_target.m_pointer_width, var->m_namespace, &functions, &m_facts);
        if (auto value = evaluator.evaluate(var->m_initializer)) {
            m_definitions[deferred.m_key] = with_declared_type(*value, var->m_type, m_target.m_pointer_width);
            evaluated.push_back(deferred.m_key);
        }
    }
    m_deferred_constants.clear();
}

bool SymbolTablePass0::is_standard(const DeclNode* decl) const {
    if (m_own_module != INVALID_SYMBOL_ID) {
        const std::string_view own = text_of(m_own_module);
        return own == "std" || own.starts_with("std:");
    }
    const std::filesystem::path file(decl->m_file);
    return std::ranges::any_of(file, [](const std::filesystem::path& part) { return part == "stdlib"; });
}

bool SymbolTablePass0::is_own_module(SymbolID module) const {
    if (m_own_module == INVALID_SYMBOL_ID || module == m_own_module) return true;
    const auto owner = [](std::string_view name) { return name.substr(0, name.find('[')); };
    return owner(text_of(module)) == owner(text_of(m_own_module));
}

bool ImportedModule::admits_name(SymbolID key, bool through_prefix) const {
    if (m_qualified_only && !through_prefix) return false;
    if (!m_selective) return true;
    const std::string_view text = text_of(key);
    const size_t cut = text.find("::");
    return m_only.contains(cut == std::string_view::npos ? text : text.substr(0, cut));
}

bool ImportedModule::admits_file(std::string_view file) const {
    if (m_units.empty() || file.empty()) return true;
    auto cached = m_file_cache.find(file);
    if (cached != m_file_cache.end()) return cached->second;
    const bool admitted = m_units.contains(unit_key(file));
    m_file_cache.emplace(file, admitted);
    return admitted;
}

namespace {

/// The view of `inner` (something an imported module re-exports) as seen through the import `outer`.
ImportedModule compose(const ImportedModule& outer, const ImportedModule& inner) {
    ImportedModule view;
    view.m_name = inner.m_name;
    view.m_table = inner.m_table;
    view.m_decl = outer.m_decl;
    view.m_alias = outer.m_alias;
    view.m_qualified_only = outer.m_qualified_only;
    view.m_strict_alias = outer.m_strict_alias;
    view.m_units = inner.m_units;
    view.m_is_pub = outer.m_is_pub;
    view.m_direct = false;
    view.m_aliases = outer.m_aliases;
    view.m_hidden = outer.m_hidden;
    if (outer.m_selective && inner.m_selective) {
        view.m_selective = true;
        for (const std::string& name : outer.m_only) {
            if (inner.m_only.contains(name)) view.m_only.insert(name);
        }
    } else if (outer.m_selective || inner.m_selective) {
        view.m_selective = true;
        view.m_only = outer.m_selective ? outer.m_only : inner.m_only;
    }
    return view;
}

} // namespace

void SymbolTablePass0::add_import(const ImportDeclNode* decl, SymbolID module, const SymbolTablePass0* table,
                                  std::set<std::string> units, SymbolID prefix) {
    ImportedModule imp;
    imp.m_name = module;
    imp.m_table = table;
    imp.m_decl = decl;
    imp.m_alias = decl->m_segments.empty() ? INVALID_SYMBOL_ID : decl->m_segments.back();
    // The prefix code writes before the import's names: the import's own `as p`; else the package prefix of another package
    // followed by the module's `#prefix` (`shapes::geometry`), either alone, or none. A module adds no prefix of its own
    // without `#prefix` (not even its name). `{a} from` and `* from` bring names in without one. The standard library keeps
    // its names unqualified (and its modules still answer to their last path segment).
    const std::string_view target = text_of(module);
    const bool standard_library = decl->m_prefix == INVALID_SYMBOL_ID && (target == "std" || target.starts_with("std:"));
    if (!standard_library) {
        SymbolID chosen = decl->m_prefix;
        if (chosen == INVALID_SYMBOL_ID) {
            const SymbolID own = table != nullptr ? table->module_prefix() : INVALID_SYMBOL_ID;
            if (prefix != INVALID_SYMBOL_ID && own != INVALID_SYMBOL_ID) {
                chosen = StringInterner::get().intern(std::string(text_of(prefix)) + "::" + std::string(text_of(own)));
            } else {
                chosen = prefix != INVALID_SYMBOL_ID ? prefix : own;
            }
        }
        imp.m_alias = chosen;
        imp.m_strict_alias = true;
        imp.m_qualified_only = chosen != INVALID_SYMBOL_ID && !decl->m_selective && !decl->m_star;
    }
    imp.m_units = std::move(units);
    imp.m_selective = decl->m_selective;
    for (size_t i = 0; i < decl->m_names.size(); ++i) {
        imp.m_only.emplace(text_of(decl->m_names[i]));
        if (i < decl->m_aliases.size() && decl->m_aliases[i] != INVALID_SYMBOL_ID) {
            imp.m_aliases[decl->m_aliases[i]] = decl->m_names[i];
            if (decl->m_aliases[i] != decl->m_names[i]) imp.m_hidden.insert(decl->m_names[i]);
        }
    }
    imp.m_is_pub = decl->m_is_pub;
    ++s_generation;
    m_imports.push_back(imp);
    m_views.push_back(imp);
    if (imp.m_is_pub) m_exports.push_back(imp);
    if (table == nullptr) return;
    // The imported module's public `constx fn` (`@std:math`'s `abs`): a constant here may call them, as code may
    for (const auto& [key, fn] : table->m_const_functions) {
        const bool runnable = fn->m_has_body || std::ranges::any_of(fn->m_attributes, [](const AttributeNode& a) { return text_of(a.m_name) == "intrinsic"; });
        if (!runnable || !(table->m_pub_functions.contains({INVALID_SYMBOL_ID, key}) || table->m_public_const.contains(key))) continue;
        if (imp.m_selective && !imp.m_only.contains(text_of(key))) continue;
        const SymbolID visible = imp.m_qualified_only && imp.m_alias != INVALID_SYMBOL_ID
                                     ? StringInterner::get().intern(std::string(text_of(imp.m_alias)) + "::" + std::string(text_of(key))) : key;
        m_const_functions.emplace(visible, fn);
        m_imported_names.insert(visible);
        if (imp.m_is_pub) m_public_const.insert(visible);
    }
    // and its public `constx` constants (`I32_MAX`), for the constant expressions here
    for (const auto& [key, value] : table->m_definitions) {
        const auto global = table->m_globals.find(key);
        const bool declared_pub = global != table->m_globals.end() && global->second->m_is_pub && global->second->m_kind == BindingKind::Constx;
        if (!declared_pub && !table->m_public_values.contains(key)) continue;
        if (imp.m_selective && !imp.m_only.contains(text_of(key))) continue;
        const SymbolID visible = imp.m_qualified_only && imp.m_alias != INVALID_SYMBOL_ID
                                     ? StringInterner::get().intern(std::string(text_of(imp.m_alias)) + "::" + std::string(text_of(key))) : key;
        m_definitions.emplace(visible, value);
        m_imported_names.insert(visible);
        if (imp.m_is_pub) m_public_values.insert(visible);
    }
    for (const ImportedModule& inner : table->m_exports) {
        m_views.push_back(compose(imp, inner));
        if (imp.m_is_pub) m_exports.push_back(compose(imp, inner));
    }
}

void SymbolTablePass0::apply_uses() {
    const std::vector<ImportedModule> views = m_views;   // a `use` takes from the imports, not from another `use`
    for (const UseDeclNode* use : m_use_decls) {
        if (!use->m_file.empty()) m_diag.set_current_file(std::string(use->m_file));
        const size_t prefix_size = use->m_star ? use->m_path.size() : use->m_path.size() - 1;
        if (prefix_size == 0 || use->m_path.empty()) continue;   // the parser reported it
        std::string prefix;
        for (size_t i = 0; i < prefix_size; ++i) prefix += (i == 0 ? "" : "::") + std::string(text_of(use->m_path[i]));
        const SymbolID name = use->m_star ? INVALID_SYMBOL_ID : use->m_path.back();
        const SymbolID visible = use->m_alias != INVALID_SYMBOL_ID ? use->m_alias : name;
        bool prefix_found = false;
        bool name_found = use->m_star;
        for (const ImportedModule& view : views) {
            if (view.m_alias == INVALID_SYMBOL_ID || text_of(view.m_alias) != prefix || view.m_table == nullptr) continue;
            prefix_found = true;
            ImportedModule copy = view;
            copy.m_alias = INVALID_SYMBOL_ID;
            copy.m_strict_alias = true;
            copy.m_qualified_only = false;
            copy.m_is_pub = use->m_is_pub;
            copy.m_file_cache.clear();
            const SymbolTablePass0& table = *view.m_table;
            if (!use->m_star) {
                if (!view.admits_name(name, true)) continue;
                const bool declared = table.m_functions.contains(name) || table.m_namespaces.contains(name) || table.find_local_class(name) != nullptr ||
                                      table.find_local_enum(name) != nullptr || table.find_local_interface(name) != nullptr ||
                                      table.find_local_ruleset(name) != nullptr || table.find_local_blueprint(name) != nullptr ||
                                      table.find_local_global(name) != nullptr || table.find_local_type_alias(name) != nullptr;
                if (!declared) continue;
                name_found = true;
                copy.m_selective = true;
                copy.m_only = {std::string(text_of(name))};
                copy.m_aliases.clear();
                copy.m_hidden.clear();
                if (use->m_alias != INVALID_SYMBOL_ID) copy.m_aliases[use->m_alias] = name;
                if (use->m_is_pub) m_use_exports.emplace_back(visible, use);
            } else if (use->m_is_pub) {
                for (const auto& [exported, decl] : table.public_names()) {
                    if (view.admits_name(exported, true)) m_use_exports.emplace_back(exported, use);
                }
            }
            m_views.push_back(copy);
            if (use->m_is_pub) m_exports.push_back(copy);
        }
        if (!prefix_found) {
            m_diag.error(use->m_span, "T0013", "'" + prefix + "' is not the prefix of an import of this module; 'use' takes names from an import "
                                      "('#import geo; use geometry::area;')");
        } else if (!name_found) {
            m_diag.error(use->m_span, "T0013", "'" + std::string(text_of(name)) + "' is not exported under '" + prefix + "'");
        }
    }
}

void SymbolTablePass0::check_selective_imports() const {
    std::map<const ImportDeclNode*, std::vector<const ImportedModule*>> groups;
    for (const ImportedModule& view : m_views) {
        if (view.m_decl != nullptr && view.m_decl->m_selective) groups[view.m_decl].push_back(&view);
    }
    for (const auto& [decl, views] : groups) {
        const std::string saved = m_diag.current_file();
        m_diag.set_current_file(std::string(decl->m_file));
        for (SymbolID name : decl->m_names) {
            bool exists = false;
            bool usable = false;
            const DeclNode* private_hit = nullptr;
            std::string private_macro_file;
            for (const ImportedModule* view : views) {
                if (view->m_table == nullptr) { exists = usable = true; break; }   // unresolved: reported elsewhere
                if (!view->admits_name(name)) continue;
                const SymbolTablePass0& table = *view->m_table;
                // Is `name` declared by this module, in a file the import covers? (A namespace has no single declaration.)
                bool hit_exists = false;
                const DeclNode* hit_decl = nullptr;
                auto fn = table.m_functions.find(name);
                if (fn != table.m_functions.end()) {
                    for (const FunctionDeclNode* f : fn->second) {
                        if (view->admits_file(f->m_file)) { hit_exists = true; hit_decl = f; break; }
                    }
                }
                if (const auto set = table.m_overloads.find(name); !hit_exists && set != table.m_overloads.end()) {
                    // an overloaded name: any of its overloads (each is checked where a call chooses it)
                    for (const SymbolID overload : set->second) {
                        const auto own = table.m_functions.find(overload);
                        if (own == table.m_functions.end()) continue;
                        for (const FunctionDeclNode* f : own->second) {
                            if (!hit_exists && view->admits_file(f->m_file)) { hit_exists = true; hit_decl = f; }
                        }
                    }
                }
                for (const DeclNode* other : {static_cast<const DeclNode*>(table.find_local_class(name)),
                                              static_cast<const DeclNode*>(table.find_local_enum(name)),
                                              static_cast<const DeclNode*>(table.find_local_interface(name)),
                                              static_cast<const DeclNode*>(table.find_local_ruleset(name)),
                                              static_cast<const DeclNode*>(table.find_local_blueprint(name)),
                                              static_cast<const DeclNode*>(table.find_local_global(name)),
                                              static_cast<const DeclNode*>(table.find_local_type_alias(name))}) {
                    if (hit_exists || other == nullptr || !view->admits_file(other->m_file)) continue;
                    hit_exists = true;
                    hit_decl = other;
                }
                if (!hit_exists && table.m_namespaces.contains(name)) hit_exists = true;
                if (!hit_exists) {
                    // A macro is imported by name too: `#import {square} from lib;` brings `$square`.
                    const auto macros = table.m_macros.find(name);
                    if (macros != table.m_macros.end()) {
                        for (const MacroDef* macro : macros->second) {
                            if (!view->admits_file(macro->m_file)) continue;
                            exists = true;
                            if (macro->m_is_pub) usable = true;
                            else private_macro_file = macro->m_file;
                        }
                    }
                    if (usable) break;
                    continue;
                }
                exists = true;
                if (hit_decl == nullptr || table.is_accessible(hit_decl, decl->m_file)) { usable = true; break; }
                private_hit = hit_decl;
            }
            const std::string spelled(text_of(name));
            if (!exists) {
                m_diag.error(decl->m_span, "T0014", "'" + spelled + "' is not declared in '" + std::string(text_of(decl->m_module_path)) + "'");
            } else if (!usable && !private_macro_file.empty()) {
                m_diag.error(decl->m_span, "T0014", "the macro '" + spelled + "' is private to '" + std::filesystem::path(private_macro_file).filename().string() +
                                           "'; declare it `pub macro` to import it");
            } else if (!usable && private_hit != nullptr) {
                m_diag.error(decl->m_span, "T0014", "'" + spelled + "' is private to '" + std::filesystem::path(std::string(private_hit->m_file)).filename().string() +
                                           "'; declare it `pub` to import it");
                // as for a use (TypeCheckerPass2::check_access): `pub` first, when no attribute or other mark is there
                if (private_hit->m_attributes.empty() && !private_hit->m_is_mod && !private_hit->m_is_pkg && !private_hit->m_file.empty() &&
                    !std::string(text_of(private_hit->m_module)).starts_with("std:")) {
                    m_diag.fix("declare '" + spelled + "' `pub`", {FixEdit::insert(private_hit->m_span.m_start, "pub ", std::string(private_hit->m_file))});
                }
                m_diag.set_current_file(std::string(private_hit->m_file));
                m_diag.note(private_hit->m_span, "'" + spelled + "' is declared here without `pub`");
                m_diag.set_current_file(std::string(decl->m_file));
            }
        }
        m_diag.set_current_file(saved);
    }
}

// --- lookups (local first, then the imports and what they re-export)

namespace {

bool alias_matches(const ImportedModule& imp, std::string_view alias_text) {
    if (imp.m_alias != INVALID_SYMBOL_ID && text_of(imp.m_alias) == alias_text) return true;
    if (imp.m_strict_alias) return false;
    const std::string_view full = text_of(imp.m_name);
    return full == alias_text || last_segment(full) == alias_text;
}

/// How many leading segments of `path` are the import's prefix (`shapes::geometry::area` -> 2); 0 when they are not, or
/// when nothing would be left after them.
size_t prefix_length(const ImportedModule& imp, const std::vector<SymbolID>& path) {
    if (imp.m_alias != INVALID_SYMBOL_ID) {
        const std::string_view alias = text_of(imp.m_alias);
        size_t count = 0, at = 0;
        bool same = true;
        while (same) {
            const size_t end = alias.find("::", at);
            const std::string_view part = alias.substr(at, end == std::string_view::npos ? std::string_view::npos : end - at);
            same = count < path.size() && text_of(path[count]) == part;
            ++count;
            if (end == std::string_view::npos) break;
            at = end + 2;
        }
        if (same && count < path.size()) return count;
    }
    if (!imp.m_strict_alias && path.size() >= 2 && alias_matches(imp, text_of(path[0]))) return 1;
    return 0;
}

} // namespace

std::vector<std::pair<SymbolID, const DeclNode*>> SymbolTablePass0::public_names() const {
    std::map<SymbolID, const DeclNode*> names;
    auto add = [&](SymbolID name, const DeclNode* decl) {
        if (decl != nullptr && decl->m_is_active && decl->m_is_pub && name != INVALID_SYMBOL_ID) names.try_emplace(name, decl);
    };
    for (const auto& [key, fns] : m_functions) {
        for (const FunctionDeclNode* fn : fns) {
            if (fn->m_owner != INVALID_SYMBOL_ID) continue;
            if (fn->m_namespace == INVALID_SYMBOL_ID) {
                add(overload_base(key), fn);   // `f(i32)`: the program wrote `f`
            } else {
                // a namespace is a name too: `geo` of `geo::area`
                const std::string_view ns = text_of(fn->m_namespace);
                add(StringInterner::get().intern(std::string(ns.substr(0, ns.find("::")))), fn);
            }
        }
    }
    for (const auto& [key, global] : m_globals) {
        if (global->m_namespace == INVALID_SYMBOL_ID) add(key, global);
    }
    for (const auto& [key, decl] : m_classes) add(key, decl);
    for (const auto& [key, decl] : m_enums) add(key, decl);
    for (const auto& [key, decl] : m_interfaces) add(key, decl);
    for (const auto& [key, decl] : m_rulesets) add(key, decl);
    for (const auto& [key, decl] : m_blueprints) add(key, decl);
    for (const auto& [key, decl] : m_type_aliases) add(key, decl);
    for (const auto& [name, decl] : m_use_exports) names.try_emplace(name, decl);
    return {names.begin(), names.end()};
}

FunctionDeclNode* SymbolTablePass0::find_function(SymbolID name) const {
    auto it = m_functions.find(name);
    if (it != m_functions.end() && !it->second.empty()) return it->second.front();
    for (const ImportedModule& imp : m_views) {
        if (imp.m_table == nullptr) continue;
        if (imp.hides(name)) continue;                     // `#import {print} as {lib_print}`: `print` is written `lib_print`
        const SymbolID original = imp.original_of(name);   // `#import {print} as {lib_print}`: `lib_print` is `print` there
        auto imp_it = imp.m_table->m_functions.find(original);
        if (imp_it == imp.m_table->m_functions.end()) continue;
        for (FunctionDeclNode* fn : imp_it->second) {
            if (imp.admits(original, fn)) return fn;
        }
    }
    return nullptr;
}

ClassDeclNode* SymbolTablePass0::base_class(const ClassDeclNode* cls) const {
    if (cls == nullptr || cls->m_base == nullptr || cls->m_base->m_kind != TypeNodeKind::Path || cls->m_base->m_path.empty()) return nullptr;
    return find_class(cls->m_base->m_path.back(), cls->m_base->m_decl_module);
}

FunctionDeclNode* SymbolTablePass0::find_method_inherited(SymbolID owner, SymbolID name, SymbolID* declared_in) const {
    constexpr int MAX_DEPTH = 64;   // a cycle of bases is reported elsewhere; this only stops the walk
    for (int depth = 0; depth < MAX_DEPTH && owner != INVALID_SYMBOL_ID; ++depth) {
        if (FunctionDeclNode* method = find_method(owner, name)) {
            if (declared_in != nullptr) *declared_in = owner;
            return method;
        }
        const ClassDeclNode* base = base_class(find_class(owner));
        owner = base != nullptr ? base->m_name : INVALID_SYMBOL_ID;
    }
    return nullptr;
}

FunctionDeclNode* SymbolTablePass0::find_method_inherited(const ClassDeclNode* cls, SymbolID name, SymbolID* declared_in) const {
    constexpr int MAX_DEPTH = 64;   // a cycle of bases is reported elsewhere; this only stops the walk
    for (int depth = 0; depth < MAX_DEPTH && cls != nullptr; ++depth) {
        if (FunctionDeclNode* method = find_method(cls, name)) {
            if (declared_in != nullptr) *declared_in = cls->m_name;
            return method;
        }
        cls = base_class(cls);
    }
    return nullptr;
}

FunctionDeclNode* SymbolTablePass0::find_method(SymbolID owner, SymbolID name, SymbolID module) const {
    const SymbolTablePass0* table = table_of(module);
    if (table != nullptr && table != this) {
        // The type's own module first: a class of this module with the same name has methods of its own.
        if (const ClassDeclNode* cls = table->find_local_class(owner)) {
            for (FunctionDeclNode* method : cls->m_methods) {
                if (method->m_name == name) return method;
            }
        }
        if (const auto impls = table->m_methods.find(owner); impls != table->m_methods.end()) {
            for (FunctionDeclNode* method : impls->second) {
                if (method->m_name == name) return method;
            }
        }
    }
    return find_method(owner, name);
}

FunctionDeclNode* SymbolTablePass0::find_method(SymbolID owner, SymbolID name) const {
    auto search = [&](const SymbolTablePass0& table, const ImportedModule* view) -> FunctionDeclNode* {
        if (view != nullptr && !view->admits_name(owner)) return nullptr;
        auto cls = table.m_classes.find(owner);
        const bool class_ok = cls != table.m_classes.end() && (view == nullptr || view->admits_file(cls->second->m_file));
        if (class_ok) {
            for (FunctionDeclNode* method : cls->second->m_methods) {
                if (method->m_name == name) return method;
            }
        }
        auto impls = table.m_methods.find(owner);
        if (impls != table.m_methods.end()) {
            for (FunctionDeclNode* method : impls->second) {
                if (method->m_name != name) continue;
                if (view == nullptr || class_ok || view->admits_file(method->m_file)) return method;
            }
        }
        return nullptr;
    };
    if (FunctionDeclNode* local = search(*this, nullptr)) return local;
    for (const ImportedModule& imp : m_views) {
        if (imp.m_table == nullptr) continue;
        if (FunctionDeclNode* found = search(*imp.m_table, &imp)) return found;
    }
    return nullptr;
}

const void* const* SymbolTablePass0::view_cache_find(std::uint32_t kind, SymbolID name) const {
    if (m_view_cache_views != m_views.size() || m_view_cache_generation != s_generation) {
        m_view_cache.clear();
        m_view_cache_views = m_views.size();
        m_view_cache_generation = s_generation;
        return nullptr;
    }
    const auto found = m_view_cache.find((static_cast<std::uint64_t>(kind) << 32) | name);
    return found == m_view_cache.end() ? nullptr : &found->second;
}

void SymbolTablePass0::view_cache_store(std::uint32_t kind, SymbolID name, const void* answer) const {
    m_view_cache.emplace((static_cast<std::uint64_t>(kind) << 32) | name, answer);
}

template <class Map>
typename Map::mapped_type SymbolTablePass0::find_in_views(Map SymbolTablePass0::* map, std::uint32_t kind, SymbolID name) const {
    using Decl = typename Map::mapped_type;
    if (const void* const* cached = view_cache_find(kind, name)) return static_cast<Decl>(const_cast<void*>(*cached));
    Decl answer = nullptr;
    for (const ImportedModule& imp : m_views) {
        if (imp.m_table == nullptr) continue;
        if (imp.m_macro_home && !imp.m_aliases.contains(name)) continue;
        const SymbolID original = imp.original_of(name);
        const Map& found_in = imp.m_table->*map;
        const auto imp_it = found_in.find(original);
        if (imp_it != found_in.end() && imp.admits(original, imp_it->second)) {
            answer = imp_it->second;
            break;
        }
    }
    view_cache_store(kind, name, answer);
    return answer;
}

const SymbolTablePass0* SymbolTablePass0::table_of(SymbolID module) const {
    if (module == INVALID_SYMBOL_ID || module == m_own_module) return this;
    if (const void* const* cached = view_cache_find(7, module)) return static_cast<const SymbolTablePass0*>(*cached);
    const SymbolTablePass0* const found = table_of_uncached(module);
    view_cache_store(7, module, found);
    return found;
}

const SymbolTablePass0* SymbolTablePass0::table_of_uncached(SymbolID module) const {
    std::vector<const SymbolTablePass0*> pending{this};
    std::set<const SymbolTablePass0*> seen{this};
    while (!pending.empty()) {
        const SymbolTablePass0* table = pending.back();
        pending.pop_back();
        for (const ImportedModule& imp : table->m_views) {
            if (imp.m_table == nullptr || !seen.insert(imp.m_table).second) continue;
            if (imp.m_table->m_own_module == module) return imp.m_table;
            pending.push_back(imp.m_table);
        }
    }
    return nullptr;
}

ClassDeclNode* SymbolTablePass0::find_class(SymbolID name, SymbolID module) const {
    const SymbolTablePass0* table = table_of(module);
    if (table == nullptr || table == this) return find_class(name);
    ClassDeclNode* found = table->find_local_class(name);
    return found != nullptr ? found : find_class(name);
}

InterfaceDeclNode* SymbolTablePass0::find_interface(SymbolID name, SymbolID module) const {
    const SymbolTablePass0* table = table_of(module);
    if (table == nullptr || table == this) return find_interface(name);
    InterfaceDeclNode* found = table->find_interface(name);
    return found != nullptr ? found : find_interface(name);
}

EnumDeclNode* SymbolTablePass0::find_enum(SymbolID name, SymbolID module) const {
    const SymbolTablePass0* table = table_of(module);
    if (table == nullptr || table == this) return find_enum(name);
    EnumDeclNode* found = table->find_local_enum(name);
    return found != nullptr ? found : find_enum(name);
}

TypeAliasDeclNode* SymbolTablePass0::find_type_alias(SymbolID name) const {
    auto it = m_type_aliases.find(name);
    if (it != m_type_aliases.end()) return it->second;
    return find_in_views(&SymbolTablePass0::m_type_aliases, 1, name);
}

const TypeAliasDeclNode* SymbolTablePass0::alias_named_by(const TypeNode* type) const {
    if (type->m_kind != TypeNodeKind::Path || type->m_path.empty() || type->m_decl_module != INVALID_SYMBOL_ID) return nullptr;
    const SymbolID name = type->m_path.back();
    if (type->m_path.size() == 1) return find_type_alias(name);
    for (const ImportedModule& imp : m_views) {   // `geo::Grid`
        if (imp.m_table == nullptr || prefix_length(imp, type->m_path) + 1 != type->m_path.size()) continue;
        const TypeAliasDeclNode* alias = imp.m_table->find_local_type_alias(name);
        if (alias != nullptr && imp.admits(name, alias, true)) return alias;
    }
    return nullptr;
}

TypeNode* SymbolTablePass0::copy_type(const TypeNode* type, const std::map<SymbolID, const TypeNode*>& arguments) const {
    if (type == nullptr) return nullptr;
    if (type->m_kind == TypeNodeKind::Path && type->m_path.size() == 1 && type->m_generic_args.empty()) {
        const auto argument = arguments.find(type->m_path.front());
        if (argument != arguments.end()) return copy_type(argument->second, {});   // a parameter of the alias
    }
    auto copy = std::make_unique<TypeNode>(*type);
    for (GenericArg& arg : copy->m_generic_args) arg.m_type = copy_type(arg.m_type, arguments);
    copy->m_inner = copy_type(type->m_inner, arguments);
    for (TypeNode*& param : copy->m_param_types) param = copy_type(param, arguments);
    m_alias_nodes.push_back(std::move(copy));
    return m_alias_nodes.back().get();
}

void SymbolTablePass0::expand_and_resolve(TypeNode* type, const std::string& file, int depth) const {
    if (type == nullptr) return;
    if (type->m_kind == TypeNodeKind::Path) {
        while (const TypeAliasDeclNode* alias = alias_named_by(type)) {
            const std::string name(text_of(alias->m_name));
            if (++depth > 32) {
                m_diag.error(type->m_span, "T0015", "the type alias '" + name + "' stands for itself (directly or through other aliases)");
                return;
            }
            if (const SymbolTablePass0* owner = table_of(alias->m_module); owner != nullptr && owner != this && !owner->is_accessible(alias, file)) {
                m_diag.error(type->m_span, "T0015", "the type alias '" + name + "' is private to '" +
                                           std::filesystem::path(std::string(alias->m_file)).filename().string() + "'; declare it `pub` to use it from another module");
                return;
            }
            std::vector<const TypeNode*> given;
            for (const GenericArg& arg : type->m_generic_args) {
                if (arg.m_type != nullptr) given.push_back(arg.m_type);
            }
            if (given.size() != alias->m_type_params.size() || given.size() != type->m_generic_args.size()) {
                m_diag.error(type->m_span, "T0015", "the type alias '" + name + "' takes " + std::to_string(alias->m_type_params.size()) +
                                           " type argument(s), not " + std::to_string(type->m_generic_args.size()));
                return;
            }
            std::map<SymbolID, const TypeNode*> arguments;
            for (size_t i = 0; i < given.size(); ++i) arguments[alias->m_type_params[i].m_name] = given[i];
            const TypeNode* expanded = copy_type(alias->m_type, arguments);
            if (expanded == nullptr) return;
            const SourceSpan written = type->m_span;
            *type = *expanded;   // transparent: from here on the type is what the alias stands for
            type->m_span = written;
        }
        if (type->m_kind == TypeNodeKind::Path && type->m_decl_module == INVALID_SYMBOL_ID && !type->m_path.empty()) {
            const SymbolID name = type->m_path.back();
            const DeclNode* decl = nullptr;
            if (type->m_path.size() >= 2) {
                // `shapes::Point`: the type of the import reached through that prefix
                for (const ImportedModule& imp : m_views) {
                    if (imp.m_table == nullptr || prefix_length(imp, type->m_path) + 1 != type->m_path.size()) continue;
                    decl = imp.m_table->find_local_class(name);
                    if (decl == nullptr) decl = imp.m_table->find_local_enum(name);
                    if (decl == nullptr) decl = imp.m_table->find_local_interface(name);
                    if (decl != nullptr && imp.admits(name, decl, true)) break;
                    decl = nullptr;
                }
            }
            if (decl == nullptr) decl = find_class(name);
            if (decl == nullptr) decl = find_enum(name);
            if (decl != nullptr) type->m_decl_module = decl->m_module;   // the same module HIR gives the type (INVALID when the declaration has none)
        }
    }
    for (const GenericArg& arg : type->m_generic_args) expand_and_resolve(arg.m_type, file, depth);
    expand_and_resolve(type->m_inner, file, depth);
    for (TypeNode* param : type->m_param_types) expand_and_resolve(param, file, depth);
}

void SymbolTablePass0::resolve_expr_path(PathExpr* path) const {
    if (path->m_decl_module == INVALID_SYMBOL_ID && path->m_segments.size() >= 2) {
        // `Ints::create()`, `kit::Table<i32>::create()` with `type Ints = Vec<i32>;`: everything before the last segment names a type alias
        auto named = std::make_unique<TypeNode>();
        named->m_kind = TypeNodeKind::Path;
        named->m_path.assign(path->m_segments.begin(), path->m_segments.end() - 1);
        named->m_span = path->m_span;
        if (path->m_generic_at + 2 == path->m_segments.size()) named->m_generic_args = path->m_generic_args;
        if (alias_named_by(named.get()) != nullptr) {
            m_alias_nodes.push_back(std::move(named));
            TypeNode* type = m_alias_nodes.back().get();
            expand_and_resolve(type, std::string(m_diag.current_file()), 0);
            if (type->m_kind != TypeNodeKind::Path || type->m_path.empty() || alias_named_by(type) != nullptr) return;   // not a type with functions, or reported
            const SymbolID last = path->m_segments.back();
            path->m_segments = type->m_path;
            if (type->m_decl_module != INVALID_SYMBOL_ID) path->m_segments = {type->m_path.back()};   // `core::Vec`: found by its module, as below
            path->m_segments.push_back(last);
            path->m_generic_args = type->m_generic_args;
            path->m_generic_at = static_cast<uint32_t>(path->m_segments.size() - 2);
            path->m_decl_module = type->m_decl_module;
        }
    }
    if (path->m_decl_module != INVALID_SYMBOL_ID || path->m_segments.size() < 3) return;
    // `kit::Stack<i32>::of`, `kit::Color::Red`, `kit::geometry::Shape::make`: a type of the import reached through that prefix
    // loses the prefix, and the path keeps the type's module, so every later lookup reads the type of that import.
    for (const ImportedModule& imp : m_views) {
        if (imp.m_table == nullptr) continue;
        const size_t prefix = prefix_length(imp, path->m_segments);
        if (prefix == 0 || prefix + 2 > path->m_segments.size()) continue;
        const SymbolID name = path->m_segments[prefix];
        const DeclNode* decl = imp.m_table->find_local_class(name);
        if (decl == nullptr) decl = imp.m_table->find_local_enum(name);
        if (decl == nullptr || !imp.admits(name, decl, true)) continue;
        if (!path->m_generic_args.empty() && path->m_generic_at < prefix) {
            m_diag.error(path->m_span, "T0016", "type arguments follow the type's name, not the prefix: '" + std::string(text_of(path->m_segments[path->m_generic_at])) +
                                       "::...::" + std::string(text_of(name)) + "<...>'");
            path->m_generic_args.clear();   // reported: the path still names the type, so nothing else is reported about it
        }
        path->m_segments.erase(path->m_segments.begin(), path->m_segments.begin() + static_cast<std::ptrdiff_t>(prefix));
        if (!path->m_generic_args.empty()) path->m_generic_at -= static_cast<uint32_t>(prefix);
        path->m_decl_module = decl->m_module != INVALID_SYMBOL_ID ? decl->m_module : imp.m_table->own_module();
        return;
    }
}

/// The N of `[T; N]`: a constant expression of this module (a literal, a `constx`, arithmetic on them), at least 1.
void SymbolTablePass0::resolve_array_length(TypeNode* type) const {
    if (type->m_array_length != 0 || type->m_expr == nullptr) return;
    const ConstEvaluator evaluator(m_definitions, m_diag, m_target.m_pointer_width, INVALID_SYMBOL_ID, nullptr, &m_facts);
    const std::optional<ConstValue> value = evaluator.evaluate(type->m_expr, false);
    if (!value || value->m_kind != ConstValue::Kind::Int || value->m_wide) {
        m_diag.error(type->m_expr->m_span, "T0017", "the length of an array is a constant integer: a literal, a 'constx' or arithmetic on them, as in [u8; 16]");
        return;
    }
    if ((!value->m_unsigned && value->m_int <= 0) || (value->m_unsigned && value->m_int == 0)) {
        m_diag.error(type->m_expr->m_span, "T0017", "an array holds at least one element");
        return;
    }
    type->m_array_length = static_cast<uint64_t>(value->m_int);
    if (type->m_is_simd && (type->m_array_length < 2 || type->m_array_length > 64 || (type->m_array_length & (type->m_array_length - 1)) != 0)) {
        m_diag.error(type->m_expr->m_span, "T0017", "a 'Simd' or 'Mask' has 2, 4, 8, 16, 32 or 64 lanes");
    }
}

void SymbolTablePass0::bind_macro_names() {
    if (m_macro_names_bound) return;
    m_macro_names_bound = true;
    const auto base = [](std::string_view module) { return module.substr(0, module.find('[')); };
    const auto declares = [](const SymbolTablePass0& table, SymbolID name) {
        return table.m_overloads.contains(name) || table.m_functions.contains(name) || table.m_globals.contains(name) ||
               table.m_classes.contains(name) || table.m_enums.contains(name) || table.m_interfaces.contains(name) ||
               table.m_type_aliases.contains(name) || table.m_blueprints.contains(name) || table.m_rulesets.contains(name);
    };
    // The macro's module as this module sees it (an import), or nullptr (the own module, or not imported).
    const auto view_of = [&](std::string_view home) -> const ImportedModule* {
        if (base(home) == base(text_of(m_own_module))) return nullptr;
        for (const ImportedModule& imp : m_views) {
            if (imp.m_table != nullptr && !imp.m_macro_home && base(text_of(imp.m_name)) == base(home)) return &imp;
        }
        return nullptr;
    };
    // A class or enum named `name` as the macro's module finds it: its own, else one of its imports'.
    const auto home_type = [&](const ImportedModule& view, SymbolID name) -> const DeclNode* {
        const auto local = [](const SymbolTablePass0& table, SymbolID key) -> const DeclNode* {
            if (const DeclNode* cls = table.find_local_class(key)) return cls;
            return table.find_local_enum(key);
        };
        if (const DeclNode* own = local(*view.m_table, name)) return own;
        for (const ImportedModule& imp : view.m_table->m_views) {
            if (imp.m_table == nullptr || !imp.admits_name(name)) continue;
            if (const DeclNode* found = local(*imp.m_table, name); found != nullptr && imp.admits_file(found->m_file)) return found;
        }
        return nullptr;
    };
    const auto use = [&](const SourceSpan span, const DeclNode* decl) {
        m_macro_uses.emplace(std::string(m_diag.current_file()), span.m_start.m_offset, decl->m_module);
    };
    const auto not_at_home = [&](const SourceSpan span, std::string_view home, SymbolID name, bool found_here) {
        if (!found_here) return;
        m_diag.warning(span, "the macro's module '" + std::string(base(home)) + "' has no '" + std::string(text_of(name)) +
                             "', so the name is looked up where the macro is used; pass it to the macro as an `ident` if that is meant");
    };
    // `ns::f`, `io::print`, `geo::Shape::make`: what the leading segments name in the macro's module (one of its namespaces or
    // types, or the prefix of one of its imports) decides the table the rest is read in. The path is rewritten to start with a
    // prefix of its own (`(lib)::ns::f`) that a qualified-only view of that table answers, so every lookup of a qualified path
    // finds it as it finds `kit::ns::f`. Returns that table's module, or INVALID when the macro's module does not have the path.
    const auto prefix_of = [&](const SymbolTablePass0* owner) {
        auto [slot, added] = m_macro_prefixes.try_emplace(owner, INVALID_SYMBOL_ID);
        if (added) {
            slot->second = StringInterner::get().intern("(" + std::string(text_of(owner->m_own_module)) + ")");
            ImportedModule prefixed;
            prefixed.m_name = owner->m_own_module;
            prefixed.m_table = owner;
            prefixed.m_alias = slot->second;
            prefixed.m_strict_alias = true;
            prefixed.m_qualified_only = true;   // reached only through the prefix: nothing of it is visible unqualified
            prefixed.m_direct = false;
            m_views.push_back(std::move(prefixed));
        }
        return slot->second;
    };
    // A path another instance of this module rewrote already (`(lib)::ns::f`): this table needs the view too.
    const auto rebased = [&](const std::vector<SymbolID>& path, const SourceSpan span) {
        const std::string_view first = text_of(path.front());
        if (!first.starts_with('(') || !first.ends_with(')')) return false;
        const SymbolID module = StringInterner::get().intern(first.substr(1, first.size() - 2));
        if (const SymbolTablePass0* owner = table_of(module); owner != nullptr && owner != this) {
            prefix_of(owner);
            m_macro_uses.emplace(std::string(m_diag.current_file()), span.m_start.m_offset, module);
        }
        return true;
    };
    const auto rebase = [&](std::vector<SymbolID>& path, std::string_view home) -> SymbolID {
        const ImportedModule* view = view_of(home);
        if (view == nullptr || path.size() < 2) return INVALID_SYMBOL_ID;
        const SymbolTablePass0& macro_table = *view->m_table;
        const SymbolTablePass0* owner = nullptr;
        size_t skip = 0;
        if (macro_table.m_namespaces.contains(path.front()) || macro_table.find_local_class(path.front()) != nullptr ||
            macro_table.find_local_enum(path.front()) != nullptr) {
            owner = &macro_table;
        } else {
            for (const ImportedModule& imp : macro_table.m_views) {
                if (imp.m_table == nullptr) continue;
                if (const size_t length = prefix_length(imp, path); length > 0) {
                    owner = imp.m_table;
                    skip = length;
                    break;
                }
            }
        }
        if (owner == nullptr) return INVALID_SYMBOL_ID;
        const SymbolID prefix = prefix_of(owner);
        path.erase(path.begin(), path.begin() + static_cast<std::ptrdiff_t>(skip));
        path.insert(path.begin(), prefix);
        return owner->m_own_module;
    };
    for (const ModuleAST* file : m_files) {
        if (!file->m_declarations.empty()) m_diag.set_current_file(std::string(file->m_declarations.front()->m_file));
        // `ns::Point`, `io::Writer`
        for (TypeNode* type : file->m_type_paths) {
            if (type->m_home == INVALID_SYMBOL_ID || type->m_kind != TypeNodeKind::Path || type->m_path.size() < 2 || rebased(type->m_path, type->m_span)) continue;
            if (const SymbolID module = rebase(type->m_path, text_of(type->m_home)); module != INVALID_SYMBOL_ID) {
                m_macro_uses.emplace(std::string(m_diag.current_file()), type->m_span.m_start.m_offset, module);
            }
        }
        // `ns::f`, `io::print`, `ns::Shape::make` (`Shape::make` of the macro's own type is below)
        for (PathExpr* path : file->m_expr_paths) {
            if (path->m_home == INVALID_SYMBOL_ID || path->m_segments.size() < 2 || rebased(path->m_segments, path->m_span)) continue;
            if (const ImportedModule* view = view_of(text_of(path->m_home));
                view != nullptr && path->m_segments.size() == 2 && home_type(*view, path->m_segments.front()) != nullptr) continue;
            const size_t before = path->m_segments.size();
            if (const SymbolID module = rebase(path->m_segments, text_of(path->m_home)); module != INVALID_SYMBOL_ID) {
                const size_t after = path->m_segments.size();
                path->m_generic_at = static_cast<uint32_t>(std::max<std::ptrdiff_t>(0, static_cast<std::ptrdiff_t>(path->m_generic_at) +
                                                                                         static_cast<std::ptrdiff_t>(after) - static_cast<std::ptrdiff_t>(before)));
                m_macro_uses.emplace(std::string(m_diag.current_file()), path->m_span.m_start.m_offset, module);
            }
        }
        // `Point`, `Point { ... }`: a type the macro's module has is that module's
        for (TypeNode* type : file->m_type_paths) {
            if (type->m_home == INVALID_SYMBOL_ID || type->m_kind != TypeNodeKind::Path || type->m_path.size() != 1) continue;
            const SymbolID name = type->m_path.front();
            const ImportedModule* view = view_of(text_of(type->m_home));
            const DeclNode* decl = view != nullptr ? home_type(*view, name) : nullptr;
            if (decl != nullptr) {
                type->m_decl_module = decl->m_module;
                use(type->m_span, decl);
            } else if (view != nullptr && type->m_decl_module == INVALID_SYMBOL_ID) {
                not_at_home(type->m_span, text_of(type->m_home), name, find_class(name) != nullptr || find_enum(name) != nullptr);
            }
        }
        // `Point::make()`, `Color::Red`
        for (PathExpr* path : file->m_expr_paths) {
            if (path->m_home == INVALID_SYMBOL_ID || path->m_segments.size() != 2) continue;
            const SymbolID name = path->m_segments.front();
            const ImportedModule* view = view_of(text_of(path->m_home));
            const DeclNode* decl = view != nullptr ? home_type(*view, name) : nullptr;
            if (decl != nullptr) {
                path->m_decl_module = decl->m_module;
                use(path->m_span, decl);
            }
        }
        for (IdentifierExpr* id : file->m_home_names) {
            // another instance of this module may have bound it already: `lib::helper` is `helper`
            const std::string written(text_of(id->m_identifier));
            const size_t cut = written.rfind("::");
            const SymbolID name = cut == std::string::npos ? id->m_identifier : StringInterner::get().intern(written.substr(cut + 2));
            const std::string_view home = text_of(id->m_home);
            const ImportedModule* view = view_of(home);
            if (view == nullptr) continue;
            // where the macro's module finds the name: among its own declarations, else through one of its imports
            const SymbolTablePass0* owner = declares(*view->m_table, name) ? view->m_table : nullptr;
            SymbolID original = name;
            for (const ImportedModule& imp : view->m_table->m_views) {
                if (owner != nullptr) break;
                if (imp.m_table == nullptr || imp.hides(name)) continue;
                if (const SymbolID inner = imp.original_of(name); imp.admits_name(inner) && declares(*imp.m_table, inner)) {
                    owner = imp.m_table;
                    original = inner;
                }
            }
            if (owner == nullptr) {
                not_at_home(id->m_span, home, name, find_function(name) != nullptr || find_global(name) != nullptr);
                continue;
            }
            const SymbolID given = StringInterner::get().intern(std::string(base(home)) + "::" + std::string(text_of(name)));
            id->m_identifier = given;
            m_macro_names.insert(given);
            auto [slot, added] = m_macro_views.try_emplace(owner, m_views.size());
            if (added) {
                ImportedModule hidden;
                hidden.m_name = owner->m_own_module;
                hidden.m_table = owner;
                hidden.m_strict_alias = true;
                hidden.m_direct = false;
                hidden.m_macro_home = true;
                m_views.push_back(std::move(hidden));
            }
            m_views[slot->second].m_aliases[given] = original;
        }
    }
    if (!m_macro_names.empty() || !m_macro_prefixes.empty()) ++s_generation;   // the lookups through views may answer differently now
}

bool SymbolTablePass0::is_macro_use(const DeclNode* decl, const SourceSpan span, std::string_view file) const {
    return decl != nullptr && !m_macro_uses.empty() &&
           m_macro_uses.contains({std::string(file), span.m_start.m_offset, decl->m_module});
}

void SymbolTablePass0::resolve_type_paths() const {
    for (const ModuleAST* file : m_files) {
        const std::string path = file->m_declarations.empty() ? std::string() : std::string(file->m_declarations.front()->m_file);
        if (!path.empty()) m_diag.set_current_file(path);
        for (TypeNode* type : file->m_type_paths) {
            if (type->m_kind == TypeNodeKind::Array) resolve_array_length(type);
            else expand_and_resolve(type, path, 0);
        }
        for (PathExpr* expr : file->m_expr_paths) resolve_expr_path(expr);
    }
    for (DeclNode* decl : m_active_decls) {
        if (auto* cls = fast_cast<ClassDeclNode*>(decl)) sort_class_header(cls);
    }
}

InterfaceDeclNode* SymbolTablePass0::header_interface(const TypeNode* entry) const {
    if (entry == nullptr || entry->m_kind != TypeNodeKind::Path || entry->m_path.empty()) return nullptr;
    if (find_class(entry->m_path.back(), entry->m_decl_module) != nullptr) return nullptr;
    return find_interface(entry->m_path.back(), entry->m_decl_module);
}

void SymbolTablePass0::sort_class_header(ClassDeclNode* cls) const {
    const SymbolID super = StringInterner::get().intern("super");
    if (cls->m_base != nullptr && header_interface(cls->m_base) != nullptr) {
        cls->m_interfaces.insert(cls->m_interfaces.begin(), cls->m_base);
        cls->m_base = nullptr;
        if (!cls->m_fields.empty() && cls->m_fields.front().m_name == super) cls->m_fields.erase(cls->m_fields.begin());
    }
    if (cls->m_base != nullptr) return;
    const auto base = std::ranges::find_if(cls->m_interfaces, [this](const TypeNode* entry) {
        return entry->m_kind == TypeNodeKind::Path && !entry->m_path.empty() && find_class(entry->m_path.back(), entry->m_decl_module) != nullptr;
    });
    if (base == cls->m_interfaces.end()) return;
    cls->m_base = *base;
    cls->m_interfaces.erase(base);
    ParameterDecl super_field(super, cls->m_base);
    super_field.m_span = cls->m_base->m_span;
    cls->m_fields.insert(cls->m_fields.begin(), super_field);
}

ClassDeclNode* SymbolTablePass0::find_class(SymbolID name) const {
    auto it = m_classes.find(name);
    if (it != m_classes.end()) return it->second;
    return find_in_views(&SymbolTablePass0::m_classes, 2, name);
}

InterfaceDeclNode* SymbolTablePass0::find_interface(SymbolID name) const {
    auto it = m_interfaces.find(name);
    if (it != m_interfaces.end()) return it->second;
    return find_in_views(&SymbolTablePass0::m_interfaces, 3, name);
}

RulesetDeclNode* SymbolTablePass0::find_ruleset(SymbolID name) const {
    auto it = m_rulesets.find(name);
    if (it != m_rulesets.end()) return it->second;
    return find_in_views(&SymbolTablePass0::m_rulesets, 4, name);
}

VarDeclNode* SymbolTablePass0::find_global(SymbolID name) const {
    auto it = m_globals.find(name);
    if (it != m_globals.end()) return it->second;
    for (const ImportedModule& imp : m_views) {
        if (imp.m_table == nullptr) continue;
        if (imp.hides(name)) continue;
        const SymbolID original = imp.original_of(name);
        auto imp_it = imp.m_table->m_globals.find(original);
        if (imp_it != imp.m_table->m_globals.end() && imp.admits(original, imp_it->second)) return imp_it->second;
    }
    return nullptr;
}

BlueprintDeclNode* SymbolTablePass0::find_blueprint(SymbolID name) const {
    auto it = m_blueprints.find(name);
    if (it != m_blueprints.end()) return it->second;
    return find_in_views(&SymbolTablePass0::m_blueprints, 5, name);
}

EnumDeclNode* SymbolTablePass0::find_enum(SymbolID name) const {
    auto it = m_enums.find(name);
    if (it != m_enums.end()) return it->second;
    return find_in_views(&SymbolTablePass0::m_enums, 6, name);
}


bool SymbolTablePass0::is_known_global(SymbolID name) const {
    auto known_locally = [](const SymbolTablePass0& t, SymbolID key) {
        return t.m_functions.contains(key) || t.m_classes.contains(key) || t.m_interfaces.contains(key) || t.m_rulesets.contains(key) ||
               t.m_blueprints.contains(key) || t.m_enums.contains(key) || t.m_globals.contains(key) ||
               t.m_definitions.contains(key);
    };
    if (known_locally(*this, name)) return true;
    for (const ImportedModule& imp : m_views) {
        const SymbolID original = imp.original_of(name);
        if (imp.m_table != nullptr && !imp.hides(name) && imp.admits_name(original) && known_locally(*imp.m_table, original)) return true;
    }
    return false;
}

bool SymbolTablePass0::is_import_alias(SymbolID alias) const {
    const std::string_view alias_text = text_of(alias);
    for (const ImportedModule& imp : m_views) {
        if (alias_matches(imp, alias_text)) return true;
        // the first segment of a longer prefix (`shapes` of `shapes::geometry`)
        if (imp.m_alias != INVALID_SYMBOL_ID && text_of(imp.m_alias).starts_with(std::string(alias_text) + "::")) return true;
    }
    return false;
}

FunctionDeclNode* SymbolTablePass0::find_function_in_import(SymbolID alias, SymbolID name) const {
    const std::string_view alias_text = text_of(alias);
    for (const ImportedModule& imp : m_views) {
        if (imp.m_table == nullptr || !alias_matches(imp, alias_text)) continue;
        auto it = imp.m_table->m_functions.find(name);
        if (it == imp.m_table->m_functions.end()) continue;
        for (FunctionDeclNode* fn : it->second) {
            if (imp.admits(name, fn, true)) return fn;
        }
    }
    return nullptr;
}

bool SymbolTablePass0::is_namespace(SymbolID qualified) const {
    if (m_namespaces.contains(qualified)) return true;
    for (const ImportedModule& imp : m_views) {
        if (imp.m_table != nullptr && imp.admits_name(qualified) && imp.m_table->m_namespaces.contains(qualified)) return true;
    }
    return false;
}

FunctionDeclNode* SymbolTablePass0::find_namespace_function(const std::vector<SymbolID>& path, SymbolID current) const {
    if (path.size() < 2) return nullptr;
    const SymbolID joined = join_path(path, 0);
    for (SymbolID ns = current; ; ns = parent_namespace(ns)) {
        auto it = m_functions.find(qualify(ns, joined));
        if (it != m_functions.end() && !it->second.empty()) return it->second.front();
        if (ns == INVALID_SYMBOL_ID) break;
    }
    // `ns::f` where `ns` is a namespace of an imported module (imported names are visible unqualified).
    for (const ImportedModule& imp : m_views) {
        if (imp.m_table == nullptr) continue;
        auto it = imp.m_table->m_functions.find(joined);
        if (it == imp.m_table->m_functions.end()) continue;
        for (FunctionDeclNode* fn : it->second) {
            if (imp.admits(joined, fn)) return fn;
        }
    }
    // `prefix::f`, `prefix::ns::f`: the leading segments are an import's prefix, the rest is qualified inside it.
    for (const ImportedModule& imp : m_views) {
        const size_t skip = imp.m_table != nullptr ? prefix_length(imp, path) : 0;
        if (skip == 0) continue;
        const SymbolID rest = join_path(path, skip);
        auto it = imp.m_table->m_functions.find(rest);
        if (it == imp.m_table->m_functions.end()) continue;
        for (FunctionDeclNode* fn : it->second) {
            if (imp.admits(rest, fn, true)) return fn;
        }
    }
    return nullptr;
}

VarDeclNode* SymbolTablePass0::find_namespace_global(const std::vector<SymbolID>& path, SymbolID current) const {
    if (path.size() < 2) return nullptr;
    auto in_table = [](const SymbolTablePass0& table, SymbolID key, const ImportedModule* view, bool through_prefix = false) -> VarDeclNode* {
        auto it = table.m_globals.find(key);
        if (it == table.m_globals.end()) return nullptr;
        return view == nullptr || view->admits(key, it->second, through_prefix) ? it->second : nullptr;
    };
    const SymbolID joined = join_path(path, 0);
    for (SymbolID ns = current; ; ns = parent_namespace(ns)) {
        if (VarDeclNode* local = in_table(*this, qualify(ns, joined), nullptr)) return local;
        if (ns == INVALID_SYMBOL_ID) break;
    }
    for (const ImportedModule& imp : m_views) {
        if (imp.m_table == nullptr) continue;
        if (VarDeclNode* found = in_table(*imp.m_table, joined, &imp)) return found;
    }
    for (const ImportedModule& imp : m_views) {
        const size_t skip = imp.m_table != nullptr ? prefix_length(imp, path) : 0;
        if (skip == 0) continue;
        if (VarDeclNode* found = in_table(*imp.m_table, join_path(path, skip), &imp, true)) return found;
    }
    return nullptr;
}

bool SymbolTablePass0::is_namespace_from(SymbolID current, SymbolID first) const {
    for (SymbolID ns = current; ; ns = parent_namespace(ns)) {
        if (is_namespace(qualify(ns, first))) return true;
        if (ns == INVALID_SYMBOL_ID) break;
    }
    return false;
}

FunctionDeclNode* SymbolTablePass0::find_function_from(SymbolID current_namespace, SymbolID name) const {
    for (SymbolID ns = current_namespace; ns != INVALID_SYMBOL_ID; ns = parent_namespace(ns)) {
        auto it = m_functions.find(qualify(ns, name));
        if (it != m_functions.end() && !it->second.empty()) return it->second.front();
    }
    return find_function(name);
}

std::vector<SymbolID> SymbolTablePass0::modules_giving_function(SymbolID current_namespace, SymbolID name) const {
    for (SymbolID ns = current_namespace; ns != INVALID_SYMBOL_ID; ns = parent_namespace(ns)) {
        if (const auto it = m_functions.find(qualify(ns, name)); it != m_functions.end() && !it->second.empty()) return {};
    }
    if (const auto it = m_functions.find(name); it != m_functions.end() && !it->second.empty()) return {};
    std::vector<SymbolID> modules;
    std::vector<const SymbolTablePass0*> tables;
    for (const ImportedModule& imp : m_views) {
        if (imp.m_table == nullptr || imp.hides(name) || std::ranges::contains(tables, imp.m_table)) continue;
        const SymbolID original = imp.original_of(name);
        const auto found = imp.m_table->m_functions.find(original);
        if (found == imp.m_table->m_functions.end()) continue;
        // only one the importer may call: marked `pub`, `pkg` or `mod` (a private helper of its file never collides)
        const std::pair<SymbolID, SymbolID> key{INVALID_SYMBOL_ID, original};
        const bool exported = imp.m_table->m_pub_functions.contains(key) || imp.m_table->m_pkg_functions.contains(key) ||
                              imp.m_table->m_mod_functions.contains(key);
        if (exported && std::ranges::any_of(found->second, [&](FunctionDeclNode* fn) { return imp.admits(original, fn); })) {
            tables.push_back(imp.m_table);
            modules.push_back(imp.m_name);
        }
    }
    return modules;
}

VarDeclNode* SymbolTablePass0::find_global_from(SymbolID current_namespace, SymbolID name) const {
    for (SymbolID ns = current_namespace; ns != INVALID_SYMBOL_ID; ns = parent_namespace(ns)) {
        auto it = m_globals.find(qualify(ns, name));
        if (it != m_globals.end()) return it->second;
    }
    return find_global(name);
}

bool SymbolTablePass0::marked_by_twin(const DeclNode* decl, const Marks marks) const {
    auto twin = [&](const SymbolTablePass0& table) {
        const auto& functions = marks == Marks::Pub ? table.m_pub_functions : marks == Marks::Pkg ? table.m_pkg_functions : table.m_mod_functions;
        const auto& globals = marks == Marks::Pub ? table.m_pub_globals : marks == Marks::Pkg ? table.m_pkg_globals : table.m_mod_globals;
        if (const auto* fn = fast_cast<const FunctionDeclNode*>(decl)) {
            // Only functions registered in the table have twins: a method written inside a class body stands alone.
            const SymbolID key = fn->m_owner != INVALID_SYMBOL_ID ? fn->m_name : qualify(fn->m_namespace, fn->m_name);
            const auto& group = fn->m_owner != INVALID_SYMBOL_ID ? table.m_methods : table.m_functions;
            const auto found = group.find(fn->m_owner != INVALID_SYMBOL_ID ? fn->m_owner : key);
            if (found == group.end() || !std::ranges::contains(found->second, fn)) return false;
            return functions.contains({fn->m_owner, key});
        }
        if (const auto* var = fast_cast<const VarDeclNode*>(decl)) return globals.contains(qualify(var->m_namespace, var->m_name));
        return false;
    };
    if (twin(*this)) return true;
    for (const ImportedModule& imp : m_views) {
        if (imp.m_table != nullptr && twin(*imp.m_table)) return true;
    }
    return false;
}

bool SymbolTablePass0::is_public(const DeclNode* decl) const {
    return decl == nullptr || decl->m_is_pub || marked_by_twin(decl, Marks::Pub);
}

bool SymbolTablePass0::is_package_visible(const DeclNode* decl) const {
    return decl != nullptr && (decl->m_is_pkg || marked_by_twin(decl, Marks::Pkg));
}

bool SymbolTablePass0::is_module_visible(const DeclNode* decl) const {
    return decl != nullptr && (decl->m_is_mod || marked_by_twin(decl, Marks::Mod));
}

bool SymbolTablePass0::is_own_package(SymbolID module) const {
    if (m_module_packages == nullptr || module == INVALID_SYMBOL_ID) return true;
    const auto found = m_module_packages->find(module);
    return found != m_module_packages->end() && found->second == m_own_package;
}

bool SymbolTablePass0::is_accessible(const DeclNode* decl, std::string_view viewing_file) const {
    if (decl == nullptr || decl->m_file.empty() || viewing_file.empty()) return true;
    if (is_public(decl)) return true;
    if (unit_key(decl->m_file) == unit_key(viewing_file)) return true;
    if (is_module_visible(decl) && is_own_module(decl->m_module)) return true;
    if (is_package_visible(decl) && is_own_package(decl->m_module)) return true;
    return false;
}

} // namespace fool
