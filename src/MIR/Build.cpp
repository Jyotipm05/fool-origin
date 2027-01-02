//
// HIR -> MIR: control-flow graph construction.
//

/**
 * @file Build.cpp
 * @brief Turns every lowered HIR function into basic blocks of simple statements.
 *
 * Rules the builder keeps:
 *   - Evaluation order is the HIR order (operands left to right, an assignment's value before its place). A value read
 *     from a place is copied into a temporary when a later sibling operand contains a call, because the call could
 *     change what the place holds before the consuming statement runs.
 *   - After a `return`, `break` or `continue`, building continues in a fresh block that nothing jumps to; blocks that
 *     are unreachable from the entry are removed at the end, so they never reach the dump.
 *   - `&&` and `||` become branches that write a bool temporary; `for` keeps its step in a block of its own, which
 *     `continue` jumps to.
 */

module;

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

module fool.mir;

namespace fool::mir {

namespace {

using HirExpr = hir::Expr;
using HirExprPtr = std::unique_ptr<hir::Expr>;
using HirStmt = hir::Stmt;

/// True when evaluating the expression can run a call.
bool has_call(const HirExpr& e) {
    if (e.m_kind == hir::ExprKind::Call || e.m_kind == hir::ExprKind::CallValue || e.m_kind == hir::ExprKind::Match) return true;   // a match runs arbitrary arms
    for (const HirExprPtr& operand : e.m_operands) {
        if (has_call(*operand)) return true;
    }
    return false;
}

class Builder {
    // 1. Member variables
    const hir::Module& m_hir;
    const hir::Function& m_source;
    Function m_fn;
    BlockId m_cur{0};

    struct Loop {
        BlockId m_continue{NO_BLOCK};
        BlockId m_break{NO_BLOCK};
    };
    std::vector<Loop> m_loops;

public:
    // 2. Constructors
    Builder(const hir::Module& module, const hir::Function& source) : m_hir(module), m_source(source) {}

    // 3. Member functions
    Function build() {
        m_fn.m_name = m_source.m_name;
        m_fn.m_decl = m_source.m_decl;
        m_fn.m_inline = m_source.m_inline;
        m_fn.m_is_instance = m_source.m_is_instance;
        m_fn.m_is_private_copy = m_source.m_is_private_copy;
        m_fn.m_is_lambda = m_source.m_is_lambda;
        m_fn.m_param_count = m_source.m_param_count;
        m_fn.m_noalias = m_source.m_noalias;
        m_fn.m_ctor_self = m_source.m_ctor_self;
        m_fn.m_return = m_source.m_return;
        m_fn.m_lowered = true;
        for (const hir::Local& local : m_source.m_locals) {
            Local copy;
            copy.m_name = local.m_name;
            copy.m_type = local.m_type;
            copy.m_mutable = local.m_mutable;
            copy.m_is_param = local.m_is_param;
            copy.m_capture = local.m_capture;
            m_fn.m_locals.push_back(copy);
        }
        BlockId dispatch = NO_BLOCK;
        if (m_source.m_async) {
            m_fn.m_async = true;
            m_fn.m_cx = m_source.m_cx;
            m_fn.m_state = m_source.m_state;
            m_fn.m_return = m_source.m_poll;
            dispatch = new_block();   // block 0: filled in at the end, once every suspension point is known
        }
        m_cur = new_block();
        const BlockId start = m_cur;
        lower_block(m_source.m_body);
        if (!m_fn.m_blocks[m_cur].m_terminated) {
            if (m_source.m_async && m_hir.m_types.get(m_source.m_return).m_kind == hir::TypeKind::Void) {
                finish_async(std::nullopt, m_source.m_decl != nullptr ? m_source.m_decl->m_span : SourceSpan{});
            } else {
                Terminator end;
                if (m_hir.m_types.get(m_source.m_return).m_kind == hir::TypeKind::Void) {
                    end.m_kind = TerminatorKind::Return;
                } else {
                    end.m_kind = TerminatorKind::Unreachable;   // the checker proved every path returns
                }
                terminate(std::move(end));
            }
        }
        if (m_source.m_async) {
            build_dispatch(dispatch, start);
            mark_frame_locals(start);   // before pruning: it renumbers the blocks the analysis starts from
        }
        prune_unreachable();
        return std::move(m_fn);
    }

private:
    // ---- blocks and temporaries ----------------------------------------------------------------

    BlockId new_block() {
        m_fn.m_blocks.emplace_back();
        return static_cast<BlockId>(m_fn.m_blocks.size() - 1);
    }

    void terminate(Terminator terminator) {
        Block& block = m_fn.m_blocks[m_cur];
        block.m_terminator = std::move(terminator);
        block.m_terminated = true;
    }

    void jump(BlockId target) {
        Terminator go;
        go.m_kind = TerminatorKind::Goto;
        go.m_target = target;
        terminate(std::move(go));
    }

    void branch(Operand condition, BlockId yes, BlockId no, SourceSpan span) {
        Terminator split;
        split.m_kind = TerminatorKind::Branch;
        split.m_span = span;
        split.m_value = std::move(condition);
        split.m_target = yes;
        split.m_else = no;
        terminate(std::move(split));
    }

    void emit(Statement statement) { m_fn.m_blocks[m_cur].m_statements.push_back(std::move(statement)); }

    LocalId temp(TypeId type) {
        Local local;
        local.m_type = type;
        m_fn.m_locals.push_back(local);
        return static_cast<LocalId>(m_fn.m_locals.size() - 1);
    }

