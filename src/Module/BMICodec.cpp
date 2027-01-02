//
// Created by jmbab on 05-11-2026.
//

/**
 * @file BMICodec.cpp
 * @brief Lossless binary encoding of a parsed module (the `.flbmi` payload).
 *
 * Payload layout:
 *
 *     u32 string_count, then string_count x { u32 length, bytes }      -- the string table
 *     module: sym name, params, sections, declarations, span
 *
 * Names (`SymbolID`) are written as 1-based indices into the string table (0 = invalid symbol),
 * because interner ids are only stable within one process. Nodes start with a one-byte tag followed
 * by their source span; a 0 tag is a null pointer. The decoder checks every length against the bytes
 * that remain and limits nesting, so arbitrary input can neither read out of bounds nor exhaust memory
 * or the stack.
 */

module;

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

module fool.bmi;

namespace fool {

namespace {

constexpr int MAX_DEPTH = 1000;

enum Tag : uint8_t {
    // expressions
    ExprNull = 0, ExprInt = 1, ExprFloat, ExprString, ExprBool, ExprIdent, ExprPath, ExprUnary, ExprBinary,
    ExprCast, ExprMember, ExprIndex, ExprCall, ExprIntrinsic, ExprStruct, ExprNullLiteral, ExprLambda, ExprMatch, ExprChar, ExprSpread,
    ExprWideInt,   // an integer literal above 2^64 - 1: its low and high words
    // statements
    StmtReturn = 1, StmtExpr, StmtDecl, StmtBlock, StmtIf, StmtWhile, StmtFor, StmtBreak, StmtContinue, StmtConditional, StmtMatch, StmtPackFor,
    // declarations
    DeclCondBlock = 1, DeclImport, DeclVar, DeclFunction, DeclInterface, DeclClass, DeclBlueprint, DeclEnum, DeclNamespace, DeclRuleset, DeclUse, DeclTypeAlias
};

// ---------------------------------------------------------------------------------------------
// Writer
// ---------------------------------------------------------------------------------------------

class Writer {
    // 1. Member variables
    std::vector<uint8_t> m_body;
    std::vector<std::string> m_strings;
    std::unordered_map<std::string, uint32_t> m_string_index;
    bool m_ok{true};
    int m_depth{0};

public:
    // 2. Member functions
    [[nodiscard]] bool ok() const { return m_ok; }

    std::vector<uint8_t> finish() {
        std::vector<uint8_t> out;
        append_u32(out, static_cast<uint32_t>(m_strings.size()));
        for (const std::string& s : m_strings) {
            append_u32(out, static_cast<uint32_t>(s.size()));
            out.insert(out.end(), s.begin(), s.end());
        }
        out.insert(out.end(), m_body.begin(), m_body.end());
        return out;
    }

    void write_module(const ModuleAST& m) {
        sym(m.m_module_name);
        span(m.m_span);
        span(m.m_module_span);
        sym(m.m_module_part);
        count(m.m_parameters.size());
        for (const ModuleParam& p : m.m_parameters) {
            sym(p.m_name);
            expr(p.m_default_value);
        }
        sym(m.m_prefix);
        span(m.m_prefix_span);
        syms(m.m_module_sections);
        decls(m.m_declarations);
    }

private:
    static void append_u32(std::vector<uint8_t>& out, uint32_t v) {
        for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>(v >> (8 * i)));
    }

    void u8(uint8_t v) { m_body.push_back(v); }
    void u16(uint16_t v) { for (int i = 0; i < 2; ++i) m_body.push_back(static_cast<uint8_t>(v >> (8 * i))); }
    void u32(uint32_t v) { append_u32(m_body, v); }
    void u64(uint64_t v) { for (int i = 0; i < 8; ++i) m_body.push_back(static_cast<uint8_t>(v >> (8 * i))); }
    void count(size_t n) { u32(static_cast<uint32_t>(n)); }
    void boolean(bool b) { u8(b ? 1 : 0); }
    void fail() { m_ok = false; }

    uint32_t intern_text(std::string_view text) {
        std::string key(text);
        auto it = m_string_index.find(key);
        if (it != m_string_index.end()) return it->second;
        m_strings.push_back(key);
        uint32_t index = static_cast<uint32_t>(m_strings.size()); // 1-based
        m_string_index.emplace(std::move(key), index);
        return index;
    }

    void sym(SymbolID id) {
        if (id == INVALID_SYMBOL_ID) { u32(0); return; }
        u32(intern_text(StringInterner::get().resolve(id)));
    }
    void raw(std::string_view text) { u32(intern_text(text)); }
    void syms(const std::vector<SymbolID>& v) {
        count(v.size());
        for (SymbolID id : v) sym(id);
    }
    void span(const SourceSpan& s) {
        u32(s.m_start.m_line); u32(s.m_start.m_column); u32(s.m_start.m_offset);
        u32(s.m_end.m_line); u32(s.m_end.m_column); u32(s.m_end.m_offset);
    }

    struct DepthGuard {
        Writer& m_writer;
        explicit DepthGuard(Writer& w) : m_writer(w) { if (++m_writer.m_depth > MAX_DEPTH) m_writer.fail(); }
        ~DepthGuard() { --m_writer.m_depth; }
        [[nodiscard]] bool too_deep() const { return m_writer.m_depth > MAX_DEPTH; }
    };

    void generic_args(const std::vector<GenericArg>& args) {
        count(args.size());
        for (const GenericArg& a : args) {
            sym(a.m_name);
            type(a.m_type);
            expr(a.m_value);
        }
    }

    void generic_params(const std::vector<GenericParam>& params) {
        count(params.size());
        for (const GenericParam& p : params) {
            sym(p.m_name);
            type(p.m_constraint);
            expr(p.m_default);
            type(p.m_default_type);
            boolean(p.m_pack);
        }
    }

    void parameters(const std::vector<ParameterDecl>& params) {
        count(params.size());
        for (const ParameterDecl& p : params) {
            sym(p.m_name);
            type(p.m_type);
            expr(p.m_default_value);
            span(p.m_span);
            boolean(p.m_is_pub);
            boolean(p.m_is_mod);
            boolean(p.m_is_pkg);
            boolean(p.m_is_const);
            constraint(p.m_where);
            boolean(p.m_pack);
            boolean(p.m_is_mut);
            boolean(p.m_noalias);
            sym(p.m_noalias_count);
        }
    }

    void constraint(const ConstraintNode* c) {
        if (c == nullptr) { u8(0); return; }
        DepthGuard guard(*this);
        if (guard.too_deep()) return;
        u8(1);
        span(c->m_span);
        u8(static_cast<uint8_t>(c->m_kind));
        sym(c->m_name);
        generic_args(c->m_args);
        type(c->m_type);
        expr(c->m_expr);
        constraint(c->m_lhs);
        constraint(c->m_rhs);
        boolean(c->m_each);
    }

