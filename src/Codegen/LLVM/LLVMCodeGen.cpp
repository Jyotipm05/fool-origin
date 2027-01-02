//
// LLVM backend: MIR -> textual LLVM IR.
//

/**
 * @file LLVMCodeGen.cpp
 * @brief The emitter behind `--emit-llvm` and `--build`; see LLVMCodeGen.ixx for what it covers.
 */

module;

#include <algorithm>
#include <bit>
#include <cstdint>
#include <format>
#include <iterator>
#include <memory>
#include <string_view>
#include <cctype>
#include <cmath>
#include <cstring>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

module fool.llvm;

import fool.common;
import fool.ast;
import fool.hir;
import fool.lexer;

namespace fool::llvm {

using hir::TypeId;

namespace {

std::string name_of(SymbolID id) { return id == INVALID_SYMBOL_ID ? std::string() : std::string(StringInterner::get().resolve(id)); }

/// Thrown inside one function when it uses something the backend does not emit yet; the function is skipped.
struct Unsupported : std::runtime_error {
    explicit Unsupported(const std::string& what) : std::runtime_error(what) {}
};

/// A name in quotes, with the characters LLVM needs escaped: `@"main.identity<i32>"`.
std::string quoted(std::string_view text) {   // read only: a literal or a slice needs no std::string
    std::string out = "\"";
    for (const unsigned char c : text) {
        if (c == '"' || c == '\\' || c < 0x20 || c >= 0x7f) {
            std::format_to(std::back_inserter(out), "\\{:02X}", static_cast<unsigned>(c));   // appended in place, no temporary
        } else {
            out += static_cast<char>(c);
        }
    }
    return out + "\"";
}

/// The bytes a string literal stands for (its text still has the quotes): the escapes of `decode_string_body`.
std::string decode_string(std::string_view literal) {
    std::string bytes;
    std::string error;
    const std::string_view body = literal.size() >= 2 ? literal.substr(1, literal.size() - 2) : std::string_view();
    if (!decode_string_body(body, bytes, error)) throw Unsupported("a string literal with " + error);
    return bytes;
}

/// What `opt!` reports when the optional holds no value.
constexpr const char* NO_VALUE = "'!' found no value (the optional is null)";

/// LLVM spells a floating-point constant as the hex of its double-precision bits (a `float` constant is first rounded to float).
std::string float_constant(double value, unsigned bits) {
    if (bits == 32) value = static_cast<double>(static_cast<float>(value));
    return std::format("0x{:016X}", std::bit_cast<uint64_t>(value));
}

bool has_decl_attribute(const DeclNode* decl, const char* name) {
    for (const AttributeNode& attribute : decl->m_attributes) {
        if (name_of(attribute.m_name) == name) return true;
    }
    return false;
}

bool has_attribute(const FunctionDeclNode* fn, const char* name) {
    for (const AttributeNode& attribute : fn->m_attributes) {
        if (name_of(attribute.m_name) == name) return true;
    }
    return false;
}

/// The LLVM intrinsic of `@intrinsic("llvm.sqrt")` (only the standard library may write it), else empty.
std::string intrinsic_name(const FunctionDeclNode* fn) {
    for (const AttributeNode& attribute : fn->m_attributes) {
        if (name_of(attribute.m_name) == "intrinsic" && !attribute.m_args.empty()) return std::string(attribute.m_args.front().m_value);
    }
    return {};
}

/// `link_name` of an `@extern("C", link_name = "puts")`, else the function's own name.
std::string extern_symbol(const FunctionDeclNode* fn) {
    for (const AttributeNode& attribute : fn->m_attributes) {
        if (name_of(attribute.m_name) != "extern") continue;
        for (const AttributeArg& arg : attribute.m_args) {
            if (name_of(arg.m_key) == "link_name") return std::string(arg.m_value);
        }
    }
    return name_of(fn->m_name);
}

class Emitter {
    // 1. Member variables
    const mir::Module& m_module;
    const EmitOptions& m_options;
    EmitResult m_result;
    std::map<std::string, std::string> m_externs;   ///< symbol -> `declare ...` line (sorted, so the output is stable)
    std::map<std::string, std::string> m_extern_signature;
    std::map<std::string, std::string> m_type_defs;     ///< `%"mod.Point"` -> its body `{ i32, i32 }` (sorted, so the output is stable)
    std::map<TypeId, hir::Type> m_scalar_types;
    std::map<std::string, size_t> m_string_index;       ///< the bytes of a string literal -> the number of its `@.str.N`
    std::vector<std::string> m_string_defs;             ///< the definition line of each `@.str.N`
    std::map<std::string, std::string> m_foreign_globals;   ///< symbol -> `external` declaration of a variable another module defines
    std::set<std::string> m_calls;                      ///< the Fool functions the function being emitted calls
    std::map<std::string, std::string> m_thunks;        ///< symbol of a function used as a value -> the definition of its `.fv` thunk
    bool m_index_check_used{false};                     ///< an array index is checked: the module defines `fool.index_failed`
    bool m_overlap_check_used{false};
    bool m_checking_reference{false};   ///< the address being computed becomes a reference (`--null-check`)
    unsigned m_next_check{0};                           ///< numbers the labels of the index checks
    SourceSpan m_stmt_span;                             ///< the statement being emitted: where an overflow or a division by zero is reported

    // Debug info (see "debug info" below)
    std::vector<std::string> m_md;                          ///< the body of each metadata node `!N`
    std::unordered_map<std::string, size_t> m_md_index;    ///< a uniqued node's body -> its number
    std::string m_cu_file;                                  ///< the compile unit's file: the first function's
    std::unordered_map<std::string, std::string> m_di_files;
    std::unordered_map<TypeId, std::string> m_di_types;
    std::string m_dbg_scope;   ///< the DISubprogram of the function being written (empty: it has no debug info)
    std::unordered_map<std::string, bool> m_std_files;   ///< in_std() of each source file seen
    std::string m_dbg_file;    ///< its DIFile
    std::string m_dbg_start;   ///< the location of its first line
    std::string m_dbg_loc;     ///< the `!dbg` of the instructions written next

    // State of the function being emitted
    const mir::Function* m_fn{nullptr};
    std::string m_body;
    bool m_builds_in_place{false};   ///< the function being emitted is a constructor of a @pinned type (it builds at `%self.out`)
    std::string m_entry_allocas;   ///< the closure environments of the function being emitted: allocated once, in its entry block
    std::string m_frame_builders;  ///< the functions that build async fns' frames
    unsigned m_next_temp{0};
    unsigned m_next_env{0};

    // SSA form (Braun et al., "Simple and Efficient Construction of Static Single Assignment Form"): a local whose address is
    // never needed is an SSA value, not an `alloca` that clang would have to promote. Reads and writes go through the definitions
    // of each block; a block with several predecessors gets a phi when a read needs one, and a phi whose operands are all the same
    // value (or itself) is replaced by that value. Phis are named `%phN_` while the body is written and renamed at the end.
    struct Phi {
        mir::BlockId m_block{0};
        mir::LocalId m_local{0};
        std::vector<std::pair<std::string, mir::BlockId>> m_operands;
        bool m_dead{false};
        std::string m_replacement;
    };
    std::vector<bool> m_promoted;                                          ///< per local: an SSA value
    std::vector<std::vector<mir::BlockId>> m_preds;                        ///< per block, one entry per incoming edge (the virtual entry is blocks.size())
    std::vector<std::unordered_map<mir::LocalId, std::string>> m_defs;     ///< per block: the value each promoted local has at its end (so far)
    std::vector<bool> m_sealed;
    std::vector<std::vector<size_t>> m_incomplete;                         ///< per unsealed block: phis whose operands wait for its predecessors
    std::vector<Phi> m_phis;
    std::vector<std::string> m_end_label;                                  ///< per block: the LLVM label its terminator ends up in
    std::string m_label;                                                   ///< the LLVM label being written
    mir::BlockId m_block{0};                                               ///< the MIR block being written

public:
    // 2. Constructors
    Emitter(const mir::Module& module, const EmitOptions& options) : m_module(module), m_options(options) {}

    // 3. Member functions
    EmitResult run() {
        if (m_options.m_debug_info) m_md.emplace_back();   // !0: the compile unit, written at the end
        std::string functions;
        for (const mir::Function& fn : m_module.m_functions) {
            if (!fn.m_lowered) {
                m_result.m_skipped.push_back({fn.m_name, fn.m_reason, raw_symbol(fn.m_decl, fn.m_name), fn.m_reason_code});
                continue;
            }
            try {
                m_calls.clear();
                functions += emit_function(fn);
                ++m_result.m_emitted;
                if (fn.m_async) {
                    // an async fn is two functions: its poll (the body) and the function that builds its frame
                    m_result.m_functions.push_back({raw_symbol(fn.m_decl, fn.m_name + "#poll"), {m_calls.begin(), m_calls.end()}});
                    m_result.m_functions.push_back({raw_symbol(fn.m_decl, fn.m_name), {}});
                    m_result.m_functions.push_back({raw_symbol(fn.m_decl, fn.m_name + "#drop"), {raw_symbol(fn.m_decl, fn.m_name + "#poll")}});
                } else {
                    m_result.m_functions.push_back({raw_symbol(fn.m_decl, fn.m_name), {m_calls.begin(), m_calls.end()}});
                }
            } catch (const Unsupported& problem) {
                m_result.m_skipped.push_back({fn.m_name, problem.what(), raw_symbol(fn.m_decl, fn.m_name), {}});
            }
        }

        const std::string globals = global_definitions();   // before the string constants are written: an initial value may be a string
        std::string out = "; ModuleID = '" + m_options.m_module_name + "'\n";
        out += "source_filename = " + quoted(m_options.m_module_name) + "\n";
        if (!m_options.m_target_triple.empty()) out += "target triple = " + quoted(m_options.m_target_triple) + "\n";
        for (const SkippedFunction& skipped : m_result.m_skipped) {
            out += "; not emitted: " + one_line(skipped.m_name) + ": " + one_line(skipped.m_reason) + "\n";
        }
        out += "\n";
        for (const auto& [name, body] : m_type_defs) out += name + " = type " + body + "\n";
        if (!m_type_defs.empty()) out += "\n";
        for (const std::string& def : m_string_defs) out += def + "\n";
        if (!m_string_defs.empty()) out += "\n";
        if (!globals.empty()) out += globals + "\n";
        for (const auto& [symbol, line] : m_foreign_globals) out += line + "\n";
        if (!m_foreign_globals.empty()) out += "\n";
        for (const auto& [symbol, line] : m_externs) out += line + "\n";
        if (!m_externs.empty()) out += "\n";
        out += functions;
        out += m_frame_builders;
        if (m_overlap_check_used) out += overlap_check_definition();
        if (m_index_check_used) out += index_failed_definition();
        for (const auto& [symbol, definition] : m_thunks) out += definition;
        // The module's run-time global initializers run before `main`: a lower priority runs first, and the build gives each
        // module a priority after those of the modules it imports.
        const auto init = std::ranges::find(m_module.m_functions, std::string(hir::GLOBAL_INIT_FUNCTION), &mir::Function::m_name);
        if (init != m_module.m_functions.end()) {
            m_result.m_init_symbol = raw_symbol(nullptr, init->m_name);
            if (init->m_lowered && std::ranges::none_of(m_result.m_skipped, [&](const SkippedFunction& skipped) { return skipped.m_symbol == m_result.m_init_symbol; })) {
                out += "\n@llvm.global_ctors = appending global [1 x { i32, ptr, ptr }] [{ i32, ptr, ptr } { i32 " +
                       std::to_string(m_options.m_init_priority) + ", ptr @" + quoted(m_result.m_init_symbol) + ", ptr null }]\n";
            }
        }
        out += debug_metadata();
        m_result.m_ir = std::move(out);
        return std::move(m_result);
    }

private:
    static std::string one_line(std::string text) {
        for (char& c : text) {
            if (c == '\n' || c == '\r') c = ' ';
        }
        return text;
    }

    // ---- debug info ---------------------------------------------------------------------------
    // With m_options.m_debug_info the IR carries debug metadata (CodeView on Windows, DWARF elsewhere): a compile unit, a
    // DISubprogram per function, a DILocation on every instruction (from the MIR spans) and a DILocalVariable for every named
    // local, declared on its slot. The nodes are numbered in m_md (`!N`, the compile unit is !0); equal uniqued nodes share one.

    /// The number of a metadata node: a uniqued one is shared with an equal node written before.
    std::string md(std::string body, bool distinct = false) {
        if (!distinct) {
            if (const auto found = m_md_index.find(body); found != m_md_index.end()) return "!" + std::to_string(found->second);
            m_md_index.emplace(body, m_md.size());
        }
        m_md.push_back(distinct ? "distinct " + body : std::move(body));
        return "!" + std::to_string(m_md.size() - 1);
    }

    [[nodiscard]] size_t pointer_bytes() const {
        const std::string& triple = m_options.m_target_triple;
        return triple.starts_with("wasm32") || triple.starts_with("i386") || triple.starts_with("i686") || triple.starts_with("arm") ? 4 : 8;
    }

    /// The DIFile of a source path: an absolute one split into its folder and name, a relative one under the compiler's folder.
    std::string di_file(std::string_view path) {
        if (path.empty()) path = m_options.m_module_name;
        if (const auto found = m_di_files.find(std::string(path)); found != m_di_files.end()) return found->second;
        const bool absolute = path.starts_with('/') || path.starts_with('\\') || (path.size() > 2 && path[1] == ':');
        const size_t slash = path.find_last_of("/\\");
        const std::string_view name = absolute && slash != std::string_view::npos ? path.substr(slash + 1) : path;
        const std::string_view folder = absolute ? (slash == std::string_view::npos ? std::string_view{} : path.substr(0, slash)) : std::string_view(m_options.m_compile_dir);
        const std::string node = md("!DIFile(filename: " + quoted(name) + ", directory: " + quoted(folder) + ")");
        m_di_files.emplace(std::string(path), node);
        return node;
    }

    /// The size in bytes of a value of the type in memory, by the C layout rules that LLVM's non-packed structs follow.
    [[nodiscard]] size_t abi_size(TypeId id) {
        const hir::Type& t = m_module.m_types.get(id);
        const size_t pointer = pointer_bytes();
        const auto layout = [this](const std::vector<TypeId>& parts, size_t first_size = 0, size_t first_align = 1) {
            size_t offset = first_size;
            size_t largest = first_align;
            for (const TypeId part : parts) {
                const size_t align = abi_align(part);
                offset = (offset + align - 1) / align * align + abi_size(part);
                largest = std::max(largest, align);
            }
            return (offset + largest - 1) / largest * largest;
        };
        switch (t.m_kind) {
            case hir::TypeKind::Void:
            case hir::TypeKind::Never:
            case hir::TypeKind::Frame: return 0;
            case hir::TypeKind::Bool: return 1;
            case hir::TypeKind::Int:
            case hir::TypeKind::Float: return std::max<size_t>(1, t.m_bits / 8);
            case hir::TypeKind::Pointer:
            case hir::TypeKind::Reference: return pointer;
            case hir::TypeKind::Function: return t.m_const ? pointer : 2 * pointer;
            case hir::TypeKind::Optional: return is_nullable_pointer(id) ? pointer : layout({t.m_inner}, 1, 1);
            case hir::TypeKind::Tuple: return layout(t.m_params);
            case hir::TypeKind::Array: return static_cast<size_t>(t.m_length) * abi_size(t.m_inner);
            case hir::TypeKind::Named:
                if (const hir::EnumInfo* en = m_module.find_enum(t)) {
                    const size_t tag = en->m_underlying != hir::NO_TYPE ? abi_size(en->m_underlying) : 4;
                    if (en->is_plain()) return tag;
                    std::vector<TypeId> payloads;
                    for (const hir::EnumVariantInfo& variant : en->m_variants) payloads.insert(payloads.end(), variant.m_payload.begin(), variant.m_payload.end());
                    return layout(payloads, tag, tag);
                }
                if (const hir::ClassInfo* cls = m_module.find_class(t)) {
                    std::vector<TypeId> fields;
                    for (const hir::ClassFieldInfo& field : cls->m_fields) fields.push_back(field.m_type);
                    return layout(fields);
                }
                return name_of(t.m_name) == "StringView" ? 2 * pointer : 0;
        }
        return 0;
    }

    /// The debug type of a Fool type ("null" for nothing). Aggregates get a number before their members are described, so a
    /// type that points to itself refers to its own node.
    std::string di_type(TypeId id) {
        if (const auto found = m_di_types.find(id); found != m_di_types.end()) return found->second;
        const hir::Type& t = m_module.m_types.get(id);
        std::string node;
        switch (t.m_kind) {
            case hir::TypeKind::Void:
            case hir::TypeKind::Never: node = "null"; break;
            case hir::TypeKind::Bool: node = md("!DIBasicType(name: \"bool\", size: 8, encoding: DW_ATE_boolean)"); break;
            case hir::TypeKind::Int:
            case hir::TypeKind::Float: {
                const std::string name = t.m_name != INVALID_SYMBOL_ID ? name_of(t.m_name) : m_module.m_types.text(id);
                const char* encoding = t.m_kind == hir::TypeKind::Float ? "DW_ATE_float" : t.m_signed ? "DW_ATE_signed" : "DW_ATE_unsigned";
                node = md("!DIBasicType(name: " + quoted(name) + ", size: " + std::to_string(abi_size(id) * 8) + ", encoding: " + encoding + ")");
                break;
            }
            case hir::TypeKind::Pointer:
            case hir::TypeKind::Reference: {
                std::string base = di_type(t.m_inner);
                if (t.m_const && base != "null") base = md("!DIDerivedType(tag: DW_TAG_const_type, baseType: " + base + ")");
                const char* tag = t.m_kind == hir::TypeKind::Pointer ? "DW_TAG_pointer_type" : "DW_TAG_reference_type";
                node = md(std::string("!DIDerivedType(tag: ") + tag + ", baseType: " + base + ", size: " + std::to_string(pointer_bytes() * 8) + ")");
                break;
            }
            case hir::TypeKind::Optional:
                if (is_nullable_pointer(id)) {
                    node = di_type(t.m_inner);
                    break;
                }
                [[fallthrough]];
            default: return di_aggregate(id);
        }
        m_di_types.emplace(id, node);
        return node;
    }

    struct DiMember {
        std::string m_name;
        std::string m_type;
        size_t m_size{0};
        size_t m_align{1};
    };

    [[nodiscard]] DiMember di_member(std::string name, TypeId type) { return {std::move(name), di_type(type), abi_size(type), abi_align(type)}; }

