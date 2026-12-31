//
// Created by jmbab on 07-11-2026.
//

/**
 * @file ConstEval.cpp
 * @brief Compile-time expression evaluation shared by @if pruning, module parameters and constx.
 */

module;

#include <cmath>
#include <cstdint>
#include <cstring>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

module fool.sema;

import fool.platform;
import fool.version;

namespace fool {

/// The scalar types a constant evaluation knows: what a declared type of a `constx fn` says about the values it holds.
struct ScalarType {
    enum class Kind { None, Int, Float, Bool } m_kind{Kind::None};
    unsigned m_bits{0};
    bool m_signed{false};
    bool m_char{false};   ///< `char` / `char8`: an integer to the evaluator, but not `IsInteger`
};

namespace {
std::unordered_map<const FunctionDeclNode*, ConstHome>& const_homes() {
    static std::unordered_map<const FunctionDeclNode*, ConstHome> homes;
    return homes;
}
}

void set_const_home(const FunctionDeclNode* fn, ConstHome home) { const_homes()[fn] = home; }

ConstHome const_home(const FunctionDeclNode* fn) {
    const auto found = const_homes().find(fn);
    return found != const_homes().end() ? found->second : ConstHome{};
}

/// ConstMath.cpp: the floating-point `@intrinsic` functions, folded with foolc's own portable code.
std::optional<double> const_float_intrinsic(std::string_view name, const double* args, size_t count, std::string& problem);

/// The `@intrinsic("llvm.ctpop")` name of a declaration, else empty.
std::string_view intrinsic_of(const FunctionDeclNode* fn) {
    for (const AttributeNode& attribute : fn->m_attributes) {
        if (StringInterner::get().resolve(attribute.m_name) == "intrinsic" && !attribute.m_args.empty()) return attribute.m_args.front().m_value;
    }
    return {};
}

/// The integer `@intrinsic` functions (bit counts, swaps, rotations): exact, on the `bits` low bits of `args`.
std::optional<Wide128> const_integer_intrinsic(std::string_view name, const std::vector<Wide128>& args, unsigned bits) {
    const Wide128 mask = bits >= 128 ? ~Wide128{} : bits > 64 ? Wide128::words((uint64_t{1} << (bits - 64)) - 1, ~uint64_t{0})
                                                  : Wide128::words(0, bits == 64 ? ~uint64_t{0} : (uint64_t{1} << bits) - 1);
    const Wide128 x = args.empty() ? Wide128{} : args[0] & mask;
    const auto bit = [&](unsigned i) { return i < 64 ? ((x.m_low >> i) & 1) != 0 : ((x.m_high >> (i - 64)) & 1) != 0; };
    const auto with_bit = [](Wide128 v, unsigned i) { return i < 64 ? Wide128::words(v.m_high, v.m_low | (uint64_t{1} << i)) : Wide128::words(v.m_high | (uint64_t{1} << (i - 64)), v.m_low); };
    const auto count = [](uint64_t n) {
        unsigned c = 0;
        for (; n != 0; n &= n - 1) ++c;
        return c;
    };
    if (name == "llvm.ctpop") return Wide128::of_unsigned(count(x.m_low) + count(x.m_high));
    if (name == "llvm.ctlz" || name == "llvm.cttz") {
        unsigned n = 0;
        if (name == "llvm.ctlz") {
            while (n < bits && !bit(bits - 1 - n)) ++n;
        } else {
            while (n < bits && !bit(n)) ++n;
        }
        return Wide128::of_unsigned(n);
    }
    if (name == "llvm.bitreverse" || name == "llvm.bswap") {
        Wide128 out;
        for (unsigned i = 0; i < bits; ++i) {
            if (!bit(i)) continue;
            const unsigned to = name == "llvm.bitreverse" ? bits - 1 - i : (bits / 8 - 1 - i / 8) * 8 + i % 8;
            out = with_bit(out, to);
        }
        return out;
    }
    if ((name == "llvm.fshl" || name == "llvm.fshr") && args.size() == 2) {
        const unsigned amount = static_cast<unsigned>(args[1].m_low % bits);
        Wide128 out;
        for (unsigned i = 0; i < bits; ++i) {
            if (bit(i)) out = with_bit(out, name == "llvm.fshl" ? (i + amount) % bits : (i + bits - amount) % bits);
        }
        return out;
    }
    return std::nullopt;
}

/// One local of a running `constx fn`.
struct ConstSlot {
    ConstValue m_value;
    ScalarType m_type;        ///< Kind::None: no type written, the value is kept as it is
    bool m_const{false};
};

struct ConstFrame {
    const FunctionDeclNode* m_function{nullptr};
    std::vector<std::unordered_map<SymbolID, ConstSlot>> m_scopes;

    ConstSlot* find(SymbolID name) {
        for (auto scope = m_scopes.rbegin(); scope != m_scopes.rend(); ++scope) {
            if (const auto found = scope->find(name); found != scope->end()) return &found->second;
        }
        return nullptr;
    }
};

struct ConstRun {
    static constexpr size_t MAX_STEPS = 2'000'000;
    /// The type arguments of the generic `constx fn` being run (`T` -> `f32`): what `scalar_type_of` gives for a type parameter.
    const std::vector<std::pair<SymbolID, ScalarType>>* m_type_args{nullptr};
    static constexpr size_t MAX_DEPTH = 200;
    /// How much native stack the interpreter may use: a backstop against crashing, not the language's limit. MAX_DEPTH is the limit a program
    /// sees, and every build of foolc must reach it: an interpreted call takes about 8 KiB of native stack in a Debug build and more than
    /// 20 KiB in a sanitizer build, so the budget is an eighth of the compiler thread's stack (fool::platform::COMPILER_STACK_BYTES: 64 MiB
    /// on a 64-bit host), far more than MAX_DEPTH calls need and far less than the thread has. Running out is reported with its own message.
    static constexpr size_t MAX_STACK_BYTES = platform::COMPILER_STACK_BYTES / 8;
    size_t m_steps{0};
    uintptr_t m_stack_base{0};                          ///< address of a local in the frame that started the evaluation
    size_t m_depth{0};
    SourceSpan m_site;                                  ///< the call in the program that started this evaluation: errors are reported there
    std::vector<const FunctionDeclNode*> m_chain;       ///< the `constx fn` being run, outermost first

    /// Bytes of native stack in use since the evaluation started (the stack grows down on every supported target, but the distance works either way).
    size_t stack_used() const {
        volatile char here = 0;
        const auto now = reinterpret_cast<uintptr_t>(&here);
        return now > m_stack_base ? now - m_stack_base : m_stack_base - now;
    }
    bool stack_exhausted() const { return m_stack_base != 0 && stack_used() >= MAX_STACK_BYTES; }