    void type(const TypeNode* t) {
        if (t == nullptr) { u8(0); return; }
        DepthGuard guard(*this);
        if (guard.too_deep()) return;
        u8(1);
        span(t->m_span);
        u8(static_cast<uint8_t>(t->m_kind));
        boolean(t->m_is_const);
        boolean(t->m_is_auto);
        syms(t->m_path);
        generic_args(t->m_generic_args);
        type(t->m_inner);
        count(t->m_param_types.size());
        for (const TypeNode* param : t->m_param_types) type(param);
        expr(t->m_expr);
        boolean(t->m_keep_ref);
        sym(t->m_home);
        boolean(t->m_is_simd);
    }

    void exprs(const std::vector<ExprNode*>& v) {
        count(v.size());
        for (const ExprNode* e : v) expr(e);
    }

    void match_arms(const std::vector<MatchArm>& arms) {
        count(arms.size());
        for (const MatchArm& arm : arms) {
            pattern(arm);
            stmt(arm.m_body); expr(arm.m_value); span(arm.m_span);
        }
    }

    /// The pattern of an arm, and (recursively) the patterns inside it.
    void pattern(const MatchArm& arm) {
        DepthGuard guard(*this);
        if (guard.too_deep()) return;
        syms(arm.m_path); boolean(arm.m_wildcard); boolean(arm.m_has_bindings);
        sym(arm.m_binding); expr(arm.m_guard); count(arm.m_alternatives.size());
        for (const MatchAlternative& alternative : arm.m_alternatives) { expr(alternative.m_low); expr(alternative.m_high); boolean(alternative.m_inclusive); }
        count(arm.m_bindings.size());
        for (const MatchBinding& binding : arm.m_bindings) {
            sym(binding.m_name); boolean(binding.m_ignored); span(binding.m_span);
            boolean(binding.m_nested != nullptr);
            if (binding.m_nested != nullptr) { span(binding.m_nested->m_span); pattern(*binding.m_nested); }
        }
        count(arm.m_others.size());
        for (const MatchArm* other : arm.m_others) { span(other->m_span); pattern(*other); }
    }

    void expr(const ExprNode* e) {
        if (e == nullptr) { u8(ExprNull); return; }
        DepthGuard guard(*this);
        if (guard.too_deep()) return;
        if (auto* n = fast_cast<const IntegerLiteralExpr*>(e)) {
            if (n->m_high != 0) {
                u8(ExprWideInt); span(n->m_span); u64(static_cast<uint64_t>(n->m_value)); u64(n->m_high);
            } else {
                u8(n->m_is_char ? ExprChar : ExprInt); span(n->m_span); u64(static_cast<uint64_t>(n->m_value));
            }
        } else if (auto* n = fast_cast<const FloatLiteralExpr*>(e)) {
            u8(ExprFloat); span(n->m_span); u64(std::bit_cast<uint64_t>(n->m_value));
        } else if (auto* n = fast_cast<const StringLiteralExpr*>(e)) {
            u8(ExprString); span(n->m_span); raw(n->m_value);
        } else if (auto* n = fast_cast<const BooleanLiteralExpr*>(e)) {
            u8(ExprBool); span(n->m_span); boolean(n->m_value);
        } else if (auto* n = fast_cast<const NullLiteralExpr*>(e)) {
            u8(ExprNullLiteral); span(n->m_span);
        } else if (auto* n = fast_cast<const IdentifierExpr*>(e)) {
            u8(ExprIdent); span(n->m_span); sym(n->m_identifier); sym(n->m_home);
        } else if (auto* n = fast_cast<const PathExpr*>(e)) {
            u8(ExprPath); span(n->m_span); syms(n->m_segments); generic_args(n->m_generic_args); u32(n->m_generic_at); sym(n->m_decl_module); sym(n->m_home);
        } else if (auto* n = fast_cast<const UnaryExpr*>(e)) {
            u8(ExprUnary); span(n->m_span); u16(static_cast<uint16_t>(n->m_op)); expr(n->m_operand); boolean(n->m_postfix);
        } else if (auto* n = fast_cast<const BinaryExpr*>(e)) {
            u8(ExprBinary); span(n->m_span); u16(static_cast<uint16_t>(n->m_op)); expr(n->m_lhs); expr(n->m_rhs);
        } else if (auto* n = fast_cast<const CastExpr*>(e)) {
            u8(ExprCast); span(n->m_span); expr(n->m_operand); type(n->m_target);
            u8(static_cast<uint8_t>(n->m_cast_kind));
        } else if (auto* n = fast_cast<const MemberExpr*>(e)) {
            u8(ExprMember); span(n->m_span); expr(n->m_object); sym(n->m_member); generic_args(n->m_generic_args);
        } else if (auto* n = fast_cast<const SpreadExpr*>(e)) {
            u8(ExprSpread); span(n->m_span); expr(n->m_operand);
        } else if (auto* n = fast_cast<const IndexExpr*>(e)) {
            u8(ExprIndex); span(n->m_span); expr(n->m_base); expr(n->m_index);
        } else if (auto* n = fast_cast<const CallExpr*>(e)) {
            u8(ExprCall); span(n->m_span); expr(n->m_callee);
            count(n->m_args.size());
            for (const CallArg& a : n->m_args) { sym(a.m_label); expr(a.m_expr); span(a.m_span); }
            boolean(n->m_range_literal);
        } else if (auto* n = fast_cast<const IntrinsicCallExpr*>(e)) {
            u8(ExprIntrinsic); span(n->m_span); sym(n->m_name); type(n->m_type); exprs(n->m_args);
        } else if (auto* n = fast_cast<const StructLiteralExpr*>(e)) {
            u8(ExprStruct); span(n->m_span); type(n->m_type);
            count(n->m_fields.size());
            for (const FieldInit& f : n->m_fields) { sym(f.m_name); expr(f.m_value); span(f.m_span); }
            expr(n->m_list);   // `{ 1, 2 }`: its values are the arguments of the list call (read back from there)
        } else if (auto* n = fast_cast<const MatchExpr*>(e)) {
            u8(ExprMatch); span(n->m_span); expr(n->m_subject);
            match_arms(n->m_arms);
        } else if (auto* n = fast_cast<const LambdaExpr*>(e)) {
            u8(ExprLambda); span(n->m_span); decl(n->m_function);
            count(n->m_captures.size());
            for (const CaptureName& c : n->m_captures) { sym(c.m_name); span(c.m_span); }
            boolean(n->m_has_capture_list); boolean(n->m_is_trailing);
            boolean(n->m_is_returned); type(n->m_declared_type);   // where untyped parameters take their types from
        } else {
            fail(); // unknown expression node: refuse to write a lossy entry
        }
    }

