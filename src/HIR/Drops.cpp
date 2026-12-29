//
// The drop pass: destructor calls and move checking on lowered HIR functions.
//

/**
 * @file Drops.cpp
 * @brief Gives values that need dropping one owner, and runs their destructors when the owner goes.
 *
 * A type needs dropping when it declares a `dtor` or has a field that does. Such a value is moved, not copied:
 *   - a whole variable read as a value (an argument, `return x`, `var y = x;`, a field of a literal) moves it, and any later use
 *     of the old variable is an error ("use of moved value"); a move that only some paths take makes the variable "maybe moved";
 *   - a value that sits in a field, behind a reference or pointer, or in an element cannot be moved out (borrow it with `&`);
 *   - a value without a name (the result of a call) cannot be borrowed: bind it to a variable first.
 *
 * The pass then inserts the destructor calls: at the end of every scope in reverse order of declaration, before `return`
 * (the returned value is computed first), before `break` / `continue` for the scopes they leave, before an assignment
 * overwrites a droppable place, and for a droppable result that is discarded. A variable that is moved on some paths only
 * gets a drop flag (a `bool` local that is set when it is initialized and cleared when it is moved), and its drop is
 * `if flag { dtor }`; every other drop is unconditional.
 *
 * The analysis is flow sensitive: branches are joined, loops are iterated until the state of the variables settles.
 * It runs once without changing anything (to learn which variables need a flag) and once to rewrite the function.
 */

module;

#include <algorithm>
#include <cstdint>
#include <functional>
#include <memory>
#include <ranges>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

module fool.hir;

namespace fool::hir {

namespace {

using ExprPtr = std::unique_ptr<Expr>;

std::string name_of(SymbolID id) { return std::string(StringInterner::get().resolve(id)); }

/// What is known about a variable that needs dropping at one point of the function.
enum class State : uint8_t {
    Init,     ///< holds a value
    Moved,    ///< the value went elsewhere
    Maybe,    ///< moved on some paths only
    Uninit    ///< declared without a value that was not assigned yet on some or all paths
};

struct Flow {
    std::vector<State> m_state;
    bool m_dead{false};   ///< no path reaches this point (after `return`, `break`, `continue`)

    [[nodiscard]] State at(LocalId id) const { return id < m_state.size() ? m_state[id] : State::Init; }
    void set(LocalId id, State state) {
        if (id >= m_state.size()) m_state.resize(static_cast<size_t>(id) + 1, State::Init);
        m_state[id] = state;
    }
};

Flow dead_flow() {
    Flow flow;
    flow.m_dead = true;
    return flow;
}

bool same(const Flow& a, const Flow& b) {
    if (a.m_dead != b.m_dead) return false;
    if (a.m_dead) return true;
    const size_t count = std::max(a.m_state.size(), b.m_state.size());
    for (size_t i = 0; i < count; ++i) {
        if (a.at(static_cast<LocalId>(i)) != b.at(static_cast<LocalId>(i))) return false;
    }
    return true;
}

Flow join(const Flow& a, const Flow& b) {
    if (a.m_dead) return b;
    if (b.m_dead) return a;
    Flow out;
    const size_t count = std::max(a.m_state.size(), b.m_state.size());
    out.m_state.resize(count, State::Init);
    for (size_t i = 0; i < count; ++i) {
        const State left = a.at(static_cast<LocalId>(i));
        const State right = b.at(static_cast<LocalId>(i));
        out.m_state[i] = left == right ? left : State::Maybe;
    }
    return out;
}

} // namespace

struct DropPass::Impl {
    Module& m_module;
    DropHost& m_host;
    std::unordered_map<TypeId, DropKind> m_kinds;
    std::unordered_set<TypeId> m_in_progress;

    Impl(Module& module, DropHost& host) : m_module(module), m_host(host) {}

    [[nodiscard]] DropKind kind_of(TypeId type) {
        if (type == NO_TYPE) return DropKind::None;
        if (const auto known = m_kinds.find(type); known != m_kinds.end()) return known->second;
        const Type shape = m_module.m_types.get(type);   // a copy: asking the host may intern more types
        DropKind result = DropKind::None;
        if (shape.m_kind == TypeKind::Optional) {
            result = kind_of(shape.m_inner);   // `Token?` is dropped with its flag: the value only when there is one
        } else if (shape.m_kind == TypeKind::Frame) {
            result = DropKind::Needs;   // a frame is moved, never copied (it may point into itself once polled); dropping it runs nothing yet
        } else if (shape.m_kind == TypeKind::Array) {
            // an array of plain values needs nothing; dropping elements one by one is not built yet
            if (kind_of(shape.m_inner) != DropKind::None) result = DropKind::Unsupported;
        } else if (shape.m_kind == TypeKind::Tuple) {
            for (const TypeId element : shape.m_params) {   // a tuple needs what any of its elements needs
                const DropKind inner = kind_of(element);
                if (inner == DropKind::Unsupported) result = DropKind::Unsupported;
                else if (inner == DropKind::Needs && result == DropKind::None) result = DropKind::Needs;
            }
        } else if (shape.m_kind == TypeKind::Named) {
            if (m_in_progress.contains(type)) return DropKind::None;
            m_in_progress.insert(type);
            if (const ClassInfo* info = m_host.class_of(type)) {
                const ClassDeclNode* decl = info->m_decl;
                const std::vector<ClassFieldInfo> fields = info->m_fields;
                const bool has_destructor = std::ranges::any_of(decl->m_methods, [](const FunctionDeclNode* method) { return method->m_is_dtor; });
                // `@no_copy`: moved like a value with a destructor, though dropping it runs nothing
                const bool no_copy = std::ranges::any_of(decl->m_attributes, [](const AttributeNode& attribute) { return name_of(attribute.m_name) == "no_copy"; });
                if (has_destructor || no_copy) result = DropKind::Needs;
                for (const ClassFieldInfo& field : fields) {
                    const DropKind inner = kind_of(field.m_type);
                    if (inner == DropKind::Unsupported) result = DropKind::Unsupported;
                    else if (inner == DropKind::Needs && result == DropKind::None) result = DropKind::Needs;
                }
            } else if (const EnumInfo* en = m_module.find_enum(shape)) {
                const std::vector<EnumVariantInfo> variants = en->m_variants;
                for (const EnumVariantInfo& variant : variants) {
                    for (const TypeId payload : variant.m_payload) {
                        const DropKind inner = kind_of(payload);
                        if (inner == DropKind::Unsupported) result = DropKind::Unsupported;
                        else if (inner == DropKind::Needs && result == DropKind::None) result = DropKind::Needs;   // dropped by tag: the live payload only
                    }
                }
            }
            m_in_progress.erase(type);
        }
        m_kinds[type] = result;
        return result;
    }
};

DropPass::DropPass(Module& module, DropHost& host) : m_impl(std::make_unique<Impl>(module, host)) {}
DropPass::~DropPass() = default;

DropKind DropPass::kind_of(TypeId type) { return m_impl->kind_of(type); }

namespace {

struct LoopResult {
    Flow m_exit;    ///< the condition is false
    Flow m_end;     ///< the end of an iteration (after the step)
    Flow m_break;
};

class Elaborator {
    // 1. Member variables
    DropPass::Impl& m_pass;
    Module& m_module;
    Function& m_fn;
    std::unordered_set<LocalId>& m_need_flag;   ///< variables that are moved on some paths: they get a drop flag (found by the first run)
    std::unordered_map<LocalId, LocalId> m_flags;
    std::unordered_set<LocalId> m_raw;          ///< temporaries made by this pass: their value is handed on, never dropped by scope
    int m_dry{0};                               ///< > 0: analyse only, change nothing, report nothing
    int m_conditional{0};                       ///< > 0: inside an expression that may not run all of it (`&&`, `||`, a match arm value)
    Flow m_flow;
    std::vector<std::vector<LocalId>> m_scopes;
    struct Loop {
        size_t m_base{0};
        Flow m_break{dead_flow()};
        Flow m_continue{dead_flow()};
    };
    std::vector<Loop> m_loops;
    std::vector<LocalId> m_pending;             ///< variables moved by the statement under way: their flag is cleared after it
    std::unordered_map<LocalId, std::unordered_set<size_t>> m_taken;   ///< the hidden variable of a structured binding: the parts moved out of it