    /// "a -> b -> c"; a long chain keeps its first and last calls so a runaway recursion does not bury the message.
    std::string chain_text() const {
        constexpr size_t KEEP = 4;
        std::string out;
        const auto add = [&](const FunctionDeclNode* fn) { out += (out.empty() ? "" : " -> ") + std::string(StringInterner::get().resolve(fn->m_name)); };
        for (size_t k = 0; k < m_chain.size(); ++k) {
            if (m_chain.size() > 2 * KEEP && k == KEEP) {
                out += " -> ... (" + std::to_string(m_chain.size() - 2 * KEEP) + " more)";
                k = m_chain.size() - KEEP - 1;
                continue;
            }
            add(m_chain[k]);
        }
        return out;
    }
};


std::string ConstValue::to_string() const {
    if (is_text()) return std::string(StringInterner::get().resolve(m_text));
    switch (m_kind) {
        case Kind::Int:
            if (m_wide) return wide().to_string(!m_unsigned);
            return m_unsigned ? std::to_string(static_cast<uint64_t>(m_int)) : std::to_string(m_int);
        case Kind::Float: return std::to_string(m_float);
        case Kind::Bool: return m_bool ? "true" : "false";
    }
    return "?";
}

ConstValue ConstValue::from_bits(uint64_t bits, unsigned width, bool is_signed) {
    if (width > 64) return from_wide_bits(is_signed ? Wide128::of(static_cast<int64_t>(bits)) : Wide128::of_unsigned(bits), width, is_signed);
    if (width < 64) {
        const uint64_t mask = (uint64_t{1} << width) - 1;
        bits &= mask;
        if (is_signed && (bits >> (width - 1)) != 0) bits |= ~mask;
    }
    ConstValue out = from_int(static_cast<int64_t>(bits));
    out.m_unsigned = !is_signed;
    out.m_bits = static_cast<uint8_t>(width);
    return out;
}

ConstValue ConstValue::from_wide(Wide128 value, bool is_unsigned) {
    if (!is_unsigned && value.fits(64, true, true)) return from_int(static_cast<int64_t>(value.m_low));
    if (is_unsigned && value.m_high == 0) {
        ConstValue out = from_int(static_cast<int64_t>(value.m_low));
        out.m_unsigned = (value.m_low >> 63) != 0;   // as before: only a value above INT64_MAX is marked
        return out;
    }
    ConstValue out = from_int(static_cast<int64_t>(value.m_low));
    out.m_wide = true;
    out.m_high = value.m_high;
    out.m_unsigned = is_unsigned;
    return out;
}

ConstValue ConstValue::from_wide_bits(Wide128 bits, unsigned width, bool is_signed) {
    if (width <= 64) return from_bits(bits.m_low, width, is_signed);
    ConstValue out = from_wide(bits, !is_signed);
    out.m_unsigned = !is_signed;
    out.m_bits = static_cast<uint8_t>(width);
    return out;
}

std::optional<ConstValue> ConstEvaluator::fail(const ExprNode* expr, bool report, std::string message) const {
    if (!report || expr == nullptr) return std::nullopt;
    if (m_run != nullptr && !m_run->m_chain.empty()) {
        // Inside a `constx fn`: report at the call in the program, and say where in the function and through which calls it went wrong.
        const std::string chain = m_run->chain_text();
        m_diag.error(m_run->m_site, "T0005", std::move(message) + " (constant evaluation: " + chain + ", line " + std::to_string(expr->m_span.m_start.m_line) + ")");
    } else {
        m_diag.error(expr->m_span, "T0005", std::move(message));
    }
    return std::nullopt;
}

namespace {

std::optional<std::string_view> unquote_literal(const ExprNode* expr) {
    const auto* text = fast_cast<const StringLiteralExpr*>(expr);
    if (text == nullptr || text->m_value.size() < 2 || text->m_value.front() != '"' || text->m_value.back() != '"') return std::nullopt;
    return text->m_value.substr(1, text->m_value.size() - 2);
}

template <typename Map>
std::string map_keys(const Map& map) {
    std::string out;
    for (const auto& [key, value] : map) out += (out.empty() ? "" : ", ") + key;
    return out;
}

std::string set_names(const std::set<std::string>& names) {
    std::string out;
    for (const std::string& name : names) out += (out.empty() ? "" : ", ") + name;
    return out;
}

const DepFacts* find_dep(const PackageFacts* facts, std::string_view dep_name, std::string& error) {
    if (facts == nullptr || !facts->m_known) {
        error = "package facts are unavailable (no fool.toml for this file)";
        return nullptr;
    }
    const auto it = facts->m_deps.find(std::string(dep_name));
    if (it != facts->m_deps.end()) return &it->second;
    if (facts->m_declared_deps.contains(std::string(dep_name))) {
        error = "dependency '" + std::string(dep_name) + "' is not part of this build (guard it with @has(\"" + std::string(dep_name) + "\"))";
        return nullptr;
    }
    const std::string known = set_names(facts->m_declared_deps);
    error = "'" + std::string(dep_name) + "' is not a direct dependency of this package (" +
            (known.empty() ? std::string("it declares none") : "direct dependencies: " + known) + ")";
    return nullptr;
}

bool is_package_fact_name(std::string_view name) {
    return name == "version" || name == "info" || name == "has" || name == "feature" || name == "option";
}

} // namespace

bool resolve_package_fact(std::string_view name, std::span<const ExprNode* const> args,
                          const PackageFacts* facts, const ConstTable& table,
                          ConstValue& out, std::string& error) {
    if (name == "version") {
        if (args.empty()) {
            if (facts == nullptr || !facts->m_known || facts->m_version.empty()) {
                error = "this package declares no [package] version in fool.toml";
                return false;
            }
            out = ConstValue::from_version(StringInterner::get().intern(facts->m_version));
            return true;
        }
        if (args.size() != 1) {
            error = "@version(...) takes 0 arguments (this package) or 1 dependency name: @version(\"kit\")";
            return false;
        }
        const auto dep_name = unquote_literal(args[0]);
        if (!dep_name) {
            error = "@version(...) takes a dependency name as a string: @version(\"kit\")";
            return false;
        }
        const DepFacts* dep = find_dep(facts, *dep_name, error);
        if (dep == nullptr) return false;
        if (dep->m_version.empty()) {
            error = "dependency '" + std::string(*dep_name) + "' declares no [package] version in its fool.toml";
            return false;
        }
        out = ConstValue::from_version(StringInterner::get().intern(dep->m_version));
        return true;
    }
    if (name == "has") {
        const auto dep_name = args.size() == 1 ? unquote_literal(args[0]) : std::nullopt;
        if (!dep_name) {
            error = "@has(...) takes one dependency name as a string: @has(\"kit\")";
            return false;
        }
        // A name the package does not list is a typo, not an absent dependency: it is reported as the other queries do.
        if (facts != nullptr && facts->m_known && !facts->m_declared_deps.contains(std::string(*dep_name))) {
            return find_dep(facts, *dep_name, error) != nullptr;
        }
        out = ConstValue::from_bool(facts != nullptr && facts->m_deps.contains(std::string(*dep_name)));
        return true;
    }
    if (name == "feature") {
        if (args.size() == 1) {
            const auto feat = unquote_literal(args[0]);
            if (!feat) {
                error = "@feature(...) takes a feature name as a string: @feature(\"tls\") or @feature(\"kit\", \"tls\")";
                return false;
            }
            if (facts == nullptr || !facts->m_known) {
                error = "package facts are unavailable (no fool.toml for this file)";
                return false;
            }
            const std::string key(*feat);
            if (!facts->m_declared_features.contains(key)) {
                const std::string known = set_names(facts->m_declared_features);
                error = "this package has no feature '" + key + "' (" +
                        (known.empty() ? std::string("it declares none") : "its features: " + known) + ")";
                return false;
            }
            out = ConstValue::from_bool(facts->m_features.contains(key));
            return true;
        }
        if (args.size() == 2) {
            const auto dep_name = unquote_literal(args[0]);
            const auto feat = unquote_literal(args[1]);
            if (!dep_name || !feat) {
                error = "@feature(...) takes strings: @feature(\"kit\", \"tls\")";
                return false;
            }
            const DepFacts* dep = find_dep(facts, *dep_name, error);
            if (dep == nullptr) return false;
            const std::string key(*feat);
            if (!dep->m_declared_features.contains(key)) {
                const std::string known = set_names(dep->m_declared_features);
                error = "dependency '" + std::string(*dep_name) + "' has no feature '" + key + "' (" +
                        (known.empty() ? std::string("it declares none") : "its features: " + known) + ")";
                return false;
            }
            out = ConstValue::from_bool(dep->m_features.contains(key));
            return true;
        }
        error = "@feature(...) takes 1 or 2 string arguments: @feature(\"tls\") or @feature(\"kit\", \"tls\")";
        return false;
    }
    if (name == "info") {
        if (args.size() == 1) {
            const auto key_name = unquote_literal(args[0]);
            if (!key_name) {
                error = "@info(...) takes strings: @info(\"key\") or @info(\"kit\", \"key\")";
                return false;
            }
            if (facts == nullptr || !facts->m_known) {
                error = "package facts are unavailable (no fool.toml for this file)";
                return false;
            }
            const auto it = facts->m_info.find(std::string(*key_name));
            if (it == facts->m_info.end()) {
                const std::string known = map_keys(facts->m_info);
                error = "this package has no [info] key '" + std::string(*key_name) + "' (" +
                        (known.empty() ? std::string("it declares none") : "its [info] keys: " + known) + ")";
                return false;
            }
            out = it->second;
            return true;
        }
        if (args.size() == 2) {
            const auto dep_name = unquote_literal(args[0]);
            const auto key_name = unquote_literal(args[1]);
            if (!dep_name || !key_name) {
                error = "@info(...) takes strings: @info(\"kit\", \"async_io\")";
                return false;
            }
            const DepFacts* dep = find_dep(facts, *dep_name, error);
            if (dep == nullptr) return false;
            const auto it = dep->m_info.find(std::string(*key_name));
            if (it == dep->m_info.end()) {
                const std::string known = map_keys(dep->m_info);
                error = "dependency '" + std::string(*dep_name) + "' has no [info] key '" + std::string(*key_name) + "' (" +
                        (known.empty() ? std::string("it declares none") : "its [info] keys: " + known) + ")";
                return false;
            }
            out = it->second;
            return true;
        }
        error = "@info(...) takes 1 or 2 string arguments: @info(\"key\") or @info(\"kit\", \"async_io\")";
        return false;
    }
    if (name == "option") {
        if (args.size() == 1) {
            const auto opt_name = unquote_literal(args[0]);
            if (!opt_name) {
                error = "@option(...) takes the option's name as a string: @option(\"log_level\")";
                return false;
            }
            const std::string key(*opt_name);
            if (const auto found = table.find(StringInterner::get().intern("option:" + key)); found != table.end()) {
                out = found->second;
                return true;
            }
            if (facts != nullptr && facts->m_known) {
                if (const auto it = facts->m_options.find(key); it != facts->m_options.end()) {
                    out = it->second;
                    return true;
                }
                const std::string known = map_keys(facts->m_options);
                error = "the package has no option '" + key + "' (" +
                        (known.empty() ? std::string("it declares none") : "its options: " + known) + ")";
                return false;
            }
            error = "the package has no option '" + key + "' (options are declared in its fool.toml: [options." + key + "] default = ...)";
            return false;
        }
        if (args.size() == 2) {
            const auto dep_name = unquote_literal(args[0]);
            const auto opt_name = unquote_literal(args[1]);
            if (!dep_name || !opt_name) {
                error = "@option(...) takes strings: @option(\"kit\", \"log_level\")";
                return false;
            }
            const DepFacts* dep = find_dep(facts, *dep_name, error);
            if (dep == nullptr) return false;
            const auto it = dep->m_options.find(std::string(*opt_name));
            if (it == dep->m_options.end()) {
                const std::string known = map_keys(dep->m_options);
                error = "dependency '" + std::string(*dep_name) + "' has no option '" + std::string(*opt_name) + "' (" +
                        (known.empty() ? std::string("it declares none") : "its options: " + known) + ")";
                return false;
            }
            out = it->second;
            return true;
        }
        error = "@option(...) takes 1 or 2 string arguments: @option(\"log_level\") or @option(\"kit\", \"log_level\")";
        return false;
    }
    error = "unknown package fact '" + std::string(name) + "'";
    return false;
}

// The package queries and their messages live apart from evaluate, which is on the path of every interpreted call: their locals
// would otherwise widen each of its stack frames.

/// `@version(...)`, `@info`, `@has`, `@feature`, `@option` (see resolve_package_fact). `bad_count` reports a call of `option(...)`
/// with too many arguments (their number) or a named one (SIZE_MAX), before any is read.
std::optional<ConstValue> ConstEvaluator::eval_package_fact(const ExprNode* expr, std::string_view name, std::span<const ExprNode* const> args,
                                                            bool report, size_t bad_count) const {
    if (bad_count == SIZE_MAX) return fail(expr, report, "@option(...) does not take named arguments");
    if (bad_count != 0) return fail(expr, report, "@option(...) takes 1 or 2 string arguments: @option(\"log_level\") or @option(\"kit\", \"log_level\")");
    ConstValue out;
    std::string error;
    if (!resolve_package_fact(name, args, m_facts, m_table, out, error)) return fail(expr, report, std::move(error));
    return out;
}

void ConstEvaluator::warn_bare_option(const ExprNode* expr) const {
    m_diag.warning(expr->m_span, "'option(...)' is written '@option(...)' now; the form without '@' will be removed");
}

std::optional<ConstValue> ConstEvaluator::evaluate(const ExprNode* expr, bool report) const {
    if (expr == nullptr) return std::nullopt;

    if (const auto* lit = fast_cast<const IntegerLiteralExpr*>(expr)) {
        if (lit->m_high != 0) return ConstValue::from_wide(Wide128::words(lit->m_high, static_cast<uint64_t>(lit->m_value)), true);
        ConstValue value = ConstValue::from_int(lit->m_value);
        value.m_unsigned = lit->m_value < 0;   // a literal is never negative: these are the bits of one above INT64_MAX
        return value;
    }
    if (const auto* lit = fast_cast<const FloatLiteralExpr*>(expr)) return ConstValue::from_float(lit->m_value);
    if (const auto* lit = fast_cast<const BooleanLiteralExpr*>(expr)) return ConstValue::from_bool(lit->m_value);

    if (const auto* path = fast_cast<const PathExpr*>(expr)) {
        if (m_import_condition) {
            return fail(expr, report, "only @version, @info, @has, @feature, @option, def, #params, os and arch are allowed in a top-level @if that controls imports");
        }
        // `ns::NAME`: a constant of a namespace, stored under its qualified name.
        const std::string joined = join(path->m_segments, "::", [](SymbolID segment) { return std::string(StringInterner::get().resolve(segment)); });
        auto it = m_table.find(StringInterner::get().intern(joined));
        if (it != m_table.end()) return it->second;
        return fail(expr, report, "'" + joined + "' is not a known compile-time constant");
    }
    if (const auto* id = fast_cast<const IdentifierExpr*>(expr)) {
        if (m_frame != nullptr) {
            if (const ConstSlot* slot = m_frame->find(id->m_identifier)) return slot->m_value;
        }
        // Inside a namespace a bare name may be a sibling constant: innermost namespace first.
        for (SymbolID ns = m_namespace; ns != INVALID_SYMBOL_ID;) {
            std::string_view ns_text = StringInterner::get().resolve(ns);
            auto qualified = m_table.find(StringInterner::get().intern(std::string(ns_text) + "::" +
                                                                         std::string(StringInterner::get().resolve(id->m_identifier))));
            if (qualified != m_table.end()) return qualified->second;
            const size_t cut = ns_text.rfind("::");
            ns = cut == std::string_view::npos ? INVALID_SYMBOL_ID : StringInterner::get().intern(std::string(ns_text.substr(0, cut)));
        }
        if (m_import_condition) {
            const std::string_view name = StringInterner::get().resolve(id->m_identifier);
            const bool param = !m_facts_only && m_import_params != nullptr && m_import_params->contains(id->m_identifier);
            if (!param && name != "os" && name != "arch") {
                return fail(expr, report, "'" + std::string(name) +
                                          "' is not allowed in a top-level @if that controls imports (only @version, @info, @has, @feature, @option, def, #params, os and arch)");
            }
        }
        auto it = m_table.find(id->m_identifier);
        if (it != m_table.end()) return it->second;
        if (m_facts != nullptr) {
            const std::string_view name = StringInterner::get().resolve(id->m_identifier);
            if (name == "os" && !m_facts->m_os.empty()) return ConstValue::from_text(StringInterner::get().intern(m_facts->m_os));
            if (name == "arch" && !m_facts->m_arch.empty()) return ConstValue::from_text(StringInterner::get().intern(m_facts->m_arch));
        }
        if (m_import_condition) {
            return fail(expr, report, "'" + std::string(StringInterner::get().resolve(id->m_identifier)) +
                                      "' is not allowed in a top-level @if that controls imports (only @version, @info, @has, @feature, @option, def, #params, os and arch)");
        }
        return fail(expr, report, "'" + std::string(StringInterner::get().resolve(id->m_identifier)) +
                                  "' is not a known compile-time constant");
    }
    if (const auto* cast = fast_cast<const CastExpr*>(expr)) return eval_cast(cast, report);
    if (const auto* un = fast_cast<const UnaryExpr*>(expr)) return eval_unary(un, report);
    if (const auto* bin = fast_cast<const BinaryExpr*>(expr)) return eval_binary(bin, report);
    if (const auto* pick = fast_cast<const IntrinsicCallExpr*>(expr); pick != nullptr && pick->m_type == nullptr && pick->m_args.size() == 3 &&
                                                                       StringInterner::get().resolve(pick->m_name) == "?:") {
        // `c ? a : b`: only the chosen side is evaluated, as at run time
        const auto condition = evaluate(pick->m_args[0], report);
        if (!condition) return std::nullopt;
        return evaluate(pick->m_args[condition->truthy() ? 1 : 2], report);
    }

    // `@version("kit")`, `@info`, `@has`, `@feature`, `@option`: facts of this package and its direct dependencies. The `@`
    // keeps them apart from the program's own functions, so a `constx fn version(...)` stays callable.
    if (const auto* fact = fast_cast<const IntrinsicCallExpr*>(expr); fact != nullptr && fact->m_type == nullptr &&
                                                                       is_package_fact_name(StringInterner::get().resolve(fact->m_name))) {
        return eval_package_fact(expr, StringInterner::get().resolve(fact->m_name),
                                 std::span<const ExprNode* const>(fact->m_args.data(), fact->m_args.size()), report);
    }

    if (const auto* call = fast_cast<const CallExpr*>(expr)) {
        const auto* callee = fast_cast<const IdentifierExpr*>(call->m_callee);
        const std::string_view fn_name = callee != nullptr ? StringInterner::get().resolve(callee->m_identifier) : std::string_view();
        if (callee != nullptr && fn_name == "def") {
            if (m_facts_only) return fail(expr, report, "def(...) is decided when the module is checked");
            if (call->m_args.size() != 1 || call->m_args[0].m_label != INVALID_SYMBOL_ID) {
                return fail(expr, report, "def(...) takes exactly one name");
            }
            const auto* name = fast_cast<const IdentifierExpr*>(call->m_args[0].m_expr);
            if (name == nullptr) return fail(expr, report, "def(...) expects an identifier");
            return ConstValue::from_bool(m_table.contains(name->m_identifier));
        }
        if (callee != nullptr && fn_name == "option") {
            // The older spelling of `@option(...)`, kept for one release: it warns, then works the same.
            const ExprNode* args[2]{nullptr, nullptr};
            if (call->m_args.size() > 2) return eval_package_fact(expr, "option", {}, report, call->m_args.size());
            for (size_t i = 0; i < call->m_args.size(); ++i) {
                if (call->m_args[i].m_label != INVALID_SYMBOL_ID) return eval_package_fact(expr, "option", {}, report, SIZE_MAX);
                args[i] = call->m_args[i].m_expr;
            }
            if (report && !m_facts_only) warn_bare_option(expr);
            return eval_package_fact(expr, "option", std::span<const ExprNode* const>(args, call->m_args.size()), report);
        }
        if (m_import_condition) {
            return fail(expr, report, "only @version, @info, @has, @feature, @option, def, #params, os and arch are allowed in a top-level @if that controls imports");
        }
        return eval_call(call, report);
    }
    return fail(expr, report, "expression is not a compile-time constant");
}

namespace {

/// The scalar type `type` names; a type parameter of the generic `constx fn` that `run` is running gives its argument.
ScalarType scalar_type_of(const TypeNode* type, unsigned pointer_width, const ConstRun* run = nullptr) {
    using Kind = ScalarType::Kind;
    if (type == nullptr || type->m_kind != TypeNodeKind::Path || type->m_path.size() != 1 || !type->m_generic_args.empty()) return {};
    if (run != nullptr && run->m_type_args != nullptr) {
        for (const auto& [name, bound] : *run->m_type_args) {
            if (name == type->m_path.front()) return bound;
        }
    }
    const std::string_view name = StringInterner::get().resolve(type->m_path.front());
    if (name == "i8") return {Kind::Int, 8, true};
    if (name == "i16") return {Kind::Int, 16, true};
    if (name == "i32") return {Kind::Int, 32, true};
    if (name == "i64") return {Kind::Int, 64, true};
    if (name == "i128") return {Kind::Int, 128, true};
    if (name == "isize") return {Kind::Int, pointer_width, true};
    if (name == "u8") return {Kind::Int, 8, false};
    if (name == "u16") return {Kind::Int, 16, false};
    if (name == "u32") return {Kind::Int, 32, false};
    if (name == "u64") return {Kind::Int, 64, false};
    if (name == "u128") return {Kind::Int, 128, false};
    if (name == "usize") return {Kind::Int, pointer_width, false};
    if (name == "char8") return {Kind::Int, 8, false, true};
    if (name == "char") return {Kind::Int, 32, false, true};
    if (name == "f32") return {Kind::Float, 32, true};
    if (name == "f64") return {Kind::Float, 64, true};
    if (name == "bool") return {Kind::Bool, 8, false};
    return {};
}

bool fits(const ConstValue& value, const ScalarType& type) { return value.fits(type.m_bits, type.m_signed); }

/// A sign and a 128-bit magnitude: holds every value of every integer type (`i128` and `u128` included), so arithmetic on constants
/// is exact before the range is checked.
struct Exact {
    bool m_negative{false};
    Wide128 m_magnitude{};