    /// A struct, an enum, an optional, a tuple or a closure value as a composite debug type, its members at their offsets.
    std::string di_aggregate(TypeId id) {
        const hir::Type& t = m_module.m_types.get(id);
        const size_t slot = m_md.size();
        m_md.emplace_back();
        const std::string self = "!" + std::to_string(slot);
        m_di_types.emplace(id, self);
        std::string name = m_module.m_types.text(id);
        std::string identifier = name;
        std::vector<DiMember> members;
        const auto fallback = [&] {
            m_md[slot] = "!DICompositeType(tag: DW_TAG_structure_type, name: " + quoted(name) + ", flags: DIFlagFwdDecl, identifier: " + quoted(identifier) + ")";
            return self;
        };
        const auto pointer_member = [&](std::string member) {
            return DiMember{std::move(member), md("!DIDerivedType(tag: DW_TAG_pointer_type, baseType: null, size: " + std::to_string(pointer_bytes() * 8) + ")"), pointer_bytes(), pointer_bytes()};
        };
        try {
            switch (t.m_kind) {
                case hir::TypeKind::Array: {
                    m_md[slot] = "!DICompositeType(tag: DW_TAG_array_type, baseType: " + di_type(t.m_inner) + ", size: " + std::to_string(abi_size(id) * 8) +
                                 ", elements: !{" + md("!DISubrange(count: " + std::to_string(t.m_length) + ")") + "})";
                    return self;
                }
                case hir::TypeKind::Optional:
                    members.push_back({"has", md("!DIBasicType(name: \"bool\", size: 8, encoding: DW_ATE_boolean)"), 1, 1});
                    members.push_back(di_member("value", t.m_inner));
                    break;
                case hir::TypeKind::Tuple: {
                    const std::vector<size_t> order = tuple_order(id);
                    for (const size_t element : order) members.push_back(di_member("_" + std::to_string(element), t.m_params[element]));
                    break;
                }
                case hir::TypeKind::Function:
                    if (t.m_const) {
                        m_md[slot] = "!DIDerivedType(tag: DW_TAG_pointer_type, baseType: null, size: " + std::to_string(pointer_bytes() * 8) + ")";
                        return self;
                    }
                    members.push_back(pointer_member("code"));
                    members.push_back(pointer_member("env"));
                    break;
                case hir::TypeKind::Named:
                    if (const hir::EnumInfo* en = m_module.find_enum(t)) {
                        identifier = qualified(en->m_decl, en->m_name);
                        // the tag: an enumeration of the variants
                        std::string base = en->m_underlying != hir::NO_TYPE ? di_type(en->m_underlying) : md("!DIBasicType(name: \"i32\", size: 32, encoding: DW_ATE_signed)");
                        std::string enumerators;
                        for (const hir::EnumVariantInfo& variant : en->m_variants) {
                            enumerators += (enumerators.empty() ? "" : ", ") + md("!DIEnumerator(name: " + quoted(name_of(variant.m_name)) + ", value: " + std::to_string(variant.m_value) + ")");
                        }
                        const size_t tag_size = en->m_underlying != hir::NO_TYPE ? abi_size(en->m_underlying) : 4;
                        const std::string tag_name = en->is_plain() ? name : name + "::tag";
                        const std::string tag_id = en->is_plain() ? identifier : identifier + "::tag";
                        const std::string tag_body = "!DICompositeType(tag: DW_TAG_enumeration_type, name: " + quoted(tag_name) + ", baseType: " + base + ", size: " +
                                                     std::to_string(tag_size * 8) + ", elements: !{" + enumerators + "}, identifier: " + quoted(tag_id) + ")";
                        if (en->is_plain()) {
                            m_md[slot] = tag_body;
                            return self;
                        }
                        members.push_back({"tag", md(tag_body), tag_size, tag_size});
                        for (const hir::EnumVariantInfo& variant : en->m_variants) {
                            for (size_t i = 0; i < variant.m_payload.size(); ++i) {
                                const std::string member = name_of(variant.m_name) + (variant.m_payload.size() == 1 ? "" : "." + std::to_string(i));
                                members.push_back(di_member(member, variant.m_payload[i]));
                            }
                        }
                        break;
                    }
                    if (const hir::ClassInfo* cls = m_module.find_class(t)) {
                        if (!cls->m_problem.empty()) return fallback();
                        identifier = qualified(cls->m_decl, cls->m_name);
                        for (const hir::ClassFieldInfo& field : cls->m_fields) members.push_back(di_member(name_of(field.m_name), field.m_type));
                        break;
                    }
                    if (name_of(t.m_name) == "StringView") {
                        members.push_back(pointer_member("data"));
                        members.push_back({"length", md("!DIBasicType(name: \"usize\", size: " + std::to_string(pointer_bytes() * 8) + ", encoding: DW_ATE_unsigned)"), pointer_bytes(), pointer_bytes()});
                        break;
                    }
                    return fallback();
                default: return fallback();
            }
        } catch (const Unsupported&) {
            return fallback();
        }
        size_t offset = 0;
        size_t largest = 1;
        std::string elements;
        for (const DiMember& member : members) {
            offset = (offset + member.m_align - 1) / member.m_align * member.m_align;
            elements += (elements.empty() ? "" : ", ") + md("!DIDerivedType(tag: DW_TAG_member, name: " + quoted(member.m_name) + ", scope: " + self + ", baseType: " + member.m_type +
                                                            ", size: " + std::to_string(member.m_size * 8) + ", offset: " + std::to_string(offset * 8) + ")");
            offset += member.m_size;
            largest = std::max(largest, member.m_align);
        }
        const size_t size = (offset + largest - 1) / largest * largest;
        m_md[slot] = "!DICompositeType(tag: DW_TAG_structure_type, name: " + quoted(name) + ", size: " + std::to_string(size * 8) + ", elements: !{" + elements +
                     "}, identifier: " + quoted(identifier) + ")";
        return self;
    }

    /// A span the front end filled in (a made-up one is line 1, column 1 at offset 0).
    [[nodiscard]] static bool known(const SourceSpan& span) {
        return span.m_start.m_line != 0 && !(span.m_start.m_line == 1 && span.m_start.m_column == 1 && span.m_start.m_offset == 0);
    }

    std::string di_location(uint32_t line_number, uint32_t column) {
        return md("!DILocation(line: " + std::to_string(line_number) + ", column: " + std::to_string(column) + ", scope: " + m_dbg_scope + ")");
    }

    /// Where the instructions written next come from.
    void set_location(const SourceSpan& span) {
        if (!m_dbg_scope.empty() && known(span)) m_dbg_loc = di_location(span.m_start.m_line, span.m_start.m_column);
    }

    /// Whether a source file is in the standard library (`m_std_root`); remembered per file.
    bool in_std(std::string_view path) {
        if (m_options.m_std_root.empty() || path.empty()) return false;
        const auto [it, added] = m_std_files.try_emplace(std::string(path), false);
        if (added) {
            // a relative path starts at the compile folder; both are compared with '/' and in lower case (the driver does the same)
            const bool absolute = path.starts_with('/') || path.starts_with('\\') || (path.size() > 1 && path[1] == ':');
            std::string full = absolute ? std::string(path) : m_options.m_compile_dir + "/" + std::string(path);
            for (char& c : full) c = c == '\\' ? '/' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            while (full.find("/./") != std::string::npos) full.replace(full.find("/./"), 3, "/");
            it->second = full.starts_with(m_options.m_std_root);
        }
        return it->second;
    }

    /// The DISubprogram of the function about to be written; its first line is where the instructions start.
    void begin_debug(const mir::Function& fn, const std::string& display) {
        m_dbg_scope.clear();
        m_dbg_loc.clear();
        if (!m_options.m_debug_info) return;
        const std::string_view path = fn.m_decl != nullptr ? fn.m_decl->m_file : std::string_view{};
        if (m_cu_file.empty() && !path.empty()) m_cu_file = path;
        m_dbg_file = di_file(path);
        uint32_t first = fn.m_decl != nullptr && known(fn.m_decl->m_span) ? fn.m_decl->m_span.m_start.m_line : 0;
        for (const mir::Block& block : fn.m_blocks) {
            for (const mir::Statement& s : block.m_statements) {
                if (first == 0 && known(s.m_span)) first = s.m_span.m_start.m_line;
            }
        }
        std::string types = fn.m_async ? "null" : is_void(fn.m_return) || m_builds_in_place ? "null" : di_type(fn.m_return);
        if (!fn.m_async) {
            for (size_t i = 0; i < fn.m_param_count; ++i) types += ", " + di_type(fn.m_locals[i].m_type);
        }
        const std::string signature = md("!DISubroutineType(types: !{" + types + "})");
        const bool local = fn.m_is_lambda || fn.m_is_private_copy;
        const bool artificial = in_std(path);
        const std::string line_text = std::to_string(first);
        m_dbg_scope = md("!DISubprogram(name: " + quoted(display) + ", linkageName: " + quoted(raw_symbol(fn.m_decl, display)) + ", scope: " + m_dbg_file +
                             ", file: " + m_dbg_file + ", line: " + line_text + ", type: " + signature + ", scopeLine: " + line_text +
                             ", flags: DIFlagPrototyped" + (artificial ? " | DIFlagArtificial" : "") + ", spFlags: DISPFlagDefinition" + (local ? " | DISPFlagLocalToUnit" : "") +
                             (m_options.m_release ? " | DISPFlagOptimized" : "") + ", unit: !0, retainedNodes: !{})",
                         true);
        m_dbg_start = di_location(first, 1);
        m_dbg_loc = m_dbg_start;
    }

    /// `#dbg_declare` records for the named locals of the function being written, whose slots the entry block has made.
    std::string declare_locals(const mir::Function& fn) {
        if (m_dbg_scope.empty()) return {};
        // a local's line: where it is first assigned as a whole (a parameter's: the function's)
        std::vector<uint32_t> lines(fn.m_locals.size(), 0);
        for (const mir::Block& block : fn.m_blocks) {
            for (const mir::Statement& s : block.m_statements) {
                const mir::Place& place = s.m_place;
                if (s.m_kind == mir::StatementKind::Assign && !place.is_global() && place.m_projections.empty() && place.m_local < lines.size() &&
                    lines[place.m_local] == 0 && known(s.m_span)) {
                    lines[place.m_local] = s.m_span.m_start.m_line;
                }
            }
        }
        std::string out;
        for (size_t i = 0; i < fn.m_locals.size(); ++i) {
            const mir::Local& local = fn.m_locals[i];
            const auto id = static_cast<mir::LocalId>(i);
            if (local.m_name == INVALID_SYMBOL_ID || is_void(local.m_type) || promoted(id) || id == fn.m_cx || id == fn.m_state) continue;
            const std::string name = name_of(local.m_name);
            if (name.empty() || name.front() == '<' || name.find('#') != std::string::npos) continue;
            bool parameter = !fn.m_async && !fn.m_is_lambda && !m_builds_in_place && i < fn.m_param_count;
            if (parameter && target_is_windows()) {
                // Win64 passes a value of another size than 1, 2, 4 or 8 bytes through a hidden pointer, and a debugger reading
                // CodeView takes such a parameter to be that pointer: it is described as the local copy the function makes instead
                const size_t size = abi_size(local.m_type);
                parameter = size == 1 || size == 2 || size == 4 || size == 8;
            }
            const uint32_t at = parameter || lines[i] == 0 ? 0 : lines[i];
            const std::string location = at == 0 ? m_dbg_start : di_location(at, 1);
            const std::string variable = md("!DILocalVariable(name: " + quoted(name) + (parameter ? ", arg: " + std::to_string(i + 1) : "") + ", scope: " + m_dbg_scope +
                                            ", file: " + m_dbg_file + (at == 0 ? "" : ", line: " + std::to_string(at)) + ", type: " + di_type(local.m_type) + ")");
            out += "    #dbg_declare(ptr " + local_slot(id) + ", " + variable + ", !DIExpression(), " + location + ")\n";
        }
        return out;
    }

    /// The compile unit (!0), the module flags and every node, after the functions; nothing when no function has debug info.
    std::string debug_metadata() {
        if (!m_options.m_debug_info || m_md.size() <= 1) return {};
        const std::string file = di_file(m_cu_file);
        m_md[0] = "distinct !DICompileUnit(language: DW_LANG_C_plus_plus_14, file: " + file + ", producer: \"foolc\", isOptimized: " +
                  (m_options.m_release ? "true" : "false") + ", runtimeVersion: 0, emissionKind: FullDebug, splitDebugInlining: false, nameTableKind: None)";
        const std::string format = target_is_windows() ? md("!{i32 2, !\"CodeView\", i32 1}")
                                                       : md(std::string("!{i32 7, !\"Dwarf Version\", i32 ") + (target_has_comdat() ? "5" : "4") + "}");
        const std::string version = md("!{i32 2, !\"Debug Info Version\", i32 3}");
        std::string out = "\n!llvm.dbg.cu = !{!0}\n!llvm.module.flags = !{" + format + ", " + version + "}\n";
        for (size_t i = 0; i < m_md.size(); ++i) out += "!" + std::to_string(i) + " = " + m_md[i] + "\n";
        return out;
    }

    // ---- array index checks ---------------------------------------------------------------------

    /// `index < length`, else the program stops with "<file>:<line>:<column>: index out of bounds" on stderr.
    void check_index(const std::string& index, const std::string& index_type, size_t length, const SourceSpan& span) {
        const std::string ok = temp();
        line(ok + " = icmp ult " + index_type + " " + index + ", " + std::to_string(length));
        stop_unless(ok, "index out of bounds (the array holds " + std::to_string(length) + ")", span);
    }

    /// The i1 `ok`, else the program stops with "<file>:<line>:<column>: <what>" on stderr (through `fool.index_failed`).
    void stop_unless(const std::string& ok, const std::string& what, const SourceSpan& span) {
        const std::string number = std::to_string(m_next_check++);
        line("br i1 " + ok + ", label %in." + number + ", label %out." + number);
        start_label("out." + number);
        stop_with(what, span);
        line("unreachable");
        start_label("in." + number);
    }

    /// Makes `fool.index_failed` part of the module, and declares what it calls (declarations are written before the functions).
    void declare_stop() {
        if (m_index_check_used) return;
        const std::string size_t_type = pointer_bytes() == 4 ? "i32" : "i64";
        m_externs.emplace("abort", "declare void @abort()");
        if (target_is_windows()) m_externs.emplace("_write", "declare i32 @_write(i32, ptr, i32)");
        else m_externs.emplace("write", "declare " + size_t_type + " @write(i32, ptr, " + size_t_type + ")");
        m_index_check_used = true;
    }

    /// The function `check_noalias` calls: stops the program when [a, a + na) and [b, b + nb) overlap.
    std::string overlap_check_definition() {
        std::string out;
        if (target_has_comdat()) out += "$fool.overlap_check = comdat any\n";
        out += std::string("define linkonce_odr void @fool.overlap_check(ptr %a, i64 %na, ptr %b, i64 %nb, ptr %text, i64 %length)") +
               (target_has_comdat() ? " comdat" : "") + " {\nentry:\n"
               "  %x = ptrtoint ptr %a to i64\n  %y = ptrtoint ptr %b to i64\n"
               // the distance from the lower address against its size: no `address + size`, which could wrap
               "  %first = icmp ult i64 %x, %y\n  %up = sub i64 %y, %x\n  %down = sub i64 %x, %y\n"
               "  %in_a = icmp ult i64 %up, %na\n  %in_b = icmp ult i64 %down, %nb\n"
               "  %both = select i1 %first, i1 %in_a, i1 %in_b\n"
               "  %some = icmp ne i64 %na, 0\n  %other = icmp ne i64 %nb, 0\n  %sized = and i1 %some, %other\n"
               "  %bad = and i1 %both, %sized\n  br i1 %bad, label %stop, label %done\n"
               "stop:\n  call void @fool.index_failed(ptr %text, i64 %length)\n  unreachable\ndone:\n  ret void\n}\n\n";
        return out;
    }

    /// Writes `file:line:column: what` to stderr and aborts (`fool.index_failed`); the caller ends the block.
    void stop_with(const std::string& what, const SourceSpan& span) {
        declare_stop();
        const std::string where = std::string(m_fn->m_decl != nullptr && !m_fn->m_decl->m_file.empty() ? m_fn->m_decl->m_file : std::string_view(m_options.m_module_name)) +
                                  ":" + std::to_string(span.m_start.m_line) + ":" + std::to_string(span.m_start.m_column) + ": " + what + "\n";
        const size_t text = string_global(where);
        line("call void @fool.index_failed(ptr @.str." + std::to_string(text) + ", i64 " + std::to_string(where.size()) + ")");
    }

    /// The function the checks call: writes the message to stderr (fd 2) and aborts. Each module that checks has its copy; the linker keeps one.
    std::string index_failed_definition() {
        const bool windows = target_is_windows();
        const std::string size_t_type = pointer_bytes() == 4 ? "i32" : "i64";
        std::string out;
        if (target_has_comdat()) out += "$fool.index_failed = comdat any\n";
        out += std::string("define linkonce_odr void @fool.index_failed(ptr %text, i64 %length) cold noreturn nounwind") + (target_has_comdat() ? " comdat" : "") + " {\nentry:\n";
        if (windows) {
            out += "  %n = trunc i64 %length to i32\n  %w = call i32 @_write(i32 2, ptr %text, i32 %n)\n";
        } else {
            out += size_t_type == "i32" ? "  %n = trunc i64 %length to i32\n  %w = call i32 @write(i32 2, ptr %text, i32 %n)\n"
                                        : "  %w = call i64 @write(i32 2, ptr %text, i64 %length)\n";
        }
        out += "  call void @abort()\n  unreachable\n}\n\n";
        return out;
    }

    // ---- names ----------------------------------------------------------------------------------

    /// The symbol of a Fool function: `<module>.<name>`.
    [[nodiscard]] std::string symbol_of(const FunctionDeclNode* decl, const std::string& display) const {
        return "@" + quoted(raw_symbol(decl, display));
    }

    /// `<module>.<name>` without the `@` and the quotes: the module is the declaration's own, which is not always this one.
    [[nodiscard]] std::string raw_symbol(const DeclNode* decl, const std::string& display) const {
        std::string module = decl != nullptr ? name_of(decl->m_module) : std::string();
        if (module.empty()) module = m_options.m_module_name;
        return module + "." + display;
    }

    /// Does this declaration belong to another module than the one being emitted?
    [[nodiscard]] bool is_foreign(const DeclNode* decl) const {
        const std::string module = decl != nullptr ? name_of(decl->m_module) : std::string();
        return !module.empty() && module != m_options.m_module_name;
    }

    [[nodiscard]] static bool is_entry(const mir::Function& fn) {
        return fn.m_name == "main" && fn.m_param_count == 0 && fn.m_decl != nullptr && fn.m_decl->m_owner == INVALID_SYMBOL_ID;
    }

    // ---- types ----------------------------------------------------------------------------------

