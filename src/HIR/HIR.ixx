//
// Created by jmbab on 05-11-2026.
//

/**
 * @file HIR.ixx
 * @brief Module fool.hir: the HIR types and passes (partition :core, HIRCore.ixx) and the AST -> HIR lowering (partition
 *        :lowerer, Lowerer.ixx, which exports nothing: callers use `lower_module`).
 */

export module fool.hir;

export import :core;
export import :lowerer;

// Not exported: what the implementation units (`module fool.hir;`) use. Clang 19 does not make the imports of the
// partitions visible to them, only those of this primary interface.
import fool.common;
import fool.lexer;
import fool.ast;
import fool.sema;