    static Exact of(const ConstValue& value) {
        if (value.m_kind == ConstValue::Kind::Float) return of(ConstValue::from_int(value.as_int()));
        const Wide128 bits = value.wide();
        const bool negative = !value.m_unsigned && bits.negative();
        return {negative, negative ? -bits : bits};
    }
    [[nodiscard]] bool less(const Exact& other) const {
        if (m_negative != other.m_negative) return m_negative;
        return m_negative ? other.m_magnitude.less_unsigned(m_magnitude) : m_magnitude.less_unsigned(other.m_magnitude);
    }
    [[nodiscard]] bool equal(const Exact& other) const { return m_negative == other.m_negative && m_magnitude == other.m_magnitude; }
    [[nodiscard]] Exact negated() const { return {!m_negative && !m_magnitude.is_zero(), m_magnitude}; }
};

/// The type of the result of an operation on two integers: the typed operand's, the wider one's for two; none for two literals.
ScalarType common_type(const ConstValue& a, const ConstValue& b) {
    const auto type_of = [](const ConstValue& v) -> ScalarType {
        return v.m_bits == 0 ? ScalarType{} : ScalarType{ScalarType::Kind::Int, v.m_bits, !v.m_unsigned};
    };
    if (a.m_bits == b.m_bits && a.m_unsigned != b.m_unsigned) return {};
    return a.m_bits >= b.m_bits ? type_of(a) : type_of(b);
}

/// The value of an exact result. One that leaves the range of its type keeps its value and loses the type, so that the place it is stored in
/// reports it; nullopt: overflow. A type up to 64 bits is held to 64 bits, as it always was (for `i64`: `i64` must hold it); a 128-bit
/// type and literals (`-170141183460469231731687303715884105728`) to 128 bits, and the place a literal result is stored checks it.
std::optional<ConstValue> from_exact(const Exact& exact, const ScalarType& type) {
    const bool wide_type = type.m_kind != ScalarType::Kind::Int || type.m_bits > 64;
    const Wide128 limit = Wide128::of_unsigned(1).shl(wide_type ? 127 : 63);
    if (exact.m_negative && limit.less_unsigned(exact.m_magnitude)) return std::nullopt;
    if (!exact.m_negative && !wide_type && exact.m_magnitude.m_high != 0) return std::nullopt;   // no 64-bit integer holds it
    const ConstValue out = ConstValue::from_wide(exact.m_negative ? -exact.m_magnitude : exact.m_magnitude,
                                                 !exact.m_negative && !exact.m_magnitude.less_unsigned(limit));
    if (type.m_kind != ScalarType::Kind::Int) return out;
    if (out.fits(type.m_bits, type.m_signed)) return ConstValue::from_wide_bits(out.wide(), type.m_bits, type.m_signed);
    if (type.m_signed && type.m_bits >= 64) return std::nullopt;
    if (wide_type) return std::nullopt;
    return out;
}

/// Two's complement truncation of `value` to the width of `type`.
ConstValue wrap_to(const ConstValue& value, const ScalarType& type) { return ConstValue::from_wide_bits(value.wide(), type.m_bits, type.m_signed); }

} // namespace

ConstValue with_declared_type(ConstValue value, const TypeNode* type, unsigned pointer_width) {
    const ScalarType declared = scalar_type_of(type, pointer_width);
    if (declared.m_kind != ScalarType::Kind::Int || value.m_kind != ConstValue::Kind::Int || !fits(value, declared)) return value;
    return wrap_to(value, declared);
}

/// Folds `as`, `@static_cast` and `@bit_cast` between scalar types. Pointer casts are never constant.
std::optional<ConstValue> ConstEvaluator::eval_cast(const CastExpr* cast, bool report) const {
    using Kind = ScalarType::Kind;
    const ScalarType target = scalar_type_of(cast->m_target, m_pointer_width, m_run);
    if (target.m_kind == Kind::None || cast->m_cast_kind == CastKind::Dynamic || cast->m_cast_kind == CastKind::Reinterpret ||
        cast->m_cast_kind == CastKind::Try) {   // `as?` makes an optional, which constants do not hold
        return fail(cast, report, "this cast is not allowed in a compile-time constant");
    }
    auto operand = evaluate(cast->m_operand, report);
    if (!operand) return std::nullopt;

    if (cast->m_cast_kind == CastKind::Bit) {
        // The operand's own width is not tracked; the target's width decides how the bits are read.
        if (target.m_bits > 64) return fail(cast, report, "@bit_cast to a 128-bit type is not supported in a compile-time constant");
        if (target.m_kind == Kind::Int && operand->m_kind == ConstValue::Kind::Float) {
            if (target.m_bits == 32) {
                float narrow = static_cast<float>(operand->m_float);
                uint32_t bits = 0;
                std::memcpy(&bits, &narrow, sizeof bits);
                return ConstValue::from_bits(bits, target.m_bits, target.m_signed);
            }
            if (target.m_bits == 64) {
                uint64_t bits = 0;
                std::memcpy(&bits, &operand->m_float, sizeof bits);
                return ConstValue::from_bits(bits, target.m_bits, target.m_signed);
            }
        } else if (target.m_kind == Kind::Float && operand->m_kind == ConstValue::Kind::Int) {
            if (target.m_bits == 32) {
                uint32_t bits = static_cast<uint32_t>(static_cast<uint64_t>(operand->m_int));
                float wide = 0;
                std::memcpy(&wide, &bits, sizeof bits);
                return ConstValue::from_float(static_cast<double>(wide));
            }
            double wide = 0;
            std::memcpy(&wide, &operand->m_int, sizeof wide);
            return ConstValue::from_float(wide);
        } else if (target.m_kind == Kind::Int && operand->m_kind != ConstValue::Kind::Float) {
            return wrap_to(*operand, target);
        } else if (target.m_kind == Kind::Bool && operand->m_kind == ConstValue::Kind::Bool) {
            return operand;
        }
        return fail(cast, report, "@bit_cast between these constant types is not supported");
    }

    const bool wrap = cast->m_cast_kind == CastKind::Unchecked; // `as` wraps, @static_cast and `as!` must be exact
    const char* spelling = cast->m_cast_kind == CastKind::Must ? "'as!'" : "@static_cast";
    switch (target.m_kind) {
        case Kind::Int: {
            ConstValue integer = *operand;
            if (operand->m_kind == ConstValue::Kind::Float && cast->m_cast_kind == CastKind::Must && std::trunc(operand->m_float) != operand->m_float) {
                return fail(cast, report, "the constant " + operand->to_string() + " is not a whole number, so 'as!' would stop the program");
            }
            if (operand->m_kind == ConstValue::Kind::Float) {
                const double limit = target.m_bits > 64 ? 1.7e38 : 9.2e18;
                if (!std::isfinite(operand->m_float) || std::fabs(operand->m_float) >= limit) {
                    return fail(cast, report, "floating-point constant is out of range for an integer");
                }
                if (std::fabs(operand->m_float) < 9.2e18) {
                    integer = ConstValue::from_int(static_cast<int64_t>(operand->m_float));
                } else {   // whole already: split at 2^64
                    const double magnitude = std::fabs(operand->m_float);
                    const double high = std::floor(magnitude / 18446744073709551616.0);
                    const Wide128 bits = Wide128::words(static_cast<uint64_t>(high), static_cast<uint64_t>(magnitude - high * 18446744073709551616.0));
                    integer = ConstValue::from_wide(operand->m_float < 0 ? -bits : bits, operand->m_float > 0);
                }
            } else if (operand->m_kind == ConstValue::Kind::Bool) {
                integer = ConstValue::from_int(operand->as_int());
            }
            if (!wrap && !fits(integer, target)) {
                return fail(cast, report, "constant " + integer.to_string() + " does not fit in the target type of " + spelling);
            }
            return wrap_to(integer, target);
        }
        case Kind::Float: {
            double real = operand->as_double();
            if (target.m_bits == 32) real = static_cast<double>(static_cast<float>(real));
            ConstValue out = ConstValue::from_float(real);
            out.m_bits = static_cast<uint8_t>(target.m_bits);
            return out;
        }
        case Kind::Bool:
            if (!wrap) return fail(cast, report, "@static_cast to bool is not allowed; compare explicitly");
            return ConstValue::from_bool(operand->truthy());
        default: break;
    }
    return fail(cast, report, "this cast is not allowed in a compile-time constant");
}

std::optional<ConstValue> ConstEvaluator::eval_unary(const UnaryExpr* expr, bool report) const {
    if (expr->m_op != TokenKind::Bang && expr->m_op != TokenKind::Tilde && expr->m_op != TokenKind::Minus) {
        return fail(expr, report, "operator is not allowed in a compile-time constant");
    }
    auto operand = evaluate(expr->m_operand, report);
    if (!operand) return std::nullopt;
    if (expr->m_op == TokenKind::Bang) {
        if (operand->m_kind != ConstValue::Kind::Bool) return fail(expr, report, "'!' needs a bool: compare with '== 0', or write '~' to flip the bits of an integer");
        return ConstValue::from_bool(!operand->m_bool);
    }
    if (expr->m_op == TokenKind::Tilde) {
        if (operand->m_kind != ConstValue::Kind::Int) return fail(expr, report, "'~' flips the bits of an integer: write '!' for a bool");
        if (operand->m_bits > 64 || operand->m_wide) return ConstValue::from_wide_bits(~operand->wide(), operand->m_bits > 64 ? operand->m_bits : 128, !operand->m_unsigned);
        const auto flipped = ~static_cast<uint64_t>(operand->m_int);
        if (operand->m_bits != 0) return ConstValue::from_bits(flipped, operand->m_bits, !operand->m_unsigned);
        return ConstValue::from_int(static_cast<int64_t>(flipped));   // a literal is an `i32`, or as wide as it needs: negative after `~`
    }
    if (operand->m_kind == ConstValue::Kind::Float) {
        ConstValue out = ConstValue::from_float(-operand->m_float);
        out.m_bits = operand->m_bits;
        return out;
    }
    const auto negated = from_exact(Exact::of(*operand).negated(), common_type(*operand, *operand));
    if (!negated) return fail(expr, report, "integer overflow in constant expression");
    return negated;
}

namespace {

/// `a op b` for two versions; nullopt for an operator that does not compare.
std::optional<bool> compare_versions(TokenKind op, const Version& a, const Version& b) {
    switch (op) {
        case TokenKind::EqualEqual:   return a == b;
        case TokenKind::ExclaimEqual: return a != b;
        case TokenKind::Less:         return a < b;
        case TokenKind::LessEqual:    return a <= b;
        case TokenKind::Greater:      return a > b;
        case TokenKind::GreaterEqual: return a >= b;
        default:                      return std::nullopt;
    }
}

}  // namespace

// The text and version cases of eval_binary live apart from it: eval_binary is on the path of every interpreted call, and their
// locals would otherwise widen each of its stack frames.

/// `@version("kit") ~ "^2.1"`: whether the version meets the requirement.
std::optional<ConstValue> ConstEvaluator::eval_requirement(const BinaryExpr* expr, bool report) const {
    const auto lhs = evaluate(expr->m_lhs, report);
    if (!lhs) return std::nullopt;
    if (!lhs->is_version()) {
        return fail(expr, report, "'~' matches a package version against a requirement: @version(\"kit\") ~ \"^2.1\"");
    }
    const auto req_text = unquote_literal(expr->m_rhs);
    if (!req_text) {
        return fail(expr, report, "'~' takes a version requirement string on the right: @version(\"kit\") ~ \"^2.1\"");
    }
    VersionReq req;
    std::string req_error;
    if (!parse_requirement(*req_text, req, req_error)) {
        return fail(expr->m_rhs, report, "invalid version requirement '" + std::string(*req_text) + "': " + req_error);
    }
    const std::string_view ver_text = StringInterner::get().resolve(lhs->m_text);
    const std::optional<Version> version = parse_version(ver_text);
    if (!version) return fail(expr->m_lhs, report, "'" + std::string(ver_text) + "' is not a valid version");
    return ConstValue::from_bool(req.matches(*version));
}

/// A string literal on one side: `@option("mode") == "fast"`, or `@version("kit") >= "2.1"` (either way round).
std::optional<ConstValue> ConstEvaluator::eval_literal_compare(const BinaryExpr* expr, bool report) const {
    const bool equality = expr->m_op == TokenKind::EqualEqual || expr->m_op == TokenKind::ExclaimEqual;
    const auto* lhs_text = fast_cast<const StringLiteralExpr*>(expr->m_lhs);
    const ExprNode* literal_node = lhs_text != nullptr ? expr->m_lhs : expr->m_rhs;
    const auto wanted = unquote_literal(literal_node);
    auto other = evaluate(lhs_text != nullptr ? expr->m_rhs : expr->m_lhs, report);
    if (!other) return std::nullopt;
    if (!other->is_text() || !wanted) {
        return fail(expr, report, "a string is compared only with a text option, an [info] string or a version");
    }
    if (other->is_version()) {
        const std::optional<Version> other_ver = parse_version(StringInterner::get().resolve(other->m_text));
        const std::optional<Version> lit_ver = parse_version(*wanted);
        if (!other_ver) return fail(expr, report, "'" + std::string(StringInterner::get().resolve(other->m_text)) + "' is not a valid version");
        if (!lit_ver) return fail(literal_node, report, "'" + std::string(*wanted) + "' is not a valid version (expected MAJOR.MINOR.PATCH)");
        const std::optional<bool> result = lhs_text != nullptr ? compare_versions(expr->m_op, *lit_ver, *other_ver)
                                                               : compare_versions(expr->m_op, *other_ver, *lit_ver);
        if (result) return ConstValue::from_bool(*result);
    }
    if (!equality) {
        return fail(expr, report, "a text option or [info] string is compared with '==' or '!=' ('@option(\"mode\") == \"fast\"')");
    }
    const bool same = StringInterner::get().resolve(other->m_text) == *wanted;
    return ConstValue::from_bool(expr->m_op == TokenKind::EqualEqual ? same : !same);
}

/// Two evaluated values, at least one of them text: equal texts, or two versions compared.
std::optional<ConstValue> ConstEvaluator::eval_text_values(const BinaryExpr* expr, const ConstValue& lhs, const ConstValue& rhs, bool report) const {
    const bool equality = expr->m_op == TokenKind::EqualEqual || expr->m_op == TokenKind::ExclaimEqual;
    if (lhs.is_version() && rhs.is_version()) {
        const std::optional<Version> v_lhs = parse_version(StringInterner::get().resolve(lhs.m_text));
        const std::optional<Version> v_rhs = parse_version(StringInterner::get().resolve(rhs.m_text));
        if (!v_lhs || !v_rhs) return fail(expr, report, "invalid version in comparison");
        if (const std::optional<bool> result = compare_versions(expr->m_op, *v_lhs, *v_rhs)) return ConstValue::from_bool(*result);
    }
    if (equality && lhs.is_text() && rhs.is_text()) {
        return ConstValue::from_bool((lhs.m_text == rhs.m_text) == (expr->m_op == TokenKind::EqualEqual));
    }
    return fail(expr, report, "a text option or [info] string is compared with '==' or '!=' and a string ('@option(\"mode\") == \"fast\"')");
}

std::optional<ConstValue> ConstEvaluator::eval_binary(const BinaryExpr* expr, bool report) const {
    // Short-circuit operators evaluate lazily so `def(X) && X == 1` is valid when X is undefined.
    if (expr->m_op == TokenKind::AmpAmp || expr->m_op == TokenKind::PipePipe) {
        auto lhs = evaluate(expr->m_lhs, report);
        if (!lhs) return std::nullopt;
        bool is_and = (expr->m_op == TokenKind::AmpAmp);
        if (is_and && !lhs->truthy()) return ConstValue::from_bool(false);
        if (!is_and && lhs->truthy()) return ConstValue::from_bool(true);
        auto rhs = evaluate(expr->m_rhs, report);
        if (!rhs) return std::nullopt;
        return ConstValue::from_bool(rhs->truthy());
    }

    if (expr->m_op == TokenKind::Tilde) return eval_requirement(expr, report);

    // A string literal on one side: `@version("kit") >= "2.1"`, `@option("mode") == "fast"`
    const bool equality = expr->m_op == TokenKind::EqualEqual || expr->m_op == TokenKind::ExclaimEqual;
    const bool ordering = expr->m_op == TokenKind::Less || expr->m_op == TokenKind::LessEqual ||
                          expr->m_op == TokenKind::Greater || expr->m_op == TokenKind::GreaterEqual;
    const auto* lhs_text = fast_cast<const StringLiteralExpr*>(expr->m_lhs);
    const auto* rhs_text = fast_cast<const StringLiteralExpr*>(expr->m_rhs);
    // `os == "macos"`: `os` reads "darwin" there, and "macos" names the same system
    if (equality && m_facts != nullptr && m_facts->m_os == "darwin" && (lhs_text != nullptr) != (rhs_text != nullptr)) {
        const auto* id = fast_cast<const IdentifierExpr*>(lhs_text != nullptr ? expr->m_rhs : expr->m_lhs);
        const auto text = unquote_literal(lhs_text != nullptr ? expr->m_lhs : expr->m_rhs);
        if (id != nullptr && text && *text == "macos" && StringInterner::get().resolve(id->m_identifier) == "os" &&
            !m_table.contains(id->m_identifier) && (m_frame == nullptr || m_frame->find(id->m_identifier) == nullptr)) {
            return ConstValue::from_bool(expr->m_op == TokenKind::EqualEqual);
        }
    }
    if ((equality || ordering) && (lhs_text != nullptr) != (rhs_text != nullptr)) return eval_literal_compare(expr, report);

    auto lhs = evaluate(expr->m_lhs, report);
    auto rhs = evaluate(expr->m_rhs, report);
    if (!lhs || !rhs) return std::nullopt;
    if (lhs->is_text() || rhs->is_text()) return eval_text_values(expr, *lhs, *rhs, report);

    bool use_float = lhs->m_kind == ConstValue::Kind::Float || rhs->m_kind == ConstValue::Kind::Float;
    const Exact left = Exact::of(*lhs);   // integers and bools; not read for floats
    const Exact right = Exact::of(*rhs);
    switch (expr->m_op) {
        case TokenKind::EqualEqual:
            return ConstValue::from_bool(use_float ? lhs->as_double() == rhs->as_double() : left.equal(right));
        case TokenKind::ExclaimEqual:
            return ConstValue::from_bool(use_float ? lhs->as_double() != rhs->as_double() : !left.equal(right));
        case TokenKind::Less:
            return ConstValue::from_bool(use_float ? lhs->as_double() < rhs->as_double() : left.less(right));
        case TokenKind::LessEqual:
            return ConstValue::from_bool(use_float ? lhs->as_double() <= rhs->as_double() : !right.less(left));
        case TokenKind::Greater:
            return ConstValue::from_bool(use_float ? lhs->as_double() > rhs->as_double() : right.less(left));
        case TokenKind::GreaterEqual:
            return ConstValue::from_bool(use_float ? lhs->as_double() >= rhs->as_double() : !left.less(right));
        default:
            break;
    }

    if (use_float) {
        double a = lhs->as_double();
        double b = rhs->as_double();
        // the width of the result: an `f32` operation rounds to `f32` after each step, as the program does at run time
        const auto width_of = [](const ConstValue& v) -> uint8_t { return v.m_kind == ConstValue::Kind::Float ? v.m_bits : 0; };
        const uint8_t bits = (width_of(*lhs) == 64 || width_of(*rhs) == 64) ? 64 : (width_of(*lhs) == 32 || width_of(*rhs) == 32) ? 32 : 0;
        const auto made = [bits](double real) {
            ConstValue out = ConstValue::from_float(bits == 32 ? static_cast<double>(static_cast<float>(real)) : real);
            out.m_bits = bits;
            return out;
        };
        switch (expr->m_op) {
            case TokenKind::Plus: return made(a + b);
            case TokenKind::Minus: return made(a - b);
            case TokenKind::Star: return made(a * b);
            case TokenKind::Slash:
                if (b == 0.0) return fail(expr, report, "division by zero in constant expression");
                return made(a / b);
            default:
                return fail(expr, report, "operator is not defined for floating-point constants");
        }
    }

    const ScalarType type = common_type(*lhs, *rhs);
    const auto exact = [&](const std::optional<Exact>& result) -> std::optional<ConstValue> {
        const auto value = result ? from_exact(*result, type) : std::nullopt;
        return value ? value : fail(expr, report, "integer overflow in constant expression");
    };
    const auto add = [](const Exact& a, const Exact& b) -> std::optional<Exact> {
        if (a.m_negative != b.m_negative) {
            const bool first = !a.m_magnitude.less_unsigned(b.m_magnitude);
            const Wide128 magnitude = first ? a.m_magnitude - b.m_magnitude : b.m_magnitude - a.m_magnitude;
            return Exact{!magnitude.is_zero() && (first ? a : b).m_negative, magnitude};
        }
        const Exact sum{a.m_negative, a.m_magnitude + b.m_magnitude};
        if (sum.m_magnitude.less_unsigned(a.m_magnitude)) return std::nullopt;   // past 2^128
        return sum;
    };
    // `&`, `|` and `^` work on the bits: of the common type, or of 64 bits for two literals.
    const auto bitwise = [&](Wide128 bits) {
        return type.m_kind == ScalarType::Kind::Int ? ConstValue::from_wide_bits(bits, type.m_bits, type.m_signed) : ConstValue::from_int(static_cast<int64_t>(bits.m_low));
    };
    const Wide128 a = lhs->wide();
    const Wide128 b = rhs->wide();
    switch (expr->m_op) {
        case TokenKind::Plus: return exact(add(left, right));
        case TokenKind::Minus: return exact(add(left, right.negated()));
        case TokenKind::Star: {
            Exact product;
            product.m_magnitude = left.m_magnitude * right.m_magnitude;
            if (!left.m_magnitude.is_zero()) {   // past 2^128 when dividing back does not give the other factor
                Wide128 back, rest;
                product.m_magnitude.divide_unsigned(left.m_magnitude, back, rest);
                if (!(back == right.m_magnitude) || !rest.is_zero()) return exact(std::nullopt);
            }
            product.m_negative = !product.m_magnitude.is_zero() && left.m_negative != right.m_negative;
            return exact(product);
        }
        case TokenKind::Slash:
        case TokenKind::Percent: {
            if (right.m_magnitude.is_zero()) return fail(expr, report, "division by zero in constant expression");
            // rounds toward zero; the remainder has the sign of the left operand
            const bool divide = expr->m_op == TokenKind::Slash;
            Wide128 quotient, remainder;
            left.m_magnitude.divide_unsigned(right.m_magnitude, quotient, remainder);
            const Wide128 magnitude = divide ? quotient : remainder;
            return exact(Exact{!magnitude.is_zero() && (divide ? left.m_negative != right.m_negative : left.m_negative), magnitude});
        }
        case TokenKind::Ampersand: return bitwise(a & b);
        case TokenKind::Pipe: return bitwise(a | b);
        case TokenKind::Caret: return bitwise(a ^ b);
        case TokenKind::LessLess:
        case TokenKind::GreaterGreater: {
            const unsigned width = lhs->m_bits == 0 ? 64 : lhs->m_bits;   // the amount does not decide the type
            if (right.m_negative || !right.m_magnitude.less_unsigned(Wide128::of_unsigned(width))) return fail(expr, report, "shift amount out of range in constant expression");
            if (width > 64) {
                const auto amount = static_cast<unsigned>(right.m_magnitude.m_low);
                const Wide128 shifted = expr->m_op == TokenKind::LessLess ? a.shl(amount) : (lhs->m_unsigned ? a.shr_unsigned(amount) : a.shr(amount));
                return ConstValue::from_wide_bits(shifted, width, !lhs->m_unsigned);
            }
            const uint64_t value = a.m_low;
            const uint64_t amount = right.m_magnitude.m_low;
            uint64_t bits = 0;
            if (expr->m_op == TokenKind::LessLess) bits = value << amount;
            else bits = lhs->m_unsigned ? value >> amount : static_cast<uint64_t>(static_cast<int64_t>(value) >> amount);
            if (lhs->m_bits != 0) return ConstValue::from_bits(bits, lhs->m_bits, !lhs->m_unsigned);
            ConstValue shifted = ConstValue::from_int(static_cast<int64_t>(bits));
            shifted.m_unsigned = !left.m_negative && shifted.m_int < 0;   // `1 << 63` is positive
            return shifted;
        }
        default:
            return fail(expr, report, "operator is not allowed in a compile-time constant");
    }
}

/// Runs the body of a `constx fn`: integers, floats, bools and chars in locals, assignment, `if`, `while`, `for`, `return` and calls of other
/// `constx fn` (recursion included), within a step limit and a depth limit. Expressions go through ConstEvaluator, which sees the locals.
class ConstInterpreter {
    enum class Flow { Next, Break, Continue, Return, Fail };

