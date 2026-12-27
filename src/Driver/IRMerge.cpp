/**
 * @file IRMerge.cpp
 * @brief Merging the textual LLVM IR of several modules into one module (see IRMerge.ixx). Starting clang costs far more than
 *        compiling a small module at -O0, and clang starts one cc1 per input file: one merged file per chunk is one cc1.
 */

module;

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

module fool.driver.irmerge;

namespace fool::driver {
namespace {

using Renames = std::unordered_map<std::string_view, std::string>;   // a symbol's bare name -> its new bare name

bool is_name_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '$' || c == '.' || c == '_' || c == '-';
}

/// The index just past the string literal that starts at `at` (a `"`): LLVM escapes are `\XX`, so the next `"` closes it.
size_t skip_string(std::string_view line, size_t at) {
    const size_t close = line.find('"', at + 1);
    return close == std::string_view::npos ? line.size() : close + 1;
}

/// Calls `visit(begin, end)` with the name of each `@symbol` of `line` (its quotes included), outside string literals and
/// comments, while `visit` returns true.
template <typename Visit>
void for_each_symbol(std::string_view line, Visit&& visit) {
    for (size_t i = 0; i < line.size();) {
        const char c = line[i];
        if (c == ';') return;
        if (c == '"') {
            i = skip_string(line, i);
            continue;
        }
        if (c != '@') {
            ++i;
            continue;
        }
        const size_t begin = i + 1;
        size_t end = begin;
        if (end < line.size() && line[end] == '"') end = skip_string(line, end);
        else while (end < line.size() && is_name_char(line[end])) ++end;
        if (!visit(begin, end)) return;
        i = end;
    }
}

/// A symbol's name without its quotes.
std::string_view bare(std::string_view name) {
    if (name.size() >= 2 && name.front() == '"' && name.back() == '"') return name.substr(1, name.size() - 2);
    return name;
}

/// Where the name of the first `@symbol` of a line is, or {0, 0}.
std::pair<size_t, size_t> first_symbol(std::string_view line) {
    std::pair<size_t, size_t> found{0, 0};
    for_each_symbol(line, [&](size_t begin, size_t end) {
        found = {begin, end};
        return false;
    });
    return found;
}

/// `line` with every metadata number `!N` (outside string literals) raised by `offset`, so the nodes of each module keep apart.
void append_shifted(std::string& out, std::string_view line, size_t offset) {
    size_t copied = 0;
    for (size_t i = 0; i < line.size(); ++i) {
        if (line[i] == '"') {
            i = skip_string(line, i) - 1;
            continue;
        }
        if (line[i] != '!' || i + 1 >= line.size() || line[i + 1] < '0' || line[i + 1] > '9') continue;
        size_t end = i + 1;
        size_t number = 0;
        while (end < line.size() && line[end] >= '0' && line[end] <= '9') number = number * 10 + static_cast<size_t>(line[end++] - '0');
        out.append(line.substr(copied, i + 1 - copied));
        out += std::to_string(number + offset);
        copied = end;
        i = end - 1;
    }
    out.append(line.substr(copied));
}

/// `line` with the symbols of `renames` renamed (always quoted) and its metadata numbers raised by `md_offset`, and a newline.
void append_renamed(std::string& out, std::string_view line, const Renames& renames, size_t md_offset = 0) {
    if (md_offset != 0 && line.find('!') != std::string_view::npos) {
        std::string renamed;
        append_renamed(renamed, line, renames);
        renamed.pop_back();
        append_shifted(out, renamed, md_offset);
        out += '\n';
        return;
    }
    if (!renames.empty() && line.find('@') != std::string_view::npos) {
        size_t copied = 0;
        for_each_symbol(line, [&](size_t begin, size_t end) {
            const auto it = renames.find(bare(line.substr(begin, end - begin)));
            if (it != renames.end()) {
                out.append(line.substr(copied, begin - copied));
                out += '"';
                out += it->second;
                out += '"';
                copied = end;
            }
            return true;
        });
        line.remove_prefix(copied);
    }
    out.append(line);
    out += '\n';
}

enum class Kind { Type, Comdat, Global, External, Ctors, Declare, Define };

/// A top-level item of a module: its lines `first`..`last` (a function's body included).
struct Entry {
    Kind m_kind = Kind::Type;
    std::string_view m_name;   // a symbol's bare name, or a type's `%name`
    bool m_local = false;      // private or internal
    bool m_odr = false;        // linkonce_odr or weak_odr: equal in every module that has it
    size_t m_first = 0;
    size_t m_last = 0;
};

struct Parsed {
    std::vector<std::string_view> m_lines;
    std::vector<Entry> m_entries;
    std::string_view m_triple;
    // debug info: the `!N = ...` lines, how many numbers they use, the compile units (`!0, !7`) and the module flags line
    std::vector<std::string_view> m_metadata;
    size_t m_md_count = 0;
    std::string_view m_units;
    std::string_view m_flags;
};

bool is_local(std::string_view linkage) { return linkage.starts_with("private ") || linkage.starts_with("internal "); }

/// The module's top-level items, or nothing for a line this merge does not know (attribute groups, metadata, ...).
std::optional<Parsed> parse(std::string_view text) {
    Parsed out;
    for (size_t at = 0; at < text.size();) {
        size_t end = text.find('\n', at);
        if (end == std::string_view::npos) end = text.size();
        std::string_view line = text.substr(at, end - at);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        out.m_lines.push_back(line);
        at = end + 1;
    }
    const std::vector<std::string_view>& lines = out.m_lines;
    for (size_t i = 0; i < lines.size(); ++i) {
        const std::string_view line = lines[i];
        if (line.empty() || line.front() == ';' || line.starts_with("source_filename") || line.starts_with("target datalayout")) continue;
        if (line.starts_with("target triple")) {
            out.m_triple = line;
            continue;
        }
        if (line.front() == '!') {
            if (line.starts_with("!llvm.dbg.cu = !{") && line.ends_with("}")) {
                out.m_units = line.substr(17, line.size() - 18);
            } else if (line.starts_with("!llvm.module.flags = ")) {
                out.m_flags = line;
            } else {
                size_t number = 0;
                const auto [end, error] = std::from_chars(line.data() + 1, line.data() + line.size(), number);
                if (error != std::errc{} || !std::string_view(end, line.data() + line.size()).starts_with(" = ")) return std::nullopt;
                out.m_metadata.push_back(line);
                out.m_md_count = std::max(out.m_md_count, number + 1);
            }
            continue;
        }
        Entry entry;
        entry.m_first = entry.m_last = i;
        if (line.front() == '%') {
            const size_t eq = line.find(" = type ");
            if (eq == std::string_view::npos) return std::nullopt;
            entry.m_kind = Kind::Type;
            entry.m_name = line.substr(0, eq);
        } else if (line.front() == '$') {
            entry.m_kind = Kind::Comdat;
        } else {
            const auto [begin, end] = first_symbol(line);
            if (begin == end) return std::nullopt;
            entry.m_name = bare(line.substr(begin, end - begin));
            if (line.front() == '@') {
                std::string_view rest = line.substr(end);
                if (!rest.starts_with(" = ")) return std::nullopt;
                rest.remove_prefix(3);
                if (rest.starts_with("appending ")) {
                    if (entry.m_name != "llvm.global_ctors") return std::nullopt;
                    entry.m_kind = Kind::Ctors;
                } else if (rest.starts_with("external ")) {
                    entry.m_kind = Kind::External;
                } else {
                    entry.m_kind = Kind::Global;
                    entry.m_local = is_local(rest);
                }
            } else if (line.starts_with("declare ")) {
                entry.m_kind = Kind::Declare;
            } else if (line.starts_with("define ")) {
                const std::string_view linkage = line.substr(7);
                entry.m_kind = Kind::Define;
                entry.m_local = is_local(linkage);
                entry.m_odr = linkage.starts_with("linkonce_odr ") || linkage.starts_with("weak_odr ");
                while (entry.m_last < lines.size() && lines[entry.m_last] != "}") ++entry.m_last;
                if (entry.m_last == lines.size()) return std::nullopt;
                i = entry.m_last;
            } else {
                return std::nullopt;
            }
        }
        out.m_entries.push_back(entry);
    }
    return out;
}

} // namespace