    /// `<take N>`, the hidden variable of `var (a, b) = ...;` / `var { x, y } = ...;`: its parts are moved out one by one.
    /// Why a value of `type` cannot be copied: it needs dropping, or its type is `@no_copy` (and moving is all it needs).
    [[nodiscard]] std::string one_owner(TypeId type) {
        const ClassInfo* info = m_pass.m_host.class_of(type);
        const bool no_copy = info != nullptr && info->m_decl != nullptr &&
                             std::ranges::any_of(info->m_decl->m_attributes, [](const AttributeNode& attribute) { return name_of(attribute.m_name) == "no_copy"; });
        return no_copy ? "'" + m_module.m_types.text(type) + "' is @no_copy, so a value of it has one owner" : "a value that needs dropping has one owner";
    }

    [[nodiscard]] bool is_take(LocalId id) const { return id < m_fn.m_locals.size() && name_of(m_fn.m_locals[id].m_name).starts_with("<take "); }

public:
    // 2. Constructors
    Elaborator(DropPass::Impl& pass, Function& fn, std::unordered_set<LocalId>& need_flag)
        : m_pass(pass), m_module(pass.m_module), m_fn(fn), m_need_flag(need_flag) {}

    // 3. Member functions
    void run() {
        m_dry = 1;
        walk_function();
        reset();
        m_dry = 0;
        walk_function();
    }

private:
    void reset() {
        m_flow = Flow{};
        m_scopes.clear();
        m_loops.clear();
        m_pending.clear();
        m_conditional = 0;
    }

    // ---- small helpers --------------------------------------------------------------------------

    [[nodiscard]] DropKind kind(TypeId type) { return m_pass.kind_of(type); }

    void error(SourceSpan span, std::string_view code, const std::string& message) {
        if (m_dry > 0) return;
        m_module.m_errors.push_back({span, message + " (in '" + m_fn.m_name + "')", code});
    }

    [[nodiscard]] std::string local_name(LocalId id) const { return name_of(m_fn.m_locals[id].m_name); }

    [[nodiscard]] TypeId simple(TypeKind kind_value) {
        Type type;
        type.m_kind = kind_value;
        return m_module.m_types.intern(std::move(type));
    }

    [[nodiscard]] TypeId ref_to(TypeId inner) {
        Type type;
        type.m_kind = TypeKind::Reference;
        type.m_inner = inner;
        return m_module.m_types.intern(std::move(type));
    }

    [[nodiscard]] static ExprPtr make(ExprKind kind_value, TypeId type, SourceSpan span) {
        auto expr = std::make_unique<Expr>();
        expr->m_kind = kind_value;
        expr->m_type = type;
        expr->m_span = span;
        return expr;
    }

    [[nodiscard]] ExprPtr local_expr(LocalId id, SourceSpan span) {
        ExprPtr expr = make(ExprKind::Local, m_fn.m_locals[id].m_type, span);
        expr->m_local = id;
        return expr;
    }

    [[nodiscard]] ExprPtr bool_lit(bool value, SourceSpan span) {
        ExprPtr expr = make(ExprKind::BoolLit, simple(TypeKind::Bool), span);
        expr->m_int = value ? 1 : 0;
        return expr;
    }

    [[nodiscard]] static Stmt make_stmt(StmtKind kind_value, SourceSpan span) {
        Stmt stmt;
        stmt.m_kind = kind_value;
        stmt.m_span = span;
        return stmt;
    }

    [[nodiscard]] static Stmt expr_stmt(ExprPtr expr, SourceSpan span) {
        Stmt stmt = make_stmt(StmtKind::Expr, span);
        stmt.m_expr = std::move(expr);
        return stmt;
    }

    [[nodiscard]] static Stmt let_stmt(LocalId id, ExprPtr init, SourceSpan span) {
        Stmt stmt = make_stmt(StmtKind::Let, span);
        stmt.m_local = id;
        stmt.m_expr = std::move(init);
        return stmt;
    }