    void stmts(const std::vector<StmtNode*>& v) {
        count(v.size());
        for (const StmtNode* s : v) stmt(s);
    }

    void stmt(const StmtNode* s) {
        if (s == nullptr) { u8(0); return; }
        DepthGuard guard(*this);
        if (guard.too_deep()) return;
        if (auto* n = fast_cast<const ReturnStmt*>(s)) {
            u8(StmtReturn); span(n->m_span); expr(n->m_value);
        } else if (auto* n = fast_cast<const ExprStmt*>(s)) {
            u8(StmtExpr); span(n->m_span); expr(n->m_expr);
        } else if (auto* n = fast_cast<const DeclStmt*>(s)) {
            u8(StmtDecl); span(n->m_span); decl(n->m_decl);
        } else if (auto* n = fast_cast<const PackForStmt*>(s)) {
            u8(StmtPackFor); span(n->m_span); sym(n->m_var); sym(n->m_pack); span(n->m_pack_span); stmts(n->m_statements);
        } else if (auto* n = fast_cast<const BlockStmt*>(s)) {
            u8(StmtBlock); span(n->m_span); stmts(n->m_statements);
        } else if (auto* n = fast_cast<const IfStmt*>(s)) {
            u8(StmtIf); span(n->m_span); expr(n->m_condition); stmt(n->m_then); stmt(n->m_else);
        } else if (auto* n = fast_cast<const WhileStmt*>(s)) {
            u8(StmtWhile); span(n->m_span); expr(n->m_condition); stmt(n->m_body);
        } else if (auto* n = fast_cast<const ForStmt*>(s)) {
            u8(StmtFor); span(n->m_span); stmt(n->m_init); expr(n->m_condition); expr(n->m_step); stmt(n->m_body);
            u8(static_cast<uint8_t>(n->m_each));
            stmt(n->m_seq_init); stmt(n->m_seq_next); stmt(n->m_seq_stop); expr(n->m_seq_element);
        } else if (auto* n = fast_cast<const MatchStmt*>(s)) {
            u8(StmtMatch); span(n->m_span); expr(n->m_subject);
            match_arms(n->m_arms);
        } else if (fast_cast<const BreakStmt*>(s) != nullptr) {
            u8(StmtBreak); span(s->m_span);
        } else if (fast_cast<const ContinueStmt*>(s) != nullptr) {
            u8(StmtContinue); span(s->m_span);
        } else if (auto* n = fast_cast<const ConditionalStmt*>(s)) {
            u8(StmtConditional); span(n->m_span);
            count(n->m_branches.size());
            for (const ConditionalBranch& b : n->m_branches) { expr(b.m_condition); constraint(b.m_constraint); stmts(b.m_body); }
        } else {
            fail();
        }
    }

    void decls(const std::vector<DeclNode*>& v) {
        count(v.size());
        for (const DeclNode* d : v) decl(d);
    }

    void methods(const std::vector<FunctionDeclNode*>& v) {
        count(v.size());
        for (const FunctionDeclNode* f : v) decl(f);
    }

    void variables(const std::vector<VarDeclNode*>& v) {
        count(v.size());
        for (const VarDeclNode* var : v) decl(var);
    }

