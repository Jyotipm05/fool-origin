//
// Created by jmbab on 06-11-2026.
//

/**
 * @file TypeChecker.cpp
 * @brief Pass 2 (part 1): declaration consistency, scopes, function bodies and statements.
 */

module;
#include <algorithm>
#include <cctype>
#include <array>
#include <functional>
#include <filesystem>
#include <ranges>
#include <memory>
#include <optional>

#if defined(__MINGW64__) || defined(__GNUC__)
#include <cstddef>
#endif
#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

module fool.sema;

namespace fool {
    namespace {
        std::string_view text_of(const SymbolID id) { return StringInterner::get().resolve(id); }
        std::string name_of(const SymbolID id) { return std::string(text_of(id)); }

        /// A match pattern reduced to what decides coverage: anything (`_`, a name), a variant with the patterns of its payload,
        /// a boolean, one other value or range (never enough to cover a type), or several patterns joined with `|`.
        struct CoverPattern {
            enum class Kind : uint8_t { Any, Variant, Bool, Value, Or };
            Kind m_kind{Kind::Any};
            const EnumDeclNode* m_enum{nullptr};
            size_t m_variant{0};
            bool m_bool{false};
            bool m_number{false};                  ///< Value: an integer or character range m_low..=m_high
            bool m_string{false};                  ///< Value: the string m_text (neither: a value that is not compared, a float)
            int64_t m_low{0};
            int64_t m_high{0};
            std::string m_text;
            std::vector<CoverPattern> m_inside;    ///< Variant: the payload patterns (missing ones are anything); Or: the alternatives

            /// Every value `other` takes is one this pattern takes (both are Value patterns).
            [[nodiscard]] bool contains(const CoverPattern& other) const {
                if (m_number && other.m_number) return m_low <= other.m_low && other.m_high <= m_high;
                return m_string && other.m_string && m_text == other.m_text;
            }
        };
        using CoverRow = std::vector<const CoverPattern*>;
        const CoverPattern ANY_PATTERN{};

        /// Answers two questions about the arms of a match, seen as rows of patterns with one column per value: which value no row
        /// takes, and whether a new row still takes something. The work is bounded: past the limit `gave_up()` is true and the
        /// answers mean nothing, so the caller must not treat the match as proven.
        class CoverSearch {
            // 1. Member variables
            size_t m_budget{4'000'000};
            bool m_gave_up{false};
            static constexpr int MAX_DEPTH = 400;

        public:
            [[nodiscard]] bool gave_up() const { return m_gave_up; }

            /// The first value the rows do not take, one text per column (`Slot::Full(Shape::Empty)`, `_`), or nothing when they
            /// take every value. A column's type is learned from its patterns: a variant names its enum, `true` / `false` a bool.
            std::optional<std::vector<std::string>> uncovered(std::vector<CoverRow> rows, size_t width, int depth = 0) {
                expand(rows);
                if (std::ranges::any_of(rows, takes_all) || !spend(rows, width, depth)) return std::nullopt;
                // columns in which every row takes anything decide nothing
                size_t skipped = 0;
                while (skipped < width && std::ranges::all_of(rows, [&](const CoverRow& row) { return row[skipped]->m_kind == CoverPattern::Kind::Any; })) ++skipped;
                std::vector<std::string> out(skipped, "_");
                if (skipped == width) return out;   // no rows are left
                if (skipped > 0) {
                    for (CoverRow& row : rows) row.erase(row.begin(), row.begin() + static_cast<std::ptrdiff_t>(skipped));
                    expand(rows);
                }
                const size_t rest = width - skipped - 1;
                const auto finish = [&](std::string first, const std::vector<std::string>& missing, size_t from) {
                    out.push_back(std::move(first));
                    out.insert(out.end(), missing.begin() + static_cast<std::ptrdiff_t>(from), missing.end());
                    return out;
                };
                if (const EnumDeclNode* en = column_enum(rows)) {
                    for (size_t v = 0; v < en->m_variants.size(); ++v) {
                        const size_t arity = en->m_variants[v].m_payload.size();
                        const auto missing = uncovered(of_variant(rows, en, v), arity + rest, depth + 1);
                        if (!missing) continue;
                        std::string text = name_of(en->m_name) + "::" + name_of(en->m_variants[v].m_name);
                        if (arity > 0) {
                            text += "(";
                            for (size_t i = 0; i < arity; ++i) text += (i == 0 ? "" : ", ") + (*missing)[i];
                            text += ")";
                        }
                        return finish(std::move(text), *missing, arity);
                    }
                    return std::nullopt;
                }
                if (column_is_bool(rows)) {
                    for (const bool value : {true, false}) {
                        if (const auto missing = uncovered(of_bool(rows, value), rest, depth + 1)) return finish(value ? "true" : "false", *missing, 0);
                    }
                    return std::nullopt;
                }
                if (const auto missing = uncovered(of_other(rows, nullptr), rest, depth + 1)) return finish("_", *missing, 0);
                return std::nullopt;
            }

            /// True when `row` takes a value that none of `rows` takes (also when the search gave up).
            bool useful(std::vector<CoverRow> rows, CoverRow row, int depth = 0) {
                expand(rows);
                if (rows.empty()) return true;
                if (std::ranges::any_of(rows, takes_all)) return false;
                if (row.empty() || !spend(rows, row.size(), depth)) return true;
                size_t skipped = 0;
                while (std::ranges::all_of(rows, [&](const CoverRow& other) { return other[skipped]->m_kind == CoverPattern::Kind::Any; })) ++skipped;
                if (skipped > 0) {
                    for (CoverRow& other : rows) other.erase(other.begin(), other.begin() + static_cast<std::ptrdiff_t>(skipped));
                    row.erase(row.begin(), row.begin() + static_cast<std::ptrdiff_t>(skipped));
                    expand(rows);
                }
                const CoverPattern& first = *row[0];
                const CoverRow tail(row.begin() + 1, row.end());
                const auto with = [&](const CoverPattern* head) {
                    CoverRow next{head};
                    next.insert(next.end(), tail.begin(), tail.end());
                    return next;
                };
                const auto in_variant = [&](const EnumDeclNode* en, size_t v) {
                    std::vector<CoverRow> one = of_variant({row}, en, v);
                    return !one.empty() && useful(of_variant(rows, en, v), std::move(one.front()), depth + 1);
                };
                switch (first.m_kind) {
                    case CoverPattern::Kind::Or:
                        return std::ranges::any_of(first.m_inside, [&](const CoverPattern& one) { return useful(rows, with(&one), depth + 1); });
                    case CoverPattern::Kind::Variant: return in_variant(first.m_enum, first.m_variant);
                    case CoverPattern::Kind::Bool: return useful(of_bool(rows, first.m_bool), tail, depth + 1);
                    case CoverPattern::Kind::Value: return useful(of_other(rows, &first), tail, depth + 1);
                    case CoverPattern::Kind::Any: break;
                }
                if (const EnumDeclNode* en = column_enum(rows)) {
                    for (size_t v = 0; v < en->m_variants.size(); ++v) {
                        if (in_variant(en, v)) return true;
                    }
                    return false;
                }
                if (column_is_bool(rows)) return useful(of_bool(rows, true), tail, depth + 1) || useful(of_bool(rows, false), tail, depth + 1);
                return useful(of_other(rows, nullptr), tail, depth + 1);
            }

        private:
            [[nodiscard]] static bool takes_all(const CoverRow& row) {
                return std::ranges::all_of(row, [](const CoverPattern* pattern) { return pattern->m_kind == CoverPattern::Kind::Any; });
            }

            bool spend(const std::vector<CoverRow>& rows, size_t width, int depth) {
                const size_t cost = (rows.size() + 1) * (width + 1);
                if (m_gave_up || depth > MAX_DEPTH || cost > m_budget) {
                    m_gave_up = true;
                    return false;
                }
                m_budget -= cost;
                return true;
            }

            /// Writes a row whose first pattern is `a | b` as one row for `a` and one for `b`.
            static void expand(std::vector<CoverRow>& rows) {
                const auto is_or = [](const CoverRow& row) { return !row.empty() && row[0]->m_kind == CoverPattern::Kind::Or; };
                while (std::ranges::any_of(rows, is_or)) {
                    std::vector<CoverRow> flat;
                    for (CoverRow& row : rows) {
                        if (!is_or(row)) { flat.push_back(std::move(row)); continue; }
                        for (const CoverPattern& one : row[0]->m_inside) {
                            flat.push_back(row);
                            flat.back()[0] = &one;
                        }
                    }
                    rows = std::move(flat);
                }
            }

            [[nodiscard]] static const EnumDeclNode* column_enum(const std::vector<CoverRow>& rows) {
                const auto found = std::ranges::find_if(rows, [](const CoverRow& row) { return row[0]->m_kind == CoverPattern::Kind::Variant; });
                return found == rows.end() ? nullptr : (*found)[0]->m_enum;
            }

            [[nodiscard]] static bool column_is_bool(const std::vector<CoverRow>& rows) {
                return std::ranges::any_of(rows, [](const CoverRow& row) { return row[0]->m_kind == CoverPattern::Kind::Bool; });
            }

            /// The rows that can take variant `v`, with the payload's columns in place of the first one.
            [[nodiscard]] static std::vector<CoverRow> of_variant(const std::vector<CoverRow>& rows, const EnumDeclNode* en, size_t v) {
                const size_t arity = en->m_variants[v].m_payload.size();
                std::vector<CoverRow> out;
                for (const CoverRow& row : rows) {
                    CoverRow next;
                    if (row[0]->m_kind == CoverPattern::Kind::Any) {
                        next.assign(arity, &ANY_PATTERN);
                    } else if (row[0]->m_kind == CoverPattern::Kind::Variant && row[0]->m_enum == en && row[0]->m_variant == v) {
                        for (size_t i = 0; i < arity; ++i) next.push_back(i < row[0]->m_inside.size() ? &row[0]->m_inside[i] : &ANY_PATTERN);
                    } else {
                        continue;
                    }
                    next.insert(next.end(), row.begin() + 1, row.end());
                    out.push_back(std::move(next));
                }
                return out;
            }

            [[nodiscard]] static std::vector<CoverRow> of_bool(const std::vector<CoverRow>& rows, bool value) {
                std::vector<CoverRow> out;
                for (const CoverRow& row : rows) {
                    if (row[0]->m_kind == CoverPattern::Kind::Any || (row[0]->m_kind == CoverPattern::Kind::Bool && row[0]->m_bool == value)) out.emplace_back(row.begin() + 1, row.end());
                }
                return out;
            }

            /// Numbers and strings: the rows that take everything `value` takes (null: a value no pattern of the column names).
            [[nodiscard]] static std::vector<CoverRow> of_other(const std::vector<CoverRow>& rows, const CoverPattern* value) {
                std::vector<CoverRow> out;
                for (const CoverRow& row : rows) {
                    if (row[0]->m_kind == CoverPattern::Kind::Any || (value != nullptr && row[0]->m_kind == CoverPattern::Kind::Value && row[0]->contains(*value))) out.emplace_back(row.begin() + 1, row.end());
                }
                return out;
            }
        };

        /// The integer or character of a pattern literal (`3`, `-3`, `'a'`), or nothing.
        std::optional<int64_t> pattern_number(const ExprNode* expr) {
            if (const auto* literal = fast_cast<const IntegerLiteralExpr*>(expr)) return literal->m_value;
            if (const auto* negated = fast_cast<const UnaryExpr*>(expr); negated != nullptr && negated->m_op == TokenKind::Minus) {
                if (const auto* literal = fast_cast<const IntegerLiteralExpr*>(negated->m_operand)) return static_cast<int64_t>(-static_cast<uint64_t>(literal->m_value));
            }
            return std::nullopt;
        }

        CoverPattern cover_value(const MatchAlternative& alternative) {
            CoverPattern out;
            if (alternative.m_high == nullptr) {
                if (const auto* flag = fast_cast<const BooleanLiteralExpr*>(alternative.m_low)) {
                    out.m_kind = CoverPattern::Kind::Bool;
                    out.m_bool = flag->m_value;
                    return out;
                }
                if (const auto* text = fast_cast<const StringLiteralExpr*>(alternative.m_low)) {
                    out.m_string = true;
                    out.m_text = std::string(text->m_value);
                }
            }
            out.m_kind = CoverPattern::Kind::Value;
            const std::optional<int64_t> low = pattern_number(alternative.m_low);
            const std::optional<int64_t> high = alternative.m_high == nullptr ? low : pattern_number(alternative.m_high);
            const bool open_end = alternative.m_high != nullptr && !alternative.m_inclusive;
            if (low && high && (open_end ? *low < *high : *low <= *high)) {
                out.m_number = true;
                out.m_low = *low;
                out.m_high = open_end ? *high - 1 : *high;
            }
            return out;
        }

        /// The first name a pattern binds to a payload value, or null.
        const MatchBinding* first_payload_name(const MatchArm& pattern) {
            for (const MatchBinding& binding : pattern.m_bindings) {
                if (binding.m_nested == nullptr) {
                    if (!binding.m_ignored) return &binding;
                } else if (const MatchBinding* inside = first_payload_name(*binding.m_nested)) {
                    return inside;
                }
            }
            return nullptr;
        }

        /// The built-in scalar type names (`void` included).
        bool is_primitive_type_name(const std::string_view name) {
            constexpr std::array<std::string_view, 18> names{"bool", "void", "i8", "i16", "i32", "i64", "i128", "isize",
                                                            "u8", "u16", "u32", "u64", "u128", "usize", "f32", "f64", "char8", "char"};
            return std::ranges::find(names, name) != names.end();
        }

        /// Name of the class/struct a type designates, looking through references and pointers.
        SymbolID nominal_name(const TypeNode *type) {
            if (type == nullptr) return INVALID_SYMBOL_ID;
            switch (type->m_kind) {
                case TypeNodeKind::Path:
                    return type->m_path.empty() ? INVALID_SYMBOL_ID : type->m_path.back();
                case TypeNodeKind::Pointer:
                case TypeNodeKind::Reference:
                case TypeNodeKind::Optional:
                    return nominal_name(type->m_inner);
                case TypeNodeKind::Never:
                case TypeNodeKind::Function:
                case TypeNodeKind::Array:
                case TypeNodeKind::Tuple:
                case TypeNodeKind::TypeOf:
                case TypeNodeKind::Intrinsic:
                    return INVALID_SYMBOL_ID;
            }
            return INVALID_SYMBOL_ID;
        }

        std::string receiver_text(const ReceiverKind kind) {
            switch (kind) {
                case ReceiverKind::None: return "";
                case ReceiverKind::ByValue: return "this self";
                case ReceiverKind::ByConstRef: return "this &const self";
                case ReceiverKind::ByMutRef: return "this &self";
                case ReceiverKind::Inherited: return "(receiver of the declaration)";
                case ReceiverKind::Deduced: return "this &auto self";
            }
            return "";
        }

        /// Signature text used to compare an interface declaration with its definition.
        std::string signature_of(const FunctionDeclNode *fn) {
            std::string sig = fn->m_is_async ? "async " : "";
            sig += "(" + receiver_text(fn->m_receiver.m_kind);   // `(this &self, x: i32) -> void`
            for (size_t i = 0; i < fn->m_params.size(); ++i) {
                if (i != 0 || fn->m_receiver.m_kind != ReceiverKind::None) sig += ", ";
                sig += name_of(fn->m_params[i].m_name) + ": " + type_to_string(fn->m_params[i].m_type);
            }
            sig += ") -> " + type_to_string(fn->m_return_type);
            return sig;
        }

        std::string qualified_name(const FunctionDeclNode *fn) {
            if (fn->m_owner == INVALID_SYMBOL_ID) return name_of(fn->m_name);
            return name_of(fn->m_owner) + "::" + name_of(fn->m_name);
        }

        bool has_attribute(const DeclNode *decl, const std::string_view name) {
            for (const AttributeNode &attr: decl->m_attributes) {
                if (text_of(attr.m_name) == name) return true;
            }
            return false;
        }

        void use_file(DiagnosticEngine &diag, const DeclNode *decl) {
            if (decl != nullptr && !decl->m_file.empty()) diag.set_current_file(std::string(decl->m_file));
        }

        /// A type as written, with the names of `substitution` replaced: how an interface's signature reads for one class.
        std::string render_type(const TypeNode *type, const std::unordered_map<SymbolID, std::string> &substitution) {
            if (type == nullptr) return "()";
            std::string out;
            switch (type->m_kind) {
                case TypeNodeKind::Path: {
                    if (type->m_path.size() == 1 && type->m_generic_args.empty()) {
                        if (const auto found = substitution.find(type->m_path[0]); found != substitution.end()) return found->second;
                    }
                    for (const SymbolID segment: type->m_path) out += (out.empty() ? "" : "::") + std::string(StringInterner::get().resolve(segment));
                    if (!type->m_generic_args.empty()) {
                        out += "<";
                        for (size_t k = 0; k < type->m_generic_args.size(); ++k) {
                            out += (k == 0 ? "" : ", ") + render_type(type->m_generic_args[k].m_type, substitution);
                        }
                        out += ">";
                    }
                    return out;
                }
                case TypeNodeKind::Pointer: return std::string(type->m_is_const ? "*const " : "*") + render_type(type->m_inner, substitution);
                case TypeNodeKind::Reference: return std::string(type->m_is_const ? "&const " : "&") + render_type(type->m_inner, substitution);
                case TypeNodeKind::Optional: return render_type(type->m_inner, substitution) + "?";
                case TypeNodeKind::Never: return "!";
                case TypeNodeKind::TypeOf:
                case TypeNodeKind::Intrinsic: return type_to_string(type);
                case TypeNodeKind::Function: {
                    out = "fn(";
                    for (size_t k = 0; k < type->m_param_types.size(); ++k) out += (k == 0 ? "" : ", ") + render_type(type->m_param_types[k], substitution);
                    return out + ") -> " + render_type(type->m_inner, substitution);
                }
                case TypeNodeKind::Array:
                    return "[" + render_type(type->m_inner, substitution) + "; " + std::to_string(type->m_array_length) + "]";
                case TypeNodeKind::Tuple: {
                    out = type->m_is_const ? "@c(" : "(";
                    for (size_t k = 0; k < type->m_param_types.size(); ++k) out += (k == 0 ? "" : ", ") + render_type(type->m_param_types[k], substitution);
                    return out + (type->m_param_types.size() == 1 ? ",)" : ")");
                }
            }
            return out;
        }

        /// `Ok(T)` of a generic enum holds nothing where `T` is `void` (`void!E`), so `Result::Ok()` may be written: the instance decides.
        bool may_be_empty(const EnumDeclNode *en, const EnumVariant *variant) {
            return std::ranges::all_of(variant->m_payload, [en](const TypeNode *payload) {
                return payload != nullptr && payload->m_kind == TypeNodeKind::Path && payload->m_path.size() == 1 &&
                       std::ranges::any_of(en->m_type_params, [payload](const GenericParam &p) { return p.m_name == payload->m_path[0]; });
            });
        }

