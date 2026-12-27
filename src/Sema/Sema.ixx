//
// Created by jmbab on 05-11-2026.
//

/**
 * @file Sema.ixx
 * @brief Module fool.sema, the semantic passes: compile-time evaluation, Pass 0 target pruning / symbol collection and
 *        Pass 2 type checking. Each part is a partition; this unit re-exports them. Pass 1, the module graph, is
 *        `fool.modgraph` (Module/ModuleGraph.ixx).
 */

export module fool.sema;

export import :base;
export import :const_eval;
export import :format_pattern;
export import :symbols;
export import :checker;

// Not exported: what the implementation units (`module fool.sema;`) use. Clang 19 does not make the imports of the
// partitions visible to them, only those of this primary interface.
import fool.common;
import fool.diagnostics;
import fool.lexer;
import fool.ast;
import fool.macros;
