//
// HIR type table and text dump.
//

/**
 * @file HIR.cpp
 * @brief TypeTable, Module helpers and the `--dump-hir` printer.
 *
 * Text form (one function after another):
 *
 *     fn Counter::bump(self: &Counter, by: i32) -> i32 {
 *       let next#2: i32 = (+ (field (deref self#0) .count) by#1);
 *       (= (field (deref self#0) .count) next#2);
 *       return next#2;
 *     }
 *
 * Locals print as `name#index`, literals carry their type (`1:i32`), conversions and casts the target type
 * (`(convert:i64 x#0)`), calls the callee's display name (`(call geometry::dot a#0 b#1)`).
 */

module;

#include <algorithm>
#include <format>
#include <ranges>
#include <string>
#include <utility>
#include <vector>

module fool.hir;

namespace fool::hir {

namespace {

std::string name_of(SymbolID id) { return std::string(StringInterner::get().resolve(id)); }

const char* cast_name(CastKind kind) {
    switch (kind) {
        case CastKind::Unchecked: return "unchecked";
        case CastKind::Static: return "static";
        case CastKind::Dynamic: return "dynamic";
        case CastKind::Reinterpret: return "reinterpret";
        case CastKind::Bit: return "bit";
        case CastKind::Try: return "try";
        case CastKind::Must: return "must";
    }
    return "unchecked";
}

std::string op_text(TokenKind op, bool unary) {
    switch (op) {
        case TokenKind::Plus: return "+";
        case TokenKind::Minus: return unary ? "neg" : "-";
        case TokenKind::Star: return "*";
        case TokenKind::Slash: return "/";
        case TokenKind::Percent: return "%";
        case TokenKind::Ampersand: return "&";
        case TokenKind::Pipe: return "|";
        case TokenKind::Caret: return "^";
        case TokenKind::LessLess: return "<<";
        case TokenKind::GreaterGreater: return ">>";
        case TokenKind::EqualEqual: return "==";
        case TokenKind::ExclaimEqual: return "!=";
        case TokenKind::Less: return "<";
        case TokenKind::LessEqual: return "<=";
        case TokenKind::Greater: return ">";
        case TokenKind::GreaterEqual: return ">=";
        case TokenKind::AmpAmp: return "&&";
        case TokenKind::PipePipe: return "||";
        case TokenKind::Bang: return "not";
        case TokenKind::Tilde: return "~";
        default: return "?";
    }
}

class Printer {
    // 1. Member variables
    const Module& m_module;
    const Function* m_fn{nullptr};
    std::string m_out;

public:
    // 2. Constructors
    explicit Printer(const Module& module) : m_module(module) {}

    // 3. Member functions
    std::string run() {
        for (const EnumInfo& info : m_module.m_enums) {
            m_out += "enum " + name_of(info.m_name);
            if (info.m_underlying != NO_TYPE) m_out += ": " + m_module.m_types.text(info.m_underlying);
            m_out += " {";
            for (size_t i = 0; i < info.m_variants.size(); ++i) {
                m_out += (i != 0 ? ", " : " ") + name_of(info.m_variants[i].m_name);
                const std::vector<TypeId>& payload = info.m_variants[i].m_payload;
                if (!payload.empty()) {
                    m_out += "(";
                    m_out += join(payload, ", ", [this](TypeId id) { return m_module.m_types.text(id); });
                    m_out += ")";
                }
                if (info.m_valued) m_out += " = " + std::to_string(info.m_variants[i].m_value);
            }
            m_out += " }\n";
        }
        if (!m_module.m_enums.empty()) m_out += "\n";
        bool first_function = true;
        for (const Function& fn : m_module.m_functions) {
            if (!first_function) m_out += "\n";
            first_function = false;
            print_function(fn);
        }
        const size_t templates = m_module.template_count();
        m_out += "// " + std::to_string(m_module.lowered_count()) + " of " + std::to_string(m_module.m_functions.size() - templates) +
                 " function(s) lowered";
        if (templates != 0) m_out += ", " + std::to_string(templates) + " generic template(s) instantiated on use";
        m_out += "\n";
        return std::move(m_out);
    }

private:
    std::string local_text(LocalId id) const {
        const Local& local = m_fn->m_locals[id];
        return name_of(local.m_name) + "#" + std::to_string(id);
    }