    [[nodiscard]] std::string type(TypeId id) {
        const hir::Type& t = m_module.m_types.get(id);
        switch (t.m_kind) {
            case hir::TypeKind::Void:
            case hir::TypeKind::Never: return "void";
            case hir::TypeKind::Bool: return "i1";
            case hir::TypeKind::Int: return "i" + std::to_string(t.m_bits);
            case hir::TypeKind::Float:
                if (t.m_bits == 32) return "float";
                if (t.m_bits == 64) return "double";
                break;
            case hir::TypeKind::Pointer:
            case hir::TypeKind::Reference: return "ptr";
            case hir::TypeKind::Named: return named_type(id);
            case hir::TypeKind::Optional: return is_nullable_pointer(id) ? "ptr" : "{ i1, " + type(t.m_inner) + " }";
            case hir::TypeKind::Function: return t.m_const ? "ptr" : "{ ptr, ptr }";   // a C function pointer; else the code's address, then the environment's
            case hir::TypeKind::Frame: return frame_type(id);
            case hir::TypeKind::Array: return "[" + std::to_string(t.m_length) + " x " + type(t.m_inner) + "]";
            case hir::TypeKind::Tuple: {
                // a literal struct, so equal tuples are equal LLVM types in every module; the elements in layout order
                std::string body = "{ ";
                const std::vector<size_t> order = tuple_order(id);
                for (size_t slot = 0; slot < order.size(); ++slot) body += (slot == 0 ? "" : ", ") + type(t.m_params[order[slot]]);
                return body + " }";
            }
        }
        throw Unsupported("the type '" + m_module.m_types.text(id) + "'");
    }

    /// The alignment the layout rule of tuples sorts by: a scalar's size, a pointer's width, the largest of an aggregate's parts.
    [[nodiscard]] size_t abi_align(TypeId id) {
        const hir::Type& t = m_module.m_types.get(id);
        const std::string& triple = m_options.m_target_triple;
        const size_t pointer = triple.starts_with("wasm32") || triple.starts_with("i386") || triple.starts_with("i686") || triple.starts_with("arm") ? 4 : 8;
        switch (t.m_kind) {
            case hir::TypeKind::Void:
            case hir::TypeKind::Never:
            case hir::TypeKind::Bool: return 1;
            case hir::TypeKind::Int:
            case hir::TypeKind::Float: return std::max<size_t>(1, t.m_bits / 8);
            case hir::TypeKind::Pointer:
            case hir::TypeKind::Reference:
            case hir::TypeKind::Function: return pointer;
            case hir::TypeKind::Optional: return is_nullable_pointer(id) ? pointer : abi_align(t.m_inner);
            case hir::TypeKind::Frame: {
                size_t largest = 4;   // the state
                if (const mir::Function* fn = frame_function(t)) {
                    for (const mir::LocalId local : frame_locals(*fn)) largest = std::max(largest, abi_align(fn->m_locals[local].m_type));
                }
                return largest;
            }
            case hir::TypeKind::Tuple: {
                size_t largest = 1;
                for (const TypeId element : t.m_params) largest = std::max(largest, abi_align(element));
                return largest;
            }
            case hir::TypeKind::Array: return abi_align(t.m_inner);
            case hir::TypeKind::Named: {
                size_t largest = 1;
                if (const hir::EnumInfo* en = m_module.find_enum(t)) {
                    if (en->is_plain()) return en->m_underlying != hir::NO_TYPE ? abi_align(en->m_underlying) : 4;
                    largest = en->m_underlying != hir::NO_TYPE ? abi_align(en->m_underlying) : 4;
                    for (const hir::EnumVariantInfo& variant : en->m_variants) {
                        for (const TypeId payload : variant.m_payload) largest = std::max(largest, abi_align(payload));
                    }
                } else if (const hir::ClassInfo* cls = m_module.find_class(t)) {
                    for (const hir::ClassFieldInfo& field : cls->m_fields) largest = std::max(largest, abi_align(field.m_type));
                }
                return largest;
            }
        }
        return 1;
    }

    /// Where a tuple's elements sit: `order[slot]` is the element in that slot. A `@c(...)` tuple keeps the written order; any other
    /// is sorted by alignment, largest first, keeping the written order among equals, so it depends only on the element types.
    [[nodiscard]] std::vector<size_t> tuple_order(TypeId id) {
        const hir::Type& t = m_module.m_types.get(id);
        std::vector<size_t> order(t.m_params.size());
        for (size_t i = 0; i < order.size(); ++i) order[i] = i;
        if (t.m_const) return order;
        std::vector<size_t> aligns;
        for (const TypeId element : t.m_params) aligns.push_back(abi_align(element));
        std::ranges::stable_sort(order, [&aligns](size_t a, size_t b) { return aligns[a] > aligns[b]; });
        return order;
    }

    /// The slot of element `index` of a tuple (the inverse of tuple_order).
    [[nodiscard]] size_t tuple_slot(TypeId id, size_t index) {
        const std::vector<size_t> order = tuple_order(id);
        return static_cast<size_t>(std::ranges::find(order, index) - order.begin());
    }

    /// The qualified spelling of a class or enum: `<module>.<name>`.
    [[nodiscard]] std::string qualified(const DeclNode* decl, SymbolID name) const {
        std::string module = decl != nullptr ? name_of(decl->m_module) : std::string();
        if (module.empty()) module = m_options.m_module_name;
        return module + "." + name_of(name);
    }

    /// The LLVM integer type of an enum's tag: the written underlying type, else `i32`.
    [[nodiscard]] std::string tag_type(const hir::EnumInfo& en) const {
        return en.m_underlying != hir::NO_TYPE ? "i" + std::to_string(m_module.m_types.get(en.m_underlying).m_bits) : std::string("i32");
    }

    /// Where the payload values of `variant` start in an enum's struct: the tag is field 0, then each variant's payload
    /// values in declaration order. Variants do not share storage yet.
    [[nodiscard]] static size_t payload_start(const hir::EnumInfo& en, size_t variant) {
        size_t index = 1;
        for (size_t v = 0; v < variant; ++v) index += en.m_variants[v].m_payload.size();
        return index;
    }

    /// A class or enum type. A payload-free enum is just its tag; a class is `%"mod.Name" = type { field types }`;
    /// an enum with payloads is `{ tag, every variant's payload values }`.
    // ---- async frames ----------------------------------------------------------------------------

    /// The MIR function (the poll) of the async fn whose frame is named `name`, when this module lowered it.
    /// Is `fn` the async fn of this frame type? Its name and its module: two modules may each have an async fn `run`.
    [[nodiscard]] static bool frame_of(const hir::Type& frame, const mir::Function& fn) {
        const SymbolID module = fn.m_decl != nullptr ? fn.m_decl->m_module : INVALID_SYMBOL_ID;
        return module == frame.m_module && fn.m_name == name_of(frame.m_name);
    }

    [[nodiscard]] const mir::Function* frame_function(const hir::Type& frame) {
        for (const mir::Function& fn : m_module.m_functions) {
            if (fn.m_async && fn.m_lowered && frame_of(frame, fn)) return &fn;
        }
        return nullptr;
    }

    /// The locals an async fn keeps in its frame, in field order: all of them but the context of the current poll.
    [[nodiscard]] std::vector<mir::LocalId> frame_locals(const mir::Function& fn) {
        std::vector<mir::LocalId> locals;
        for (size_t i = 0; i < fn.m_locals.size(); ++i) {
            const auto id = static_cast<mir::LocalId>(i);
            if (id == fn.m_cx || is_void(fn.m_locals[i].m_type)) continue;
            if (!fn.m_in_frame.empty() && !fn.m_in_frame[i]) continue;   // not live across a suspension: a stack slot of the poll
            locals.push_back(id);
        }
        return locals;
    }

    std::set<SymbolID> m_frames_in_progress;
    std::set<std::string> m_layouts_in_progress;   ///< classes and enums whose LLVM body is being built (one holding itself has no end)

    /// `%"frame.<module>.<fn>"`: a struct of the frame's locals (the state among them). Defined from the async fn's MIR.
    [[nodiscard]] std::string frame_type(TypeId id) {
        const hir::Type& t = m_module.m_types.get(id);
        const mir::Function* fn = frame_function(t);
        if (fn == nullptr) {
            // here but not lowered (a failed lowering may not have learned it is async): name its reason
            const std::string shown = name_of(t.m_name);
            const auto here = std::ranges::find_if(m_module.m_functions, [&](const mir::Function& f) { return !f.m_lowered && f.m_name == shown; });
            if (here != m_module.m_functions.end()) {
                throw Unsupported("the future of '" + shown + "', an async fn that cannot be compiled yet: " + here->m_reason + " (line " +
                                  std::to_string(here->m_reason_span.m_start.m_line) + ")");
            }
            throw Unsupported("the future of '" + shown + "', an async fn of another module (its frame layout is not in a BMI yet)");
        }
        const std::string name = "%" + quoted("frame." + raw_symbol(fn->m_decl, fn->m_name));
        if (m_type_defs.contains(name)) return name;
        if (m_frames_in_progress.contains(t.m_name)) {
            throw Unsupported("the async fn '" + fn->m_name + "' awaits itself, so its frame would contain itself: box the recursive call");
        }
        m_frames_in_progress.insert(t.m_name);
        std::string body = "{ ";
        bool first = true;
        try {
            for (const mir::LocalId local : frame_locals(*fn)) {
                body += (first ? "" : ", ") + type(fn->m_locals[local].m_type);
                first = false;
            }
        } catch (...) {
            m_frames_in_progress.erase(t.m_name);   // a later function must not see a cycle that is not there
            throw;
        }
        m_frames_in_progress.erase(t.m_name);
        m_type_defs[name] = body + " }";
        return name;
    }

    /// The function that builds the frame: state 0, the parameters in their fields, everything else zero.
    std::string frame_builder(const mir::Function& fn) {
        TypeId frame_id = hir::NO_TYPE;
        for (size_t i = 0; i < m_module.m_types.size(); ++i) {
            const hir::Type& t = m_module.m_types.get(static_cast<TypeId>(i));
            if (t.m_kind == hir::TypeKind::Frame && frame_of(t, fn)) frame_id = static_cast<TypeId>(i);
        }
        if (frame_id == hir::NO_TYPE) return {};   // never called in this module: no frame type was made for it
        const std::string frame = type(frame_id);
        const std::vector<mir::LocalId> fields = frame_locals(fn);
        std::string params;
        for (size_t i = 0; i < fn.m_param_count; ++i) params += (params.empty() ? "" : ", ") + type(fn.m_locals[i].m_type) + " %p" + std::to_string(i);
        std::string out = definition_head(fn, fn.m_name, frame, params);
        out += "  %frame = alloca " + frame + "\n  store " + frame + " zeroinitializer, ptr %frame\n";
        for (size_t i = 0; i < fn.m_param_count; ++i) {
            const auto found = std::ranges::find(fields, static_cast<mir::LocalId>(i));
            if (found == fields.end()) continue;   // a parameter the body never reads: not kept
            const auto field = found - fields.begin();
            out += "  %f" + std::to_string(i) + " = getelementptr inbounds " + frame + ", ptr %frame, i32 0, i32 " + std::to_string(field) + "\n";
            out += "  store " + type(fn.m_locals[i].m_type) + " %p" + std::to_string(i) + ", ptr %f" + std::to_string(i) + "\n";
        }
        out += "  %built = load " + frame + ", ptr %frame\n  ret " + frame + " %built\n}\n\n";
        // `<fn>#drop(ptr frame)`: a frame dropped before it finished polls once in "cancelling" state, which runs the drops of what
        // it holds where it stopped (design-async.md 4.1: dropping a frame cancels it)
        const auto state = std::ranges::find(fields, fn.m_state) - fields.begin();
        out += definition_head(fn, fn.m_name + "#drop", "void", "ptr %frame");
        out += "  %state = getelementptr inbounds " + frame + ", ptr %frame, i32 0, i32 " + std::to_string(state) + "\n";
        out += "  %now = load i32, ptr %state\n  %done = icmp eq i32 %now, -1\n  br i1 %done, label %out, label %go\n";
        out += "go:\n  %marked = or i32 %now, -2147483648\n  store i32 %marked, ptr %state\n";
        out += "  %ignored = call " + type(fn.m_return) + " " + symbol_of(fn.m_decl, fn.m_name + "#poll") + "(ptr %frame, ptr null)\n";
        out += "  br label %out\nout:\n  ret void\n}\n\n";
        return out;
    }

    /// `define <linkage> <ret> @"<module>.<name>"(<params>) {` and the entry label; an instance is linkonce_odr, in a COMDAT where the
    /// target has them (see emit_function).
    std::string definition_head(const mir::Function& fn, const std::string& name, const std::string& ret, const std::string& params) {
        const std::string symbol = symbol_of(fn.m_decl, name);
        const bool in_comdat = fn.m_is_instance && !fn.m_is_private_copy && target_has_comdat();
        std::string out;
        if (in_comdat) out += "$" + symbol.substr(1) + " = comdat any\n";
        out += std::string("define ") + (fn.m_is_private_copy ? "internal " : fn.m_is_instance ? "linkonce_odr " : "") + ret + " " + symbol + "(" + params + ")" + (in_comdat ? " comdat" : "") + " {\nentry:\n";
        return out;
    }

    /// Marks the layout of `name` as being built; meeting it again inside its own fields means the type holds itself by value.
    void enter_layout(const std::string& name, TypeId id) {
        if (!m_layouts_in_progress.insert(name).second) {
            const std::string text = m_module.m_types.text(id);
            throw Unsupported("'" + text + "' holds itself by value (a field of type '" + text + "' or '" + text + "?'), so it would have no end: hold it through 'Box<" +
                              text + ">' or a pointer");
        }
    }

    [[nodiscard]] std::string named_type(TypeId id) {
        const hir::Type& t = m_module.m_types.get(id);
        if (const hir::EnumInfo* en = m_module.find_enum(t)) {
            if (en->is_plain()) return tag_type(*en);
            const std::string name = "%" + quoted(qualified(en->m_decl, en->m_name));
            if (!m_type_defs.contains(name)) {
                enter_layout(name, id);
                std::string body = "{ " + tag_type(*en);
                try {
                    for (const hir::EnumVariantInfo& variant : en->m_variants) {
                        for (const TypeId payload : variant.m_payload) body += ", " + type(payload);
                    }
                } catch (...) {
                    m_layouts_in_progress.erase(name);
                    throw;
                }
                m_layouts_in_progress.erase(name);
                m_type_defs[name] = body + " }";
            }
            return name;
        }
        if (const hir::ClassInfo* cls = m_module.find_class(t)) {
            if (!cls->m_problem.empty()) throw Unsupported("the type '" + m_module.m_types.text(id) + "' has a field that cannot be lowered: " + cls->m_problem);
            const std::string name = "%" + quoted(qualified(cls->m_decl, cls->m_name));
            if (!m_type_defs.contains(name)) {
                enter_layout(name, id);
                std::string body = "{ ";
                try {
                    body += join(cls->m_fields, ", ", [this](const hir::ClassFieldInfo& field) { return type(field.m_type); });
                } catch (const Unsupported& problem) {
                    m_layouts_in_progress.erase(name);
                    throw Unsupported("the type '" + m_module.m_types.text(id) + "' has a field that is not emitted yet: " + problem.what());
                }
                m_layouts_in_progress.erase(name);
                m_type_defs[name] = body + (cls->m_fields.empty() ? "}" : " }");
            }
            return name;
        }
        if (name_of(t.m_name) == "StringView") {   // a string literal's type when the program does not import the library's own class
            m_type_defs["%\"std:core:string_view.StringView\""] = "{ ptr, i64 }";
            return "%\"std:core:string_view.StringView\"";
        }
        throw Unsupported("the type '" + m_module.m_types.text(id) + "' (the other library types are not emitted yet)");
    }

    /// The number of the constant `@.str.N` that holds `bytes` (and a terminating zero, so it can be a C string).
    [[nodiscard]] size_t string_global(const std::string& bytes) {
        const auto found = m_string_index.find(bytes);
        if (found != m_string_index.end()) return found->second;
        const size_t index = m_string_defs.size();
        std::string encoded;
        for (const unsigned char c : bytes) {
            if (c >= 0x20 && c < 0x7f && c != '"' && c != '\\') {
                encoded += static_cast<char>(c);
            } else {
                std::format_to(std::back_inserter(encoded), "\\{:02X}", static_cast<unsigned>(c));
            }
        }
        m_string_defs.push_back("@.str." + std::to_string(index) + " = private unnamed_addr constant [" + std::to_string(bytes.size() + 1) +
                                " x i8] c\"" + encoded + "\\00\"");
        m_string_index.emplace(bytes, index);
        return index;
    }

    /// A string literal: the address of its bytes for a `*const u8`, else a `StringView { bytes, length }`.
    [[nodiscard]] std::string string_literal(const mir::Operand& operand) {
        const std::string bytes = decode_string(operand.m_text);
        const std::string global = "@.str." + std::to_string(string_global(bytes));
        if (info(operand.m_type).m_kind == hir::TypeKind::Pointer) return global;
        const hir::ClassInfo* cls = m_module.find_class(m_module.m_types.get(operand.m_type));
        std::string length_type = "i64";
        if (cls != nullptr) {
            if (cls->m_fields.size() != 2 || info(cls->m_fields[0].m_type).m_kind != hir::TypeKind::Pointer || !is_int(cls->m_fields[1].m_type)) {
                throw Unsupported("a string literal as '" + m_module.m_types.text(operand.m_type) + "' (a StringView holds a byte pointer and a length)");
            }
            length_type = type(cls->m_fields[1].m_type);
        }
        (void)type(operand.m_type);   // defines the struct
        return "{ ptr " + global + ", " + length_type + " " + std::to_string(bytes.size()) + " }";
    }

    /// `*T?` and `&T?`: the pointer itself, with null as the empty value. Every other optional is `{ i1, T }`: whether it
    /// holds a value, then the value (zero when it does not).
    [[nodiscard]] bool is_nullable_pointer(TypeId id) const {
        const hir::Type& t = m_module.m_types.get(id);
        if (t.m_kind != hir::TypeKind::Optional) return false;
        const hir::Type& inner = m_module.m_types.get(t.m_inner);
        return inner.m_kind == hir::TypeKind::Pointer || inner.m_kind == hir::TypeKind::Reference || (inner.m_kind == hir::TypeKind::Function && inner.m_const);
    }

    /// A class, an enum with payloads, a value-holding optional or a function value: held as an LLVM struct, so it is neither an integer nor a pointer.
    [[nodiscard]] bool is_aggregate(TypeId id) const {
        const hir::Type& t = m_module.m_types.get(id);
        if (t.m_kind == hir::TypeKind::Optional) return !is_nullable_pointer(id);
        if (t.m_kind == hir::TypeKind::Function) return !t.m_const;   // a C function pointer is one address
        if (t.m_kind == hir::TypeKind::Tuple || t.m_kind == hir::TypeKind::Frame || t.m_kind == hir::TypeKind::Array) return true;
        if (t.m_kind != hir::TypeKind::Named) return false;
        const hir::EnumInfo* en = m_module.find_enum(t);
        return en == nullptr || !en->is_plain();
    }