    [[nodiscard]] LocalId new_temp(TypeId type) {
        Local local;
        local.m_name = StringInterner::get().intern("drop_tmp");
        local.m_type = type;
        local.m_mutable = true;
        m_fn.m_locals.push_back(local);
        const auto id = static_cast<LocalId>(m_fn.m_locals.size() - 1);
        m_raw.insert(id);
        return id;
    }

    [[nodiscard]] Stmt flag_assign(LocalId flag, bool value, SourceSpan span) {
        ExprPtr assign = make(ExprKind::Assign, simple(TypeKind::Void), span);
        assign->m_operands.push_back(local_expr(flag, span));
        assign->m_operands.push_back(bool_lit(value, span));
        return expr_stmt(std::move(assign), span);
    }

    void emit(std::vector<Stmt>& out, Stmt&& stmt) {
        if (m_dry == 0) out.push_back(std::move(stmt));
    }

    /// Clears the flags of the variables the finished statement moved.
    void flush(std::vector<Stmt>& out, SourceSpan span) {
        if (m_dry == 0) {
            for (const LocalId id : m_pending) {
                if (const auto flag = m_flags.find(id); flag != m_flags.end()) out.push_back(flag_assign(flag->second, false, span));
            }
        }
        m_pending.clear();
    }

    /// True for a variable the pass owns: a parameter or local that needs dropping and is not the object a constructor builds
    /// or a variable captured by a lambda (those are borrowed).
    [[nodiscard]] bool tracked(LocalId id) {
        if (id >= m_fn.m_locals.size() || m_raw.contains(id)) return false;
        const Local& local = m_fn.m_locals[id];
        return local.m_capture < 0 && id != m_fn.m_ctor_self && kind(local.m_type) == DropKind::Needs;
    }

    void declare_local(LocalId id, State state, SourceSpan span, std::vector<Stmt>& out) {
        if (kind(m_fn.m_locals[id].m_type) == DropKind::Unsupported) {
            error(span, "L0007", "'" + local_name(id) + "' of type '" + m_module.m_types.text(m_fn.m_locals[id].m_type) +
                            "' holds a value with a destructor where it cannot be dropped yet (an optional or an enum payload)");
        }
        if (!tracked(id)) return;
        m_flow.set(id, state);
        m_scopes.back().push_back(id);
        if (m_need_flag.contains(id) && m_dry == 0) {
            Local flag_local;
            flag_local.m_name = StringInterner::get().intern("drop_flag");
            flag_local.m_type = simple(TypeKind::Bool);
            flag_local.m_mutable = true;
            m_fn.m_locals.push_back(flag_local);
            const auto flag = static_cast<LocalId>(m_fn.m_locals.size() - 1);
            m_raw.insert(flag);
            m_flags[id] = flag;
            out.push_back(let_stmt(flag, bool_lit(state == State::Init, span), span));
        }
    }

    // ---- uses and moves ---------------------------------------------------------------------------

    void use_local(LocalId id, bool move, SourceSpan span) {
        if (!tracked(id)) {
            if (move && id < m_fn.m_locals.size() && m_fn.m_locals[id].m_capture >= 0) {
                error(span, "L0008", "cannot move the captured variable '" + local_name(id) + "' out of the closure: it is borrowed from the enclosing function");
            }
            return;
        }
        if (m_flow.m_dead) return;
        const State state = m_flow.at(id);
        if (state == State::Moved) {
            error(span, "L0008", "use of moved value '" + local_name(id) + "'");
            m_flow.set(id, State::Init);
        } else if (state == State::Maybe) {
            error(span, "L0008", "use of '" + local_name(id) + "', which may have been moved");
            m_flow.set(id, State::Init);
        } else if (state == State::Uninit) {
            error(span, "L0008", "'" + local_name(id) + "' is used before it is initialized");
            m_flow.set(id, State::Init);
        }
        if (move) {
            if (m_conditional > 0) {
                error(span, "L0008", "cannot move '" + local_name(id) + "' where the expression may not run ('&&', '||' and match arm values): use an if statement");
            }
            m_flow.set(id, State::Moved);
            m_pending.push_back(id);
        }
    }

    [[nodiscard]] static bool is_rvalue(const Expr& e) {
        switch (e.m_kind) {
            case ExprKind::Call:
            case ExprKind::CallValue:
            case ExprKind::StructLit:
            case ExprKind::ListItems:
            case ExprKind::EnumLit:
            case ExprKind::Select:
            case ExprKind::Match: return true;
            default: return false;
        }
    }