    void decl(const DeclNode* d) {
        if (d == nullptr) { u8(0); return; }
        DepthGuard guard(*this);
        if (guard.too_deep()) return;

        uint8_t tag = 0;
        if (fast_cast<const ConditionalDeclBlock*>(d)) tag = DeclCondBlock;
        else if (fast_cast<const ImportDeclNode*>(d)) tag = DeclImport;
        else if (fast_cast<const VarDeclNode*>(d)) tag = DeclVar;
        else if (fast_cast<const FunctionDeclNode*>(d)) tag = DeclFunction;
        else if (fast_cast<const InterfaceDeclNode*>(d)) tag = DeclInterface;
        else if (fast_cast<const RulesetDeclNode*>(d)) tag = DeclRuleset;
        else if (fast_cast<const ClassDeclNode*>(d)) tag = DeclClass;
        else if (fast_cast<const BlueprintDeclNode*>(d)) tag = DeclBlueprint;
        else if (fast_cast<const EnumDeclNode*>(d)) tag = DeclEnum;
        else if (fast_cast<const NamespaceDeclNode*>(d)) tag = DeclNamespace;
        else if (fast_cast<const UseDeclNode*>(d)) tag = DeclUse;
        else if (fast_cast<const TypeAliasDeclNode*>(d)) tag = DeclTypeAlias;
        if (tag == 0) { fail(); return; }

        u8(tag);
        span(d->m_span);
        count(d->m_attributes.size());
        for (const AttributeNode& a : d->m_attributes) {
            sym(a.m_name);
            span(a.m_span);
            count(a.m_args.size());
            for (const AttributeArg& arg : a.m_args) { sym(arg.m_key); raw(arg.m_value); }
        }
        boolean(d->m_is_active);
        sym(d->m_module);
        boolean(d->m_is_pub);
        boolean(d->m_is_mod);
        boolean(d->m_is_pkg);
        sym(d->m_namespace);
        // DeclNode::m_file is deliberately not stored: it names the path the file has *now*, and the
        // driver assigns it after loading (a renamed file with identical content still hits the cache).

        switch (tag) {
        case DeclCondBlock: {
            const auto* n = static_cast<const ConditionalDeclBlock*>(d);
            count(n->m_branches.size());
            for (const ConditionalDeclBranch& b : n->m_branches) { expr(b.m_condition); decls(b.m_declarations); }
            break;
        }
        case DeclImport: {
            const auto* n = static_cast<const ImportDeclNode*>(d);
            sym(n->m_module_path);
            u8(static_cast<uint8_t>(n->m_root)); count(n->m_up); sym(n->m_pack); sym(n->m_drive);
            count(n->m_segments.size());
            for (SymbolID s : n->m_segments) sym(s);
            boolean(n->m_selective);
            count(n->m_names.size());
            for (SymbolID s : n->m_names) sym(s);
            count(n->m_aliases.size());
            for (SymbolID s : n->m_aliases) sym(s);
            boolean(n->m_star);
            sym(n->m_prefix);
            count(n->m_template_args.size());
            for (const ImportArg& a : n->m_template_args) { sym(a.m_name); expr(a.m_value); span(a.m_span); }
            break;
        }
        case DeclVar: {
            const auto* n = static_cast<const VarDeclNode*>(d);
            sym(n->m_name); type(n->m_type); expr(n->m_initializer); u8(static_cast<uint8_t>(n->m_kind)); boolean(n->m_read_only_view); boolean(n->m_str_param);
            u32(static_cast<uint32_t>(n->m_take_arity + 1)); syms(n->m_take_fields); boolean(n->m_take_rest);
            break;
        }
        case DeclFunction: {
            const auto* n = static_cast<const FunctionDeclNode*>(d);
            sym(n->m_name); sym(n->m_owner); generic_args(n->m_owner_args); generic_params(n->m_type_params);
            // bit 0: async; bits 1..4: `virtual` / `override` / `shadow` / `final` (a file written before them holds 0 or 1 here)
            u8(static_cast<uint8_t>((n->m_is_async ? 1u : 0u) | (n->m_is_virtual ? 2u : 0u) | (n->m_is_override ? 4u : 0u) |
                                    (n->m_is_shadow ? 8u : 0u) | (n->m_is_final ? 16u : 0u) | (n->m_c_variadic ? 32u : 0u)));
            boolean(n->m_has_body); boolean(n->m_is_constx); boolean(n->m_is_forward);
            boolean(n->m_is_ctor); boolean(n->m_is_dtor); sym(n->m_ctor_self);
            u8(static_cast<uint8_t>(n->m_receiver.m_kind)); sym(n->m_receiver.m_self_name); boolean(n->m_receiver.m_noalias);
            parameters(n->m_params);
            type(n->m_return_type);
            constraint(n->m_where);
            stmts(n->m_body);
            break;
        }
        case DeclNamespace: {
            const auto* n = static_cast<const NamespaceDeclNode*>(d);
            sym(n->m_name); decls(n->m_declarations);
            break;
        }
        case DeclUse: {
            const auto* n = static_cast<const UseDeclNode*>(d);
            count(n->m_path.size());
            for (SymbolID s : n->m_path) sym(s);
            boolean(n->m_star); sym(n->m_alias);
            break;
        }
        case DeclTypeAlias: {
            const auto* n = static_cast<const TypeAliasDeclNode*>(d);
            sym(n->m_name); generic_params(n->m_type_params); type(n->m_type);
            break;
        }
        case DeclInterface: {
            const auto* n = static_cast<const InterfaceDeclNode*>(d);
            sym(n->m_name); generic_params(n->m_type_params); methods(n->m_methods);
            break;
        }
        case DeclRuleset: {
            const auto* n = static_cast<const RulesetDeclNode*>(d);
            sym(n->m_name); generic_params(n->m_type_params); constraint(n->m_alias);
            count(n->m_blocks.size());
            for (const RequiresBlock& block : n->m_blocks) {
                parameters(block.m_params);
                count(block.m_requirements.size());
                for (const ExprRequirement& r : block.m_requirements) { expr(r.m_expr); type(r.m_result); span(r.m_span); }
                span(block.m_span);
            }
            count(n->m_constraints.size());
            for (const ConstraintNode* c : n->m_constraints) constraint(c);
            count(n->m_fields.size());
            for (const FieldRequirement& f : n->m_fields) { type(f.m_owner); sym(f.m_field); type(f.m_type); span(f.m_span); }
            methods(n->m_methods);
            break;
        }
        case DeclClass: {
            const auto* n = static_cast<const ClassDeclNode*>(d);
            sym(n->m_name); boolean(n->m_is_struct); generic_params(n->m_type_params); type(n->m_base);
            count(n->m_interfaces.size());
            for (const TypeNode* i : n->m_interfaces) type(i);
            parameters(n->m_fields); methods(n->m_methods); variables(n->m_statics);
            boolean(n->m_fields_ctor); boolean(n->m_fields_pub); boolean(n->m_fields_mod); boolean(n->m_fields_pkg);
            break;
        }
        case DeclBlueprint: {
            const auto* n = static_cast<const BlueprintDeclNode*>(d);
            sym(n->m_name); generic_params(n->m_type_params); decls(n->m_declarations);
            break;
        }
        case DeclEnum: {
            const auto* n = static_cast<const EnumDeclNode*>(d);
            sym(n->m_name); generic_params(n->m_type_params); type(n->m_underlying);
            count(n->m_variants.size());
            for (const EnumVariant& v : n->m_variants) {
                sym(v.m_name);
                count(v.m_payload.size());
                for (const TypeNode* t : v.m_payload) type(t);
                expr(v.m_value);
                span(v.m_span);
            }
            break;
        }
        default:
            fail();
        }
    }
};

// ---------------------------------------------------------------------------------------------
// Reader
// ---------------------------------------------------------------------------------------------

class Reader {
    // 1. Member variables
    const uint8_t* m_pos;
    const uint8_t* m_end;
    Arena& m_arena;
    std::vector<SymbolID> m_ids;            ///< string table entry -> interned id
    std::vector<std::string_view> m_views;  ///< string table entry -> interned text
    std::vector<TypeNode*> m_type_paths;    ///< every `Path` type decoded, for ModuleAST::m_type_paths
    std::vector<PathExpr*> m_expr_paths;    ///< every qualified expression path decoded, for ModuleAST::m_expr_paths
    std::vector<IdentifierExpr*> m_home_names;   ///< every name a macro template wrote, for ModuleAST::m_home_names
    bool m_ok{true};
    int m_depth{0};

public:
    // 2. Constructors and member functions
    Reader(std::span<const uint8_t> bytes, Arena& arena)
        : m_pos(bytes.data()), m_end(bytes.data() + bytes.size()), m_arena(arena) {}

    ModuleAST* run() {
        if (!read_string_table()) return nullptr;
        auto* m = m_arena.create<ModuleAST>();
        m->m_module_name = sym();
        m->m_span = span();
        m->m_module_span = span();
        m->m_module_part = sym();
        uint32_t n = count(1);
        for (uint32_t i = 0; i < n && m_ok; ++i) {
            ModuleParam p;
            p.m_name = sym();
            p.m_default_value = expr();
            m->m_parameters.push_back(p);
        }
        m->m_prefix = sym();
        m->m_prefix_span = span();
        m->m_module_sections = syms();
        m->m_declarations = decls();
        m->m_type_paths = std::move(m_type_paths);
        m->m_expr_paths = std::move(m_expr_paths);
        m->m_home_names = std::move(m_home_names);
        if (!m_ok || m_pos != m_end) return nullptr; // trailing garbage is as bad as truncation
        return m;
    }

private:
    [[nodiscard]] size_t remaining() const { return static_cast<size_t>(m_end - m_pos); }
    void fail() { m_ok = false; m_pos = m_end; }

