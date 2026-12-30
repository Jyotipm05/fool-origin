# Macros in Fool: design

*Status: **step B (declarative macros) is implemented**; procedural macros (steps C to F) are still a proposal. The section "What step B
does today" below says exactly what runs and where it differs from the proposal. The rest records what C++, Rust and Jai teach us,
the syntax Fool uses, how the compiler expands it, and the order in which it is built. Open questions are collected at the end.*

Fool has no debugger yet, so the first design constraint is that **a macro must never be a black box**: every expansion can be
printed, every token of the output knows where it came from, and every error names the macro call that caused it.

---

## What step B does today

Declarative macros work on **tokens, before the file is parsed for good**. Nothing after the parser knows that macros exist.

1. A file that mentions `macro` or a `$name(` call is lexed once and parsed a first time with the calls skipped (they are balanced
   token groups: `$name(...)`) and the definitions recorded. That parse exists to read the file's `#import`s; its errors are not shown.
2. After `resolve_imports`, each such file gets its scope: its own macros, the `pub` macros of the other files of its modules, and the
   `pub` macros of the modules it imports (a selective import `#import {swap} from lib;` names macros like anything else).
3. `MacroExpander` (`src/Macro/`) walks the tokens. For each call it expands the calls in the arguments, splits and binds the
   arguments (`name = value`, defaults, lists), checks each fragment against its kind with the real parser (`Parser::fits_fragment`),
   fills the template (`$name`, `$for`, `$if`/`$else`, `$ident`, `$str`, `$error`, `$note`; names the template declares get a fresh
   suffix), and expands the result again in the scope of the file that wrote the template.
4. The new token stream (definitions removed, calls replaced) is parsed for real, and the file's AST is replaced. Syntax errors in the
   code a macro wrote are reported at the call; if a call itself failed only that error is shown.

Differences from the proposal below:

| Proposal | Step B |
| :--- | :--- |
| `$(expr)` macro-level code | **done (step C)**: a constant expression run while the macro expands; its value is written into the expansion as a literal. See "Step C" below |
| attribute macros before a declaration | **done, spelled `$[name(args)]`**: the declaration is the macro's first parameter (`target: item`); the macro only adds items or members beside it. `$serialize` stays a built-in directive (`$[serialize(...)]` is accepted too) |
| free names in a template resolve where the macro is written | **done** for functions, variables, constants and types (`Type`, `Type::member`, `Type { ... }`): looked up in the macro's module first (private ones too), else where the macro is called, with a warning. Longer paths (`ns::f`) still resolve where the macro is called |
| origin tracking of every token | tokens that came from a template carry the span of the call; tokens of an argument keep their own |
| `--expand-at`, `--emit-expanded`, `--list-macros`, `// expect-expansion:` | not yet; `foolc --expand file.fl` prints each file that uses macros after expansion (project and build mode print every such file) |
| expansion cache | files that use macros are parsed again on each run and do not use the `.flbmi` cache |
| macros in namespaces, classes or functions | macros are module-level items |
| angle brackets in arguments | `type` and `path` arguments count `<` and `>` when they split on commas; an `expr` does not (parenthesize `f<A, B>(x)`) |

Added with attribute macros and recursion:

- `$[name(args)]` or `$[name]` before a declaration (a function, class, struct, enum, `var`, ... or a member of a class). Several in a row
  each receive the declaration itself; the declaration comes first in the output, then what each macro adds, in order. The macro's first
  parameter must be `target: item` and its result `items` (at module level) or `members` (in a class or struct body).
- `$name_of(target)` is the name the declaration introduces (`fn read` gives `read`); it can also be an argument of `$ident(...)`.
- `$len(list)` is the length of a list parameter, as an integer literal.
- `$list...` writes the elements of a list separated by commas, to pass the list on to a call: `$total($rest...)`. A macro that calls itself
  with `$rest...` walks a list first-and-rest, ending with `$if rest { ... } $else { ... }`. Calls in a template that produce statements
  or items take their `;` like a call in a function body.

**Step C: constant evaluation.**