    /// The type as arithmetic and comparisons see it: a payload-free enum is the integer of its tag.
    [[nodiscard]] const hir::Type& info(TypeId id) {
        const hir::Type& t = m_module.m_types.get(id);
        if (t.m_kind != hir::TypeKind::Named) return t;
        const hir::EnumInfo* en = m_module.find_enum(t);
        if (en == nullptr || !en->is_plain()) return t;
        const auto found = m_scalar_types.find(id);
        if (found != m_scalar_types.end()) return found->second;
        hir::Type scalar;
        scalar.m_kind = hir::TypeKind::Int;
        scalar.m_bits = en->m_underlying != hir::NO_TYPE ? m_module.m_types.get(en->m_underlying).m_bits : 32;
        scalar.m_signed = en->m_underlying != hir::NO_TYPE ? m_module.m_types.get(en->m_underlying).m_signed : true;
        return m_scalar_types.emplace(id, std::move(scalar)).first->second;
    }
    [[nodiscard]] bool is_float(TypeId id) { return info(id).m_kind == hir::TypeKind::Float; }
    [[nodiscard]] bool is_int(TypeId id) { return info(id).m_kind == hir::TypeKind::Int; }
    [[nodiscard]] bool is_bool(TypeId id) { return info(id).m_kind == hir::TypeKind::Bool; }
    [[nodiscard]] bool is_signed(TypeId id) { return info(id).m_signed; }
    [[nodiscard]] bool is_view(TypeId id) {
        const hir::TypeKind kind = info(id).m_kind;
        return kind == hir::TypeKind::Pointer || kind == hir::TypeKind::Reference;
    }
    [[nodiscard]] bool is_void(TypeId id) {
        const hir::TypeKind kind = info(id).m_kind;
        return kind == hir::TypeKind::Void || kind == hir::TypeKind::Never;
    }

    // ---- emission helpers -----------------------------------------------------------------------

    std::string temp() { return "%t" + std::to_string(m_next_temp++); }

    void line(const std::string& text) {
        m_body += "  " + text;
        if (!m_dbg_loc.empty()) m_body += ", !dbg " + m_dbg_loc;
        m_body += '\n';
    }

    void start_label(const std::string& name) {
        m_body += name + ":\n";
        m_label = name;
    }

    // ---- SSA form -------------------------------------------------------------------------------

    [[nodiscard]] bool promoted(mir::LocalId id) const { return id != mir::NO_LOCAL && id < m_promoted.size() && m_promoted[id]; }
    [[nodiscard]] bool whole_promoted(const mir::Place& place) const {
        return !place.is_global() && place.m_projections.empty() && promoted(place.m_local);
    }

    /// Which locals become SSA values (none in an async fn, whose locals live in its frame), and the predecessors of each block.
    void prepare_ssa(const mir::Function& fn) {
        const size_t blocks = fn.m_blocks.size();
        m_promoted.assign(fn.m_locals.size(), !fn.m_async);
        for (size_t i = 0; i < fn.m_locals.size(); ++i) {
            const mir::Local& local = fn.m_locals[i];
            const hir::Type& shape = m_module.m_types.get(local.m_type);
            // with debug info a named local keeps a slot, so a debugger can show it wherever the program stops
            if (is_void(local.m_type) || local.m_capture >= 0 || static_cast<mir::LocalId>(i) == fn.m_ctor_self || static_cast<mir::LocalId>(i) == fn.m_cx ||
                (shape.m_kind == hir::TypeKind::Named && is_pinned(local.m_type)) || shape.m_kind == hir::TypeKind::Array ||
                (m_options.m_debug_info && local.m_name != INVALID_SYMBOL_ID)) {
                m_promoted[i] = false;
            }
        }
        // a local whose address is needed stays in memory: a projection on it, `&local`, a closure capture, a pinned constructor's
        // destination, the value a `match` on an enum with payloads reads through its address
        const auto in_memory = [&](const mir::Place& place) {
            if (!place.is_global() && place.m_local < m_promoted.size()) m_promoted[place.m_local] = false;
        };
        const auto look_at = [&](const mir::Place& place) {
            if (!place.m_projections.empty()) in_memory(place);
        };
        for (const mir::Block& block : fn.m_blocks) {
            for (const mir::Statement& s : block.m_statements) {
                look_at(s.m_place);
                if (s.m_value.m_kind == mir::RvalueKind::AddrOf) in_memory(s.m_value.m_place);
                for (const mir::Place& capture : s.m_value.m_captures) in_memory(capture);
                for (const mir::Operand& operand : s.m_value.m_operands) {
                    if (operand.m_kind == mir::OperandKind::Read) look_at(operand.m_place);
                }
                if (s.m_kind == mir::StatementKind::Assign && s.m_value.m_kind == mir::RvalueKind::Call && is_pinned_ctor(s.m_value.m_callee, s.m_value.m_type)) {
                    in_memory(s.m_place);
                }
            }
            const mir::Terminator& t = block.m_terminator;
            if (t.m_value.m_kind == mir::OperandKind::Read) {
                look_at(t.m_value.m_place);
                if (t.m_kind == mir::TerminatorKind::Switch && m_module.m_types.get(t.m_value.m_type).m_kind != hir::TypeKind::Int) {
                    const hir::EnumInfo* en = m_module.find_enum(m_module.m_types.get(t.m_value.m_type));
                    if (en == nullptr || !en->is_plain()) in_memory(t.m_value.m_place);
                }
            }
        }
        m_preds.assign(blocks + 1, {});
        m_preds[0].push_back(static_cast<mir::BlockId>(blocks));   // the `entry` block that holds the allocas jumps to bb0
        for (size_t b = 0; b < blocks; ++b) {
            const mir::Terminator& t = fn.m_blocks[b].m_terminator;
            const auto edge = [&](mir::BlockId to) {
                if (to < blocks) m_preds[to].push_back(static_cast<mir::BlockId>(b));
            };
            switch (t.m_kind) {
                case mir::TerminatorKind::Goto: edge(t.m_target); break;
                case mir::TerminatorKind::Branch: edge(t.m_target); edge(t.m_else); break;
                case mir::TerminatorKind::Switch:
                    edge(t.m_else);
                    for (const mir::SwitchCase& arm : t.m_cases) edge(arm.m_target);
                    break;
                default: break;
            }
        }
        m_defs.assign(blocks + 1, {});
        m_sealed.assign(blocks + 1, false);
        m_sealed[blocks] = true;
        m_incomplete.assign(blocks + 1, {});
        m_phis.clear();
        m_end_label.assign(blocks + 1, {});
        m_end_label[blocks] = "entry";
        if (!fn.m_async) {
            for (size_t i = 0; i < fn.m_param_count; ++i) {
                if (m_promoted[i]) m_defs[blocks][static_cast<mir::LocalId>(i)] = "%p" + std::to_string(i);
            }
        }
    }

    [[nodiscard]] static std::string phi_name(size_t index) { return "%ph" + std::to_string(index) + "_"; }

    /// A removed phi stands for its replacement, which may itself be a removed phi.
    [[nodiscard]] std::string canonical(std::string value) const {
        while (value.starts_with("%ph") && value.ends_with("_")) {
            const size_t index = std::stoul(value.substr(3, value.size() - 4));
            if (!m_phis[index].m_dead) break;
            value = m_phis[index].m_replacement;
        }
        return value;
    }

    std::string read_local(mir::LocalId local, mir::BlockId block) {
        if (const auto found = m_defs[block].find(local); found != m_defs[block].end()) return found->second;
        std::string result;
        if (!m_sealed[block]) {
            const size_t index = new_phi(block, local);
            m_incomplete[block].push_back(index);
            result = phi_name(index);
        } else if (m_preds[block].empty()) {
            result = "undef";   // the virtual entry before a parameter, or a block nothing jumps to
        } else if (m_preds[block].size() == 1) {
            result = read_local(local, m_preds[block].front());
        } else {
            const size_t index = new_phi(block, local);
            m_defs[block][local] = phi_name(index);   // a loop back to this block finds the phi
            result = complete_phi(index);
        }
        m_defs[block][local] = result;
        return result;
    }

    size_t new_phi(mir::BlockId block, mir::LocalId local) {
        Phi phi;
        phi.m_block = block;
        phi.m_local = local;
        m_phis.push_back(std::move(phi));
        return m_phis.size() - 1;
    }

    /// Reads the local in each predecessor, then removes the phi if it turned out trivial; gives the value it stands for.
    std::string complete_phi(size_t index) {
        const mir::BlockId block = m_phis[index].m_block;
        const mir::LocalId local = m_phis[index].m_local;
        std::vector<std::pair<std::string, mir::BlockId>> operands;
        for (const mir::BlockId pred : m_preds[block]) operands.emplace_back(read_local(local, pred), pred);
        m_phis[index].m_operands = std::move(operands);
        const std::string self = phi_name(index);
        std::string same;
        for (const auto& [operand, pred] : m_phis[index].m_operands) {
            const std::string value = canonical(operand);
            if (value == self || value == same) continue;
            if (!same.empty()) return self;   // two different values: a real phi
            same = value;
        }
        m_phis[index].m_dead = true;
        m_phis[index].m_replacement = same.empty() ? "undef" : same;
        return m_phis[index].m_replacement;
    }

    void seal(mir::BlockId block) {
        m_sealed[block] = true;
        for (size_t k = 0; k < m_incomplete[block].size(); ++k) (void)complete_phi(m_incomplete[block][k]);
        m_incomplete[block].clear();
    }

    /// Puts each block's live phis at its start (the `;phis.N` markers), then gives every `%phN_` its final spelling.
    std::string place_phis(std::string body) {
        std::vector<std::vector<size_t>> by_block(m_preds.size());
        for (size_t i = 0; i < m_phis.size(); ++i) {
            if (!m_phis[i].m_dead) by_block[m_phis[i].m_block].push_back(i);
        }
        std::string placed;
        placed.reserve(body.size() + m_phis.size() * 48);
        size_t from = 0;
        for (size_t b = 0; b + 1 < m_preds.size(); ++b) {
            const std::string marker = "  ;phis." + std::to_string(b) + "\n";
            const size_t at = body.find(marker, from);
            if (at == std::string::npos) continue;
            placed.append(body, from, at - from);
            for (const size_t i : by_block[b]) {
                const Phi& phi = m_phis[i];
                std::string incoming;
                for (const auto& [operand, pred] : phi.m_operands) {
                    incoming += std::string(incoming.empty() ? "" : ", ") + "[ " + operand + ", %" + m_end_label[pred] + " ]";
                }
                placed += "  " + phi_name(i) + " = phi " + type(m_fn->m_locals[phi.m_local].m_type) + " " + incoming + "\n";
            }
            from = at + marker.size();
        }
        placed.append(body, from, std::string::npos);
        // `%phN_`: a live phi keeps its name, a removed one becomes what it stands for
        std::string out;
        out.reserve(placed.size());
        for (size_t i = 0; i < placed.size();) {
            if (placed.compare(i, 3, "%ph") == 0) {
                size_t j = i + 3;
                while (j < placed.size() && placed[j] >= '0' && placed[j] <= '9') ++j;
                if (j > i + 3 && j < placed.size() && placed[j] == '_') {
                    out += canonical(placed.substr(i, j + 1 - i));
                    i = j + 1;
                    continue;
                }
            }
            out += placed[i++];
        }
        return out;
    }

    static std::string local_slot(mir::LocalId id) { return "%l" + std::to_string(id); }
    static std::string block_label(mir::BlockId id) { return "bb" + std::to_string(id); }

    /// The symbol of a module-level variable: `@"<module>.<name>"`. The variable is defined once the functions are emitted.
    std::string global_symbol(SymbolID key) {
        const hir::GlobalInfo* info = find_global(key);
        if (info == nullptr) throw Unsupported("the global '" + name_of(key) + "' (not recorded by HIR)");
        if (!info->m_problem.empty()) throw Unsupported("the global '" + name_of(key) + "': " + info->m_problem);
        const std::string spelled = type(info->m_type);   // an unsupported type stops the function here
        const std::string symbol = "@" + quoted(qualified(info->m_decl, key));
        if (is_foreign(info->m_decl)) {
            m_foreign_globals[symbol] = symbol + " = external " + (info->m_constant && !info->m_runtime_init ? "constant " : "global ") + spelled;
        }
        return symbol;
    }

    [[nodiscard]] const hir::GlobalInfo* find_global(SymbolID key) const {
        const auto it = std::ranges::find(m_module.m_globals, key, &hir::GlobalInfo::m_name);
        return it == m_module.m_globals.end() ? nullptr : &*it;
    }

    /// One definition per global this module declares (the other modules only declare them `external`): `constant` when it is
    /// never written, with its literal initial value, or zeros when it has none. A global whose initial value is not a literal, or
    /// whose type is not emitted yet, is left out: the functions that use it are not emitted either.
    std::string global_definitions() {
        std::string out;
        for (const hir::GlobalInfo& info : m_module.m_globals) {
            if (is_foreign(info.m_decl) || !info.m_problem.empty()) continue;
            std::string spelled;
            try {
                spelled = type(info.m_type);
            } catch (const Unsupported&) {
                continue;
            }
            std::string initial = "zeroinitializer";
            if (info.m_has_value) {
                initial = literal_constant(info.m_value_kind, info.m_value_type, info.m_int, info.m_high, info.m_float, info.m_text);
            } else if (info.m_table != nullptr) {
                initial = table_constant(*info.m_table);
            }
            // A `const` computed before `main` is written once by `__init_globals`, so it cannot be an LLVM constant.
            out += "@" + quoted(qualified(info.m_decl, info.m_name)) + " = " + (info.m_constant && !info.m_runtime_init ? "constant " : "global ") + spelled + " " + initial + "\n";
        }
        return out;
    }

    /// A literal as an LLVM constant.
    std::string literal_constant(hir::ExprKind kind, TypeId type, int64_t number, uint64_t high, double real, const std::string& text) {
        mir::Operand operand;
        operand.m_type = type;
        operand.m_int = number;
        operand.m_high = high;
        operand.m_float = real;
        operand.m_text = text;
        switch (kind) {
            case hir::ExprKind::IntLit: operand.m_kind = mir::OperandKind::Int; break;
            case hir::ExprKind::FloatLit: operand.m_kind = mir::OperandKind::Float; break;
            case hir::ExprKind::BoolLit: operand.m_kind = mir::OperandKind::Bool; break;
            case hir::ExprKind::StrLit: operand.m_kind = mir::OperandKind::Str; break;
            default: operand.m_kind = mir::OperandKind::Null; break;
        }
        return value(operand);
    }

    /// The constant of a table (HIR checked it: literals, negated numbers, arrays and tuples of them).
    std::string table_constant(const hir::Expr& e) {
        switch (e.m_kind) {
            case hir::ExprKind::Unary: {
                const hir::Expr& inner = *e.m_operands[0];
                if (inner.m_kind == hir::ExprKind::FloatLit) return literal_constant(inner.m_kind, inner.m_type, 0, 0, -inner.m_float, {});
                const Wide128 negated = -Wide128::words(inner.m_high, static_cast<uint64_t>(inner.m_int));   // through unsigned: the smallest wraps to itself
                return literal_constant(inner.m_kind, inner.m_type, static_cast<int64_t>(negated.m_low), negated.m_high, 0.0, {});
            }
            case hir::ExprKind::StructLit: {
                const hir::Type& t = m_module.m_types.get(e.m_type);
                if (t.m_kind == hir::TypeKind::Array) {
                    if (e.m_operands.empty()) return "zeroinitializer";
                    const std::string element = type(t.m_inner);
                    std::string out = "[";
                    for (size_t i = 0; i < e.m_operands.size(); ++i) out += (i == 0 ? "" : ", ") + element + " " + table_constant(*e.m_operands[i]);
                    return out + "]";
                }
                // a tuple: its elements in their slots
                std::string out = "{ ";
                const std::vector<size_t> order = tuple_order(e.m_type);
                for (size_t slot = 0; slot < order.size(); ++slot) {
                    out += (slot == 0 ? "" : ", ") + type(t.m_params[order[slot]]) + " " + table_constant(*e.m_operands[order[slot]]);
                }
                return out + " }";
            }
            default: return literal_constant(e.m_kind, e.m_type, e.m_int, e.m_high, e.m_float, e.m_text);
        }
    }

    /// `--null-check`: the pointer `v`, about to be used as a reference, is not null.
    void check_not_null(const std::string& v) {
        const std::string ok = temp();
        line(ok + " = icmp ne ptr " + v + ", null");
        stop_unless(ok, "a null pointer became a reference", m_stmt_span);
    }

    /// The address of a place: its local's slot, followed through the place's projections.
    std::string address(const mir::Place& place) {
        if (!place.is_global() && promoted(place.m_local)) throw Unsupported("internal: the address of a local kept as an SSA value");
        std::string current = place.is_global() ? global_symbol(place.m_global) : local_slot(place.m_local);
        TypeId current_type = place.m_base_type;   // the type of what `current` points to, before the projection
        for (const mir::Projection& projection : place.m_projections) {
            switch (projection.m_kind) {
                case mir::ProjectionKind::Deref: {
                    const std::string loaded = temp();
                    line(loaded + " = load ptr, ptr " + current);
                    if (m_checking_reference && info(current_type).m_kind == hir::TypeKind::Pointer) check_not_null(loaded);
                    current = loaded;
                    break;
                }
                case mir::ProjectionKind::Index: {
                    const std::string base = temp();
                    line(base + " = load ptr, ptr " + current);
                    if (m_checking_reference) check_not_null(base);   // `&p[i]`
                    const TypeId index_type = m_fn->m_locals[projection.m_local].m_type;
                    std::string index;
                    if (promoted(projection.m_local)) {
                        index = read_local(projection.m_local, m_block);
                    } else {
                        index = temp();
                        line(index + " = load " + type(index_type) + ", ptr " + local_slot(projection.m_local));
                    }
                    const std::string element = temp();
                    line(element + " = getelementptr " + type(projection.m_type) + ", ptr " + base + ", " + type(index_type) + " " + index);
                    current = element;
                    break;
                }
                case mir::ProjectionKind::Element: {
                    const TypeId index_type = m_fn->m_locals[projection.m_local].m_type;
                    std::string index;
                    if (promoted(projection.m_local)) {
                        index = read_local(projection.m_local, m_block);
                    } else {
                        index = temp();
                        line(index + " = load " + type(index_type) + ", ptr " + local_slot(projection.m_local));
                    }
                    if (projection.m_checked) check_index(index, type(index_type), projection.m_index, projection.m_span);
                    const std::string element = temp();
                    line(element + " = getelementptr inbounds " + type(current_type) + ", ptr " + current + ", i64 0, " + type(index_type) + " " + index);
                    current = element;
                    break;
                }
                case mir::ProjectionKind::Field: {
                    const std::string element = temp();
                    const size_t slot = m_module.m_types.get(current_type).m_kind == hir::TypeKind::Tuple ? tuple_slot(current_type, projection.m_index) : projection.m_index;
                    line(element + " = getelementptr " + type(current_type) + ", ptr " + current + ", i32 0, i32 " + std::to_string(slot));
                    current = element;
                    break;
                }
                case mir::ProjectionKind::Unwrap: {
                    if (projection.m_must) {
                        // `opt!`: the optional holds a value, else the program stops here
                        const std::string ok = temp();
                        if (is_nullable_pointer(current_type)) {
                            const std::string pointer = temp();
                            line(pointer + " = load ptr, ptr " + current);
                            line(ok + " = icmp ne ptr " + pointer + ", null");
                        } else {
                            const std::string flag = temp();
                            line(flag + " = getelementptr " + type(current_type) + ", ptr " + current + ", i32 0, i32 0");
                            line(ok + " = load i1, ptr " + flag);
                        }
                        stop_unless(ok, NO_VALUE, projection.m_span);
                    }
                    // a nullable pointer is stored as the pointer itself; any other optional as { i1, T }, the value second
                    if (is_nullable_pointer(current_type)) break;
                    const std::string element = temp();
                    line(element + " = getelementptr " + type(current_type) + ", ptr " + current + ", i32 0, i32 1");
                    current = element;
                    break;
                }
                case mir::ProjectionKind::Payload: {
                    const hir::EnumInfo* en = m_module.find_enum(m_module.m_types.get(current_type));
                    if (en == nullptr) throw Unsupported("an enum payload of '" + m_module.m_types.text(current_type) + "'");
                    const std::string element = temp();
                    line(element + " = getelementptr " + type(current_type) + ", ptr " + current + ", i32 0, i32 " +
                         std::to_string(payload_start(*en, projection.m_variant) + projection.m_index));
                    current = element;
                    break;
                }
            }
            current_type = projection.m_type;
        }
        return current;
    }