        std::string receiver_words(const ReceiverKind kind) {
            const std::string text = receiver_text(kind);
            return text.empty() ? "no receiver" : "'" + text + "'";
        }
    } // namespace

    // ---------------------------------------------------------------------------------------------
    // Visibility
    // ---------------------------------------------------------------------------------------------

    void TypeCheckerPass2::check_access(const DeclNode *decl, const SourceSpan span, const std::string_view what,
                                        const std::string &name) const {
        if (m_pass0.is_accessible(decl, m_diag.current_file())) return;
        const std::string file = std::filesystem::path(std::string(decl->m_file)).filename().string();
        const std::string module = name_of(decl->m_module).substr(0, name_of(decl->m_module).find('['));
        if (m_pass0.is_package_visible(decl)) {
            m_diag.error(span, "T0018", std::string(what) + " '" + name + "' is visible only in its package (it is written `pkg`); declare it `pub` to use it from another package");
            note_declared_here(decl->m_file, decl->m_span, name, "`pkg`");
        } else if (m_pass0.is_module_visible(decl)) {
            m_diag.error(span, "T0018", std::string(what) + " '" + name + "' is visible only in its module '" + module +
                               "' (it is written `mod`); declare it `pkg` or `pub` to use it from another module");
            note_declared_here(decl->m_file, decl->m_span, name, "`mod`");
        } else {
            m_diag.error(span, "T0018", std::string(what) + " '" + name + "' is private to '" + file +
                               "'; declare it `pub` to use it from another file (or `mod` for this module, `pkg` for this package)");
            // `pub` goes first in the declaration; with attributes before it (`@inline fn`), where is left to the writer, and the
            // standard library is not changed from a program
            if (decl->m_attributes.empty() && !decl->m_file.empty() && !name_of(decl->m_module).starts_with("std:")) {
                m_diag.fix("declare '" + name + "' `pub`", {FixEdit::insert(decl->m_span.m_start, "pub ", std::string(decl->m_file))});
            }
            note_declared_here(decl->m_file, decl->m_span, name);
        }
    }

    /// A note at the private declaration, which lives in another file than the one being checked.
    void TypeCheckerPass2::note_declared_here(const std::string_view file, const SourceSpan span, const std::string &name,
                                              const std::string_view how) const {
        const std::string viewing = m_diag.current_file();
        m_diag.set_current_file(std::string(file));
        m_diag.note(span, "'" + name + "' is declared here " + std::string(how));
        m_diag.set_current_file(viewing);
    }

    void TypeCheckerPass2::check_type_access(const TypeNode *type, const SourceSpan span, const ClassDeclNode *generics_of) const {
        if (type == nullptr) return;
        switch (type->m_kind) {
            case TypeNodeKind::Path: {
                if (type->m_path.empty()) return;
                const SymbolID name = type->m_path.back();
                // A path resolved where it was written (an expanded `type` alias, `geo::Cell`) is found in that module.
                const DeclNode *decl = type->m_decl_module != INVALID_SYMBOL_ID ? m_pass0.find_class(name, type->m_decl_module) : m_pass0.find_class(name);
                if (decl == nullptr) decl = type->m_decl_module != INVALID_SYMBOL_ID ? m_pass0.find_enum(name, type->m_decl_module) : m_pass0.find_enum(name);
                if (decl == nullptr) decl = m_pass0.find_interface(name);
                if (decl == nullptr) decl = m_pass0.find_ruleset(name);
                if (decl == nullptr) decl = m_pass0.find_blueprint(name);
                const bool is_parameter = is_generic_parameter(name) ||
                                          (generics_of != nullptr && std::ranges::any_of(generics_of->m_type_params, [name](const GenericParam &param) {
                                              return param.m_name == name;
                                          }));
                if (decl != nullptr && !is_parameter) check_access(decl, span, "type", name_of(name));
                // With every module loaded, a type that is nothing at all is an error (before, it surfaced as a failure to lower).
                if (m_strict_types && decl == nullptr && !is_parameter && type->m_path.size() == 1 && text_of(name) == "f128") {
                    m_diag.error(span, "T0019", "'f128' is reserved for a 128-bit float, which Fool does not have yet: use 'f64'");
                } else if (m_strict_types && decl == nullptr && !is_parameter && type->m_path.size() == 1 && !is_primitive_type_name(text_of(name)) &&
                    m_pass0.find_type_alias(name) == nullptr) {   // an alias that did not expand was reported where it was resolved
                    m_diag.error(span, "T0019", "unknown type '" + name_of(name) + "'");
                }
                for (const GenericArg &arg: type->m_generic_args) check_type_access(arg.m_type, span, generics_of);
                return;
            }
            case TypeNodeKind::Pointer:
            case TypeNodeKind::Reference:
            case TypeNodeKind::Optional:
                check_type_access(type->m_inner, span, generics_of);
                return;
            case TypeNodeKind::Function:
                for (const TypeNode *param: type->m_param_types) check_type_access(param, span, generics_of);
                check_type_access(type->m_inner, span, generics_of);
                if (type->m_is_const) {
                    // `@extern("C") fn(...)`: what C passes the same way Fool does (integers, floats, pointers), nothing by value
                    using Kind = StaticType::Kind;
                    const auto c_passable = [](const StaticType &t, bool result) {
                        if (!t.known()) return true;   // a type parameter: settled per instance
                        if (t.m_kind == Kind::Int || t.m_kind == Kind::Float || t.m_kind == Kind::Pointer || t.m_kind == Kind::Reference) return true;
                        if (t.m_kind == Kind::Function) return t.m_const;
                        if (t.m_kind == Kind::Optional && t.m_pointee) return t.m_pointee->m_kind == Kind::Pointer || (t.m_pointee->m_kind == Kind::Function && t.m_pointee->m_const);
                        return result && t.m_kind == Kind::Void;
                    };
                    for (const TypeNode *param: type->m_param_types) {
                        if (const StaticType t = static_type_of(param); !c_passable(t, false)) {
                            m_diag.error(param->m_span, "T0019", "a C function pointer takes integers, floats and pointers; '" + describe(t) + "' is not one" +
                                                        (t.m_kind == Kind::Bool ? " (C's bool may differ: use 'i32' or 'u8')" : " (pass a pointer to it)"));
                        }
                    }
                    StaticType result;
                    result.m_kind = Kind::Void;
                    if (type->m_inner != nullptr) result = static_type_of(type->m_inner);
                    if (!c_passable(result, true)) {
                        m_diag.error(type->m_inner->m_span, "T0019", "a C function pointer returns an integer, a float, a pointer or nothing; '" + describe(result) + "' is not one");
                    }
                }
                return;
            case TypeNodeKind::Tuple:
                for (const TypeNode *element: type->m_param_types) check_type_access(element, span, generics_of);
                return;
            case TypeNodeKind::Array:
                check_type_access(type->m_inner, span, generics_of);
                return;
            case TypeNodeKind::Never:
            case TypeNodeKind::TypeOf:   // its expression is checked with the names in scope (check_type_expressions)
                return;
            case TypeNodeKind::Intrinsic:
                for (const GenericArg &arg: type->m_generic_args) check_type_access(arg.m_type, span, generics_of);
                return;
        }
    }

    std::optional<bool> TypeCheckerPass2::place_is_const(const ExprNode *expr) {
        if (const auto *id = fast_cast<const IdentifierExpr *>(expr)) {
            const SymbolBinding *binding = lookup(id->m_identifier);
            if (binding == nullptr) return std::nullopt;
            return binding->m_binding_kind != BindingKind::Mutable;
        }
        const ExprNode *base = nullptr;
        if (const auto *member = fast_cast<const MemberExpr *>(expr)) base = member->m_object;
        else if (const auto *index = fast_cast<const IndexExpr *>(expr)) base = index->m_base;
        else if (const auto *unary = fast_cast<const UnaryExpr *>(expr); unary != nullptr && unary->m_op == TokenKind::Star) {
            const StaticType view = infer_type(unary->m_operand);
            return view.m_const;
        } else {
            return std::nullopt;
        }
        const StaticType base_type = infer_type(base);
        if (base_type.m_kind == StaticType::Kind::Pointer || base_type.m_kind == StaticType::Kind::Reference) return base_type.m_const;
        return place_is_const(base);
    }

    void TypeCheckerPass2::check_type_expressions(const TypeNode *type) {
        if (type == nullptr) return;
        if (type->m_kind == TypeNodeKind::Path && type->m_expr != nullptr) {
            // `Ts[0]`: one type of a type pack of this function; here it is the pack's type, with its bound
            bool pack = false;
            if (m_current_fn != nullptr && type->m_path.size() == 1) {
                for (const GenericParam &param: m_current_fn->m_type_params) pack = pack || (param.m_pack && param.m_name == type->m_path.front());
            }
            const std::string name = type->m_path.empty() ? std::string() : name_of(type->m_path.back());
            if (!pack) {
                m_diag.error(type->m_span, "T0082", "only a type pack of the function ('Ts...') is indexed, and '" + name + "' is not one: an array type is written '[" + name + "; N]'");
            } else {
                check_pack_index(type->m_expr, name);
            }
        }
        if (type->m_kind == TypeNodeKind::TypeOf) {
            ++m_unevaluated;
            check_expression(type->m_expr);
            StaticType result = infer_type(type->m_expr);
            const std::optional<bool> place = type->m_keep_ref ? place_is_const(type->m_expr) : std::nullopt;
            --m_unevaluated;
            if (result.m_literal || result.m_kind == StaticType::Kind::Unknown) {
                m_computed_types.erase(type);   // a literal's type is decided by its context; unknown: after instantiation
                return;
            }
            if (!type->m_keep_ref) {
                if (result.m_kind == StaticType::Kind::Reference && result.m_pointee) result = StaticType(*result.m_pointee);
            } else if (result.m_kind != StaticType::Kind::Reference && place.has_value()) {
                StaticType reference;
                reference.m_kind = StaticType::Kind::Reference;
                reference.m_const = *place;
                reference.m_pointee = std::make_shared<StaticType>(result);
                result = reference;
            }
            m_computed_types[type] = result;
            return;
        }
        for (const GenericArg &arg: type->m_generic_args) {
            check_type_expressions(arg.m_type);
            if (arg.m_value != nullptr && type->m_kind == TypeNodeKind::Intrinsic) {   // the condition of `@if_type<(cond), A, B>`
                check_expression(arg.m_value);
                const StaticType condition = infer_type(arg.m_value);
                if (condition.m_kind != StaticType::Kind::Unknown && condition.m_kind != StaticType::Kind::Bool) {
                    m_diag.error(arg.m_value->m_span, "T0020", "the condition of '@if_type' must be a 'bool' constant, not '" + describe(condition) + "'");
                }
            }
        }
        check_type_expressions(type->m_inner);
        for (const TypeNode *param: type->m_param_types) check_type_expressions(param);
    }

    bool TypeCheckerPass2::sees_private_members(const ClassDeclNode *cls) const {
        // A private member (a class's without `pub`, a struct's written `priv`) is usable in the type's file unit (its `.fo`, `.fl` and
        // `.fex`). `pub` on the type itself does not change that, unlike `pub namespace`.
        if (cls == nullptr || cls->m_file.empty() || is_own_code(cls)) return true;
        const std::string viewing = m_diag.current_file();
        if (viewing.empty() || unit_key(cls->m_file) == unit_key(viewing)) return true;
        return false;
    }

    std::string TypeCheckerPass2::private_member_advice(const ClassDeclNode *cls, const std::string_view use) const {
        const std::string file = std::filesystem::path(std::string(cls->m_file)).filename().string();
        return " is private to '" + file + "'; " + (cls->m_is_struct ? "remove `priv`" : std::string("declare it `pub` inside the class")) +
               " (or `mod` for this module, `pkg` for its package), or share it through a `pkg interface`, to " + std::string(use) + " it here";
    }

    namespace {
        /// "class 'Shape'", "struct 'Point'", "enum 'Kind'": how a message names a type declaration.
        std::string type_words(const DeclNode *type) {
            if (const auto *cls = fast_cast<const ClassDeclNode *>(type)) return std::string(cls->m_is_struct ? "struct" : "class") + " '" + name_of(cls->m_name) + "'";
            if (const auto *en = fast_cast<const EnumDeclNode *>(type)) return "enum '" + name_of(en->m_name) + "'";
            return "type";
        }

        /// The bare name of a class, struct or enum declaration.
        std::string type_name(const DeclNode *type) {
            if (const auto *cls = fast_cast<const ClassDeclNode *>(type)) return name_of(cls->m_name);
            if (const auto *en = fast_cast<const EnumDeclNode *>(type)) return name_of(en->m_name);
            return {};
        }
    } // namespace

    bool TypeCheckerPass2::is_limited_by_type(const DeclNode *type) const {
        // `pkg class` and `mod class` (and a class without a mark, which is private to its unit): where the type cannot be used, neither
        // can its `pub` members, even when a `pub` function hands out a value of it. Enums follow the same rule.
        const std::string viewing = m_diag.current_file();
        return type != nullptr && !viewing.empty() && !m_pass0.is_accessible(type, viewing);
    }

    std::string TypeCheckerPass2::type_limit_words(const DeclNode *type) const {
        const std::string what = type_words(type);
        if (m_pass0.is_package_visible(type)) return "visible only in its package, because the " + what + " is written `pkg`";
        if (m_pass0.is_module_visible(type)) {
            return "visible only in its module '" + name_of(type->m_module).substr(0, name_of(type->m_module).find('[')) + "', because the " + what +
                   " is written `mod`";
        }
        return "private to '" + std::filesystem::path(std::string(type->m_file)).filename().string() + "', because the " + what + " is not `pub`";
    }

    std::string TypeCheckerPass2::type_limit_mark(const DeclNode *type) const {
        return m_pass0.is_package_visible(type) ? "`pkg`" : m_pass0.is_module_visible(type) ? "`mod`" : "without `pub`";
    }

    bool TypeCheckerPass2::check_method_ceiling(const FunctionDeclNode *method, const DeclNode *type, const std::string &method_name,
                                                const SourceSpan span) const {
        // A member is never more visible than its type.
        if (is_limited_by_type(type)) {
            m_diag.error(span, "T0021", "method '" + method_name + "' is " + type_limit_words(type) + ": a member is never more visible than its type");
            note_declared_here(type->m_file, type->m_span, type_name(type), type_limit_mark(type));
            return true;
        }
        return false;
    }

    void TypeCheckerPass2::check_field_access(const ClassDeclNode *cls, const ParameterDecl &field,
                                              const SourceSpan span) const {
        if (cls->m_file.empty() || is_own_code(cls)) return;
        const std::string head = "field '" + name_of(field.m_name) + "' of '" + name_of(cls->m_name) + "'";
        if (field.m_is_pub) {
            if (!is_limited_by_type(cls)) return;
            m_diag.error(span, "T0022", head + " is " + type_limit_words(cls) + ": a member is never more visible than its type");
            note_declared_here(cls->m_file, cls->m_span, type_name(cls), type_limit_mark(cls));
            return;
        }
        if (name_of(field.m_name) == "super") {   // the base: only the type's own code, whatever the file
            m_diag.error(span, "T0022", head + " is private to " + (cls->m_is_struct ? "struct" : "class") + " '" + name_of(cls->m_name) +
                               "': outside its own code the base is reached only by converting to the base type");
            return;
        }
        if (sees_private_members(cls)) return;
        if (field.m_is_mod && m_pass0.is_own_module(cls->m_module)) return;
        if (field.m_is_pkg && m_pass0.is_own_package(cls->m_module)) return;
        if (field.m_is_pkg) {
            m_diag.error(span, "T0022", head + " is visible only in its package (it is written `pkg`)");
        } else if (field.m_is_mod) {
            m_diag.error(span, "T0022", head + " is visible only in its module '" + name_of(cls->m_module).substr(0, name_of(cls->m_module).find('[')) + "' (it is written `mod`)");
        } else {
            m_diag.error(span, "T0022", head + private_member_advice(cls, "use"));
        }
        note_declared_here(cls->m_file, field.m_span, name_of(field.m_name),
                           field.m_is_pkg ? "`pkg`" : field.m_is_mod ? "`mod`" : cls->m_is_struct ? "`priv`" : "without `pub`");
    }

    void TypeCheckerPass2::check_method_access(const FunctionDeclNode *method, const SymbolID owner,
                                               const SourceSpan span) const {
        // Methods written in a class body are public only with `pub`; those of an interface or blueprint follow it.
        if (m_pass0.find_interface(owner) != nullptr || m_pass0.find_blueprint(owner) != nullptr) return;
        const std::string method_name = name_of(owner) + "::" + name_of(method->m_name);
        const ClassDeclNode *cls = m_pass0.find_class(owner, method->m_module);
        if (cls == nullptr) {
            check_access(method, span, "method", method_name);
            return;
        }
        // Like a field: without `pub` a method is private to its class's file unit.
        if (method->m_file.empty() || sees_private_members(cls)) return;
        if (check_method_ceiling(method, cls, method_name, span)) return;
        if (m_pass0.is_public(method)) return;
        // `mod` is written on the declaration in the class body; an `impl` definition of it follows it.
        const bool is_mod = method->m_is_mod || std::ranges::any_of(cls->m_methods, [&](const FunctionDeclNode *declared) {
            return declared->m_name == method->m_name && declared->m_is_mod;
        });
        if (is_mod && m_pass0.is_own_module(cls->m_module)) return;
        const bool is_pkg = method->m_is_pkg || std::ranges::any_of(cls->m_methods, [&](const FunctionDeclNode *declared) {
            return declared->m_name == method->m_name && declared->m_is_pkg;
        });
        if (is_pkg && m_pass0.is_own_package(cls->m_module)) return;
        const std::string &name = method_name;
        if (is_pkg) {
            m_diag.error(span, "T0023", "method '" + name + "' is visible only in its package (it is written `pkg`)");
        } else if (is_mod) {
            m_diag.error(span, "T0023", "method '" + name + "' is visible only in its module '" + name_of(cls->m_module).substr(0, name_of(cls->m_module).find('[')) + "' (it is written `mod`)");
        } else {
            m_diag.error(span, "T0023", "method '" + name + "'" + private_member_advice(cls, "call"));
        }
        note_declared_here(method->m_file, method->m_span, name, is_pkg ? "`pkg`" : is_mod ? "`mod`" : cls->m_is_struct ? "`priv`" : "without `pub`");
    }

    bool TypeCheckerPass2::sees_field(const ClassDeclNode *cls, const ParameterDecl &field) const {
        if (cls->m_file.empty() || is_own_code(cls)) return true;
        if (field.m_is_pub) return !is_limited_by_type(cls);
        if (name_of(field.m_name) == "super") return false;
        if (sees_private_members(cls)) return true;
        return (field.m_is_mod && m_pass0.is_own_module(cls->m_module)) || (field.m_is_pkg && m_pass0.is_own_package(cls->m_module));
    }