    uint8_t u8() {
        if (remaining() < 1) { fail(); return 0; }
        return *m_pos++;
    }
    uint16_t u16() {
        if (remaining() < 2) { fail(); return 0; }
        uint16_t v = static_cast<uint16_t>(m_pos[0] | (m_pos[1] << 8));
        m_pos += 2;
        return v;
    }
    uint32_t u32() {
        if (remaining() < 4) { fail(); return 0; }
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i) v |= static_cast<uint32_t>(m_pos[i]) << (8 * i);
        m_pos += 4;
        return v;
    }
    uint64_t u64() {
        if (remaining() < 8) { fail(); return 0; }
        uint64_t v = 0;
        for (int i = 0; i < 8; ++i) v |= static_cast<uint64_t>(m_pos[i]) << (8 * i);
        m_pos += 8;
        return v;
    }
    bool boolean() {
        uint8_t b = u8();
        if (b > 1) fail();
        return b == 1;
    }
    /// Element count; each element takes at least `min_bytes`, which bounds allocations by the input size.
    uint32_t count(size_t min_bytes) {
        uint32_t n = u32();
        if (!m_ok) return 0;
        if (min_bytes != 0 && n > remaining() / min_bytes) { fail(); return 0; }
        return n;
    }
    template <typename E>
    E enum8(uint8_t max_value) {
        uint8_t v = u8();
        if (v > max_value) fail();
        return static_cast<E>(m_ok ? v : 0);
    }

    bool read_string_table() {
        uint32_t n = count(4);
        m_ids.reserve(n);
        m_views.reserve(n);
        auto& interner = StringInterner::get();
        for (uint32_t i = 0; i < n && m_ok; ++i) {
            uint32_t length = u32();
            if (!m_ok || length > remaining()) { fail(); break; }
            SymbolID id = interner.intern(std::string_view(reinterpret_cast<const char*>(m_pos), length));
            m_pos += length;
            m_ids.push_back(id);
            m_views.push_back(interner.resolve(id));
        }
        return m_ok;
    }

    SymbolID sym() {
        uint32_t index = u32();
        if (!m_ok || index == 0) return INVALID_SYMBOL_ID;
        if (index > m_ids.size()) { fail(); return INVALID_SYMBOL_ID; }
        return m_ids[index - 1];
    }
    std::string_view raw() {
        uint32_t index = u32();
        if (!m_ok || index == 0 || index > m_views.size()) { fail(); return {}; }
        return m_views[index - 1];
    }
    std::vector<SymbolID> syms() {
        std::vector<SymbolID> out;
        uint32_t n = count(4);
        for (uint32_t i = 0; i < n && m_ok; ++i) out.push_back(sym());
        return out;
    }
    SourceSpan span() {
        SourceSpan s;
        s.m_start.m_line = u32(); s.m_start.m_column = u32(); s.m_start.m_offset = u32();
        s.m_end.m_line = u32(); s.m_end.m_column = u32(); s.m_end.m_offset = u32();
        return s;
    }

    struct DepthGuard {
        Reader& m_reader;
        explicit DepthGuard(Reader& r) : m_reader(r) { if (++m_reader.m_depth > MAX_DEPTH) m_reader.fail(); }
        ~DepthGuard() { --m_reader.m_depth; }
        [[nodiscard]] bool too_deep() const { return m_reader.m_depth > MAX_DEPTH; }
    };

    std::vector<GenericArg> generic_args() {
        std::vector<GenericArg> out;
        uint32_t n = count(6);
        for (uint32_t i = 0; i < n && m_ok; ++i) {
            GenericArg a;
            a.m_name = sym();
            a.m_type = type();
            a.m_value = expr();
            out.push_back(a);
        }
        return out;
    }

    ConstraintNode* constraint() {
        const uint8_t tag = u8();
        if (!m_ok || tag == 0) return nullptr;
        if (tag != 1) { fail(); return nullptr; }
        DepthGuard guard(*this);
        if (guard.too_deep()) return nullptr;
        auto* c = m_arena.create<ConstraintNode>();
        c->m_span = span();
        c->m_kind = enum8<ConstraintKind>(static_cast<uint8_t>(ConstraintKind::Not));
        c->m_name = sym();
        c->m_args = generic_args();
        c->m_type = type();
        c->m_expr = expr();
        c->m_lhs = constraint();
        c->m_rhs = constraint();
        c->m_each = boolean();
        return m_ok ? c : nullptr;
    }

    std::vector<GenericParam> generic_params() {
        std::vector<GenericParam> out;
        uint32_t n = count(6);
        for (uint32_t i = 0; i < n && m_ok; ++i) {
            GenericParam p;
            p.m_name = sym();
            p.m_constraint = type();
            p.m_default = expr();
            p.m_default_type = type();
            p.m_pack = boolean();
            out.push_back(p);
        }
        return out;
    }

    std::vector<ParameterDecl> parameters() {
        std::vector<ParameterDecl> out;
        uint32_t n = count(8);
        for (uint32_t i = 0; i < n && m_ok; ++i) {
            ParameterDecl p;
            p.m_name = sym();
            p.m_type = type();
            p.m_default_value = expr();
            p.m_span = span();
            p.m_is_pub = boolean();
            p.m_is_mod = boolean();
            p.m_is_pkg = boolean();
            p.m_is_const = boolean();
            p.m_where = constraint();
            p.m_pack = boolean();
            p.m_is_mut = boolean();
            p.m_noalias = boolean();
            p.m_noalias_count = sym();
            out.push_back(p);
        }
        return out;
    }

    TypeNode* type() {
        uint8_t tag = u8();
        if (!m_ok || tag == 0) return nullptr;
        if (tag != 1) { fail(); return nullptr; }
        DepthGuard guard(*this);
        if (guard.too_deep()) return nullptr;
        auto* t = m_arena.create<TypeNode>();
        t->m_span = span();
        t->m_kind = enum8<TypeNodeKind>(static_cast<uint8_t>(TypeNodeKind::Array));
        t->m_is_const = boolean();
        t->m_is_auto = boolean();
        t->m_path = syms();
        t->m_generic_args = generic_args();
        t->m_inner = type();
        uint32_t params = count(1);
        for (uint32_t i = 0; i < params && m_ok; ++i) t->m_param_types.push_back(type());
        t->m_expr = expr();
        t->m_keep_ref = boolean();
        t->m_home = sym();
        t->m_is_simd = boolean();
        if (t->m_kind == TypeNodeKind::Path || t->m_kind == TypeNodeKind::Array) m_type_paths.push_back(t);   // resolved again: names, an array's length
        return m_ok ? t : nullptr;
    }

    std::vector<ExprNode*> exprs() {
        std::vector<ExprNode*> out;
        uint32_t n = count(1);
        for (uint32_t i = 0; i < n && m_ok; ++i) out.push_back(expr());
        return out;
    }