    /// The value of an operand as an LLVM value text (a constant, or a temporary holding a load).
    std::string value(const mir::Operand& operand) {
        switch (operand.m_kind) {
            case mir::OperandKind::Int:
                if (info(operand.m_type).m_bits > 64) return Wide128::words(operand.m_high, static_cast<uint64_t>(operand.m_int)).to_string(true);
                return std::to_string(operand.m_int);
            case mir::OperandKind::Bool: return operand.m_int != 0 ? "true" : "false";
            case mir::OperandKind::Float: return float_constant(operand.m_float, info(operand.m_type).m_bits);
            case mir::OperandKind::Read: {
                if (whole_promoted(operand.m_place)) return read_local(operand.m_place.m_local, m_block);
                const std::string slot = address(operand.m_place);
                const std::string loaded = temp();
                line(loaded + " = load " + type(operand.m_place.type()) + ", ptr " + slot);
                return loaded;
            }
            case mir::OperandKind::Null: return is_nullable_pointer(operand.m_type) ? "null" : "zeroinitializer";
            case mir::OperandKind::Str: return string_literal(operand);
            case mir::OperandKind::Unit: throw Unsupported("the value of a call that returns nothing");
        }
        throw Unsupported("an operand");
    }

    // ---- rvalues --------------------------------------------------------------------------------

    struct Value {
        std::string m_text;   ///< the LLVM value, or empty for a call to a function that returns nothing
    };

    Value rvalue(const mir::Rvalue& rv) {
        switch (rv.m_kind) {
            case mir::RvalueKind::Use: return {value(rv.m_operands[0])};
            case mir::RvalueKind::Unary: return unary(rv);
            case mir::RvalueKind::Binary: return binary(rv);
            case mir::RvalueKind::Convert:
            case mir::RvalueKind::Cast: return convert(rv);
            case mir::RvalueKind::AddrOf: {   // `&*p`, `&(*p).field`, `&p[i]`: a reference made from a pointer
                // reset however `address` leaves (it may throw `Unsupported`)
                struct Reset { bool& m_flag; ~Reset() { m_flag = false; } } reset{m_checking_reference};
                m_checking_reference = m_options.m_null_check && info(rv.m_type).m_kind == hir::TypeKind::Reference;
                const std::string at = address(rv.m_place);
                return {at};
            }
            case mir::RvalueKind::Call: return call(rv);
            case mir::RvalueKind::Unwrap: return unwrap(rv);
            case mir::RvalueKind::Wrap: return wrap(rv);
            case mir::RvalueKind::Aggregate: return aggregate(rv);
            case mir::RvalueKind::ListItems: return list_items(rv);
            case mir::RvalueKind::Variant: return variant(rv);
            case mir::RvalueKind::SimdOp: return simd_op(rv);
            case mir::RvalueKind::SizeOf: return size_of(rv);
            case mir::RvalueKind::FuncRef: return function_ref(rv);
            case mir::RvalueKind::Closure: return closure(rv);
            case mir::RvalueKind::CallValue: return call_value(rv);
        }
        throw Unsupported("an rvalue");
    }

    /// `T` to `T?`: a nullable pointer is the pointer; otherwise `{ true, value }`.
    Value wrap(const mir::Rvalue& rv) {
        const std::string v = value(rv.m_operands[0]);
        if (is_nullable_pointer(rv.m_type)) return {v};
        const std::string optional_type = type(rv.m_type);
        const std::string flagged = temp();
        line(flagged + " = insertvalue " + optional_type + " undef, i1 true, 0");
        const std::string wrapped = temp();
        line(wrapped + " = insertvalue " + optional_type + " " + flagged + ", " + type(rv.m_operands[0].m_type) + " " + v + ", 1");
        return {wrapped};
    }

    /// `T?` to `T`: the checker proved a value is there, so this is the pointer itself or the second field.
    Value unwrap(const mir::Rvalue& rv) {
        const mir::Operand& operand = rv.m_operands[0];
        const std::string v = value(operand);
        if (rv.m_index == 1) {
            // `opt!`: the program stops when it holds no value
            const std::string ok = temp();
            if (is_nullable_pointer(operand.m_type)) line(ok + " = icmp ne ptr " + v + ", null");
            else line(ok + " = extractvalue " + type(operand.m_type) + " " + v + ", 0");
            stop_unless(ok, NO_VALUE, m_stmt_span);
        }
        if (is_nullable_pointer(operand.m_type)) return {v};
        const std::string inner = temp();
        line(inner + " = extractvalue " + type(operand.m_type) + " " + v + ", 1");
        return {inner};
    }

    /// `==` and `!=` on optionals: the checker only allows them against `null`, so only the flag matters.
    Value optional_compare(const mir::Rvalue& rv) {
        if (rv.m_op != TokenKind::EqualEqual && rv.m_op != TokenKind::ExclaimEqual) {
            throw Unsupported("a binary operator on '" + m_module.m_types.text(rv.m_operands[0].m_type) + "'");
        }
        const bool equal = rv.m_op == TokenKind::EqualEqual;
        const TypeId optional_type = rv.m_operands[0].m_type;
        const bool lhs_null = rv.m_operands[0].m_kind == mir::OperandKind::Null;
        const bool rhs_null = rv.m_operands[1].m_kind == mir::OperandKind::Null;
        if (!lhs_null && !rhs_null) throw Unsupported("comparing two optionals (only a comparison with null is emitted)");
        if (lhs_null && rhs_null) return {equal ? "true" : "false"};
        const std::string other = value(rv.m_operands[lhs_null ? 1 : 0]);
        if (is_nullable_pointer(optional_type)) {
            const std::string result = temp();
            line(result + " = icmp " + (equal ? "eq" : "ne") + " ptr " + other + ", null");
            return {result};
        }
        const std::string present = temp();
        line(present + " = extractvalue " + type(optional_type) + " " + other + ", 0");
        if (!equal) return {present};
        const std::string empty = temp();
        line(empty + " = xor i1 " + present + ", true");
        return {empty};
    }

    /// `Point { x, y }`: an undefined struct with each field inserted in declaration order.
    Value aggregate(const mir::Rvalue& rv) {
        const std::string struct_type = type(rv.m_type);
        if (m_module.m_types.get(rv.m_type).m_kind == hir::TypeKind::Array) {
            if (rv.m_operands.empty()) return {"zeroinitializer"};   // `{}`: every element zero
            // every element a constant (a table of numbers): one constant, not a chain of insertvalue
            std::vector<std::string> values;
            for (const mir::Operand& operand : rv.m_operands) values.push_back(value(operand));
            const std::string element = type(m_module.m_types.get(rv.m_type).m_inner);
            if (std::ranges::none_of(values, [](const std::string& v) { return v.starts_with('%'); })) {
                std::string constant = "[";
                for (size_t i = 0; i < values.size(); ++i) constant += (i == 0 ? "" : ", ") + element + " " + values[i];
                return {constant + "]"};
            }
            std::string current = "undef";
            for (size_t i = 0; i < values.size(); ++i) {
                const std::string next = temp();
                line(next + " = insertvalue " + struct_type + " " + current + ", " + element + " " + values[i] + ", " + std::to_string(i));
                current = next;
            }
            return {current};
        }
        std::string current = "undef";
        for (size_t i = 0; i < rv.m_operands.size(); ++i) {
            const std::string v = value(rv.m_operands[i]);
            const std::string next = temp();
            const size_t slot = m_module.m_types.get(rv.m_type).m_kind == hir::TypeKind::Tuple ? tuple_slot(rv.m_type, i) : i;
            line(next + " = insertvalue " + struct_type + " " + current + ", " + type(rv.m_operands[i].m_type) + " " + v + ", " + std::to_string(slot));
            current = next;
        }
        return {current};
    }

    /// `Mode::Read` is its number; `Shape::Circle(2.0)` is a struct holding the tag and the payload values.
    Value variant(const mir::Rvalue& rv) {
        const hir::EnumInfo* en = m_module.find_enum(m_module.m_types.get(rv.m_type));
        if (en == nullptr) throw Unsupported("an enum value of '" + m_module.m_types.text(rv.m_type) + "'");
        const std::string tag = std::to_string(en->m_variants[rv.m_index].m_value);
        if (en->is_plain()) return {tag};
        const std::string struct_type = type(rv.m_type);
        std::string current = temp();
        line(current + " = insertvalue " + struct_type + " undef, " + tag_type(*en) + " " + tag + ", 0");
        const size_t start = payload_start(*en, rv.m_index);
        for (size_t i = 0; i < rv.m_operands.size(); ++i) {
            const std::string v = value(rv.m_operands[i]);
            const std::string next = temp();
            line(next + " = insertvalue " + struct_type + " " + current + ", " + type(rv.m_operands[i].m_type) + " " + v + ", " + std::to_string(start + i));
            current = next;
        }
        return {current};
    }

    // ---- Simd<T, N> and Mask<N> ----------------------------------------------------------------------
    // In memory they are `[N x T]`, like any array (indexing, copying and passing need nothing new); an operation
    // turns its operands into `<N x T>` and its result back. The optimizer removes the round trip.

    bool is_lanes(TypeId id) { return info(id).m_kind == hir::TypeKind::Array && info(id).m_simd; }

    std::string vector_type(TypeId id) { return "<" + std::to_string(info(id).m_length) + " x " + type(info(id).m_inner) + ">"; }

    /// A constant vector with `element` in every lane.
    std::string repeated(TypeId id, const std::string& element) {
        std::string out = "<";
        for (uint64_t i = 0; i < info(id).m_length; ++i) out += (i == 0 ? "" : ", ") + type(info(id).m_inner) + " " + element;
        return out + ">";
    }

    std::string vector_of(const mir::Operand& operand) {
        const TypeId id = operand.m_type;
        const std::string array = value(operand);
        const std::string at = type(id);
        const std::string lane = type(info(id).m_inner);
        const std::string vt = vector_type(id);
        std::string current = "poison";
        for (uint64_t i = 0; i < info(id).m_length; ++i) {
            const std::string one = temp();
            const std::string next = temp();
            line(one + " = extractvalue " + at + " " + array + ", " + std::to_string(i));
            line(next + " = insertelement " + vt + " " + current + ", " + lane + " " + one + ", i64 " + std::to_string(i));
            current = next;
        }
        return current;
    }

    std::string array_of(const std::string& vector, TypeId id) {
        const std::string at = type(id);
        const std::string lane = type(info(id).m_inner);
        const std::string vt = vector_type(id);
        std::string current = "poison";
        for (uint64_t i = 0; i < info(id).m_length; ++i) {
            const std::string one = temp();
            const std::string next = temp();
            line(one + " = extractelement " + vt + " " + vector + ", i64 " + std::to_string(i));
            line(next + " = insertvalue " + at + " " + current + ", " + lane + " " + one + ", " + std::to_string(i));
            current = next;
        }
        return current;
    }

    /// `llvm.<name>.vNiB` (or `vNfB`), declared on first use.
    std::string lane_intrinsic(const std::string& name, TypeId id, const std::string& result, const std::string& params) {
        const TypeId lane = info(id).m_inner;
        const std::string suffix = ".v" + std::to_string(info(id).m_length) + (is_float(lane) ? "f" + std::to_string(info(lane).m_bits) : type(lane));
        const std::string full = "llvm." + name + suffix;
        m_externs.emplace(full, "declare " + result + " @" + full + "(" + params + ")");
        return full;
    }

    /// Lanes never check for overflow (integers wrap in every build), and a shift amount is taken modulo the width.
    Value lane_binary(const mir::Rvalue& rv) {
        const TypeId id = rv.m_operands[0].m_type;
        const TypeId lane = info(id).m_inner;
        const std::string a = vector_of(rv.m_operands[0]);
        std::string b = vector_of(rv.m_operands[1]);
        const std::string vt = vector_type(id);
        const bool floating = is_float(lane);
        std::string op;
        switch (rv.m_op) {
            case TokenKind::Plus: op = floating ? "fadd" : "add"; break;
            case TokenKind::Minus: op = floating ? "fsub" : "sub"; break;
            case TokenKind::Star: op = floating ? "fmul" : "mul"; break;
            case TokenKind::Slash: op = "fdiv"; break;
            case TokenKind::Ampersand: op = "and"; break;
            case TokenKind::Pipe: op = "or"; break;
            case TokenKind::Caret: op = "xor"; break;
            case TokenKind::LessLess: op = "shl"; break;
            case TokenKind::GreaterGreater: op = is_signed(lane) ? "ashr" : "lshr"; break;
            default: throw Unsupported("an operator on '" + m_module.m_types.text(id) + "'");
        }
        if (rv.m_op == TokenKind::LessLess || rv.m_op == TokenKind::GreaterGreater) {
            const std::string masked = temp();
            line(masked + " = and " + vt + " " + b + ", " + repeated(id, std::to_string(info(lane).m_bits - 1)));
            b = masked;
        }
        const std::string out = temp();
        line(out + " = " + op + " " + vt + " " + a + ", " + b);
        return {array_of(out, id)};
    }

    Value simd_op(const mir::Rvalue& rv) {
        const std::string& method = rv.m_text;
        const TypeId id = rv.m_operands[0].m_type;
        const TypeId lane = info(id).m_inner;
        const std::string a = vector_of(rv.m_operands[0]);
        const std::string vt = vector_type(id);
        const std::string lt = type(lane);
        const bool floating = is_float(lane);
        const bool sign = !floating && is_int(lane) && is_signed(lane);
        const std::string out = temp();
        if (method == "eq" || method == "ne" || method == "lt" || method == "le" || method == "gt" || method == "ge") {
            const std::string b = vector_of(rv.m_operands[1]);
            std::string predicate = method;
            if (floating) predicate = method == "ne" ? "une" : "o" + method;
            else if (method != "eq" && method != "ne") predicate = (sign ? "s" : "u") + method;
            line(out + " = " + (floating ? "fcmp " : "icmp ") + predicate + " " + vt + " " + a + ", " + b);
            return {array_of(out, rv.m_type)};
        }
        if (method == "select") {
            const std::string first = vector_of(rv.m_operands[1]);
            const std::string second = vector_of(rv.m_operands[2]);
            const std::string picked = vector_type(rv.m_type);
            line(out + " = select " + vt + " " + a + ", " + picked + " " + first + ", " + picked + " " + second);
            return {array_of(out, rv.m_type)};
        }
        if (method == "rotateLeft") {
            const std::string b = vector_of(rv.m_operands[1]);
            const std::string name = lane_intrinsic("fshl", id, vt, vt + ", " + vt + ", " + vt);
            line(out + " = call " + vt + " @" + name + "(" + vt + " " + a + ", " + vt + " " + a + ", " + vt + " " + b + ")");
            return {array_of(out, id)};
        }
        if (method == "rotateLanes") {   // lane i of the result is lane (i + k) % N
            const uint64_t n = info(id).m_length;
            std::string mask = "<";
            for (uint64_t i = 0; i < n; ++i) mask += (i == 0 ? "i32 " : ", i32 ") + std::to_string((i + rv.m_index) % n);
            line(out + " = shufflevector " + vt + " " + a + ", " + vt + " poison, <" + std::to_string(n) + " x i32> " + mask + ">");
            return {array_of(out, id)};
        }
        std::string reduce;
        if (method == "any" || method == "reduceOr") reduce = "or";
        else if (method == "all" || method == "reduceAnd") reduce = "and";
        else if (method == "reduceXor") reduce = "xor";
        else if (method == "reduceAdd") reduce = floating ? "fadd" : "add";
        else if (method == "reduceMin") reduce = floating ? "fmin" : sign ? "smin" : "umin";
        else if (method == "reduceMax") reduce = floating ? "fmax" : sign ? "smax" : "umax";
        else throw Unsupported("the method '" + method + "' of '" + m_module.m_types.text(id) + "'");
        if (reduce == "fadd") {
            const std::string name = lane_intrinsic("vector.reduce.fadd", id, lt, lt + ", " + vt);
            line(out + " = call " + lt + " @" + name + "(" + lt + " -0.000000e+00, " + vt + " " + a + ")");
        } else {
            const std::string name = lane_intrinsic("vector.reduce." + reduce, id, lt, vt);
            line(out + " = call " + lt + " @" + name + "(" + vt + " " + a + ")");
        }
        return {out};
    }

    Value unary(const mir::Rvalue& rv) {
        const mir::Operand& operand = rv.m_operands[0];
        if (is_lanes(operand.m_type)) {
            const std::string lanes = vector_of(operand);
            const std::string vt = vector_type(operand.m_type);
            const std::string out = temp();
            if (is_float(info(operand.m_type).m_inner)) line(out + " = fneg " + vt + " " + lanes);
            else if (rv.m_op == TokenKind::Tilde) line(out + " = xor " + vt + " " + lanes + ", " + repeated(operand.m_type, "-1"));
            else line(out + " = sub " + vt + " zeroinitializer, " + lanes);
            return {array_of(out, operand.m_type)};
        }
        const std::string v = value(operand);
        const std::string result = temp();
        if (rv.m_op == TokenKind::Tilde) {
            line(result + " = xor " + type(operand.m_type) + " " + v + ", -1");
        } else if (rv.m_op == TokenKind::Bang) {
            line(result + " = xor i1 " + v + ", true");
        } else if (is_float(operand.m_type)) {
            line(result + " = fneg " + type(operand.m_type) + " " + v);
        } else if (is_int(operand.m_type) && is_signed(operand.m_type) && !m_options.m_release && operand.m_kind != mir::OperandKind::Int) {
            // `-x` of the smallest value: a debug build stops. A constant is not checked: `-128` as an `i8` negates the wrapped 128.
            checked_arithmetic("ssub", type(operand.m_type), "0", v, result);
        } else if (is_int(operand.m_type)) {
            line(result + " = sub " + type(operand.m_type) + " 0, " + v);
        } else {
            throw Unsupported("a unary operator on '" + m_module.m_types.text(operand.m_type) + "'");
        }
        return {result};
    }