    bool TypeCheckerPass2::fields_by_braces(const ClassDeclNode *cls) const {
        if (is_own_code(cls)) return true;
        const bool has_ctor = std::ranges::any_of(cls->m_methods, [](const FunctionDeclNode *method) { return method->m_is_ctor; });
        if (!has_ctor) return true;
        if (!cls->m_fields_ctor) return false;
        if (cls->m_file.empty() || cls->m_fields_pub) return true;
        if (sees_private_members(cls)) return true;
        return (cls->m_fields_mod && m_pass0.is_own_module(cls->m_module)) || (cls->m_fields_pkg && m_pass0.is_own_package(cls->m_module));
    }

    bool TypeCheckerPass2::is_own_code(const ClassDeclNode *cls) const {
        if (cls == nullptr) return false;
        if (m_member_owner == cls || m_current_owner == cls) return true;
        const FunctionDeclNode *fn = m_member_fn != nullptr ? m_member_fn : m_current_fn;
        return fn != nullptr && fn->m_owner != INVALID_SYMBOL_ID && fn->m_owner == cls->m_name;
    }

    bool TypeCheckerPass2::is_known_name(const SymbolID name) const {
        return m_pass0.is_known_global(name) || m_pass0.find_global_from(m_namespace, name) != nullptr ||
               m_pass0.find_function_from(m_namespace, name) != nullptr || !m_pass0.overloads_from(m_namespace, name).empty();
    }

    std::vector<SymbolID> TypeCheckerPass2::path_segments(const PathExpr *path) const {
        return {path->m_segments.begin(), path->m_segments.end()};
    }

    TypeCheckerPass2::TypeCheckerPass2(SymbolTablePass0 &pass0, DiagnosticEngine &diag)
        : m_pass0(pass0), m_diag(diag) {
    }

    // ---------------------------------------------------------------------------------------------
    // Scopes
    // ---------------------------------------------------------------------------------------------

    void TypeCheckerPass2::push_scope() {
        m_scopes.emplace_back();
        m_unresolved.emplace_back();
        m_narrow_marks.push_back(m_narrow_log.size());
    }

    void TypeCheckerPass2::pop_scope() {
        // Narrowing established inside the scope ends with it (before its bindings go away, so the names still resolve).
        unnarrow_to(m_narrow_marks.back());
        m_narrow_marks.pop_back();
        m_scopes.pop_back();
        // A name still unresolved when its scope ends may be declared later in the scope around it.
        std::vector<UnresolvedUse> leftover = std::move(m_unresolved.back());
        m_unresolved.pop_back();
        if (!m_unresolved.empty()) std::ranges::move(leftover, std::back_inserter(m_unresolved.back()));
        else report_undeclared(leftover);   // the outermost scope of a lambda's body: nothing around it can declare them
    }

    void TypeCheckerPass2::report_undeclared(std::vector<UnresolvedUse>& uses) {
        if (m_strict_names) {
            for (const UnresolvedUse& use : uses) report_undeclared_name(use.m_name, use.m_span, use.m_close);
        }
        uses.clear();
    }

    void TypeCheckerPass2::report_undeclared_name(const SymbolID name, const SourceSpan span, const SymbolID close) const {
        const std::string written = name_of(name);
        if (close == INVALID_SYMBOL_ID) {
            m_diag.error(span, "T0051", "use of undeclared identifier '" + written + "'");
            return;
        }
        const std::string meant = name_of(close);
        m_diag.error(span, "T0051", "use of undeclared identifier '" + written + "' (did you mean '" + meant + "'?)");
        if (span.m_end.m_offset - span.m_start.m_offset == written.size()) m_diag.fix("write '" + meant + "'", {FixEdit::replace(span, written, meant)});
    }

    namespace {
        /// Edits from `a` to `b` (insert, remove, change, or swap two neighbours), stopping early once it passes `limit`.
        size_t spelling_distance(const std::string_view a, const std::string_view b, const size_t limit) {
            if ((a.size() > b.size() ? a.size() - b.size() : b.size() - a.size()) > limit) return limit + 1;
            std::vector<size_t> before(b.size() + 1), row(b.size() + 1), next(b.size() + 1);
            for (size_t j = 0; j <= b.size(); ++j) row[j] = j;
            for (size_t i = 1; i <= a.size(); ++i) {
                next[0] = i;
                size_t best = next[0];
                for (size_t j = 1; j <= b.size(); ++j) {
                    const bool same = a[i - 1] == b[j - 1];
                    next[j] = std::min({row[j] + 1, next[j - 1] + 1, row[j - 1] + (same ? 0 : 1)});
                    if (i > 1 && j > 1 && a[i - 1] == b[j - 2] && a[i - 2] == b[j - 1]) next[j] = std::min(next[j], before[j - 2] + 1);
                    best = std::min(best, next[j]);
                }
                if (best > limit) return limit + 1;
                before = row;
                row = next;
            }
            return row[b.size()];
        }

        std::string lowered(std::string_view text) {
            std::string out(text);
            for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return out;
        }
    } // namespace

    SymbolID TypeCheckerPass2::close_name(const SymbolID name) const {
        const std::string written = name_of(name);
        if (written.size() < 2) return INVALID_SYMBOL_ID;   // `x` is close to every one-letter name
        const size_t limit = written.size() <= 4 ? 1 : 2;
        SymbolID best = INVALID_SYMBOL_ID;
        size_t best_distance = limit + 1;
        bool tied = false;
        const auto consider = [&](const SymbolID candidate) {
            if (candidate == name || candidate == INVALID_SYMBOL_ID || candidate == best) return;
            const std::string text = name_of(candidate);
            if (text.empty() || text.find_first_of("#<( ") != std::string::npos) return;   // made-up names: `args#0`, `f(i32)`
            // another case only (`count` for `Count`) is the closest there is
            const size_t distance = lowered(text) == lowered(written) ? 0 : spelling_distance(written, text, limit);
            if (distance > limit) return;
            if (distance < best_distance) {
                best = candidate;
                best_distance = distance;
                tied = false;
            } else if (distance == best_distance) {
                tied = true;
            }
        };
        for (const std::vector<SymbolBinding>& scope : m_scopes) {
            for (const SymbolBinding& binding : scope) consider(binding.m_name);
        }
        for (const SymbolID candidate : m_pass0.value_names()) consider(candidate);
        return tied ? INVALID_SYMBOL_ID : best;
    }

    SymbolBinding *TypeCheckerPass2::lookup(const SymbolID name) {
        for (auto scope = m_scopes.rbegin(); scope != m_scopes.rend(); ++scope) {
            for (auto binding = scope->rbegin(); binding != scope->rend(); ++binding) {
                if (binding->m_name == name) return &*binding;
            }
        }
        return nullptr;
    }

    SymbolBinding *TypeCheckerPass2::lookup_in_current_scope(const SymbolID name) {
        if (m_scopes.empty()) return nullptr;
        for (auto &binding: m_scopes.back()) {
            if (binding.m_name == name) return &binding;
        }
        return nullptr;
    }

    /// `--warn-shadow`: the declaration is about to enter the innermost scope; report what it hides.
    void TypeCheckerPass2::warn_if_shadowing(const SymbolBinding &binding) const {
        // Outer local scopes, innermost first (the scope the binding goes into is the last one).
        for (size_t i = m_scopes.size() - 1; i-- > 0;) {
            for (auto it = m_scopes[i].rbegin(); it != m_scopes[i].rend(); ++it) {
                if (it->m_name != binding.m_name) continue;
                m_diag.warning(binding.m_span, "declaration of '" + name_of(binding.m_name) +
                                               "' shadows a declaration in an enclosing scope");
                m_diag.note(it->m_span, "the shadowed declaration is here");
                return;
            }
        }
        if (const VarDeclNode *global = m_pass0.find_global(binding.m_name)) {
            m_diag.warning(binding.m_span, "declaration of '" + name_of(binding.m_name) + "' shadows a global variable");
            m_diag.note(global->m_span, "the global variable is declared here");
        }
    }

    SymbolBinding *TypeCheckerPass2::declare(SymbolBinding binding) {
        if (m_scopes.empty()) push_scope();
        if (m_warn_shadow) warn_if_shadowing(binding);
        // Statements are strictly ordered: a variable cannot be used above the statement that declares it.
        std::vector<UnresolvedUse>& unresolved = m_unresolved.back();
        for (auto use = unresolved.begin(); use != unresolved.end();) {
            if (use->m_name != binding.m_name) {
                ++use;
                continue;
            }
            m_diag.error(use->m_span, "T0024", "'" + name_of(binding.m_name) + "' is used before its declaration");
            m_diag.note(binding.m_span, "it is declared here; a variable must be declared before the statements that use it");
            use = unresolved.erase(use);
        }
        m_scopes.back().push_back(std::move(binding));
        return &m_scopes.back().back();
    }

    SymbolBinding TypeCheckerPass2::make_binding(const SymbolID name, const TypeNode *type, const BindingKind kind,
                                                 const SourceSpan &span) {
        SymbolBinding binding;
        binding.m_name = name;
        binding.m_binding_kind = kind;
        binding.m_span = span;
        if (type != nullptr) {
            // `T?` has the access properties of `T` (a nullable pointer is still a pointer).
            const TypeNode *shape = type->m_kind == TypeNodeKind::Optional && type->m_inner != nullptr ? type->m_inner : type;
            binding.m_is_const_view = shape->is_const_view();
            binding.m_is_pointer = shape->m_kind == TypeNodeKind::Pointer;
            binding.m_is_view = shape->is_view();
            binding.m_type_name = nominal_name(type);
            binding.m_static_type = static_type_of(type);
        }
        return binding;
    }

    ClassDeclNode *TypeCheckerPass2::class_of_binding(const SymbolBinding &binding) const {
        if (binding.m_type_name == INVALID_SYMBOL_ID) return nullptr;
        // The static type knows the module that declares the class; the name alone may find another class of that name.
        const StaticType *named = &binding.m_static_type;
        while (named->is_view() && named->m_pointee) named = named->m_pointee.get();
        if (named->m_kind == StaticType::Kind::Named && named->m_name == binding.m_type_name) return m_pass0.find_class(named->m_name, named->m_module);
        // `const parts = s.splitAt(1);`: a tuple (or another type known not to be a class) is no class, whatever name came with it
        if (named->known() && named->m_kind != StaticType::Kind::Named) return nullptr;
        return m_pass0.find_class(binding.m_type_name);
    }

    ConstTable TypeCheckerPass2::visible_constants() const {
        ConstTable table = m_pass0.definitions();
        // Walk the scopes outermost-first so that an inner declaration shadows an outer one: a local
        // `constx` contributes its value, any other binding hides a constant of the same name.
        for (const auto &scope: m_scopes) {
            for (const SymbolBinding &binding: scope) {
                if (binding.m_constant) table[binding.m_name] = *binding.m_constant;
                else table.erase(binding.m_name);
            }
        }
        return table;
    }

    bool TypeCheckerPass2::is_generic_parameter(const SymbolID name) const {
        if (m_current_fn != nullptr) {
            for (const GenericParam &param: m_current_fn->m_type_params) {
                if (param.m_name == name) return true;
            }
            for (const GenericArg &arg: m_current_fn->m_owner_args) {
                if (arg.m_type != nullptr && arg.m_type->m_kind == TypeNodeKind::Path &&
                    arg.m_type->m_path.size() == 1 && arg.m_type->m_path[0] == name)
                    return true;
            }
        }
        if (m_current_owner != nullptr) {
            for (const GenericParam &param: m_current_owner->m_type_params) {
                if (param.m_name == name) return true;
            }
        }
        return false;
    }

    // ---------------------------------------------------------------------------------------------
    // Constant / literal checks
    // ---------------------------------------------------------------------------------------------

    void TypeCheckerPass2::check_const_fits_type(const TypeNode *type, const ConstValue &value, const SourceSpan &span,
                                                 const std::string_view what) const {
        if (type == nullptr || type->m_kind != TypeNodeKind::Path || type->m_path.size() != 1) return;
        const std::string_view name = text_of(type->m_path[0]);

        int bits = 0;
        bool is_signed = false;
        if (name == "i8") {
            bits = 8;
            is_signed = true;
        } else if (name == "i16") {
            bits = 16;
            is_signed = true;
        } else if (name == "i32") {
            bits = 32;
            is_signed = true;
        } else if (name == "i64") {
            bits = 64;
            is_signed = true;
        } else if (name == "i128") {
            bits = 128;
            is_signed = true;
        } else if (name == "isize") {
            bits = m_pass0.target().m_pointer_width;
            is_signed = true;
        } else if (name == "u8") bits = 8;
        else if (name == "u16") bits = 16;
        else if (name == "u32") bits = 32;
        else if (name == "u64") bits = 64;
        else if (name == "u128") bits = 128;
        else if (name == "usize") bits = m_pass0.target().m_pointer_width;
        else if (name == "char8") bits = 8;
        else if (name == "char") bits = 32;

        const std::string subject = std::string(what) + " of type '" + std::string(name) + "'";
        if (bits != 0) {
            if (value.m_kind == ConstValue::Kind::Float) {
                m_diag.error(span, "T0025", "cannot initialize " + subject + " with a floating-point value");
            } else if (value.m_kind == ConstValue::Kind::Bool) {
                m_diag.error(span, "T0025", "cannot initialize " + subject + " with a boolean value");
            } else {
                const int64_t v = value.m_int;
                const bool fits = value.fits(bits, is_signed);
                if (name == "char8" && fits && v > 0x7F) {
                    m_diag.error(span, "T0025", "value " + value.to_string() + " is not one UTF-8 code unit (a 'char8' holds 0..0x7F alone; a longer character is several code units: write it in a string)");
                } else if (name == "char" && fits && (v > 0x10FFFF || (v >= 0xD800 && v <= 0xDFFF))) {
                    m_diag.error(span, "T0025", "value " + value.to_string() + " is not a Unicode scalar value (a surrogate or above U+10FFFF)");
                } else if (!fits) {
                    m_diag.error(span, "T0025", "value " + value.to_string() + " does not fit in " + subject);
                }
            }
        } else if (name == "f32" || name == "f64") {
            if (value.m_kind == ConstValue::Kind::Bool) {
                m_diag.error(span, "T0025", "cannot initialize " + subject + " with a boolean value");
            }
        } else if (name == "bool") {
            if (value.m_kind != ConstValue::Kind::Bool) {
                m_diag.error(span, "T0025", "cannot initialize " + subject + " with a non-boolean value");
            }
        }
    }

    // ---------------------------------------------------------------------------------------------
    // Declarations
    // ---------------------------------------------------------------------------------------------

    bool TypeCheckerPass2::check_module() {
        const size_t errors_before = m_diag.error_count();

        m_pass0.resolve_type_paths();   // before any type of this module is read, here or by a later importer
        check_type_declarations();
        check_declaration_consistency();
        check_serializable_declarations();

        for (DeclNode *decl: m_pass0.active_declarations()) {
            use_file(m_diag, decl);
            if (const auto *var = fast_cast<VarDeclNode *>(decl)) {
                check_global_variable(var);
            } else if (const auto *fn = fast_cast<FunctionDeclNode *>(decl)) {
                check_extern_rules(fn);
                check_pinned_signature(fn);
                if (fn->m_has_body) {
                    const ClassDeclNode *owner = fn->m_owner != INVALID_SYMBOL_ID
                                                     ? m_pass0.find_class(fn->m_owner)
                                                     : nullptr;
                    check_function(fn, owner);
                }
            } else if (const auto *cls = fast_cast<ClassDeclNode *>(decl)) {
                for (const FunctionDeclNode *method: cls->m_methods) {
                    check_extern_rules(method);
                    check_pinned_signature(method);
                    if (method->m_has_body) check_function(method, cls);
                }
                m_member_owner = cls;   // a static's initializer is the class's own code: it may use the private members
                for (const VarDeclNode *member: cls->m_statics) check_global_variable(member);
                m_member_owner = nullptr;
            }
        }
        return m_diag.error_count() == errors_before;
    }

    void TypeCheckerPass2::check_base_class(const ClassDeclNode *cls) const {
        const TypeNode *base = cls->m_base;
        const ClassDeclNode *base_cls = m_pass0.base_class(cls);
        if (base->m_kind != TypeNodeKind::Path || (base_cls == nullptr && base->m_path.size() == 1 && is_generic_parameter(base->m_path[0]))) {
            m_diag.error(base->m_span, "T0026", "the base of '" + name_of(cls->m_name) + "' must be a class");
            return;
        }
        if (base_cls == nullptr) {
            if (m_pass0.find_enum(base->m_path.back()) != nullptr) m_diag.error(base->m_span, "T0026", "the base of '" + name_of(cls->m_name) + "' must be a class, not an enum");
            else if (m_pass0.find_ruleset(base->m_path.back()) != nullptr) m_diag.error(base->m_span, "T0026", "'" + name_of(base->m_path.back()) + "' is a ruleset: a type meets it by having what it asks for, so it is not listed; remove it");
            else if (m_strict_names) m_diag.error(base->m_span, "T0026", "unknown base class or interface '" + name_of(base->m_path.back()) + "' of '" + name_of(cls->m_name) + "'");
            return;
        }
        // a chain of bases that comes back to this class never ends
        const ClassDeclNode *walk = base_cls;
        for (int depth = 0; walk != nullptr && depth < 64; ++depth) {
            if (walk == cls) {
                m_diag.error(base->m_span, "T0026", "'" + name_of(cls->m_name) + "' is its own base: the chain of base classes is a cycle");
                return;
            }
            walk = m_pass0.base_class(walk);
        }
    }