    const ConstEvaluator& m_base;
    ConstRun& m_run;
    bool m_report;

public:
    ConstInterpreter(const ConstEvaluator& base, ConstRun& run, bool report) : m_base(base), m_run(run), m_report(report) {}

    /// `fn(args)`; `want_value` false allows a function that returns nothing (a call used as a statement).
    std::optional<ConstValue> call(const FunctionDeclNode* fn, const CallExpr* site, const std::vector<ConstValue>& values, bool want_value) {
        const std::string name(StringInterner::get().resolve(fn->m_name));
        const auto refuse = [&](std::string message) -> std::optional<ConstValue> {
            error(site, std::move(message));
            return std::nullopt;
        };
        if (!fn->m_is_constx) {
            return refuse("'" + name + "' is not a constx function: declare it 'constx fn " + name + "(...)' to call it in a constant expression");
        }
        const std::string_view intrinsic = intrinsic_of(fn);
        if ((!fn->m_has_body && intrinsic.empty()) || fn->m_is_async || fn->m_is_ctor || fn->m_is_dtor || fn->m_receiver.m_kind != ReceiverKind::None) {
            return refuse("'" + name + "' cannot run in a constant expression: only plain functions with a body can");
        }
        // A generic one (`constx fn abs<T>(x: T) -> T`) runs with its type parameters bound to scalar types: the ones written at the
        // call (`abs<i8>(x)`), else those of the arguments (an `f32` value makes `T` an `f32`; a literal is an `i32` or an `f64`)
        std::vector<std::pair<SymbolID, ScalarType>> type_args;
        if (!fn->m_type_params.empty()) {
            const auto* path = fast_cast<const PathExpr*>(site->m_callee);
            for (size_t k = 0; k < fn->m_type_params.size(); ++k) {
                const SymbolID param_name = fn->m_type_params[k].m_name;
                ScalarType bound;
                if (path != nullptr && k < path->m_generic_args.size()) {
                    bound = scalar_type_of(path->m_generic_args[k].m_type, m_base.m_pointer_width, &m_run);
                } else {
                    for (size_t p = 0; p < fn->m_params.size(); ++p) {
                        const TypeNode* type = fn->m_params[p].m_type;
                        if (type == nullptr || type->m_kind != TypeNodeKind::Path || type->m_path.size() != 1 || type->m_path.front() != param_name) continue;
                        const ConstValue& value = values[p];
                        if (value.m_kind == ConstValue::Kind::Bool) bound = {ScalarType::Kind::Bool, 8, false};
                        else if (value.m_kind == ConstValue::Kind::Float) bound = {ScalarType::Kind::Float, value.m_bits == 32 ? 32u : 64u, true};
                        else if (value.m_bits != 0) bound = {ScalarType::Kind::Int, value.m_bits, !value.m_unsigned};
                        else bound = {ScalarType::Kind::Int, 32, true};
                        break;
                    }
                }
                if (bound.m_kind == ScalarType::Kind::None) {
                    return refuse("'" + name + "' needs its type parameter '" + std::string(StringInterner::get().resolve(param_name)) +
                                  "' to be a number, a bool or a char in a constant expression; write it: '" + name + "<i32>(...)'");
                }
                type_args.emplace_back(param_name, bound);
            }
        }
        struct Restore {
            ConstRun& m_run;
            const std::vector<std::pair<SymbolID, ScalarType>>* m_saved;
            ~Restore() { m_run.m_type_args = m_saved; }
        } restore{m_run, m_run.m_type_args};
        if (!type_args.empty()) m_run.m_type_args = &type_args;
        if (!intrinsic.empty()) return run_intrinsic(fn, name, intrinsic, site, values);
        if (m_run.m_depth >= ConstRun::MAX_DEPTH) {
            return refuse("constant evaluation is " + std::to_string(ConstRun::MAX_DEPTH) + " calls deep: does '" + name + "' call itself without a base case?");
        }
        if (m_run.stack_exhausted()) {
            return refuse("constant evaluation used more than " + std::to_string(ConstRun::MAX_STACK_BYTES / 1024) + " KiB of the compiler's stack after " +
                          std::to_string(m_run.m_depth) + " calls: '" + name + "' cannot be called deeper at compile time");
        }
        ConstFrame frame;
        frame.m_function = fn;
        frame.m_scopes.emplace_back();
        for (size_t k = 0; k < fn->m_params.size(); ++k) {
            const ParameterDecl& param = fn->m_params[k];
            ConstSlot slot;
            slot.m_type = scalar_type_of(param.m_type, m_base.m_pointer_width, &m_run);
            if (slot.m_type.m_kind == ScalarType::Kind::None) {
                return refuse("parameter '" + std::string(StringInterner::get().resolve(param.m_name)) + "' of '" + name + "' has type '" + type_to_string(param.m_type) +
                              "', which a constant expression cannot hold (integers, floats, bools and chars only)");
            }
            slot.m_const = true;
            if (!store(slot, values[k], site, std::string(StringInterner::get().resolve(param.m_name)))) return std::nullopt;
            frame.m_scopes.back()[param.m_name] = slot;
        }
        ++m_run.m_depth;
        m_run.m_chain.push_back(fn);
        const ConstHome home = const_home(fn);
        ConstEvaluator eval(home.m_constants != nullptr ? *home.m_constants : m_base.m_table, m_base.m_diag, m_base.m_pointer_width, fn->m_namespace,
                            home.m_functions != nullptr ? home.m_functions : m_base.m_functions);
        eval.m_frame = &frame;
        eval.m_run = &m_run;
        std::optional<ConstValue> result;
        Flow flow = Flow::Next;
        for (const StmtNode* stmt : fn->m_body) {
            flow = exec(stmt, frame, eval, result);
            if (flow != Flow::Next) break;
        }
        m_run.m_chain.pop_back();
        --m_run.m_depth;
        if (flow == Flow::Fail) return std::nullopt;
        if (fn->m_return_type == nullptr) {
            if (want_value) return refuse("'" + name + "' returns nothing, so its call has no value");
            return ConstValue::from_int(0);
        }
        if (flow != Flow::Return || !result) return refuse("'" + name + "' reaches its end without returning a value");
        ConstSlot out;
        out.m_type = scalar_type_of(fn->m_return_type, m_base.m_pointer_width, &m_run);
        if (out.m_type.m_kind == ScalarType::Kind::None) {
            return refuse("'" + name + "' returns '" + type_to_string(fn->m_return_type) + "', which a constant expression cannot hold (integers, floats, bools and chars only)");
        }
        if (!store(out, *result, site, "the result of '" + name + "'")) return std::nullopt;
        return out.m_value;
    }

private:
    /// `@intrinsic` `sqrt(2.0)`: the arguments are stored as the parameter types say (an `f32` rounds), then computed by foolc
    std::optional<ConstValue> run_intrinsic(const FunctionDeclNode* fn, const std::string& name, std::string_view intrinsic, const CallExpr* site,
                                            const std::vector<ConstValue>& values) {
        std::vector<ConstSlot> args(fn->m_params.size());
        for (size_t k = 0; k < fn->m_params.size(); ++k) {
            args[k].m_type = scalar_type_of(fn->m_params[k].m_type, m_base.m_pointer_width, &m_run);
            if (args[k].m_type.m_kind == ScalarType::Kind::None || args[k].m_type.m_kind == ScalarType::Kind::Bool) {
                error(site, "'" + name + "' takes numbers in a constant expression");
                return std::nullopt;
            }
            if (!store(args[k], values[k], site, std::string(StringInterner::get().resolve(fn->m_params[k].m_name)))) return std::nullopt;
        }
        ConstSlot out;
        out.m_type = scalar_type_of(fn->m_return_type, m_base.m_pointer_width, &m_run);
        ConstValue result;
        if (!args.empty() && args[0].m_type.m_kind == ScalarType::Kind::Float) {
            double reals[3] = {};
            for (size_t k = 0; k < args.size() && k < 3; ++k) reals[k] = args[k].m_value.as_double();
            std::string problem;
            const auto real = const_float_intrinsic(intrinsic, reals, args.size(), problem);
            if (!real) {
                error(site, "'" + name + "' " + problem);
                return std::nullopt;
            }
            result = ConstValue::from_float(*real);
        } else {
            std::vector<Wide128> words;
            for (const ConstSlot& arg : args) words.push_back(arg.m_value.wide());
            const unsigned bits = args.empty() ? 0 : args[0].m_type.m_bits;
            const auto value = bits == 0 ? std::nullopt : const_integer_intrinsic(intrinsic, words, bits);
            if (!value) {
                error(site, "'" + name + "' cannot run in a constant expression ('" + std::string(intrinsic) + "' has no compile-time form)");
                return std::nullopt;
            }
            result = ConstValue::from_wide_bits(*value, out.m_type.m_kind == ScalarType::Kind::Int ? out.m_type.m_bits : bits,
                                                out.m_type.m_kind == ScalarType::Kind::Int && out.m_type.m_signed);
        }
        if (!store(out, result, site, "the result of '" + name + "'")) return std::nullopt;
        return out.m_value;
    }