    // ---- places and operands -------------------------------------------------------------------

    Place local_place(LocalId id) const {
        Place place;
        place.m_local = id;
        place.m_base_type = m_fn.m_locals[id].m_type;
        return place;
    }

    static Operand read(Place place) {
        Operand operand;
        operand.m_kind = OperandKind::Read;
        operand.m_type = place.type();
        operand.m_place = std::move(place);
        return operand;
    }

    static Operand unit(TypeId type) {
        Operand operand;
        operand.m_kind = OperandKind::Unit;
        operand.m_type = type;
        return operand;
    }

    void assign(Place place, Rvalue value, SourceSpan span) {
        Statement statement;
        statement.m_kind = StatementKind::Assign;
        statement.m_span = span;
        statement.m_place = std::move(place);
        statement.m_value = std::move(value);
        emit(std::move(statement));
    }

    static Rvalue use(Operand operand) {
        Rvalue value;
        value.m_kind = RvalueKind::Use;
        value.m_type = operand.m_type;
        value.m_operands.push_back(std::move(operand));
        return value;
    }

    /// Copies the operand into a fresh temporary (so that later statements cannot change it).
    Operand spill(Operand operand, SourceSpan span) {
        const TypeId type = operand.m_type;
        const LocalId slot = temp(type);
        assign(local_place(slot), use(std::move(operand)), span);
        return read(local_place(slot));
    }

    Operand spill_rvalue(Rvalue value, SourceSpan span) {
        const TypeId type = value.m_type;
        const LocalId slot = temp(type);
        assign(local_place(slot), std::move(value), span);
        return read(local_place(slot));
    }

    /// The place an operand reads; a constant gets a temporary first.
    Place place_from(Operand operand, SourceSpan span) {
        if (operand.m_kind == OperandKind::Read) return std::move(operand.m_place);
        Operand slot = spill(std::move(operand), span);
        return std::move(slot.m_place);
    }

    /// A local that holds the operand's value, for an `Index` projection.
    LocalId index_local(Operand operand, SourceSpan span) {
        if (operand.m_kind == OperandKind::Read && operand.m_place.m_projections.empty() && !operand.m_place.is_global()) {
            return operand.m_place.m_local;
        }
        Operand slot = spill(std::move(operand), span);
        return slot.m_place.m_local;
    }

    Place place_of(const HirExpr& e) {
        switch (e.m_kind) {
            case hir::ExprKind::Local: return local_place(e.m_local);
            case hir::ExprKind::Global: {
                Place place;
                place.m_global = e.m_name;
                place.m_base_type = e.m_type;
                return place;
            }
            case hir::ExprKind::Field: {
                Place place = place_of(*e.m_operands[0]);
                Projection projection;
                projection.m_kind = ProjectionKind::Field;
                projection.m_type = e.m_type;
                projection.m_index = e.m_index;
                projection.m_name = e.m_name;
                place.m_projections.push_back(projection);
                return place;
            }
            case hir::ExprKind::Deref: {
                Place place = place_from(lower_value(*e.m_operands[0]), e.m_span);
                Projection projection;
                projection.m_kind = ProjectionKind::Deref;
                projection.m_type = e.m_type;
                place.m_projections.push_back(projection);
                return place;
            }
            case hir::ExprKind::Unwrap: {
                // the value where the optional keeps it, not a copy: `opt.method()` and `opt.field = x` reach the optional itself
                Place place = place_of(*e.m_operands[0]);
                Projection projection;
                projection.m_kind = ProjectionKind::Unwrap;
                projection.m_type = e.m_type;
                projection.m_must = e.m_index == 1;   // `opt!`: checked where the place is reached
                projection.m_span = e.m_span;
                place.m_projections.push_back(projection);
                return place;
            }
            case hir::ExprKind::Index: {
                if (m_hir.m_types.get(e.m_operands[0]->m_type).m_kind == hir::TypeKind::Array) {
                    // an element of the array itself (not a copy of it): `a[i] = x` writes into `a`
                    const hir::Expr& at = *e.m_operands[1];
                    Place place = place_of(*e.m_operands[0]);
                    Operand index = lower_value(at);
                    Projection projection;
                    projection.m_kind = ProjectionKind::Element;
                    projection.m_type = e.m_type;
                    projection.m_index = static_cast<size_t>(m_hir.m_types.get(e.m_operands[0]->m_type).m_length);
                    // a constant index was checked against the length while lowering
                    const hir::Expr* constant = &at;
                    while (constant->m_kind == hir::ExprKind::Cast && !constant->m_operands.empty()) constant = constant->m_operands[0].get();
                    projection.m_checked = constant->m_kind != hir::ExprKind::IntLit;
                    projection.m_span = at.m_span;
                    projection.m_local = index_local(std::move(index), e.m_span);
                    place.m_projections.push_back(projection);
                    return place;
                }
                Operand pointer = lower_value(*e.m_operands[0]);
                if (has_call(*e.m_operands[1]) && needs_copy(pointer)) pointer = spill(std::move(pointer), e.m_span);
                Operand index = lower_value(*e.m_operands[1]);
                Place place = place_from(std::move(pointer), e.m_span);
                Projection projection;
                projection.m_kind = ProjectionKind::Index;
                projection.m_type = e.m_type;
                projection.m_local = index_local(std::move(index), e.m_span);
                place.m_projections.push_back(projection);
                return place;
            }
            default: return place_from(lower_value(e), e.m_span);
        }
    }

    // ---- expressions ---------------------------------------------------------------------------