    /// Reads `e`; `value` says that its value is taken (moved, when it needs dropping) rather than just looked at in place.
    void eval(Expr& e, bool value) {
        if (!value && is_rvalue(e) && kind(e.m_type) == DropKind::Needs) {
            // name the value and show the fix: `Url::encode(x).asView()` -> `const x = Url::encode(...);`, then use `x`
            const std::string type = "'" + m_module.m_types.text(e.m_type) + "'";
            if ((e.m_kind == ExprKind::Call || e.m_kind == ExprKind::CallValue) && !e.m_text.empty()) {
                error(e.m_span, "L0009", "the " + type + " that '" + e.m_text + "(...)' returns needs dropping, but has no name here: write 'const x = " +
                                             e.m_text + "(...);' first and use 'x'");
            } else {
                error(e.m_span, "L0009", "this " + type + " needs dropping, but has no name here: store it first ('const x = ...;') and use 'x'");
            }
        }
        switch (e.m_kind) {
            case ExprKind::Local:
                use_local(e.m_local, value && kind(e.m_type) == DropKind::Needs, e.m_span);
                return;
            case ExprKind::Global:
                if (value && kind(e.m_type) == DropKind::Needs) error(e.m_span, "L0009", "a global that needs dropping cannot be moved out");
                return;
            case ExprKind::Unwrap:
                // Looking at the value of an optional (a receiver, a field) borrows it; using it as a value takes the whole optional.
                eval(*e.m_operands[0], value && kind(e.m_type) == DropKind::Needs);
                return;
            case ExprKind::Field:
                if (value && kind(e.m_type) == DropKind::Needs && e.m_operands[0]->m_kind == ExprKind::Local && is_take(e.m_operands[0]->m_local)) {
                    m_taken[e.m_operands[0]->m_local].insert(e.m_index);   // a structured binding takes this part: the rest is dropped later
                    return;
                }
                eval(*e.m_operands[0], false);
                if (value && kind(e.m_type) == DropKind::Needs) {
                    error(e.m_span, "L0009", "cannot move '" + name_of(e.m_name) + "' out of its object: " + one_owner(e.m_type) + " (borrow it with '&')");
                }
                return;
            case ExprKind::Index:
                eval(*e.m_operands[0], true);
                eval(*e.m_operands[1], true);
                if (value && kind(e.m_type) == DropKind::Needs) {
                    error(e.m_span, "L0009", "cannot move an element out of '[]': " + one_owner(e.m_type) + " (borrow it with '&')");
                }
                return;
            case ExprKind::Deref:
                eval(*e.m_operands[0], true);
                if (value && e.m_index != 1 && kind(e.m_type) == DropKind::Needs) {
                    error(e.m_span, "L0009", "cannot move a value out of a reference or pointer: it has one owner (borrow it with '&')");
                }
                return;
            case ExprKind::AddrOf:
                eval(*e.m_operands[0], false);
                return;
            case ExprKind::Lambda:
                for (ExprPtr& operand : e.m_operands) eval(*operand, false);   // captured by address
                return;
            case ExprKind::Assign:
                if (kind(e.m_operands[0]->m_type) != DropKind::None) {
                    error(e.m_span, "L0009", "assigning a value that needs dropping must be a statement of its own");
                }
                eval(*e.m_operands[0], false);
                eval(*e.m_operands[1], true);
                return;
            case ExprKind::Binary:
                if ((e.m_op == TokenKind::EqualEqual || e.m_op == TokenKind::ExclaimEqual) && e.m_operands[1]->m_kind == ExprKind::NullLit) {
                    eval(*e.m_operands[0], false);   // `a != null` only looks at the flag
                    return;
                }
                if (e.m_op == TokenKind::AmpAmp || e.m_op == TokenKind::PipePipe) {
                    eval(*e.m_operands[0], true);
                    ++m_conditional;
                    eval(*e.m_operands[1], true);
                    --m_conditional;
                    return;
                }
                break;
            case ExprKind::Select:
                eval(*e.m_operands[0], true);
                ++m_conditional;   // only one side runs
                eval(*e.m_operands[1], true);
                eval(*e.m_operands[2], true);
                --m_conditional;
                return;
            case ExprKind::Match:
                if (kind(e.m_operands[0]->m_type) == DropKind::Needs) {
                    error(e.m_span, "L0009", "a match that is a value cannot take apart an enum that owns a value needing a drop yet: use a match statement");
                }
                eval(*e.m_operands[0], true);
                ++m_conditional;
                for (MatchCase& arm : e.m_arms) {
                    if (arm.m_value != nullptr) eval(*arm.m_value, true);
                }
                --m_conditional;
                return;
            case ExprKind::Call:
                if (e.m_callee == nullptr && e.m_text == "@drop_in_place") {
                    error(e.m_span, "L0009", "'@drop_in_place' is a statement of its own");
                }
                break;
            case ExprKind::Await: {
                eval(*e.m_operands[0], true);   // the future moves into the frame's hidden variable; the poll only borrows it there
                // Dropping the frame while it waits here is leaving the function at this point: everything alive in its scopes is
                // dropped, and the future being awaited too.
                std::vector<Stmt> cancel;
                drop_scopes(cancel, 0, e.m_span);
                if (m_dry == 0) {
                    const LocalId held = e.m_local;
                    const TypeId held_type = m_fn.m_locals[held].m_type;
                    glue(cancel, [&]() { return local_expr(held, e.m_span); }, held_type, e.m_span);
                    e.m_cancel = std::move(cancel);
                    std::vector<Stmt> finish;
                    glue(finish, [&]() { return local_expr(held, e.m_span); }, held_type, e.m_span);
                    e.m_finish = std::move(finish);
                }
                return;
            }
            default: break;
        }
        for (ExprPtr& operand : e.m_operands) eval(*operand, true);
    }

    // ---- dropping ---------------------------------------------------------------------------------

    /// The destructor of the value at `place` (called with a fresh place expression each time), then the drops of its fields.
    /// An enum whose payload needs dropping: a match on the tag that drops the payload of the variant that is live.
    void enum_glue(std::vector<Stmt>& out, const std::function<ExprPtr()>& place, const EnumInfo& info, SourceSpan span) {
        const std::vector<EnumVariantInfo> variants = info.m_variants;
        Stmt match = make_stmt(StmtKind::Match, span);
        match.m_expr = place();
        for (size_t i = 0; i < variants.size(); ++i) {
            const std::vector<TypeId>& payload = variants[i].m_payload;
            if (std::ranges::none_of(payload, [&](TypeId type) { return kind(type) == DropKind::Needs; })) continue;
            MatchCase arm;
            arm.m_variant = i;
            arm.m_span = span;
            std::vector<LocalId> bound;
            for (const TypeId type : payload) {
                const LocalId local = kind(type) == DropKind::Needs ? new_temp(type) : NO_LOCAL;
                arm.m_bindings.push_back(local);
                bound.push_back(local);
            }
            for (size_t j = 0; j < payload.size(); ++j) {
                if (bound[j] == NO_LOCAL) continue;
                const LocalId local = bound[j];
                glue(arm.m_body, [&, local]() { return local_expr(local, span); }, payload[j], span);
            }
            match.m_arms.push_back(std::move(arm));
        }
        MatchCase rest;
        rest.m_wildcard = true;
        rest.m_span = span;
        match.m_arms.push_back(std::move(rest));
        out.push_back(std::move(match));
    }