    void error(const ASTNode* node, std::string message) const {
        if (!m_report) return;
        const std::string chain = m_run.chain_text();
        if (!chain.empty()) message += " (constant evaluation: " + chain + (node != nullptr ? ", line " + std::to_string(node->m_span.m_start.m_line) : std::string()) + ")";
        m_base.m_diag.error(chain.empty() && node != nullptr ? node->m_span : m_run.m_site, "T0005", std::move(message));
    }

    /// Stores a value in a slot after the slot's type has had its say: integers must fit, bools stay bools, floats take integers.
    bool store(ConstSlot& slot, ConstValue value, const ASTNode* at, const std::string& what) const {
        switch (slot.m_type.m_kind) {
            case ScalarType::Kind::None:
                slot.m_value = value;
                return true;
            case ScalarType::Kind::Bool:
                if (value.m_kind != ConstValue::Kind::Bool) {
                    error(at, what + " is a bool: found " + (value.m_kind == ConstValue::Kind::Float ? "a float" : "an integer"));
                    return false;
                }
                break;
            case ScalarType::Kind::Int:
                if (value.m_kind != ConstValue::Kind::Int) {
                    error(at, what + " is an integer: found " + (value.m_kind == ConstValue::Kind::Float ? "a float (use 'as' to convert it)" : "a bool"));
                    return false;
                }
                if (!fits(value, slot.m_type)) {
                    error(at, "the value " + value.to_string() + " of " + what + " does not fit its type");
                    return false;
                }
                value = wrap_to(value, slot.m_type);
                break;
            case ScalarType::Kind::Float:
                if (value.m_kind == ConstValue::Kind::Bool) {
                    error(at, what + " is a float: found a bool");
                    return false;
                }
                value = ConstValue::from_float(slot.m_type.m_bits == 32 ? static_cast<double>(static_cast<float>(value.as_double())) : value.as_double());
                value.m_bits = static_cast<uint8_t>(slot.m_type.m_bits);
                break;
        }
        slot.m_value = value;
        return true;
    }