    /// A read of a variable or memory can be changed by a later call; a temporary is written once and never changes.
    bool needs_copy(const Operand& operand) const {
        if (operand.m_kind != OperandKind::Read) return false;
        const Place& place = operand.m_place;
        const bool temporary = !place.is_global() && place.m_projections.empty() && place.m_local >= m_source.m_locals.size();
        return !temporary;
    }

    /// Lowers operands left to right; a place read is copied out when a later operand calls something.
    std::vector<Operand> lower_operands(const std::vector<HirExprPtr>& expressions) {
        std::vector<Operand> operands;
        for (size_t i = 0; i < expressions.size(); ++i) {
            Operand operand = lower_value(*expressions[i]);
            bool later_call = false;
            for (size_t j = i + 1; j < expressions.size(); ++j) later_call = later_call || has_call(*expressions[j]);
            if (later_call && needs_copy(operand)) operand = spill(std::move(operand), expressions[i]->m_span);
            operands.push_back(std::move(operand));
        }
        return operands;
    }

    Operand lower_short_circuit(const HirExpr& e) {
        const bool is_and = e.m_op == TokenKind::AmpAmp;
        const LocalId result = temp(e.m_type);
        Operand lhs = lower_value(*e.m_operands[0]);
        const BlockId rhs_block = new_block();
        const BlockId short_block = new_block();
        const BlockId join = new_block();
        branch(std::move(lhs), is_and ? rhs_block : short_block, is_and ? short_block : rhs_block, e.m_span);

        m_cur = short_block;
        Operand decided;
        decided.m_kind = OperandKind::Bool;
        decided.m_type = e.m_type;
        decided.m_int = is_and ? 0 : 1;
        assign(local_place(result), use(std::move(decided)), e.m_span);
        jump(join);

        m_cur = rhs_block;
        Operand rhs = lower_value(*e.m_operands[1]);
        assign(local_place(result), use(std::move(rhs)), e.m_span);
        jump(join);

        m_cur = join;
        return read(local_place(result));
    }

    /// Lowers an expression to the rvalue that computes it (its operands are already simple); nothing is stored yet.
    Rvalue lower_rvalue(const HirExpr& e) {
        Rvalue value;
        value.m_type = e.m_type;
        switch (e.m_kind) {
            case hir::ExprKind::Unary: {
                value.m_kind = RvalueKind::Unary;
                value.m_op = e.m_op;
                value.m_operands = lower_operands(e.m_operands);
                return value;
            }
            case hir::ExprKind::Binary: {
                if (e.m_op == TokenKind::AmpAmp || e.m_op == TokenKind::PipePipe) return use(lower_short_circuit(e));
                value.m_kind = RvalueKind::Binary;
                value.m_op = e.m_op;
                value.m_operands = lower_operands(e.m_operands);
                return value;
            }
            case hir::ExprKind::Convert: value.m_kind = RvalueKind::Convert; break;
            case hir::ExprKind::Cast:
                value.m_kind = RvalueKind::Cast;
                value.m_cast = e.m_cast;
                break;
            case hir::ExprKind::Unwrap:
                value.m_kind = RvalueKind::Unwrap;
                value.m_index = e.m_index;   // 1: `opt!`, checked
                break;
            case hir::ExprKind::Wrap: value.m_kind = RvalueKind::Wrap; break;
            case hir::ExprKind::AddrOf:
                value.m_kind = RvalueKind::AddrOf;
                value.m_place = place_of(*e.m_operands[0]);
                return value;
            case hir::ExprKind::Call:
                value.m_kind = RvalueKind::Call;
                value.m_text = e.m_text;
                value.m_callee = e.m_callee;
                value.m_op = e.m_op;   // KwAwait: the poll of an async fn's frame
                value.m_operands = lower_operands(e.m_operands);
                return value;
            case hir::ExprKind::CallValue:
                value.m_kind = RvalueKind::CallValue;
                value.m_operands = lower_operands(e.m_operands);
                return value;
            case hir::ExprKind::SimdOp:
                value.m_kind = RvalueKind::SimdOp;
                value.m_text = e.m_text;
                value.m_index = static_cast<size_t>(e.m_int);
                value.m_operands = lower_operands(e.m_operands);
                return value;
            case hir::ExprKind::SizeOf:
                value.m_kind = RvalueKind::SizeOf;
                value.m_subject = e.m_subject;
                value.m_index = e.m_index;
                return value;
            case hir::ExprKind::FuncRef:
                value.m_kind = RvalueKind::FuncRef;
                value.m_text = e.m_text;
                value.m_callee = e.m_callee;
                return value;
            case hir::ExprKind::Lambda:
                value.m_kind = RvalueKind::Closure;
                value.m_text = e.m_text;
                for (const HirExprPtr& captured : e.m_operands) value.m_captures.push_back(place_of(*captured));
                return value;
            case hir::ExprKind::ListItems:
                value.m_kind = RvalueKind::ListItems;
                value.m_operands = lower_operands(e.m_operands);
                return value;
            case hir::ExprKind::StructLit:
                value.m_kind = RvalueKind::Aggregate;
                value.m_operands = lower_operands(e.m_operands);
                return value;
            case hir::ExprKind::EnumLit:
                value.m_kind = RvalueKind::Variant;
                value.m_index = e.m_index;
                value.m_text = e.m_text;
                value.m_operands = lower_operands(e.m_operands);
                return value;
            default: return use(lower_value(e));
        }
        value.m_operands = lower_operands(e.m_operands);   // Convert, Cast, Unwrap, Wrap: one operand
        return value;
    }