    /// `virtual` / `override` / `shadow` / `final` (section 1b): checked only, dispatch is still static. A method that has the name of a
    /// method of a base class says what it means: `override` for a virtual one, `shadow` for a non-virtual one; `virtual` starts at the
    /// root of a hierarchy, where the vptr can sit at offset 0.
    void TypeCheckerPass2::check_dispatch_modifiers(const ClassDeclNode *cls) const {
        const std::string owner = name_of(cls->m_name);
        for (const FunctionDeclNode *method: cls->m_methods) {
            if (method->m_is_ctor || method->m_is_dtor) continue;
            const std::string name = name_of(method->m_name);
            const bool has_receiver = method->m_receiver.m_kind != ReceiverKind::None;
            const bool any = method->m_is_virtual || method->m_is_override || method->m_is_shadow || method->m_is_final;
            if (any && cls->m_is_struct && !method->m_is_shadow) {
                m_diag.error(method->m_span, "T0027", "'" + name + "': a struct has no vtable, so its methods cannot be 'virtual', 'override' or 'final' (use a class)");
                continue;
            }
            if (method->m_is_virtual && method->m_is_override) {
                m_diag.error(method->m_span, "T0027", "'" + name + "': 'override' keeps the method virtual, remove 'virtual'");
                continue;
            }
            if (method->m_is_shadow && (method->m_is_virtual || method->m_is_override || method->m_is_final)) {
                m_diag.error(method->m_span, "T0027", "'" + name + "': 'shadow' hides a non-virtual method and cannot be combined with 'virtual', 'override' or 'final'");
                continue;
            }
            if (method->m_is_final && !method->m_is_override) {
                m_diag.error(method->m_span, "T0027", "'" + name + "': 'final' ends a chain of overrides, write 'override final'");
                continue;
            }
            // Static functions (no receiver) are reached by `Type::name`, so a derived class may reuse a base's name freely.
            if (!has_receiver) {
                if (any) m_diag.error(method->m_span, "T0027", "'" + name + "' has no receiver: 'virtual', 'override', 'shadow' and 'final' apply to methods");
                continue;
            }
            // the nearest method of the same name and the same parameter list in the chain of base classes; one with another list
            // is an overload the class adds (refused when the base method or its class is `@sole`)
            const auto same_parameters = [](const FunctionDeclNode *a, const FunctionDeclNode *b) {
                if (a->m_params.size() != b->m_params.size()) return false;
                for (size_t i = 0; i < a->m_params.size(); ++i) {
                    if (type_to_string(a->m_params[i].m_type) != type_to_string(b->m_params[i].m_type)) return false;
                }
                return true;
            };
            const SymbolID written = overload_base(method->m_name);
            const FunctionDeclNode *inherited = nullptr;
            const ClassDeclNode *holder = nullptr;
            const FunctionDeclNode *added_to = nullptr;
            const ClassDeclNode *added_holder = nullptr;
            const ClassDeclNode *walk = m_pass0.base_class(cls);
            for (int depth = 0; walk != nullptr && walk != cls && inherited == nullptr && depth < 64; ++depth) {
                for (const FunctionDeclNode *candidate: walk->m_methods) {
                    if (overload_base(candidate->m_name) == written && !candidate->m_is_ctor && !candidate->m_is_dtor &&
                        candidate->m_receiver.m_kind != ReceiverKind::None) {
                        if (!same_parameters(candidate, method)) {
                            if (added_to == nullptr) { added_to = candidate; added_holder = walk; }
                            continue;
                        }
                        inherited = candidate;
                        holder = walk;
                        break;
                    }
                }
                walk = m_pass0.base_class(walk);
            }
            if (inherited == nullptr && added_to != nullptr && (has_attribute(added_to, "sole") || has_attribute(added_holder, "sole"))) {
                const std::string base_name = name_of(added_holder->m_name) + "::" + name_of(overload_base(added_to->m_name));
                m_diag.error(method->m_span, "T0080", "'" + (has_attribute(added_to, "sole") ? base_name : name_of(added_holder->m_name)) + "' is '@sole', so '" + owner +
                                         "' cannot add a parameter list to '" + name_of(written) + "' (give the method a name of its own)");
                continue;
            }
            if (inherited == nullptr) {
                if (method->m_is_override) m_diag.error(method->m_span, "T0027", "'" + name + "' is marked 'override' but no base class of '" + owner + "' has a virtual method '" + name + "'");
                else if (method->m_is_shadow) m_diag.error(method->m_span, "T0027", "'" + name + "' is marked 'shadow' but no base class of '" + owner + "' has a method '" + name + "' to hide");
                else if (method->m_is_virtual && cls->m_base != nullptr) {
                    m_diag.error(method->m_span, "T0027", "'virtual' may only be introduced in a class without a base class (the vptr sits at offset 0, so '&" + owner +
                                                 "' to a base stays free); '" + name + "' is in '" + owner + "', which derives from a class");
                }
                continue;
            }
            const std::string where = name_of(holder->m_name) + "::" + name;
            const bool inherited_has_receiver = inherited->m_receiver.m_kind != ReceiverKind::None;
            const bool inherited_virtual = inherited->m_is_virtual || inherited->m_is_override;
            if (inherited->m_is_final) {
                m_diag.error(method->m_span, "T0027", "'" + where + "' is 'final': '" + owner + "' cannot override or hide it");
            } else if (inherited_virtual && has_receiver && inherited_has_receiver) {
                if (method->m_is_shadow) m_diag.error(method->m_span, "T0027", "'" + where + "' is virtual: it is overridden, not shadowed, write 'override'");
                else if (method->m_is_virtual) m_diag.error(method->m_span, "T0027", "'" + where + "' is already virtual: write 'override', not 'virtual'");
                else if (!method->m_is_override) m_diag.error(method->m_span, "T0027", "'" + name + "' overrides the virtual '" + where + "': write 'override'");
            } else {
                if (method->m_is_override) m_diag.error(method->m_span, "T0027", "'" + where + "' is not virtual, so there is nothing to override (write 'shadow' to hide it)");
                else if (method->m_is_virtual) m_diag.error(method->m_span, "T0027", "'" + name + "' hides the non-virtual '" + where + "': write 'shadow' ('virtual' starts only at the root of a hierarchy)");
                else if (!method->m_is_shadow) m_diag.error(method->m_span, "T0027", "'" + name + "' hides '" + where + "', which is not virtual: write 'shadow'");
            }
        }
    }

    void TypeCheckerPass2::check_type_declarations() const {
        for (DeclNode *decl: m_pass0.active_declarations()) {
            use_file(m_diag, decl);
            if (const auto *cls = fast_cast<ClassDeclNode *>(decl)) {
                std::set<SymbolID> fields;
                if (cls->m_base != nullptr) check_base_class(cls);
                check_class_interfaces(cls);
                check_dispatch_modifiers(cls);
                for (const ParameterDecl &field: cls->m_fields) {
                    check_type_access(field.m_type, field.m_span, cls);
                    if (const ClassDeclNode *inner = pinned_class(static_type_of(field.m_type)); inner != nullptr && !has_attribute(cls, "pinned")) {
                        m_diag.error(field.m_span, "T0028", "'" + name_of(cls->m_name) + "' holds the @pinned '" + name_of(inner->m_name) +
                                                   "' by value, so it stays in place too: mark it '@pinned'");
                    }
                    if (field.m_name == StringInterner::get().intern("super") && (cls->m_base == nullptr || &field != &cls->m_fields.front())) {
                        m_diag.error(field.m_span, "T0028", "'super' names the base class of '" + name_of(cls->m_name) + "' and cannot be declared as a field");
                    }
                    if (!fields.insert(field.m_name).second && field.m_name != StringInterner::get().intern("super")) {
                        m_diag.error(field.m_span,"T0028", 
                                     "duplicate field '" + name_of(field.m_name) + "' in '" + name_of(cls->m_name) +
                                     "'");
                    }
                }
                std::set<SymbolID> methods;
                for (const FunctionDeclNode *method: cls->m_methods) {
                    if (!methods.insert(method->m_name).second) {
                        m_diag.error(method->m_span,"T0028", 
                                     "duplicate method '" + name_of(method->m_name) + "' in '" + name_of(cls->m_name) +
                                     "' (a name may be declared twice only as a const pair: once 'this &self', once 'this &const self')");
                    }
                    if (fields.contains(method->m_name)) {
                        m_diag.error(method->m_span,"T0028", 
                                     "method '" + name_of(method->m_name) +
                                     "' conflicts with a field of the same name");
                    }
                }
            } else if (const auto *en = fast_cast<EnumDeclNode *>(decl)) {
                std::set<SymbolID> variants;
                for (const EnumVariant &variant: en->m_variants) {
                    if (!variants.insert(variant.m_name).second) {
                        m_diag.error(variant.m_span,"T0028", 
                                     "duplicate variant '" + name_of(variant.m_name) + "' in enum '" + name_of(
                                         en->m_name) + "'");
                    }
                }
                // `enum Mode: u8 { Read = 2, .. }`: values that are constant, fit the type and are unique
                const EnumValues values = evaluate_enum_values(*en, m_pass0.definitions(), m_pass0.target().m_pointer_width, m_diag);
                for (const EnumValueProblem &problem: values.m_problems) m_diag.error(problem.m_span, "T0028", problem.m_message);
            }
        }
    }

    /// `class Dog: Animal, Shape<i32>` promises every function of the interfaces it lists: a member (its own or inherited) with the
    /// receiver, parameters and result the interface spells, where `Self` is the class and the interface's parameters are the arguments given.
    void TypeCheckerPass2::check_class_interfaces(const ClassDeclNode *cls) const {
        const std::string owner_name = name_of(cls->m_name);
        std::set<std::string> listed;
        for (const TypeNode *entry: cls->m_interfaces) {
            if (entry->m_kind != TypeNodeKind::Path || entry->m_path.empty()) {
                m_diag.error(entry->m_span, "T0029", "after '" + owner_name + ":' come the base class and the interfaces, by name");
                continue;
            }
            const SymbolID name = entry->m_path.back();
            const std::string interface_name = name_of(name);
            const InterfaceDeclNode *interface = m_pass0.header_interface(entry);
            if (interface == nullptr) {
                if (m_pass0.find_class(name, entry->m_decl_module) != nullptr) {
                    m_diag.error(entry->m_span, "T0029", "'" + owner_name + "' has two base classes, '" + type_to_string(cls->m_base) + "' and '" + interface_name +
                                                "': one entry of the list is a class at most, the others are interfaces");
                } else if (m_pass0.find_ruleset(name) != nullptr) {
                    m_diag.error(entry->m_span, "T0029", "'" + interface_name + "' is a ruleset: a type meets it by having what it asks for, so it is not listed; remove it");
                } else if (m_strict_names || m_pass0.find_enum(name) != nullptr) {
                    m_diag.error(entry->m_span, "T0029", "'" + interface_name + "' is not an interface");
                }
                continue;
            }
            check_access(interface, entry->m_span, "type", interface_name);
            const std::string written = render_type(entry, {});
            if (!listed.insert(written).second) {
                m_diag.error(entry->m_span, "T0029", "'" + owner_name + "' lists the interface '" + written + "' twice");
                continue;
            }
            if (interface->m_type_params.size() != entry->m_generic_args.size()) {
                m_diag.error(entry->m_span, "T0029", "interface '" + interface_name + "' takes " + std::to_string(interface->m_type_params.size()) + " type argument(s), '" + owner_name +
                                            "' gives " + std::to_string(entry->m_generic_args.size()));
                continue;
            }
            std::unordered_map<SymbolID, std::string> promised;
            std::string self_text = owner_name;
            if (!cls->m_type_params.empty()) {
                self_text += "<";
                for (size_t k = 0; k < cls->m_type_params.size(); ++k) self_text += (k == 0 ? "" : ", ") + name_of(cls->m_type_params[k].m_name);
                self_text += ">";
            }
            const SymbolID self = StringInterner::get().intern("Self");
            promised[self] = self_text;
            for (size_t k = 0; k < interface->m_type_params.size(); ++k) promised[interface->m_type_params[k].m_name] = render_type(entry->m_generic_args[k].m_type, {});

            for (const FunctionDeclNode *required: interface->m_methods) {
                if (required->m_has_body) continue;   // a function with a body is the default of the interface
                const FunctionDeclNode *given = nullptr;
                const ClassDeclNode *holder = cls;
                for (int depth = 0; holder != nullptr && given == nullptr && depth < 64; ++depth) {
                    for (const FunctionDeclNode *method: holder->m_methods) {
                        if (method->m_name == required->m_name && !method->m_is_ctor && !method->m_is_dtor) given = method;
                    }
                    if (given == nullptr) holder = m_pass0.base_class(holder);
                }
                const std::string function_name = name_of(required->m_name);
                if (given == nullptr) {
                    m_diag.error(entry->m_span, "T0029", "'" + owner_name + "' lists the interface '" + interface_name + "' but does not declare its function '" + function_name + "'");
                    continue;
                }
                // an inherited function is reported at the header, where the promise is made
                const SourceSpan at = holder == cls ? given->m_span : entry->m_span;
                const std::string where = "'" + function_name + "' of '" + owner_name + "'";
                const std::string wants = ", the interface '" + interface_name + "' declares ";
                if (given->m_receiver.m_kind != required->m_receiver.m_kind) {
                    m_diag.error(at, "T0029", where + " has " + receiver_words(given->m_receiver.m_kind) + wants + receiver_words(required->m_receiver.m_kind));
                    continue;
                }
                if (given->m_params.size() != required->m_params.size()) {
                    m_diag.error(at, "T0029", where + " takes " + std::to_string(given->m_params.size()) + " parameter(s)" + wants + std::to_string(required->m_params.size()));
                    continue;
                }
                if (given->m_type_params.size() != required->m_type_params.size()) {
                    m_diag.error(at, "T0029", where + " has " + std::to_string(given->m_type_params.size()) + " type parameter(s)" + wants + std::to_string(required->m_type_params.size()));
                    continue;
                }
                const std::unordered_map<SymbolID, std::string> own{{self, holder == cls ? self_text : name_of(holder->m_name)}};
                std::unordered_map<SymbolID, std::string> wanted = promised;
                for (size_t k = 0; k < given->m_type_params.size(); ++k) wanted[required->m_type_params[k].m_name] = name_of(given->m_type_params[k].m_name);
                for (size_t k = 0; k < given->m_params.size(); ++k) {
                    const std::string want = render_type(required->m_params[k].m_type, wanted);
                    const std::string have = render_type(given->m_params[k].m_type, own);
                    if (want != have) m_diag.error(at, "T0029", where + ": parameter '" + name_of(given->m_params[k].m_name) + "' is '" + have + "'" + wants + "'" + want + "'");
                }
                const std::string want_result = render_type(required->m_return_type, wanted);
                const std::string have_result = render_type(given->m_return_type, own);
                if (want_result != have_result) m_diag.error(at, "T0029", where + " returns '" + have_result + "'" + wants + "'" + want_result + "'");
                // whoever sees the interface may call its functions
                const bool visible = given->m_is_pub || (!interface->m_is_pub && (given->m_is_pkg || (!interface->m_is_pkg && (given->m_is_mod || !interface->m_is_mod))));
                if (!visible) {
                    const std::string level = interface->m_is_pub ? "pub" : interface->m_is_pkg ? "pkg" : "mod";
                    m_diag.error(at, "T0029", where + " is less visible than the interface '" + interface_name + "' that declares it: write '" + level + " " +
                                     (required->m_receiver.m_kind == ReceiverKind::None ? "static fn " : "fn ") + function_name + "'");
                }
            }
        }
    }

    /// A condition is made of rulesets: `requires Implements<T, Shape>` rather than `Shape<T>`, and no name that is not a ruleset.
    void TypeCheckerPass2::check_condition(const ConstraintNode *condition) const {
        if (condition == nullptr) return;
        check_condition(condition->m_lhs);
        check_condition(condition->m_rhs);
        if (condition->m_kind != ConstraintKind::Ruleset && condition->m_kind != ConstraintKind::Implements) return;
        const std::string name = name_of(condition->m_name);
        if (m_pass0.find_ruleset(condition->m_name) != nullptr) return;
        if (condition->m_kind == ConstraintKind::Implements && m_pass0.find_interface(condition->m_name) != nullptr) return;   // `T: Shape`
        if (const size_t arity = builtin_ruleset_arity(name); arity != 0) {
            if (condition->m_kind == ConstraintKind::Implements ? arity != 1 : condition->m_args.size() != arity) {
                m_diag.error(condition->m_span, "T0030", "'" + name + "' takes " + std::to_string(arity) + " type(s)");
                return;
            }
            if (name != "Implements") return;
            const TypeNode *entry = condition->m_args[1].m_type;
            if (entry != nullptr && entry->m_kind == TypeNodeKind::Path && !entry->m_path.empty() && m_pass0.header_interface(entry) == nullptr) {
                const std::string given = name_of(entry->m_path.back());
                if (m_pass0.find_ruleset(entry->m_path.back()) != nullptr) m_diag.error(condition->m_span, "T0030", "'" + given + "' is a ruleset, not an interface: write '" + given + "<...>'");
                else if (m_strict_names) m_diag.error(condition->m_span, "T0030", "'" + given + "' is not an interface");
            }
            return;
        }
        if (m_pass0.find_interface(condition->m_name) != nullptr) {
            const std::string subject = condition->m_args.empty() ? "T" : type_to_string(condition->m_args.front().m_type);
            m_diag.error(condition->m_span, "T0030", "'" + name + "' is an interface, not a ruleset: write 'Implements<" + subject + ", " + name + ">'");
        } else if (m_strict_names) {
            m_diag.error(condition->m_span, "T0030", "'" + name + "' is not a ruleset");
        }
    }

    void TypeCheckerPass2::check_condition_names() const {
        for (const DeclNode *decl: m_pass0.active_declarations()) {
            use_file(m_diag, decl);
            if (const auto *fn = fast_cast<const FunctionDeclNode *>(decl)) {
                check_condition(fn->m_where);
            } else if (const auto *cls = fast_cast<const ClassDeclNode *>(decl)) {
                for (const ParameterDecl &field: cls->m_fields) check_condition(field.m_where);
                for (const FunctionDeclNode *method: cls->m_methods) check_condition(method->m_where);
            } else if (const auto *ruleset = fast_cast<const RulesetDeclNode *>(decl)) {
                check_condition(ruleset->m_alias);
                for (const ConstraintNode *condition: ruleset->m_constraints) check_condition(condition);
            }
        }
    }