std::optional<std::string> merge_ir(const std::vector<std::string_view>& modules) {
    std::vector<Parsed> parsed;
    parsed.reserve(modules.size());
    size_t total = 0;
    for (const std::string_view text : modules) {
        std::optional<Parsed> module = parse(text);
        if (!module) return std::nullopt;
        parsed.push_back(std::move(*module));
        total += text.size();
    }

    // How many modules name each symbol at the top level: a private or internal symbol that another module names too (a
    // string constant, a lambda, a `.fv` thunk, a private copy of an instance) gets a name of its own module.
    std::unordered_map<std::string_view, unsigned> users;
    for (const Parsed& module : parsed) {
        std::unordered_set<std::string_view> seen;
        for (const Entry& entry : module.m_entries) {
            if (entry.m_kind != Kind::Type && entry.m_kind != Kind::Comdat && seen.insert(entry.m_name).second) ++users[entry.m_name];
        }
    }
    std::vector<Renames> renames(parsed.size());
    for (size_t k = 0; k < parsed.size(); ++k) {
        for (const Entry& entry : parsed[k].m_entries) {
            if (entry.m_local && users[entry.m_name] > 1) renames[k].emplace(entry.m_name, std::string(entry.m_name) + "#m" + std::to_string(k));
        }
    }
    const auto final_name = [&](size_t k, std::string_view name) -> std::string_view {
        const auto it = renames[k].find(name);
        return it == renames[k].end() ? name : std::string_view(it->second);
    };

    // each module's metadata numbers start after the previous modules' ones
    std::vector<size_t> md_offset(parsed.size(), 0);
    for (size_t k = 1; k < parsed.size(); ++k) md_offset[k] = md_offset[k - 1] + parsed[k - 1].m_md_count;

    std::string_view triple;
    std::vector<std::string_view> types;   // the line of each type, in first-seen order
    std::unordered_map<std::string_view, size_t> type_at;
    std::unordered_set<std::string_view> comdats;
    std::unordered_set<std::string_view> defined;   // functions and global variables
    std::string comdat_text, globals, functions, ctors;
    size_t ctor_count = 0;
    std::vector<std::pair<size_t, const Entry*>> externals, declares;   // (module, entry), kept unless defined
    std::unordered_set<std::string_view> externals_seen, declares_seen;
    functions.reserve(total);

    for (size_t k = 0; k < parsed.size(); ++k) {
        const Parsed& module = parsed[k];
        if (triple.empty()) triple = module.m_triple;
        for (const Entry& entry : module.m_entries) {
            const std::string_view line = module.m_lines[entry.m_first];
            switch (entry.m_kind) {
                case Kind::Type: {
                    const auto [at, inserted] = type_at.emplace(entry.m_name, types.size());
                    if (inserted) types.push_back(line);
                    else if (types[at->second].ends_with(" = type opaque")) types[at->second] = line;   // the body wins
                    break;
                }
                case Kind::Comdat:
                    if (comdats.insert(line).second) append_renamed(comdat_text, line, {});
                    break;
                case Kind::Global:
                case Kind::Define: {
                    if (!defined.insert(final_name(k, entry.m_name)).second) {
                        if (entry.m_odr) break;   // an instance: the first copy stays
                        return std::nullopt;      // two definitions: compiled apart, the linker reports them
                    }
                    std::string& out = entry.m_kind == Kind::Global ? globals : functions;
                    for (size_t i = entry.m_first; i <= entry.m_last; ++i) append_renamed(out, module.m_lines[i], renames[k], md_offset[k]);
                    if (entry.m_kind == Kind::Define) functions += '\n';
                    break;
                }
                case Kind::External:
                    if (externals_seen.insert(entry.m_name).second) externals.emplace_back(k, &entry);
                    break;
                case Kind::Declare:
                    if (declares_seen.insert(entry.m_name).second) declares.emplace_back(k, &entry);
                    break;
                case Kind::Ctors: {
                    // `@llvm.global_ctors = appending global [N x { i32, ptr, ptr }] [<entries>]`: the entries of every module, in one array
                    std::string renamed;
                    append_renamed(renamed, line, renames[k]);
                    const size_t count_at = renamed.find('[');
                    const size_t list_at = renamed.find("] [");
                    const size_t list_end = renamed.rfind(']');
                    size_t count = 0;
                    if (count_at == std::string::npos || list_at == std::string::npos || list_end <= list_at + 3 ||
                        std::from_chars(renamed.data() + count_at + 1, renamed.data() + list_at, count).ec != std::errc{}) {
                        return std::nullopt;
                    }
                    if (ctor_count != 0) ctors += ", ";
                    ctors.append(renamed, list_at + 3, list_end - list_at - 3);
                    ctor_count += count;
                    break;
                }
            }
        }
    }

    std::string out;
    out.reserve(total);
    out += "source_filename = \"fool.merged\"\n";
    if (!triple.empty()) out.append(triple).append("\n");
    out += '\n';
    for (const std::string_view line : types) out.append(line).append("\n");
    out += comdat_text;
    out += globals;
    for (const auto& [k, entry] : externals) {
        if (!defined.contains(entry->m_name)) append_renamed(out, parsed[k].m_lines[entry->m_first], {});
    }
    if (ctor_count != 0) {
        out += "@llvm.global_ctors = appending global [" + std::to_string(ctor_count) + " x { i32, ptr, ptr }] [" + ctors + "]\n";
    }
    for (const auto& [k, entry] : declares) {
        if (!defined.contains(entry->m_name)) append_renamed(out, parsed[k].m_lines[entry->m_first], {});
    }
    out += '\n';
    out += functions;
    // debug info: every module's compile unit, the first module's flags (all modules write the same), every node
    std::string units;
    std::string_view flags;
    size_t flags_module = 0;
    for (size_t k = 0; k < parsed.size(); ++k) {
        if (parsed[k].m_units.empty()) continue;
        if (!units.empty()) units += ", ";
        append_shifted(units, parsed[k].m_units, md_offset[k]);
        if (flags.empty()) {
            flags = parsed[k].m_flags;
            flags_module = k;
        }
    }
    if (!units.empty()) {
        out += "\n!llvm.dbg.cu = !{" + units + "}\n";
        if (!flags.empty()) append_renamed(out, flags, {}, md_offset[flags_module]);
        for (size_t k = 0; k < parsed.size(); ++k) {
            for (const std::string_view line : parsed[k].m_metadata) append_renamed(out, line, {}, md_offset[k]);
        }
    }
    return out;
}

} // namespace fool::driver
