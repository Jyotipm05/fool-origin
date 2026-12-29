//
// Constructors: every field is initialized before the object is used.
//

/**
 * @file CtorChecker.cpp
 * @brief Pass 2 (part 6): the body of a `ctor` builds `self` field by field, and the compiler proves it is complete.
 *
 *     ctor with_capacity(this &out self, capacity: usize) {
 *         self.data = allocate(capacity);     // initializes `data`
 *         self.length = 0;
 *         self.capacity = capacity;           // the last field: from here on `self` is a whole object
 *     }
 *
 * The rules are those of Rust's struct literal, applied to a body that fills the fields one at a time:
 *   - every field is assigned exactly once before the constructor ends (and before every `return;`);
 *   - a field cannot be read before it is assigned, and `self` as a whole (a method call on it, `&self`, passing it on) cannot be used
 *     before all of its fields are assigned, so no code ever sees half an object;
 *   - assignments inside a loop do not count after it (it may run zero times); `if` / `match` count when every branch does it.
 * `self = Other::make();` builds the whole object at once, and is only allowed while no field is assigned yet.
 */

module;

#include <cstddef>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

module fool.sema;

namespace fool {
namespace {

std::string name_of(const SymbolID id) { return std::string(StringInterner::get().resolve(id)); }

/// What is known at one point of the body: which fields are assigned, or that the point is unreachable (after `return`, `break`, `continue`).
struct InitState {
    std::vector<bool> m_init;
    bool m_dead{false};
};

InitState join(InitState a, const InitState& b) {
    if (a.m_dead) return b;
    if (b.m_dead) return a;
    for (size_t i = 0; i < a.m_init.size(); ++i) a.m_init[i] = a.m_init[i] && b.m_init[i];
    return a;
}

class CtorInit {
public:
    CtorInit(DiagnosticEngine& diag, const FunctionDeclNode* fn, const ClassDeclNode* owner, const std::unordered_set<const StmtNode*>& endless_loops)
        : m_diag(diag), m_fn(fn), m_owner(owner), m_self(fn->m_ctor_self), m_endless_loops(endless_loops) {}

    void run() {
        InitState state;
        state.m_init.assign(m_owner->m_fields.size(), false);
        // a field that that `requires` a condition is set (if at all) inside `@if <condition>`, per instance
        for (size_t i = 0; i < m_owner->m_fields.size(); ++i) state.m_init[i] = m_owner->m_fields[i].m_where != nullptr;
        for (const StmtNode* stmt : m_fn->m_body) statement(stmt, state);
        if (!state.m_dead) require_complete(state, m_fn->m_span, "the constructor ends");
    }

private:
    DiagnosticEngine& m_diag;
    const FunctionDeclNode* m_fn;
    const ClassDeclNode* m_owner;
    SymbolID m_self;
    const std::unordered_set<const StmtNode*>& m_endless_loops;   ///< `while (true)` without a `break`: what follows never runs

    [[nodiscard]] int field_index(const SymbolID name) const {
        for (size_t i = 0; i < m_owner->m_fields.size(); ++i) {
            if (m_owner->m_fields[i].m_name == name) return static_cast<int>(i);
        }
        return -1;
    }

    [[nodiscard]] bool is_self(const ExprNode* expr) const {
        const auto* id = fast_cast<const IdentifierExpr*>(expr);
        return id != nullptr && id->m_identifier == m_self;
    }

    /// `self.name` -> the field's index (-1 when it is not a field access on `self`).
    [[nodiscard]] int self_field(const ExprNode* expr) const {
        const auto* member = fast_cast<const MemberExpr*>(expr);
        if (member == nullptr || !is_self(member->m_object)) return -1;
        return field_index(member->m_member);
    }

    [[nodiscard]] std::string missing(const InitState& state) const {
        std::string list;
        for (size_t i = 0; i < state.m_init.size(); ++i) {
            if (state.m_init[i]) continue;
            if (!list.empty()) list += ", ";
            list += "'" + name_of(m_owner->m_fields[i].m_name) + "'";
        }
        return list;
    }

    [[nodiscard]] bool complete(const InitState& state) const {
        for (const bool done : state.m_init) {
            if (!done) return false;
        }
        return true;
    }