    /// `_`, `Shape::Empty` or `Shape::Circle(r#1, _)`.
    std::string pattern_text(const MatchCase& arm, const Type& subject, const EnumInfo* info) const {
        if (arm.m_wildcard) return "_";
        std::string text = name_of(subject.m_name) + "::" + name_of(info->m_variants[arm.m_variant].m_name);
        if (!arm.m_bindings.empty()) {
            text += "(";
            text += join(arm.m_bindings, ", ", [this](LocalId id) { return id == NO_LOCAL ? std::string("_") : local_text(id); });
            text += ")";
        }
        for (const size_t other : arm.m_also) text += " | " + name_of(subject.m_name) + "::" + name_of(info->m_variants[other].m_name);
        return text;
    }

    std::string expr_text(const Expr& e) const {
        const auto operand = [&](size_t i) { return expr_text(*e.m_operands[i]); };
        const auto type = [&](TypeId id) { return m_module.m_types.text(id); };
        switch (e.m_kind) {
            case ExprKind::IntLit: return std::to_string(e.m_int) + ":" + type(e.m_type);
            case ExprKind::FloatLit: {
                std::string text = std::format("{:g}", e.m_float);
                if (text.find_first_of(".eEn") == std::string::npos) text += ".0";
                return text + ":" + type(e.m_type);
            }
            case ExprKind::BoolLit: return e.m_int != 0 ? "true" : "false";
            case ExprKind::StrLit: return e.m_text;
            case ExprKind::NullLit: return "null:" + type(e.m_type);
            case ExprKind::Local: return local_text(e.m_local);
            case ExprKind::Global: return "::" + name_of(e.m_name);
            case ExprKind::Unary: return "(" + op_text(e.m_op, true) + " " + operand(0) + ")";
            case ExprKind::Binary: return "(" + op_text(e.m_op, false) + " " + operand(0) + " " + operand(1) + ")";
            case ExprKind::Assign: return "(= " + operand(0) + " " + operand(1) + ")";
            case ExprKind::Convert: return "(convert:" + type(e.m_type) + " " + operand(0) + ")";
            case ExprKind::Cast: return "(cast." + std::string(cast_name(e.m_cast)) + ":" + type(e.m_type) + " " + operand(0) + ")";
            case ExprKind::Field: return "(field " + operand(0) + " ." + name_of(e.m_name) + ")";
            case ExprKind::Index: return "(index " + operand(0) + " " + operand(1) + ")";
            case ExprKind::AddrOf: return "(addr " + operand(0) + ")";
            case ExprKind::Deref: return "(deref " + operand(0) + ")";
            case ExprKind::Unwrap: return std::string(e.m_index == 1 ? "(unwrap! " : "(unwrap ") + operand(0) + ")";
            case ExprKind::Select: return "(select " + operand(0) + " " + operand(1) + " " + operand(2) + ")";
            case ExprKind::Wrap: return "(wrap:" + type(e.m_type) + " " + operand(0) + ")";
            case ExprKind::Call: {
                std::string text = "(call " + e.m_text;
                for (size_t i = 0; i < e.m_operands.size(); ++i) text += " " + operand(i);
                return text + ")";
            }
            case ExprKind::FuncRef: return "(fn " + e.m_text + ")";
            case ExprKind::SizeOf: return std::string(e.m_index == 0 ? "(size_of " : "(align_of ") + m_module.m_types.text(e.m_subject) + ")";
            case ExprKind::SimdOp: {
                std::string text = "(simd." + e.m_text;
                for (size_t i = 0; i < e.m_operands.size(); ++i) text += " " + operand(i);
                return text + ")";
            }
            case ExprKind::Await: return "(await " + operand(0) + ")";
            case ExprKind::Lambda: {
                std::string text = "(lambda " + e.m_text;
                for (size_t i = 0; i < e.m_operands.size(); ++i) text += " " + operand(i);
                return text + ")";
            }
            case ExprKind::CallValue: {
                std::string text = "(callv";
                for (size_t i = 0; i < e.m_operands.size(); ++i) text += " " + operand(i);
                return text + ")";
            }
            case ExprKind::EnumLit: {
                std::string text = "(variant " + e.m_text;
                for (size_t i = 0; i < e.m_operands.size(); ++i) text += " " + operand(i);
                return text + ")";
            }
            case ExprKind::Match: {
                const Type& subject = m_module.m_types.get(e.m_operands[0]->m_type);
                const EnumInfo* info = m_module.find_enum(subject);
                std::string text = "(match " + operand(0);
                for (const MatchCase& arm : e.m_arms) {
                    text += " [" + pattern_text(arm, subject, info) + " => " + expr_text(*arm.m_value) + "]";
                }
                return text + ")";
            }
            case ExprKind::ListItems: {
                std::string text = "(list";
                for (size_t i = 0; i < e.m_operands.size(); ++i) text += " " + operand(i);
                return text + ")";
            }
            case ExprKind::StructLit: {
                std::string text = "(new " + type(e.m_type);
                for (size_t i = 0; i < e.m_operands.size(); ++i) text += " " + operand(i);
                return text + ")";
            }
        }
        return "?";
    }