    /// Interface (.fo) versus definition (.fl) agreement, redefinitions and owner checks.
    void TypeCheckerPass2::check_declaration_consistency() const {
        check_condition_names();
        auto check_group = [&](const std::vector<FunctionDeclNode *> &group, bool of_class = false) {
            std::vector<const FunctionDeclNode *> plain;
            for (const FunctionDeclNode *fn: group) {
                if (fn->m_owner_args.empty()) plain.push_back(fn); // specializations are distinct entities
            }
            // Two declarations in one class are a "duplicate method" (reported where the class is read): comparing them, or a
            // definition with either, only repeats that error in other words
            if (of_class && std::ranges::count_if(plain, [](const FunctionDeclNode *fn) { return !fn->m_has_body; }) > 1) {
                return;
            }
            const FunctionDeclNode *first = nullptr;
            const FunctionDeclNode *first_body = nullptr;
            for (const FunctionDeclNode *fn: plain) {
                use_file(m_diag, fn);
                if (first == nullptr) {
                    first = fn;
                } else if (signature_of(fn) != signature_of(first)) {
                    const auto parameters = [](const std::string& signature) { return signature.substr(0, signature.rfind(") -> ")); };
                    if (fn->m_has_body && first->m_has_body && parameters(signature_of(fn)) == parameters(signature_of(first))) {
                        // two bodies, one parameter list: an overload differs in its parameters, never in its result alone
                        m_diag.error(fn->m_span, "T0031", "'" + qualified_name(fn) + "' is defined twice with the parameters " + parameters(signature_of(fn)) +
                                                 "): overloads differ in their parameters, not in their result alone");
                        continue;
                    }
                    m_diag.error(fn->m_span, "T0031", "declaration of '" + qualified_name(fn) + "' " + signature_of(fn) +
                                             " does not match its earlier declaration " + signature_of(first));
                }
                if (fn->m_has_body) {
                    if (first_body != nullptr) {
                        m_diag.error(fn->m_span, "T0031", "redefinition of '" + qualified_name(fn) + "'");
                    } else {
                        first_body = fn;
                    }
                }
            }
        };

        for (const auto &group: m_pass0.functions() | std::views::values) {
            check_group(group);
            for (const FunctionDeclNode *fn: group) {
                if (fn->m_receiver.m_kind != ReceiverKind::None) {
                    use_file(m_diag, fn);
                    m_diag.error(fn->m_span, "T0031", "free function '" + name_of(fn->m_name) +
                                             "' has a 'this' receiver; declare it as 'fn Type::" + name_of(fn->m_name) +
                                             "'");
                }
            }
        }

        for (const auto &[owner, group]: m_pass0.methods()) {
            // Group per method name.
            std::unordered_map<SymbolID, std::vector<FunctionDeclNode *> > by_name;
            for (FunctionDeclNode *fn: group) by_name[fn->m_name].push_back(fn);

            const ClassDeclNode *cls = m_pass0.find_class(owner);
            const BlueprintDeclNode *blueprint = m_pass0.find_blueprint(owner);

            for (auto &[method_name, impls]: by_name) {
                // Implementations of one method (ignoring specializations) must be unique and consistent.
                std::vector<FunctionDeclNode *> with_declaration = impls;
                if (cls != nullptr) {
                    for (FunctionDeclNode *declared: cls->m_methods) {
                        if (declared->m_name == method_name) with_declaration.
                                insert(with_declaration.begin(), declared);
                    }
                }
                check_group(with_declaration, cls != nullptr);

                for (const FunctionDeclNode *impl: impls) {
                    use_file(m_diag, impl);
                    if (cls == nullptr && blueprint == nullptr && m_pass0.is_namespace(owner)) {
                        m_diag.error(impl->m_span, "T0031", "functions of namespace '" + name_of(owner) + "' are written inside its block, not as 'fn " +
                                                   name_of(owner) + "::" + name_of(method_name) + "'");
                    }
                    const bool foreign = cls != nullptr && !cls->m_file.empty() && !m_pass0.is_own_module(cls->m_module);
                    if (foreign || (cls == nullptr && (m_pass0.find_enum(owner) != nullptr || is_primitive_type_name(text_of(owner))))) {
                        const std::string what = foreign ? "belongs to another module" : m_pass0.find_enum(owner) != nullptr ? "is an enum" : "is a built-in type";
                        m_diag.error(impl->m_span, "T0031", "'" + name_of(method_name) + "' cannot be a member of '" + name_of(owner) + "', which " + what +
                                                   ": members are defined for a class or struct, in the module that declares it (write a function that takes the value)");
                        continue;
                    }
                    if (cls != nullptr) {
                        bool declared = false;
                        for (const FunctionDeclNode *method: cls->m_methods)
                            declared = declared || method->m_name == method_name;
                        if (!declared) {
                            m_diag.error(impl->m_span,"T0031", 
                                         "method '" + name_of(method_name) + "' is not declared in class '" + name_of(
                                             owner) + "'");
                        }
                        if (impl->m_receiver.m_kind == ReceiverKind::None && !impl->m_has_body) continue;
                    } else if (blueprint != nullptr) {
                        bool declared = false;
                        for (const DeclNode *member: blueprint->m_declarations) {
                            const auto *member_fn = fast_cast<const FunctionDeclNode *>(member);
                            declared = declared || (member_fn != nullptr && member_fn->m_name == method_name);
                        }
                        if (!declared) {
                            m_diag.error(impl->m_span,"T0031", 
                                         "blueprint '" + name_of(owner) + "' has no function '" + name_of(method_name) +
                                         "'");
                        }
                        for (const GenericArg &arg: impl->m_owner_args) {
                            if (arg.m_name == INVALID_SYMBOL_ID) continue;
                            bool known = false;
                            for (const GenericParam &param: blueprint->m_type_params)
                                known = known || param.m_name == arg.m_name;
                            if (!known) {
                                m_diag.error(impl->m_span,"T0031", 
                                             "blueprint '" + name_of(owner) + "' has no parameter '" + name_of(
                                                 arg.m_name) + "'");
                            }
                        }
                    }
                }
            }
        }
    }

    void TypeCheckerPass2::check_global_variable(const VarDeclNode *var) {
        check_type_access(var->m_type, var->m_span);
        if (var->m_initializer == nullptr) return;
        m_namespace = var->m_namespace;
        struct ResetNamespace {
            SymbolID &m_ref;
            ~ResetNamespace() { m_ref = INVALID_SYMBOL_ID; }
        } reset{m_namespace};
        if (var->m_kind == BindingKind::Constx) {
            std::string key = var->m_namespace != INVALID_SYMBOL_ID ? name_of(var->m_namespace) + "::" : std::string();
            key += name_of(var->m_name);
            if (const auto it = m_pass0.definitions().find(StringInterner::get().intern(key)); it != m_pass0.definitions().end())
                check_const_fits_type(
                var->m_type, it->second, var->m_span, "constant");
            return;
        }
        const ConstEvaluator evaluator(m_pass0.definitions(), m_diag, m_pass0.target().m_pointer_width, m_namespace, &m_pass0.const_functions());
        if (const auto value = evaluator.evaluate(var->m_initializer, /*report=*/false)) {
            check_const_fits_type(var->m_type, *value, var->m_span, "variable");
        }
        push_scope();
        if (var->m_type != nullptr) mark_typed_place(var->m_initializer, var->m_type);
        check_expression(var->m_initializer);
        pop_scope();
    }

    const ClassDeclNode *TypeCheckerPass2::pinned_class(const StaticType &type) const {
        if (type.m_kind != StaticType::Kind::Named) return nullptr;
        const ClassDeclNode *cls = m_pass0.find_class(type.m_name, type.m_module);
        return cls != nullptr && has_attribute(cls, "pinned") ? cls : nullptr;
    }

    void TypeCheckerPass2::check_pinned_signature(const FunctionDeclNode *fn) const {
        for (const ParameterDecl &param: fn->m_params) {
            if (const ClassDeclNode *cls = pinned_class(static_type_of(param.m_type))) {
                m_diag.error(param.m_span, "T0032", "'" + name_of(cls->m_name) + "' is @pinned: a parameter takes it by reference ('&" + name_of(cls->m_name) +
                                           "' or '&const " + name_of(cls->m_name) + "'), since passing it by value would move it");
            }
        }
        if (fn->m_return_type == nullptr || fn->m_is_ctor) return;
        if (const ClassDeclNode *cls = pinned_class(static_type_of(fn->m_return_type))) {
            m_diag.error(fn->m_span, "T0032", "'" + name_of(cls->m_name) + "' is @pinned: only its constructors build one (in place), so '" + qualified_name(fn) +
                                     "' cannot return it by value");
        }
    }

    void TypeCheckerPass2::check_pinned_move(const ExprNode *value, const std::string_view what) {
        if (value == nullptr) return;
        // a place: a variable, a field, an element or `*p`. A call or a literal makes a new value, which is built where it goes
        const bool place = fast_cast<const IdentifierExpr *>(value) != nullptr || fast_cast<const MemberExpr *>(value) != nullptr ||
                           fast_cast<const IndexExpr *>(value) != nullptr ||
                           (fast_cast<const UnaryExpr *>(value) != nullptr && static_cast<const UnaryExpr *>(value)->m_op == TokenKind::Star);
        if (!place) return;
        if (const ClassDeclNode *cls = pinned_class(infer_type(value))) {
            m_diag.error(value->m_span, "T0033", "'" + name_of(cls->m_name) + "' is @pinned: it stays where it was built, so it cannot be moved or copied in " +
                                        std::string(what) + "; use a reference to it ('&...')");
        }
    }

    void TypeCheckerPass2::check_extern_rules(const FunctionDeclNode *fn) const {
        if (has_attribute(fn, "extern") && fn->m_has_body) {
            m_diag.error(fn->m_span, "T0034", "'@extern' function '" + qualified_name(fn) + "' cannot have a body");
        }
        if (fn->m_c_variadic && !has_attribute(fn, "extern")) {
            m_diag.error(fn->m_span, "T0034", "'...' without a type is C's variadic part, only for an '@extern' function: a Fool function takes a type pack ('fn " +
                                     name_of(fn->m_name) + "<Ts...>(args: Ts...)')");
        }
    }

    // ---------------------------------------------------------------------------------------------
    // Functions
    // ---------------------------------------------------------------------------------------------

    bool TypeCheckerPass2::check_function(const FunctionDeclNode *fn, const ClassDeclNode *owner) {
        const size_t errors_before = m_diag.error_count();
        m_current_fn = fn;
        m_current_owner = owner;
        m_member_fn = fn;
        m_member_owner = owner;
        m_namespace = fn->m_namespace;
        m_loop_depth = 0;
        for (const ParameterDecl &param: fn->m_params) check_type_access(param.m_type, param.m_span);
        check_type_access(fn->m_return_type, fn->m_span);
        if (fn->m_is_forward && !fn->m_body.empty()) {
            // A name passed by a forwarding call that is not a parameter must be a `constx` constant.
            const ExprNode *body = nullptr;
            if (const auto *ret = fast_cast<const ReturnStmt *>(fn->m_body.front())) body = ret->m_value;
            if (const auto *stmt = fast_cast<const ExprStmt *>(fn->m_body.front())) body = stmt->m_expr;
            if (const auto *call = fast_cast<const CallExpr *>(body)) {
                for (const CallArg &arg: call->m_args) {
                    const auto *name = fast_cast<const IdentifierExpr *>(arg.m_expr);
                    if (name == nullptr || std::ranges::any_of(fn->m_params, [name](const ParameterDecl &p) { return p.m_name == name->m_identifier; })) continue;
                    const VarDeclNode *global = m_pass0.find_global(name->m_identifier);
                    if (global == nullptr || global->m_kind != BindingKind::Constx) {
                        m_diag.error(arg.m_span, "T0035", "'" + name_of(name->m_identifier) + "' is neither a parameter of '" + name_of(fn->m_name) +
                                                 "' nor a 'constx' constant: a forwarding call passes only those and literals");
                    }
                }
            }
        }
        m_scopes.clear();
        m_unresolved.clear();
        m_narrow_log.clear();
        m_narrow_marks.clear();
        m_any_escaped = false;
        push_scope();

        if (fn->m_receiver.m_kind != ReceiverKind::None) {
            SymbolBinding self;
            self.m_name = fn->m_receiver.m_self_name;
            self.m_span = fn->m_span;
            self.m_type_name = fn->m_owner != INVALID_SYMBOL_ID
                                   ? fn->m_owner
                                   : (owner != nullptr ? owner->m_name : INVALID_SYMBOL_ID);
            self.m_is_view = fn->m_receiver.m_kind != ReceiverKind::ByValue;
            // `this &auto self` is read-only inside: the body is compiled once, for mutable and const objects alike
            const bool read_only_receiver = fn->m_receiver.m_kind == ReceiverKind::ByConstRef || fn->m_receiver.m_kind == ReceiverKind::Deduced;
            self.m_is_const_view = read_only_receiver;
            if (self.m_type_name != INVALID_SYMBOL_ID) {
                StaticType owner_type;
                owner_type.m_kind = StaticType::Kind::Named;
                owner_type.m_name = self.m_type_name;
                owner_type.m_module = fn->m_module;
                if (fn->m_receiver.m_kind == ReceiverKind::ByValue) {
                    self.m_static_type = owner_type;
                } else {
                    self.m_static_type.m_kind = StaticType::Kind::Reference;
                    self.m_static_type.m_const = read_only_receiver;
                    self.m_static_type.m_pointee = std::make_shared<StaticType>(owner_type);
                }
            }
            declare(self);
        }

        if (fn->m_is_ctor && fn->m_ctor_self != INVALID_SYMBOL_ID) {
            // `this &out self`: the object under construction, a value of the owner that CtorChecker.cpp proves is built field by field
            SymbolBinding self;
            self.m_name = fn->m_ctor_self;
            self.m_span = fn->m_span;
            self.m_type_name = fn->m_owner != INVALID_SYMBOL_ID ? fn->m_owner : (owner != nullptr ? owner->m_name : INVALID_SYMBOL_ID);
            if (self.m_type_name != INVALID_SYMBOL_ID) {
                self.m_static_type.m_kind = StaticType::Kind::Named;
                self.m_static_type.m_name = self.m_type_name;
                self.m_static_type.m_module = fn->m_module;
            }
            declare(self);
        }

        for (const ParameterDecl &param: fn->m_params) {
            check_type_expressions(param.m_type);   // `b: @type_of(a)`: the parameters before it are in scope
            if (lookup_in_current_scope(param.m_name) != nullptr) {
                m_diag.error(param.m_span, "T0035", "duplicate parameter name '" + name_of(param.m_name) + "'");
                continue;
            }
            SymbolBinding binding = make_binding(param.m_name, param.m_type, param.m_is_const ? BindingKind::Immutable : BindingKind::Mutable, param.m_span);
            binding.m_is_pack = param.m_pack;
            declare(std::move(binding));
            if (param.m_default_value != nullptr) {
                ConstEvaluator evaluator(m_pass0.definitions(), m_diag, m_pass0.target().m_pointer_width, m_namespace, &m_pass0.const_functions());
                if (auto value = evaluator.evaluate(param.m_default_value, /*report=*/false)) {
                    check_const_fits_type(param.m_type, *value, param.m_span, "parameter default");
                }
            }
        }

        check_type_expressions(fn->m_return_type);   // `-> @type_of(a + b)`: every parameter is in scope
        check_statements(fn->m_body);
        for (std::vector<UnresolvedUse>& uses : m_unresolved) report_undeclared(uses);   // not declared further down either
        if (fn->m_is_ctor && fn->m_has_body) check_constructor_init(fn, owner);

        if (const bool returns_value = !fn->m_is_ctor && fn->m_return_type != nullptr && fn->m_return_type->m_kind != TypeNodeKind::Never;
            fn->m_has_body && returns_value && !always_returns(fn->m_body)) {
            m_diag.error(fn->m_span, "T0035", "function '" + qualified_name(fn) + "' does not return a value on all paths");
        }

        pop_scope();
        m_current_fn = nullptr;
        m_current_owner = nullptr;
        m_member_fn = nullptr;
        m_member_owner = nullptr;
        m_namespace = INVALID_SYMBOL_ID;
        return m_diag.error_count() == errors_before;
    }

    // ---------------------------------------------------------------------------------------------
    // Statements
    // ---------------------------------------------------------------------------------------------

    const ConditionalBranch *TypeCheckerPass2::select_branch(const ConditionalStmt *stmt, const bool report) const {
        const ConstEvaluator evaluator(m_pass0.definitions(), m_diag, m_pass0.target().m_pointer_width, m_namespace, &m_pass0.const_functions());
        for (const ConditionalBranch &branch: stmt->m_branches) {
            if (branch.m_constraint != nullptr) return nullptr;   // `@if Hashable<T>`: decided per instance (on_types)
            if (branch.m_condition == nullptr) return &branch; // @else
            const auto value = evaluator.evaluate(branch.m_condition, report);
            if (!value) return nullptr; // not a constant: reported above, do not guess
            if (value->truthy()) return &branch;
        }
        return nullptr;
    }

    void TypeCheckerPass2::check_statements(const std::vector<StmtNode *> &stmts) {
        for (const StmtNode *stmt: stmts) {
            if (const auto *conditional = fast_cast<const ConditionalStmt *>(stmt)) {
                if (on_types(conditional)) {
                    // `@if Hashable<T> { ... } @else { ... }`: chosen for each instance of the generic, so every branch is checked
                    for (const ConditionalBranch &branch: conditional->m_branches) {
                        push_scope();
                        if (branch.m_constraint != nullptr) m_type_assumptions.push_back(branch.m_constraint);   // T meets it in this branch
                        check_statements(branch.m_body);
                        if (branch.m_constraint != nullptr) m_type_assumptions.pop_back();
                        pop_scope();
                    }
                    continue;
                }
                // Compile-time @if: only the selected branch exists as far as later passes are concerned.
                if (const ConditionalBranch *branch = select_branch(conditional, true)) {
                    push_scope(); // a branch body is a block of its own, like `if constexpr` in C++
                    check_statements(branch->m_body);
                    pop_scope();
                }
                continue;
            }
            check_statement(stmt);
        }
    }

    void TypeCheckerPass2::check_block_scoped(const BlockStmt *block) {
        if (block == nullptr) return;
        push_scope();
        check_statements(block->m_statements);
        pop_scope();
    }