- `constx fn name(params) -> T { ... }` is an ordinary function that the compiler can also run. It is called at run time like any other
  function; in a constant expression (`constx X: u64 = fibonacci(50);`, a local `constx`, a macro's `$( ... )`) the compiler runs it.
  A `constx` initializer may call the `constx fn` declared *above* it in the module (`constx` keeps its declare-before-use rule).
- What a constant evaluation can run: parameters (also labelled and default ones), local `var`/`const` of integer, float, bool and char
  types, assignment and compound assignment, `if`/`else`, `while`, `for`, `break`, `continue`, `return`, every operator and cast the
  constant folder already knows, and calls of other `constx fn` (recursion included). Every store is checked against the declared type
  (`the value 300 of 'x' does not fit its type`), integer overflow and division by zero are errors.
- Limits: 2,000,000 steps, 200 nested calls and 384 KiB of the compiler's own stack per evaluation (whichever is hit first; the stack budget
  keeps a runaway recursion from crashing the compiler on platforms with a small main-thread stack, so the errors after it in the file are
  still reported). An error is reported at the call in the program and names the
  functions it went through and the line: `... (constant evaluation: down -> down, line 52)`.
- Not yet: strings, arrays, `Vec`, pointers, structs, methods and generic functions in a constant evaluation. These need the simulated
  memory of step D. Calling a function that is not `constx` is an error that says so.
- `$( expression )` inside a macro template: the holes in it are filled first (`$($n - 1)`), then it is evaluated and the value written
  as a literal (an integer, a float or `true`/`false`). It may use literals, operators, the `constx` constants and the `constx fn` of
  the files that define the macro and of the modules that file imports, so a `pub` macro can compute with its own helpers while its
  importer never sees them. `$if $( condition ) { ... } $else { ... }` chooses by a bool and ends a recursion by a count
  (`$if $($n > 0) { 1 + $ones($($n - 1)) } $else { 0 }`), and `$ident("slot_", $($n + 1))` builds a name from a computed number.
- Design note: the interpreter works on the syntax tree (the scalar subset above), not on MIR. The tree is what exists when constants and
  macros are expanded, before names and types are resolved, so it runs without the rest of the pipeline. The MIR interpreter with simulated
  memory stays the plan for step D, where a macro is a whole function that builds code with `Vec` and `String`.

Nested brace initializers (a matrix or a tensor of any rank in one flat buffer):

- The argument kind `nested` is braces to any depth, `{ {1, 2}, {3, 4} }`, with an expression at each innermost place (trailing commas are
  fine; `{ }` is not). The parser of the call checks the nesting recursively, so a stray `,` or a value that is not an expression is
  reported at the call.
- `$depth(x)` is the number of levels, `$dims(x)` the size of each level (`2, 3, 2`), `$count(x)` the number of values, `$flat(x)` the values
  row by row; the last two lists can be walked with `$for v in $flat(x) { ... }` and `$for n in $dims(x) { ... }`. `$for row in x { ... }`
  walks the elements of the outer braces (a nested element is itself a `nested` argument, so a macro can recurse into it). The rows must be
  the same shape: `the rows are not the same shape: element 1 is 2 but element 2 is 1`, and values may not share a level with `{ }`.
- `macro name(init: nested) -> expr for Tensor { ... }` (or `(ty: type, init: nested)`) is the initializer of the type `Tensor`:
  `var t: Tensor = { ... };` (also `const` and `constx`, with the type written) is replaced by the macro's expression with the braces as
  `init`. The macro is found like any macro (this module, or a `pub` one of a module that is imported), so the type's module ships its
  braces with it. Without such a macro the braces are a list or named
  fields, `Type { ... }` (docs/language.md, "Lists"). Braces elsewhere (assignments, arguments,
  `return`) are not read yet; write `$name({ ... })`, which any `nested` macro accepts.
- Templates cannot emit an unbalanced bracket (`$for ... { f( }`): the body of a `$for` is found by matching brackets. Build nested calls
  with a macro that calls itself (`$put(f($acc, $first), $rest...)`) as in `tests/run/macros_nested.fl`.