    void indent(int depth) { m_out.append(static_cast<size_t>(depth) * 2, ' '); }

    void print_block(const std::vector<Stmt>& body, int depth) {
        for (const Stmt& stmt : body) print_stmt(stmt, depth);
    }

    void print_stmt(const Stmt& s, int depth) {
        indent(depth);
        switch (s.m_kind) {
            case StmtKind::Let: {
                const Local& local = m_fn->m_locals[s.m_local];
                m_out += std::string(local.m_mutable ? "let " : "const ") + local_text(s.m_local) + ": " +
                         m_module.m_types.text(local.m_type);
                if (s.m_expr) m_out += " = " + expr_text(*s.m_expr);
                m_out += ";\n";
                break;
            }
            case StmtKind::Expr: m_out += expr_text(*s.m_expr) + ";\n"; break;
            case StmtKind::Return:
                m_out += s.m_expr ? "return " + expr_text(*s.m_expr) + ";\n" : std::string("return;\n");
                break;
            case StmtKind::If:
                m_out += "if " + expr_text(*s.m_expr) + " {\n";
                print_block(s.m_body, depth + 1);
                indent(depth);
                if (s.m_else.empty()) {
                    m_out += "}\n";
                } else {
                    m_out += "} else {\n";
                    print_block(s.m_else, depth + 1);
                    indent(depth);
                    m_out += "}\n";
                }
                break;
            case StmtKind::While:
                m_out += "while " + expr_text(*s.m_expr) + " {\n";
                print_block(s.m_body, depth + 1);
                indent(depth);
                m_out += "}\n";
                break;
            case StmtKind::For:
                m_out += "for";
                if (s.m_expr) m_out += " " + expr_text(*s.m_expr);
                if (s.m_step) m_out += " step " + expr_text(*s.m_step);
                m_out += " {\n";
                print_block(s.m_body, depth + 1);
                indent(depth);
                m_out += "}\n";
                break;
            case StmtKind::Match: {
                const Type& subject = m_module.m_types.get(s.m_expr->m_type);
                const EnumInfo* info = m_module.find_enum(subject);
                m_out += std::string(s.m_inspect ? "inspect " : "match ") + expr_text(*s.m_expr) + " {\n";
                for (const MatchCase& arm : s.m_arms) {
                    indent(depth + 1);
                    m_out += pattern_text(arm, subject, info);
                    m_out += " => {\n";
                    print_block(arm.m_body, depth + 2);
                    indent(depth + 1);
                    m_out += "}\n";
                }
                indent(depth);
                m_out += "}\n";
                break;
            }
            case StmtKind::Break: m_out += "break;\n"; break;
            case StmtKind::Continue: m_out += "continue;\n"; break;
            case StmtKind::Block:
                m_out += "{\n";
                print_block(s.m_body, depth + 1);
                indent(depth);
                m_out += "}\n";
                break;
        }
    }