    void TypeCheckerPass2::check_statement(const StmtNode *stmt) {
        if (stmt == nullptr) return;

        if (const auto *ret = fast_cast<const ReturnStmt *>(stmt)) {
            if (ret->m_value != nullptr && m_current_fn != nullptr && m_current_fn->m_return_type != nullptr) mark_typed_place(ret->m_value, m_current_fn->m_return_type);
            if (ret->m_value != nullptr) check_expression(ret->m_value);
            if (ret->m_value != nullptr) check_lambda_return(ret->m_value);
            if (m_current_fn == nullptr) return;
            const TypeNode *rt = m_current_fn->m_return_type;
            if (m_current_fn->m_is_ctor) {   // `return;` ends the constructor (CtorChecker.cpp proves the object is complete)
                if (ret->m_value != nullptr) m_diag.error(ret->m_span, "T0036", "a constructor builds its object field by field and returns nothing: remove the value");
                return;
            }
            const bool is_void = rt == nullptr;
            const bool is_never = rt != nullptr && rt->m_kind == TypeNodeKind::Never;
            if (ret->m_value != nullptr && is_void) {
                m_diag.error(ret->m_span, "T0036", "void function '" + qualified_name(m_current_fn) + "' cannot return a value");
            } else if (ret->m_value != nullptr && is_never) {
                m_diag.error(ret->m_span, "T0036", "function '" + qualified_name(m_current_fn) + "' never returns");
            } else if (ret->m_value == nullptr && !is_void && !is_never) {
                m_diag.error(ret->m_span,"T0036", 
                             "non-void function '" + qualified_name(m_current_fn) + "' must return a value of type '" +
                             type_to_string(rt) + "'");
            } else if (ret->m_value != nullptr) {
                const size_t errors_before_const_checks = m_diag.error_count();
                if (may_be_constant(ret->m_value)) {   // most returned values are not: no copy of the visible constants then
                    const ConstTable constants = visible_constants(); // must outlive the evaluator, which keeps a reference
                    const ConstEvaluator evaluator(constants, m_diag, m_pass0.target().m_pointer_width, m_namespace, &m_pass0.const_functions());
                    if (const auto value = evaluator.evaluate(ret->m_value, /*report=*/false)) {
                        check_const_fits_type(rt, *value, ret->m_span, "return value");
                    }
                }
                if (m_diag.error_count() == errors_before_const_checks) {
                    check_assignable(static_type_of(rt), ret->m_value, "return value of '" + qualified_name(m_current_fn) + "'");
                }
            }
        } else if (const auto *expr_stmt = fast_cast<const ExprStmt *>(stmt)) {
            check_final_expression(expr_stmt->m_expr);
            if (const StaticType value = infer_type(expr_stmt->m_expr); value.m_kind == StaticType::Kind::Future) {
                // the call only built the frame: nothing of the async fn runs until it is awaited or given to a runtime
                m_diag.error(expr_stmt->m_expr->m_span, "T0036", "calling the async fn '" + name_of(value.m_name) + "' only builds its future, and it is dropped here unused: write 'await " +
                                                        name_of(value.m_name) + "(...)', or keep the future in a variable");
            }
        } else if (const auto *decl_stmt = fast_cast<const DeclStmt *>(stmt)) {
            if (const auto *var = fast_cast<const VarDeclNode *>(decl_stmt->m_decl)) check_var_decl(var);
        } else if (const auto *each = fast_cast<const PackForStmt *>(stmt)) {
            // `@for (x in args)`: `x` is each value of the pack in turn; here it has the pack's type, whose bound says what it can do
            const SymbolBinding *pack = lookup(each->m_pack);
            if (pack == nullptr || !pack->m_is_pack) {
                m_diag.error(each->m_pack_span, "T0036", "'@for' goes through a pack parameter ('args: Ts...'), and '" + name_of(each->m_pack) + "' is not one" +
                                                std::string(pack == nullptr ? "" : ": write a 'for' loop for a range or a collection"));
                return;
            }
            SymbolBinding value = *pack;
            value.m_name = each->m_var;
            value.m_is_pack = false;
            value.m_span = each->m_span;
            push_scope();
            declare(std::move(value));
            check_statements(each->m_statements);
            pop_scope();
        } else if (const auto *block = fast_cast<const BlockStmt *>(stmt)) {
            // `for (i in a..b)` is a block with the two ends, then the loop (see Parser::parse_for_range): a literal end must fit the other one
            const auto *loop = block->m_statements.size() == 3 ? fast_cast<const ForStmt *>(block->m_statements[2]) : nullptr;
            if (loop != nullptr && loop->m_each == ForEachForm::Range) {
                const auto end = [&](const size_t i) {
                    const auto *decl = fast_cast<const DeclStmt *>(block->m_statements[i]);
                    const auto *var = decl != nullptr ? fast_cast<const VarDeclNode *>(decl->m_decl) : nullptr;
                    return var != nullptr ? var->m_initializer : nullptr;
                };
                for (const auto &[literal, other] : {std::pair{end(0), end(1)}, std::pair{end(1), end(0)}}) {
                    if (literal == nullptr || other == nullptr) continue;
                    const StaticType written = infer_type(literal);
                    const StaticType type = infer_type(other);
                    if (!written.m_literal || written.m_kind != StaticType::Kind::Int || type.m_literal || type.m_kind != StaticType::Kind::Int || type.m_char) continue;
                    const ConstTable constants = visible_constants();
                    const ConstEvaluator evaluator(constants, m_diag, m_pass0.target().m_pointer_width, m_namespace);
                    const auto value = evaluator.evaluate(literal, /*report=*/false);
                    if (!value || value->m_kind != ConstValue::Kind::Int) continue;
                    if (!value->fits(type.m_bits, type.m_signed)) {
                        m_diag.error(literal->m_span, "T0036", "the end " + value->to_string() + " of the range does not fit in '" + describe(type) +
                                                      "', the type of the other end");
                    }
                }
            }
            check_block_scoped(block);
        } else if (const auto *if_stmt = fast_cast<const IfStmt *>(stmt)) {
            check_expression(if_stmt->m_condition);
            check_condition(if_stmt->m_condition, "if");
            std::vector<SymbolID> holds_value_then;
            std::vector<SymbolID> holds_value_else;
            collect_narrowing(if_stmt->m_condition, true, holds_value_then);
            collect_narrowing(if_stmt->m_condition, false, holds_value_else);

            size_t mark = m_narrow_log.size();
            narrow(holds_value_then);
            check_block_scoped(if_stmt->m_then);
            unnarrow_to(mark);
            if (if_stmt->m_else != nullptr) {
                narrow(holds_value_else);
                check_statement(if_stmt->m_else);
                unnarrow_to(mark);
            }
            // `if (!a) return;` leaves `a` narrowed for the rest of the enclosing block.
            const bool then_exits = stmt_always_exits(if_stmt->m_then);
            const bool else_exits = if_stmt->m_else != nullptr && stmt_always_exits(if_stmt->m_else);
            if (then_exits && !else_exits) narrow(holds_value_else);
            else if (else_exits && !then_exits) narrow(holds_value_then);
        } else if (const auto *match_stmt = fast_cast<const MatchStmt *>(stmt)) {
            check_match(match_stmt);
        } else if (const auto *while_stmt = fast_cast<const WhileStmt *>(stmt)) {
            kill_assigned_in(while_stmt->m_body); // later iterations see what the earlier ones assigned
            kill_assigned_in(while_stmt->m_condition);
            check_expression(while_stmt->m_condition);
            check_condition(while_stmt->m_condition, "while");
            std::vector<SymbolID> holds_value;
            collect_narrowing(while_stmt->m_condition, true, holds_value);
            const size_t mark = m_narrow_log.size();
            narrow(holds_value);
            ++m_loop_depth;
            check_block_scoped(while_stmt->m_body);
            --m_loop_depth;
            unnarrow_to(mark);
            note_endless_loop(while_stmt, while_stmt->m_condition, while_stmt->m_body);
        } else if (const auto *for_stmt = fast_cast<const ForStmt *>(stmt)) {
            if (for_stmt->m_each == ForEachForm::Range && !check_range_loop(for_stmt)) return;   // the rest would repeat the error
            kill_assigned_in(for_stmt->m_body); // later iterations see what the earlier ones assigned
            kill_assigned_in(for_stmt->m_step);
            kill_assigned_in(for_stmt->m_condition);
            push_scope(); // the initializer's variable lives in a scope around the condition, the step and the body
            if (for_stmt->m_each != ForEachForm::None && for_stmt->m_each != ForEachForm::Range) choose_for_each_iterator(for_stmt);
            check_statement(for_stmt->m_init);
            std::vector<SymbolID> holds_value;
            if (for_stmt->m_condition != nullptr) {
                check_expression(for_stmt->m_condition);
                check_condition(for_stmt->m_condition, "for");
                collect_narrowing(for_stmt->m_condition, true, holds_value);
            }
            const size_t mark = m_narrow_log.size();
            narrow(holds_value);
            ++m_loop_depth;
            check_block_scoped(for_stmt->m_body); // the body is a block inside the loop-variable scope, like C++
            --m_loop_depth;
            unnarrow_to(mark);
            if (for_stmt->m_step != nullptr) check_expression(for_stmt->m_step);
            note_endless_loop(for_stmt, for_stmt->m_condition, for_stmt->m_body);   // before pop_scope: the loop variable may hide a constant
            pop_scope();
        } else if (fast_cast<const BreakStmt *>(stmt) != nullptr) {
            if (m_loop_depth == 0) m_diag.error(stmt->m_span, "T0036", "'break' outside of a loop");
        } else if (fast_cast<const ContinueStmt *>(stmt) != nullptr) {
            if (m_loop_depth == 0) m_diag.error(stmt->m_span, "T0036", "'continue' outside of a loop");
        } else if (const auto *conditional = fast_cast<const ConditionalStmt *>(stmt)) {
            if (on_types(conditional)) {
                for (const ConditionalBranch &branch: conditional->m_branches) {
                    push_scope();
                    if (branch.m_constraint != nullptr) m_type_assumptions.push_back(branch.m_constraint);   // `@if Hashable<T>`: T is Hashable here
                    check_statements(branch.m_body);
                    if (branch.m_constraint != nullptr) m_type_assumptions.pop_back();
                    pop_scope();
                }
            } else if (const ConditionalBranch *branch = select_branch(conditional, true)) {
                push_scope();
                check_statements(branch->m_body);
                pop_scope();
            }
        }
    }

    void TypeCheckerPass2::check_var_decl(const VarDeclNode *var) {
        if (var->m_initializer != nullptr && var->m_type != nullptr) mark_typed_place(var->m_initializer, var->m_type);   // tells a result-only type argument
        if (var->m_initializer != nullptr) check_expression(var->m_initializer);
        if (var->m_initializer != nullptr && (var->m_take_arity >= 0 || !var->m_take_fields.empty() || var->m_take_rest)) check_binding(var);
        check_type_access(var->m_type, var->m_span);
        check_type_expressions(var->m_type);

        const size_t errors_before_const_checks = m_diag.error_count();
        // The visible constants are copied only when the initializer can be a constant (a `constx` always is): most are not.
        const bool folds = var->m_kind == BindingKind::Constx || (var->m_type != nullptr && may_be_constant(var->m_initializer));
        const ConstTable constants = folds ? visible_constants() : ConstTable{}; // must outlive the evaluator, which keeps a reference
        const ConstEvaluator evaluator(constants, m_diag, m_pass0.target().m_pointer_width, m_namespace, &m_pass0.const_functions());
        std::optional<ConstValue> constant;
        if (!folds) {
            // nothing to fold
        } else if (var->m_kind == BindingKind::Constx) {
            if (var->m_initializer != nullptr) {
                if (const auto value = evaluator.evaluate(var->m_initializer)) {
                    check_const_fits_type(var->m_type, *value, var->m_span, "constant");
                    constant = with_declared_type(*value, var->m_type, m_pass0.target().m_pointer_width);
                }
            }
        } else if (var->m_type != nullptr && var->m_initializer != nullptr) {
            // `55296 as char` is the programmer's own explicit choice; only a literal is checked against the character range.
            const bool explicit_cast = fast_cast<const CastExpr *>(var->m_initializer) != nullptr;
            if (const auto value = evaluator.evaluate(var->m_initializer, /*report=*/false); value && !explicit_cast) {
                check_const_fits_type(var->m_type, *value, var->m_span, "variable");
            }
        }
        // The constant checks above already explain a literal of the wrong kind; do not say it twice.
        if (var->m_type == nullptr && var->m_initializer != nullptr) check_pinned_move(var->m_initializer, "initialization of '" + name_of(var->m_name) + "'");
        if (var->m_type != nullptr && var->m_initializer != nullptr && m_diag.error_count() == errors_before_const_checks) {
            check_assignable(static_type_of(var->m_type), var->m_initializer, "initialization of '" + name_of(var->m_name) + "'");
        }

        if (var->m_type == nullptr && var->m_initializer != nullptr && infer_type(var->m_initializer).m_kind == StaticType::Kind::Null) {
            m_diag.error(var->m_initializer->m_span, "T0037", "cannot infer the type of '" + name_of(var->m_name) +
                                                     "' from 'null'; declare it, e.g. 'Entity? " + name_of(var->m_name) + " = null;'");
        }
        if (lookup_in_current_scope(var->m_name) != nullptr) {
            m_diag.error(var->m_span, "T0037", "redefinition of '" + name_of(var->m_name) + "' in this scope");
            return;
        }
        SymbolBinding binding = make_binding(var->m_name, var->m_type, var->m_kind, var->m_span);
        if (var->m_type == nullptr && var->m_initializer != nullptr) {
            if (const auto *lit = fast_cast<const StructLiteralExpr *>(var->m_initializer)) {
                binding.m_type_name = nominal_name(lit->m_type);
            } else if (const auto *slice = fast_cast<const IntrinsicCallExpr *>(var->m_initializer);
                       slice != nullptr && slice->m_type != nullptr && text_of(slice->m_name) == "slice") {
                binding.m_type_name = nominal_name(slice->m_type);   // `var a = @slice<Animal>(dog);` is an Animal
            } else if (const auto *cast = fast_cast<const CastExpr *>(var->m_initializer)) {
                binding.m_type_name = nominal_name(cast->m_target);
                binding.m_is_const_view = cast->m_target != nullptr && cast->m_target->is_const_view();
                binding.m_is_pointer = cast->m_target != nullptr && cast->m_target->m_kind == TypeNodeKind::Pointer;
                binding.m_is_view = cast->m_target != nullptr && cast->m_target->is_view();
            } else if (const auto *attempt = fast_cast<const IntrinsicCallExpr *>(var->m_initializer);
                       attempt != nullptr && text_of(attempt->m_name) == "try") {
                // `var s = try make(...)`: the Ok type of the `T!E` that `make` returns
                if (const StaticType ok = infer_type(attempt); ok.m_kind == StaticType::Kind::Named && m_pass0.find_class(ok.m_name, ok.m_module) != nullptr) binding.m_type_name = ok.m_name;
            } else if (const auto *call = fast_cast<const CallExpr *>(var->m_initializer)) {
                // `var buffer = Buffer::with_capacity(8);`: a call of a named function that returns a class builds a value of that class
                if (const FunctionDeclNode *callee = resolve_callee(call); callee != nullptr && callee->m_return_type != nullptr &&
                                                                         callee->m_return_type->m_kind == TypeNodeKind::Path) {
                    if (const SymbolID returned = nominal_name(callee->m_return_type); m_pass0.find_class(returned, callee->m_return_type->m_decl_module) != nullptr) binding.m_type_name = returned;
                } else if (const ResolvedCall *method = find_resolved_call(call); method != nullptr && method->m_callee->m_return_type != nullptr &&
                                                                              method->m_callee->m_return_type->m_kind == TypeNodeKind::Path) {
                    // `var walk = values.iter();`: a method that returns a class (`Iter<T>`) builds a value of that class
                    if (const SymbolID returned = nominal_name(method->m_callee->m_return_type); m_pass0.find_class(returned, method->m_callee->m_return_type->m_decl_module) != nullptr) binding.m_type_name = returned;
                }
            } else if (const CallExpr *op = find_operator_call(var->m_initializer)) {
                // `var d = a + b;` of a class with `operator+`: a value of the class the operator returns
                if (const ResolvedCall *method = find_resolved_call(op); method != nullptr && method->m_callee->m_return_type != nullptr &&
                                                                       method->m_callee->m_return_type->m_kind == TypeNodeKind::Path) {
                    if (const SymbolID returned = nominal_name(method->m_callee->m_return_type); m_pass0.find_class(returned, method->m_callee->m_return_type->m_decl_module) != nullptr) binding.m_type_name = returned;
                }
            }
        }
        binding.m_constant = constant;
        binding.m_lambda = fast_cast<const LambdaExpr*>(var->m_initializer);
        if (const CaptureHold hold = capture_hold(var->m_initializer); hold.m_lambda != nullptr) {
            binding.m_holds = hold.m_lambda;   // a lambda that captures locals: it must not outlive them (check_lambda_return / _store)
            binding.m_holds_level = hold.m_level;
            binding.m_holds_name = hold.m_name;
        }
        if (var->m_type == nullptr && var->m_initializer != nullptr) binding.m_static_type = settle_tuple(infer_type(var->m_initializer));
        // Any other initializer whose inferred type is a class (`const r = await read();`): the binding names that class, so a
        // method of one of its fields (`r.buf.len()`) resolves as it does for a declared type.
        if (var->m_type == nullptr && binding.m_type_name == INVALID_SYMBOL_ID && binding.m_static_type.m_kind == StaticType::Kind::Named &&
            m_pass0.find_class(binding.m_static_type.m_name, binding.m_static_type.m_module) != nullptr) {
            binding.m_type_name = binding.m_static_type.m_name;
        }
        // `var r = it.next();`: a reference or pointer whose type is inferred is a view like a declared one, so writing through a
        // `&const T` / `*const T` it holds is an error, and the class it points to is known.
        if (var->m_type == nullptr && binding.m_static_type.is_view() && !binding.m_is_view) {
            binding.m_is_view = true;
            binding.m_is_const_view = binding.m_static_type.m_const;
            binding.m_is_pointer = binding.m_static_type.m_kind == StaticType::Kind::Pointer;
            if (const StaticType *target = binding.m_static_type.m_pointee.get(); binding.m_type_name == INVALID_SYMBOL_ID && target != nullptr &&
                target->m_kind == StaticType::Kind::Named && m_pass0.find_class(target->m_name, target->m_module) != nullptr) {
                binding.m_type_name = target->m_name;
            }
        }
        // A method of a generic class (`var r = walk.next();` on a `ConstIter<T>`) has no inferred type here, but its declared
        // result still says whether it is a reference and whether that is `&const` (`&auto T` depends on the receiver: left out).
        if (const auto *call = fast_cast<const CallExpr *>(var->m_initializer); var->m_type == nullptr && call != nullptr && !binding.m_is_view) {
            if (const ResolvedCall *resolved = find_resolved_call(call); resolved != nullptr && resolved->m_callee->m_return_type != nullptr) {
                const TypeNode *result = resolved->m_callee->m_return_type;
                if (result->is_view() && !result->m_is_auto) {
                    binding.m_is_view = true;
                    binding.m_is_const_view = result->is_const_view();
                    binding.m_is_pointer = result->m_kind == TypeNodeKind::Pointer;   // the pointee may be a type parameter: no class named
                }
            }
        }
        if (var->m_read_only_view) {   // `for (&const x in v)`: read-only even over the mutable `iter()`
            binding.m_is_view = true;
            binding.m_is_const_view = true;
        }
        // A `T?` initialized with a plain `T` starts out holding a value.
        if (var->m_type != nullptr && var->m_initializer != nullptr && binding.m_static_type.is_optional()) {
            const StaticType initial = infer_type(var->m_initializer);
            binding.m_narrowed = initial.known() && initial.m_kind != StaticType::Kind::Null && !initial.is_optional();
        }
        for (const AttributeNode& attr : var->m_attributes) {
            if (name_of(attr.m_name) != "unsafe_narrowed") {
                m_diag.error(attr.m_span, "T0037", "unknown attribute '@" + name_of(attr.m_name) + "' on a local variable (expected unsafe_narrowed)");
                continue;
            }
            // `@unsafe_narrowed var x: T? = ...`: its narrowing survives calls and writes through pointers
            if (!attr.m_args.empty()) m_diag.error(attr.m_span, "T0037", "'@unsafe_narrowed' takes no arguments");
            if (binding.m_static_type.known() && !binding.m_static_type.is_optional()) {
                m_diag.error(attr.m_span, "T0037", "'@unsafe_narrowed' applies to optional variables ('" + name_of(var->m_name) + "' is not one)");
            }
            binding.m_unsafe_narrowed = true;
        }
        SymbolBinding *declared = declare(binding);
        if (declared->m_narrowed) { declared->m_narrowed = false; narrow({var->m_name}); }
    }

    bool TypeCheckerPass2::check_range_loop(const ForStmt *loop) {
        // `__from < __to` is the condition of `a..b`, `__from <= __to` starts `a..=b` (see Parser::parse_for_range)
        const auto *test = fast_cast<const BinaryExpr *>(loop->m_condition);
        if (test == nullptr) {
            const auto *decl = fast_cast<const DeclStmt *>(loop->m_init);
            const auto *more = decl != nullptr ? fast_cast<const VarDeclNode *>(decl->m_decl) : nullptr;
            test = more != nullptr ? fast_cast<const BinaryExpr *>(more->m_initializer) : nullptr;
        }
        if (test == nullptr) return true;
        const StaticType from = infer_type(test->m_lhs);
        const StaticType to = infer_type(test->m_rhs);
        for (const StaticType *end: {&from, &to}) {
            if (!end->known()) continue;   // a type parameter: checked in each instance
            if (end->m_kind == StaticType::Kind::Int && !end->m_char) continue;
            m_diag.error(test->m_span, "T0038", "a range in a 'for' loop counts integers, found '" + describe(*end) + "'" +
                                       (end->m_kind == StaticType::Kind::Int ? "; loop over 'c as u32' and turn the number back with 'as'" : ""));
            return false;
        }
        const bool same = from.m_literal || to.m_literal || (from.m_bits == to.m_bits && from.m_signed == to.m_signed);
        if (from.known() && to.known() && !same) {
            m_diag.error(test->m_span, "T0038", "the two ends of a range must have the same type, found '" + describe(from) + "' and '" + describe(to) +
                                       "'; convert one with 'as'");
            return false;
        }
        return true;
    }

