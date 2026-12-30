/**
 * @file ParserTypes.cpp
 * @brief Parser: interfaces, rulesets, constraints, classes/structs, blueprints and enums (split out of ParserDecl.cpp).
 */

module;

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

module fool.parser;

namespace fool {

namespace {

std::string describe(const Token& tok) {
    return std::string(tok.m_raw_lexeme.empty() ? token_kind_to_str(tok.m_kind) : tok.m_raw_lexeme);
}

} // namespace

InterfaceDeclNode* Parser::parse_interface() {
    auto* interface = m_arena.create<InterfaceDeclNode>();
    Token name = consume(TokenKind::Identifier, "Expected interface name");
    interface->m_name = name.m_symbol_id;
    if (check(TokenKind::Less)) interface->m_type_params = parse_generic_params();

    consume(TokenKind::OpenBrace, "Expected '{' after interface name");
    while (!check(TokenKind::CloseBrace) && !is_at_end()) {
        size_t before = m_cursor;
        const bool is_static_fn = match(TokenKind::KwStatic);
        bool is_async = match(TokenKind::KwAsync);
        if (match(TokenKind::KwFn)) {
            if (FunctionDeclNode* fn = parse_function(is_async)) {
                if (is_static_fn && fn->m_receiver.m_kind != ReceiverKind::None) error(fn->m_span, "P0054", "a 'static' function has no receiver: remove 'static' or the 'this' parameter");
                interface->m_methods.push_back(fn);
            }
        } else {
            error_here("P0054", "Expected 'fn' inside interface, found '" + describe(current()) + "'");
            synchronize_statement();
        }
        if (m_cursor == before) advance();
    }
    consume(TokenKind::CloseBrace, "Expected '}' to close interface");
    return interface;
}

// ---------------------------------------------------------------------------------------------
// Rulesets and constraints
// ---------------------------------------------------------------------------------------------

/// `ruleset Name<T> { requires ...; field ...; }` or `ruleset Name<T> = <constraint>;`
RulesetDeclNode* Parser::parse_ruleset() {
    auto* ruleset = m_arena.create<RulesetDeclNode>();
    const SourceLocation start = current().m_span.m_start;
    Token name = consume(TokenKind::Identifier, "Expected ruleset name");
    ruleset->m_name = name.m_symbol_id;
    if (check(TokenKind::Less)) ruleset->m_type_params = parse_generic_params();
    else error_here("P0055", "a ruleset is a condition on types: write its type parameters, e.g. 'ruleset Small<T> { ... }'");
    if (match(TokenKind::Equal)) {
        ruleset->m_alias = parse_constraint();
        consume(TokenKind::Semicolon, "Expected ';' after 'ruleset " + std::string(StringInterner::get().resolve(ruleset->m_name)) + "<...> = ...'");
        ruleset->m_span = span_from(start);
        return ruleset;
    }
    consume(TokenKind::OpenBrace, "Expected '{' or '=' after the ruleset's type parameters");
    while (!check(TokenKind::CloseBrace) && !is_at_end()) {
        const size_t before = m_cursor;
        const SourceLocation item_start = current().m_span.m_start;
        if (check_identifier("requires") && peek().m_kind == TokenKind::OpenParen && looks_like_requires_params()) {
            advance();   // 'requires'
            RequiresBlock block;
            consume(TokenKind::OpenParen, "Expected '(' after 'requires'");
            while (!check(TokenKind::CloseParen) && !is_at_end()) {
                ParameterDecl param;
                param.m_span.m_start = current().m_span.m_start;
                Token param_name = consume(TokenKind::Identifier, "Expected a name for a made-up value, e.g. 'requires (c: &const C)'");
                if (param_name.m_kind == TokenKind::Invalid) break;
                param.m_name = param_name.m_symbol_id;
                consume(TokenKind::Colon, "Expected ':' and a type after '" + std::string(param_name.m_raw_lexeme) + "'");
                param.m_type = parse_type();
                param.m_span.m_end = previous_end();
                if (param.m_type == nullptr) break;
                block.m_params.push_back(param);
                if (!match(TokenKind::Comma)) break;
            }
            consume(TokenKind::CloseParen, "Expected ')' after the values of 'requires'");
            consume(TokenKind::OpenBrace, "Expected '{' and the expressions that must compile");
            while (!check(TokenKind::CloseBrace) && !is_at_end()) {
                const size_t requirement_start = m_cursor;
                ExprRequirement requirement;
                const SourceLocation expr_start = current().m_span.m_start;
                requirement.m_expr = parse_expression();
                if (requirement.m_expr == nullptr) {
                    synchronize_statement();
                    if (m_cursor == requirement_start) advance();
                    continue;
                }
                if (match(TokenKind::Arrow)) requirement.m_result = parse_type();
                if (check_identifier("nothrow")) {
                    error_here("P0055", "'nothrow' requirements are not supported yet: Fool does not track which functions can panic");
                    advance();
                }
                requirement.m_span = span_from(expr_start);
                consume(TokenKind::Semicolon, "Expected ';' after a requirement");
                block.m_requirements.push_back(requirement);
            }
            consume(TokenKind::CloseBrace, "Expected '}' to close the requirements");
            block.m_span = span_from(item_start);
            ruleset->m_blocks.push_back(std::move(block));
        } else if (check_identifier("requires")) {
            advance();
            if (ConstraintNode* constraint = parse_constraint()) ruleset->m_constraints.push_back(constraint);
            consume(TokenKind::Semicolon, "Expected ';' after a 'requires' condition");
        } else if (check_identifier("field")) {
            advance();
            FieldRequirement field;
            // `field C::capacity: usize;`: the owner type, then `::` and the field's name
            if (!check(TokenKind::Identifier)) {
                error_here("P0055", "Expected 'field Type::name: FieldType;'");
                synchronize_statement();
            } else {
                auto* owner = new_path_type();
                { const Token owner_name = advance(); owner->m_path.push_back(unaliased(owner_name.m_symbol_id, owner_name.m_span)); }
                if (check(TokenKind::Less)) owner->m_generic_args = parse_generic_args();
                owner->m_span = span_from(item_start);
                field.m_owner = owner;
                consume(TokenKind::DoubleColon, "Expected '::' and the field's name, e.g. 'field C::len: usize;'");
                Token field_name = consume(TokenKind::Identifier, "Expected the field's name");
                field.m_field = field_name.m_symbol_id;
                consume(TokenKind::Colon, "Expected ':' and the field's type");
                field.m_type = parse_type();
                field.m_span = span_from(item_start);
                consume(TokenKind::Semicolon, "Expected ';' after a field requirement");
                if (field.m_type != nullptr && field.m_field != INVALID_SYMBOL_ID) ruleset->m_fields.push_back(field);
            }
        } else if (check_identifier("type") && peek().m_kind == TokenKind::Identifier) {
            error_here("P0055", "associated types ('type C::Item;') are not supported yet: Fool types have no member types");
            synchronize_statement();
        } else if (check(TokenKind::KwFn) || check(TokenKind::KwStatic) || check(TokenKind::KwAsync)) {
            // `fn len(this &const self) -> usize;`: a member function the first type parameter has; `fn T::name(...)` names another one
            const SourceLocation static_at = current().m_span.m_start;   // where `static` is, or goes
            const bool is_static_fn = match(TokenKind::KwStatic);
            const bool is_async = match(TokenKind::KwAsync);
            if (consume(TokenKind::KwFn, "Expected 'fn' in a ruleset's function").m_kind == TokenKind::Invalid) {
                synchronize_statement();
            } else if (FunctionDeclNode* fn = parse_function(is_async)) {
                const auto spelled = [](SymbolID id) { return std::string(StringInterner::get().resolve(id)); };
                if (fn->m_has_body) error(fn->m_span, "P0055", "a function in a ruleset is a requirement: it ends with ';' and has no body");
                if (is_static_fn && fn->m_receiver.m_kind != ReceiverKind::None) {
                    error(fn->m_span, "P0055", "a 'static' function has no receiver: remove 'static' or the 'this' parameter");
                } else if (!is_static_fn && fn->m_receiver.m_kind == ReceiverKind::None) {
                    const size_t errors = m_diag.error_count();
                    error(fn->m_span, "P0055", "'" + spelled(fn->m_name) + "' has no receiver, so it is a static function: write 'static fn'");
                    if (m_diag.error_count() > errors) m_diag.fix("insert 'static'", {FixEdit::insert(static_at, "static ")});
                }
                if (fn->m_owner != INVALID_SYMBOL_ID && std::ranges::none_of(ruleset->m_type_params, [fn](const GenericParam& p) { return p.m_name == fn->m_owner; })) {
                    error(fn->m_span, "P0055", "'" + spelled(fn->m_owner) + "' is not a type parameter of ruleset '" + spelled(ruleset->m_name) + "'");
                } else {
                    ruleset->m_methods.push_back(fn);
                }
            }
        } else {
            error_here("P0055", "Expected 'requires', 'fn', 'field' or '}' in a ruleset, found '" + describe(current()) + "'");
            synchronize_statement();
        }
        if (m_cursor == before) advance();
    }
    consume(TokenKind::CloseBrace, "Expected '}' to close the ruleset");
    ruleset->m_span = span_from(start);
    return ruleset;
}

/// After `requires`: `(name: Type, ...)` (made-up values) rather than a parenthesized condition such as `(N > 0)`.
bool Parser::looks_like_requires_params() const {
    // `requires (` then `)` (no values) or an identifier followed by ':' (not '::')
    if (peek(2).m_kind == TokenKind::CloseParen) return true;
    return peek(2).m_kind == TokenKind::Identifier && peek(3).m_kind == TokenKind::Colon;
}

/// `requires <condition>` after a signature or a field: null when there is none.
ConstraintNode* Parser::parse_condition_clause() {
    if (check_identifier("where")) error_here("P0056", "a condition is written with 'requires', not 'where'");
    else if (!check_identifier("requires")) return nullptr;
    advance();
    return parse_constraint();
}

ConstraintNode* Parser::parse_constraint() {
    ConstraintNode* lhs = parse_constraint_and();
    while (lhs != nullptr && check(TokenKind::PipePipe)) {
        const SourceLocation start = lhs->m_span.m_start;
        advance();
        auto* node = m_arena.create<ConstraintNode>(ConstraintKind::Or);
        node->m_lhs = lhs;
        node->m_rhs = parse_constraint_and();
        if (node->m_rhs == nullptr) return nullptr;
        node->m_span = span_from(start);
        lhs = node;
    }
    return lhs;
}

ConstraintNode* Parser::parse_constraint_and() {
    ConstraintNode* lhs = parse_constraint_unary();
    while (lhs != nullptr && check(TokenKind::AmpAmp)) {
        const SourceLocation start = lhs->m_span.m_start;
        advance();
        auto* node = m_arena.create<ConstraintNode>(ConstraintKind::And);
        node->m_lhs = lhs;
        node->m_rhs = parse_constraint_unary();
        if (node->m_rhs == nullptr) return nullptr;
        node->m_span = span_from(start);
        lhs = node;
    }
    return lhs;
}

ConstraintNode* Parser::parse_constraint_unary() {
    const NestingScope nesting(*this);
    if (m_too_deep) return nullptr;
    const SourceLocation start = current().m_span.m_start;
    if (match(TokenKind::Bang)) {
        auto* node = m_arena.create<ConstraintNode>(ConstraintKind::Not);
        node->m_lhs = parse_constraint_unary();
        if (node->m_lhs == nullptr) return nullptr;
        node->m_span = span_from(start);
        return node;
    }
    if (check(TokenKind::OpenParen)) {
        // `(Hashable<T> || Small<T>)` groups conditions; `(N > 0)` / `(@size_of<T>() <= 8)` is a constant expression
        const bool group = peek().m_kind == TokenKind::OpenParen || peek().m_kind == TokenKind::Bang ||
                           (peek().m_kind == TokenKind::Identifier &&
                            (peek(2).m_kind == TokenKind::Less || (peek(2).m_kind == TokenKind::Colon)));
        if (group) {
            advance();
            ConstraintNode* inner = parse_constraint();
            consume(TokenKind::CloseParen, "Expected ')' to close the condition");
            return inner;
        }
        auto* node = m_arena.create<ConstraintNode>(ConstraintKind::Expr);
        advance();   // '('
        const bool saved_angle = m_in_angle_list;
        const bool saved_no_struct = m_no_struct_literal;
        m_in_angle_list = false;
        m_no_struct_literal = false;
        node->m_expr = parse_expression();
        m_in_angle_list = saved_angle;
        m_no_struct_literal = saved_no_struct;
        consume(TokenKind::CloseParen, "Expected ')' after the condition");
        if (node->m_expr == nullptr) return nullptr;
        node->m_span = span_from(start);
        return node;
    }
    if (check(TokenKind::Identifier) && peek().m_kind == TokenKind::Colon) {
        // `T: Shape`, `T: Hashable` (a ruleset of one type)
        auto* node = m_arena.create<ConstraintNode>(ConstraintKind::Implements);
        node->m_type = parse_type();
        consume(TokenKind::Colon, "Expected ':'");
        Token name = consume(TokenKind::Identifier, "Expected an interface or a ruleset after ':'");
        node->m_name = unaliased(name.m_symbol_id, name.m_span);
        if (check(TokenKind::Less)) node->m_args = parse_generic_args();
        node->m_each = match(TokenKind::DotDotDot);   // `Ts: Shape...`: for every type of the pack
        node->m_span = span_from(start);
        return node;
    }
    if (check(TokenKind::Identifier)) {
        auto* node = m_arena.create<ConstraintNode>(ConstraintKind::Ruleset);
        { const Token ruleset = advance(); node->m_name = unaliased(ruleset.m_symbol_id, ruleset.m_span); }
        if (!check(TokenKind::Less)) {
            error_here("P0057", "Expected '<' and the types the condition is about, e.g. '" +
                       std::string(StringInterner::get().resolve(node->m_name)) + "<T>' (or 'T: " +
                       std::string(StringInterner::get().resolve(node->m_name)) + "')");
            return nullptr;
        }
        node->m_args = parse_generic_args();
        node->m_each = match(TokenKind::DotDotDot);   // `Implements<Ts, Shape>...`: for every type of the pack
        node->m_span = span_from(start);
        return node;
    }
    error_here("P0057", "Expected a condition on types, such as 'Hashable<T>', 'T: Shape', '(N > 0)' or '!Pointer<T>', found '" + describe(current()) + "'");
    return nullptr;
}

ClassDeclNode* Parser::parse_class(bool is_struct) {
    auto* cls = m_arena.create<ClassDeclNode>();
    cls->m_is_struct = is_struct;
    Token name = consume(TokenKind::Identifier, is_struct ? "Expected struct name" : "Expected class name");
    cls->m_name = name.m_symbol_id;
    if (check(TokenKind::Less)) cls->m_type_params = parse_generic_params();
    if (match(TokenKind::Colon)) {
        // `class Dog: Animal, Shape { ... }`: a base class and interfaces. The base is stored first, as the private field `super`
        cls->m_base = parse_type();
        if (cls->m_base != nullptr) {
            ParameterDecl super_field(StringInterner::get().intern("super"), cls->m_base);
            super_field.m_span = cls->m_base->m_span;
            cls->m_fields.push_back(super_field);
        }
        while (match(TokenKind::Comma)) {
            if (TypeNode* interface = parse_type()) cls->m_interfaces.push_back(interface);
        }
    }

    consume(TokenKind::OpenBrace, "Expected '{' after type name");
    while (!check(TokenKind::CloseBrace) && !is_at_end()) {
        size_t before = m_cursor;
        std::vector<AttributeNode> attrs;
        if (at_macro_call()) {
            skip_macro_call(MacroPosition::Member);
            match(TokenKind::Semicolon);
            continue;
        }
        while (check(TokenKind::At) || check(TokenKind::Dollar)) {
            if (at_macro_attribute()) skip_macro_attribute(MacroPosition::Member);
            else attrs.push_back(parse_attribute());
        }

        const SourceLocation member_start = current().m_span.m_start;
        // Visibility of a member: a class's members are private to the file unit unless written `pub`; a struct's are public unless
        // written `priv`. `mod` makes a member usable in every file of the module, `pkg` in every module of the package. The keyword
        // that restates the default is accepted and changes nothing.
        const bool wrote_pub = match(TokenKind::KwPub);
        const bool wrote_priv = !wrote_pub && match(TokenKind::KwPriv);
        const bool wrote_mod = !wrote_pub && !wrote_priv && match(TokenKind::KwMod);
        const bool wrote_pkg = !wrote_pub && !wrote_priv && !wrote_mod && match(TokenKind::KwPkg);
        if (check(TokenKind::KwPub) || check(TokenKind::KwPriv) || check(TokenKind::KwMod) || check(TokenKind::KwPkg)) {
            if (wrote_pub || wrote_priv || wrote_mod || wrote_pkg) {
                error_here("P0058", "a member has one of 'pub', 'pkg', 'mod' and 'priv', not two");
                advance();
            }
        }
        while (check(TokenKind::At) && (wrote_pub || wrote_priv || wrote_mod || wrote_pkg)) attrs.push_back(parse_attribute());   // `mod @implicit ctor ~fields;`
        const bool is_pub = wrote_pub || (is_struct && !wrote_priv && !wrote_mod && !wrote_pkg);
        const bool is_mod = wrote_mod;
        const bool is_pkg = wrote_pkg;
        // `virtual` / `override` / `shadow` / `final` before `fn` (contextual words: a field may still be named `virtual`)
        bool wrote_virtual = false, wrote_override = false, wrote_shadow = false, wrote_final = false;
        const auto is_dispatch_word = [&]() {
            return (check_identifier("virtual") || check_identifier("override") || check_identifier("shadow") || check_identifier("final")) &&
                   peek().m_kind != TokenKind::Colon && peek().m_kind != TokenKind::OpenParen;
        };
        while (is_dispatch_word()) {
            const std::string word(StringInterner::get().resolve(current().m_symbol_id));
            bool& flag = word == "virtual" ? wrote_virtual : word == "override" ? wrote_override : word == "shadow" ? wrote_shadow : wrote_final;
            if (flag) error_here("P0058", "'" + word + "' is written twice");
            flag = true;
            advance();
        }
        const bool wrote_dispatch = wrote_virtual || wrote_override || wrote_shadow || wrote_final;
        const SourceLocation static_at = current().m_span.m_start;   // where `static` is, or goes
        const bool is_static = match(TokenKind::KwStatic);
        bool is_async = check(TokenKind::KwAsync);
        if (is_async) advance();
        if (wrote_dispatch && (is_static || !check(TokenKind::KwFn))) {
            error_here("P0058", "'virtual', 'override', 'shadow' and 'final' apply to a method: write them right before 'fn' of a method with a receiver");
        }
        if (is_static && (check(TokenKind::KwVar) || check(TokenKind::KwConst) || check(TokenKind::KwConstx))) {
            // `static var count: i64 = 0;` is a variable of the type: a module-level variable that is reached as `Class::count`.
            if (VarDeclNode* var = parse_var_decl()) {
                var->m_is_pub = is_pub;
                var->m_is_mod = is_mod;
                var->m_is_pkg = is_pkg;
                var->m_span = SourceSpan{member_start, previous_end()};
                const std::string outer = m_current_namespace == INVALID_SYMBOL_ID ? std::string() : std::string(StringInterner::get().resolve(m_current_namespace)) + "::";
                var->m_namespace = StringInterner::get().intern(outer + std::string(StringInterner::get().resolve(cls->m_name)));
                if (!cls->m_type_params.empty()) error(var->m_span, "P0058", "a static variable of a generic type is not supported (it would need one per instantiation)");
                cls->m_statics.push_back(var);
            }
        } else if (check(TokenKind::KwCtor) && peek().m_kind == TokenKind::Tilde && peek(2).m_kind == TokenKind::Identifier &&
                   StringInterner::get().resolve(peek(2).m_symbol_id) == "fields") {
            // `@implicit ctor ~fields;`: braces may still fill the fields although the type has constructors
            const Token at = current();
            advance();
            advance();
            advance();
            consume(TokenKind::Semicolon, "Expected ';' after 'ctor ~fields' (it has no parameters and no body)");
            bool implicit = false;
            for (const AttributeNode& attr : attrs) {
                if (StringInterner::get().resolve(attr.m_name) == "implicit" && attr.m_args.empty()) implicit = true;
                else error(attr.m_span, "P0058", "'ctor ~fields' takes only '@implicit'");
            }
            if (!implicit) error(at.m_span, "P0058", "write '@implicit ctor ~fields;': braces fill the fields without a call");
            if (cls->m_fields_ctor) error(at.m_span, "P0058", "'ctor ~fields' is written twice");
            cls->m_fields_ctor = true;
            cls->m_fields_pub = is_pub;
            cls->m_fields_mod = is_mod;
            cls->m_fields_pkg = is_pkg;
        } else if (check(TokenKind::KwCtor) || check(TokenKind::KwDtor)) {
            if (is_static) error_here("P0058", "a constructor is not 'static': it already belongs to the type");
            std::vector<GenericArg> self_args;
            for (const GenericParam& param : cls->m_type_params) {
                auto* arg_type = new_path_type();
                arg_type->m_path = {param.m_name};
                self_args.push_back(GenericArg{INVALID_SYMBOL_ID, arg_type, nullptr});
            }
            if (FunctionDeclNode* fn = parse_ctor_or_dtor(cls->m_name, self_args, false)) {
                fn->m_attributes = std::move(attrs);
                fn->m_is_pub = is_pub;
                fn->m_is_mod = is_mod;
                fn->m_is_pkg = is_pkg;
                cls->m_methods.push_back(fn);
            }
        } else if (match(TokenKind::KwFn)) {
            if (FunctionDeclNode* fn = parse_function(is_async)) {
                fn->m_attributes = std::move(attrs);
                fn->m_is_pub = is_pub;
                fn->m_is_mod = is_mod;
                fn->m_is_pkg = is_pkg;
                fn->m_is_virtual = wrote_virtual;
                fn->m_is_override = wrote_override;
                fn->m_is_shadow = wrote_shadow;
                fn->m_is_final = wrote_final;
                // The receiver tells a method from a static function; `static` makes the second kind easy to see.
                if (is_static && fn->m_receiver.m_kind != ReceiverKind::None) {
                    error(fn->m_span, "P0058", "a 'static fn' has no receiver: remove 'static' or the 'this' parameter of '" + std::string(StringInterner::get().resolve(fn->m_name)) + "'");
                } else if (!is_static && fn->m_receiver.m_kind == ReceiverKind::None) {
                    const size_t errors = m_diag.error_count();
                    error(fn->m_span, "P0058", "'" + std::string(StringInterner::get().resolve(fn->m_name)) + "' has no receiver, so it is a static function: write 'static fn'");
                    if (m_diag.error_count() > errors) m_diag.fix("insert 'static'", {FixEdit::insert(static_at, "static ")});
                }
                // `fn begin(this &self)` and `fn begin(this &const self)`: a const pair (C++'s `begin()` / `begin() const`). The call
                // picks one by the object's constness; inside, the `&const` one is named `begin const`.
                for (FunctionDeclNode* other : cls->m_methods) {
                    if (other->m_name != fn->m_name) continue;
                    const ReceiverKind mine = fn->m_receiver.m_kind;
                    const ReceiverKind theirs = other->m_receiver.m_kind;
                    const bool pair = (mine == ReceiverKind::ByConstRef && theirs == ReceiverKind::ByMutRef) ||
                                      (mine == ReceiverKind::ByMutRef && theirs == ReceiverKind::ByConstRef);
                    if (!pair) break;   // reported as a duplicate by the checker
                    if (fn->m_params.size() != other->m_params.size()) {
                        error(fn->m_span, "P0058", "the two methods '" + std::string(StringInterner::get().resolve(fn->m_name)) +
                                              "' of a const pair take the same parameters; only the receiver differs ('this &self' / 'this &const self')");
                    }
                    FunctionDeclNode* const_one = mine == ReceiverKind::ByConstRef ? fn : other;
                    const_one->m_name = StringInterner::get().intern(std::string(StringInterner::get().resolve(const_one->m_name)) + " const");
                    break;
                }
                cls->m_methods.push_back(fn);
            }
        } else if (is_static) {
            error_here("P0058", "Expected 'fn', 'var', 'const' or 'constx' after 'static', found '" + describe(current()) + "'");
            synchronize_statement();
        } else if ((check(TokenKind::Identifier) && peek().m_kind == TokenKind::Colon) || check(TokenKind::KwMut)) {
            ParameterDecl field;
            field.m_is_pub = is_pub;
            field.m_is_mod = is_mod;
            field.m_is_pkg = is_pkg;
            field.m_span.m_start = current().m_span.m_start;
            if (match(TokenKind::KwMut)) {
                // `mut lock: Mutex;`: changeable through a const object, like C++'s `mutable`
                field.m_is_mut = true;
                if (!check(TokenKind::Identifier) || peek().m_kind != TokenKind::Colon) {
                    error_here("P0058", "Expected a field after 'mut' ('mut name: Type;'): only fields are 'mut', found '" + describe(current()) + "'");
                    synchronize_statement();
                    continue;
                }
            }
            field.m_name = advance().m_symbol_id;
            advance(); // ':'
            field.m_type = parse_type();
            field.m_where = parse_condition_clause();   // `cache: u64 requires Hashable<T>;`: only in the instances that meet it
            field.m_span.m_end = previous_end();
            consume(TokenKind::Semicolon, "Expected ';' after field declaration");
            if (field.m_type != nullptr) cls->m_fields.push_back(field);
        } else {
            error_here("P0058", "Expected field or method in type body, found '" + describe(current()) + "'");
            synchronize_statement();
        }
        if (m_cursor == before) advance();
    }
    consume(TokenKind::CloseBrace, "Expected '}' to close type body");
    return cls;
}

BlueprintDeclNode* Parser::parse_blueprint() {
    auto* blueprint = m_arena.create<BlueprintDeclNode>();
    Token name = consume(TokenKind::Identifier, "Expected blueprint name");
    blueprint->m_name = name.m_symbol_id;
    if (check(TokenKind::Less)) blueprint->m_type_params = parse_generic_params();

    consume(TokenKind::OpenBrace, "Expected '{' after blueprint name");
    while (!check(TokenKind::CloseBrace) && !is_at_end()) {
        size_t before = m_cursor;
        bool is_async = match(TokenKind::KwAsync);
        if (match(TokenKind::KwFn)) {
            if (FunctionDeclNode* fn = parse_function(is_async)) blueprint->m_declarations.push_back(fn);
        } else {
            error_here("P0059", "Expected 'fn' inside blueprint, found '" + describe(current()) + "'");
            synchronize_statement();
        }
        if (m_cursor == before) advance();
    }
    consume(TokenKind::CloseBrace, "Expected '}' to close blueprint");
    return blueprint;
}

EnumDeclNode* Parser::parse_enum() {
    auto* en = m_arena.create<EnumDeclNode>();
    Token name = consume(TokenKind::Identifier, "Expected enum name");
    en->m_name = name.m_symbol_id;
    if (check(TokenKind::Less)) en->m_type_params = parse_generic_params();
    if (match(TokenKind::Colon)) {   // `enum Mode: u8`: the integer type of the variant values
        en->m_underlying = parse_type();
        if (en->m_underlying == nullptr) return en;
    }

    if (!match(TokenKind::OpenBrace)) {
        error_here("P0060", "Expected '{' after enum name, found '" + describe(current()) + "'");
        synchronize_declaration();
        return en;
    }
    while (!check(TokenKind::CloseBrace) && !is_at_end()) {
        EnumVariant variant;
        variant.m_span.m_start = current().m_span.m_start;
        Token vname = consume(TokenKind::Identifier, "Expected enum variant name");
        if (vname.m_kind == TokenKind::Invalid) break;
        variant.m_name = vname.m_symbol_id;
        if (match(TokenKind::OpenParen)) {
            while (!check(TokenKind::CloseParen) && !is_at_end()) {
                TypeNode* payload = parse_type();
                if (payload == nullptr) break;
                variant.m_payload.push_back(payload);
                if (!match(TokenKind::Comma)) break;
            }
            consume(TokenKind::CloseParen, "Expected ')' after variant payload types");
        }
        if (match(TokenKind::Equal)) {   // `Read = 2`
            variant.m_value = parse_expression();
            if (variant.m_value == nullptr) {   // reported; skip to the next variant
                while (!check(TokenKind::Comma) && !check(TokenKind::CloseBrace) && !is_at_end()) advance();
            }
        }
        variant.m_span.m_end = previous_end();
        en->m_variants.push_back(std::move(variant));
        if (!match(TokenKind::Comma)) break;
    }
    consume(TokenKind::CloseBrace, "Expected '}' to close enum");
    return en;
}

} // namespace fool