    void require_complete(const InitState& state, const SourceSpan& span, const std::string& when) {
        if (!complete(state)) m_diag.error(span, "T0006", when + " before the field(s) " + missing(state) + " of '" + name_of(m_owner->m_name) + "' are initialized");
    }

    // ---- expressions ---------------------------------------------------------------------------------------------

    void expression(const ExprNode* expr, InitState& state) {
        if (expr == nullptr || state.m_dead) return;
        if (is_self(expr)) {   // `self` as a whole: a method call, `&self`, an argument
            if (!complete(state)) m_diag.error(expr->m_span, "T0007", "'" + name_of(m_self) + "' is used before the field(s) " + missing(state) + " are initialized");
            return;
        }
        if (const auto* member = fast_cast<const MemberExpr*>(expr)) {
            if (is_self(member->m_object)) {
                if (const int index = field_index(member->m_member); index >= 0 && !state.m_init[static_cast<size_t>(index)]) {
                    m_diag.error(expr->m_span, "T0007", "field '" + name_of(member->m_member) + "' is read before it is initialized");
                }
                return;   // a read of one field; a method named like this is checked as a call below
            }
            expression(member->m_object, state);
            return;
        }
        if (const auto* binary = fast_cast<const BinaryExpr*>(expr)) {
            if (binary->m_op == TokenKind::Equal) {
                assignment(binary, state);
                return;
            }
            expression(binary->m_lhs, state);
            if (binary->m_op == TokenKind::AmpAmp || binary->m_op == TokenKind::PipePipe) {
                InitState rhs = state;   // the right side may not run: what it assigns does not count
                expression(binary->m_rhs, rhs);
            } else {
                expression(binary->m_rhs, state);
            }
            return;
        }
        if (const auto* unary = fast_cast<const UnaryExpr*>(expr)) { expression(unary->m_operand, state); return; }
        if (const auto* cast = fast_cast<const CastExpr*>(expr)) { expression(cast->m_operand, state); return; }
        if (const auto* index = fast_cast<const IndexExpr*>(expr)) { expression(index->m_base, state); expression(index->m_index, state); return; }
        if (const auto* call = fast_cast<const CallExpr*>(expr)) {
            if (const auto* callee = fast_cast<const MemberExpr*>(call->m_callee); callee != nullptr && is_self(callee->m_object)) {
                if (!complete(state)) m_diag.error(call->m_span, "T0007", "a method of '" + name_of(m_self) + "' is called before the field(s) " + missing(state) + " are initialized");
            } else {
                expression(call->m_callee, state);
            }
            for (const CallArg& arg : call->m_args) expression(arg.m_expr, state);
            return;
        }
        if (const auto* intrinsic = fast_cast<const IntrinsicCallExpr*>(expr)) { for (const ExprNode* arg : intrinsic->m_args) expression(arg, state); return; }
        if (const auto* literal = fast_cast<const StructLiteralExpr*>(expr)) {
            for (const FieldInit& field : literal->m_fields) expression(field.m_value, state);
            for (const ExprNode* value : literal->m_values) expression(value, state);
            return;
        }
        if (const auto* match = fast_cast<const MatchExpr*>(expr)) {
            expression(match->m_subject, state);
            InitState merged;
            merged.m_dead = true;
            for (const MatchArm& arm : match->m_arms) {
                InitState branch = state;
                expression(arm.m_value, branch);
                merged = join(std::move(merged), branch);
            }
            if (!merged.m_dead) state = std::move(merged);
            return;
        }
        if (const auto* lambda = fast_cast<const LambdaExpr*>(expr)) {
            for (const CaptureName& capture : lambda->m_captures) {
                if (capture.m_name == m_self && !complete(state)) m_diag.error(capture.m_span, "T0007", "'" + name_of(m_self) + "' is captured before the field(s) " + missing(state) + " are initialized");
            }
        }
    }