    void glue(std::vector<Stmt>& out, const std::function<ExprPtr()>& place, TypeId type, SourceSpan span) {
        if (const Type shape = m_module.m_types.get(type); shape.m_kind == TypeKind::Optional) {
            // `if (place != null) { drop the value }`: the value is copied to a temporary that is dropped (the optional is dead after this).
            if (kind(type) != DropKind::Needs) return;
            ExprPtr test = make(ExprKind::Binary, simple(TypeKind::Bool), span);
            test->m_op = TokenKind::ExclaimEqual;
            test->m_operands.push_back(place());
            test->m_operands.push_back(make(ExprKind::NullLit, type, span));
            Stmt branch = make_stmt(StmtKind::If, span);
            branch.m_expr = std::move(test);
            const TypeId inner = shape.m_inner;
            const LocalId value = new_temp(inner);
            ExprPtr unwrap = make(ExprKind::Unwrap, inner, span);
            unwrap->m_operands.push_back(place());
            branch.m_body.push_back(let_stmt(value, std::move(unwrap), span));
            glue(branch.m_body, [&, value]() { return local_expr(value, span); }, inner, span);
            out.push_back(std::move(branch));
            return;
        } else if (shape.m_kind == TypeKind::Frame) {
            // an async fn's frame: its drop function drops what the frame holds in the state it stopped in
            ExprPtr address = make(ExprKind::AddrOf, ref_to(type), span);
            address->m_operands.push_back(place());
            ExprPtr drop = make(ExprKind::Call, simple(TypeKind::Void), span);
            drop->m_text = name_of(shape.m_name);
            drop->m_op = TokenKind::KwAsync;   // marks the drop of a frame: `<fn>#drop(&frame)`
            drop->m_operands.push_back(std::move(address));
            out.push_back(expr_stmt(std::move(drop), span));
            return;
        } else if (shape.m_kind == TypeKind::Tuple) {
            // each element that needs it, in written order
            const std::vector<TypeId> elements = shape.m_params;
            for (size_t i = 0; i < elements.size(); ++i) {
                if (kind(elements[i]) != DropKind::Needs) continue;
                const TypeId element_type = elements[i];
                glue(out, [&, i, element_type]() {
                    ExprPtr element = make(ExprKind::Field, element_type, span);
                    element->m_index = i;
                    element->m_name = StringInterner::get().intern(std::to_string(i));
                    element->m_operands.push_back(place());
                    return element;
                }, element_type, span);
            }
            return;
        } else if (shape.m_kind == TypeKind::Named) {
            if (const EnumInfo* en = m_module.find_enum(shape)) {
                if (kind(type) == DropKind::Needs) enum_glue(out, place, *en, span);
                return;
            }
        }
        const ClassInfo* info = m_pass.m_host.class_of(type);
        if (info == nullptr) return;
        const ClassDeclNode* decl = info->m_decl;
        const std::vector<ClassFieldInfo> fields = info->m_fields;
        if (std::ranges::any_of(decl->m_methods, [](const FunctionDeclNode* method) { return method->m_is_dtor; })) {
            ExprPtr address = make(ExprKind::AddrOf, ref_to(type), span);
            address->m_operands.push_back(place());
            out.push_back(expr_stmt(m_pass.m_host.destructor_call(type, std::move(address), span), span));
        }
        for (size_t i = 0; i < fields.size(); ++i) {
            if (kind(fields[i].m_type) != DropKind::Needs) continue;
            const TypeId field_type = fields[i].m_type;
            glue(out, [&, i, field_type]() {
                ExprPtr field = make(ExprKind::Field, field_type, span);
                field->m_index = i;
                field->m_name = fields[i].m_name;
                field->m_operands.push_back(place());
                return field;
            }, field_type, span);
        }
    }

    void drop_local(std::vector<Stmt>& out, LocalId id, SourceSpan span) {
        if (is_take(id)) {
            // only the parts no binding took (`_`, `..`): each element of a tuple, each field of a struct (it has no destructor)
            const TypeId type = m_fn.m_locals[id].m_type;
            const Type shape = m_module.m_types.get(type);
            std::vector<std::pair<TypeId, SymbolID>> parts;
            if (shape.m_kind == TypeKind::Tuple) {
                for (size_t i = 0; i < shape.m_params.size(); ++i) parts.emplace_back(shape.m_params[i], StringInterner::get().intern(std::to_string(i)));
            } else if (const ClassInfo* info = m_pass.m_host.class_of(type)) {
                for (const ClassFieldInfo& field : info->m_fields) parts.emplace_back(field.m_type, field.m_name);
            }
            const std::unordered_set<size_t> taken = m_taken[id];
            for (size_t i = 0; i < parts.size(); ++i) {
                if (taken.contains(i) || kind(parts[i].first) != DropKind::Needs) continue;
                const auto [part_type, part_name] = parts[i];
                glue(out, [&, i, part_type, part_name]() {
                    ExprPtr part = make(ExprKind::Field, part_type, span);
                    part->m_index = i;
                    part->m_name = part_name;
                    part->m_operands.push_back(local_expr(id, span));
                    return part;
                }, part_type, span);
            }
            return;
        }
        glue(out, [&]() { return local_expr(id, span); }, m_fn.m_locals[id].m_type, span);
    }

    /// Drops `locals` (one scope) in reverse order of declaration, as far as they still hold a value.
    void drop_locals(std::vector<Stmt>& out, const std::vector<LocalId>& locals, SourceSpan span) {
        for (const LocalId id : locals | std::views::reverse) {
            const State state = m_flow.at(id);
            if (state == State::Moved) continue;
            if (state == State::Init) {
                if (m_dry == 0) drop_local(out, id, span);
                continue;
            }
            m_need_flag.insert(id);
            if (m_dry != 0) continue;
            const auto flag = m_flags.find(id);
            if (flag == m_flags.end()) {
                drop_local(out, id, span);
                continue;
            }
            Stmt branch = make_stmt(StmtKind::If, span);
            branch.m_expr = local_expr(flag->second, span);
            drop_local(branch.m_body, id, span);
            out.push_back(std::move(branch));
        }
    }

    [[nodiscard]] bool anything_to_drop(size_t from_scope) const {
        for (size_t i = from_scope; i < m_scopes.size(); ++i) {
            for (const LocalId id : m_scopes[i]) {
                if (m_flow.at(id) != State::Moved) return true;
            }
        }
        return false;
    }

    void drop_scopes(std::vector<Stmt>& out, size_t from_scope, SourceSpan span) {
        for (size_t i = m_scopes.size(); i > from_scope; --i) drop_locals(out, m_scopes[i - 1], span);
    }

    // ---- statements -------------------------------------------------------------------------------

