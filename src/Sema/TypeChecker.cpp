//
// Created by jmbab on 06-11-2026.
//

/**
 * @file TypeChecker.cpp
 * @brief Pass 2 (part 1): declaration consistency, scopes, function bodies and statements.
 */

module;
#include <algorithm>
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
        /// a boolean, or other values (numbers, strings: they never cover their type).
        struct CoverPattern {
            enum class Kind : uint8_t { Any, Variant, Bool, Values };
            Kind m_kind{Kind::Any};
            const EnumDeclNode* m_enum{nullptr};
            size_t m_variant{0};
            bool m_bool{false};
            std::vector<CoverPattern> m_inside;
        };
        using CoverRow = std::vector<const CoverPattern*>;
        const CoverPattern ANY_PATTERN{};

        /// The first value the rows do not match, one text per column (`Slot::Full(Shape::Empty)`, `_`), or nothing when they
        /// match every value. A column's type is learned from its patterns: a variant names its enum, `true` / `false` a bool.
        std::optional<std::vector<std::string>> uncovered(const std::vector<CoverRow>& rows, size_t width, int depth = 0) {
            if (width == 0) return rows.empty() ? std::optional<std::vector<std::string>>(std::vector<std::string>{}) : std::nullopt;
            if (depth > 64) return std::nullopt;   // deeper than any real pattern: do not report
            const EnumDeclNode* en = nullptr;
            bool boolean = false;
            for (const CoverRow& row : rows) {
                if (row[0]->m_kind == CoverPattern::Kind::Variant && en == nullptr) en = row[0]->m_enum;
                if (row[0]->m_kind == CoverPattern::Kind::Bool) boolean = true;
            }
            const auto rest_of = [](const CoverRow& row) { return CoverRow(row.begin() + 1, row.end()); };
            if (en != nullptr) {
                for (size_t v = 0; v < en->m_variants.size(); ++v) {
                    const size_t arity = en->m_variants[v].m_payload.size();
                    std::vector<CoverRow> specialized;
                    for (const CoverRow& row : rows) {
                        CoverRow next;
                        if (row[0]->m_kind == CoverPattern::Kind::Any) {
                            next.assign(arity, &ANY_PATTERN);
                        } else if (row[0]->m_kind == CoverPattern::Kind::Variant && row[0]->m_enum == en && row[0]->m_variant == v) {
                            for (size_t i = 0; i < arity; ++i) next.push_back(i < row[0]->m_inside.size() ? &row[0]->m_inside[i] : &ANY_PATTERN);
                        } else {
                            continue;
                        }
                        for (const CoverPattern* tail : rest_of(row)) next.push_back(tail);
                        specialized.push_back(std::move(next));
                    }
                    if (auto missing = uncovered(specialized, arity + width - 1, depth + 1)) {
                        std::string text = name_of(en->m_name) + "::" + name_of(en->m_variants[v].m_name);
                        if (arity > 0) {
                            text += "(";
                            for (size_t i = 0; i < arity; ++i) text += (i == 0 ? "" : ", ") + (*missing)[i];
                            text += ")";
                        }
                        std::vector<std::string> out{text};
                        out.insert(out.end(), missing->begin() + static_cast<std::ptrdiff_t>(arity), missing->end());
                        return out;
                    }
                }
                return std::nullopt;
            }
            if (boolean) {
                for (const bool value : {true, false}) {
                    std::vector<CoverRow> specialized;
                    for (const CoverRow& row : rows) {
                        if (row[0]->m_kind == CoverPattern::Kind::Any || (row[0]->m_kind == CoverPattern::Kind::Bool && row[0]->m_bool == value)) specialized.push_back(rest_of(row));
                    }
                    if (auto missing = uncovered(specialized, width - 1, depth + 1)) {
                        missing->insert(missing->begin(), value ? "true" : "false");
                        return missing;
                    }
                }
                return std::nullopt;
            }
            std::vector<CoverRow> others;   // numbers, strings: only `_` or a name covers them
            for (const CoverRow& row : rows) {
                if (row[0]->m_kind == CoverPattern::Kind::Any) others.push_back(rest_of(row));
            }
            if (auto missing = uncovered(others, width - 1, depth + 1)) {
                missing->insert(missing->begin(), "_");
                return missing;
            }
            return std::nullopt;
        }

        /// The built-in scalar type names (`void` included).
        bool is_primitive_type_name(const std::string_view name) {
            constexpr std::array<std::string_view, 16> names{"bool", "void", "i8", "i16", "i32", "i64", "isize",
                                                            "u8", "u16", "u32", "u64", "usize", "f32", "f64", "char8", "char"};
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
            sig += receiver_text(fn->m_receiver.m_kind);
            sig += "(";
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

        /// A type as written, with the names of `substitution` replaced: how an interface's signature reads for one `impl`.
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
            }
            return out;
        }

        /// `Interface<Args> for Owner<Args>`: the pair an `impl` promises, as written; two `impl`s with the same text are the same promise.
        std::string impl_pair_text(const ImplDeclNode &impl) {
            auto with_args = [](const SymbolID name, const std::vector<GenericArg> &args) {
                std::string out = name_of(name);
                if (args.empty()) return out;
                out += "<";
                for (size_t k = 0; k < args.size(); ++k) out += (k == 0 ? "" : ", ") + render_type(args[k].m_type, {});
                return out + ">";
            };
            return with_args(impl.m_interface, impl.m_interface_args) + " for " + with_args(impl.m_owner, impl.m_owner_args);
        }

        std::string file_and_line(const DeclNode &decl) {
            const std::string file = decl.m_file.empty() ? std::string("<input>") : std::filesystem::path(decl.m_file).filename().string();
            return file + ":" + std::to_string(decl.m_span.m_start.m_line);
        }

        bool has_extension(const DeclNode &decl, const std::string_view extension) {
            return !decl.m_file.empty() && std::filesystem::path(decl.m_file).extension() == std::filesystem::path(extension);
        }

        /// The package a declaration belongs to, for the orphan rule: the standard library (a module named `std` or `std:...`, which also
        /// owns the scalar types) is one package; any other file belongs to the folder of the nearest `fool.toml` above it, and files
        /// with no `fool.toml` above them all belong to the one program being built (the empty key).
        std::string package_of(const DeclNode &decl) {
            const std::string_view module = text_of(decl.m_module);
            if (module == "std" || module.starts_with("std:")) return "@std";
            if (decl.m_file.empty()) return {};
            static std::unordered_map<std::string, std::string> cache;   // folder -> its package
            std::error_code ec;
            const std::filesystem::path start = std::filesystem::absolute(std::filesystem::path(decl.m_file), ec).parent_path();
            const std::string start_key = start.string();
            if (const auto found = cache.find(start_key); found != cache.end()) return found->second;
            std::string package;
            for (std::filesystem::path dir = start; !dir.empty(); dir = dir.parent_path()) {
                if (std::filesystem::exists(dir / "fool.toml", ec)) { package = dir.lexically_normal().string(); break; }
                if (dir == dir.parent_path()) break;
            }
            cache.emplace(start_key, package);
            return package;
        }

        std::string describe_package(const std::string &package) {
            if (package == "@std") return "the standard library";
            if (package.empty()) return "this program";
            return "the package in '" + package + "'";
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
            m_diag.error(span, std::string(what) + " '" + name + "' is visible only in its package (it is written `pkg`); declare it `pub` to use it from another package");
            note_declared_here(decl->m_file, decl->m_span, name, "`pkg`");
        } else if (m_pass0.is_module_visible(decl)) {
            m_diag.error(span, std::string(what) + " '" + name + "' is visible only in its module '" + module +
                               "' (it is written `mod`); declare it `pkg` or `pub` to use it from another module");
            note_declared_here(decl->m_file, decl->m_span, name, "`mod`");
        } else {
            m_diag.error(span, std::string(what) + " '" + name + "' is private to '" + file +
                               "'; declare it `pub` to use it from another file (or `mod` for this module, `pkg` for this package)");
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
                if (m_strict_types && decl == nullptr && !is_parameter && type->m_path.size() == 1 && !is_primitive_type_name(text_of(name)) &&
                    m_pass0.find_type_alias(name) == nullptr) {   // an alias that did not expand was reported where it was resolved
                    m_diag.error(span, "unknown type '" + name_of(name) + "'");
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
        if (const auto *id = dynamic_cast<const IdentifierExpr *>(expr)) {
            const SymbolBinding *binding = lookup(id->m_identifier);
            if (binding == nullptr) return std::nullopt;
            return binding->m_binding_kind != BindingKind::Mutable;
        }
        const ExprNode *base = nullptr;
        if (const auto *member = dynamic_cast<const MemberExpr *>(expr)) base = member->m_object;
        else if (const auto *index = dynamic_cast<const IndexExpr *>(expr)) base = index->m_base;
        else if (const auto *unary = dynamic_cast<const UnaryExpr *>(expr); unary != nullptr && unary->m_op == TokenKind::Star) {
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
                    m_diag.error(arg.m_value->m_span, "the condition of '@if_type' must be a 'bool' constant, not '" + describe(condition) + "'");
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
            if (const auto *cls = dynamic_cast<const ClassDeclNode *>(type)) return std::string(cls->m_is_struct ? "struct" : "class") + " '" + name_of(cls->m_name) + "'";
            if (const auto *en = dynamic_cast<const EnumDeclNode *>(type)) return "enum '" + name_of(en->m_name) + "'";
            return "type";
        }

        /// The bare name of a class, struct or enum declaration.
        std::string type_name(const DeclNode *type) {
            if (const auto *cls = dynamic_cast<const ClassDeclNode *>(type)) return name_of(cls->m_name);
            if (const auto *en = dynamic_cast<const EnumDeclNode *>(type)) return name_of(en->m_name);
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
                                                const SourceSpan span, bool &settled) const {
        settled = false;
        // A member is never more visible than its type.
        if (is_limited_by_type(type)) {
            m_diag.error(span, "method '" + method_name + "' is " + type_limit_words(type) + ": a member is never more visible than its type");
            note_declared_here(type->m_file, type->m_span, type_name(type), type_limit_mark(type));
            return true;
        }
        // The functions of `impl Interface for Type` are as visible as the interface: callable wherever its name is.
        if (method->m_implements == INVALID_SYMBOL_ID) return false;
        settled = true;
        const InterfaceDeclNode *interface = m_pass0.find_interface(method->m_implements, method->m_module);
        if (interface == nullptr || m_pass0.is_accessible(interface, m_diag.current_file())) return false;
        const std::string interface_name = name_of(method->m_implements);
        if (m_pass0.is_package_visible(interface)) {
            m_diag.error(span, "method '" + method_name + "' keeps the promise of 'pkg interface " + interface_name + "' and is visible only in its package");
            note_declared_here(interface->m_file, interface->m_span, interface_name, "`pkg`");
        } else if (m_pass0.is_module_visible(interface)) {
            m_diag.error(span, "method '" + method_name + "' keeps the promise of 'mod interface " + interface_name + "' and is visible only in its module");
            note_declared_here(interface->m_file, interface->m_span, interface_name, "`mod`");
        } else {
            m_diag.error(span, "method '" + method_name + "' keeps the promise of interface '" + interface_name + "', which is private to '" +
                               std::filesystem::path(std::string(interface->m_file)).filename().string() + "'");
            note_declared_here(interface->m_file, interface->m_span, interface_name);
        }
        return true;
    }

    void TypeCheckerPass2::check_field_access(const ClassDeclNode *cls, const ParameterDecl &field,
                                              const SourceSpan span) const {
        if (cls->m_file.empty() || is_own_code(cls)) return;
        const std::string head = "field '" + name_of(field.m_name) + "' of '" + name_of(cls->m_name) + "'";
        if (field.m_is_pub) {
            if (!is_limited_by_type(cls)) return;
            m_diag.error(span, head + " is " + type_limit_words(cls) + ": a member is never more visible than its type");
            note_declared_here(cls->m_file, cls->m_span, type_name(cls), type_limit_mark(cls));
            return;
        }
        if (name_of(field.m_name) == "super") {   // the base: only the type's own code, whatever the file
            m_diag.error(span, head + " is private to " + (cls->m_is_struct ? "struct" : "class") + " '" + name_of(cls->m_name) +
                               "': outside its own code the base is reached only by converting to the base type");
            return;
        }
        if (sees_private_members(cls)) return;
        if (field.m_is_mod && m_pass0.is_own_module(cls->m_module)) return;
        if (field.m_is_pkg && m_pass0.is_own_package(cls->m_module)) return;
        if (field.m_is_pkg) {
            m_diag.error(span, head + " is visible only in its package (it is written `pkg`)");
        } else if (field.m_is_mod) {
            m_diag.error(span, head + " is visible only in its module '" + name_of(cls->m_module).substr(0, name_of(cls->m_module).find('[')) + "' (it is written `mod`)");
        } else {
            m_diag.error(span, head + private_member_advice(cls, "use"));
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
            // An enum's methods follow the same two rules as a class's before their own mark.
            bool settled = false;
            if (const EnumDeclNode *en = m_pass0.find_enum(owner, method->m_module); en != nullptr && !method->m_file.empty()) {
                if (check_method_ceiling(method, en, method_name, span, settled) || settled) return;
            }
            check_access(method, span, "method", method_name);
            return;
        }
        // Like a field: without `pub` a method is private to its class's file unit.
        if (method->m_file.empty() || sees_private_members(cls)) return;
        bool settled = false;
        if (check_method_ceiling(method, cls, method_name, span, settled) || settled) return;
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
            m_diag.error(span, "method '" + name + "' is visible only in its package (it is written `pkg`)");
        } else if (is_mod) {
            m_diag.error(span, "method '" + name + "' is visible only in its module '" + name_of(cls->m_module).substr(0, name_of(cls->m_module).find('[')) + "' (it is written `mod`)");
        } else {
            m_diag.error(span, "method '" + name + "'" + private_member_advice(cls, "call"));
        }
        note_declared_here(method->m_file, method->m_span, name, is_pkg ? "`pkg`" : is_mod ? "`mod`" : cls->m_is_struct ? "`priv`" : "without `pub`");
    }

    bool TypeCheckerPass2::is_own_code(const ClassDeclNode *cls) const {
        if (cls == nullptr) return false;
        if (m_member_owner == cls || m_current_owner == cls) return true;
        const FunctionDeclNode *fn = m_member_fn != nullptr ? m_member_fn : m_current_fn;
        return fn != nullptr && fn->m_owner != INVALID_SYMBOL_ID && fn->m_owner == cls->m_name;
    }

    bool TypeCheckerPass2::is_known_name(const SymbolID name) const {
        return m_pass0.is_known_global(name) || m_pass0.find_global_from(m_namespace, name) != nullptr ||
               m_pass0.find_function_from(m_namespace, name) != nullptr;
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
            m_diag.error(use->m_span, "'" + name_of(binding.m_name) + "' is used before its declaration");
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
        } else if (name == "isize") {
            bits = m_pass0.target().m_pointer_width;
            is_signed = true;
        } else if (name == "u8") bits = 8;
        else if (name == "u16") bits = 16;
        else if (name == "u32") bits = 32;
        else if (name == "u64") bits = 64;
        else if (name == "usize") bits = m_pass0.target().m_pointer_width;
        else if (name == "char8") bits = 8;
        else if (name == "char") bits = 32;

        const std::string subject = std::string(what) + " of type '" + std::string(name) + "'";
        if (bits != 0) {
            if (value.m_kind == ConstValue::Kind::Float) {
                m_diag.error(span, "cannot initialize " + subject + " with a floating-point value");
            } else if (value.m_kind == ConstValue::Kind::Bool) {
                m_diag.error(span, "cannot initialize " + subject + " with a boolean value");
            } else {
                const int64_t v = value.m_int;
                bool fits = true;
                if (is_signed) {
                    if (bits < 64) fits = v >= -(int64_t{1} << (bits - 1)) && v <= (int64_t{1} << (bits - 1)) - 1;
                } else {
                    fits = v >= 0 && (bits >= 63 || v <= (int64_t{1} << bits) - 1);
                }
                if (name == "char8" && fits && v > 0x7F) {
                    m_diag.error(span, "value " + value.to_string() + " is not one UTF-8 code unit (a 'char8' holds 0..0x7F alone; a longer character is several code units: write it in a string)");
                } else if (name == "char" && fits && (v > 0x10FFFF || (v >= 0xD800 && v <= 0xDFFF))) {
                    m_diag.error(span, "value " + value.to_string() + " is not a Unicode scalar value (a surrogate or above U+10FFFF)");
                } else if (!fits) {
                    m_diag.error(span, "value " + value.to_string() + " does not fit in " + subject);
                }
            }
        } else if (name == "f32" || name == "f64") {
            if (value.m_kind == ConstValue::Kind::Bool) {
                m_diag.error(span, "cannot initialize " + subject + " with a boolean value");
            }
        } else if (name == "bool") {
            if (value.m_kind != ConstValue::Kind::Bool) {
                m_diag.error(span, "cannot initialize " + subject + " with a non-boolean value");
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
            if (const auto *var = dynamic_cast<VarDeclNode *>(decl)) {
                check_global_variable(var);
            } else if (const auto *fn = dynamic_cast<FunctionDeclNode *>(decl)) {
                check_extern_rules(fn);
                if (fn->m_has_body) {
                    const ClassDeclNode *owner = fn->m_owner != INVALID_SYMBOL_ID
                                                     ? m_pass0.find_class(fn->m_owner)
                                                     : nullptr;
                    check_function(fn, owner);
                }
            } else if (const auto *cls = dynamic_cast<ClassDeclNode *>(decl)) {
                for (const FunctionDeclNode *method: cls->m_methods) {
                    check_extern_rules(method);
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
            m_diag.error(base->m_span, "the base of '" + name_of(cls->m_name) + "' must be a class");
            return;
        }
        if (base_cls == nullptr) {
            if (m_pass0.find_enum(base->m_path.back()) != nullptr) m_diag.error(base->m_span, "the base of '" + name_of(cls->m_name) + "' must be a class, not an enum");
            else if (m_strict_names) m_diag.error(base->m_span, "unknown base class '" + name_of(base->m_path.back()) + "' of '" + name_of(cls->m_name) + "'");
            return;
        }
        // a chain of bases that comes back to this class never ends
        const ClassDeclNode *walk = base_cls;
        for (int depth = 0; walk != nullptr && depth < 64; ++depth) {
            if (walk == cls) {
                m_diag.error(base->m_span, "'" + name_of(cls->m_name) + "' is its own base: the chain of base classes is a cycle");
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
                m_diag.error(method->m_span, "'" + name + "': a struct has no vtable, so its methods cannot be 'virtual', 'override' or 'final' (use a class)");
                continue;
            }
            if (method->m_is_virtual && method->m_is_override) {
                m_diag.error(method->m_span, "'" + name + "': 'override' keeps the method virtual, remove 'virtual'");
                continue;
            }
            if (method->m_is_shadow && (method->m_is_virtual || method->m_is_override || method->m_is_final)) {
                m_diag.error(method->m_span, "'" + name + "': 'shadow' hides a non-virtual method and cannot be combined with 'virtual', 'override' or 'final'");
                continue;
            }
            if (method->m_is_final && !method->m_is_override) {
                m_diag.error(method->m_span, "'" + name + "': 'final' ends a chain of overrides, write 'override final'");
                continue;
            }
            // Static functions (no receiver) are reached by `Type::name`, so a derived class may reuse a base's name freely.
            if (!has_receiver) {
                if (any) m_diag.error(method->m_span, "'" + name + "' has no receiver: 'virtual', 'override', 'shadow' and 'final' apply to methods");
                continue;
            }
            // the nearest method of the same name in the chain of base classes
            const FunctionDeclNode *inherited = nullptr;
            const ClassDeclNode *holder = nullptr;
            const ClassDeclNode *walk = m_pass0.base_class(cls);
            for (int depth = 0; walk != nullptr && walk != cls && inherited == nullptr && depth < 64; ++depth) {
                for (const FunctionDeclNode *candidate: walk->m_methods) {
                    if (candidate->m_name == method->m_name && !candidate->m_is_ctor && !candidate->m_is_dtor &&
                        candidate->m_receiver.m_kind != ReceiverKind::None) {
                        inherited = candidate;
                        holder = walk;
                        break;
                    }
                }
                walk = m_pass0.base_class(walk);
            }
            if (inherited == nullptr) {
                if (method->m_is_override) m_diag.error(method->m_span, "'" + name + "' is marked 'override' but no base class of '" + owner + "' has a virtual method '" + name + "'");
                else if (method->m_is_shadow) m_diag.error(method->m_span, "'" + name + "' is marked 'shadow' but no base class of '" + owner + "' has a method '" + name + "' to hide");
                else if (method->m_is_virtual && cls->m_base != nullptr) {
                    m_diag.error(method->m_span, "'virtual' may only be introduced in a class without a base class (the vptr sits at offset 0, so '&" + owner +
                                                 "' to a base stays free); '" + name + "' is in '" + owner + "', which derives from a class");
                }
                continue;
            }
            const std::string where = name_of(holder->m_name) + "::" + name;
            const bool inherited_has_receiver = inherited->m_receiver.m_kind != ReceiverKind::None;
            const bool inherited_virtual = inherited->m_is_virtual || inherited->m_is_override;
            if (inherited->m_is_final) {
                m_diag.error(method->m_span, "'" + where + "' is 'final': '" + owner + "' cannot override or hide it");
            } else if (inherited_virtual && has_receiver && inherited_has_receiver) {
                if (method->m_is_shadow) m_diag.error(method->m_span, "'" + where + "' is virtual: it is overridden, not shadowed, write 'override'");
                else if (method->m_is_virtual) m_diag.error(method->m_span, "'" + where + "' is already virtual: write 'override', not 'virtual'");
                else if (!method->m_is_override) m_diag.error(method->m_span, "'" + name + "' overrides the virtual '" + where + "': write 'override'");
            } else {
                if (method->m_is_override) m_diag.error(method->m_span, "'" + where + "' is not virtual, so there is nothing to override (write 'shadow' to hide it)");
                else if (method->m_is_virtual) m_diag.error(method->m_span, "'" + name + "' hides the non-virtual '" + where + "': write 'shadow' ('virtual' starts only at the root of a hierarchy)");
                else if (!method->m_is_shadow) m_diag.error(method->m_span, "'" + name + "' hides '" + where + "', which is not virtual: write 'shadow'");
            }
        }
    }

    void TypeCheckerPass2::check_type_declarations() const {
        for (DeclNode *decl: m_pass0.active_declarations()) {
            use_file(m_diag, decl);
            if (const auto *cls = dynamic_cast<ClassDeclNode *>(decl)) {
                std::set<SymbolID> fields;
                if (cls->m_base != nullptr) check_base_class(cls);
                check_dispatch_modifiers(cls);
                for (const ParameterDecl &field: cls->m_fields) {
                    check_type_access(field.m_type, field.m_span, cls);
                    if (field.m_name == StringInterner::get().intern("super") && (cls->m_base == nullptr || &field != &cls->m_fields.front())) {
                        m_diag.error(field.m_span, "'super' names the base class of '" + name_of(cls->m_name) + "' and cannot be declared as a field");
                    }
                    if (!fields.insert(field.m_name).second && field.m_name != StringInterner::get().intern("super")) {
                        m_diag.error(field.m_span,
                                     "duplicate field '" + name_of(field.m_name) + "' in '" + name_of(cls->m_name) +
                                     "'");
                    }
                }
                std::set<SymbolID> methods;
                for (const FunctionDeclNode *method: cls->m_methods) {
                    if (!methods.insert(method->m_name).second) {
                        m_diag.error(method->m_span,
                                     "duplicate method '" + name_of(method->m_name) + "' in '" + name_of(cls->m_name) +
                                     "'");
                    }
                    if (fields.contains(method->m_name)) {
                        m_diag.error(method->m_span,
                                     "method '" + name_of(method->m_name) +
                                     "' conflicts with a field of the same name");
                    }
                }
            } else if (const auto *en = dynamic_cast<EnumDeclNode *>(decl)) {
                std::set<SymbolID> variants;
                for (const EnumVariant &variant: en->m_variants) {
                    if (!variants.insert(variant.m_name).second) {
                        m_diag.error(variant.m_span,
                                     "duplicate variant '" + name_of(variant.m_name) + "' in enum '" + name_of(
                                         en->m_name) + "'");
                    }
                }
                // `enum Mode: u8 { Read = 2, .. }`: values that are constant, fit the type and are unique
                const EnumValues values = evaluate_enum_values(*en, m_pass0.definitions(), m_pass0.target().m_pointer_width, m_diag);
                for (const EnumValueProblem &problem: values.m_problems) m_diag.error(problem.m_span, problem.m_message);
            }
        }
    }

    /// `impl Interface<A> for Type { ... }` keeps the promise: the interface exists, and the block defines every function it declares, with the
    /// receiver, parameters and result the interface spells (its type parameters read as the arguments of the `impl`).
    void TypeCheckerPass2::check_interface_impls() const {
        check_impl_coherence();
        for (const ImplDeclNode *impl: m_pass0.impls()) {
            use_file(m_diag, impl);
            const std::string interface_name = name_of(impl->m_interface);
            const std::string owner_name = name_of(impl->m_owner);
            const InterfaceDeclNode *interface = m_pass0.find_interface(impl->m_interface);
            if (interface == nullptr) {
                // a file checked alone does not see the other units: an unknown name is only an error once every unit is known
                if (m_strict_names || m_pass0.find_class(impl->m_interface) != nullptr) m_diag.error(impl->m_span, "'" + interface_name + "' is not an interface");
                continue;
            }
            if (interface->m_type_params.size() != impl->m_interface_args.size()) {
                m_diag.error(impl->m_span, "interface '" + interface_name + "' takes " + std::to_string(interface->m_type_params.size()) + " type argument(s), 'impl' gives " +
                                           std::to_string(impl->m_interface_args.size()));
                continue;
            }
            if (impl->m_is_declaration) continue;   // `impl I for T;` promises; its block (checked below) keeps the promise
            std::unordered_map<SymbolID, std::string> substitution;
            {
                // `Self` in the interface is the type that keeps the promise
                std::string self_text = owner_name;
                if (!impl->m_owner_args.empty()) {
                    self_text += "<";
                    for (size_t k = 0; k < impl->m_owner_args.size(); ++k) self_text += (k == 0 ? "" : ", ") + render_type(impl->m_owner_args[k].m_type, {});
                    self_text += ">";
                }
                substitution[StringInterner::get().intern("Self")] = self_text;
            }
            for (size_t k = 0; k < interface->m_type_params.size(); ++k) {
                substitution[interface->m_type_params[k].m_name] = render_type(impl->m_interface_args[k].m_type, {});
            }
            // The functions this block defines: the definitions of the owner that name this interface.
            std::unordered_map<SymbolID, const FunctionDeclNode *> defined;
            if (const auto methods = m_pass0.methods().find(impl->m_owner); methods != m_pass0.methods().end()) {
                for (const FunctionDeclNode *fn: methods->second) {
                    if (fn->m_implements != impl->m_interface) continue;
                    if (std::ranges::find(impl->m_functions, fn->m_name) != impl->m_functions.end()) defined.emplace(fn->m_name, fn);
                }
            }
            for (const FunctionDeclNode *required: interface->m_methods) {
                if (required->m_has_body) continue;   // a function with a body is the default of the interface
                const auto found = defined.find(required->m_name);
                if (found == defined.end()) {
                    m_diag.error(impl->m_span, "'impl " + interface_name + " for " + owner_name + "' is missing the function '" + name_of(required->m_name) + "'");
                    continue;
                }
                const FunctionDeclNode *given = found->second;
                use_file(m_diag, given);
                const std::string where = "'" + name_of(required->m_name) + "' of 'impl " + interface_name + " for " + owner_name + "'";
                if (given->m_receiver.m_kind != required->m_receiver.m_kind) {
                    m_diag.error(given->m_span, where + " has " + receiver_words(given->m_receiver.m_kind) + ", the interface declares " + receiver_words(required->m_receiver.m_kind));
                    continue;
                }
                if (given->m_params.size() != required->m_params.size()) {
                    m_diag.error(given->m_span, where + " takes " + std::to_string(given->m_params.size()) + " parameter(s), the interface declares " + std::to_string(required->m_params.size()));
                    continue;
                }
                for (size_t k = 0; k < given->m_params.size(); ++k) {
                    const std::string want = render_type(required->m_params[k].m_type, substitution);
                    const std::string have = render_type(given->m_params[k].m_type, {});
                    if (want != have) {
                        m_diag.error(given->m_span, where + ": parameter '" + name_of(given->m_params[k].m_name) + "' is '" + have + "', the interface declares '" + want + "'");
                    }
                }
                const std::string want_result = render_type(required->m_return_type, substitution);
                const std::string have_result = render_type(given->m_return_type, {});
                if (want_result != have_result) {
                    m_diag.error(given->m_span, where + " returns '" + have_result + "', the interface declares '" + want_result + "'");
                }
            }
            for (const auto &[name, fn]: defined) {
                const bool declared = std::ranges::any_of(interface->m_methods, [name](const FunctionDeclNode *m) { return m->m_name == name; });
                if (!declared) {
                    use_file(m_diag, fn);
                    m_diag.error(fn->m_span, "interface '" + interface_name + "' has no function '" + name_of(name) + "': move it into a plain 'impl " + owner_name + "' block");
                }
            }
        }
    }

    /// Coherence of `impl Interface for Type` (roadmap section 1b, phase A1):
    /// - `impl I for T;` (the promise) is written in a `.fo`; the `impl I for T { ... }` block (the functions) in the `.fo` or a `.fl`;
    /// - every declaration has its block in the module, and a module writes each block and each declaration once;
    /// - orphan rule: the `impl` is in the package that declares the interface or the type (the standard library owns the scalars),
    ///   so two packages can never give the same type two different promises of one interface.
    void TypeCheckerPass2::check_impl_coherence() const {
        std::unordered_map<std::string, const ImplDeclNode *> blocks;
        std::unordered_map<std::string, const ImplDeclNode *> declarations;
        for (const ImplDeclNode *impl: m_pass0.impls()) {
            use_file(m_diag, impl);
            const std::string pair = impl_pair_text(*impl);

            if (impl->m_is_declaration && !impl->m_file.empty() && !has_extension(*impl, ".fo")) {
                m_diag.error(impl->m_span, "'impl " + pair + ";' declares the promise in a .fo; in a .fl write the block 'impl " + pair + " { ... }'");
            }

            auto &seen = impl->m_is_declaration ? declarations : blocks;
            if (const auto [first, fresh] = seen.emplace(pair, impl); !fresh) {
                m_diag.error(impl->m_span, std::string(impl->m_is_declaration ? "'impl " + pair + ";' is declared" : "'impl " + pair + "' is written") +
                                           " twice in this module (first at " + file_and_line(*first->second) + ")");
            }

            // Orphan rule. A name that cannot be found is left alone (it is reported elsewhere, or the file is checked alone).
            const InterfaceDeclNode *interface = m_pass0.find_interface(impl->m_interface);
            if (interface == nullptr) continue;
            const std::string here = package_of(*impl);
            const std::string interface_package = package_of(*interface);
            if (here == interface_package) continue;
            std::optional<std::string> owner_package;
            if (const ClassDeclNode *cls = m_pass0.find_class(impl->m_owner)) owner_package = package_of(*cls);
            else if (const EnumDeclNode *en = m_pass0.find_enum(impl->m_owner)) owner_package = package_of(*en);
            else if (is_primitive_type_name(text_of(impl->m_owner))) owner_package = std::string("@std");
            if (!owner_package.has_value() || here == *owner_package) continue;
            m_diag.error(impl->m_span, "'impl " + pair + "' must be written in the package of the interface '" + name_of(impl->m_interface) + "' (" +
                                       describe_package(interface_package) + ") or of the type '" + name_of(impl->m_owner) + "' (" +
                                       describe_package(*owner_package) + "), not in " + describe_package(here) +
                                       "; wrap the type in one of your own to give it the interface");
        }
        // A promise declared in the .fo must be kept by a block somewhere in the module. A file checked alone may not see the .fl.
        if (!m_strict_names) return;
        for (const auto &[pair, declaration]: declarations) {
            if (blocks.contains(pair)) continue;
            use_file(m_diag, declaration);
            m_diag.error(declaration->m_span, "'impl " + pair + ";' is declared, but no 'impl " + pair + " { ... }' block in the module defines it");
        }
    }

    /// Interface (.fo) versus definition (.fl) agreement, redefinitions and owner checks.
    void TypeCheckerPass2::check_declaration_consistency() const {
        check_interface_impls();
        auto check_group = [&](const std::vector<FunctionDeclNode *> &group) {
            std::vector<const FunctionDeclNode *> plain;
            for (const FunctionDeclNode *fn: group) {
                if (fn->m_owner_args.empty()) plain.push_back(fn); // specializations are distinct entities
            }
            const FunctionDeclNode *first = nullptr;
            const FunctionDeclNode *first_body = nullptr;
            for (const FunctionDeclNode *fn: plain) {
                use_file(m_diag, fn);
                if (first == nullptr) {
                    first = fn;
                } else if (signature_of(fn) != signature_of(first)) {
                    m_diag.error(fn->m_span, "declaration of '" + qualified_name(fn) + "' " + signature_of(fn) +
                                             " does not match its earlier declaration " + signature_of(first));
                }
                if (fn->m_has_body) {
                    if (first_body != nullptr) {
                        m_diag.error(fn->m_span, "redefinition of '" + qualified_name(fn) + "'");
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
                    m_diag.error(fn->m_span, "free function '" + name_of(fn->m_name) +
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
                check_group(with_declaration);

                for (const FunctionDeclNode *impl: impls) {
                    use_file(m_diag, impl);
                    if (cls == nullptr && blueprint == nullptr && m_pass0.is_namespace(owner)) {
                        m_diag.error(impl->m_span, "functions of namespace '" + name_of(owner) + "' are written inside its block, not as 'fn " +
                                                   name_of(owner) + "::" + name_of(method_name) + "'");
                    }
                    if (cls != nullptr) {
                        bool declared = impl->m_implements != INVALID_SYMBOL_ID;   // declared by its `impl Interface for Type` block
                        for (const FunctionDeclNode *method: cls->m_methods)
                            declared = declared || method->m_name == method_name;
                        if (!declared) {
                            m_diag.error(impl->m_span,
                                         "method '" + name_of(method_name) + "' is not declared in class '" + name_of(
                                             owner) + "'");
                        }
                        if (impl->m_receiver.m_kind == ReceiverKind::None && !impl->m_has_body) continue;
                    } else if (blueprint != nullptr) {
                        bool declared = false;
                        for (const DeclNode *member: blueprint->m_declarations) {
                            const auto *member_fn = dynamic_cast<const FunctionDeclNode *>(member);
                            declared = declared || (member_fn != nullptr && member_fn->m_name == method_name);
                        }
                        if (!declared) {
                            m_diag.error(impl->m_span,
                                         "blueprint '" + name_of(owner) + "' has no function '" + name_of(method_name) +
                                         "'");
                        }
                        for (const GenericArg &arg: impl->m_owner_args) {
                            if (arg.m_name == INVALID_SYMBOL_ID) continue;
                            bool known = false;
                            for (const GenericParam &param: blueprint->m_type_params)
                                known = known || param.m_name == arg.m_name;
                            if (!known) {
                                m_diag.error(impl->m_span,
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
        check_expression(var->m_initializer);
        pop_scope();
    }

    void TypeCheckerPass2::check_extern_rules(const FunctionDeclNode *fn) const {
        if (has_attribute(fn, "extern") && fn->m_has_body) {
            m_diag.error(fn->m_span, "'@extern' function '" + qualified_name(fn) + "' cannot have a body");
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
            if (const auto *ret = dynamic_cast<const ReturnStmt *>(fn->m_body.front())) body = ret->m_value;
            if (const auto *stmt = dynamic_cast<const ExprStmt *>(fn->m_body.front())) body = stmt->m_expr;
            if (const auto *call = dynamic_cast<const CallExpr *>(body)) {
                for (const CallArg &arg: call->m_args) {
                    const auto *name = dynamic_cast<const IdentifierExpr *>(arg.m_expr);
                    if (name == nullptr || std::ranges::any_of(fn->m_params, [name](const ParameterDecl &p) { return p.m_name == name->m_identifier; })) continue;
                    const VarDeclNode *global = m_pass0.find_global(name->m_identifier);
                    if (global == nullptr || global->m_kind != BindingKind::Constx) {
                        m_diag.error(arg.m_span, "'" + name_of(name->m_identifier) + "' is neither a parameter of '" + name_of(fn->m_name) +
                                                 "' nor a 'constx' constant: a forwarding call passes only those and literals");
                    }
                }
            }
        }
        m_scopes.clear();
        m_unresolved.clear();
        m_narrow_log.clear();
        m_narrow_marks.clear();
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
                m_diag.error(param.m_span, "duplicate parameter name '" + name_of(param.m_name) + "'");
                continue;
            }
            declare(make_binding(param.m_name, param.m_type, param.m_is_const ? BindingKind::Immutable : BindingKind::Mutable, param.m_span));
            if (param.m_default_value != nullptr) {
                ConstEvaluator evaluator(m_pass0.definitions(), m_diag, m_pass0.target().m_pointer_width, m_namespace, &m_pass0.const_functions());
                if (auto value = evaluator.evaluate(param.m_default_value, /*report=*/false)) {
                    check_const_fits_type(param.m_type, *value, param.m_span, "parameter default");
                }
            }
        }

        check_type_expressions(fn->m_return_type);   // `-> @type_of(a + b)`: every parameter is in scope
        check_statements(fn->m_body);
        if (fn->m_is_ctor && fn->m_has_body) check_constructor_init(fn, owner);

        if (const bool returns_value = !fn->m_is_ctor && fn->m_return_type != nullptr && fn->m_return_type->m_kind != TypeNodeKind::Never;
            fn->m_has_body && returns_value && !always_returns(fn->m_body)) {
            m_diag.error(fn->m_span, "function '" + qualified_name(fn) + "' does not return a value on all paths");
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
            if (const auto *conditional = dynamic_cast<const ConditionalStmt *>(stmt)) {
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

        if (const auto *ret = dynamic_cast<const ReturnStmt *>(stmt)) {
            if (ret->m_value != nullptr) check_expression(ret->m_value);
            if (m_current_fn == nullptr) return;
            const TypeNode *rt = m_current_fn->m_return_type;
            if (m_current_fn->m_is_ctor) {   // `return;` ends the constructor (CtorChecker.cpp proves the object is complete)
                if (ret->m_value != nullptr) m_diag.error(ret->m_span, "a constructor builds its object field by field and returns nothing: remove the value");
                return;
            }
            const bool is_void = rt == nullptr;
            const bool is_never = rt != nullptr && rt->m_kind == TypeNodeKind::Never;
            if (ret->m_value != nullptr && is_void) {
                m_diag.error(ret->m_span, "void function '" + qualified_name(m_current_fn) + "' cannot return a value");
            } else if (ret->m_value != nullptr && is_never) {
                m_diag.error(ret->m_span, "function '" + qualified_name(m_current_fn) + "' never returns");
            } else if (ret->m_value == nullptr && !is_void && !is_never) {
                m_diag.error(ret->m_span,
                             "non-void function '" + qualified_name(m_current_fn) + "' must return a value of type '" +
                             type_to_string(rt) + "'");
            } else if (ret->m_value != nullptr) {
                const size_t errors_before_const_checks = m_diag.error_count();
                const ConstTable constants = visible_constants(); // must outlive the evaluator, which keeps a reference
                const ConstEvaluator evaluator(constants, m_diag, m_pass0.target().m_pointer_width, m_namespace, &m_pass0.const_functions());
                if (const auto value = evaluator.evaluate(ret->m_value, /*report=*/false)) {
                    check_const_fits_type(rt, *value, ret->m_span, "return value");
                }
                if (m_diag.error_count() == errors_before_const_checks) {
                    check_assignable(static_type_of(rt), ret->m_value, "return value of '" + qualified_name(m_current_fn) + "'");
                }
            }
        } else if (const auto *expr_stmt = dynamic_cast<const ExprStmt *>(stmt)) {
            check_expression(expr_stmt->m_expr);
        } else if (const auto *decl_stmt = dynamic_cast<const DeclStmt *>(stmt)) {
            if (const auto *var = dynamic_cast<const VarDeclNode *>(decl_stmt->m_decl)) check_var_decl(var);
        } else if (const auto *block = dynamic_cast<const BlockStmt *>(stmt)) {
            check_block_scoped(block);
        } else if (const auto *if_stmt = dynamic_cast<const IfStmt *>(stmt)) {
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
        } else if (const auto *match_stmt = dynamic_cast<const MatchStmt *>(stmt)) {
            check_match(match_stmt);
        } else if (const auto *while_stmt = dynamic_cast<const WhileStmt *>(stmt)) {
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
        } else if (const auto *for_stmt = dynamic_cast<const ForStmt *>(stmt)) {
            kill_assigned_in(for_stmt->m_body); // later iterations see what the earlier ones assigned
            kill_assigned_in(for_stmt->m_step);
            kill_assigned_in(for_stmt->m_condition);
            push_scope(); // the initializer's variable lives in a scope around the condition, the step and the body
            if (for_stmt->m_each != ForEachForm::None) choose_for_each_iterator(for_stmt);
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
            pop_scope();
        } else if (dynamic_cast<const BreakStmt *>(stmt) != nullptr) {
            if (m_loop_depth == 0) m_diag.error(stmt->m_span, "'break' outside of a loop");
        } else if (dynamic_cast<const ContinueStmt *>(stmt) != nullptr) {
            if (m_loop_depth == 0) m_diag.error(stmt->m_span, "'continue' outside of a loop");
        } else if (const auto *conditional = dynamic_cast<const ConditionalStmt *>(stmt)) {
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
        if (var->m_initializer != nullptr) check_expression(var->m_initializer);
        check_type_access(var->m_type, var->m_span);
        check_type_expressions(var->m_type);

        const size_t errors_before_const_checks = m_diag.error_count();
        const ConstTable constants = visible_constants(); // must outlive the evaluator, which keeps a reference
        const ConstEvaluator evaluator(constants, m_diag, m_pass0.target().m_pointer_width, m_namespace, &m_pass0.const_functions());
        std::optional<ConstValue> constant;
        if (var->m_kind == BindingKind::Constx) {
            if (var->m_initializer != nullptr) {
                if (const auto value = evaluator.evaluate(var->m_initializer)) {
                    check_const_fits_type(var->m_type, *value, var->m_span, "constant");
                    constant = *value;
                }
            }
        } else if (var->m_type != nullptr && var->m_initializer != nullptr) {
            // `55296 as char` is the programmer's own explicit choice; only a literal is checked against the character range.
            const bool explicit_cast = dynamic_cast<const CastExpr *>(var->m_initializer) != nullptr;
            if (const auto value = evaluator.evaluate(var->m_initializer, /*report=*/false); value && !explicit_cast) {
                check_const_fits_type(var->m_type, *value, var->m_span, "variable");
            }
        }
        // The constant checks above already explain a literal of the wrong kind; do not say it twice.
        if (var->m_type != nullptr && var->m_initializer != nullptr && m_diag.error_count() == errors_before_const_checks) {
            check_assignable(static_type_of(var->m_type), var->m_initializer, "initialization of '" + name_of(var->m_name) + "'");
        }

        if (var->m_type == nullptr && var->m_initializer != nullptr && infer_type(var->m_initializer).m_kind == StaticType::Kind::Null) {
            m_diag.error(var->m_initializer->m_span, "cannot infer the type of '" + name_of(var->m_name) +
                                                     "' from 'null'; declare it, e.g. 'Entity? " + name_of(var->m_name) + " = null;'");
        }
        if (lookup_in_current_scope(var->m_name) != nullptr) {
            m_diag.error(var->m_span, "redefinition of '" + name_of(var->m_name) + "' in this scope");
            return;
        }
        SymbolBinding binding = make_binding(var->m_name, var->m_type, var->m_kind, var->m_span);
        if (var->m_type == nullptr && var->m_initializer != nullptr) {
            if (const auto *lit = dynamic_cast<const StructLiteralExpr *>(var->m_initializer)) {
                binding.m_type_name = nominal_name(lit->m_type);
            } else if (const auto *slice = dynamic_cast<const IntrinsicCallExpr *>(var->m_initializer);
                       slice != nullptr && slice->m_type != nullptr && text_of(slice->m_name) == "slice") {
                binding.m_type_name = nominal_name(slice->m_type);   // `var a = @slice<Animal>(dog);` is an Animal
            } else if (const auto *cast = dynamic_cast<const CastExpr *>(var->m_initializer)) {
                binding.m_type_name = nominal_name(cast->m_target);
                binding.m_is_const_view = cast->m_target != nullptr && cast->m_target->is_const_view();
                binding.m_is_pointer = cast->m_target != nullptr && cast->m_target->m_kind == TypeNodeKind::Pointer;
                binding.m_is_view = cast->m_target != nullptr && cast->m_target->is_view();
            } else if (const auto *attempt = dynamic_cast<const IntrinsicCallExpr *>(var->m_initializer);
                       attempt != nullptr && text_of(attempt->m_name) == "try") {
                // `var s = try make(...)`: the Ok type of the `T!E` that `make` returns
                if (const StaticType ok = infer_type(attempt); ok.m_kind == StaticType::Kind::Named && m_pass0.find_class(ok.m_name, ok.m_module) != nullptr) binding.m_type_name = ok.m_name;
            } else if (const auto *call = dynamic_cast<const CallExpr *>(var->m_initializer)) {
                // `var buffer = Buffer::with_capacity(8);`: a call of a named function that returns a class builds a value of that class
                if (const FunctionDeclNode *callee = resolve_callee(call); callee != nullptr && callee->m_return_type != nullptr &&
                                                                         callee->m_return_type->m_kind == TypeNodeKind::Path) {
                    if (const SymbolID returned = nominal_name(callee->m_return_type); m_pass0.find_class(returned, callee->m_return_type->m_decl_module) != nullptr) binding.m_type_name = returned;
                } else if (const ResolvedCall *method = find_resolved_call(call); method != nullptr && method->m_callee->m_return_type != nullptr &&
                                                                              method->m_callee->m_return_type->m_kind == TypeNodeKind::Path) {
                    // `var walk = values.iter();`: a method that returns a class (`Iter<T>`) builds a value of that class
                    if (const SymbolID returned = nominal_name(method->m_callee->m_return_type); m_pass0.find_class(returned, method->m_callee->m_return_type->m_decl_module) != nullptr) binding.m_type_name = returned;
                }
            }
        }
        binding.m_constant = constant;
        binding.m_lambda = dynamic_cast<const LambdaExpr*>(var->m_initializer);
        if (var->m_type == nullptr && var->m_initializer != nullptr) binding.m_static_type = infer_type(var->m_initializer);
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
        if (const auto *call = dynamic_cast<const CallExpr *>(var->m_initializer); var->m_type == nullptr && call != nullptr && !binding.m_is_view) {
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
        SymbolBinding *declared = declare(binding);
        if (declared->m_narrowed) { declared->m_narrowed = false; narrow({var->m_name}); }
    }

    void TypeCheckerPass2::choose_for_each_iterator(const ForStmt *loop) {
        // The loop is `for (var it = v.iter(); it.hasNext(); ) { var x = it.next(); ... }` (see Parser::parse_for_in).
        const auto *cursor_decl = dynamic_cast<const DeclStmt *>(loop->m_init);
        const auto *cursor = cursor_decl != nullptr ? dynamic_cast<const VarDeclNode *>(cursor_decl->m_decl) : nullptr;
        const auto *start = cursor != nullptr ? dynamic_cast<const CallExpr *>(cursor->m_initializer) : nullptr;
        const auto *member = start != nullptr ? dynamic_cast<const MemberExpr *>(start->m_callee) : nullptr;
        if (member == nullptr) return;
        const ClassDeclNode *cls = receiver_class(member->m_object);
        if (cls == nullptr) return;   // not a class known here: `iter()` is looked up as written and its errors say what is missing

        auto &interner = StringInterner::get();
        const SymbolID iter_name = interner.intern("iter");
        const SymbolID const_name = interner.intern("constIter");
        const FunctionDeclNode *iter = m_pass0.find_method_inherited(cls, iter_name);
        const FunctionDeclNode *const_iter = m_pass0.find_method_inherited(cls, const_name);
        // The walk the loop takes is chosen here, before the call is checked; the tree is the one later passes lower.
        auto *start_member = const_cast<MemberExpr *>(member);

        // `iter()` is the one walk every loopable type has: a read-only collection makes its `iter()` give `&const T`.
        // `constIter()` is only the extra read-only walk of a collection whose `iter()` can change the elements.
        if (iter == nullptr) {
            if (const_iter != nullptr) {
                m_diag.error(loop->m_span, "cannot loop over '" + name_of(cls->m_name) +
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
            if (const auto *decl = dynamic_cast<const DeclStmt *>(loop->m_body->m_statements.front())) {
                if (const auto *var = dynamic_cast<const VarDeclNode *>(decl->m_decl)) element = name_of(var->m_name);
            }
        }
        const std::string head = "cannot loop with '&" + element + "' over '" + name_of(cls->m_name) + "'";
        const std::string fix = "; write '&const " + element + "' to read the elements";
        if (iter->m_receiver.m_kind == ReceiverKind::ByMutRef && !receiver_is_mutable(member->m_object)) {
            m_diag.error(loop->m_span, head + ": it is read-only here, and changing its elements needs the mutable 'iter()'" + fix);
            if (const_iter != nullptr) start_member->m_member = const_name;
            return;
        }
        const ClassDeclNode *walker = class_named(iter->m_return_type);
        const FunctionDeclNode *next = walker != nullptr ? m_pass0.find_method_inherited(walker, interner.intern("next")) : nullptr;
        if (next != nullptr && next->m_return_type != nullptr && next->m_return_type->is_const_view()) {
            m_diag.error(loop->m_span, head + ": its 'iter()' gives read-only elements ('" + name_of(walker->m_name) +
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
                check_expression(arm.m_value);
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
                m_diag.error(subject_expr->m_span, "match value has type '" + describe(subject) + "', but its arms name enum '" +
                                                       name_of(enum_name) + "'");
            }
        }

        // A pattern inside a pattern (`Shape::Circle(r)` in `Some(Shape::Circle(r))`, or `0`): names it binds are declared in the current
        // scope, enum paths and arities are checked, literals are type-checked.
        std::function<void(const MatchArm &)> check_nested = [&](const MatchArm &pattern) {
            for (const MatchAlternative &alternative: pattern.m_alternatives) {
                for (const ExprNode *bound: {alternative.m_low, alternative.m_high}) {
                    if (bound == nullptr) continue;
                    const ExprNode *shape = bound;
                    if (const auto *negated = dynamic_cast<const UnaryExpr *>(bound); negated != nullptr && negated->m_op == TokenKind::Minus) shape = negated->m_operand;
                    if (dynamic_cast<const IntegerLiteralExpr *>(shape) == nullptr && dynamic_cast<const FloatLiteralExpr *>(shape) == nullptr &&
                        dynamic_cast<const BooleanLiteralExpr *>(shape) == nullptr && dynamic_cast<const StringLiteralExpr *>(shape) == nullptr) {
                        m_diag.error(bound->m_span, "a match pattern is a literal value (a number, character, string or 'true' / 'false'), a name, or 'Enum::Variant'");
                        continue;
                    }
                    check_expression(bound);
                }
            }
            if (pattern.m_path.size() != 2) return;   // the parser already said so (or a scalar pattern)
            const EnumDeclNode *inner_enum = m_pass0.find_enum(pattern.m_path[0]);
            const EnumVariant *inner_variant = nullptr;
            if (inner_enum == nullptr) {
                m_diag.error(pattern.m_span, "'" + name_of(pattern.m_path[0]) + "' is not an enum, so '" + name_of(pattern.m_path[0]) + "::" + name_of(pattern.m_path[1]) + "' cannot be matched");
            } else {
                for (const EnumVariant &candidate: inner_enum->m_variants) {
                    if (candidate.m_name == pattern.m_path[1]) inner_variant = &candidate;
                }
                if (inner_variant == nullptr) m_diag.error(pattern.m_span, "enum '" + name_of(pattern.m_path[0]) + "' has no variant '" + name_of(pattern.m_path[1]) + "'");
            }
            if (inner_variant != nullptr && pattern.m_has_bindings && pattern.m_bindings.size() != inner_variant->m_payload.size()) {
                m_diag.error(pattern.m_span, "variant '" + name_of(pattern.m_path[0]) + "::" + name_of(pattern.m_path[1]) + "' carries " + std::to_string(inner_variant->m_payload.size()) +
                                             " value(s), but the pattern binds " + std::to_string(pattern.m_bindings.size()));
            }
            const bool usable = inner_variant != nullptr && pattern.m_bindings.size() == inner_variant->m_payload.size();
            const bool generic_inner = inner_enum != nullptr && !inner_enum->m_type_params.empty();
            for (size_t i = 0; i < pattern.m_bindings.size(); ++i) {
                const MatchBinding &binding = pattern.m_bindings[i];
                if (binding.m_nested != nullptr) { check_nested(*binding.m_nested); continue; }
                if (binding.m_ignored) continue;
                if (lookup_in_current_scope(binding.m_name) != nullptr) {
                    m_diag.error(binding.m_span, "'" + name_of(binding.m_name) + "' is bound twice in this pattern");
                    continue;
                }
                declare(make_binding(binding.m_name, usable && !generic_inner ? inner_variant->m_payload[i] : nullptr, BindingKind::Immutable, binding.m_span));
            }
        };
        const auto has_nested = [](const MatchArm &arm) {
            return std::ranges::any_of(arm.m_bindings, [](const MatchBinding &b) { return b.m_nested != nullptr; });
        };
        std::set<SymbolID> handled;
        bool wildcard_seen = false;
        bool scalar_match = false;     // some arm names values (`1 | 2`, a name) instead of enum variants
        bool true_seen = false;
        bool false_seen = false;
        const StaticType subject_type = infer_type(subject_expr);
        for (const MatchArm &arm: arms) {
            if (wildcard_seen) {
                m_diag.error(arm.m_span, "this arm can never run: an earlier '_' arm already matches everything");
                continue;
            }
            const bool named = arm.m_binding != INVALID_SYMBOL_ID;
            if (arm.m_wildcard || named || !arm.m_alternatives.empty()) {
                scalar_match = scalar_match || named || !arm.m_alternatives.empty();
                if (enum_decl != nullptr && (named || !arm.m_alternatives.empty())) {
                    m_diag.error(arm.m_span, "this pattern names a value, but the other arms name variants of enum '" + name_of(enum_name) + "'");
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
                        if (const auto *negated = dynamic_cast<const UnaryExpr *>(bound); negated != nullptr && negated->m_op == TokenKind::Minus) shape = negated->m_operand;
                        const bool literal = dynamic_cast<const IntegerLiteralExpr *>(shape) != nullptr || dynamic_cast<const FloatLiteralExpr *>(shape) != nullptr ||
                                             dynamic_cast<const BooleanLiteralExpr *>(shape) != nullptr || dynamic_cast<const StringLiteralExpr *>(shape) != nullptr;
                        if (!literal) {
                            m_diag.error(bound->m_span, "a match pattern is a literal value (a number, character, string or 'true' / 'false'), a name, or 'Enum::Variant'");
                            continue;
                        }
                        check_expression(bound);
                        if (const auto *flag = dynamic_cast<const BooleanLiteralExpr *>(shape); flag != nullptr && arm.m_guard == nullptr) {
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
                m_diag.error(arm.m_span, "'" + name_of(arm.m_path[0]) + "' is not an enum, so '" + name_of(arm.m_path[0]) + "::" +
                                         name_of(arm.m_path[1]) + "' cannot be matched");
            } else if (arm_enum != enum_decl) {
                m_diag.error(arm.m_span, "all arms of a match must name the same enum: expected '" + name_of(enum_name) + "', found '" +
                                         name_of(arm.m_path[0]) + "'");
            } else {
                check_access(arm_enum, arm.m_span, "type", name_of(arm.m_path[0]));
                for (const EnumVariant &candidate: arm_enum->m_variants) {
                    if (candidate.m_name == arm.m_path[1]) variant = &candidate;
                }
                if (variant == nullptr) {
                    m_diag.error(arm.m_span, "enum '" + name_of(arm.m_path[0]) + "' has no variant '" + name_of(arm.m_path[1]) + "'");
                } else if (arm.m_guard != nullptr || has_nested(arm)) {
                    // a guarded arm, or one with a pattern inside, may not run: it does not cover its variant
                } else if (!handled.insert(variant->m_name).second) {
                    m_diag.error(arm.m_span, "variant '" + name_of(arm.m_path[0]) + "::" + name_of(arm.m_path[1]) +
                                             "' is already handled by an earlier arm");
                }
            }

            if (variant != nullptr && arm.m_has_bindings && arm.m_bindings.size() != variant->m_payload.size()) {
                m_diag.error(arm.m_span, "variant '" + name_of(arm.m_path[0]) + "::" + name_of(arm.m_path[1]) + "' carries " +
                                         std::to_string(variant->m_payload.size()) + " value(s), but the pattern binds " +
                                         std::to_string(arm.m_bindings.size()));
            }

            push_scope();   // the payload names live in a scope around the arm's block
            if (variant != nullptr && arm.m_bindings.size() == variant->m_payload.size()) {
                const bool generic = !arm_enum->m_type_params.empty();   // payload types name type parameters: left unknown
                for (const auto& [binding, payload] : std::views::zip(arm.m_bindings, variant->m_payload)) {
                    if (binding.m_nested != nullptr) { check_nested(*binding.m_nested); continue; }
                    if (binding.m_ignored) continue;
                    if (lookup_in_current_scope(binding.m_name) != nullptr) {
                        m_diag.error(binding.m_span, "'" + name_of(binding.m_name) + "' is bound twice in this pattern");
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
            m_diag.error(match_span, "match is not exhaustive: values are not all listed (add a '_' arm, or a name that takes the rest)");
        }

        if (!wildcard_seen && enum_decl != nullptr) {
            // Coverage looks inside the patterns: `Full(Shape::Circle(r))`, `Full(Shape::Square(..))` and `Full(Shape::Empty)`
            // together cover `Full`. An arm with a guard may not run, so it covers nothing.
            std::function<CoverPattern(const MatchArm &)> reduce = [&](const MatchArm &pattern) {
                CoverPattern out;
                if (pattern.m_wildcard || pattern.m_binding != INVALID_SYMBOL_ID) return out;
                if (!pattern.m_alternatives.empty()) {
                    out.m_kind = CoverPattern::Kind::Values;
                    if (pattern.m_alternatives.size() == 1 && pattern.m_alternatives[0].m_high == nullptr) {
                        if (const auto *flag = dynamic_cast<const BooleanLiteralExpr *>(pattern.m_alternatives[0].m_low)) {
                            out.m_kind = CoverPattern::Kind::Bool;
                            out.m_bool = flag->m_value;
                        }
                    }
                    return out;
                }
                if (pattern.m_path.size() != 2) return out;
                const EnumDeclNode *en = m_pass0.find_enum(pattern.m_path[0]);
                if (en == nullptr) return out;
                for (size_t v = 0; v < en->m_variants.size(); ++v) {
                    if (en->m_variants[v].m_name != pattern.m_path[1]) continue;
                    out.m_kind = CoverPattern::Kind::Variant;
                    out.m_enum = en;
                    out.m_variant = v;
                }
                if (out.m_kind != CoverPattern::Kind::Variant) return CoverPattern{};   // reported above
                for (const MatchBinding &binding: pattern.m_bindings) {
                    out.m_inside.push_back(binding.m_nested != nullptr ? reduce(*binding.m_nested) : CoverPattern{});
                }
                return out;
            };
            std::vector<CoverPattern> reduced;
            reduced.reserve(arms.size());   // the rows point into it
            for (const MatchArm &arm: arms) {
                if (arm.m_guard == nullptr) reduced.push_back(reduce(arm));
            }
            // every variant that is not covered is named (the first missing value inside each)
            std::string missing;
            for (size_t v = 0; v < enum_decl->m_variants.size(); ++v) {
                const size_t arity = enum_decl->m_variants[v].m_payload.size();
                std::vector<CoverRow> specialized;
                for (const CoverPattern &pattern: reduced) {
                    if (pattern.m_kind == CoverPattern::Kind::Any) {
                        specialized.emplace_back(arity, &ANY_PATTERN);
                    } else if (pattern.m_kind == CoverPattern::Kind::Variant && pattern.m_enum == enum_decl && pattern.m_variant == v) {
                        CoverRow row;
                        for (size_t i = 0; i < arity; ++i) row.push_back(i < pattern.m_inside.size() ? &pattern.m_inside[i] : &ANY_PATTERN);
                        specialized.push_back(std::move(row));
                    }
                }
                const auto inner = uncovered(specialized, arity);
                if (!inner) continue;
                std::string text = name_of(enum_name) + "::" + name_of(enum_decl->m_variants[v].m_name);
                // a variant no arm names is written alone, as before; one whose inside is partly covered shows what is left
                const bool named_somewhere = !specialized.empty();
                if (named_somewhere && arity > 0) {
                    text += "(";
                    for (size_t i = 0; i < arity; ++i) text += (i == 0 ? "" : ", ") + (*inner)[i];
                    text += ")";
                }
                missing += (missing.empty() ? "" : ", ") + text;
            }
            if (!missing.empty()) {
                m_diag.error(match_span, "match is not exhaustive: missing " + missing + " (or add a '_' arm)");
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
                if (!reason.empty()) m_diag.error(node->m_span, "the arms of a match give different types: " + reason);
            }
        } else if (!arm_types.empty() && arm_types.front().second.m_kind == Kind::Null) {
            merged = arm_types.front().second;
        }
        m_expr_types[value] = merged;   // assign, not emplace: an earlier query may have cached 'unknown'
    }

    bool TypeCheckerPass2::always_returns(const std::vector<StmtNode *> &stmts) const {
        for (const StmtNode *stmt: stmts) {
            if (stmt_always_returns(stmt)) return true;
        }
        return false;
    }

    bool TypeCheckerPass2::stmt_always_returns(const StmtNode *stmt) const {
        if (stmt == nullptr) return false;
        if (dynamic_cast<const ReturnStmt *>(stmt) != nullptr) return true;
        if (const auto *block = dynamic_cast<const BlockStmt *>(stmt)) return always_returns(block->m_statements);
        if (const auto *if_stmt = dynamic_cast<const IfStmt *>(stmt)) {
            return if_stmt->m_else != nullptr && stmt_always_returns(if_stmt->m_then) && stmt_always_returns(
                       if_stmt->m_else);
        }
        if (const auto *match = dynamic_cast<const MatchStmt *>(stmt)) {
            // Exhaustiveness is checked where the match is checked, so every arm returning is enough here.
            if (match->m_arms.empty()) return false;
            for (const MatchArm &arm: match->m_arms) {
                if (!stmt_always_returns(arm.m_body)) return false;
            }
            return true;
        }
        if (const auto *conditional = dynamic_cast<const ConditionalStmt *>(stmt)) {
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
        if (const auto *expr_stmt = dynamic_cast<const ExprStmt *>(stmt)) {
            // A call to a function declared `-> !` never comes back.
            if (const auto *call = dynamic_cast<const CallExpr *>(expr_stmt->m_expr)) {
                const FunctionDeclNode *callee = resolve_callee(call);
                return callee != nullptr && callee->m_return_type != nullptr &&
                       callee->m_return_type->m_kind == TypeNodeKind::Never;
            }
        }
        return false;
    }
} // namespace fool