    /// Lowers an expression to something a statement can name: a constant, or a read of a place.
    Operand lower_value(const HirExpr& e) {
        Operand operand;
        operand.m_type = e.m_type;
        switch (e.m_kind) {
            case hir::ExprKind::IntLit:
                operand.m_kind = OperandKind::Int;
                operand.m_int = e.m_int;
                operand.m_high = e.m_high;
                return operand;
            case hir::ExprKind::FloatLit:
                operand.m_kind = OperandKind::Float;
                operand.m_float = e.m_float;
                return operand;
            case hir::ExprKind::BoolLit:
                operand.m_kind = OperandKind::Bool;
                operand.m_int = e.m_int;
                return operand;
            case hir::ExprKind::StrLit:
                operand.m_kind = OperandKind::Str;
                operand.m_text = e.m_text;
                return operand;
            case hir::ExprKind::NullLit:
                operand.m_kind = OperandKind::Null;
                return operand;
            case hir::ExprKind::Local:
            case hir::ExprKind::Global:
            case hir::ExprKind::Field:
            case hir::ExprKind::Index:
            case hir::ExprKind::Deref: return read(place_of(e));
            case hir::ExprKind::Binary:
                if (e.m_op == TokenKind::AmpAmp || e.m_op == TokenKind::PipePipe) return lower_short_circuit(e);
                break;
            case hir::ExprKind::Match: return lower_match_value(e);
            case hir::ExprKind::Select: return lower_select_value(e);
            case hir::ExprKind::Await: return lower_await(e);
            case hir::ExprKind::Assign:
                lower_assignment(e);
                return unit(e.m_type);
            case hir::ExprKind::Call:
            case hir::ExprKind::CallValue:
                if (never(e.m_type)) {
                    lower_ending_call(e);
                    return unit(e.m_type);
                }
                if (m_hir.m_types.get(e.m_type).m_kind == hir::TypeKind::Void) {
                    evaluate(lower_rvalue(e), e.m_span);
                    return unit(e.m_type);
                }
                break;
            default: break;
        }
        return spill_rvalue(lower_rvalue(e), e.m_span);
    }

    [[nodiscard]] bool never(TypeId type) const { return m_hir.m_types.get(type).m_kind == hir::TypeKind::Never; }

    /// `@unreachable()` or a call of a function declared `-> !`: the block ends here, and whatever follows is dead code.
    void lower_ending_call(const HirExpr& e) {
        const bool written = e.m_kind == hir::ExprKind::Call && e.m_callee == nullptr && e.m_text == "@unreachable";
        if (!written) evaluate(lower_rvalue(e), e.m_span);
        Terminator end;
        end.m_kind = TerminatorKind::Unreachable;
        end.m_span = e.m_span;
        end.m_trap = written;
        terminate(std::move(end));
        m_cur = new_block();
    }

    void evaluate(Rvalue value, SourceSpan span) {
        Statement statement;
        statement.m_kind = StatementKind::Eval;
        statement.m_span = span;
        statement.m_value = std::move(value);
        emit(std::move(statement));
    }

    /// `place = value`: the value is evaluated first, then the place (as in the HIR).
    void lower_assignment(const HirExpr& e) {
        const HirExpr& target = *e.m_operands[0];
        const HirExpr& source = *e.m_operands[1];
        // A call while computing the place would run before a not-yet-stored value is read: store the value first.
        Rvalue value = has_call(target) ? use(lower_value(source)) : lower_rvalue(source);
        Place place = place_of(target);
        assign(std::move(place), std::move(value), e.m_span);
    }

    /// An expression statement: evaluated for its effects only.
    void lower_effect(const HirExpr& e) {
        if (e.m_kind == hir::ExprKind::Assign) {
            lower_assignment(e);
        } else if (never(e.m_type)) {
            (void)lower_value(e);
        } else if (e.m_kind == hir::ExprKind::Call || e.m_kind == hir::ExprKind::CallValue) {
            evaluate(lower_rvalue(e), e.m_span);
        } else {
            (void)lower_value(e);
        }
    }

    // ---- async ---------------------------------------------------------------------------------

    std::vector<BlockId> m_resume;   ///< m_resume[k - 1]: where the poll goes on when the state is k
    std::vector<BlockId> m_cancel;   ///< m_cancel[k]: what dropping the frame in state k runs (0: before the first poll)

    std::vector<BlockId> m_suspends; ///< the blocks that return Poll::Pending

    static constexpr uint32_t CANCELLING = 0x80000000u;

    // ---- which locals an async fn keeps in its frame ----------------------------------------------------------------------------

    static void place_uses(const Place& place, std::vector<LocalId>& out) {
        if (place.m_local != NO_LOCAL) out.push_back(place.m_local);
        for (const Projection& projection : place.m_projections) {
            if (projection.m_local != NO_LOCAL) out.push_back(projection.m_local);
        }
    }
    static void operand_uses(const Operand& operand, std::vector<LocalId>& out) {
        if (operand.m_kind == OperandKind::Read) place_uses(operand.m_place, out);
    }
    static void rvalue_uses(const Rvalue& value, std::vector<LocalId>& out) {
        for (const Operand& operand : value.m_operands) operand_uses(operand, out);
        if (value.m_kind == RvalueKind::AddrOf) place_uses(value.m_place, out);
        for (const Place& capture : value.m_captures) place_uses(capture, out);
    }
    [[nodiscard]] static std::vector<BlockId> successors(const Block& block) {
        const Terminator& t = block.m_terminator;
        std::vector<BlockId> out;
        switch (t.m_kind) {
            case TerminatorKind::Goto: out.push_back(t.m_target); break;
            case TerminatorKind::Branch: out = {t.m_target, t.m_else}; break;
            case TerminatorKind::Switch:
                for (const SwitchCase& c : t.m_cases) out.push_back(c.m_target);
                if (t.m_else != NO_BLOCK) out.push_back(t.m_else);
                break;
            default: break;
        }
        return out;
    }