    void print_function(const Function& fn) {
        m_fn = &fn;
        if (fn.m_is_template) {
            m_out += "fn " + fn.m_name + ": generic template\n";
            return;
        }
        if (!fn.m_lowered) {
            m_out += "fn " + fn.m_name + ": not lowerable yet: " + fn.m_reason + " (line " +
                     std::to_string(fn.m_reason_span.m_start.m_line) + ")\n";
            return;
        }
        m_out += "fn " + fn.m_name + "(";
        for (size_t i = 0; i < fn.m_param_count; ++i) {
            if (i != 0) m_out += ", ";
            m_out += name_of(fn.m_locals[i].m_name) + ": " + m_module.m_types.text(fn.m_locals[i].m_type);
        }
        m_out += ")";
        if (m_module.m_types.get(fn.m_return).m_kind != TypeKind::Void) m_out += " -> " + m_module.m_types.text(fn.m_return);
        if (fn.m_is_lambda) {
            m_out += " captures [";
            bool first = true;
            for (size_t i = fn.m_param_count; i < fn.m_locals.size(); ++i) {
                if (fn.m_locals[i].m_capture < 0) continue;
                m_out += (first ? "" : ", ") + local_text(static_cast<LocalId>(i));
                first = false;
            }
            m_out += "]";
        }
        m_out += " {\n";
        print_block(fn.m_body, 1);
        m_out += "}\n";
    }
};

} // namespace

TypeId TypeTable::intern(Type type) {
    const size_t hash = type.hash();
    for (auto [it, end] = m_index.equal_range(hash); it != end; ++it) {
        if (m_types[it->second] == type) return it->second;
    }
    const auto id = static_cast<TypeId>(m_types.size());
    m_types.push_back(std::move(type));
    m_index.emplace(hash, id);
    return id;
}

std::string TypeTable::text(TypeId id) const {
    if (id == NO_TYPE) return "<none>";
    const Type& type = get(id);
    switch (type.m_kind) {
        case TypeKind::Void: return "void";
        case TypeKind::Never: return "!";
        case TypeKind::Bool: return "bool";
        case TypeKind::Int:
        case TypeKind::Float:
        case TypeKind::Named: return name_of(type.m_name);
        case TypeKind::Pointer: return std::string(type.m_const ? "*const " : "*") + text(type.m_inner);
        case TypeKind::Reference: return std::string(type.m_const ? "&const " : "&") + text(type.m_inner);
        case TypeKind::Optional: return get(type.m_inner).m_kind == TypeKind::Function ? "(" + text(type.m_inner) + ")?" : text(type.m_inner) + "?";
        case TypeKind::Function: {
            std::string result = type.m_const ? "@extern(\"C\") fn(" : "fn(";
            result += join(type.m_params, ", ", [this](TypeId param) { return text(param); });
            result += ")";
            if (type.m_inner != NO_TYPE && get(type.m_inner).m_kind != TypeKind::Void) result += " -> " + text(type.m_inner);
            return result;
        }
        case TypeKind::Tuple:
            return std::string(type.m_const ? "@c(" : "(") + join(type.m_params, ", ", [this](TypeId element) { return text(element); }) +
                   (type.m_params.size() == 1 ? ",)" : ")");
        case TypeKind::Array:
            if (type.m_simd) {
                if (get(type.m_inner).m_kind == TypeKind::Bool) return "Mask<" + std::to_string(type.m_length) + ">";
                return "Simd<" + text(type.m_inner) + ", " + std::to_string(type.m_length) + ">";
            }
            return "[" + text(type.m_inner) + "; " + std::to_string(type.m_length) + "]";
        case TypeKind::Frame: {
            // with its module: generic instances are named by this text, and two modules may each have an async fn `run`
            const std::string module = type.m_module != INVALID_SYMBOL_ID ? name_of(type.m_module) + "::" : std::string();
            return "future<" + module + name_of(type.m_name) + ">";
        }
    }
    return "?";
}

size_t Module::lowered_count() const {
    size_t count = 0;
    for (const Function& fn : m_functions) count += fn.m_lowered ? 1 : 0;
    return count;
}

size_t Module::template_count() const {
    size_t count = 0;
    for (const Function& fn : m_functions) count += fn.m_is_template ? 1 : 0;
    return count;
}

const ClassInstance* Module::find_instance(SymbolID name) const {
    for (const ClassInstance& instance : m_instances) {
        if (instance.m_name == name) return &instance;
    }
    return nullptr;
}

const EnumInfo* Module::find_enum(SymbolID name, SymbolID module) const {
    for (const EnumInfo& info : m_enums) {
        if (info.m_name == name && same_module(info.m_decl, module)) return &info;
    }
    return nullptr;
}

const ClassInfo* Module::find_class(SymbolID name, SymbolID module) const {
    for (const ClassInfo& info : m_classes) {
        if (info.m_name == name && same_module(info.m_decl, module)) return &info;
    }
    return nullptr;
}

const GlobalInfo* Module::find_global(SymbolID name) const {
    const auto it = std::ranges::find(m_globals, name, &GlobalInfo::m_name);
    return it == m_globals.end() ? nullptr : &*it;
}

std::string dump(const Module& module) { return Printer(module).run(); }

} // namespace fool::hir