    /// A condition on types (`IsFloat<T>`, `IsInteger<T> && !IsChar<T>`) about the scalar types a generic `constx fn` runs with.
    std::optional<bool> holds(const ConstraintNode* c, ConstEvaluator& eval) {
        switch (c->m_kind) {
            case ConstraintKind::And: {
                const auto lhs = holds(c->m_lhs, eval);
                if (!lhs || !*lhs) return lhs;
                return holds(c->m_rhs, eval);
            }
            case ConstraintKind::Or: {
                const auto lhs = holds(c->m_lhs, eval);
                if (!lhs || *lhs) return lhs;
                return holds(c->m_rhs, eval);
            }
            case ConstraintKind::Not: {
                const auto lhs = holds(c->m_lhs, eval);
                if (!lhs) return lhs;
                return !*lhs;
            }
            case ConstraintKind::Expr: {
                const auto value = eval.evaluate(c->m_expr, m_report);
                if (!value) return std::nullopt;
                return value->truthy();
            }
            case ConstraintKind::Ruleset: {
                const std::string_view name = StringInterner::get().resolve(c->m_name);
                const ScalarType type = c->m_args.size() == 1 ? scalar_type_of(c->m_args[0].m_type, m_base.m_pointer_width, &m_run) : ScalarType{};
                if (type.m_kind != ScalarType::Kind::None) {
                    if (name == "IsInteger") return type.m_kind == ScalarType::Kind::Int && !type.m_char;
                    if (name == "IsFloat") return type.m_kind == ScalarType::Kind::Float;
                    if (name == "IsChar") return type.m_char;
                    if (name == "IsBool") return type.m_kind == ScalarType::Kind::Bool;
                    if (name == "IsPointer") return false;
                }
                break;
            }
            default: break;
        }
        error(c, "this condition on types cannot be decided in a constant evaluation (IsInteger, IsFloat, IsChar and IsBool of a scalar type can)");
        return std::nullopt;
    }