    const ClassDeclNode *TypeCheckerPass2::declared_class_of(const ExprNode *expr) {
        // The class an expression that is not checked yet will have, read from the declarations it calls: `range(0, n)`,
        // `v.walk().filter(f)` (each method's declared result). Null when that does not name a class.
        const auto *call = fast_cast<const CallExpr *>(expr);
        if (call == nullptr) return receiver_class(expr);
        if (const auto *id = fast_cast<const IdentifierExpr *>(call->m_callee)) {
            if (lookup(id->m_identifier) != nullptr) return nullptr;   // a variable holding a function
            const FunctionDeclNode *fn = m_pass0.find_function_from(m_namespace, id->m_identifier);
            return fn != nullptr ? class_named(fn->m_return_type) : nullptr;
        }
        if (const auto *member = fast_cast<const MemberExpr *>(call->m_callee)) {
            const ClassDeclNode *holder = receiver_class(member->m_object);
            if (holder == nullptr) holder = declared_class_of(member->m_object);
            const std::string method_name = name_of(member->m_member);
            if (holder == nullptr && (method_name == "walk" || method_name == "walkConst")) {
                StaticType held = infer_type(member->m_object);   // `a.walk()` of an array: a `View` of @std:core (built in, see lower_array_method)
                while (held.m_kind == StaticType::Kind::Reference && held.m_pointee) held = StaticType(*held.m_pointee);
                if (held.m_kind == StaticType::Kind::Array) return m_pass0.find_class(StringInterner::get().intern("View"));
            }
            if (holder == nullptr) return nullptr;
            const FunctionDeclNode *method = m_pass0.find_method_inherited(holder, member->m_member);
            return method != nullptr ? class_named(method->m_return_type) : nullptr;
        }
        return receiver_class(expr);
    }

    bool TypeCheckerPass2::take_sequence_loop(const ForStmt *loop, const ClassDeclNode *cls) {
        // A sequence (a view of @std:range, or any class with `next() -> T?` and no `iter()`): the loop pulls from a copy of it,
        // `for (var it = v; ; ) { var n = it.next(); if (n == null) { break; } var x = n; ... }` (see Parser::parse_for_in).
        if (cls == nullptr || loop->m_seq_init == nullptr || loop->m_body == nullptr || loop->m_body->m_statements.empty()) return false;
        auto &interner = StringInterner::get();
        if (m_pass0.find_method_inherited(cls, interner.intern("iter")) != nullptr ||
            m_pass0.find_method_inherited(cls, interner.intern("constIter")) != nullptr) return false;
        const FunctionDeclNode *next = m_pass0.find_method_inherited(cls, interner.intern("next"));
        if (next == nullptr || next->m_return_type == nullptr || next->m_return_type->m_kind != TypeNodeKind::Optional) return false;
        auto *element_decl = fast_cast<DeclStmt *>(loop->m_body->m_statements.front());
        auto *element = element_decl != nullptr ? fast_cast<VarDeclNode *>(element_decl->m_decl) : nullptr;
        if (element == nullptr) return false;
        if (loop->m_each == ForEachForm::Ref || loop->m_each == ForEachForm::ConstRef) {
            const std::string name = element->m_take_arity >= 0 ? "x" : name_of(element->m_name);
            m_diag.error(loop->m_span, "T0039", "cannot loop with '&" + std::string(loop->m_each == ForEachForm::ConstRef ? "const " : "") + name + "' over '" +
                                       name_of(cls->m_name) + "': a sequence gives values ('next()' returns them), not elements to refer to; write 'for (" +
                                       name + " in ...)' (a walk's values are pointers: 'walk()' gives '*T', 'walkConst()' '*const T')");
        }
        auto *changed = const_cast<ForStmt *>(loop);
        changed->m_init = loop->m_seq_init;
        changed->m_condition = nullptr;
        element->m_initializer = loop->m_seq_element;
        element->m_read_only_view = false;
        auto &statements = changed->m_body->m_statements;
        statements.insert(statements.begin(), {loop->m_seq_next, loop->m_seq_stop});
        changed->m_each = ForEachForm::None;   // a plain loop from here on (and if the tree is checked again)
        return true;
    }

    void TypeCheckerPass2::choose_for_each_iterator(const ForStmt *loop) {
        // The loop is `for (var it = v.iter(); it.hasNext(); ) { var x = it.next(); ... }` (see Parser::parse_for_in).
        const auto *cursor_decl = fast_cast<const DeclStmt *>(loop->m_init);
        const auto *cursor = cursor_decl != nullptr ? fast_cast<const VarDeclNode *>(cursor_decl->m_decl) : nullptr;
        const auto *start = cursor != nullptr ? fast_cast<const CallExpr *>(cursor->m_initializer) : nullptr;
        const auto *member = start != nullptr ? fast_cast<const MemberExpr *>(start->m_callee) : nullptr;
        if (member == nullptr) return;
        auto &interner = StringInterner::get();
        const SymbolID iter_name = interner.intern("iter");
        const SymbolID const_name = interner.intern("constIter");
        const ClassDeclNode *cls = receiver_class(member->m_object);
        if (take_sequence_loop(loop, cls != nullptr ? cls : declared_class_of(member->m_object))) return;
        if (cls == nullptr) return;   // not a class known here: `iter()` is looked up as written and its errors say what is missing

        const FunctionDeclNode *iter = m_pass0.find_method_inherited(cls, iter_name);
        const FunctionDeclNode *const_iter = m_pass0.find_method_inherited(cls, const_name);
        // The walk the loop takes is chosen here, before the call is checked; the tree is the one later passes lower.
        auto *start_member = const_cast<MemberExpr *>(member);

        // `iter()` is the one walk every loopable type has: a read-only collection makes its `iter()` give `&const T`.
        // `constIter()` is only the extra read-only walk of a collection whose `iter()` can change the elements.
        if (iter == nullptr) {
            if (const_iter != nullptr) {
                m_diag.error(loop->m_span, "T0040", "cannot loop over '" + name_of(cls->m_name) +
                                           "': it has 'constIter()' but no 'iter()'; a read-only collection names its walk 'iter()' "
                                           "and has its 'next()' give '&const T'");
                start_member->m_member = const_name;   // checked as the read-only walk, so the error is not repeated
            }
            return;   // neither: the call of `iter()` says it is missing
        }

        if (loop->m_each != ForEachForm::Ref) {
            // `x`, `const x`, `&const x`: nothing is changed through the iterator, so the read-only walk is enough when there is one
            // (it also works on a `&const` view); otherwise `iter()` is used and the loop variable stays read-only.
            if (const_iter != nullptr) start_member->m_member = const_name;
            return;
        }

        // `&x` changes the elements: it needs the mutable `iter()`, on a collection that may be changed, giving `&T`.
        std::string element = "x";
        if (loop->m_body != nullptr && !loop->m_body->m_statements.empty()) {
            if (const auto *decl = fast_cast<const DeclStmt *>(loop->m_body->m_statements.front())) {
                if (const auto *var = fast_cast<const VarDeclNode *>(decl->m_decl)) element = name_of(var->m_name);
            }
        }
        const std::string head = "cannot loop with '&" + element + "' over '" + name_of(cls->m_name) + "'";
        const std::string fix = "; write '&const " + element + "' to read the elements";
        if (iter->m_receiver.m_kind == ReceiverKind::ByMutRef && !receiver_is_mutable(member->m_object)) {
            m_diag.error(loop->m_span, "T0040", head + ": it is read-only here, and changing its elements needs the mutable 'iter()'" + fix);
            if (const_iter != nullptr) start_member->m_member = const_name;
            return;
        }
        const ClassDeclNode *walker = class_named(iter->m_return_type);
        const FunctionDeclNode *next = walker != nullptr ? m_pass0.find_method_inherited(walker, interner.intern("next")) : nullptr;
        if (next != nullptr && next->m_return_type != nullptr && next->m_return_type->is_const_view()) {
            m_diag.error(loop->m_span, "T0040", head + ": its 'iter()' gives read-only elements ('" + name_of(walker->m_name) +
                                       "::next' returns a const reference)" + fix);
        }
    }

    void TypeCheckerPass2::check_match(const MatchStmt *match) {
        check_match_arms(match->m_subject, match->m_arms, match->m_span, nullptr);
    }

    void TypeCheckerPass2::check_match_expression(const MatchExpr *match) {
        check_match_arms(match->m_subject, match->m_arms, match->m_span, match);
    }

    /// The shared work of both forms of `match`. `value` is the expression form (arms give values, whose common type
    /// becomes the type of `value`), or null for the statement form (arms are blocks).
    void TypeCheckerPass2::check_match_arms(const ExprNode *subject_expr, const std::vector<MatchArm> &arms, const SourceSpan &match_span,
                                            const MatchExpr *value) {
        check_expression(subject_expr);
        std::vector<std::pair<const ExprNode *, StaticType> > arm_types;   // expression form: each arm's value and its type
        const auto check_arm_body = [&](const MatchArm &arm) {
            if (value == nullptr) {
                check_block_scoped(arm.m_body);
            } else if (arm.m_value != nullptr) {
                check_final_expression(arm.m_value);
                if (never_returns(arm.m_value)) return;   // `_ => @unreachable()`: the other arms decide the type
                arm_types.emplace_back(arm.m_value, infer_type(arm.m_value));   // while the payload names are still in scope
            }
        };

        const EnumDeclNode *enum_decl = nullptr;
        SymbolID enum_name = INVALID_SYMBOL_ID;
        for (const MatchArm &arm: arms) {
            if (arm.m_wildcard || arm.m_path.size() != 2) continue;
            enum_name = arm.m_path[0];
            enum_decl = m_pass0.find_enum(enum_name);
            break;
        }

        // The value must be of the enum the arms name (when the checker can tell what it is).
        if (enum_decl != nullptr) {
            const StaticType subject = infer_type(subject_expr);
            using Kind = StaticType::Kind;
            const bool plain_other = subject.m_kind == Kind::Int || subject.m_kind == Kind::Float || subject.m_kind == Kind::Bool ||
                                     subject.m_kind == Kind::Void || subject.m_kind == Kind::Null || subject.m_kind == Kind::Function;
            if (plain_other || (subject.m_kind == Kind::Named && subject.m_name != enum_name)) {
                m_diag.error(subject_expr->m_span, "T0041", "match value has type '" + describe(subject) + "', but its arms name enum '" +
                                                       name_of(enum_name) + "'");
            }
        }

        // A pattern inside a pattern (`Shape::Circle(r)` in `Some(Shape::Circle(r))`, or `0`): names it binds are declared in the current
        // scope, enum paths and arities are checked, literals are type-checked.
        std::function<void(const MatchArm &)> check_nested;
        // The variants after the first in `Mode::Read | Mode::Write`: of the same enum, and no pattern of the group binds a name
        // (the arm has one body, and the variants need not carry the same values).
        const auto check_others = [&](const MatchArm &pattern) {
            if (pattern.m_others.empty()) return;
            const MatchBinding *name = first_payload_name(pattern);
            for (const MatchArm *other: pattern.m_others) {
                if (name == nullptr) name = first_payload_name(*other);
            }
            if (name != nullptr) {
                m_diag.error(name->m_span, "T0041", "'" + name_of(name->m_name) + "' cannot be named in a pattern with '|': write '_', or give each variant its own arm");
                return;
            }
            for (const MatchArm *other: pattern.m_others) {
                if (pattern.m_path.size() == 2 && other->m_path.size() == 2 && m_pass0.find_enum(other->m_path[0]) != nullptr &&
                    m_pass0.find_enum(other->m_path[0]) != m_pass0.find_enum(pattern.m_path[0])) {
                    m_diag.error(other->m_span, "T0041", "the variants joined with '|' must be of one enum: expected '" + name_of(pattern.m_path[0]) + "', found '" + name_of(other->m_path[0]) + "'");
                    continue;
                }
                check_nested(*other);
            }
        };
        check_nested = [&](const MatchArm &pattern) {
            check_others(pattern);
            for (const MatchAlternative &alternative: pattern.m_alternatives) {
                for (const ExprNode *bound: {alternative.m_low, alternative.m_high}) {
                    if (bound == nullptr) continue;
                    const ExprNode *shape = bound;
                    if (const auto *negated = fast_cast<const UnaryExpr *>(bound); negated != nullptr && negated->m_op == TokenKind::Minus) shape = negated->m_operand;
                    if (fast_cast<const IntegerLiteralExpr *>(shape) == nullptr && fast_cast<const FloatLiteralExpr *>(shape) == nullptr &&
                        fast_cast<const BooleanLiteralExpr *>(shape) == nullptr && fast_cast<const StringLiteralExpr *>(shape) == nullptr) {
                        m_diag.error(bound->m_span, "T0041", "a match pattern is a literal value (a number, character, string or 'true' / 'false'), a name, or 'Enum::Variant'");
                        continue;
                    }
                    check_expression(bound);
                }
            }
            if (pattern.m_path.size() != 2) return;   // the parser already said so (or a scalar pattern)
            const EnumDeclNode *inner_enum = m_pass0.find_enum(pattern.m_path[0]);
            const EnumVariant *inner_variant = nullptr;
            if (inner_enum == nullptr) {
                m_diag.error(pattern.m_span, "T0041", "'" + name_of(pattern.m_path[0]) + "' is not an enum, so '" + name_of(pattern.m_path[0]) + "::" + name_of(pattern.m_path[1]) + "' cannot be matched");
            } else {
                for (const EnumVariant &candidate: inner_enum->m_variants) {
                    if (candidate.m_name == pattern.m_path[1]) inner_variant = &candidate;
                }
                if (inner_variant == nullptr) m_diag.error(pattern.m_span, "T0041", "enum '" + name_of(pattern.m_path[0]) + "' has no variant '" + name_of(pattern.m_path[1]) + "'");
            }
            if (inner_variant != nullptr && pattern.m_has_bindings && pattern.m_bindings.size() != inner_variant->m_payload.size() &&
                !(pattern.m_bindings.empty() && may_be_empty(inner_enum, inner_variant))) {
                m_diag.error(pattern.m_span, "T0041", "variant '" + name_of(pattern.m_path[0]) + "::" + name_of(pattern.m_path[1]) + "' carries " + std::to_string(inner_variant->m_payload.size()) +
                                             " value(s), but the pattern binds " + std::to_string(pattern.m_bindings.size()));
            }
            const bool usable = inner_variant != nullptr && pattern.m_bindings.size() == inner_variant->m_payload.size();
            const bool generic_inner = inner_enum != nullptr && !inner_enum->m_type_params.empty();
            for (size_t i = 0; i < pattern.m_bindings.size(); ++i) {
                const MatchBinding &binding = pattern.m_bindings[i];
                if (binding.m_nested != nullptr) { check_nested(*binding.m_nested); continue; }
                if (binding.m_ignored) continue;
                if (lookup_in_current_scope(binding.m_name) != nullptr) {
                    m_diag.error(binding.m_span, "T0041", "'" + name_of(binding.m_name) + "' is bound twice in this pattern");
                    continue;
                }
                declare(make_binding(binding.m_name, usable && !generic_inner ? inner_variant->m_payload[i] : nullptr, BindingKind::Immutable, binding.m_span));
            }
        };
        bool wildcard_seen = false;
        bool scalar_match = false;     // some arm names values (`1 | 2`, a name) instead of enum variants
        bool true_seen = false;
        bool false_seen = false;
        const StaticType subject_type = infer_type(subject_expr);
        for (const MatchArm &arm: arms) {
            if (wildcard_seen) {
                m_diag.error(arm.m_span, "T0041", "this arm can never run: an earlier '_' arm already matches everything");
                continue;
            }
            const bool named = arm.m_binding != INVALID_SYMBOL_ID;
            if (arm.m_wildcard || named || !arm.m_alternatives.empty()) {
                scalar_match = scalar_match || named || !arm.m_alternatives.empty();
                if (enum_decl != nullptr && (named || !arm.m_alternatives.empty())) {
                    m_diag.error(arm.m_span, "T0041", "this pattern names a value, but the other arms name variants of enum '" + name_of(enum_name) + "'");
                }
                push_scope();
                if (named) {
                    SymbolBinding binding = make_binding(arm.m_binding, nullptr, BindingKind::Immutable, arm.m_span);
                    binding.m_static_type = subject_type;
                    declare(std::move(binding));
                }
                for (const MatchAlternative &alternative: arm.m_alternatives) {
                    for (const ExprNode *bound: {alternative.m_low, alternative.m_high}) {
                        if (bound == nullptr) continue;
                        const ExprNode *shape = bound;
                        if (const auto *negated = fast_cast<const UnaryExpr *>(bound); negated != nullptr && negated->m_op == TokenKind::Minus) shape = negated->m_operand;
                        const bool literal = fast_cast<const IntegerLiteralExpr *>(shape) != nullptr || fast_cast<const FloatLiteralExpr *>(shape) != nullptr ||
                                             fast_cast<const BooleanLiteralExpr *>(shape) != nullptr || fast_cast<const StringLiteralExpr *>(shape) != nullptr;
                        if (!literal) {
                            m_diag.error(bound->m_span, "T0041", "a match pattern is a literal value (a number, character, string or 'true' / 'false'), a name, or 'Enum::Variant'");
                            continue;
                        }
                        check_expression(bound);
                        if (const auto *flag = fast_cast<const BooleanLiteralExpr *>(shape); flag != nullptr && arm.m_guard == nullptr) {
                            (flag->m_value ? true_seen : false_seen) = true;
                        }
                    }
                }
                if (arm.m_guard != nullptr) check_expression(arm.m_guard);
                check_arm_body(arm);
                pop_scope();
                if ((arm.m_wildcard || named) && arm.m_guard == nullptr) wildcard_seen = true;
                continue;
            }
            if (arm.m_path.size() != 2) { // the parser already said so
                check_arm_body(arm);
                continue;
            }

            const EnumDeclNode *arm_enum = m_pass0.find_enum(arm.m_path[0]);
            const EnumVariant *variant = nullptr;
            if (arm_enum == nullptr) {
                m_diag.error(arm.m_span, "T0041", "'" + name_of(arm.m_path[0]) + "' is not an enum, so '" + name_of(arm.m_path[0]) + "::" +
                                         name_of(arm.m_path[1]) + "' cannot be matched");
            } else if (arm_enum != enum_decl) {
                m_diag.error(arm.m_span, "T0041", "all arms of a match must name the same enum: expected '" + name_of(enum_name) + "', found '" +
                                         name_of(arm.m_path[0]) + "'");
            } else {
                check_access(arm_enum, arm.m_span, "type", name_of(arm.m_path[0]));
                for (const EnumVariant &candidate: arm_enum->m_variants) {
                    if (candidate.m_name == arm.m_path[1]) variant = &candidate;
                }
                if (variant == nullptr) {
                    m_diag.error(arm.m_span, "T0041", "enum '" + name_of(arm.m_path[0]) + "' has no variant '" + name_of(arm.m_path[1]) + "'");
                }
            }

            if (variant != nullptr && arm.m_has_bindings && arm.m_bindings.size() != variant->m_payload.size() &&
                !(arm.m_bindings.empty() && may_be_empty(arm_enum, variant))) {
                m_diag.error(arm.m_span, "T0041", "variant '" + name_of(arm.m_path[0]) + "::" + name_of(arm.m_path[1]) + "' carries " +
                                         std::to_string(variant->m_payload.size()) + " value(s), but the pattern binds " +
                                         std::to_string(arm.m_bindings.size()));
            }

            push_scope();   // the payload names live in a scope around the arm's block
            check_others(arm);
            if (variant != nullptr && arm.m_bindings.size() == variant->m_payload.size()) {
                const bool generic = !arm_enum->m_type_params.empty();   // payload types name type parameters: left unknown
                for (const auto& [binding, payload] : std::views::zip(arm.m_bindings, variant->m_payload)) {
                    if (binding.m_nested != nullptr) { check_nested(*binding.m_nested); continue; }
                    if (binding.m_ignored) continue;
                    if (lookup_in_current_scope(binding.m_name) != nullptr) {
                        m_diag.error(binding.m_span, "T0041", "'" + name_of(binding.m_name) + "' is bound twice in this pattern");
                        continue;
                    }
                    declare(make_binding(binding.m_name, generic ? nullptr : payload, BindingKind::Immutable, binding.m_span));
                }
            } else {
                for (const MatchBinding &binding: arm.m_bindings) {   // arity error: still declare the names so the body is checked
                    if (binding.m_nested != nullptr) { check_nested(*binding.m_nested); continue; }
                    if (!binding.m_ignored && lookup_in_current_scope(binding.m_name) == nullptr) {
                        declare(make_binding(binding.m_name, nullptr, BindingKind::Immutable, binding.m_span));
                    }
                }
            }
            if (arm.m_guard != nullptr) check_expression(arm.m_guard);   // sees the payload names
            check_arm_body(arm);
            pop_scope();
        }

        if (scalar_match && !wildcard_seen && !(true_seen && false_seen)) {
            m_diag.error(match_span, "T0041", "match is not exhaustive: values are not all listed (add a '_' arm, or a name that takes the rest)");
        }

        // Coverage looks inside the patterns: `Full(Shape::Circle(r))`, `Full(Shape::Square(..))` and `Full(Shape::Empty)`
        // together cover `Full`. An arm with a guard may not run, so it covers nothing.
        bool patterns_known = true;   // false: some pattern names a variant that does not exist (reported above)
        std::function<CoverPattern(const MatchArm &)> reduce;
        const auto reduce_variant = [&](const MatchArm &pattern) {
            CoverPattern out;
            const EnumDeclNode *en = pattern.m_path.size() == 2 ? m_pass0.find_enum(pattern.m_path[0]) : nullptr;
            for (size_t v = 0; en != nullptr && v < en->m_variants.size(); ++v) {
                if (en->m_variants[v].m_name != pattern.m_path[1]) continue;
                out.m_kind = CoverPattern::Kind::Variant;
                out.m_enum = en;
                out.m_variant = v;
            }
            if (out.m_kind != CoverPattern::Kind::Variant) {
                patterns_known = false;
                return CoverPattern{};
            }
            for (const MatchBinding &binding: pattern.m_bindings) {
                out.m_inside.push_back(binding.m_nested != nullptr ? reduce(*binding.m_nested) : CoverPattern{});
            }
            return out;
        };
        reduce = [&](const MatchArm &pattern) {
            if (pattern.m_wildcard || pattern.m_binding != INVALID_SYMBOL_ID) return CoverPattern{};
            CoverPattern several;
            several.m_kind = CoverPattern::Kind::Or;
            for (const MatchAlternative &alternative: pattern.m_alternatives) several.m_inside.push_back(cover_value(alternative));
            if (pattern.m_alternatives.empty()) {
                several.m_inside.push_back(reduce_variant(pattern));
                for (const MatchArm *other: pattern.m_others) several.m_inside.push_back(reduce_variant(*other));
            }
            return several.m_inside.size() == 1 ? CoverPattern(several.m_inside.front()) : several;
        };
        std::vector<CoverPattern> reduced;   // one per arm
        for (const MatchArm &arm: arms) reduced.push_back(reduce(arm));

        CoverSearch search;
        std::vector<CoverRow> covered;       // the arms without a guard so far, one row each
        const auto same_variant = [](const CoverPattern &a, const CoverPattern &b) {
            return a.m_kind == CoverPattern::Kind::Variant && b.m_kind == a.m_kind && a.m_enum == b.m_enum && a.m_variant == b.m_variant;
        };
        for (size_t i = 0; i < arms.size() && patterns_known && !search.gave_up(); ++i) {
            const CoverPattern &pattern = reduced[i];
            if (pattern.m_kind == CoverPattern::Kind::Any) {   // `_` after every variant is allowed: it stands for variants added later
                if (arms[i].m_guard != nullptr) continue;
                break;                                         // what follows is reported above
            }
            if (!search.useful(covered, {&pattern})) {
                const auto is_plain = [](const MatchArm &arm) { return std::ranges::none_of(arm.m_bindings, [](const MatchBinding &b) { return b.m_nested != nullptr; }); };
                const bool plain = is_plain(arms[i]) && std::ranges::any_of(std::views::iota(size_t{0}, i), [&](size_t j) {
                    return arms[j].m_guard == nullptr && is_plain(arms[j]) && same_variant(reduced[j], pattern);
                });
                const std::string variant = arms[i].m_path.size() == 2 ? name_of(arms[i].m_path[0]) + "::" + name_of(arms[i].m_path[1]) : "";
                m_diag.error(arms[i].m_span, "T0041", plain ? "variant '" + variant + "' is already handled by an earlier arm"
                                                   : std::string("this arm can never run: the arms before it already take every value it matches"));
            } else if (pattern.m_kind == CoverPattern::Kind::Or) {
                std::vector<CoverRow> before = covered;
                for (size_t k = 0; k < pattern.m_inside.size(); ++k) {
                    if (!search.useful(before, {&pattern.m_inside[k]})) {
                        const SourceSpan at = !arms[i].m_alternatives.empty() ? arms[i].m_alternatives[k].m_low->m_span : k == 0 ? arms[i].m_span : arms[i].m_others[k - 1]->m_span;
                        m_diag.error(at, "T0041", "this part of the pattern can never match: the patterns before it already take every value it matches");
                    }
                    before.push_back({&pattern.m_inside[k]});
                }
            }
            if (arms[i].m_guard == nullptr) covered.push_back({&pattern});
        }

        if (!wildcard_seen && enum_decl != nullptr) {
            // every variant that is not covered is named (the first missing value inside each)
            std::vector<const CoverPattern *> flat;
            for (size_t i = 0; i < arms.size(); ++i) {
                if (arms[i].m_guard != nullptr) continue;
                if (reduced[i].m_kind != CoverPattern::Kind::Or) flat.push_back(&reduced[i]);
                else for (const CoverPattern &one: reduced[i].m_inside) flat.push_back(&one);
            }
            std::string missing;
            for (size_t v = 0; v < enum_decl->m_variants.size(); ++v) {
                const size_t arity = enum_decl->m_variants[v].m_payload.size();
                std::vector<CoverRow> specialized;
                for (const CoverPattern *pattern: flat) {
                    if (pattern->m_kind == CoverPattern::Kind::Any) {
                        specialized.emplace_back(arity, &ANY_PATTERN);
                    } else if (pattern->m_kind == CoverPattern::Kind::Variant && pattern->m_enum == enum_decl && pattern->m_variant == v) {
                        CoverRow row;
                        for (size_t i = 0; i < arity; ++i) row.push_back(i < pattern->m_inside.size() ? &pattern->m_inside[i] : &ANY_PATTERN);
                        specialized.push_back(std::move(row));
                    }
                }
                const bool named_somewhere = !specialized.empty();
                const auto inner = search.uncovered(std::move(specialized), arity);
                if (!inner) continue;
                std::string text = name_of(enum_name) + "::" + name_of(enum_decl->m_variants[v].m_name);
                // a variant no arm names is written alone; one whose inside is partly covered shows what is left
                if (named_somewhere && arity > 0) {
                    text += "(";
                    for (size_t i = 0; i < arity; ++i) text += (i == 0 ? "" : ", ") + (*inner)[i];
                    text += ")";
                }
                missing += (missing.empty() ? "" : ", ") + text;
            }
            if (!missing.empty()) {
                m_diag.error(match_span, "T0041", "match is not exhaustive: missing " + missing + " (or add a '_' arm)");
            } else if (search.gave_up()) {
                m_diag.error(match_span, "T0041", "the patterns of this match combine in too many ways to check that every value is covered: add a '_' arm ('_ => { @unreachable(); }' when nothing is left)");
            }
        }

        if (value == nullptr) return;

        // Expression form: the first arm with a known type (a plain value rather than `null`, a typed one rather than a
        // literal) sets the type of the whole `match`, and every other arm must convert to it.
        using Kind = StaticType::Kind;
        const StaticType *result = nullptr;
        for (const auto &[node, type]: arm_types) {
            if (!type.known() || type.m_kind == Kind::Null) continue;
            if (result == nullptr || (result->m_literal && !type.m_literal)) result = &type;
            if (!result->m_literal) break;
        }
        StaticType merged;
        if (result != nullptr) {
            merged = *result;
            for (const auto &[node, type]: arm_types) {
                if (!type.known() || &type == result) continue;
                const std::string reason = conversion_error(merged, type);
                if (!reason.empty()) m_diag.error(node->m_span, "T0041", "the arms of a match give different types: " + reason);
            }
        } else if (!arm_types.empty() && arm_types.front().second.m_kind == Kind::Null) {
            merged = arm_types.front().second;
        }
        m_expr_types[value] = merged;   // assign, not emplace: an earlier query may have cached 'unknown'
    }

