//
// Split out of main.cpp.
//

/**
 * @file Build.cpp
 * @brief Build steps, the reachability check from `main`, running clang (per module in parallel, or once for a release build),
 *        the object cache and the link.
 */

module;

#include <algorithm>
#include <functional>
#include <atomic>
#include <bit>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <system_error>
#include <thread>
#include <vector>

module fool.driver.build;

import fool.common;
import fool.diagnostics;
import fool.sema;
import fool.modgraph;
import fool.llvm;
import fool.bmi;
import fool.manifest;
import fool.driver.irmerge;
import fool.resolve;
import fool.buildscript;
import fool.platform;
import fool.driver.options;
import fool.driver.check;

namespace fool::driver {

namespace {

namespace fs = std::filesystem;

/// The clang that links a build: `--clang`, else `$FOOL_CLANG`, else `clang` on the PATH.
std::string resolve_clang(const Options& options) {
    std::string clang = !options.m_clang.empty() ? options.m_clang : std::string();
    if (clang.empty()) {
        // std::getenv is flagged as unsafe by the MSVC runtime (-Wdeprecated-declarations); _dupenv_s is its replacement.
#ifdef _MSC_VER
        char* env = nullptr;
        size_t env_size = 0;
        if (_dupenv_s(&env, &env_size, "FOOL_CLANG") == 0 && env != nullptr && *env != '\0') clang = env;
        std::free(env);
#else
        if (const char* env = std::getenv("FOOL_CLANG"); env != nullptr && *env != '\0') clang = env;
#endif
        if (clang.empty()) clang = "clang";
    }
    return clang;
}

/// Runs a command (the first argument is the program) and returns its exit status, or nullopt with `error` set when it could not be
/// started or an argument cannot be passed.
std::optional<int> run_command(const std::vector<std::string>& arguments, std::string& error, const fs::path& cwd = {}) {
    // Started directly, without a shell (cmd.exe would expand `%VAR%` in a path and cannot quote one that ends in '\').
    // CLANG_SPAWN_CC1=0: the clang driver compiles in its own process instead of starting a second one per input file
    // (some builds of clang, such as the Windows one, start one by default).
    const fool::platform::ProcessResult run = fool::platform::run_process(arguments, cwd, {{"CLANG_SPAWN_CC1", "0"}}, {}, {});
    if (!run.m_started) {
        error = run.m_error;
        return std::nullopt;
    }
    return run.m_status;
}

/// Whether the lld that `-fuse-ld=lld` picks for the target's object format (lld-link for COFF, ld.lld for ELF, ld64.lld for
/// Mach-O) is there. lld is the default linker and the one ThinLTO needs. Beside `clang` is checked first, without starting a
/// process; otherwise clang is asked (`--print-prog-name`) where it would find it, which is where `-fuse-ld=lld` looks (a clang
/// wrapper for another system, such as WSL's, must not be handed this system's lld from the PATH).
/// `answer`: a file to take clang's answer in (removed after).
bool has_lld(const std::string& clang, const std::string& target_os, const fs::path& answer) {
    const std::string flavour = target_os == "windows" ? "lld-link" : target_os == "darwin" ? "ld64.lld" : "ld.lld";
    std::error_code ignored;
    if (const fs::path given(clang); given.has_parent_path()) {
#ifdef _WIN32
        if (fs::exists(given.parent_path() / (flavour + ".exe"), ignored)) return true;
#else
        if (fs::exists(given.parent_path() / flavour, ignored)) return true;
#endif
    }
    const fool::platform::ProcessResult run = fool::platform::run_process({clang, "--print-prog-name=" + flavour}, {}, {}, answer, {});
    std::string found;
    if (std::ifstream in(answer); in) std::getline(in, found);
    fs::remove(answer, ignored);
    while (!found.empty() && (found.back() == '\r' || found.back() == ' ')) found.pop_back();
    // clang answers with the bare name when it has no such program, and with its full path when it does
    return run.m_started && run.m_status == 0 && found != flavour && (found.find('/') != std::string::npos || found.find('\\') != std::string::npos);
}

/// The end of the parameter list that opens at `open` (one past its `)`), or npos; a quoted name (`%"m.Wrap<fn(i32)>"`) may hold parentheses.
size_t parameters_end(std::string_view line, size_t open) {
    int depth = 0;
    bool quoted = false;
    for (size_t i = open; i < line.size(); ++i) {
        const char c = line[i];
        if (c == '"') quoted = !quoted;
        else if (quoted) continue;
        else if (c == '(') ++depth;
        else if (c == ')' && --depth == 0) return i + 1;
    }
    return std::string_view::npos;
}

/// The symbol (`@"m.Vec<u8>::push"`) of an instantiation's definition line, `define linkonce_odr <ret> @<symbol>(<params>) ... {`, and the end
/// of its parameter list; an empty symbol for any other line.
struct InstanceHead {
    std::string_view m_symbol;
    size_t m_params_end{0};
};
InstanceHead instance_head(std::string_view line) {
    if (!line.starts_with("define linkonce_odr ") || line.find(" alwaysinline") != std::string_view::npos) return {};
    const size_t sign = line.find('@');
    if (sign == std::string_view::npos || sign + 1 >= line.size()) return {};
    const size_t symbol_end = line[sign + 1] == '"' ? line.find('"', sign + 2) : line.find('(', sign);
    if (symbol_end == std::string_view::npos) return {};
    const size_t open = line[sign + 1] == '"' ? symbol_end + 1 : symbol_end;
    const size_t params_end = parameters_end(line, open);
    if (params_end == std::string_view::npos) return {};
    return {line.substr(sign, open - sign), params_end};
}

/// Every module emits its own linkonce_odr copy of each instantiation it uses (`Vec<u8>::push`), and clang would optimize and compile
/// every copy. Before clang runs, the first module (in build order) that defines one keeps the definition, as weak_odr so that it is not
/// dropped and the others can link to it; the others only declare it. Left as they are: an instantiation only one module defines (it
/// can still be inlined and dropped there), a small function (a body of at most `keep_lines` lines, so every module that uses it can
/// still inline it without --lto; with --lto ThinLTO inlines across modules anyway) and an alwaysinline forwarder. The emitter writes a
/// definition as its head line, its body and a line `}`; one in a COMDAT is preceded by `$<symbol> = comdat any`.
/// A head whose body end (`\n}\n`) is not found is left as it is; a COMDAT line not right before the head stays (unused) beside the
/// declaration. The modules must all be linked into one program, as build_program does.
void share_instances(std::vector<ModuleIR>& modules) {
    constexpr std::string_view define = "define linkonce_odr ";
    constexpr size_t keep_lines = 12;
    struct InstanceState {
        size_t m_definers{0};
        bool m_seen{false};
        bool m_owned{false};   // an earlier module defines it (else: every module keeps its copy)
    };
    // Keyed by string_view into each module's original IR; rewritten IRs are swapped in only after both passes finish.
    std::unordered_map<std::string_view, InstanceState> states;
    const std::string line_start = "\n" + std::string(define);
    for (const ModuleIR& module : modules) {
        const std::string& ir = module.m_result.m_ir;
        for (size_t at = ir.starts_with(define) ? 0 : ir.find(line_start); at != std::string::npos; at = ir.find(line_start, at + 1)) {
            const size_t start = ir[at] == '\n' ? at + 1 : at;
            const std::string_view line(ir.data() + start, std::min(ir.find('\n', start), ir.size()) - start);
            if (const InstanceHead head = instance_head(line); !head.m_symbol.empty()) {
                ++states[head.m_symbol].m_definers;
            }
        }
    }
    constexpr std::string_view comdat_prefix = "$";
    constexpr std::string_view comdat_suffix = " = comdat any\n";
    auto ends_with_comdat = [&](std::string_view out, std::string_view symbol) {
        const std::string_view bare = symbol.substr(1);
        const size_t needed = comdat_prefix.size() + bare.size() + comdat_suffix.size();
        if (out.size() < needed) return false;
        const std::string_view tail = out.substr(out.size() - needed);
        return tail.starts_with(comdat_prefix) && tail.ends_with(comdat_suffix) &&
               tail.substr(comdat_prefix.size(), bare.size()) == bare;
    };
    std::vector<std::pair<size_t, std::string>> rewritten;
    for (size_t i = 0; i < modules.size(); ++i) {
        const std::string& ir = modules[i].m_result.m_ir;
        if (ir.find(define) == std::string::npos) continue;
        std::string out;
        out.reserve(ir.size());
        for (size_t at = 0; at < ir.size();) {
            const size_t line_end = std::min(ir.find('\n', at), ir.size());
            const std::string_view line(ir.data() + at, line_end - at);
            const InstanceHead head = instance_head(line);
            const size_t body_end = head.m_symbol.empty() ? std::string::npos : ir.find("\n}\n", line_end);
            const auto found = head.m_symbol.empty() ? states.end() : states.find(head.m_symbol);
            if (body_end == std::string::npos || found == states.end() || found->second.m_definers < 2) {
                out.append(line);
                out += '\n';
                at = line_end + 1;
                continue;
            }
            const auto lines = static_cast<size_t>(std::count(ir.begin() + static_cast<std::ptrdiff_t>(line_end), ir.begin() + static_cast<std::ptrdiff_t>(body_end), '\n'));
            const size_t next = body_end + 3;   // past the closing `}` line
            InstanceState& state = found->second;
            if (!state.m_seen || !state.m_owned) {
                // The first module to define it owns it (or, when small, every module keeps its copy).
                const bool keep = state.m_seen || lines <= keep_lines;
                if (!state.m_seen) {
                    state.m_seen = true;
                    state.m_owned = !keep;
                }
                if (!keep) out += "define weak_odr ";
                out.append(ir, at + (keep ? 0 : define.size()), next - at - (keep ? 0 : define.size()));
            } else {
                // Owned by an earlier module: a declaration, without the COMDAT line before it.
                if (ends_with_comdat(out, head.m_symbol)) {
                    out.resize(out.size() - (comdat_prefix.size() + head.m_symbol.size() - 1 + comdat_suffix.size()));
                }
                out += "declare ";
                out.append(line.substr(define.size(), head.m_params_end - define.size()));
                out += '\n';
            }
            at = next;
        }
        rewritten.emplace_back(i, std::move(out));
    }
    for (auto& [i, text] : rewritten) modules[i].m_result.m_ir = std::move(text);
}

/// Moves every module's `@llvm.global_ctors` entry into one array, in the last module that has one, declaring the other modules'
/// initializers there. Priorities order initializers across object files on ELF, but Mach-O only honours them within one object
/// and otherwise follows the link order, which says nothing about imports once modules are spread over chunks.
void gather_initializers(std::vector<ModuleIR>& modules) {
    // `@llvm.global_ctors = appending global [N x { i32, ptr, ptr }] [<entries>]`, N read from the text. Codegen writes one entry,
    // for the module's `__init_globals`, which is the function declared in the host; another function in an entry would need its
    // own declaration there.
    constexpr std::string_view head = "\n@llvm.global_ctors = appending global [";
    size_t host = modules.size();
    size_t count = 0;
    std::string entries;
    std::string declares;
    std::string host_declare;   // of the previous host: needed once a later module takes its place
    for (size_t i = 0; i < modules.size(); ++i) {
        std::string& ir = modules[i].m_result.m_ir;
        const size_t at = ir.rfind(head);
        if (at == std::string::npos) continue;
        const size_t line_end = std::min(ir.find('\n', at + 1), ir.size());
        const size_t count_at = at + head.size();
        const size_t list_at = ir.find("] [", count_at);
        const size_t list_end = ir.rfind(']', line_end);
        size_t entry_count = 0;
        if (list_at >= line_end || list_end <= list_at + 3 ||
            std::from_chars(ir.data() + count_at, ir.data() + list_at, entry_count).ec != std::errc{} || entry_count == 0) {
            continue;   // not an array this function knows: left where it is
        }
        if (count != 0) entries += ", ";
        entries.append(ir, list_at + 3, list_end - list_at - 3);
        ir.erase(at, line_end - at);
        declares += host_declare;
        host_declare = "declare void @\"" + modules[i].m_result.m_init_symbol + "\"()\n";
        host = i;
        count += entry_count;
    }
    if (host == modules.size()) return;
    modules[host].m_result.m_ir += "\n" + declares + "@llvm.global_ctors = appending global [" + std::to_string(count) +
                                   " x { i32, ptr, ptr }] [" + entries + "]\n";
}

/// The symbol named at `text[at]` (just after an `@`): `"quoted"` (escapes kept) or an identifier; empty when there is none.
std::string_view ir_symbol_at(std::string_view text, size_t at) {
    if (at >= text.size()) return {};
    if (text[at] == '"') {
        size_t end = at + 1;
        while (end < text.size() && text[end] != '"') end += text[end] == '\\' ? 2 : 1;
        return end < text.size() ? text.substr(at + 1, end - at - 1) : std::string_view{};
    }
    size_t end = at;
    while (end < text.size() && (std::isalnum(static_cast<unsigned char>(text[end])) != 0 || text[end] == '_' || text[end] == '.' ||
                                 text[end] == '$' || text[end] == '-')) {
        ++end;
    }
    return text.substr(at, end - at);
}

/// Calls `visit` with every symbol `@name` named in `text`.
template <typename Visit>
void for_each_ir_symbol(std::string_view text, Visit&& visit) {
    for (size_t at = text.find('@'); at != std::string_view::npos; at = text.find('@', at + 1)) {
        if (const std::string_view name = ir_symbol_at(text, at + 1); !name.empty()) visit(name);
    }
}

/// Leaves out the functions nothing can reach, and the modules left with nothing to compile: a program importing `@std:core`
/// uses a small part of it, and clang time grows with the IR it is given (`into_string` reaches 37 of 453 functions).
/// Reachable is what `main` and every other C-named definition (what code outside Fool may call), the globals (their initial
/// values, `@llvm.global_ctors`) and reachable functions name, by any use: a call, a function value, a thunk, a frame builder.
/// A use missed here would show as an undefined symbol at link time, never as a wrong program.
void prune_unreachable(std::vector<ModuleIR>& modules) {
    struct Definition {
        size_t m_module;
        size_t m_begin;   // the `define` line
        size_t m_end;     // after the closing `}` line
    };
    std::unordered_map<std::string_view, std::vector<Definition>> definitions;
    std::vector<std::string_view> pending;
    std::unordered_set<std::string_view> reached;
    auto reach = [&](std::string_view name) {
        if (reached.insert(name).second) pending.push_back(name);
    };
    for (size_t m = 0; m < modules.size(); ++m) {
        const std::string_view ir = modules[m].m_result.m_ir;
        for (size_t line = 0; line < ir.size();) {
            size_t end = ir.find('\n', line);
            end = end == std::string_view::npos ? ir.size() : end + 1;
            const std::string_view text = ir.substr(line, end - line);
            if (text.starts_with("define ")) {
                size_t block_end = ir.find("\n}\n", line);
                block_end = block_end == std::string_view::npos ? ir.size() : block_end + 3;
                const size_t at = text.find('@');
                const std::string_view name = at == std::string_view::npos ? std::string_view{} : ir_symbol_at(text, at + 1);
                if (name.empty()) return;   // a definition this pass cannot read: compile everything
                definitions[name].push_back({m, line, block_end});
                if (name.find('.') == std::string_view::npos) reach(name);   // `main`, `__fool_argc`, C exports: called from outside
                line = block_end;
                continue;
            }
            if (text.starts_with("@")) for_each_ir_symbol(text.substr(1), reach);   // a global: what its value names is used
            line = end;
        }
    }
    while (!pending.empty()) {
        const std::string_view name = pending.back();
        pending.pop_back();
        const auto found = definitions.find(name);
        if (found == definitions.end()) continue;
        for (const Definition& definition : found->second) {
            const std::string_view ir = modules[definition.m_module].m_result.m_ir;
            for_each_ir_symbol(ir.substr(definition.m_begin, definition.m_end - definition.m_begin), reach);
        }
    }
    // Each module's unreached definitions, cut out back to front (the views above point into the texts until then).
    std::vector<std::vector<std::pair<size_t, size_t>>> cuts(modules.size());
    for (const auto& [name, list] : definitions) {
        if (reached.contains(name)) continue;
        for (const Definition& definition : list) cuts[definition.m_module].emplace_back(definition.m_begin, definition.m_end);
    }
    for (size_t m = 0; m < modules.size(); ++m) {
        if (cuts[m].empty()) continue;
        std::ranges::sort(cuts[m]);
        const std::string& ir = modules[m].m_result.m_ir;
        std::string kept;
        kept.reserve(ir.size());
        size_t from = 0;
        for (const auto& [begin, end] : cuts[m]) {
            kept.append(ir, from, begin - from);
            from = end;
        }
        kept.append(ir, from, std::string::npos);
        modules[m].m_result.m_ir = std::move(kept);
    }
    // A module left without definitions and without a global another module may name (only private or internal ones, or none)
    // has nothing to compile.
    std::erase_if(modules, [](const ModuleIR& module) {
        const std::string_view ir = module.m_result.m_ir;
        for (size_t line = 0; line < ir.size();) {
            size_t end = ir.find('\n', line);
            end = end == std::string_view::npos ? ir.size() : end + 1;
            const std::string_view text = ir.substr(line, end - line);
            if (text.starts_with("define ")) return false;
            if (text.starts_with("@")) {
                const size_t equals = text.find(" = ");
                const std::string_view value = equals == std::string_view::npos ? std::string_view{} : text.substr(equals + 3);
                if (!value.starts_with("private ") && !value.starts_with("internal ") && !value.starts_with("external ")) return false;
            }
            line = end;
        }
        return true;
    });
}

/// 64-bit FNV-1a, for the names of cached objects.
std::uint64_t fnv1a(std::string_view text, std::uint64_t hash = 14695981039346656037ull) {
    for (const char c : text) hash = (hash ^ static_cast<unsigned char>(c)) * 1099511628211ull;
    return hash;
}

/// Keeps a cache folder of objects under `limit` bytes: once it is over, the least recently used objects go (a hit renews an
/// object's time) until it is at three quarters of the limit.
void trim_object_cache(const fs::path& directory, std::uintmax_t limit) {
    std::error_code ec;
    struct Entry {
        fs::file_time_type m_time;
        std::uintmax_t m_size;
        fs::path m_path;
    };
    std::vector<Entry> entries;
    std::uintmax_t total = 0;
    for (fs::directory_iterator it(directory, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        const std::uintmax_t size = it->file_size(ec);
        const fs::file_time_type time = it->last_write_time(ec);
        if (ec) continue;
        total += size;
        entries.push_back({time, size, it->path()});
    }
    if (total <= limit) return;
    std::ranges::sort(entries, {}, &Entry::m_time);
    for (const Entry& entry : entries) {
        if (total <= limit / 4 * 3) break;
        if (fs::remove(entry.m_path, ec)) total -= entry.m_size;
    }
}

/// The modules' IR becomes object files with `clang <flags> -c`. The modules go into chunks, and each chunk's modules are merged
/// into one module (merge_ir), so a chunk is one clang run with one cc1: starting clang costs far more than compiling a small
/// module at -O0. The chunks run at the same time, largest first; the objects are linked afterwards.
/// Without the disk cache there is one chunk per job, balanced by the size of the IR (largest first, each into the lightest).
/// With it (`--cache`), an object is kept under the hash of the chunk's IR and the flags, in a folder of its mode (obj/debug,
/// obj/release, obj/lto), so a chunk must not move when other modules change: a module's chunk is picked by the hash of its
/// name, out of a count that depends only on the number of modules (about 8 modules a chunk, not on their sizes or the job
/// count), and a module of more than 256 KiB of IR is a chunk of its own. Fewer, larger chunks won when measured: a clang
/// process costs more than compiling 8 modules at -O0, and at -O3 an edit still compiles only one chunk again. An edit then compiles again only the chunks of the modules whose IR changed.
/// Returns the objects, or an empty list after reporting the failure.
std::vector<fs::path> compile_modules(const Options& options, const std::string& clang, const std::vector<std::string>& flags,
                                      std::string_view mode, const std::vector<ModuleIR>& modules, const std::vector<fs::path>& ll_paths,
                                      std::vector<fs::path>& temporary, fool::DiagnosticEngine& diag) {
    std::string flag_text;
    for (const std::string& flag : flags) flag_text += flag + " ";
    const std::uint64_t seed = fnv1a(flag_text, fnv1a(clang));
    fs::path object_dir;
    if (options.m_cache->uses_disk()) {
        object_dir = options.m_cache->directory() / "obj" / mode;
        std::error_code ignored;
        fs::create_directories(object_dir, ignored);
        if (ignored) object_dir.clear();
    }
    const unsigned jobs = options.m_jobs != 0 ? options.m_jobs : std::max(1u, std::thread::hardware_concurrency());
    std::vector<size_t> order;
    for (size_t i = 0; i < modules.size(); ++i) order.push_back(i);
    std::vector<std::vector<size_t>> chunks;
    std::vector<size_t> load;
    if (object_dir.empty()) {
        std::ranges::stable_sort(order, std::ranges::greater{}, [&](size_t i) { return modules[i].m_result.m_ir.size(); });
        // As many chunks as the IR fills, at most one per job: a clang run costs more to start than a small chunk takes to
        // compile, so a program of 70 KB of IR builds fastest as one run (1.3 s against 2.3 s as 12 on 12 cores, measured).
        // About 256 KiB a run at -O0 and 192 KiB at -O3, where each byte costs more.
        size_t total = 0;
        for (const ModuleIR& module : modules) total += module.m_result.m_ir.size();
        const size_t per_chunk = options.m_release ? 192 * 1024 : 256 * 1024;
        const size_t wanted = std::max<size_t>(1, (total + per_chunk - 1) / per_chunk);
        chunks.resize(std::min<size_t>({jobs, modules.size(), wanted}));
        load.assign(chunks.size(), 0);
        for (const size_t i : order) {
            const size_t lightest = static_cast<size_t>(std::ranges::min_element(load) - load.begin());
            chunks[lightest].push_back(i);
            load[lightest] += modules[i].m_result.m_ir.size();
        }
    } else {
        constexpr size_t large_module = 256 * 1024;
        const size_t buckets = std::bit_ceil(std::max<size_t>(1, modules.size() / 8));   // about 8 modules a chunk: measured best
        std::ranges::sort(order, {}, [&](size_t i) -> std::string_view { return modules[i].m_name; });   // a chunk's IR is in name order
        chunks.resize(buckets);
        for (const size_t i : order) {
            if (modules[i].m_result.m_ir.size() > large_module) chunks.push_back({i});
            else chunks[fnv1a(modules[i].m_name) & (buckets - 1)].push_back(i);
        }
        std::erase_if(chunks, [](const std::vector<size_t>& chunk) { return chunk.empty(); });
        for (const std::vector<size_t>& chunk : chunks) {
            size_t size = 0;
            for (const size_t i : chunk) size += modules[i].m_result.m_ir.size();
            load.push_back(size);
        }
        std::vector<size_t> by_load(chunks.size());   // the largest chunks start first, so none is left running alone at the end
        for (size_t c = 0; c < chunks.size(); ++c) by_load[c] = c;
        std::ranges::stable_sort(by_load, std::ranges::greater{}, [&](size_t c) { return load[c]; });
        std::vector<std::vector<size_t>> sorted;
        for (const size_t c : by_load) sorted.push_back(std::move(chunks[c]));
        chunks = std::move(sorted);
    }
    std::vector<std::vector<fs::path>> chunk_objects(chunks.size()), chunk_temporary(chunks.size());
    std::atomic<bool> compiled{false};   // an object went into the cache: it may need trimming
    // One clang run over `ir` (written to `ll` first when `write_ll`): its object goes into the cache, or stays beside `ll`.
    auto compile = [&](size_t c, std::string_view ir, const fs::path& ll, bool write_ll, std::string& error) {
        std::error_code ignored;
        const fs::path object = fs::path(ll).concat(".o");
        fs::path kept;
        if (!object_dir.empty()) {
            kept = object_dir / std::format("{:016x}.o", fnv1a(ir, seed));
            if (fs::exists(kept, ignored)) {
                fs::last_write_time(kept, fs::file_time_type::clock::now(), ignored);   // recently used: trimming keeps it
                chunk_objects[c].push_back(kept);
                return;
            }
            compiled = true;
        }
        if (write_ll) {
            std::ofstream file(ll, std::ios::binary);
            file << ir;
            if (!file) {
                error = "cannot write '" + ll.string() + "'";
                return;
            }
        }
        std::vector<std::string> arguments{clang};
        arguments.insert(arguments.end(), flags.begin(), flags.end());
        arguments.insert(arguments.end(), {"-Wno-override-module", "-c", "-x", "ir", ll.string(), "-o", object.string()});
        const std::optional<int> status = run_command(arguments, error);
        if (write_ll && !options.m_keep_ll) fs::remove(ll, ignored);
        if (!status) return;
        if (*status != 0) {
            error = "'" + clang + "' failed (status " + std::to_string(*status) + ")";
            return;
        }
        if (kept.empty()) {
            chunk_temporary[c].push_back(object);
            chunk_objects[c].push_back(object);
            return;
        }
        fs::rename(object, kept, ignored);   // the object is whole before it gets its cache name: a killed build leaves none half written
        if (ignored && !fs::exists(kept)) {
            // the cache is on another drive (rename cannot cross volumes): copy it instead
            std::error_code copied;
            fs::copy_file(object, kept, fs::copy_options::overwrite_existing, copied);
        }
        fs::remove(object, ignored);
        if (!fs::exists(kept, ignored)) error = "cannot write '" + kept.string() + "'";
        chunk_objects[c].push_back(kept);
    };
    std::atomic<size_t> next{0};
    std::atomic<bool> failed{false};
    std::mutex report_mutex;
    std::string failure;
    auto worker = [&] {
        for (size_t c = next++; c < chunks.size() && !failed; c = next++) {
            std::string error;
            std::optional<std::string> merged;
            if (chunks[c].size() > 1) {
                std::vector<std::string_view> texts;
                for (const size_t i : chunks[c]) texts.push_back(modules[i].m_result.m_ir);
                merged = merge_ir(texts);
            }
            if (merged) {
                compile(c, *merged, fs::path(ll_paths[chunks[c].front()]).replace_extension(".merged.ll"), true, error);
            } else {
                for (const size_t i : chunks[c]) {   // IR the merge does not understand: each module on its own
                    if (error.empty()) compile(c, modules[i].m_result.m_ir, ll_paths[i], false, error);
                }
            }
            if (error.empty()) continue;
            std::lock_guard lock(report_mutex);
            failed = true;
            if (failure.empty()) failure = error;
            return;
        }
    };
    std::vector<std::thread> threads;
    for (size_t t = 1; t < std::min<size_t>(jobs, chunks.size()); ++t) threads.emplace_back(worker);
    worker();
    for (std::thread& thread : threads) thread.join();
    std::vector<fs::path> objects;
    for (size_t c = 0; c < chunks.size(); ++c) {
        temporary.insert(temporary.end(), chunk_temporary[c].begin(), chunk_temporary[c].end());
        objects.insert(objects.end(), chunk_objects[c].begin(), chunk_objects[c].end());
    }
    if (failed) {
        diag.error(fool::SourceSpan{}, "L0001", "cannot build: " + failure + "; is clang installed? use --clang <path> or FOOL_CLANG");
        return {};
    }
    if (compiled) trim_object_cache(object_dir, std::uintmax_t{512} << 20);
    return objects;
}

} // namespace

bool run_project_build_steps(const fool::ModuleGraphPass1& graph, const Options& options, const fs::path& entry, fool::DiagnosticEngine& diag,
                             fool::LinkConfig& link) {
    std::error_code ignored;
    const fs::path entry_dir = fs::absolute(entry, ignored).parent_path();
    const fs::path project_dir = graph.project_dir_of(entry_dir);
    if (project_dir.empty()) return true;   // no fool.toml: nothing to run

    // The graph's manifests and resolution: the same folders and versions the build compiles, each manifest loaded (and its
    // problems reported) once.
    auto manifest_of = [&](const fs::path& dir) -> const fool::Manifest& { return graph.manifest_for(dir); };
    const fool::Resolution& resolution = graph.resolution();

    std::vector<fool::BuildProject> order;   // dependencies first, the project last
    std::set<const fool::Manifest*> visited;
    // the dependencies in this build: not those absent (optional and off, another system), nor dev-dependencies (the program
    // does not use them)
    const auto in_build = [&](const fool::Manifest& manifest, const fool::Dependency& dependency) {
        return dependency.m_kind != fool::DependencyKind::Dev && resolution.absent(manifest.m_dir, dependency.m_name) == nullptr;
    };
    auto visit = [&](auto&& self, const fool::Manifest& manifest, const std::string& name, std::vector<const fool::Manifest*> chain,
                     bool tool) -> void {
        if (!visited.insert(&manifest).second) return;
        chain.insert(chain.begin(), &manifest);
        fool::BuildProject built;
        built.m_manifest = &manifest;
        built.m_name = name;
        built.m_root = chain.size() == 1;
        built.m_tool = tool;
        for (const fool::Dependency& dependency : manifest.m_dependencies) {
            if (!in_build(manifest, dependency)) continue;
            fs::path root;
            if (const fool::ResolvedPackage* resolved = resolution.find(dependency.m_name)) root = resolved->m_root;
            else if (resolution.failure(dependency.m_name) == nullptr) root = fool::locate_package(dependency.m_name, chain, manifest_of).m_root;
            if (root.empty()) continue;
            const bool build_tool = dependency.m_kind == fool::DependencyKind::Build;
            if (build_tool) built.m_tools[dependency.m_name] = &manifest_of(root);
            self(self, manifest_of(root), dependency.m_name, chain, tool || build_tool);
        }
        if (const fool::ResolvedPackage* resolved = resolution.find(name); resolved != nullptr && !built.m_root) built.m_features = resolved->m_features;
        if (const auto on = resolution.m_root_features.find(manifest.m_name); built.m_root && on != resolution.m_root_features.end()) built.m_features = on->second;
        if (const auto values = resolution.m_options.find(built.m_root ? manifest.m_name : name); values != resolution.m_options.end()) {
            for (const auto& [option, value] : values->second) built.m_options[option] = value.plain();
        }
        for (const fool::Dependency& dependency : manifest.m_dependencies) {
            const fool::ResolvedPackage* resolved = in_build(manifest, dependency) ? resolution.find(dependency.m_name) : nullptr;
            if (resolved == nullptr) continue;
            const fool::Manifest& dep_manifest = manifest_of(resolved->m_root);
            built.m_deps_key += dependency.m_name + "@" + (resolved->m_version.empty() ? dep_manifest.m_version : resolved->m_version) + ";";
            for (const auto& [k, v] : dep_manifest.m_info) built.m_deps_key += "i:" + k + "=" + v.plain() + ";";
            for (const std::string& f : resolved->m_features) built.m_deps_key += "f:" + f + ";";
            if (const auto opts = resolution.m_options.find(dependency.m_name); opts != resolution.m_options.end()) {
                for (const auto& [k, v] : opts->second) built.m_deps_key += "o:" + k + "=" + v.plain() + ";";
            }
        }
        order.push_back(std::move(built));
    };
    const fool::Manifest& project = manifest_of(project_dir);
    visit(visit, project, project.m_name, {}, false);
    if (diag.has_errors()) return false;

    fool::BuildEnvironment environment;
    environment.m_clang = resolve_clang(options);
    environment.m_os = options.m_target.m_os;
    environment.m_arch = options.m_target.m_arch;
    environment.m_host_os = host_target().m_os;
    environment.m_host_arch = host_target().m_arch;
    environment.m_quiet = options.m_quiet;
    environment.m_allow_all = options.m_allow_all_steps;
    environment.m_allowed = options.m_allowed_steps;
    environment.m_jobs = options.m_jobs;
    if (!options.m_profile.empty()) environment.m_profile = options.m_profile;
    return fool::run_build_steps(order, environment, diag, link);
}

bool build_program(const Options& options, const fs::path& source, const std::vector<ModuleIR>& modules, const fool::LinkConfig& link,
                   fool::DiagnosticEngine& diag) {
    std::string main_symbol;
    if (!program_problems(modules, diag, main_symbol, true)) return false;

    std::vector<ModuleIR> shared(modules);   // each instantiation defined by one module only
    share_instances(shared);
    gather_initializers(shared);   // one ordered list: see there
    prune_unreachable(shared);     // only what the program can reach goes to clang

    fs::path output = options.m_output;
    if (output.empty()) {
        output = source.stem();
#ifdef _WIN32
        output.replace_extension(".exe");
#endif
    }
    std::vector<fs::path> ll_paths;
    for (size_t i = 0; i < shared.size(); ++i) {
        ll_paths.emplace_back(output.string() + (shared.size() == 1 ? std::string() : "." + std::to_string(i)) + ".ll");
    }
    const std::string clang = resolve_clang(options);
    for (size_t i = 0; i < shared.size(); ++i) {
        std::ofstream file(ll_paths[i], std::ios::binary);
        file << shared[i].m_result.m_ir;
        if (!file) {
            diag.error(fool::SourceSpan{}, "L0003", "cannot build: cannot write '" + ll_paths[i].string() + "'");
            return false;
        }
    }
    std::vector<fs::path> temporary;   // the objects of modules not kept in the cache
    auto clean_up = [&] {
        std::error_code ignored;
        for (const fs::path& file : temporary) fs::remove(file, ignored);
        if (!options.m_keep_ll) {
            for (const fs::path& ll_path : ll_paths) fs::remove(ll_path, ignored);
        }
    };
    // Each module on its own (a clang run of one module's IR does not inline across modules either: that is what --lto adds).
    std::vector<std::string> flags{options.m_release ? "-O3" : "-O0"};   // -O3 costs about a quarter more clang time than -O1
    // lld links by default (faster than link.exe, ld and ld64), when it is there; wasm already links with wasm-ld
    const bool wasm = options.m_target.m_os == "wasi" || options.m_target.m_arch == "wasm32";
    const bool lld_found = !wasm && has_lld(clang, options.m_target.m_os, fs::path(ll_paths.front()).concat(".lld"));
    const bool system_linker = options.m_system_linker || link.m_linker == "system";   // --system-linker, or `linker = "system"` in fool.toml
    if (options.m_lto) {
        if (system_linker) {
            diag.error(fool::SourceSpan{}, "L0003", "cannot build: --lto links with lld, so it cannot be combined with the system linker (--system-linker or linker = \"system\")");
            clean_up();
            return false;
        }
        if (!lld_found && !wasm) {   // wasm links with wasm-ld, which reads bitcode too
            diag.error(fool::SourceSpan{}, "L0003", "cannot build: --lto needs the lld linker (lld-link for Windows, ld.lld for Linux, ld64.lld for macOS) beside clang or on the PATH");
            clean_up();
            return false;
        }
        flags.push_back("-flto=thin");   // the objects are LLVM bitcode, optimized together by the linker
    }
    std::optional<PhaseTimer> phase(std::in_place, "clang compile");
    const std::vector<fs::path> objects =
        compile_modules(options, clang, flags, options.m_lto ? "lto" : options.m_release ? "release" : "debug", shared, ll_paths, temporary, diag);
    if (objects.empty()) {
        clean_up();
        return false;
    }
    std::vector<std::string> arguments{clang, flags.front()};
    if (options.m_lto) arguments.push_back("-flto=thin");
    if (lld_found && !system_linker) arguments.push_back("-fuse-ld=lld");
    if (options.wants_debug_info(true)) arguments.push_back("-g");   // the linker keeps the debug info (a .pdb beside the program on Windows)
    // LLVM's own runtime routines (128-bit division and conversions: __udivti3, __floattidf, ...), which the MSVC runtime lacks; the
    // linker takes only the ones a program calls. Elsewhere clang's default runtime (libgcc, or compiler-rt on macOS) has them.
    if (options.m_target.m_os == "windows") arguments.push_back("--rtlib=compiler-rt");
    for (const fs::path& object : objects) arguments.push_back(object.string());
    if (!link.m_c_sources.empty()) {
        for (const std::string& folder : link.m_include) arguments.push_back("-I" + folder);   // the headers the C sources use
    }
    if (!link.m_c_sources.empty() || !link.m_objects.empty()) arguments.insert(arguments.end(), {"-x", "none"});   // the files below are typed by their extension
    arguments.insert(arguments.end(), link.m_c_sources.begin(), link.m_c_sources.end());
    arguments.insert(arguments.end(), link.m_objects.begin(), link.m_objects.end());
    for (const std::string& folder : link.m_search) arguments.push_back("-L" + folder);
    for (const std::string& library : link.m_libs) arguments.push_back("-l" + library);
    // what the standard library calls on each system beyond its C library: WaitOnAddress (sync) on Windows; threads elsewhere
    if (options.m_target.m_os == "windows") arguments.insert(arguments.end(), {"-lsynchronization", "-lws2_32", "-lmswsock"});   // futexes, sockets
    else if (options.m_target.m_os != "wasi" && options.m_target.m_arch != "wasm32") arguments.push_back("-pthread");
    // libm (`sin`, `pow`, `round`, ... that @std:math calls) is its own library on Linux and the BSDs; Windows' CRT and Apple's
    // libSystem hold it already. The linker keeps it only when a program calls into it.
    const std::string_view os = options.m_target.m_os;
    if (os != "windows" && os != "macos" && os != "darwin" && os != "ios" && os != "wasi" && options.m_target.m_arch != "wasm32") arguments.push_back("-lm");
    arguments.insert(arguments.end(), link.m_args.begin(), link.m_args.end());
    arguments.insert(arguments.end(), {"-o", output.string()});

    std::string run_error;
    phase.emplace("clang link");
    const std::optional<int> run = run_command(arguments, run_error);
    phase.reset();
    clean_up();
    if (!run) {
        diag.error(fool::SourceSpan{}, "L0003", "cannot build: " + run_error + "; is clang installed? use --clang <path> or FOOL_CLANG");
        return false;
    }
    const int status = *run;
    if (status != 0) {
        diag.error(fool::SourceSpan{}, "L0003", "cannot build: '" + clang + "' failed (status " + std::to_string(status) + "); is clang installed? use --clang <path> or FOOL_CLANG");
        return false;
    }
    if (!options.m_quiet) std::cout << "foolc: built '" << output.string() << "' from " << shared.size() << " module(s)\n";
    return true;
}

} // namespace fool::driver