    bool tick(const ASTNode* at) {
        if (++m_run.m_steps > ConstRun::MAX_STEPS) {
            error(at, "constant evaluation ran more than " + std::to_string(ConstRun::MAX_STEPS) + " steps: is there a loop that does not end?");
            return false;
        }
        return true;
    }

    Flow exec_block(const std::vector<StmtNode*>& body, ConstFrame& frame, ConstEvaluator& eval, std::optional<ConstValue>& result) {
        frame.m_scopes.emplace_back();
        Flow flow = Flow::Next;
        for (const StmtNode* stmt : body) {
            flow = exec(stmt, frame, eval, result);
            if (flow != Flow::Next) break;
        }
        frame.m_scopes.pop_back();
        return flow;
    }

    /// `x = v` and `x += v` and friends, as a statement.
    bool assign(const BinaryExpr* bin, ConstFrame& frame, ConstEvaluator& eval) {
        const auto* target = fast_cast<const IdentifierExpr*>(bin->m_lhs);
        ConstSlot* slot = target != nullptr ? frame.find(target->m_identifier) : nullptr;
        if (slot == nullptr) {
            error(bin, "a constant evaluation can only assign to its own local variables");
            return false;
        }
        const std::string name(StringInterner::get().resolve(target->m_identifier));
        if (slot->m_const) {
            error(bin, "'" + name + "' is a constant (or a parameter) and cannot be assigned");
            return false;
        }
        std::optional<ConstValue> value;
        if (bin->m_op == TokenKind::Equal) {
            value = eval.evaluate(bin->m_rhs, m_report);
        } else {
            TokenKind op = TokenKind::Invalid;
            switch (bin->m_op) {
                case TokenKind::PlusEqual: op = TokenKind::Plus; break;
                case TokenKind::MinusEqual: op = TokenKind::Minus; break;
                case TokenKind::StarEqual: op = TokenKind::Star; break;
                case TokenKind::SlashEqual: op = TokenKind::Slash; break;
                case TokenKind::PercentEqual: op = TokenKind::Percent; break;
                case TokenKind::AmpEqual: op = TokenKind::Ampersand; break;
                case TokenKind::PipeEqual: op = TokenKind::Pipe; break;
                case TokenKind::CaretEqual: op = TokenKind::Caret; break;
                case TokenKind::LessLessEqual: op = TokenKind::LessLess; break;
                case TokenKind::GreaterGreaterEqual: op = TokenKind::GreaterGreater; break;
                default: break;
            }
            BinaryExpr combined(op, bin->m_lhs, bin->m_rhs);
            combined.m_span = bin->m_span;
            value = eval.evaluate(&combined, m_report);
        }
        return value && store(*slot, *value, bin, "'" + name + "'");
    }

    Flow exec(const StmtNode* stmt, ConstFrame& frame, ConstEvaluator& eval, std::optional<ConstValue>& result) {
        if (!tick(stmt)) return Flow::Fail;
        if (const auto* block = fast_cast<const BlockStmt*>(stmt)) return exec_block(block->m_statements, frame, eval, result);
        if (const auto* ret = fast_cast<const ReturnStmt*>(stmt)) {
            if (ret->m_value == nullptr) return Flow::Return;
            result = eval.evaluate(ret->m_value, m_report);
            return result ? Flow::Return : Flow::Fail;
        }
        if (const auto* declaration = fast_cast<const DeclStmt*>(stmt)) {
            const auto* var = fast_cast<const VarDeclNode*>(declaration->m_decl);
            if (var == nullptr) {
                error(stmt, "only variables can be declared in a constant evaluation");
                return Flow::Fail;
            }
            ConstSlot slot;
            slot.m_const = var->m_kind != BindingKind::Mutable;
            slot.m_type = scalar_type_of(var->m_type, m_base.m_pointer_width, &m_run);
            if (var->m_type != nullptr && slot.m_type.m_kind == ScalarType::Kind::None) {
                error(stmt, "'" + std::string(StringInterner::get().resolve(var->m_name)) + "' has type '" + type_to_string(var->m_type) +
                            "', which a constant expression cannot hold (integers, floats, bools and chars only)");
                return Flow::Fail;
            }
            if (var->m_initializer == nullptr) {
                error(stmt, "'" + std::string(StringInterner::get().resolve(var->m_name)) + "' needs an initial value in a constant evaluation");
                return Flow::Fail;
            }
            const auto value = eval.evaluate(var->m_initializer, m_report);
            if (!value || !store(slot, *value, stmt, "'" + std::string(StringInterner::get().resolve(var->m_name)) + "'")) return Flow::Fail;
            frame.m_scopes.back()[var->m_name] = slot;
            return Flow::Next;
        }
        if (const auto* expression = fast_cast<const ExprStmt*>(stmt)) {
            if (const auto* bin = fast_cast<const BinaryExpr*>(expression->m_expr);
                bin != nullptr && (bin->m_op == TokenKind::Equal || bin->m_op == TokenKind::PlusEqual || bin->m_op == TokenKind::MinusEqual ||
                                   bin->m_op == TokenKind::StarEqual || bin->m_op == TokenKind::SlashEqual || bin->m_op == TokenKind::PercentEqual ||
                                   bin->m_op == TokenKind::AmpEqual || bin->m_op == TokenKind::PipeEqual || bin->m_op == TokenKind::CaretEqual ||
                                   bin->m_op == TokenKind::LessLessEqual || bin->m_op == TokenKind::GreaterGreaterEqual)) {
                return assign(bin, frame, eval) ? Flow::Next : Flow::Fail;
            }
            if (const auto* call = fast_cast<const CallExpr*>(expression->m_expr)) {
                return eval_call_statement(call, eval) ? Flow::Next : Flow::Fail;
            }
            if (const auto* contract = fast_cast<const IntrinsicCallExpr*>(expression->m_expr);
                contract != nullptr && contract->m_args.size() == 2 && StringInterner::get().resolve(contract->m_name) == "contract check") {
                // `@pre` / `@post` of a `constx fn`: a failed one is an error of the constant that called it
                const auto holds = eval.evaluate(contract->m_args[0], m_report);
                if (!holds) return Flow::Fail;
                if (holds->m_kind == ConstValue::Kind::Bool && holds->m_bool) return Flow::Next;
                const auto* message = fast_cast<const StringLiteralExpr*>(contract->m_args[1]);
                std::string_view text = message != nullptr ? message->m_value : std::string_view("\"a contract failed\"");
                if (text.size() >= 2) text = text.substr(1, text.size() - 2);
                error(stmt, std::string(text));
                return Flow::Fail;
            }
            error(stmt, "this statement does nothing in a constant evaluation: assignments and calls are what it can run");
            return Flow::Fail;
        }
        if (const auto* branch = fast_cast<const IfStmt*>(stmt)) {
            const auto condition = eval.evaluate(branch->m_condition, m_report);
            if (!condition) return Flow::Fail;
            if (condition->m_kind != ConstValue::Kind::Bool) {
                error(branch, "the condition of 'if' must be a bool");
                return Flow::Fail;
            }
            if (condition->m_bool) return exec_block(branch->m_then->m_statements, frame, eval, result);
            if (branch->m_else != nullptr) return exec(branch->m_else, frame, eval, result);
            return Flow::Next;
        }
        if (const auto* loop = fast_cast<const WhileStmt*>(stmt)) {
            for (;;) {
                if (!tick(loop)) return Flow::Fail;
                const auto condition = eval.evaluate(loop->m_condition, m_report);
                if (!condition) return Flow::Fail;
                if (condition->m_kind != ConstValue::Kind::Bool) {
                    error(loop, "the condition of 'while' must be a bool");
                    return Flow::Fail;
                }
                if (!condition->m_bool) return Flow::Next;
                const Flow flow = exec_block(loop->m_body->m_statements, frame, eval, result);
                if (flow == Flow::Break) return Flow::Next;
                if (flow == Flow::Return || flow == Flow::Fail) return flow;
            }
        }
        if (const auto* loop = fast_cast<const ForStmt*>(stmt)) {
            frame.m_scopes.emplace_back();
            Flow outcome = Flow::Next;
            if (loop->m_init != nullptr) outcome = exec(loop->m_init, frame, eval, result);
            while (outcome == Flow::Next) {
                if (!tick(loop)) { outcome = Flow::Fail; break; }
                if (loop->m_condition != nullptr) {
                    const auto condition = eval.evaluate(loop->m_condition, m_report);
                    if (!condition) { outcome = Flow::Fail; break; }
                    if (condition->m_kind != ConstValue::Kind::Bool) {
                        error(loop, "the condition of 'for' must be a bool");
                        outcome = Flow::Fail;
                        break;
                    }
                    if (!condition->m_bool) break;
                }
                const Flow flow = exec_block(loop->m_body->m_statements, frame, eval, result);
                if (flow == Flow::Break) break;
                if (flow == Flow::Return || flow == Flow::Fail) { outcome = flow; break; }
                if (loop->m_step != nullptr) {
                    const auto* bin = fast_cast<const BinaryExpr*>(loop->m_step);
                    if (bin != nullptr ? !assign(bin, frame, eval) : !eval.evaluate(loop->m_step, m_report)) { outcome = Flow::Fail; break; }
                }
            }
            frame.m_scopes.pop_back();
            return outcome;
        }
        if (fast_cast<const BreakStmt*>(stmt) != nullptr) return Flow::Break;
        if (fast_cast<const ContinueStmt*>(stmt) != nullptr) return Flow::Continue;
        if (const auto* conditional = fast_cast<const ConditionalStmt*>(stmt)) {
            // `@if IsFloat<T> { ... } @else { ... }` in a generic `constx fn`: decided by the types its type parameters are bound to
            for (const ConditionalBranch& branch : conditional->m_branches) {
                bool taken = true;
                if (branch.m_constraint != nullptr) {
                    const std::optional<bool> met = holds(branch.m_constraint, eval);
                    if (!met) return Flow::Fail;
                    taken = *met;
                } else if (branch.m_condition != nullptr) {
                    const auto value = eval.evaluate(branch.m_condition, m_report);
                    if (!value) return Flow::Fail;
                    taken = value->truthy();
                }
                if (taken) return exec_block(branch.m_body, frame, eval, result);
            }
            return Flow::Next;
        }
        error(stmt, "this statement is not allowed in a constant evaluation (it can declare variables, assign, use if, while and for, return, break, continue and call constx functions)");
        return Flow::Fail;
    }