    void walk_function() {
        std::vector<Stmt> prefix;
        m_flow = Flow{};
        m_scopes.emplace_back();
        for (LocalId id = 0; id < m_fn.m_param_count && id < m_fn.m_locals.size(); ++id) {
            if (m_fn.m_locals[id].m_is_param) declare_local(id, State::Init, m_fn.m_reason_span, prefix);
        }
        if (m_fn.m_async) {
            // a frame dropped before its first poll holds only its parameters
            std::vector<Stmt> start;
            drop_scopes(start, 0, m_fn.m_reason_span);
            if (m_dry == 0) m_fn.m_cancel_start = std::move(start);
        }
        m_scopes.emplace_back();
        std::vector<Stmt> out = std::move(prefix);
        walk_statements(m_fn.m_body, out);
        if (!m_flow.m_dead) {
            const SourceSpan span = m_fn.m_body.empty() ? m_fn.m_reason_span : m_fn.m_body.back().m_span;
            drop_locals(out, m_scopes.back(), span);
            drop_locals(out, m_scopes.front(), span);
        }
        m_scopes.clear();
        if (m_dry == 0) m_fn.m_body = std::move(out);
    }

    void walk_statements(std::vector<Stmt>& stmts, std::vector<Stmt>& out) {
        for (Stmt& stmt : stmts) walk_stmt(stmt, out);
    }

    /// A block with a scope of its own; its drops are appended where it ends.
    void walk_scoped(std::vector<Stmt>& stmts, SourceSpan span) {
        std::vector<Stmt> out;
        m_scopes.emplace_back();
        walk_statements(stmts, out);
        if (!m_flow.m_dead) drop_locals(out, m_scopes.back(), stmts.empty() ? span : stmts.back().m_span);
        m_scopes.pop_back();
        if (m_dry == 0) stmts = std::move(out);
    }

    /// An arm of a match on an enum that owns a value needing a drop: the payloads the arm names are its variables (dropped at its end
    /// unless moved), the ones it does not name are dropped at its start, and a `_` arm drops the whole value.
    void walk_owned_arm(MatchCase& arm, LocalId held, TypeId enum_type, SourceSpan span) {
        std::vector<Stmt> out;
        m_scopes.emplace_back();
        const EnumInfo* en = m_module.find_enum(m_module.m_types.get(enum_type));
        if (arm.m_wildcard || !arm.m_also.empty()) {   // nothing of the payload has a name
            if (m_dry == 0) glue(out, [&]() { return local_expr(held, span); }, enum_type, span);
        } else if (en != nullptr && arm.m_variant < en->m_variants.size()) {
            const std::vector<TypeId> payload = en->m_variants[arm.m_variant].m_payload;
            arm.m_bindings.resize(payload.size(), NO_LOCAL);
            for (size_t j = 0; j < payload.size(); ++j) {
                if (kind(payload[j]) != DropKind::Needs) continue;
                if (arm.m_bindings[j] == NO_LOCAL) {
                    Local local;   // `_` or no name: the payload is still there to drop
                    local.m_name = StringInterner::get().intern("payload");
                    local.m_type = payload[j];
                    local.m_mutable = true;
                    m_fn.m_locals.push_back(local);
                    arm.m_bindings[j] = static_cast<LocalId>(m_fn.m_locals.size() - 1);
                }
                declare_local(arm.m_bindings[j], State::Init, span, out);
            }
        }
        walk_statements(arm.m_body, out);
        if (!m_flow.m_dead) drop_locals(out, m_scopes.back(), arm.m_body.empty() ? span : arm.m_body.back().m_span);
        m_scopes.pop_back();
        if (m_dry == 0) arm.m_body = std::move(out);
    }

    /// A header expression (a condition, a match subject) that moved something: its value is kept in a temporary so the flags can be
    /// cleared before the bodies run.
    void spill(std::vector<Stmt>& out, ExprPtr& header, SourceSpan span) {
        if (m_pending.empty()) return;
        if (m_dry == 0) {
            const LocalId temp = new_temp(header->m_type);
            out.push_back(let_stmt(temp, std::move(header), span));
            header = local_expr(temp, span);
        }
        flush(out, span);
    }

    void walk_stmt(Stmt& stmt, std::vector<Stmt>& out) {
        switch (stmt.m_kind) {
            case StmtKind::Let: {
                if (stmt.m_expr != nullptr) eval(*stmt.m_expr, true);
                const LocalId id = stmt.m_local;
                const bool initialized = stmt.m_expr != nullptr;
                const SourceSpan span = stmt.m_span;
                emit(out, std::move(stmt));
                flush(out, span);
                declare_local(id, initialized ? State::Init : State::Uninit, span, out);
                return;
            }
            case StmtKind::Expr: walk_expression_statement(stmt, out); return;
            case StmtKind::Return: walk_return(stmt, out); return;
            case StmtKind::If: {
                eval(*stmt.m_expr, true);
                spill(out, stmt.m_expr, stmt.m_span);
                const Flow entry = m_flow;
                walk_scoped(stmt.m_body, stmt.m_span);
                const Flow after_then = m_flow;
                m_flow = entry;
                walk_scoped(stmt.m_else, stmt.m_span);
                m_flow = join(after_then, m_flow);
                emit(out, std::move(stmt));
                return;
            }
            case StmtKind::While:
            case StmtKind::For: walk_loop(stmt, out); return;
            case StmtKind::Break:
            case StmtKind::Continue: {
                if (m_loops.empty() || m_flow.m_dead) { emit(out, std::move(stmt)); return; }
                Loop& loop = m_loops.back();
                if (anything_to_drop(loop.m_base)) {
                    std::vector<Stmt> drops;
                    drop_scopes(drops, loop.m_base, stmt.m_span);
                    if (m_dry == 0) {
                        for (Stmt& drop : drops) out.push_back(std::move(drop));
                    }
                }
                if (stmt.m_kind == StmtKind::Break) loop.m_break = join(loop.m_break, m_flow);
                else loop.m_continue = join(loop.m_continue, m_flow);
                emit(out, std::move(stmt));
                m_flow = dead_flow();
                return;
            }
            case StmtKind::Block:
                walk_scoped(stmt.m_body, stmt.m_span);
                emit(out, std::move(stmt));
                return;
            case StmtKind::Match: {
                if (stmt.m_inspect) {
                    // looked at in place: nothing moves, and the bindings are references (nothing of theirs to drop)
                    eval(*stmt.m_expr, false);
                    const Flow entry = m_flow;
                    Flow result = dead_flow();
                    for (MatchCase& arm : stmt.m_arms) {
                        m_flow = entry;
                        walk_scoped(arm.m_body, arm.m_span);
                        result = join(result, m_flow);
                    }
                    m_flow = stmt.m_arms.empty() ? entry : result;
                    emit(out, std::move(stmt));
                    return;
                }
                eval(*stmt.m_expr, true);
                const bool owned = kind(stmt.m_expr->m_type) == DropKind::Needs;
                LocalId held = NO_LOCAL;
                if (owned && m_dry == 0) {
                    // the matched value is owned by the match: it moves into a temporary the arms take apart (or drop whole)
                    held = new_temp(stmt.m_expr->m_type);
                    out.push_back(let_stmt(held, std::move(stmt.m_expr), stmt.m_span));
                    flush(out, stmt.m_span);
                    stmt.m_expr = local_expr(held, stmt.m_span);
                } else {
                    spill(out, stmt.m_expr, stmt.m_span);
                }
                const Flow entry = m_flow;
                Flow result = dead_flow();
                for (MatchCase& arm : stmt.m_arms) {
                    m_flow = entry;
                    if (owned) walk_owned_arm(arm, held, stmt.m_expr->m_type, stmt.m_span);
                    else walk_scoped(arm.m_body, arm.m_span);
                    result = join(result, m_flow);
                }
                m_flow = stmt.m_arms.empty() ? entry : result;
                emit(out, std::move(stmt));
                return;
            }
        }
    }