    /// A local is kept in the frame when its value must survive a suspension: it is live where a poll comes back in (the start of
    /// the body, where the parameters arrive; each resume point; each cancel path), or its address was taken where a suspension can
    /// still follow (the pointer may be used after it: a buffer given to a read in flight). Everything else lives on the poll's stack.
    void mark_frame_locals(BlockId start) {
        const size_t blocks = m_fn.m_blocks.size();
        const size_t locals = m_fn.m_locals.size();
        std::vector<std::vector<bool>> live_in(blocks, std::vector<bool>(locals, false));
        std::vector<LocalId> uses;
        for (bool changed = true; changed;) {
            changed = false;
            for (size_t b = blocks; b-- > 0;) {
                const Block& block = m_fn.m_blocks[b];
                std::vector<bool> live(locals, false);
                for (const BlockId next : successors(block)) {
                    for (size_t l = 0; l < locals; ++l) live[l] = live[l] || live_in[next][l];
                }
                uses.clear();
                if (block.m_terminator.m_kind != TerminatorKind::Goto) operand_uses(block.m_terminator.m_value, uses);
                for (const LocalId id : uses) live[id] = true;
                for (auto it = block.m_statements.rbegin(); it != block.m_statements.rend(); ++it) {
                    // a whole local written: its earlier value is dead here; a part written (a field): the rest is still needed
                    if (it->m_kind == StatementKind::Assign && it->m_place.m_local != NO_LOCAL) {
                        if (it->m_place.m_projections.empty()) live[it->m_place.m_local] = false;
                        uses.clear();
                        place_uses(it->m_place, uses);
                        if (it->m_place.m_projections.empty()) uses.erase(uses.begin());
                        for (const LocalId id : uses) live[id] = true;
                    }
                    uses.clear();
                    rvalue_uses(it->m_value, uses);
                    for (const LocalId id : uses) live[id] = true;
                }
                if (live != live_in[b]) {
                    live_in[b] = std::move(live);
                    changed = true;
                }
            }
        }
        std::vector<bool> in_frame(locals, false);
        auto keep_live_at = [&](BlockId b) {
            for (size_t l = 0; l < locals; ++l) in_frame[l] = in_frame[l] || live_in[b][l];
        };
        keep_live_at(start);
        for (const BlockId b : m_resume) keep_live_at(b);
        for (const BlockId b : m_cancel) keep_live_at(b);
        // blocks from which a suspension can be reached
        std::vector<bool> reaches(blocks, false);
        for (const BlockId b : m_suspends) reaches[b] = true;
        for (bool changed = true; changed;) {
            changed = false;
            for (size_t b = 0; b < blocks; ++b) {
                if (reaches[b]) continue;
                for (const BlockId next : successors(m_fn.m_blocks[b])) {
                    if (reaches[next]) {
                        reaches[b] = true;
                        changed = true;
                        break;
                    }
                }
            }
        }
        for (size_t b = 0; b < blocks; ++b) {
            if (!reaches[b]) continue;
            for (const Statement& statement : m_fn.m_blocks[b].m_statements) {
                if (statement.m_value.m_kind == RvalueKind::AddrOf && statement.m_value.m_place.m_local != NO_LOCAL) {
                    in_frame[statement.m_value.m_place.m_local] = true;
                }
                for (const Place& capture : statement.m_value.m_captures) {
                    if (capture.m_local != NO_LOCAL) in_frame[capture.m_local] = true;
                }
            }
        }
        if (m_fn.m_state != NO_LOCAL) in_frame[m_fn.m_state] = true;
        if (m_fn.m_cx != NO_LOCAL) in_frame[m_fn.m_cx] = false;   // the context is new each poll: a stack slot
        m_fn.m_in_frame = std::move(in_frame);
    }   ///< set in the state by the frame's drop function, which then polls once

    /// A cancel path: the drops, then the frame is finished.
    BlockId cancel_block(const std::vector<HirStmt>& drops, SourceSpan span) {
        const BlockId saved = m_cur;
        const BlockId block = new_block();
        m_cur = block;
        lower_block(drops);
        leave_poll(0xFFFFFFFFu, true, std::nullopt, span);
        m_cur = saved;
        return block;
    }

    [[nodiscard]] Operand state_value(uint32_t state) const {
        Operand operand;
        operand.m_kind = OperandKind::Int;
        operand.m_type = m_fn.m_locals[m_fn.m_state].m_type;
        operand.m_int = state;
        return operand;
    }