    bool eval_call_statement(const CallExpr* call, ConstEvaluator& eval) {
        // a call used as a statement may return nothing
        const FunctionDeclNode* fn = nullptr;
        std::vector<ConstValue> values;
        if (!resolve_call(call, eval, fn, values)) return false;
        return call_resolved(fn, call, values, false);
    }

public:
    /// Finds the function a call names and evaluates its arguments (positional, or labeled with the parameter's name; defaults fill the rest).
    bool resolve_call(const CallExpr* call, const ConstEvaluator& eval, const FunctionDeclNode*& fn, std::vector<ConstValue>& values) {
        fn = nullptr;
        if (eval.m_functions == nullptr) {
            error(call, "a call is not a constant expression here");
            return false;
        }
        std::vector<SymbolID> candidates;   // the names to try, innermost namespace first
        if (const auto* id = fast_cast<const IdentifierExpr*>(call->m_callee)) {
            for (SymbolID ns = eval.m_namespace; ns != INVALID_SYMBOL_ID;) {
                const std::string_view ns_text = StringInterner::get().resolve(ns);
                candidates.push_back(StringInterner::get().intern(std::string(ns_text) + "::" + std::string(StringInterner::get().resolve(id->m_identifier))));
                const size_t cut = ns_text.rfind("::");
                ns = cut == std::string_view::npos ? INVALID_SYMBOL_ID : StringInterner::get().intern(std::string(ns_text.substr(0, cut)));
            }
            candidates.push_back(id->m_identifier);
        } else if (const auto* path = fast_cast<const PathExpr*>(call->m_callee)) {
            const std::string joined = join(path->m_segments, "::", [](SymbolID segment) { return std::string(StringInterner::get().resolve(segment)); });
            candidates.push_back(StringInterner::get().intern(joined));
        } else {
            error(call, "only a named constx function can be called in a constant expression");
            return false;
        }
        for (const SymbolID candidate : candidates) {
            if (const auto found = eval.m_functions->find(candidate); found != eval.m_functions->end()) {
                fn = found->second;
                break;
            }
        }
        if (fn == nullptr) {
            const std::string shown = candidates.empty() ? "?" : std::string(StringInterner::get().resolve(candidates.back()));
            error(call, "'" + shown + "' is not a constx function declared above this point: write 'constx fn " + shown + "(...)' before the constant that calls it");
            return false;
        }
        std::vector<std::optional<ConstValue>> bound(fn->m_params.size());
        size_t positional = 0;
        for (const CallArg& arg : call->m_args) {
            size_t index = positional;
            if (arg.m_label != INVALID_SYMBOL_ID) {
                index = fn->m_params.size();
                for (size_t k = 0; k < fn->m_params.size(); ++k) {
                    if (fn->m_params[k].m_name == arg.m_label) index = k;
                }
                if (index == fn->m_params.size()) {
                    error(call, "'" + std::string(StringInterner::get().resolve(fn->m_name)) + "' has no parameter '" + std::string(StringInterner::get().resolve(arg.m_label)) + "'");
                    return false;
                }
            } else {
                ++positional;
            }
            if (index >= fn->m_params.size() || bound[index]) {
                error(call, "too many arguments for '" + std::string(StringInterner::get().resolve(fn->m_name)) + "'");
                return false;
            }
            const auto value = eval.evaluate(arg.m_expr, m_report);
            if (!value) return false;
            bound[index] = value;
        }
        for (size_t k = 0; k < fn->m_params.size(); ++k) {
            if (!bound[k] && fn->m_params[k].m_default_value != nullptr) bound[k] = eval.evaluate(fn->m_params[k].m_default_value, m_report);
            if (!bound[k]) {
                error(call, "'" + std::string(StringInterner::get().resolve(fn->m_name)) + "' needs the argument '" + std::string(StringInterner::get().resolve(fn->m_params[k].m_name)) + "'");
                return false;
            }
            values.push_back(*bound[k]);
        }
        return true;
    }

    bool call_resolved(const FunctionDeclNode* fn, const CallExpr* site, const std::vector<ConstValue>& values, bool want_value, ConstValue* out = nullptr) {
        const auto result = call(fn, site, values, want_value);
        if (result && out != nullptr) *out = *result;
        return result.has_value();
    }
};

std::optional<ConstValue> ConstEvaluator::eval_call(const CallExpr* call, bool report) const {
    // The outermost call of an evaluation owns the run; the calls inside the functions share it.
    ConstRun own;
    ConstRun* run = m_run;
    if (run == nullptr) {
        run = &own;
        own.m_site = call->m_span;
        volatile char base = 0;
        own.m_stack_base = reinterpret_cast<uintptr_t>(&base);
    }
    ConstEvaluator here(*this);
    here.m_run = run;
    ConstInterpreter interpreter(here, *run, report);
    const FunctionDeclNode* fn = nullptr;
    std::vector<ConstValue> values;
    if (!interpreter.resolve_call(call, here, fn, values)) return std::nullopt;
    ConstValue out;
    if (!interpreter.call_resolved(fn, call, values, true, &out)) return std::nullopt;
    return out;
}

namespace {

void gather_constants(const std::vector<DeclNode*>& declarations, ConstTable& table, ConstFunctions& functions, unsigned pointer_width,
                      bool evaluate_variables) {
    for (const DeclNode* decl : declarations) {
        const auto qualified = [&](SymbolID name) {
            return decl->m_namespace == INVALID_SYMBOL_ID
                       ? name
                       : StringInterner::get().intern(std::string(StringInterner::get().resolve(decl->m_namespace)) + "::" + std::string(StringInterner::get().resolve(name)));
        };
        if (const auto* fn = fast_cast<const FunctionDeclNode*>(decl)) {
            if (fn->m_is_constx && fn->m_owner == INVALID_SYMBOL_ID) functions.emplace(qualified(fn->m_name), fn);
        } else if (const auto* var = fast_cast<const VarDeclNode*>(decl)) {
            if (evaluate_variables && var->m_kind == BindingKind::Constx && var->m_initializer != nullptr) {
                DiagnosticEngine scratch;
                scratch.set_echo(false);
                const ConstEvaluator evaluator(table, scratch, pointer_width, var->m_namespace, &functions);
                if (const auto value = evaluator.evaluate(var->m_initializer, /*report=*/false)) table[qualified(var->m_name)] = with_declared_type(*value, var->m_type, pointer_width);
            }
        } else if (const auto* ns = fast_cast<const NamespaceDeclNode*>(decl)) {
            gather_constants(ns->m_declarations, table, functions, pointer_width, evaluate_variables);
        }
    }
}

} // namespace

ConstEnvironment::ConstEnvironment(const std::vector<const ModuleAST*>& modules, unsigned pointer_width) : m_pointer_width(pointer_width) {
    for (const ModuleAST* module : modules) gather_constants(module->m_declarations, m_table, m_functions, pointer_width, false);   // functions first
    for (int pass = 0; pass < 2; ++pass) {   // a constant may use one declared in a later file: the second pass finds it
        for (const ModuleAST* module : modules) gather_constants(module->m_declarations, m_table, m_functions, pointer_width, true);
    }
}

std::optional<ConstValue> ConstEnvironment::evaluate(const ExprNode* expression, std::string& problem) const {
    DiagnosticEngine scratch;
    scratch.set_echo(false);
    const ConstEvaluator evaluator(m_table, scratch, m_pointer_width, INVALID_SYMBOL_ID, &m_functions);
    auto value = evaluator.evaluate(expression, /*report=*/true);
    if (!value) {
        problem = scratch.diagnostics().empty() ? "is not a constant expression" : scratch.diagnostics().front().m_message;
    }
    return value;
}

EnumValues evaluate_enum_values(const EnumDeclNode& en, const ConstTable& constants, unsigned pointer_width, DiagnosticEngine& diag,
                                SymbolID qualified_namespace) {
    EnumValues out;
    const std::string enum_name(StringInterner::get().resolve(en.m_name));
    const auto problem = [&](const SourceSpan& span, std::string message) { out.m_problems.push_back({span, std::move(message)}); };

    // The type the values must fit: the written one, `i32` otherwise.
    ScalarType type{ScalarType::Kind::Int, 32, true};
    std::string type_name = "i32";
    if (en.m_underlying != nullptr) {
        type = scalar_type_of(en.m_underlying, pointer_width);
        type_name = type_to_string(en.m_underlying);
        if (type.m_kind != ScalarType::Kind::Int) {
            problem(en.m_underlying->m_span, "the underlying type of enum '" + enum_name + "' must be an integer type, found '" + type_name + "'");
            type = {ScalarType::Kind::Int, 64, true};   // keep going with a wide type so the values are still checked
        }
    }

    const ConstEvaluator evaluator(constants, diag, pointer_width, qualified_namespace);
    out.m_unsigned = !type.m_signed;
    ConstValue next = ConstValue::from_int(0);
    bool have_next = true;
    bool past_end = false;   // the previous variant has the largest 64-bit value
    for (size_t i = 0; i < en.m_variants.size(); ++i) {
        const EnumVariant& variant = en.m_variants[i];
        const std::string variant_name(StringInterner::get().resolve(variant.m_name));
        ConstValue value = next;
        bool known = have_next;
        if (variant.m_value != nullptr) {
            if (!variant.m_payload.empty() && en.m_underlying == nullptr) {
                problem(variant.m_span, "variant '" + variant_name + "' carries a payload and has a value: give the enum its underlying type, e.g. 'enum " +
                                            enum_name + ": u8'");
            }
            const auto evaluated = evaluator.evaluate(variant.m_value, /*report=*/false);
            if (!evaluated || evaluated->m_kind != ConstValue::Kind::Int) {
                problem(variant.m_value->m_span, "the value of variant '" + variant_name + "' must be a constant integer");
                known = false;
            } else {
                value = *evaluated;
                known = true;
            }
        } else if (!have_next) {
            known = false;   // follows a variant whose value is unknown: already reported
        } else if (i != 0 && (past_end || !fits(value, type))) {
            problem(variant.m_span, "variant '" + variant_name + "' follows the largest value of '" + type_name + "'; give it an explicit value");
            known = false;
        }
        if (known && !fits(value, type)) {
            problem(variant.m_value != nullptr ? variant.m_value->m_span : variant.m_span,
                    "value " + value.to_string() + " of variant '" + variant_name + "' does not fit in '" + type_name + "'");
            known = false;
        }
        if (known) {
            for (size_t j = 0; j < i; ++j) {
                if (out.m_known[j] && out.m_values[j] == value.m_int) {
                    problem(variant.m_span, "variant '" + variant_name + "' has the value " + value.to_string() + ", which variant '" +
                                                std::string(StringInterner::get().resolve(en.m_variants[j].m_name)) + "' already has");
                    break;
                }
            }
        }
        out.m_values.push_back(known ? value.m_int : 0);
        out.m_known.push_back(known);
        have_next = known;
        if (known) {
            Exact after = Exact::of(value);
            past_end = false;
            const Wide128 one = Wide128::of_unsigned(1);
            if (after.m_negative) after = Exact{!(after.m_magnitude == one), after.m_magnitude - one};
            else {
                after.m_magnitude = after.m_magnitude + one;
                if (after.m_magnitude.m_high != 0) past_end = true;   // past UINT64_MAX: enum values stay within 64 bits
            }
            if (!past_end) next = from_exact(after, {}).value_or(next);
        }
    }
    return out;
}

} // namespace fool