    void walk_expression_statement(Stmt& stmt, std::vector<Stmt>& out) {
        Expr& e = *stmt.m_expr;
        const SourceSpan span = stmt.m_span;
        if (e.m_kind == ExprKind::Assign) { walk_assignment(stmt, out); return; }
        if (e.m_kind == ExprKind::Call && e.m_callee == nullptr && e.m_text == "@drop_in_place") {
            eval(*e.m_operands[0], true);
            const TypeId pointee = m_module.m_types.get(e.m_operands[0]->m_type).m_inner;
            const DropKind pointee_kind = kind(pointee);
            if (pointee_kind == DropKind::Unsupported) {
                error(span, "L0010", "'@drop_in_place' of a type that holds a value with a destructor where it cannot be dropped yet");
            } else if (pointee_kind == DropKind::Needs && m_dry == 0) {
                const LocalId pointer = new_temp(e.m_operands[0]->m_type);
                out.push_back(let_stmt(pointer, std::move(e.m_operands[0]), span));
                glue(out, [&]() {
                    ExprPtr deref = make(ExprKind::Deref, pointee, span);
                    deref->m_operands.push_back(local_expr(pointer, span));
                    return deref;
                }, pointee, span);
            }
            flush(out, span);
            return;
        }
        eval(e, true);
        const DropKind result = kind(e.m_type);
        if (result == DropKind::Unsupported) {
            error(span, "L0010", "the discarded value of type '" + m_module.m_types.text(e.m_type) + "' holds a value with a destructor where it cannot be dropped yet");
        }
        if (result == DropKind::Needs && m_dry == 0) {
            // A droppable result nobody keeps is dropped right away.
            const TypeId type = e.m_type;
            const LocalId temp = new_temp(type);
            out.push_back(let_stmt(temp, std::move(stmt.m_expr), span));
            flush(out, span);
            glue(out, [&]() { return local_expr(temp, span); }, type, span);
            return;
        }
        const bool ends = m_module.m_types.get(e.m_type).m_kind == TypeKind::Never;   // `Panic::abort(...)`, `@unreachable()`
        emit(out, std::move(stmt));
        flush(out, span);
        if (ends) m_flow = dead_flow();
    }

    /// Root variable of a place (`a`, `a.b.c`), or NO_LOCAL when the place goes through a reference, pointer or element.
    [[nodiscard]] static LocalId place_root(const Expr& place) {
        const Expr* current = &place;
        while (current->m_kind == ExprKind::Field) current = current->m_operands[0].get();
        return current->m_kind == ExprKind::Local ? current->m_local : NO_LOCAL;
    }

    void walk_assignment(Stmt& stmt, std::vector<Stmt>& out) {
        Expr& assign = *stmt.m_expr;
        Expr& place = *assign.m_operands[0];
        const SourceSpan span = stmt.m_span;
        const TypeId type = place.m_type;
        const DropKind place_kind = kind(type);
        if (place_kind == DropKind::Unsupported) {
            error(span, "L0011", "assignment to a place of type '" + m_module.m_types.text(type) + "', which holds a value with a destructor where it cannot be dropped yet");
        }
        const LocalId root = place_root(place);
        // A plain store: nothing to drop in the place (the constructor's own object is still being built; a raw write initializes memory).
        if (place_kind != DropKind::Needs || assign.m_index == 1 || (root != NO_LOCAL && root == m_fn.m_ctor_self)) {
            if (place.m_kind == ExprKind::Local) {
                // `x = value`: the old value is not read, so a moved variable may be assigned
            } else {
                eval(place, false);
            }
            eval(*assign.m_operands[1], true);
            emit(out, std::move(stmt));
            flush(out, span);
            return;
        }
        if (place.m_kind == ExprKind::Local && tracked(place.m_local)) {
            const LocalId id = place.m_local;
            eval(*assign.m_operands[1], true);
            const State old_state = m_flow.m_dead ? State::Moved : m_flow.at(id);
            const bool drop_old = old_state == State::Init || old_state == State::Maybe;
            if (old_state == State::Maybe) m_need_flag.insert(id);
            if (m_dry == 0) {
                if (drop_old || !m_pending.empty()) {
                    // The new value is computed (and its moves recorded) before the old one goes.
                    const LocalId temp = new_temp(type);
                    out.push_back(let_stmt(temp, std::move(assign.m_operands[1]), span));
                    flush(out, span);
                    if (drop_old) {
                        std::vector<Stmt> drops;
                        drop_local(drops, id, span);
                        const auto flag = m_flags.find(id);
                        if (old_state == State::Maybe && flag != m_flags.end()) {
                            Stmt branch = make_stmt(StmtKind::If, span);
                            branch.m_expr = local_expr(flag->second, span);
                            branch.m_body = std::move(drops);
                            out.push_back(std::move(branch));
                        } else {
                            for (Stmt& drop : drops) out.push_back(std::move(drop));
                        }
                    }
                    assign.m_operands[1] = local_expr(temp, span);
                }
                out.push_back(std::move(stmt));
                if (const auto flag = m_flags.find(id); flag != m_flags.end()) out.push_back(flag_assign(flag->second, true, span));
            }
            m_pending.clear();
            if (!m_flow.m_dead) m_flow.set(id, State::Init);
            return;
        }
        // A place behind a reference, in a field or an element: the old value is dropped through its address, after the new one is computed.
        eval(place, false);
        eval(*assign.m_operands[1], true);
        if (m_dry == 0) {
            const LocalId value = new_temp(type);
            out.push_back(let_stmt(value, std::move(assign.m_operands[1]), span));
            flush(out, span);
            ExprPtr address = make(ExprKind::AddrOf, ref_to(type), span);
            address->m_operands.push_back(std::move(assign.m_operands[0]));
            const LocalId pointer = new_temp(address->m_type);
            out.push_back(let_stmt(pointer, std::move(address), span));
            const auto deref = [&]() {
                ExprPtr expr = make(ExprKind::Deref, type, span);
                expr->m_operands.push_back(local_expr(pointer, span));
                return expr;
            };
            glue(out, deref, type, span);
            ExprPtr store = make(ExprKind::Assign, simple(TypeKind::Void), span);
            store->m_operands.push_back(deref());
            store->m_operands.push_back(local_expr(value, span));
            out.push_back(expr_stmt(std::move(store), span));
        }
        m_pending.clear();
    }