    /// `result = a <op> b` through `llvm.<op>.with.overflow` (sadd, ssub, smul): on overflow the program stops with a message.
    void checked_arithmetic(const char* op, const std::string& t, const std::string& a, const std::string& b, const std::string& result) {
        const std::string intrinsic = std::string("llvm.") + op + ".with.overflow." + t;
        const std::string pair_type = "{ " + t + ", i1 }";
        m_externs.emplace(intrinsic, "declare " + pair_type + " @" + intrinsic + "(" + t + ", " + t + ")");
        const std::string pair = temp();
        line(pair + " = call " + pair_type + " @" + intrinsic + "(" + t + " " + a + ", " + t + " " + b + ")");
        line(result + " = extractvalue " + pair_type + " " + pair + ", 0");
        const std::string overflow = temp();
        line(overflow + " = extractvalue " + pair_type + " " + pair + ", 1");
        const std::string ok = temp();
        line(ok + " = xor i1 " + overflow + ", true");
        stop_unless(ok, "integer overflow", m_stmt_span);
    }

    /// Before `a / b` or `a % b` of integers: `b` is not zero, and for a signed type `a / b` is not the smallest value by -1.
    void check_division(const std::string& t, const std::string& a, const std::string& b, bool sign, unsigned bits) {
        const std::string nonzero = temp();
        line(nonzero + " = icmp ne " + t + " " + b + ", 0");
        stop_unless(nonzero, "division by zero", m_stmt_span);
        if (!sign) return;
        const std::string smallest = bits >= 128 ? "-170141183460469231731687303715884105728"
                                   : bits >= 64  ? "-9223372036854775808"
                                                 : std::to_string(-(static_cast<int64_t>(1) << (bits - 1)));
        const std::string is_min = temp();
        const std::string by_minus_one = temp();
        const std::string both = temp();
        const std::string ok = temp();
        line(is_min + " = icmp eq " + t + " " + a + ", " + smallest);
        line(by_minus_one + " = icmp eq " + t + " " + b + ", -1");
        line(both + " = and i1 " + is_min + ", " + by_minus_one);
        line(ok + " = xor i1 " + both + ", true");
        stop_unless(ok, "integer overflow (the smallest value divided by -1)", m_stmt_span);
    }

    Value binary(const mir::Rvalue& rv) {
        const mir::Operand& lhs = rv.m_operands[0];
        const TypeId operand_type = lhs.m_type;
        if (m_module.m_types.get(operand_type).m_kind == hir::TypeKind::Optional) return optional_compare(rv);
        if (is_lanes(operand_type)) return lane_binary(rv);
        const std::string a = value(lhs);
        const std::string b = value(rv.m_operands[1]);
        const std::string t = type(operand_type);
        const std::string result = temp();
        const bool floating = is_float(operand_type);
        const bool integer = is_int(operand_type);
        const bool sign = is_signed(operand_type);
        if (!floating && !integer && !is_bool(operand_type) && !is_view(operand_type)) {
            throw Unsupported("a binary operator on '" + m_module.m_types.text(operand_type) + "'");
        }
        const auto arithmetic = [&](const char* int_op, const char* float_op) {
            if (floating) line(result + " = " + float_op + " " + t + " " + a + ", " + b);
            else if (integer) line(result + " = " + int_op + " " + t + " " + a + ", " + b);
            else throw Unsupported("arithmetic on '" + m_module.m_types.text(operand_type) + "'");
        };
        const auto bitwise = [&](const char* op) {
            if (!integer && !is_bool(operand_type)) throw Unsupported("a bitwise operator on '" + m_module.m_types.text(operand_type) + "'");
            line(result + " = " + op + " " + t + " " + a + ", " + b);
        };
        const auto compare = [&](const char* signed_pred, const char* unsigned_pred, const char* float_pred) {
            if (floating) line(result + " = fcmp " + float_pred + " " + t + " " + a + ", " + b);
            else line(result + " = icmp " + (sign ? signed_pred : unsigned_pred) + " " + t + " " + a + ", " + b);
        };
        // Signed `+ - *` stop the program on overflow in a debug build (unsigned arithmetic wraps, as in C); a division or a
        // remainder by zero, and the smallest signed value divided by -1, stop it in every build (LLVM leaves them undefined).
        const bool checked = integer && sign && !m_options.m_release;
        switch (rv.m_op) {
            case TokenKind::Plus: checked ? checked_arithmetic("sadd", t, a, b, result) : arithmetic("add", "fadd"); break;
            case TokenKind::Minus: checked ? checked_arithmetic("ssub", t, a, b, result) : arithmetic("sub", "fsub"); break;
            case TokenKind::Star: checked ? checked_arithmetic("smul", t, a, b, result) : arithmetic("mul", "fmul"); break;
            case TokenKind::Slash:
                if (integer) check_division(t, a, b, sign, info(operand_type).m_bits);
                arithmetic(sign ? "sdiv" : "udiv", "fdiv");
                break;
            case TokenKind::Percent:
                if (integer) check_division(t, a, b, sign, info(operand_type).m_bits);
                arithmetic(sign ? "srem" : "urem", "frem");
                break;
            case TokenKind::Ampersand: bitwise("and"); break;
            case TokenKind::Pipe: bitwise("or"); break;
            case TokenKind::Caret: bitwise("xor"); break;
            case TokenKind::LessLess:
            case TokenKind::GreaterGreater: {
                if (!integer) throw Unsupported("a shift of '" + m_module.m_types.text(operand_type) + "'");
                // The amount is taken modulo the width of the value (as Rust's wrapping shifts do): never an undefined shift.
                const std::string amount = temp();
                line(amount + " = and " + t + " " + b + ", " + std::to_string(info(operand_type).m_bits - 1));
                line(result + " = " + (rv.m_op == TokenKind::LessLess ? "shl" : (sign ? "ashr" : "lshr")) + " " + t + " " + a + ", " + amount);
                break;
            }
            case TokenKind::EqualEqual: compare("eq", "eq", "oeq"); break;
            case TokenKind::ExclaimEqual: compare("ne", "ne", "une"); break;
            case TokenKind::Less: compare("slt", "ult", "olt"); break;
            case TokenKind::LessEqual: compare("sle", "ule", "ole"); break;
            case TokenKind::Greater: compare("sgt", "ugt", "ogt"); break;
            case TokenKind::GreaterEqual: compare("sge", "uge", "oge"); break;
            default: throw Unsupported("a binary operator");
        }
        return {result};
    }

    /// `llvm.fptosi.sat` / `llvm.fptoui.sat`: a float to an integer, the nearest end of the range when it is outside (never poison).
    std::string saturating_to_int(bool is_signed, const std::string& int_type, const std::string& float_type, const std::string& v) {
        const std::string name = std::string("llvm.fpto") + (is_signed ? "si" : "ui") + ".sat." + int_type + "." + (float_type == "double" ? "f64" : "f32");
        m_externs.emplace(name, "declare " + int_type + " @" + name + "(" + float_type + ")");
        const std::string result = temp();
        line(result + " = call " + int_type + " @" + name + "(" + float_type + " " + v + ")");
        return result;
    }

    /// `x as? T` and `x as! T` between numbers: the value in the other type when it converts exactly (an integer in range, a
    /// float that is whole and in range, an integer the float holds exactly, a float the narrower float holds). `as?` gives a
    /// `T?` (null otherwise), `as!` stops the program.
    Value checked_convert(const mir::Rvalue& rv) {
        const mir::Operand& operand = rv.m_operands[0];
        const bool optional = rv.m_cast == CastKind::Try;
        const TypeId from = operand.m_type;
        const TypeId to = optional ? info(rv.m_type).m_inner : rv.m_type;
        const hir::Type& f = info(from);
        const hir::Type& t = info(to);
        const std::string v = value(operand);
        const std::string src = type(from);
        const std::string dst = type(to);
        const auto emit = [&](const std::string& text) {
            const std::string result = temp();
            line(result + " = " + text);
            return result;
        };
        const auto both = [&](const std::string& a, const std::string& b) { return emit("and i1 " + a + ", " + b); };
        const auto power = [](unsigned exponent, unsigned float_bits) { return float_constant(std::ldexp(1.0, static_cast<int>(exponent)), float_bits); };
        std::string converted = v;
        std::string ok = "true";
        if (from == to) {
            // nothing to convert
        } else if (f.m_kind == hir::TypeKind::Int && t.m_kind == hir::TypeKind::Int) {
            // read back in the source type it is the same value, and no sign flips between signed and unsigned
            if (f.m_bits > t.m_bits) converted = emit("trunc " + src + " " + v + " to " + dst);
            else if (f.m_bits < t.m_bits) converted = emit(std::string(f.m_signed ? "sext " : "zext ") + src + " " + v + " to " + dst);
            if (f.m_bits > t.m_bits) {
                const std::string back = emit(std::string(t.m_signed ? "sext " : "zext ") + dst + " " + converted + " to " + src);
                ok = emit("icmp eq " + src + " " + back + ", " + v);
            }
            if (f.m_signed != t.m_signed) {
                const std::string sign = f.m_signed ? emit("icmp sge " + src + " " + v + ", 0") : emit("icmp sge " + dst + " " + converted + ", 0");
                ok = ok == "true" ? sign : both(ok, sign);
            }
        } else if (f.m_kind == hir::TypeKind::Float && t.m_kind == hir::TypeKind::Int) {
            // in range (-2^(n-1) <= v < 2^(n-1), or 0 <= v < 2^n), then whole: read back, the same float (NaN fails both)
            const std::string low = t.m_signed ? float_constant(-std::ldexp(1.0, static_cast<int>(t.m_bits - 1)), f.m_bits) : float_constant(0.0, f.m_bits);
            const std::string above = emit("fcmp oge " + src + " " + v + ", " + low);
            const std::string below = emit("fcmp olt " + src + " " + v + ", " + power(t.m_signed ? t.m_bits - 1 : t.m_bits, f.m_bits));
            converted = saturating_to_int(t.m_signed, dst, src, v);
            const std::string back = emit(std::string(t.m_signed ? "sitofp " : "uitofp ") + dst + " " + converted + " to " + src);
            ok = both(both(above, below), emit("fcmp oeq " + src + " " + back + ", " + v));
        } else if (f.m_kind == hir::TypeKind::Int && t.m_kind == hir::TypeKind::Float) {
            // the float holds the integer exactly: below 2^n (rounding may reach it) and read back the same
            converted = emit(std::string(f.m_signed ? "sitofp " : "uitofp ") + src + " " + v + " to " + dst);
            const std::string below = emit("fcmp olt " + dst + " " + converted + ", " + power(f.m_signed ? f.m_bits - 1 : f.m_bits, t.m_bits));
            const std::string back = saturating_to_int(f.m_signed, src, dst, converted);
            ok = both(below, emit("icmp eq " + src + " " + back + ", " + v));
        } else if (f.m_kind == hir::TypeKind::Float && t.m_kind == hir::TypeKind::Float) {
            if (f.m_bits < t.m_bits) {
                converted = emit("fpext " + src + " " + v + " to " + dst);
            } else if (f.m_bits > t.m_bits) {
                // the narrower float holds it when it reads back the same; NaN stays NaN
                converted = emit("fptrunc " + src + " " + v + " to " + dst);
                const std::string back = emit("fpext " + dst + " " + converted + " to " + src);
                ok = emit("or i1 " + emit("fcmp oeq " + src + " " + back + ", " + v) + ", " + emit("fcmp uno " + src + " " + v + ", " + v));
            }
        } else {
            throw Unsupported("a checked conversion from '" + m_module.m_types.text(from) + "' to '" + m_module.m_types.text(to) + "'");
        }
        if (!optional) {
            if (ok != "true") stop_unless(ok, "the value does not fit in '" + m_module.m_types.text(to) + "' (the 'as!' here)", m_stmt_span);
            return {converted};
        }
        const std::string optional_type = type(rv.m_type);
        const std::string flagged = emit("insertvalue " + optional_type + " undef, i1 " + ok + ", 0");
        return {emit("insertvalue " + optional_type + " " + flagged + ", " + dst + " " + converted + ", 1")};
    }

    /// An implicit conversion or a cast between integers, floats, bools and pointers.
    Value convert(const mir::Rvalue& rv) {
        if (rv.m_kind == mir::RvalueKind::Cast && (rv.m_cast == CastKind::Try || rv.m_cast == CastKind::Must)) return checked_convert(rv);
        const mir::Operand& operand = rv.m_operands[0];
        const TypeId from = operand.m_type;
        const TypeId to = rv.m_type;
        if (rv.m_kind == mir::RvalueKind::Cast && (rv.m_cast == CastKind::Dynamic || rv.m_cast == CastKind::Bit)) {
            throw Unsupported("a dynamic or bit cast");
        }
        if (from == to) return {value(operand)};
        if (is_lanes(to) && from == info(to).m_inner) {   // one value in every lane
            const std::string scalar = value(operand);
            const std::string one = temp();
            const std::string all = temp();
            const std::string lane = type(from);
            const std::string vt = vector_type(to);
            const std::string count = std::to_string(info(to).m_length);
            line(one + " = insertelement " + vt + " poison, " + lane + " " + scalar + ", i64 0");
            line(all + " = shufflevector " + vt + " " + one + ", " + vt + " poison, <" + count + " x i32> zeroinitializer");
            return {array_of(all, to)};
        }
        const std::string v = value(operand);
        const std::string src = type(from);
        const std::string dst = type(to);
        const std::string result = temp();
        const hir::Type& f = info(from);
        const hir::Type& t = info(to);
        const auto source_is_int = f.m_kind == hir::TypeKind::Int || f.m_kind == hir::TypeKind::Bool;
        if (is_view(from) && is_view(to)) {   // opaque pointers: nothing to convert
            if (m_options.m_null_check && f.m_kind == hir::TypeKind::Pointer && t.m_kind == hir::TypeKind::Reference) check_not_null(v);
            return {v};
        }
        if (source_is_int && t.m_kind == hir::TypeKind::Int) {
            const unsigned from_bits = f.m_kind == hir::TypeKind::Bool ? 1 : f.m_bits;
            if (from_bits == t.m_bits) return {v};
            if (from_bits > t.m_bits) {
                line(result + " = trunc " + src + " " + v + " to " + dst);
            } else {
                line(result + " = " + (f.m_signed && f.m_kind == hir::TypeKind::Int ? "sext " : "zext ") + src + " " + v + " to " + dst);
            }
            return {result};
        }
        if (f.m_kind == hir::TypeKind::Int && t.m_kind == hir::TypeKind::Bool) {
            line(result + " = icmp ne " + src + " " + v + ", 0");
            return {result};
        }
        if (f.m_kind == hir::TypeKind::Bool && t.m_kind == hir::TypeKind::Bool) return {v};
        if (source_is_int && t.m_kind == hir::TypeKind::Float) {
            line(result + " = " + (f.m_kind == hir::TypeKind::Int && f.m_signed ? "sitofp " : "uitofp ") + src + " " + v + " to " + dst);
            return {result};
        }
        if (f.m_kind == hir::TypeKind::Float && t.m_kind == hir::TypeKind::Int) {
            line(result + " = " + (t.m_signed ? "fptosi " : "fptoui ") + src + " " + v + " to " + dst);
            return {result};
        }
        if (f.m_kind == hir::TypeKind::Float && t.m_kind == hir::TypeKind::Float) {
            line(result + " = " + (f.m_bits < t.m_bits ? "fpext " : "fptrunc ") + src + " " + v + " to " + dst);
            return {result};
        }
        if (is_view(from) && t.m_kind == hir::TypeKind::Int) {
            line(result + " = ptrtoint ptr " + v + " to " + dst);
            return {result};
        }
        if (f.m_kind == hir::TypeKind::Int && is_view(to)) {
            line(result + " = inttoptr " + src + " " + v + " to ptr");
            return {result};
        }
        throw Unsupported("a conversion from '" + m_module.m_types.text(from) + "' to '" + m_module.m_types.text(to) + "'");
    }

    // ---- calls ----------------------------------------------------------------------------------

    /// A class or struct marked `@pinned`: its values stay where they were built.
    [[nodiscard]] bool is_pinned(TypeId t) const {
        const hir::ClassInfo* cls = m_module.find_class(m_module.m_types.get(t));
        return cls != nullptr && cls->m_decl != nullptr && has_decl_attribute(cls->m_decl, "pinned");
    }

    /// A constructor of a @pinned type builds the object in the caller's place: it takes that place's address (`sret`) and returns nothing.
    [[nodiscard]] bool is_pinned_ctor(const FunctionDeclNode* callee, TypeId result) const {
        return callee != nullptr && callee->m_is_ctor && result != hir::NO_TYPE && m_module.m_types.get(result).m_kind == hir::TypeKind::Named && is_pinned(result);
    }

    /// `destination`: for a constructor of a @pinned type, the address it builds the object at (a fresh slot when empty).
    Value call(const mir::Rvalue& rv, std::string destination = {}) {
        if (rv.m_callee == nullptr && rv.m_text.starts_with("@stop ")) {
            stop_with(rv.m_text.substr(6), m_stmt_span);   // a failed `@pre` / `@post`: the block ends with `unreachable` after it
            return {};
        }
        std::vector<std::string> args;
        std::vector<std::string> types;
        if (is_pinned_ctor(rv.m_callee, rv.m_type)) {
            const std::string object = type(rv.m_type);
            if (destination.empty()) {
                destination = "%pin" + std::to_string(m_next_env++);
                m_entry_allocas += "  " + destination + " = alloca " + object + "\n";
            }
            args.push_back("ptr sret(" + object + ") " + destination);
            types.push_back("ptr sret(" + object + ")");
            for (const mir::Operand& operand : rv.m_operands) {
                args.push_back(type(operand.m_type) + " " + value(operand));
                types.push_back(type(operand.m_type));
            }
            const std::string target = callee_symbol(rv.m_callee, rv.m_text, "void", types, false);
            line("call void " + target + "(" + join(args, ", ", std::identity{}) + ")");
            return {};
        }
        if (rv.m_op == TokenKind::KwAsync) {
            // the drop of an async fn's frame: `<fn>#drop(ptr frame)`
            const hir::Type& address_type = m_module.m_types.get(rv.m_operands[0].m_type);   // `&frame`
            const mir::Function* owner = address_type.m_kind == hir::TypeKind::Frame ? frame_function(address_type)
                                       : frame_function(m_module.m_types.get(address_type.m_inner));
            if (owner == nullptr) throw Unsupported("dropping the future of '" + rv.m_text + "', an async fn of another module");
            const std::string address = value(rv.m_operands[0]);
            m_calls.insert(raw_symbol(owner->m_decl, rv.m_text + "#drop"));
            line("call void " + symbol_of(owner->m_decl, rv.m_text + "#drop") + "(ptr " + address + ")");
            return {};
        }
        if (rv.m_callee != nullptr && has_attribute(rv.m_callee, "extern") && extern_symbol(rv.m_callee).starts_with("llvm.atomic.")) {
            return atomic(rv, extern_symbol(rv.m_callee).substr(12));
        }
        if (rv.m_callee != nullptr && has_attribute(rv.m_callee, "intrinsic")) return intrinsic(rv, intrinsic_name(rv.m_callee));
        bool by_value = is_aggregate(rv.m_type);
        for (const mir::Operand& operand : rv.m_operands) {
            args.push_back(type(operand.m_type) + " " + value(operand));
            types.push_back(type(operand.m_type));
            by_value = by_value || is_aggregate(operand.m_type);
        }
        const std::string ret = is_void(rv.m_type) ? "void" : type(rv.m_type);
        // the poll of an async fn's frame (`await`) is `<fn>#poll(ptr frame, ptr cx)`
        const std::string target = callee_symbol(rv.m_callee, rv.m_op == TokenKind::KwAwait ? rv.m_text + "#poll" : rv.m_text, ret, types, by_value);
        const std::string joined = join(args, ", ", std::identity{});
        // A C variadic function is called through its own type, `i32 (ptr, ...)`: the ABI passes the extra arguments its own way
        // and a C function declared with another type elsewhere through this call's own type, so two modules may declare one C
        // symbol differently (`syscall` with the arguments each needs)
        const std::string own_type = ret + " (" + join(types, ", ", std::identity{}) + ")";
        const bool other_type = rv.m_callee != nullptr && has_attribute(rv.m_callee, "extern") && !is_c_variadic(rv.m_callee) &&
                                m_extern_signature.contains(extern_symbol(rv.m_callee)) && m_extern_signature.at(extern_symbol(rv.m_callee)) != own_type;
        const std::string called = is_c_variadic(rv.m_callee) ? ret + " (" + variadic_signature(rv.m_callee, types) + ")" : other_type ? own_type : ret;
        if (ret == "void") {
            line("call " + called + " " + target + "(" + joined + ")");
            return {};
        }
        const std::string result = temp();
        line(result + " = call " + called + " " + target + "(" + joined + ")");
        return {result};
    }