    /// Ends this poll with `Poll::Ready(value)` (or `Poll::Pending` when `pending`), after recording the state to come back to.
    void leave_poll(uint32_t state, bool pending, std::optional<Operand> value, SourceSpan span) {
        assign(local_place(m_fn.m_state), use(state_value(state)), span);
        Rvalue result;
        result.m_kind = RvalueKind::Variant;
        result.m_type = m_fn.m_return;
        result.m_index = pending ? m_source.m_pending : m_source.m_ready;
        result.m_text = pending ? "Poll::Pending" : "Poll::Ready";
        if (!pending) {
            if (!value) {   // a future that gives nothing is ready with `()`
                Rvalue unit_value;
                unit_value.m_kind = RvalueKind::Aggregate;
                unit_value.m_type = m_source.m_unit;
                value = spill_rvalue(std::move(unit_value), span);
            }
            result.m_operands.push_back(std::move(*value));
        }
        Terminator done;
        done.m_kind = TerminatorKind::Return;
        done.m_span = span;
        done.m_value = spill_rvalue(std::move(result), span);
        done.m_has_value = true;
        terminate(std::move(done));
    }

    void finish_async(std::optional<Operand> value, SourceSpan span) { leave_poll(0xFFFFFFFFu, false, std::move(value), span); }

    /// `await f`: the future moves into its hidden variable; then poll it, and while it is pending, return Pending and come back to
    /// the poll on the next call.
    Operand lower_await(const HirExpr& e) {
        assign(local_place(e.m_local), lower_rvalue(*e.m_operands[0]), e.m_span);
        const BlockId poll = new_block();
        jump(poll);
        m_cur = poll;
        const Operand result = spill_rvalue(lower_rvalue(*e.m_operands[1]), e.m_span);
        const BlockId ready = new_block();
        const BlockId pending = new_block();
        Terminator pick;
        pick.m_kind = TerminatorKind::Switch;
        pick.m_span = e.m_span;
        pick.m_value = result;
        pick.m_cases.push_back(SwitchCase{e.m_index, ready});
        pick.m_else = pending;
        terminate(std::move(pick));
        m_cur = pending;
        m_suspends.push_back(pending);
        m_resume.push_back(poll);
        m_cancel.push_back(cancel_block(e.m_cancel, e.m_span));
        leave_poll(static_cast<uint32_t>(m_resume.size()), true, std::nullopt, e.m_span);
        m_cur = ready;
        if (m_hir.m_types.get(e.m_type).m_kind == hir::TypeKind::Void) {
            lower_block(e.m_finish);
            return unit(e.m_type);
        }
        Place payload = result.m_place;
        Projection projection;
        projection.m_kind = ProjectionKind::Payload;
        projection.m_type = e.m_type;
        projection.m_variant = e.m_index;
        projection.m_index = 0;
        payload.m_projections.push_back(projection);
        const Operand value = spill(read(std::move(payload)), e.m_span);
        lower_block(e.m_finish);   // the future is done: drop what is left of it
        return value;
    }

    /// Block 0 of a poll: state 0 starts the body, state k goes on after the k-th suspension, anything else (finished) traps.
    /// Block 0 of the poll: one switch on the state, to the start of the body, a resume point, or a cancel path (the state with
    /// the high bit set); any other state is a poll after the end.
    void build_dispatch(BlockId dispatch, BlockId start) {
        m_cur = dispatch;
        m_cancel.insert(m_cancel.begin(), cancel_block(m_source.m_cancel_start, {}));
        const BlockId finished = new_block();
        Terminator pick;
        pick.m_kind = TerminatorKind::Switch;   // on an integer: m_variant of each case is the value
        pick.m_value = read(local_place(m_fn.m_state));
        for (uint32_t state = 0; state <= m_resume.size(); ++state) {
            pick.m_cases.push_back(SwitchCase{state, state == 0 ? start : m_resume[state - 1]});
            pick.m_cases.push_back(SwitchCase{state | CANCELLING, m_cancel[state]});
        }
        pick.m_else = finished;
        terminate(std::move(pick));
        m_cur = finished;
        Terminator trap;
        trap.m_kind = TerminatorKind::Unreachable;
        trap.m_trap = true;   // polled again after it finished
        terminate(std::move(trap));
    }

    // ---- statements ----------------------------------------------------------------------------

    void lower_block(const std::vector<HirStmt>& body) {
        for (const HirStmt& stmt : body) lower_statement(stmt);
    }

    void lower_statement(const HirStmt& s) {
        switch (s.m_kind) {
            case hir::StmtKind::Let:
                if (s.m_expr) {
                    Rvalue value = lower_rvalue(*s.m_expr);
                    assign(local_place(s.m_local), std::move(value), s.m_span);
                }
                break;
            case hir::StmtKind::Expr: lower_effect(*s.m_expr); break;
            case hir::StmtKind::Return: {
                if (m_source.m_async) {
                    std::optional<Operand> value;
                    if (s.m_expr) value = lower_value(*s.m_expr);
                    finish_async(std::move(value), s.m_span);
                    m_cur = new_block();
                    break;
                }
                Terminator done;
                done.m_kind = TerminatorKind::Return;
                done.m_span = s.m_span;
                if (s.m_expr) {
                    done.m_value = lower_value(*s.m_expr);
                    done.m_has_value = true;
                }
                terminate(std::move(done));
                m_cur = new_block();   // whatever follows is dead code
                break;
            }
            case hir::StmtKind::If: {
                Operand condition = lower_value(*s.m_expr);
                const BlockId then_block = new_block();
                const BlockId else_block = s.m_else.empty() ? NO_BLOCK : new_block();
                const BlockId join = new_block();
                branch(std::move(condition), then_block, s.m_else.empty() ? join : else_block, s.m_span);
                m_cur = then_block;
                lower_block(s.m_body);
                jump(join);
                if (!s.m_else.empty()) {
                    m_cur = else_block;
                    lower_block(s.m_else);
                    jump(join);
                }
                m_cur = join;
                break;
            }
            case hir::StmtKind::While: {
                const BlockId header = new_block();
                const BlockId body = new_block();
                const BlockId exit = new_block();
                jump(header);
                m_cur = header;
                Operand condition = lower_value(*s.m_expr);
                branch(std::move(condition), body, exit, s.m_span);
                m_loops.push_back({header, exit});
                m_cur = body;
                lower_block(s.m_body);
                jump(header);
                m_loops.pop_back();
                m_cur = exit;
                break;
            }
            case hir::StmtKind::For: {
                const BlockId header = new_block();
                const BlockId body = new_block();
                const BlockId latch = new_block();   // the step: `continue` lands here
                const BlockId exit = new_block();
                jump(header);
                m_cur = header;
                if (s.m_expr) {
                    Operand condition = lower_value(*s.m_expr);
                    branch(std::move(condition), body, exit, s.m_span);
                } else {
                    jump(body);
                }
                m_loops.push_back({latch, exit});
                m_cur = body;
                lower_block(s.m_body);
                jump(latch);
                m_loops.pop_back();
                m_cur = latch;
                if (s.m_step) lower_effect(*s.m_step);
                jump(header);
                m_cur = exit;
                break;
            }
            case hir::StmtKind::Break:
                jump(m_loops.back().m_break);
                m_cur = new_block();
                break;
            case hir::StmtKind::Continue:
                jump(m_loops.back().m_continue);
                m_cur = new_block();
                break;
            case hir::StmtKind::Block: lower_block(s.m_body); break;
            case hir::StmtKind::Match: lower_match(s); break;
        }
    }