    void walk_return(Stmt& stmt, std::vector<Stmt>& out) {
        const SourceSpan span = stmt.m_span;
        if (stmt.m_expr != nullptr) eval(*stmt.m_expr, true);
        if (m_flow.m_dead) { emit(out, std::move(stmt)); m_pending.clear(); return; }
        if (!anything_to_drop(0)) {
            emit(out, std::move(stmt));
            m_pending.clear();
            m_flow = dead_flow();
            return;
        }
        if (m_dry == 0 && stmt.m_expr != nullptr) {
            // The value is computed first; the drops run before the function leaves.
            const TypeKind result_kind = m_module.m_types.get(stmt.m_expr->m_type).m_kind;
            if (result_kind == TypeKind::Void || result_kind == TypeKind::Never) {
                out.push_back(expr_stmt(std::move(stmt.m_expr), span));
            } else {
                const LocalId temp = new_temp(stmt.m_expr->m_type);
                out.push_back(let_stmt(temp, std::move(stmt.m_expr), span));
                stmt.m_expr = local_expr(temp, span);
            }
        }
        flush(out, span);
        drop_scopes(out, 0, span);
        emit(out, std::move(stmt));
        m_pending.clear();
        m_flow = dead_flow();
    }

    // ---- loops ------------------------------------------------------------------------------------

    LoopResult iterate(Stmt& loop, const Flow& head) {
        m_flow = head;
        if (loop.m_expr != nullptr) {
            eval(*loop.m_expr, true);
            if (!m_pending.empty()) {
                error(loop.m_expr->m_span, "L0012", "a loop condition cannot move a value that needs dropping: it would be moved again on every iteration");
                m_pending.clear();
            }
        }
        LoopResult result;
        result.m_exit = loop.m_expr != nullptr ? m_flow : dead_flow();
        m_loops.push_back(Loop{m_scopes.size(), dead_flow(), dead_flow()});
        walk_scoped(loop.m_body, loop.m_span);
        m_flow = join(m_flow, m_loops.back().m_continue);
        if (loop.m_step != nullptr) {
            eval(*loop.m_step, true);
            if (!m_pending.empty()) {
                error(loop.m_step->m_span, "L0012", "a loop step cannot move a value that needs dropping");
                m_pending.clear();
            }
        }
        result.m_end = m_flow;
        result.m_break = m_loops.back().m_break;
        m_loops.pop_back();
        return result;
    }

    void walk_loop(Stmt& loop, std::vector<Stmt>& out) {
        const Flow entry = m_flow;
        Flow head = entry;
        ++m_dry;
        for (int round = 0; round < 4; ++round) {
            const LoopResult result = iterate(loop, head);
            const Flow next = join(entry, result.m_end);
            if (same(next, head)) break;
            head = next;
        }
        --m_dry;
        const LoopResult result = iterate(loop, head);
        m_flow = join(result.m_exit, result.m_break);
        emit(out, std::move(loop));
    }
};

} // namespace

void DropPass::run(Function& fn) {
    // Nothing to do for a function in which no value needs dropping and nothing is raw (the common case).
    bool relevant = false;
    for (const Local& local : fn.m_locals) {
        if (m_impl->kind_of(local.m_type) != DropKind::None) { relevant = true; break; }
    }
    if (!relevant && fn.m_return != NO_TYPE && m_impl->kind_of(fn.m_return) != DropKind::None) relevant = true;
    if (!relevant) {
        std::function<void(const Expr&)> scan_expr = [&](const Expr& e) {
            if (relevant) return;
            if (m_impl->kind_of(e.m_type) != DropKind::None || (e.m_kind == ExprKind::Call && e.m_callee == nullptr && e.m_text == "@drop_in_place")) relevant = true;
            for (const auto& operand : e.m_operands) scan_expr(*operand);
            for (const MatchCase& arm : e.m_arms) {
                if (arm.m_value != nullptr) scan_expr(*arm.m_value);
            }
        };
        std::function<void(const std::vector<Stmt>&)> scan = [&](const std::vector<Stmt>& stmts) {
            for (const Stmt& stmt : stmts) {
                if (stmt.m_expr != nullptr) scan_expr(*stmt.m_expr);
                if (stmt.m_step != nullptr) scan_expr(*stmt.m_step);
                scan(stmt.m_body);
                scan(stmt.m_else);
                for (const MatchCase& arm : stmt.m_arms) scan(arm.m_body);
            }
        };
        scan(fn.m_body);
    }
    if (!relevant) return;
    std::unordered_set<LocalId> need_flag;
    Elaborator(*m_impl, fn, need_flag).run();
}

} // namespace fool::hir