    bool TypeCheckerPass2::never_returns(const ExprNode *expr) const {
        if (const auto *intrinsic = fast_cast<const IntrinsicCallExpr *>(expr)) return intrinsic->m_type == nullptr && text_of(intrinsic->m_name) == "unreachable";
        const auto *call = fast_cast<const CallExpr *>(expr);
        const FunctionDeclNode *callee = call != nullptr ? resolve_callee(call) : nullptr;
        return callee != nullptr && callee->m_return_type != nullptr && callee->m_return_type->m_kind == TypeNodeKind::Never;
    }

    void TypeCheckerPass2::check_final_expression(const ExprNode *expr) {
        if (const auto *intrinsic = fast_cast<const IntrinsicCallExpr *>(expr); intrinsic != nullptr && never_returns(expr)) {
            if (!intrinsic->m_args.empty()) m_diag.error(intrinsic->m_span, "T0042", "'@unreachable()' takes no arguments (to stop with a message, call 'Panic::abort(\"...\")')");
            return;
        }
        check_expression(expr);
    }

    bool TypeCheckerPass2::always_returns(const std::vector<StmtNode *> &stmts) const {
        for (const StmtNode *stmt: stmts) {
            if (stmt_always_returns(stmt)) return true;
        }
        return false;
    }

    bool TypeCheckerPass2::stmt_always_returns(const StmtNode *stmt) const {
        if (stmt == nullptr) return false;
        if (fast_cast<const ReturnStmt *>(stmt) != nullptr) return true;
        if (fast_cast<const PackForStmt *>(stmt) != nullptr) return false;   // the pack may be empty
        if (const auto *block = fast_cast<const BlockStmt *>(stmt)) return always_returns(block->m_statements);
        if (const auto *if_stmt = fast_cast<const IfStmt *>(stmt)) {
            return if_stmt->m_else != nullptr && stmt_always_returns(if_stmt->m_then) && stmt_always_returns(
                       if_stmt->m_else);
        }
        if (const auto *match = fast_cast<const MatchStmt *>(stmt)) {
            // Exhaustiveness is checked where the match is checked, so every arm returning is enough here.
            if (match->m_arms.empty()) return false;
            for (const MatchArm &arm: match->m_arms) {
                if (!stmt_always_returns(arm.m_body)) return false;
            }
            return true;
        }
        if (const auto *conditional = fast_cast<const ConditionalStmt *>(stmt)) {
            if (on_types(conditional)) {
                // whichever branch an instance takes must return; without an `@else`, none may be taken
                if (conditional->m_branches.empty() || conditional->m_branches.back().m_condition != nullptr ||
                    conditional->m_branches.back().m_constraint != nullptr) {
                    return false;
                }
                return std::ranges::all_of(conditional->m_branches, [this](const ConditionalBranch &branch) { return always_returns(branch.m_body); });
            }
            const ConditionalBranch *branch = select_branch(conditional, /*report=*/false);
            return branch != nullptr && always_returns(branch->m_body);
        }
        if (const auto *expr_stmt = fast_cast<const ExprStmt *>(stmt)) {
            return never_returns(expr_stmt->m_expr);
        }
        // `while (true) { ... return x; ... }`: nothing after the loop runs, as after Rust's `loop` without a `break`
        return m_endless_loops.contains(stmt);
    }

    namespace {
        /// Does `stmt` hold a `break` that leaves the loop whose body it is part of? The `break` of a nested loop belongs to
        /// that loop, and a lambda's body is an expression, never walked here, so its `break` cannot leave the loop either.
        bool breaks_out(const StmtNode *stmt) {
            if (stmt == nullptr) return false;
            if (fast_cast<const BreakStmt *>(stmt) != nullptr) return true;
            if (fast_cast<const WhileStmt *>(stmt) != nullptr || fast_cast<const ForStmt *>(stmt) != nullptr) return false;
            if (const auto *block = fast_cast<const BlockStmt *>(stmt)) {   // `@for` too: it is not a loop, `break` passes through it
                return std::ranges::any_of(block->m_statements, [](const StmtNode *inner) { return breaks_out(inner); });
            }
            if (const auto *if_stmt = fast_cast<const IfStmt *>(stmt)) return breaks_out(if_stmt->m_then) || breaks_out(if_stmt->m_else);
            if (const auto *match = fast_cast<const MatchStmt *>(stmt)) {
                return std::ranges::any_of(match->m_arms, [](const MatchArm &arm) { return breaks_out(arm.m_body); });
            }
            if (const auto *conditional = fast_cast<const ConditionalStmt *>(stmt)) {
                // every branch, also those `@if` drops: a `break` that an instance of a generic may keep ends the loop
                return std::ranges::any_of(conditional->m_branches, [](const ConditionalBranch &branch) {
                    return std::ranges::any_of(branch.m_body, [](const StmtNode *inner) { return breaks_out(inner); });
                });
            }
            return false;
        }
    } // namespace

    bool TypeCheckerPass2::may_be_constant(const ExprNode *expr) {
        if (expr == nullptr) return false;
        if (fast_cast<const IntegerLiteralExpr *>(expr) != nullptr || fast_cast<const BooleanLiteralExpr *>(expr) != nullptr ||
            fast_cast<const FloatLiteralExpr *>(expr) != nullptr || fast_cast<const PathExpr *>(expr) != nullptr) {
            return true;   // (a path `ns::LIMIT`: the evaluator decides)
        }
        if (const auto *id = fast_cast<const IdentifierExpr *>(expr)) {
            if (const SymbolBinding *binding = lookup(id->m_identifier)) return binding->m_constant.has_value();
            return m_pass0.definitions().contains(id->m_identifier);
        }
        if (const auto *unary = fast_cast<const UnaryExpr *>(expr)) return unary->m_op != TokenKind::Star && unary->m_op != TokenKind::Ampersand && may_be_constant(unary->m_operand);
        if (const auto *binary = fast_cast<const BinaryExpr *>(expr)) return binary->m_op != TokenKind::Equal && may_be_constant(binary->m_lhs) && may_be_constant(binary->m_rhs);
        if (const auto *cast = fast_cast<const CastExpr *>(expr)) return may_be_constant(cast->m_operand);
        if (fast_cast<const IntrinsicCallExpr *>(expr) != nullptr) return true;   // `@size_of(T)`, ...: the evaluator decides
        if (const auto *call = fast_cast<const CallExpr *>(expr)) {
            // a call of a `constx fn` whose arguments may all be constants (`square(SIDE)`)
            SymbolID name = INVALID_SYMBOL_ID;
            if (const auto *id = fast_cast<const IdentifierExpr *>(call->m_callee)) name = id->m_identifier;
            else if (const auto *path = fast_cast<const PathExpr *>(call->m_callee); path != nullptr && !path->m_segments.empty()) name = path->m_segments.back();
            if (name == INVALID_SYMBOL_ID) return false;
            for (const CallArg &arg : call->m_args) {
                if (!may_be_constant(arg.m_expr)) return false;
            }
            for (const auto &[key, fn] : m_pass0.const_functions()) {
                if (fn != nullptr && fn->m_name == name) return true;
            }
            return false;
        }
        return false;
    }

    bool TypeCheckerPass2::array_is_read_only(const ExprNode *object) {
        while (object != nullptr) {
            if (const auto *id = fast_cast<const IdentifierExpr *>(object)) {
                const SymbolBinding *binding = lookup(id->m_identifier);
                if (binding != nullptr) return binding->m_is_view ? binding->m_is_const_view : binding->m_binding_kind != BindingKind::Mutable;
                const VarDeclNode *global = m_pass0.find_global_from(m_namespace, id->m_identifier);
                return global != nullptr && global->m_kind != BindingKind::Mutable;
            }
            const StaticType seen = infer_type(object);
            if ((seen.m_kind == StaticType::Kind::Reference || seen.m_kind == StaticType::Kind::Pointer) && seen.m_const) return true;
            if (const auto *member = fast_cast<const MemberExpr *>(object)) object = member->m_object;
            else if (const auto *index = fast_cast<const IndexExpr *>(object)) object = index->m_base;
            else return false;   // a call's result, a temporary: the caller owns it
        }
        return false;
    }

    void TypeCheckerPass2::note_endless_loop(const StmtNode *loop, const ExprNode *condition, const BlockStmt *body) {
        if (breaks_out(body)) return;
        if (condition != nullptr) {
            if (const auto *literal = fast_cast<const BooleanLiteralExpr *>(condition)) {
                if (!literal->m_value) return;
            } else {
                // `while (RUNNING)` with `constx RUNNING = true;`: the names in scope decide, a local hides a constant
                if (!may_be_constant(condition)) return;   // `i < n`: most loops stop here, without copying the constants
                const ConstTable constants = visible_constants(); // must outlive the evaluator, which keeps a reference
                const ConstEvaluator evaluator(constants, m_diag, m_pass0.target().m_pointer_width, m_namespace, &m_pass0.const_functions());
                const auto value = evaluator.evaluate(condition, /*report=*/false);
                if (!value || !value->truthy()) return;
            }
        }
        m_endless_loops.insert(loop);
    }
} // namespace fool