    ExprNode* expr() {
        uint8_t tag = u8();
        if (!m_ok || tag == ExprNull) return nullptr;
        DepthGuard guard(*this);
        if (guard.too_deep()) return nullptr;
        ExprNode* result = nullptr;
        SourceSpan sp;
        switch (tag) {
        case ExprInt: { sp = span(); result = m_arena.create<IntegerLiteralExpr>(static_cast<int64_t>(u64())); break; }
        case ExprWideInt: {
            sp = span();
            auto* literal = m_arena.create<IntegerLiteralExpr>(static_cast<int64_t>(u64()));
            literal->m_high = u64();
            result = literal;
            break;
        }
        case ExprChar: {
            sp = span();
            auto* literal = m_arena.create<IntegerLiteralExpr>(static_cast<int64_t>(u64()));
            literal->m_is_char = true;
            result = literal;
            break;
        }
        case ExprFloat: { sp = span(); result = m_arena.create<FloatLiteralExpr>(std::bit_cast<double>(u64())); break; }
        case ExprString: { sp = span(); result = m_arena.create<StringLiteralExpr>(raw()); break; }
        case ExprBool: { sp = span(); result = m_arena.create<BooleanLiteralExpr>(boolean()); break; }
        case ExprNullLiteral: { sp = span(); result = m_arena.create<NullLiteralExpr>(); break; }
        case ExprIdent: {
            sp = span();
            auto* id = m_arena.create<IdentifierExpr>(sym());
            id->m_home = sym();
            if (id->m_home != INVALID_SYMBOL_ID) m_home_names.push_back(id);
            result = id;
            break;
        }
        case ExprPath: {
            sp = span();
            auto* n = m_arena.create<PathExpr>();
            n->m_segments = syms();
            n->m_generic_args = generic_args();
            n->m_generic_at = u32();
            n->m_decl_module = sym();
            n->m_home = sym();
            if (n->m_segments.size() >= 2) m_expr_paths.push_back(n);
            result = n;
            break;
        }
        case ExprUnary: {
            sp = span();
            auto op = static_cast<TokenKind>(u16());
            auto* unary = m_arena.create<UnaryExpr>(op, expr());
            unary->m_postfix = boolean();
            result = unary;
            break;
        }
        case ExprBinary: {
            sp = span();
            auto op = static_cast<TokenKind>(u16());
            ExprNode* lhs = expr();
            ExprNode* rhs = expr();
            result = m_arena.create<BinaryExpr>(op, lhs, rhs);
            break;
        }
        case ExprCast: {
            sp = span();
            ExprNode* operand = expr();
            TypeNode* target = type();
            auto kind = enum8<CastKind>(static_cast<uint8_t>(CastKind::Must));
            result = m_arena.create<CastExpr>(operand, target, kind);
            break;
        }
        case ExprMember: {
            sp = span();
            ExprNode* object = expr();
            auto* member = m_arena.create<MemberExpr>(object, sym());
            member->m_generic_args = generic_args();
            result = member;
            break;
        }
        case ExprSpread: {
            sp = span();
            result = m_arena.create<SpreadExpr>(expr());
            break;
        }
        case ExprIndex: {
            sp = span();
            ExprNode* base = expr();
            ExprNode* index = expr();
            result = m_arena.create<IndexExpr>(base, index);
            break;
        }
        case ExprCall: {
            sp = span();
            auto* n = m_arena.create<CallExpr>();
            n->m_callee = expr();
            uint32_t args = count(9);
            for (uint32_t i = 0; i < args && m_ok; ++i) {
                CallArg a;
                a.m_label = sym();
                a.m_expr = expr();
                a.m_span = span();
                n->m_args.push_back(a);
            }
            n->m_range_literal = boolean();
            result = n;
            break;
        }
        case ExprLambda: {
            sp = span();
            auto* n = m_arena.create<LambdaExpr>();
            n->m_function = fast_cast<FunctionDeclNode*>(decl());
            if (n->m_function == nullptr) { fail(); break; }
            uint32_t captures = count(13);
            for (uint32_t i = 0; i < captures && m_ok; ++i) {
                CaptureName c;
                c.m_name = sym();
                c.m_span = span();
                n->m_captures.push_back(c);
            }
            n->m_has_capture_list = boolean();
            n->m_is_trailing = boolean();
            n->m_is_returned = boolean();
            n->m_declared_type = type();
            result = n;
            break;
        }
        case ExprMatch: {
            sp = span();
            auto* n = m_arena.create<MatchExpr>();
            n->m_subject = expr();
            match_arms(n->m_arms);
            result = n;
            break;
        }
        case ExprIntrinsic: {
            sp = span();
            auto* n = m_arena.create<IntrinsicCallExpr>();
            n->m_name = sym();
            n->m_type = type();
            n->m_args = exprs();
            result = n;
            break;
        }
        case ExprStruct: {
            sp = span();
            auto* n = m_arena.create<StructLiteralExpr>();
            n->m_type = type();
            uint32_t fields = count(9);
            for (uint32_t i = 0; i < fields && m_ok; ++i) {
                FieldInit f;
                f.m_name = sym();
                f.m_value = expr();
                f.m_span = span();
                n->m_fields.push_back(f);
            }
            n->m_list = expr();
            if (const auto* call = fast_cast<const CallExpr*>(n->m_list); call != nullptr && call->m_args.size() == 1) {
                if (const auto* items = fast_cast<const IntrinsicCallExpr*>(call->m_args.front().m_expr)) n->m_values = items->m_args;
            }
            result = n;
            break;
        }
        default:
            fail();
        }
        if (!m_ok || result == nullptr) return nullptr;
        result->m_span = sp;
        return result;
    }

    std::vector<StmtNode*> stmts() {
        std::vector<StmtNode*> out;
        uint32_t n = count(1);
        for (uint32_t i = 0; i < n && m_ok; ++i) out.push_back(stmt());
        return out;
    }

    void pattern(MatchArm& arm, int depth) {
        if (depth > 64) { fail(); return; }
        arm.m_path = syms();
        arm.m_wildcard = boolean();
        arm.m_has_bindings = boolean();
        arm.m_binding = sym();
        arm.m_guard = expr();
        uint32_t alternatives = count(3);
        for (uint32_t j = 0; j < alternatives && m_ok; ++j) {
            MatchAlternative alternative;
            alternative.m_low = expr();
            alternative.m_high = expr();
            alternative.m_inclusive = boolean();
            arm.m_alternatives.push_back(alternative);
        }
        uint32_t bindings = count(8);
        for (uint32_t j = 0; j < bindings && m_ok; ++j) {
            MatchBinding binding;
            binding.m_name = sym();
            binding.m_ignored = boolean();
            binding.m_span = span();
            if (boolean()) {
                binding.m_nested = m_arena.create<MatchArm>();
                binding.m_nested->m_span = span();
                pattern(*binding.m_nested, depth + 1);
            }
            arm.m_bindings.push_back(binding);
        }
        uint32_t others = count(8);
        for (uint32_t j = 0; j < others && m_ok; ++j) {
            auto* other = m_arena.create<MatchArm>();
            other->m_span = span();
            pattern(*other, depth + 1);
            arm.m_others.push_back(other);
        }
    }