    /// `@intrinsic("llvm.sqrt") fn sqrt<T>(x: T) -> T`: a call of the LLVM intrinsic named for its operand type (`llvm.sqrt.f64`).
    /// `llvm.ctlz` and `llvm.cttz` take `false` after the value (zero gives the width); `llvm.fshl` / `llvm.fshr` with two operands
    /// rotate (`fshl(x, x, n)`). `libm.atan2` is the C function: `atan2` for an `f64`, `atan2f` for an `f32` (the functions LLVM
    /// has no intrinsic for in every version foolc supports).
    Value intrinsic(const mir::Rvalue& rv, const std::string& name) {
        if (rv.m_operands.empty()) throw Unsupported("the intrinsic '" + name + "' needs an operand");
        const std::string t = type(rv.m_operands[0].m_type);
        const std::string suffix = t == "double" ? "f64" : t == "float" ? "f32" : t;
        if (name == "llvm.bswap" && t == "i8") return {value(rv.m_operands[0])};   // one byte: nothing to swap (LLVM has no i8 form)
        std::vector<std::string> args;
        std::vector<std::string> types;
        for (const mir::Operand& operand : rv.m_operands) {
            args.push_back(type(operand.m_type) + " " + value(operand));
            types.push_back(type(operand.m_type));
        }
        if (name == "llvm.ctlz" || name == "llvm.cttz") {
            args.emplace_back("i1 false");
            types.emplace_back("i1");
        } else if ((name == "llvm.fshl" || name == "llvm.fshr") && args.size() == 2) {
            args.insert(args.begin() + 1, args[0]);
            types.insert(types.begin() + 1, types[0]);
            // the amount is of the value's type
            if (types[2] != t) {
                const std::string amount = temp();
                line(amount + " = zext " + args[2] + " to " + t);
                args[2] = t + " " + amount;
                types[2] = t;
            }
        }
        const bool libm = name.starts_with("libm.");
        const std::string symbol = libm ? name.substr(5) + (t == "float" ? "f" : "") : name + "." + suffix;
        const std::string ret = is_void(rv.m_type) ? "void" : type(rv.m_type);
        m_externs.emplace(symbol, "declare " + ret + " @" + symbol + "(" + join(types, ", ", std::identity{}) + ")");
        const std::string call = "call " + ret + " @" + symbol + "(" + join(args, ", ", std::identity{}) + ")";
        if (ret == "void") {
            line(call);
            return {};
        }
        const std::string result = temp();
        line(result + " = " + call);
        return {result};
    }

    /// `core:sys:intrinsics`' `@extern("llvm", link_name = "llvm.atomic.<op>")`: an atomic instruction on an integer or a pointer. The
    /// last operand is a MemoryOrder (Relaxed, Acquire, Release, AcqRel, SeqCst); LLVM wants it fixed, so one that is not a constant
    /// becomes a switch over the five (folded away once the call is inlined with a constant).
    Value atomic(const mir::Rvalue& rv, const std::string& op) {
        const bool returns = !is_void(rv.m_type);
        const TypeId value_type = op == "load" ? rv.m_type : op == "fence" ? hir::NO_TYPE : rv.m_operands[1].m_type;
        std::string t;
        std::string align;
        if (value_type != hir::NO_TYPE) {
            const hir::TypeKind kind = m_module.m_types.get(value_type).m_kind;
            if (kind != hir::TypeKind::Int && kind != hir::TypeKind::Pointer && kind != hir::TypeKind::Reference) {
                throw Unsupported("an atomic " + op + " of '" + m_module.m_types.text(value_type) + "': atomics hold integers and pointers");
            }
            t = type(value_type);
            align = ", align " + std::to_string(abi_align(value_type));
        }
        // the orderings each operation may take, by MemoryOrder; a load cannot release nor a store acquire (the next stronger one)
        static constexpr const char* LOAD[] = {"monotonic", "acquire", "seq_cst", "acquire", "seq_cst"};
        static constexpr const char* STORE[] = {"monotonic", "seq_cst", "release", "release", "seq_cst"};
        static constexpr const char* RMW[] = {"monotonic", "acquire", "release", "acq_rel", "seq_cst"};
        static constexpr const char* FAILURE[] = {"monotonic", "acquire", "monotonic", "acquire", "seq_cst"};
        std::vector<std::string> operands;
        for (size_t i = 0; i + 1 < rv.m_operands.size(); ++i) operands.push_back(value(rv.m_operands[i]));
        const auto emit = [&](size_t order) -> std::string {
            if (op == "fence") {
                if (order != 0) line(std::string("fence ") + RMW[order]);   // a relaxed fence orders nothing
                return {};
            }
            const std::string result = temp();
            if (op == "load") {
                line(result + " = load atomic " + t + ", ptr " + operands[0] + " " + LOAD[order] + align);
            } else if (op == "store") {
                line("store atomic " + t + " " + operands[1] + ", ptr " + operands[0] + " " + STORE[order] + align);
            } else if (op == "cmp.xchg") {
                const std::string pair = temp();
                line(pair + " = cmpxchg ptr " + operands[0] + ", " + t + " " + operands[1] + ", " + t + " " + operands[2] + " " + RMW[order] + " " +
                     FAILURE[order] + align);
                line(result + " = extractvalue { " + t + ", i1 } " + pair + ", 1");
            } else if (op.starts_with("rmw.")) {
                line(result + " = atomicrmw " + op.substr(4) + " ptr " + operands[0] + ", " + t + " " + operands[1] + " " + RMW[order] + align);
            } else {
                throw Unsupported("the intrinsic 'llvm.atomic." + op + "' (load, store, cmp.xchg, rmw.<op> and fence are known)");
            }
            return result;
        };
        const std::string order = value(rv.m_operands.back());
        if (!order.empty() && std::ranges::all_of(order, [](char c) { return c >= '0' && c <= '9'; })) {
            const size_t fixed = std::min<size_t>(std::stoul(order), 4);
            const std::string result = emit(fixed);
            return returns ? Value{result} : Value{};
        }
        const std::string base = "atomic" + std::to_string(m_next_temp++);
        line("switch i32 " + order + ", label %" + base + ".4 [ i32 0, label %" + base + ".0 i32 1, label %" + base + ".1 i32 2, label %" + base +
             ".2 i32 3, label %" + base + ".3 ]");
        std::vector<std::string> results;
        for (size_t k = 0; k < 5; ++k) {
            start_label(base + "." + std::to_string(k));
            results.push_back(emit(k));
            line("br label %" + base + ".end");
        }
        start_label(base + ".end");
        if (!returns) return {};
        const std::string result = temp();
        std::string incoming;
        for (size_t k = 0; k < 5; ++k) incoming += (k != 0 ? ", [ " : "[ ") + results[k] + ", %" + base + "." + std::to_string(k) + " ]";
        line(result + " = phi " + type(rv.m_type) + " " + incoming);
        return {result};
    }

    [[nodiscard]] static bool is_c_variadic(const FunctionDeclNode* callee) { return callee != nullptr && callee->m_c_variadic && has_attribute(callee, "extern"); }

    /// `ptr, i32, ...`: the fixed parameters' types of a C variadic function, then `...`.
    [[nodiscard]] static std::string variadic_signature(const FunctionDeclNode* callee, const std::vector<std::string>& types) {
        const size_t fixed = std::min(callee->m_params.size(), types.size());
        std::string out;
        for (size_t k = 0; k < fixed; ++k) out += types[k] + ", ";
        return out + "...";
    }

    /// The symbol to call for a function of Fool: this module's, declared when another module defines it, or a C function
    /// (declared too). `by_value` says a class or enum is passed or returned, which a C function cannot take yet.
    std::string callee_symbol(const FunctionDeclNode* callee, const std::string& display, const std::string& ret,
                              const std::vector<std::string>& types, bool by_value) {
        // A function of this module: same declaration and the same (instance) name.
        for (const mir::Function& candidate : m_module.m_functions) {
            if (candidate.m_lowered && candidate.m_decl == callee && candidate.m_name == display) {
                m_calls.insert(raw_symbol(candidate.m_decl, candidate.m_name));
                return symbol_of(candidate.m_decl, candidate.m_name);
            }
            // the poll of an async fn of this module: `<fn>#poll`
            if (candidate.m_lowered && candidate.m_async && candidate.m_decl == callee && display == candidate.m_name + "#poll") {
                m_calls.insert(raw_symbol(candidate.m_decl, display));
                return symbol_of(candidate.m_decl, display);
            }
        }
        const std::string signature = is_c_variadic(callee) ? variadic_signature(callee, types) : join(types, ", ", std::identity{});
        const std::string full = ret + " (" + signature + ")";
        const auto declare_once = [&](const std::string& symbol, const std::string& line_text, bool c_function = false) {
            const auto [at, inserted] = m_extern_signature.emplace(symbol, full);
            if (!inserted && c_function) return;   // the first declaration stays; each call names its own type
            if (!inserted && at->second != full) {
                m_result.m_problems.push_back("'" + symbol + "' is called with two different signatures: " + at->second + " and " + full);
            }
            m_externs[symbol] = line_text;
        };
        if (callee != nullptr && !has_attribute(callee, "extern") && is_foreign(callee)) {
            // A function another module defines: declared from this call's own operand and result types.
            const std::string symbol = symbol_of(callee, display);
            declare_once(symbol, "declare " + ret + " " + symbol + "(" + signature + ")");
            m_calls.insert(raw_symbol(callee, display));
            return symbol;
        }
        if (callee == nullptr || !has_attribute(callee, "extern")) {
            // an instance of this module that could not be lowered (`use<bool>` whose call fits no overload): its own reason
            for (const mir::Function& candidate : m_module.m_functions) {
                if (!candidate.m_lowered && candidate.m_decl == callee && candidate.m_name == display && !candidate.m_reason.empty()) {
                    throw Unsupported("a call to '" + display + "', which cannot be built: " + candidate.m_reason);
                }
            }
            throw Unsupported("a call to '" + display + "', which was not emitted (this module has no such function that the backend can emit)");
        }
        if (by_value) throw Unsupported("a class, enum or function value passed to or returned from the C function '" + display + "' (the C layout is not implemented yet)");
        const std::string symbol = extern_symbol(callee);
        declare_once(symbol, "declare " + ret + " @" + quoted(symbol) + "(" + signature + ")", true);
        return "@" + quoted(symbol);
    }

    /// `@size_of<T>()` and `@align_of<T>()`: the layout LLVM gives T, read the usual way, as the address of element 1 of a
    /// T array at null (the alignment: of the T that follows one byte in a struct).
    Value size_of(const mir::Rvalue& rv) {
        const std::string subject = type(rv.m_subject);
        const std::string address = temp();
        if (rv.m_index == 0) {
            line(address + " = getelementptr " + subject + ", ptr null, i32 1");
        } else {
            line(address + " = getelementptr { i8, " + subject + " }, ptr null, i32 0, i32 1");
        }
        const std::string result = temp();
        line(result + " = ptrtoint ptr " + address + " to " + type(rv.m_type));
        return {result};
    }

    // ---- function values ------------------------------------------------------------------------

    /// A named function used as a value: its thunk `<symbol>.fv`, which takes the (unused) environment first and then
    /// calls the function, paired with no environment.
    Value function_ref(const mir::Rvalue& rv) {
        const hir::Type& function_type = m_module.m_types.get(rv.m_type);
        std::vector<std::string> types;
        std::string params;
        std::string forwarded;
        bool by_value = false;
        for (size_t i = 0; i < function_type.m_params.size(); ++i) {
            types.push_back(type(function_type.m_params[i]));
            by_value = by_value || is_aggregate(function_type.m_params[i]);
            params += ", " + types.back() + " %a" + std::to_string(i);
            forwarded += (i != 0 ? ", " : "") + types.back() + " %a" + std::to_string(i);
        }
        const bool returns_nothing = is_void(function_type.m_inner);
        const std::string ret = returns_nothing ? "void" : type(function_type.m_inner);
        by_value = by_value || is_aggregate(function_type.m_inner);
        const std::string target = callee_symbol(rv.m_callee, rv.m_text, ret, types, by_value);
        if (function_type.m_const) return {target};   // `@extern("C") fn`: the function's own address, no thunk, no environment
        std::string thunk = "@" + quoted(raw_symbol(rv.m_callee, rv.m_text) + ".fv");
        if (!m_thunks.contains(thunk)) {
            std::string definition = "define internal " + ret + " " + thunk + "(ptr %env" + params + ") {\nentry:\n";
            if (returns_nothing) {
                definition += "  call void " + target + "(" + forwarded + ")\n  ret void\n}\n\n";
            } else {
                definition += "  %r = call " + ret + " " + target + "(" + forwarded + ")\n  ret " + ret + " %r\n}\n\n";
            }
            m_thunks[thunk] = std::move(definition);
        }
        return {"{ ptr " + thunk + ", ptr null }"};
    }

    /// The values of a `{ a, b }` list in a row of slots, allocated once in the entry block like a closure's environment: the list is
    /// used up by the constructor it is passed to, so a loop can use the same slots again.
    Value list_items(const mir::Rvalue& rv) {
        if (rv.m_operands.empty()) return {"null"};
        const std::string element = type(rv.m_operands[0].m_type);
        const std::string slots = "%env" + std::to_string(m_next_env++);
        m_entry_allocas += "  " + slots + " = alloca [" + std::to_string(rv.m_operands.size()) + " x " + element + "]\n";
        for (size_t i = 0; i < rv.m_operands.size(); ++i) {
            const std::string item = value(rv.m_operands[i]);
            const std::string slot = temp();
            line(slot + " = getelementptr " + element + ", ptr " + slots + ", i64 " + std::to_string(i));
            line("store " + element + " " + item + ", ptr " + slot);
        }
        return {slots};
    }

    /// A lambda as a value: the address of its hidden function, and an environment: one slot per captured variable holding
    /// that variable's address (the lambda uses them by reference). The environment lives in the enclosing function's frame.
    Value closure(const mir::Rvalue& rv) {
        const mir::Function* lambda = nullptr;
        for (const mir::Function& candidate : m_module.m_functions) {
            if (candidate.m_is_lambda && candidate.m_name == rv.m_text) lambda = &candidate;
        }
        if (lambda == nullptr) throw Unsupported("the lambda '" + rv.m_text + "' (it is not in the module)");
        if (!lambda->m_lowered) throw Unsupported("the lambda '" + rv.m_text + "': " + one_line(lambda->m_reason));
        m_calls.insert(raw_symbol(lambda->m_decl, lambda->m_name));
        std::string environment = "null";
        if (!rv.m_captures.empty()) {
            const std::string array = "[" + std::to_string(rv.m_captures.size()) + " x ptr]";
            environment = "%env" + std::to_string(m_next_env++);
            m_entry_allocas += "  " + environment + " = alloca " + array + "\n";
            for (size_t i = 0; i < rv.m_captures.size(); ++i) {
                const std::string target = address(rv.m_captures[i]);
                const std::string slot = temp();
                line(slot + " = getelementptr ptr, ptr " + environment + ", i64 " + std::to_string(i));
                line("store ptr " + target + ", ptr " + slot);
            }
        }
        // An environment is a local name, so the pair is built with `insertvalue` (a constant struct cannot hold it).
        const std::string with_code = temp();
        const std::string pair = temp();
        line(with_code + " = insertvalue { ptr, ptr } undef, ptr " + symbol_of(lambda->m_decl, lambda->m_name) + ", 0");
        line(pair + " = insertvalue { ptr, ptr } " + with_code + ", ptr " + environment + ", 1");
        return {pair};
    }

    /// A call through a function value: its code address and environment, then the arguments.
    Value call_value(const mir::Rvalue& rv) {
        const std::string callee = value(rv.m_operands[0]);
        if (m_module.m_types.get(rv.m_operands[0].m_type).m_const) {
            // a C function pointer: called as it is, with the arguments only
            std::string args;
            for (size_t i = 1; i < rv.m_operands.size(); ++i) args += (i != 1 ? ", " : "") + type(rv.m_operands[i].m_type) + " " + value(rv.m_operands[i]);
            const std::string ret = is_void(rv.m_type) ? "void" : type(rv.m_type);
            if (ret == "void") {
                line("call void " + callee + "(" + args + ")");
                return {};
            }
            const std::string result = temp();
            line(result + " = call " + ret + " " + callee + "(" + args + ")");
            return {result};
        }
        const std::string code = temp();
        const std::string environment = temp();
        line(code + " = extractvalue { ptr, ptr } " + callee + ", 0");
        line(environment + " = extractvalue { ptr, ptr } " + callee + ", 1");
        std::string args = "ptr " + environment;
        std::string types = "ptr";
        for (size_t i = 1; i < rv.m_operands.size(); ++i) {
            args += ", " + type(rv.m_operands[i].m_type) + " " + value(rv.m_operands[i]);
            types += ", " + type(rv.m_operands[i].m_type);
        }
        const std::string ret = is_void(rv.m_type) ? "void" : type(rv.m_type);
        if (ret == "void") {
            line("call void " + code + "(" + args + ")");
            return {};
        }
        const std::string result = temp();
        line(result + " = call " + ret + " " + code + "(" + args + ")");
        return {result};
    }

    // ---- statements, terminators, functions -----------------------------------------------------