    /// Ends the current block with a switch on the variant held in `subject` and returns the block of every arm. A `_`
    /// arm is the fallback; without one the fallback is an unreachable block (the checker proved the arms cover every variant).
    std::vector<BlockId> switch_on_variant(const Operand& subject, const std::vector<hir::MatchCase>& arms, SourceSpan span) {
        std::vector<BlockId> arm_blocks;
        Terminator pick;
        pick.m_kind = TerminatorKind::Switch;
        pick.m_span = span;
        pick.m_value = subject;
        BlockId fallback = NO_BLOCK;
        for (const hir::MatchCase& arm : arms) {
            const BlockId block = new_block();
            arm_blocks.push_back(block);
            if (arm.m_wildcard) {
                if (fallback == NO_BLOCK) fallback = block;
            } else {
                bool seen = false;
                for (const SwitchCase& earlier : pick.m_cases) seen = seen || earlier.m_variant == arm.m_variant;
                if (!seen) pick.m_cases.push_back({arm.m_variant, block});
                for (const size_t other : arm.m_also) pick.m_cases.push_back({other, block});
            }
        }
        if (fallback == NO_BLOCK) {   // nothing else can arrive
            fallback = new_block();
            Block& dead = m_fn.m_blocks[fallback];
            dead.m_terminator.m_kind = TerminatorKind::Unreachable;
            dead.m_terminated = true;
        }
        pick.m_else = fallback;
        terminate(std::move(pick));
        return arm_blocks;
    }

    /// At the start of an arm: copies the payload values the pattern names out of the matched value into their locals.
    void bind_payload(const Place& held, const hir::EnumInfo* info, const hir::MatchCase& arm, bool by_address = false) {
        for (size_t slot = 0; slot < arm.m_bindings.size(); ++slot) {
            if (arm.m_bindings[slot] == hir::NO_LOCAL) continue;
            Place payload = held;
            Projection projection;
            projection.m_kind = ProjectionKind::Payload;
            projection.m_type = info->m_variants[arm.m_variant].m_payload[slot];
            projection.m_variant = arm.m_variant;
            projection.m_index = slot;
            payload.m_projections.push_back(projection);
            if (by_address) {
                Rvalue address;   // an inspecting match: the binding refers to the payload, which stays in the value
                address.m_kind = RvalueKind::AddrOf;
                address.m_type = m_fn.m_locals[arm.m_bindings[slot]].m_type;
                address.m_place = std::move(payload);
                assign(local_place(arm.m_bindings[slot]), std::move(address), arm.m_span);
                continue;
            }
            assign(local_place(arm.m_bindings[slot]), use(read(std::move(payload))), arm.m_span);
        }
    }

    /// `match`: the value is copied into a temporary, a switch picks the arm by variant, and an arm that names payload
    /// values copies them out of the temporary into its locals before its body runs.
    void lower_match(const HirStmt& s) {
        // An inspecting match looks at its subject where it is: its arms bind the addresses of the payload values.
        Operand subject = s.m_inspect ? read(place_of(*s.m_expr)) : spill(lower_value(*s.m_expr), s.m_span);
        const Place held = s.m_inspect ? place_of(*s.m_expr) : subject.m_place;
        const hir::Type& enum_type = m_hir.m_types.get(subject.m_type);
        const hir::EnumInfo* info = m_hir.find_enum(enum_type);

        const BlockId join = new_block();
        const std::vector<BlockId> arm_blocks = switch_on_variant(subject, s.m_arms, s.m_span);
        for (size_t i = 0; i < s.m_arms.size(); ++i) {
            m_cur = arm_blocks[i];
            bind_payload(held, info, s.m_arms[i], s.m_inspect);
            lower_block(s.m_arms[i].m_body);
            jump(join);
        }
        m_cur = join;
    }