    void match_arms(std::vector<MatchArm>& out) {
        uint32_t arms = count(8);
        for (uint32_t i = 0; i < arms && m_ok; ++i) {
            MatchArm arm;
            pattern(arm, 0);
            arm.m_body = block();
            arm.m_value = expr();
            arm.m_span = span();
            out.push_back(std::move(arm));
        }
    }

    BlockStmt* block() {
        StmtNode* s = stmt();
        if (s == nullptr) return nullptr;
        auto* b = fast_cast<BlockStmt*>(s);
        if (b == nullptr) fail();
        return b;
    }

    StmtNode* stmt() {
        uint8_t tag = u8();
        if (!m_ok || tag == 0) return nullptr;
        DepthGuard guard(*this);
        if (guard.too_deep()) return nullptr;
        StmtNode* result = nullptr;
        SourceSpan sp = span();
        switch (tag) {
        case StmtReturn: result = m_arena.create<ReturnStmt>(expr()); break;
        case StmtExpr: result = m_arena.create<ExprStmt>(expr()); break;
        case StmtDecl: result = m_arena.create<DeclStmt>(decl()); break;
        case StmtPackFor: {
            auto* n = m_arena.create<PackForStmt>();
            n->m_var = sym();
            n->m_pack = sym();
            n->m_pack_span = span();
            n->m_statements = stmts();
            result = n;
            break;
        }
        case StmtBlock: {
            auto* n = m_arena.create<BlockStmt>();
            n->m_statements = stmts();
            result = n;
            break;
        }
        case StmtIf: {
            auto* n = m_arena.create<IfStmt>();
            n->m_condition = expr();
            n->m_then = block();
            n->m_else = stmt();
            result = n;
            break;
        }
        case StmtWhile: {
            auto* n = m_arena.create<WhileStmt>();
            n->m_condition = expr();
            n->m_body = block();
            result = n;
            break;
        }
        case StmtFor: {
            auto* n = m_arena.create<ForStmt>();
            n->m_init = stmt();
            n->m_condition = expr();
            n->m_step = expr();
            n->m_body = block();
            n->m_each = enum8<ForEachForm>(static_cast<uint8_t>(ForEachForm::Range));
            n->m_seq_init = stmt();
            n->m_seq_next = stmt();
            n->m_seq_stop = stmt();
            n->m_seq_element = expr();
            result = n;
            break;
        }
        case StmtMatch: {
            auto* n = m_arena.create<MatchStmt>();
            n->m_subject = expr();
            match_arms(n->m_arms);
            result = n;
            break;
        }
        case StmtBreak: result = m_arena.create<BreakStmt>(); break;
        case StmtContinue: result = m_arena.create<ContinueStmt>(); break;
        case StmtConditional: {
            auto* n = m_arena.create<ConditionalStmt>();
            uint32_t branches = count(5);
            for (uint32_t i = 0; i < branches && m_ok; ++i) {
                ConditionalBranch b;
                b.m_condition = expr();
                b.m_constraint = constraint();
                b.m_body = stmts();
                n->m_branches.push_back(std::move(b));
            }
            result = n;
            break;
        }
        default:
            fail();
        }
        if (!m_ok || result == nullptr) return nullptr;
        result->m_span = sp;
        return result;
    }

    std::vector<DeclNode*> decls() {
        std::vector<DeclNode*> out;
        uint32_t n = count(1);
        for (uint32_t i = 0; i < n && m_ok; ++i) out.push_back(decl());
        return out;
    }

    std::vector<VarDeclNode*> variables() {
        std::vector<VarDeclNode*> out;
        uint32_t n = count(1);
        for (uint32_t i = 0; i < n && m_ok; ++i) {
            auto* var = fast_cast<VarDeclNode*>(decl());
            if (var == nullptr) { fail(); break; }
            out.push_back(var);
        }
        return out;
    }

    std::vector<FunctionDeclNode*> methods() {
        std::vector<FunctionDeclNode*> out;
        uint32_t n = count(1);
        for (uint32_t i = 0; i < n && m_ok; ++i) {
            DeclNode* d = decl();
            auto* f = fast_cast<FunctionDeclNode*>(d);
            if (f == nullptr) { fail(); break; }
            out.push_back(f);
        }
        return out;
    }