    void statement(const mir::Statement& s) {
        set_location(s.m_span);
        m_stmt_span = s.m_span;
        if (s.m_kind == mir::StatementKind::Eval) {
            (void)rvalue(s.m_value);
            return;
        }
        if (s.m_value.m_kind == mir::RvalueKind::Call && is_pinned_ctor(s.m_value.m_callee, s.m_value.m_type)) {
            (void)call(s.m_value, address(s.m_place));   // built in its place
            return;
        }
        // An array copied from another place: memcpy, so a large one does not become a load and a store of every element
        if (s.m_value.m_kind == mir::RvalueKind::Use && s.m_value.m_operands.size() == 1 && s.m_value.m_operands[0].m_kind == mir::OperandKind::Read &&
            m_module.m_types.get(s.m_place.type()).m_kind == hir::TypeKind::Array && abi_size(s.m_place.type()) > 16) {
            const std::string from = address(s.m_value.m_operands[0].m_place);
            const std::string to = address(s.m_place);
            m_externs.emplace("llvm.memcpy.p0.p0.i64", "declare void @llvm.memcpy.p0.p0.i64(ptr, ptr, i64, i1)");
            line("call void @llvm.memcpy.p0.p0.i64(ptr " + to + ", ptr " + from + ", i64 " + std::to_string(abi_size(s.m_place.type())) + ", i1 false)");
            return;
        }
        // Compute the value first, then the destination's address: both only read, and this keeps loads before the store.
        const Value v = rvalue(s.m_value);
        if (whole_promoted(s.m_place)) {
            if (v.m_text.empty()) throw Unsupported("storing the value of a call that returns nothing");
            m_defs[m_block][s.m_place.m_local] = v.m_text;
            return;
        }
        const std::string destination = address(s.m_place);
        const TypeId place_type = s.m_place.type();
        if (v.m_text.empty()) throw Unsupported("storing the value of a call that returns nothing");
        line("store " + type(place_type) + " " + v.m_text + ", ptr " + destination);
    }

    /// `match`: the tag is the value itself for a payload-free enum, else field 0 of the struct (read through its address).
    void switch_on_tag(const mir::Terminator& t) {
        const TypeId enum_type = t.m_value.m_type;
        if (m_module.m_types.get(enum_type).m_kind == hir::TypeKind::Int) {
            // an integer (an async fn's state): the cases are its values
            const std::string int_t = type(enum_type);
            std::string cases;
            for (const mir::SwitchCase& arm : t.m_cases) cases += " " + int_t + " " + std::to_string(arm.m_variant) + ", label %" + block_label(arm.m_target);
            line("switch " + int_t + " " + value(t.m_value) + ", label %" + block_label(t.m_else) + " [" + cases + " ]");
            return;
        }
        const hir::EnumInfo* en = m_module.find_enum(m_module.m_types.get(enum_type));
        if (en == nullptr) throw Unsupported("a match on '" + m_module.m_types.text(enum_type) + "'");
        const std::string tag_t = tag_type(*en);
        std::string tag;
        if (en->is_plain()) {
            tag = value(t.m_value);
        } else {
            if (t.m_value.m_kind != mir::OperandKind::Read) throw Unsupported("a match on a value that is not held in a variable");
            const std::string slot = address(t.m_value.m_place);
            const std::string field = temp();
            line(field + " = getelementptr " + type(enum_type) + ", ptr " + slot + ", i32 0, i32 0");
            tag = temp();
            line(tag + " = load " + tag_t + ", ptr " + field);
        }
        std::string cases;
        for (const mir::SwitchCase& arm : t.m_cases) {
            cases += " " + tag_t + " " + std::to_string(en->m_variants[arm.m_variant].m_value) + ", label %" + block_label(arm.m_target);
        }
        line("switch " + tag_t + " " + tag + ", label %" + block_label(t.m_else) + " [" + cases + " ]");
    }

    void terminator(const mir::Terminator& t) {
        set_location(t.m_span);
        switch (t.m_kind) {
            case mir::TerminatorKind::Goto: line("br label %" + block_label(t.m_target)); break;
            case mir::TerminatorKind::Branch: {
                const std::string condition = value(t.m_value);
                line("br i1 " + condition + ", label %" + block_label(t.m_target) + ", label %" + block_label(t.m_else));
                break;
            }
            case mir::TerminatorKind::Return:
                if (m_builds_in_place) {
                    line("ret void");   // the object is already in the caller's place
                } else if (t.m_has_value && !is_void(m_fn->m_return) && t.m_value.m_kind != mir::OperandKind::Unit) {
                    const std::string v = value(t.m_value);
                    line("ret " + type(m_fn->m_return) + " " + v);
                } else {
                    line("ret void");
                }
                break;
            case mir::TerminatorKind::Switch: switch_on_tag(t); break;
            case mir::TerminatorKind::Unreachable:
                if (t.m_trap && !m_options.m_release) {
                    m_externs.emplace("llvm.trap", "declare void @llvm.trap()");
                    line("call void @llvm.trap()");
                }
                line("unreachable");
                break;
        }
    }

    /// A debug build's test of `@noalias`, on entry: the memory of a `@noalias` parameter does not overlap the memory of another
    /// pointer or reference parameter (unless both are read-only). It sees the pointees only, not what they point to in turn.
    void check_noalias(const mir::Function& fn) {
        if (fn.m_noalias.empty() || fn.m_decl == nullptr) return;
        const auto count_of = [&](size_t param) -> const hir::NoAliasParam* {
            for (const hir::NoAliasParam& entry : fn.m_noalias) {
                if (entry.m_param == param) return &entry;
            }
            return nullptr;
        };
        // the bytes a parameter covers: one pointee, or as many as its `@noalias(n)` says
        const auto extent = [&](size_t param) {
            const hir::Type& view = info(fn.m_locals[param].m_type);
            const uint64_t size = is_void(view.m_inner) ? 1 : std::max<uint64_t>(abi_size(view.m_inner), 1);
            const hir::NoAliasParam* entry = count_of(param);
            // (a size that does not fit in 64 bits is the largest one: it never wraps to a small one)
            const uint64_t most = UINT64_MAX / size;
            if (entry == nullptr || entry->m_count_param == SIZE_MAX) return std::to_string(size * std::min(entry == nullptr ? 1 : entry->m_count, most));
            const TypeId count_type = fn.m_locals[entry->m_count_param].m_type;
            std::string count = "%p" + std::to_string(entry->m_count_param);
            if (info(count_type).m_bits < 64) {
                const std::string wide = temp();
                line(wide + " = " + (is_signed(count_type) ? "sext " : "zext ") + type(count_type) + " " + count + " to i64");
                count = wide;
            } else if (info(count_type).m_bits > 64) {
                const std::string narrow = temp();
                line(narrow + " = trunc " + type(count_type) + " " + count + " to i64");
                count = narrow;
            }
            const auto clamp = [&](const char* name, const std::string& bound) {
                const std::string full = std::string("llvm.") + name + ".i64";
                m_externs.emplace(full, "declare i64 @" + full + "(i64, i64)");
                const std::string clamped = temp();
                line(clamped + " = call i64 @" + full + "(i64 " + count + ", i64 " + bound + ")");
                count = clamped;
            };
            if (is_signed(count_type)) clamp("smax", "0");   // a negative count covers no elements
            if (size > 1) clamp("umin", std::to_string(most));
            const std::string bytes = temp();
            line(bytes + " = mul i64 " + count + ", " + std::to_string(size));
            return bytes;
        };
        for (const hir::NoAliasParam& entry : fn.m_noalias) {
            const size_t a = entry.m_param;
            for (size_t b = 0; b < fn.m_param_count; ++b) {
                const hir::Type& other = info(fn.m_locals[b].m_type);
                if (b == a || (other.m_kind != hir::TypeKind::Pointer && other.m_kind != hir::TypeKind::Reference)) continue;
                if (count_of(b) != nullptr && b < a) continue;   // that pair is checked from `b`'s side
                if (info(fn.m_locals[a].m_type).m_const && other.m_const) continue;   // two readers may share
                if (!m_overlap_check_used) declare_stop();
                m_overlap_check_used = true;
                const std::string where = std::string(!fn.m_decl->m_file.empty() ? fn.m_decl->m_file : std::string_view(m_options.m_module_name)) +
                                          ":" + std::to_string(fn.m_decl->m_span.m_start.m_line) + ":" + std::to_string(fn.m_decl->m_span.m_start.m_column) +
                                          ": '@noalias' broken: parameters " + std::to_string(a + 1) + " and " + std::to_string(b + 1) + " overlap\n";
                const size_t text = string_global(where);
                const std::string a_bytes = extent(a);
                const std::string b_bytes = extent(b);
                line("call void @fool.overlap_check(ptr %p" + std::to_string(a) + ", i64 " + a_bytes + ", ptr %p" + std::to_string(b) + ", i64 " + b_bytes +
                     ", ptr @.str." + std::to_string(text) + ", i64 " + std::to_string(where.size()) + ")");
            }
        }
    }

    std::string emit_function(const mir::Function& fn) {
        m_fn = &fn;
        m_body.clear();
        m_entry_allocas.clear();
        m_next_temp = 0;
        m_next_env = 0;

        m_builds_in_place = !fn.m_is_lambda && fn.m_ctor_self != mir::NO_LOCAL && is_pinned_ctor(fn.m_decl, fn.m_return);
        std::string params = fn.m_is_lambda ? "ptr %env" : m_builds_in_place ? "ptr sret(" + type(fn.m_return) + ") %self.out" : "";
        if (fn.m_async) {
            params = "ptr %frame, ptr %cx";   // the poll: the parameters are in the frame already
        } else {
            for (size_t i = 0; i < fn.m_param_count; ++i) {
                const bool noalias = std::ranges::any_of(fn.m_noalias, [&](const hir::NoAliasParam& entry) { return entry.m_param == i; });
                params += (params.empty() ? "" : ", ") + type(fn.m_locals[i].m_type) + (noalias ? " noalias" : "") + " %p" + std::to_string(i);
            }
        }
        const std::string ret = is_void(fn.m_return) || m_builds_in_place ? "void" : type(fn.m_return);
        const std::string symbol = symbol_of(fn.m_decl, fn.m_async ? fn.m_name + "#poll" : fn.m_name);
        std::vector<mir::LocalId> in_frame;
        std::string frame;
        if (fn.m_async) {
            in_frame = frame_locals(fn);
            const std::string builder = frame_builder(fn);
            frame = builder.empty() ? std::string{} : "%" + quoted("frame." + raw_symbol(fn.m_decl, fn.m_name));
            m_frame_builders += builder;
        }

        begin_debug(fn, fn.m_async ? fn.m_name + "#poll" : fn.m_name);
        prepare_ssa(fn);
        for (size_t b = 0; b < fn.m_blocks.size(); ++b) {
            m_block = static_cast<mir::BlockId>(b);
            if (!m_sealed[b] && std::ranges::all_of(m_preds[b], [&](mir::BlockId p) { return p < b || p == fn.m_blocks.size(); })) seal(m_block);
            start_label(block_label(m_block));
            m_body += "  ;phis." + std::to_string(b) + "\n";
            for (const mir::Statement& s : fn.m_blocks[b].m_statements) statement(s);
            terminator(fn.m_blocks[b].m_terminator);
            m_end_label[b] = m_label;
        }
        for (size_t b = 0; b < fn.m_blocks.size(); ++b) {
            if (!m_sealed[b]) seal(static_cast<mir::BlockId>(b));
        }
        const std::string blocks = place_phis(std::move(m_body));

        // The entry block comes last: it holds what the blocks turned out to need (closure environments).
        m_dbg_loc = m_dbg_start;
        m_body = "entry:\n";
        for (size_t i = 0; i < fn.m_locals.size(); ++i) {
            if (is_void(fn.m_locals[i].m_type)) continue;
            const auto id = static_cast<mir::LocalId>(i);
            if (fn.m_locals[i].m_capture >= 0) {
                // A captured variable of the enclosing function: the environment holds its address, which is its slot here.
                const std::string at = temp();
                line(at + " = getelementptr ptr, ptr %env, i64 " + std::to_string(fn.m_locals[i].m_capture));
                line(local_slot(id) + " = load ptr, ptr " + at);
            } else if (m_builds_in_place && id == fn.m_ctor_self) {
                line(local_slot(id) + " = getelementptr inbounds i8, ptr %self.out, i64 0");   // `self` is the caller's place
            } else if (fn.m_async && id != fn.m_cx && !frame.empty() && std::ranges::find(in_frame, id) != in_frame.end()) {
                // a local of an async fn lives in its frame, so it keeps its value from one poll to the next
                const auto field = std::ranges::find(in_frame, id) - in_frame.begin();
                line(local_slot(id) + " = getelementptr inbounds " + frame + ", ptr %frame, i32 0, i32 " + std::to_string(field));
            } else if (!promoted(id)) {
                line(local_slot(id) + " = alloca " + type(fn.m_locals[i].m_type));
            }
        }
        m_body += m_entry_allocas;
        if (fn.m_async) {
            if (fn.m_cx != mir::NO_LOCAL) line("store ptr %cx, ptr " + local_slot(fn.m_cx));
        } else {
            for (size_t i = 0; i < fn.m_param_count; ++i) {
                if (promoted(static_cast<mir::LocalId>(i))) continue;   // its value is %pN itself
                line("store " + type(fn.m_locals[i].m_type) + " %p" + std::to_string(i) + ", ptr " + local_slot(static_cast<mir::LocalId>(i)));
            }
        }
        m_body += declare_locals(fn);
        if (!fn.m_async && !m_options.m_release) check_noalias(fn);
        line("br label %" + block_label(0));
        m_body += blocks;
        const std::string subprogram = m_dbg_scope;
        m_dbg_scope.clear();
        m_dbg_loc.clear();

        const char* linkage = fn.m_is_lambda || fn.m_is_private_copy ? "internal " : fn.m_is_instance ? "linkonce_odr " : "";
        // An instantiation (`String<Global>::append`) is emitted by every module that uses it, and the linker keeps one copy. ELF does that for
        // linkonce_odr alone, but COFF (Windows) needs the function in a COMDAT of its own: without one LLVM writes a weak external per object,
        // and lld-link reports the second as a duplicate symbol. Mach-O has no COMDATs (and needs none).
        const bool in_comdat = fn.m_is_instance && !fn.m_is_lambda && !fn.m_is_private_copy && target_has_comdat();
        std::string out;
        if (in_comdat) out += "$" + symbol.substr(1) + " = comdat any\n";
        // A forwarding function (`fn f(a: i32) = g(a, 1);`) is always inlined, at -O0 too: its callers call the target.
        const bool forward = fn.m_decl != nullptr && fn.m_decl->m_is_forward && !is_entry(fn);
        // `@inline`: a hint, `always` or `never` (mir::Function::m_inline)
        constexpr std::string_view INLINING[] = {"", " inlinehint", " alwaysinline", " noinline"};
        const std::string_view inlining = forward ? INLINING[2] : is_entry(fn) || fn.m_inline > 3 ? INLINING[0] : INLINING[fn.m_inline];
        out += std::string("define ") + linkage + ret + " " + symbol + "(" + params + ")" + std::string(inlining) + (in_comdat ? " comdat" : "") +
               (subprogram.empty() ? "" : " !dbg " + subprogram) + " {\n" + m_body + "}\n\n";
        if (is_entry(fn)) out += entry_wrapper(fn, symbol);
        return out;
    }

    /// False for Mach-O (Apple targets), where LLVM rejects COMDATs: the driver's target system, else the triple; with neither, the
    /// host (`--target linux-x86_64` on a Mac emits COMDATs, as on Linux).
    [[nodiscard]] bool target_has_comdat() const {
        if (!m_options.m_target_os.empty()) return m_options.m_target_os != "darwin" && m_options.m_target_os != "macos" && m_options.m_target_os != "ios";
        const std::string& triple = m_options.m_target_triple;
        if (triple.empty()) {
#if defined(__APPLE__)
            return false;
#else
            return true;
#endif
        }
        for (const char* apple : {"apple", "darwin", "macos", "ios"}) {
            if (triple.find(apple) != std::string::npos) return false;
        }
        return true;
    }

    /// The C `main` that runs a Fool `fn main`: its integer result is the exit status; a function returning nothing exits with 0.
    std::string entry_wrapper(const mir::Function& fn, const std::string& symbol) {
        const std::string ret = is_void(fn.m_return) ? "void" : type(fn.m_return);
        if (ret != "void" && ret != "i32") {
            m_result.m_problems.push_back("'main' must return nothing or i32, not '" + m_module.m_types.text(fn.m_return) + "'");
            return {};
        }
        m_result.m_has_main = true;
        m_result.m_main_symbol = raw_symbol(fn.m_decl, fn.m_name);
        // Outside wasm the C `main` keeps argc and argv for @std:sys:process, which reads them through `__fool_argc()` and
        // `__fool_argv()`; `__fool_environ()` gives it the C `environ`, which Fool cannot name (a weak reference: null where the C
        // library has none). Windows never asks for it (GetEnvironmentStringsW), and there the reference must not exist: with
        // --lto, lld resolves `environ` through oldnames.lib to `_environ`, which is not linked.
        const bool keeps_args = !target_is_wasm();
        const bool has_environ = !target_is_windows();
        std::string out;
        if (keeps_args) {
            out += "@fool.argc = internal global i32 0\n@fool.argv = internal global ptr null\n";
            if (has_environ) out += "@environ = extern_weak global ptr\n";
            out += "\ndefine i32 @main(i32 %argc, ptr %argv) {\nentry:\n  store i32 %argc, ptr @fool.argc\n  store ptr %argv, ptr @fool.argv\n";
        } else {
            out += "define i32 @main() {\nentry:\n";
        }
        if (ret == "void") {
            out += "  call void " + symbol + "()\n  ret i32 0\n";
        } else {
            out += "  %status = call i32 " + symbol + "()\n  ret i32 %status\n";
        }
        out += "}\n\n";
        if (keeps_args) {
            out += "define i32 @__fool_argc() {\nentry:\n  %v = load i32, ptr @fool.argc\n  ret i32 %v\n}\n\n";
            out += "define ptr @__fool_argv() {\nentry:\n  %v = load ptr, ptr @fool.argv\n  ret ptr %v\n}\n\n";
            if (has_environ) {
                out += "define ptr @__fool_environ() {\nentry:\n  %set = icmp ne ptr @environ, null\n  br i1 %set, label %load, label %none\n"
                       "load:\n  %v = load ptr, ptr @environ\n  ret ptr %v\nnone:\n  ret ptr null\n}\n\n";
            } else {
                out += "define ptr @__fool_environ() {\nentry:\n  ret ptr null\n}\n\n";
            }
        }
        return out;
    }

    /// A wasm target, whose `main` takes no arguments (WASI hands them out through `args_get`); an empty triple is the host's.
    [[nodiscard]] bool target_is_wasm() const { return m_options.m_target_triple.starts_with("wasm"); }

    /// A Windows target: the driver's target system, else the triple; with neither, the host.
    [[nodiscard]] bool target_is_windows() const {
        if (!m_options.m_target_os.empty()) return m_options.m_target_os == "windows";
        const std::string& triple = m_options.m_target_triple;
        if (triple.empty()) {
#if defined(_WIN32)
            return true;
#else
            return false;
#endif
        }
        return triple.find("windows") != std::string::npos || triple.find("mingw") != std::string::npos;
    }
};

}  // namespace

EmitResult emit(const mir::Module& module, const EmitOptions& options) {
    return Emitter(module, options).run();
}

}  // namespace fool::llvm