    /// `match` as a value: like the statement, but each arm stores its value in one result temporary before the join.
    /// `c ? a : b`: a branch on the condition, each side stored into one temporary, which the join reads.
    Operand lower_select_value(const HirExpr& e) {
        const LocalId result = temp(e.m_type);
        Operand test = lower_value(*e.m_operands[0]);
        const BlockId yes = new_block();
        const BlockId no = new_block();
        const BlockId join = new_block();
        branch(std::move(test), yes, no, e.m_span);
        for (size_t i = 1; i <= 2; ++i) {
            m_cur = i == 1 ? yes : no;
            const HirExpr& side = *e.m_operands[i];
            Operand value = lower_value(side);
            if (never(side.m_type)) continue;   // that side ended: nothing arrives at the join from it
            assign(local_place(result), use(std::move(value)), side.m_span);
            jump(join);
        }
        m_cur = join;
        return read(local_place(result));
    }

    Operand lower_match_value(const HirExpr& e) {
        const HirExpr& subject_expr = *e.m_operands[0];
        Operand subject = spill(lower_value(subject_expr), e.m_span);
        const Place held = subject.m_place;
        const hir::EnumInfo* info = m_hir.find_enum(m_hir.m_types.get(subject.m_type));
        const bool is_void = m_hir.m_types.get(e.m_type).m_kind == hir::TypeKind::Void;
        const LocalId result = is_void ? NO_LOCAL : temp(e.m_type);

        const BlockId join = new_block();
        const std::vector<BlockId> arm_blocks = switch_on_variant(subject, e.m_arms, e.m_span);
        for (size_t i = 0; i < e.m_arms.size(); ++i) {
            const hir::MatchCase& arm = e.m_arms[i];
            m_cur = arm_blocks[i];
            bind_payload(held, info, arm);
            Operand value = lower_value(*arm.m_value);
            if (never(arm.m_value->m_type)) continue;   // the arm ended: nothing arrives at the join from it
            if (!is_void) assign(local_place(result), use(std::move(value)), arm.m_span);
            jump(join);
        }
        m_cur = join;
        return is_void ? unit(e.m_type) : read(local_place(result));
    }

    // ---- cleanup -------------------------------------------------------------------------------

    /// Removes blocks the entry cannot reach (the dead code after `return` / `break` / `continue`) and renumbers.
    void prune_unreachable() {
        const size_t count = m_fn.m_blocks.size();
        std::vector<bool> reached(count, false);
        std::vector<BlockId> work{0};
        reached[0] = true;
        while (!work.empty()) {
            const BlockId id = work.back();
            work.pop_back();
            const Terminator& end = m_fn.m_blocks[id].m_terminator;
            std::vector<BlockId> targets;
            if (end.m_kind == TerminatorKind::Goto || end.m_kind == TerminatorKind::Branch) targets.push_back(end.m_target);
            if (end.m_kind == TerminatorKind::Branch || end.m_kind == TerminatorKind::Switch) targets.push_back(end.m_else);
            for (const SwitchCase& arm : end.m_cases) targets.push_back(arm.m_target);
            for (const BlockId target : targets) {
                if (target != NO_BLOCK && !reached[target]) {
                    reached[target] = true;
                    work.push_back(target);
                }
            }
        }
        std::vector<BlockId> renumbered(count, NO_BLOCK);
        std::vector<Block> kept;
        for (size_t i = 0; i < count; ++i) {
            if (!reached[i]) continue;
            renumbered[i] = static_cast<BlockId>(kept.size());
            kept.push_back(std::move(m_fn.m_blocks[i]));
        }
        for (Block& block : kept) {
            Terminator& end = block.m_terminator;
            if (end.m_kind == TerminatorKind::Goto || end.m_kind == TerminatorKind::Branch) end.m_target = renumbered[end.m_target];
            if (end.m_kind == TerminatorKind::Branch || end.m_kind == TerminatorKind::Switch) end.m_else = renumbered[end.m_else];
            for (SwitchCase& arm : end.m_cases) arm.m_target = renumbered[arm.m_target];
        }
        m_fn.m_blocks = std::move(kept);
    }
};

} // namespace

size_t Module::lowered_count() const {
    size_t count = 0;
    for (const Function& fn : m_functions) count += fn.m_lowered ? 1 : 0;
    return count;
}

const hir::EnumInfo* Module::find_enum(SymbolID name, SymbolID module) const {
    for (const hir::EnumInfo& info : m_enums) {
        if (info.m_name == name && hir::same_module(info.m_decl, module)) return &info;
    }
    return nullptr;
}

const hir::ClassInfo* Module::find_class(SymbolID name, SymbolID module) const {
    for (const hir::ClassInfo& info : m_classes) {
        if (info.m_name == name && hir::same_module(info.m_decl, module)) return &info;
    }
    return nullptr;
}

Module lower(const hir::Module& module) {
    Module out;
    out.m_types = module.m_types;
    out.m_enums = module.m_enums;
    out.m_classes = module.m_classes;
    out.m_globals = module.m_globals;
    for (const hir::Function& source : module.m_functions) {
        if (source.m_is_template) {
            ++out.m_templates;
            continue;
        }
        if (!source.m_lowered) {
            Function skipped;
            skipped.m_name = source.m_name;
            skipped.m_decl = source.m_decl;
            skipped.m_reason = source.m_reason;
            skipped.m_reason_code = source.m_reason_code;
            skipped.m_reason_span = source.m_reason_span;
            out.m_functions.push_back(std::move(skipped));
            continue;
        }
        Function built = Builder(module, source).build();
        out.m_functions.push_back(std::move(built));
    }
    return out;
}

} // namespace fool::mir