    DeclNode* decl() {
        uint8_t tag = u8();
        if (!m_ok || tag == 0) return nullptr;
        DepthGuard guard(*this);
        if (guard.too_deep()) return nullptr;

        DeclNode* d = nullptr;
        switch (tag) {
        case DeclCondBlock: d = m_arena.create<ConditionalDeclBlock>(); break;
        case DeclImport: d = m_arena.create<ImportDeclNode>(); break;
        case DeclVar: d = m_arena.create<VarDeclNode>(); break;
        case DeclFunction: d = m_arena.create<FunctionDeclNode>(); break;
        case DeclInterface: d = m_arena.create<InterfaceDeclNode>(); break;
        case DeclRuleset: d = m_arena.create<RulesetDeclNode>(); break;
        case DeclClass: d = m_arena.create<ClassDeclNode>(); break;
        case DeclBlueprint: d = m_arena.create<BlueprintDeclNode>(); break;
        case DeclEnum: d = m_arena.create<EnumDeclNode>(); break;
        case DeclNamespace: d = m_arena.create<NamespaceDeclNode>(); break;
        case DeclUse: d = m_arena.create<UseDeclNode>(); break;
        case DeclTypeAlias: d = m_arena.create<TypeAliasDeclNode>(); break;
        default: fail(); return nullptr;
        }

        d->m_span = span();
        uint32_t attrs = count(12);
        for (uint32_t i = 0; i < attrs && m_ok; ++i) {
            AttributeNode a;
            a.m_name = sym();
            a.m_span = span();
            uint32_t args = count(8);
            for (uint32_t j = 0; j < args && m_ok; ++j) {
                SymbolID key = sym();
                a.m_args.emplace_back(key, raw());
            }
            d->m_attributes.push_back(std::move(a));
        }
        d->m_is_active = boolean();
        d->m_module = sym();
        d->m_is_pub = boolean();
        d->m_is_mod = boolean();
        d->m_is_pkg = boolean();
        d->m_namespace = sym();

        switch (tag) {
        case DeclCondBlock: {
            auto* n = static_cast<ConditionalDeclBlock*>(d);
            uint32_t branches = count(5);
            for (uint32_t i = 0; i < branches && m_ok; ++i) {
                ConditionalDeclBranch b;
                b.m_condition = expr();
                b.m_declarations = decls();
                n->m_branches.push_back(std::move(b));
            }
            break;
        }
        case DeclImport: {
            auto* n = static_cast<ImportDeclNode*>(d);
            n->m_module_path = sym();
            n->m_root = static_cast<ImportRoot>(u8());
            n->m_up = count(0);
            n->m_pack = sym();
            n->m_drive = sym();
            for (uint32_t i = 0, segments = count(4); i < segments && m_ok; ++i) n->m_segments.push_back(sym());
            n->m_selective = boolean();
            for (uint32_t i = 0, names = count(4); i < names && m_ok; ++i) n->m_names.push_back(sym());
            for (uint32_t i = 0, aliases = count(4); i < aliases && m_ok; ++i) n->m_aliases.push_back(sym());
            n->m_star = boolean();
            n->m_prefix = sym();
            uint32_t args = count(9);
            for (uint32_t i = 0; i < args && m_ok; ++i) {
                ImportArg a;
                a.m_name = sym();
                a.m_value = expr();
                a.m_span = span();
                n->m_template_args.push_back(a);
            }
            break;
        }
        case DeclVar: {
            auto* n = static_cast<VarDeclNode*>(d);
            n->m_name = sym();
            n->m_type = type();
            n->m_initializer = expr();
            n->m_kind = enum8<BindingKind>(static_cast<uint8_t>(BindingKind::Constx));
            n->m_read_only_view = boolean();
            n->m_str_param = boolean();
            // stored as arity + 1 (0: not a tuple binding); a corrupt count is clamped, never overflowed
            const uint32_t take_arity = u32();
            n->m_take_arity = take_arity == 0 ? -1 : static_cast<int>(std::min<uint32_t>(take_arity - 1, INT32_MAX));
            n->m_take_fields = syms();
            n->m_take_rest = boolean();
            break;
        }
        case DeclFunction: {
            auto* n = static_cast<FunctionDeclNode*>(d);
            n->m_name = sym();
            n->m_owner = sym();
            n->m_owner_args = generic_args();
            n->m_type_params = generic_params();
            {
                const uint8_t flags = u8();
                if (flags > 63) fail();
                n->m_is_async = (flags & 1u) != 0;
                n->m_c_variadic = (flags & 32u) != 0;
                n->m_is_virtual = (flags & 2u) != 0;
                n->m_is_override = (flags & 4u) != 0;
                n->m_is_shadow = (flags & 8u) != 0;
                n->m_is_final = (flags & 16u) != 0;
            }
            n->m_has_body = boolean();
            n->m_is_constx = boolean();
            n->m_is_forward = boolean();
            n->m_is_ctor = boolean();
            n->m_is_dtor = boolean();
            n->m_ctor_self = sym();
            n->m_receiver.m_kind = enum8<ReceiverKind>(static_cast<uint8_t>(ReceiverKind::Deduced));
            n->m_receiver.m_self_name = sym();
            n->m_receiver.m_noalias = boolean();
            n->m_params = parameters();
            n->m_return_type = type();
            n->m_where = constraint();
            n->m_body = stmts();
            break;
        }
        case DeclNamespace: {
            auto* n = static_cast<NamespaceDeclNode*>(d);
            n->m_name = sym();
            n->m_declarations = decls();
            break;
        }
        case DeclUse: {
            auto* n = static_cast<UseDeclNode*>(d);
            for (uint32_t i = 0, parts = count(4); i < parts && m_ok; ++i) n->m_path.push_back(sym());
            n->m_star = boolean();
            n->m_alias = sym();
            break;
        }
        case DeclTypeAlias: {
            auto* n = static_cast<TypeAliasDeclNode*>(d);
            n->m_name = sym();
            n->m_type_params = generic_params();
            n->m_type = type();
            break;
        }
        case DeclInterface: {
            auto* n = static_cast<InterfaceDeclNode*>(d);
            n->m_name = sym();
            n->m_type_params = generic_params();
            n->m_methods = methods();
            break;
        }
        case DeclRuleset: {
            auto* n = static_cast<RulesetDeclNode*>(d);
            n->m_name = sym();
            n->m_type_params = generic_params();
            n->m_alias = constraint();
            for (uint32_t i = 0, blocks = count(4); i < blocks && m_ok; ++i) {
                RequiresBlock block;
                block.m_params = parameters();
                for (uint32_t k = 0, requirements = count(4); k < requirements && m_ok; ++k) {
                    ExprRequirement r;
                    r.m_expr = expr();
                    r.m_result = type();
                    r.m_span = span();
                    block.m_requirements.push_back(r);
                }
                block.m_span = span();
                n->m_blocks.push_back(std::move(block));
            }
            for (uint32_t i = 0, constraints = count(4); i < constraints && m_ok; ++i) n->m_constraints.push_back(constraint());
            for (uint32_t i = 0, fields = count(4); i < fields && m_ok; ++i) {
                FieldRequirement f;
                f.m_owner = type();
                f.m_field = sym();
                f.m_type = type();
                f.m_span = span();
                n->m_fields.push_back(f);
            }
            n->m_methods = methods();
            break;
        }
        case DeclClass: {
            auto* n = static_cast<ClassDeclNode*>(d);
            n->m_name = sym();
            n->m_is_struct = boolean();
            n->m_type_params = generic_params();
            n->m_base = type();
            for (uint32_t i = 0, listed = count(1); i < listed && m_ok; ++i) n->m_interfaces.push_back(type());
            n->m_fields = parameters();
            n->m_methods = methods();
            n->m_statics = variables();
            n->m_fields_ctor = boolean();
            n->m_fields_pub = boolean();
            n->m_fields_mod = boolean();
            n->m_fields_pkg = boolean();
            break;
        }
        case DeclBlueprint: {
            auto* n = static_cast<BlueprintDeclNode*>(d);
            n->m_name = sym();
            n->m_type_params = generic_params();
            n->m_declarations = decls();
            break;
        }
        case DeclEnum: {
            auto* n = static_cast<EnumDeclNode*>(d);
            n->m_name = sym();
            n->m_type_params = generic_params();
            n->m_underlying = type();
            uint32_t variants = count(13);
            for (uint32_t i = 0; i < variants && m_ok; ++i) {
                EnumVariant v;
                v.m_name = sym();
                uint32_t payload = count(1);
                for (uint32_t j = 0; j < payload && m_ok; ++j) v.m_payload.push_back(type());
                v.m_value = expr();
                v.m_span = span();
                n->m_variants.push_back(std::move(v));
            }
            break;
        }
        default:
            fail();
        }
        return m_ok ? d : nullptr;
    }
};

} // namespace

std::optional<std::vector<uint8_t>> encode_module(const ModuleAST& module) {
    Writer writer;
    writer.write_module(module);
    if (!writer.ok()) return std::nullopt;
    return writer.finish();
}

ModuleAST* decode_module(std::span<const uint8_t> payload, Arena& arena) {
    Reader reader(payload, arena);
    return reader.run();
}

} // namespace fool
