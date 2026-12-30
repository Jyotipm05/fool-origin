/**
 * @file TypeCheckerMatch.cpp
 * @brief Pass 2: match statement/expression checking and pattern exhaustiveness (split out of TypeChecker.cpp).
 */

module;

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <ranges>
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

        /// `Ok(T)` of a generic enum holds nothing where `T` is `void` (`void!E`), so `Result::Ok()` may be written: the instance decides.
        bool may_be_empty(const EnumDeclNode *en, const EnumVariant *variant) {
            return std::ranges::all_of(variant->m_payload, [en](const TypeNode *payload) {
                return payload != nullptr && payload->m_kind == TypeNodeKind::Path && payload->m_path.size() == 1 &&
                       std::ranges::any_of(en->m_type_params, [payload](const GenericParam &p) { return p.m_name == payload->m_path[0]; });
            });
        }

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

    } // namespace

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

} // namespace fool