    void assignment(const BinaryExpr* assign, InitState& state) {
        if (is_self(assign->m_lhs)) {   // `self = Owner::make(...)`: the whole object at once
            expression(assign->m_rhs, state);
            if (state.m_dead) return;
            for (const bool done : state.m_init) {
                if (done) {
                    m_diag.error(assign->m_span, "T0008", "'" + name_of(m_self) + "' is assigned as a whole after some of its fields are initialized");
                    break;
                }
            }
            state.m_init.assign(state.m_init.size(), true);
            return;
        }
        if (const int index = self_field(assign->m_lhs); index >= 0) {
            expression(assign->m_rhs, state);
            if (state.m_dead) return;
            const auto slot = static_cast<size_t>(index);
            if (state.m_init[slot] && m_owner->m_fields[slot].m_where == nullptr) {
                m_diag.error(assign->m_span, "T0008", "field '" + name_of(m_owner->m_fields[slot].m_name) + "' is already initialized; a constructor sets each field once");
            }
            state.m_init[slot] = true;
            return;
        }
        expression(assign->m_lhs, state);   // `self.f.g = x`, `self.f[i] = x`, `local = x`: the target is read first
        expression(assign->m_rhs, state);
    }

    // ---- statements ----------------------------------------------------------------------------------------------

    void statements(const std::vector<StmtNode*>& list, InitState& state) {
        for (const StmtNode* stmt : list) statement(stmt, state);
    }

    void statement(const StmtNode* stmt, InitState& state) {
        if (stmt == nullptr || state.m_dead) return;
        if (const auto* ret = fast_cast<const ReturnStmt*>(stmt)) {
            expression(ret->m_value, state);
            require_complete(state, ret->m_span, "the constructor returns");
            state.m_dead = true;
        } else if (const auto* expr_stmt = fast_cast<const ExprStmt*>(stmt)) {
            expression(expr_stmt->m_expr, state);
            if (const auto* intrinsic = fast_cast<const IntrinsicCallExpr*>(expr_stmt->m_expr); intrinsic != nullptr && name_of(intrinsic->m_name) == "unreachable") state.m_dead = true;
        } else if (const auto* decl = fast_cast<const DeclStmt*>(stmt)) {
            if (const auto* var = fast_cast<const VarDeclNode*>(decl->m_decl)) expression(var->m_initializer, state);
        } else if (const auto* block = fast_cast<const BlockStmt*>(stmt)) {
            statements(block->m_statements, state);
        } else if (const auto* if_stmt = fast_cast<const IfStmt*>(stmt)) {
            expression(if_stmt->m_condition, state);
            InitState then_state = state;
            statement(if_stmt->m_then, then_state);
            InitState else_state = state;
            statement(if_stmt->m_else, else_state);
            state = join(std::move(then_state), else_state);
        } else if (const auto* loop = fast_cast<const WhileStmt*>(stmt)) {
            expression(loop->m_condition, state);
            InitState body = state;   // what the body assigns does not count after the loop (it may run zero times)
            statement(loop->m_body, body);
            if (m_endless_loops.contains(loop)) state.m_dead = true;   // left only by `return`, which checked the fields itself
        } else if (const auto* loop = fast_cast<const ForStmt*>(stmt)) {
            statement(loop->m_init, state);
            expression(loop->m_condition, state);
            InitState body = state;
            statement(loop->m_body, body);
            if (!body.m_dead) expression(loop->m_step, body);
            if (m_endless_loops.contains(loop)) state.m_dead = true;
        } else if (const auto* match = fast_cast<const MatchStmt*>(stmt)) {
            expression(match->m_subject, state);
            InitState merged;
            merged.m_dead = true;
            for (const MatchArm& arm : match->m_arms) {
                InitState branch = state;
                statement(arm.m_body, branch);
                merged = join(std::move(merged), branch);
            }
            if (!merged.m_dead) state = std::move(merged);
        } else if (fast_cast<const BreakStmt*>(stmt) != nullptr || fast_cast<const ContinueStmt*>(stmt) != nullptr) {
            state.m_dead = true;
        } else if (const auto* conditional = fast_cast<const ConditionalStmt*>(stmt)) {
            InitState merged;
            merged.m_dead = true;
            for (const ConditionalBranch& branch : conditional->m_branches) {
                InitState inner = state;
                statements(branch.m_body, inner);
                merged = join(std::move(merged), inner);
            }
            if (!merged.m_dead) state = std::move(merged);
        }
    }
};

} // namespace

void TypeCheckerPass2::check_constructor_init(const FunctionDeclNode* fn, const ClassDeclNode* owner) {
    if (owner == nullptr || !fn->m_is_ctor) return;
    CtorInit(m_diag, fn, owner, m_endless_loops).run();
}

} // namespace fool