- Errors inside a macro *definition* (a wrong kind, a bad `for` clause, a parameter declared twice) used to disappear with the silent
  first parse; they are now reported when the file is expanded.

Tests: `tests/run/constx_fn.fl`, `tests/negative/constx_fn_errors.fl`, `tests/run/macros_const.fl`, `tests/programs/constfn` (a `pub`
macro that runs its module's `constx fn`), `tests/negative/macro_const_errors.fl`, `tests/run/macros_nested.fl`, `tests/programs/tensors` (the type and its braces from another module),
`tests/negative/macro_nested_errors.fl`, `tests/run/macros_recursion.fl` (recursion over lists, `$len`, `$name_of`, attributes at module level, stacked, and on a class
member), `tests/negative/macro_attribute_errors.fl`, `tests/run/macros.fl` (statements, expressions, hygiene, lists, optionals, defaults, named arguments, `$ident`, `$str`,
generated items, nested calls), `tests/programs/macros` (macros across modules, private macros used by a `pub` one) and
`tests/negative/macro_errors.fl` (every error).

---

## 1. What the other languages teach

### C++

| Mechanism | Strength | Weakness |
| :--- | :--- | :--- |
| Preprocessor `#define` | Everyone has it; `#if` for configuration; token pasting (`##`) can build names | Text substitution before parsing: no hygiene (captured names, double evaluation, operator precedence), one global namespace, no module scoping, errors point into the expansion, only `-E` shows what happened |
| Templates, `if constexpr`, fold expressions, concepts | Typed, zero cost, checked against the type system | An accidental language (Turing complete by accident): SFINAE, huge error messages, long compile times, and they can compute *types and values* but cannot create *names or declarations* |
| `constexpr` / `consteval` | The same language at compile time: ordinary code, ordinary functions | Only values; the sandbox rules are implicit (what is allowed in a constant expression is a long list) |
| Static reflection ([P2996](https://isocpp.org/files/papers/P2996R13.html), targeted at C++26) | Declarations become values (`^^T`) that `consteval` code can walk and splice back (`[: :]`); no separate macro language | New punctuation to learn; generation is value-based, not "write the code you want"; a `consteval` metaprogram is as opaque to a reader as any other |

Take: ordinary code at compile time (`constexpr`), reflection as data. Avoid: text substitution, metaprogramming by accident.

### Rust

| Mechanism | Strength | Weakness |
| :--- | :--- | :--- |
| `macro_rules!` (declarative) | Pattern in, template out; typed fragments (`expr`, `ident`, `ty`); hygienic for local variables; no separate crate; the standard library is built on it (`vec!`, `println!`, `assert!`) | The `$( ... ),*` repetition language is cryptic; recursion ("tt munching") for anything non-trivial; cannot build identifiers (`get_` + name) without an extra crate; only usable after its definition in textual order; errors surface at the expansion; formatters and IDEs treat it as opaque |
| Procedural macros (derive / attribute / function-like) | Full Rust on a token stream; `syn` and `quote` give a typed AST and templates; `#[derive(Serialize)]` is the model of ergonomic code generation | Must live in a separate crate that is compiled and loaded before the user crate (build time); runs unsandboxed inside the compiler (full OS access, not deterministic); errors are reported on the call site with little context; unhygienic by default (`Span::call_site`); tokens only, so no types are known; IDEs must run them out of process and cannot rely on them ([rust-analyzer's account](https://rust-analyzer.github.io/blog/2021/11/21/ides-and-macros.html)) |

Take: typed fragments, hygiene, the derive idea (code that is *added next to* a declaration, never silently rewriting other code).
Avoid: a second compilation unit for macros, a repetition syntax that needs a manual, tokens as the only API.
([Effective Rust, item 28](https://www.lurklurk.org/effective-rust/macros.html), on when macros are worth it.)

### Jai

*(From the language's public talks and primer; only the `#run` part was re-checked while writing this.)*

| Mechanism | Strength | Weakness |
| :--- | :--- | :--- |
| `#run` | Any function runs at compile time, in the same language, with "very few limitations" ([primer](https://github.com/BSVino/JaiPrimer/wiki/Metaprogramming)); a lookup table is computed by the program that needs it | No sandbox: file and network access at compile time; results depend on the machine, so builds are not reproducible and cannot be cached |
| `#insert`, `#code` | Code is a value that can be passed around and inserted | `#insert` of strings means syntax errors appear late, in generated text |
| `#expand` macros | Macros are ordinary-looking functions that work in the caller's scope | On purpose unhygienic: a macro sees the caller's names (backtick), so a call can change meaning with its surroundings |
| The compiler message loop | A build program receives every checked declaration and may add code: the strongest form of "the compiler is a library" | The meaning of a program depends on a program that is not in the program; tools cannot know what a file means without running the build |

Take: one language for both stages; the build is code; the compiler's data is available to that code.
Avoid: no sandbox, unhygienic by default, meaning that depends on an external build program.

### What this means for Fool

1. **One lexical marker.** A macro use is recognizable by its first token, without resolving any name (the rule that keeps tools
   fast). In Fool that marker is `$`.
2. **Same language, safe stage.** Procedural macros are Fool functions run by the compiler in a sandbox: no I/O, no clock, no
   environment, a step limit. Deterministic, so expansions can be cached and an IDE can run them.
3. **Typed holes, not text.** Fragments are parsed (`expr`, `type`, `ident`, ...) and a template keeps its structure; building code
   from strings is the escape hatch, not the road.
4. **Hygiene by default.** What a macro declares is invisible to its caller; what it names resolves where the macro was written;
   anything the caller must see is passed in as an `ident`.
5. **Append only.** A macro adds code next to or after the code it decorates. It does not rewrite other code, so reading a file
   never needs to execute a macro to know what the *other* code means.
6. **Observable.** `foolc --expand`, origin tracking and expansion notes in every diagnostic (section 7).

`@` and `$` keep separate jobs: **`@` selects and describes** (`@target`, `@if`, `@extern`, casts), **`$` generates code**
(`$serialize`, and every macro). `&name(T)` stays reflection that *reads*.

---

## 2. Surface syntax at a glance

```fool
/* a declarative macro: a template with typed holes */
pub macro swap(a: expr, b: expr) -> stmts {
    var tmp = $a;        /* `tmp` is hygienic: a fresh name that neither clashes with nor shows to the caller */
    $a = $b;
    $b = tmp;
}

$swap(left, right);      /* a call: `$name(args)`, always visible, always ends like a statement */

/* a procedural macro: a Fool function that runs inside the compiler and returns code */
pub macro fn derive_eq(item: Class) -> Expansion {
    var out: Expansion = Expansion::new();
    out.member($code { pub fn operator==(this &const self, other: &const $(item.name)) -> bool; });
    out.item($code {
        impl $(item.name) {
            fn operator==(other: &const $(item.name)) -> bool {
                $for field in item.fields() {
                    if (self.$(field.name) != other.$(field.name)) { return false; }
                }
                return true;
            }
        }
    });
    return out;
}

$[derive_eq]             /* an attribute use: the macro receives the class and adds code beside it */
class Point { x: i32; y: i32; }
```

The same sigil does three jobs, told apart by position and never by a name lookup:

| Where | Form | Meaning |
| :--- | :--- | :--- |
| in a macro **template** | `$name`, `$(expr)`, `$for`, `$if`, `$ident(...)` | a hole, filled when the macro expands |
| in expression, statement or item position | `$name(args)` ... then `;` or an expression context | **call**: replaced by the macro's output |
| before a declaration (`class`, `struct`, `fn`, `enum`, `pub`, ...) | `$[name(args)]` or `$[name]` | **attribute**: the macro receives the declaration and *adds* code beside it |

The call/attribute rule is one glance: *a call is `$name(...)` and is replaced; an attribute is `$[name(...)]` and decorates the
declaration after it.* (`$serialize` is the one built-in directive that is written without brackets; `$[serialize(...)]` also works.)

---

## 3. Declarative macros

### 3.1 Definition

```
[pub] macro name(param: kind, ...) -> result_kind { template }
```

Parameters look like function parameters. The **kind** says what the call site may pass, and the compiler parses exactly that:

| Kind | Accepts |
| :--- | :--- |
| `expr` | one expression |
| `stmt` | one statement (with its `;`) |
| `block` | a `{ ... }` block |
| `type` | a type (`Vec<i32>`, `*const u8`) |
| `ident` | a single name |
| `path` | `a:b::c`-style path |
| `literal` | a number, string or character literal |
| `item` | a whole declaration |
| `tokens` | anything balanced; the macro decides (escape hatch) |
| `kind...` | zero or more of `kind`, separated by commas (`values: expr...`) |
| `kind?` | the argument may be left out |

A parameter may have a default (`message: literal = "check failed"`), exactly as a function parameter does, and arguments may be
named at the call (`$check(ok, message = "disk full")`).

The **result kind** says where the output may be used and how it is re-parsed: `expr`, `stmts` (zero or more statements, spliced
into the caller's block), `items` (declarations at module level), `members` (declarations inside a class body) or `type`. Stating it
is what lets the parser handle a call without looking at the macro.

### 3.2 The template language

The body is ordinary Fool syntax in which a `$` introduces a hole. Everything without `$` is copied.

| Hole | Meaning |
| :--- | :--- |
| `$name` | the fragment passed for parameter `name` |
| `$(expr)` | the value of a macro-level expression (`$(item.name)`, `$(count + 1)`): inside `$( )` you write plain macro-level code |
| `$ident(a, b, ...)` | one identifier made by joining names and string literals: `$ident("get_", field)` |
| `$for x in list { ... }` | the body once per element; `list` is a variadic parameter or any macro-level sequence |
| `$if cond { ... } $else { ... }` | the first or second body, by a macro-level `bool` |
| `$str(x)` | the source text of a fragment as a string literal |
| `$error("text")`, `$note("text")` | a diagnostic at the call site, from inside the template |

There is no separator logic: Fool lists accept a trailing comma, so `$for x in xs { f($x), }` is a valid argument list.
(This asks for trailing commas in argument lists, array literals and field lists; they are an easy parser change.)

Inside a `$for`, `$if`, `$ident( )` or `$( )` the arguments are macro-level code, so parameter names appear without `$`. In the
template text they appear with `$`. *The `$` marks exactly the parts that vary.*

### 3.3 Hygiene

Every expansion gets a fresh id. Each identifier carries where it was written:

| Written | Resolves |
| :--- | :--- |
| in the macro body (`panic`, `Vec`, a local) | in the **macro's module**, at the definition |
| in an argument (`$a`, `$value`) | at the **call site** |
| a name the body declares (`var tmp`, a parameter, a loop variable) | is **fresh**: two expansions never share it |
| a name the macro should create for the caller (a function, a global, a type) | comes from an `ident` parameter or from `$ident(...)`, so the caller wrote or can predict it |

So `$swap(tmp, other)` works even though the template says `tmp`, and a caller's own `panic` cannot hijack `check`.

### 3.4 Examples

```fool
pub macro check(cond: expr, message: literal = "check failed") -> stmts {
    if (!($cond)) {
        panic($message);
    }
}

pub macro each(item: ident, body: block, items: expr...) -> stmts {
    $for value in items {
        { var $item = $value; $body }
    }
}

pub macro counter(name: ident) -> items {
    var $ident(name, "_total"): i64 = 0;
    fn $ident("bump_", name)() { $ident(name, "_total") = $ident(name, "_total") + 1; }
}

pub macro flags(name: ident, members: ident...) -> items {
    enum $name: u32 {
        $for member in members { $member, }
    }
}

$counter(requests);        /* a global `requests_total` and a function `bump_requests` */
$flags(Colour, Red, Green, Blue);
$check(buffer.len() > 0, "empty buffer");
```

---

## 4. Procedural macros

### 4.1 What they are

A procedural macro is an ordinary function marked `macro fn`. It runs **inside the compiler**, takes syntax and returns code. It is
compiled in the same module as everything else (no second crate) and used like any macro.

```
[pub] macro fn name(item: Class) -> Expansion { ... }     /* attribute: $name above a class */
[pub] macro fn name(args: Tokens) -> Code { ... }          /* call: $name(...) */
```

A declarative macro **is** a procedural macro whose whole body is one `$code` template, written without the ceremony. They share
one template language; the only difference is whether the body *computes*.

### 4.2 The API (`@std:macro`)

| Type | What a macro can do with it |
| :--- | :--- |
| `Class`, `Enum`, `Fn` | the syntax of one declaration: `name`, `span`, `fields()` / `variants()` / `params()`, `attribute("name")`, `is_generic()` |
| `Field` | `name`, `ty` (the type as written), `is_pub`, `span` |
| `Expr`, `Type`, `Ident`, `Tokens` | the fragments of 3.1; `Ident::join(...)`, `Type::to_string()`, token iteration for `tokens` parameters |
| `Code` | what `$code { ... }` builds; a value that can be stored, returned and appended |
| `Expansion` | `Expansion::new()`, `.member(code)` (added inside the class body), `.item(code)` (added at module level) |
| `Diag` | `Diag::error(span, text)`, `Diag::note(span, text)`: reported against the call, with the expansion chain |

`$code { ... }` builds a `Code` value with the template language of 3.2 (so `$(field.name)`, `$for` and `$if` work, and the
output keeps the structure the parser checked, not text). `Tokens::parse("...")` builds code from a string, hygiene off and
errors mapped to the call site: for what a template cannot say, and discouraged.

Because `Expansion` separates `member` (inside the class body, where Fool declares methods) from `item` (module level, where
`impl` defines them), a derive can add a declaration and its definition in one macro.

### 4.3 Where a procedural macro may look

Macros run **before type checking** and see declarations as written: names, field types as syntax, attributes, spans. They cannot
ask "what is the size of `T`"; the reflection forms (`&field_count(T)`, `@size_of<T>()`) stay available to normal code, which
macros may generate. A later stage can add macros that run after declarations are resolved, once there is a reason to.

### 4.4 The sandbox

Compile-time code is deterministic: no file or network access, no clock, no environment, no `@extern` calls, a step limit and a
memory limit (defaults that `fool.toml` can raise). Reading a file the build depends on goes through an explicit
`@embed("path")` that records the dependency. In return the result of an expansion is a pure function of its inputs, which is
what allows caching, parallel expansion and an IDE that can run macros safely.

### 4.5 Why not run macros as native code

Compiling the macro to a shared library, as Rust does, is the shortest path and gives up the sandbox, determinism and
portability of the compiler itself (a cross-compiling build must still run the macro on the host). Fool instead runs compile-time
code in a small interpreter over MIR with byte-addressable simulated memory, so `Vec`, `String` and raw pointers behave as they do
at run time while `@extern` and I/O are simply absent. The same interpreter later gives `constx fn` (ordinary functions in constant
expressions) for free.

---

## 5. Expansion pipeline

```
lex -> parse (calls kept as token trees) -> collect macros (module graph, imports) -> expand to a fixpoint
    -> symbol table -> type check -> borrow check -> HIR -> ...
```

1. **Lexing.** `$name` is one token (`DollarIdent`), so a call, an attribute or a hole is spotted in O(1); template directives
   (`$for`, `$if`, `$else`, `$ident`, `$str`, `$code`, `$error`, `$note`) are reserved after `$`. The existing `$serialize(...)`
   keeps working: it is the first attribute macro.
2. **Parsing.** `macro` definitions are items. A call's argument is captured as a balanced token tree; nothing is parsed
   until the macro's parameter kinds say how. A call in expression, statement or item position is kept as a `MacroCall` node.
3. **Collection.** Macros are found per module through the module graph; `pub macro` is exported and imported like anything else
   (`#import {swap, check} from @std:macros;`). Macros live in their own namespace (`$name`), so they cannot clash with functions.
4. **Expansion.** `MacroCall` nodes are replaced by parsed output, repeatedly, until none are left. Limits: depth 64, output size, and
   the interpreter's step limit; each failure names the macro and the call chain.
5. **Everything after** (symbol table, checker, lowering) sees only ordinary AST and never knows macros existed, apart from the
   origin information carried by the tokens.

Order independence is kept: macros are items, so definition order does not matter. Expansion results are stored in the
module's `.bmi` cache keyed by (macro text, input tokens), so unchanged calls are not re-expanded.

---

## 6. Rust-like safety, the same as everywhere else in Fool

Macro output is checked like handwritten code, in full: borrow, move and constructor rules (`ctor`, `dtor`) apply to the expanded
code, with errors pointing at the right token (section 7). A macro cannot make unsafe code safe, and cannot hide a move: an
expression passed to `$swap(a, b)` is moved or borrowed exactly where the template uses it, which is why the template is
what you read to know whether a macro evaluates an argument once or twice. The same template can name `$a` twice to say "twice".

---

## 7. Working without a debugger

| Tool | What it does |
| :--- | :--- |
| `foolc --expand file.fl` | prints the file with every macro call replaced by its output, indented, with `/* $name at file.fl:12:5 */` markers |
| `foolc --expand-at file.fl:12:5` | the expansion of one call only, with each step of a recursive macro |
| `foolc --emit-expanded dir` | writes the expanded source of every module as real `.fl` files, so a plain editor and `diff` are the debugger |
| origin tracking | every token remembers (macro call, source span): in the template or in an argument |
| diagnostics | `error: ... / note: in the expansion of $swap(a, b) at x.fl:12:5 / note: the macro is defined at m.fl:3:1`; the span points at the argument token or the template token that is wrong |
| `Diag::note` / `$note` | printed at compile time, never at run time |
| `--list-macros` | every macro and every call site in the build |
| golden tests | `// expect-expansion: ...` markers next to a call in `tests/macros/*.fl`: the expansion is part of the test |
| limits | depth, size and step limits fail loudly with the macro's name instead of hanging the compiler |

---

## 8. How it gets built

Each step is useful alone and can be tested alone.

| Step | Work | Needs |
| :--- | :--- | :--- |
| A | constructors and destructors with the drop and move rules (`dtor` runs; moves are checked) | the current work |
| B | **declarative macros (done)**: `$name` token, `macro` item, fragment parsing, template directives, hygiene, expansion loop, `--expand`, origin tracking, `tests/macros` | no compile-time execution |
| C | **constant evaluation (done, first half)**: `constx fn` run by an interpreter with limits, `$( ... )` in templates. The simulated memory (`Vec`, `String`, pointers) that procedural macros need comes with step D | steps A and B are independent of it |
| D | **procedural macros**: `macro fn`, the `@std:macro` API, `$code`, the sandbox, caching | C |
| E | derives: `$derive(Eq, Debug, ...)`; `$serialize` rewritten as a Fool macro (one more piece of the compiler that no longer needs C++, towards self-hosting) | D |
| F | semantic macros (after symbol resolution), if a real case needs them | E |

---

## 9. Open questions

1. ~~**Call versus attribute**~~ decided: attributes are written `$[name(args)]`, calls `$name(args)`.
2. **`macro` and `macro fn`.** One keyword plus `fn` for the procedural kind, or a separate `macro`/`proc` pair?
3. **Result kinds** (`expr`, `stmts`, `items`, `members`, `type`) must be written; could default to `stmts`.
4. **Append only.** Attribute macros add code beside the declaration. Should a `rewrite` form ever be allowed (it makes a
   declaration's meaning depend on a macro that must run first)?
5. **Trailing commas** everywhere in lists (needed so `$for` needs no separator rule).
6. **Compile-time interpreter** over MIR with simulated memory (proposed) versus compiling macros to a native library.
7. **Macro imports** as `#import {swap} from @std:macros;` (same as anything) or a dedicated `#import macro`.
8. **Names of the template directives**: `$for`, `$if`, `$ident`, `$str`, `$code`; and whether `$(expr)` or `${expr}` reads better.
