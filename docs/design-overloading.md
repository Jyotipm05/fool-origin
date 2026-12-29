# Design: function overloading (proposal)

Status: **accepted and built (2026-12-29), in a simpler form than this proposal.** docs/language.md "Overloading" has the rules
as built: three grades per argument (exact, fits, converts; an integer literal prefers an integer to a float), a non-generic before a
generic, `@sole` to forbid overloading, overloaded constructors, a class and its bases as one set, a choice per instance for calls on
a type parameter's values, and the standard library unchanged except for `@sole`. Each overload
is named by its parameter types (`f(i32)`), which also names its symbol. What follows is the original proposal, kept for its reasoning.

## 1. What exists today

A name means one function. The few exceptions are special cases, each with its own rule:

| Where | What is allowed | How it is chosen |
| --- | --- | --- |
| Const pair | `fn begin(this &self)` and `fn begin(this &const self)`, same parameters (`Span`, `Vec`) | the parser renames the second to `begin const`; a call on a `const` local or through `&const` / `*const` takes it |
| `this &auto self` | one method, read-only inside | the result's constness follows the object |
| `ctor ~From<T>` | one conversion constructor per source type `T` | the value's type; two that fit (`5` and `~From<i32>`, `~From<i64>`) is an error, "candidates are never ranked" |
| `operator*` | prefix `*` (no parameter) and multiplication (one) | the number of operands |
| Literal fns | a suffix with an `i64` form and an `f64` form (`250ms`, `1.5s`) | integer or float literal |
| Static functions | `Square::create` and `Shape::create` (base and derived) | the type written before `::` |

Everything else is rejected. What the compiler says today (tiny programs, checked with `foolc -q`):

| Program | Result today |
| --- | --- |
| `fn f(x: i32)` and `fn f(x: f64)` | `declaration of 'f' (x: f64) -> i32 does not match its earlier declaration (x: i32) -> i32`, then `redefinition of 'f'` |
| `fn g(x: i32)` and `fn g(x: i32, y: i32)`, called `g(1, 2)` | the same two errors, then `too many arguments in call to 'g': expected at most 1` |
| two methods `put(x: i32)` / `put(x: f64)` in a class | `duplicate method 'put' in 'C' (a name may be declared twice only as a const pair ...)`, then two mismatch errors whose signature text is garbled: `this &self(, x: i32) -> void` |
| `fn h<T>(x: T)` and `fn h(x: i32)` | mismatch + redefinition |
| `fn k<T>(...) requires HasLen<T>` and `fn k<T>(...) requires !HasLen<T>` | only `redefinition of 'k'`: the `requires` clause is not part of the compared signature |
| two `show` methods differing only in `requires` | `duplicate method` |
| derived `put(x, y)` beside base `put(x)` | `'put' hides 'Base::put', which is not virtual: write 'shadow'`; with `shadow`, `d.put(1)` is `missing argument for parameter 'y'` (C++-style hiding) |
| `#import * from a;` and `#import * from b;`, both with `pub fn f`, then `f(1)` | **no error**: the first import wins, so swapping the two lines changes which `f` runs (exit 1 vs. 2) |
| the same, `f(1.5)` where only `b`'s `f` takes `f64` | error against `a`'s `f(x: i32)`: `b`'s is never considered |
| own `fn f(x: f64)` beside an imported `f(x: i32)`, `f(1)` | **no error**: the module's own `f` hides the import; the integer literal adapts to `f64` |
| `const f = twice;` | works (a non-generic, single function) |

How it works inside: the symbol table maps a name to a *group* of declarations, which today means one declaration (in the `.fo`)
plus one definition (in the `.fl` or an `impl`), and `check_declaration_consistency` demands they all have the same signature.
`find_function` returns the group's first entry; imports are searched in order and the first hit wins. The checker binds
arguments into a `ResolvedCall` (callee, canonical slots, defaults filled in), which HIR lowering reads; for method calls HIR also
looks the method up again by name (`bound_function`), which is where the const pair is re-chosen.

**Symbols.** The LLVM backend names a function `<module>.<display>`, quoted: `"t7.main"`, `"t7.S::at"`, `"t7.S::at const"` (the
const pair's renamed half), a generic instance `"std:io:io.println<i64, i64>"`, a class instance `Box<i64>`. `@extern("C")` uses
the C name or its `link_name`. The BMI (`BMICodec.cpp`) stores the declarations themselves, so it holds any number of same-name
declarations already; the grouping happens when the symbol table is built.

## 2. What other languages do

| Language | Overloading | Notes |
| --- | --- | --- |
| C++ | by parameter types and count, `const` / ref qualifiers on methods, templates, concepts | per-argument ranking (exact, promotion, conversion, user conversion); the more constrained template wins; argument-dependent lookup (ADL); a derived method **hides** every base method of that name |
| Rust | none | traits instead: `impl From<T>`, `Add<Rhs>` (so `+` does vary by right-hand type); method syntax only for methods and trait methods; chosen for simple inference and clear errors |
| Swift | by types, argument labels **and return type** | powerful, but its bidirectional type checker is famous for "expression too complex" timeouts, from return-type overloading combined with literals and operators |
| Kotlin | by types and count; extension functions | resolution by *levels*: members, then local, then explicit imports, then star imports; the first level with an applicable candidate wins, so a new import cannot steal a call; derived and base methods form one set |
| C# | by types and count; extension methods | "better function member" rules; candidates needing no defaults beat those that need them; members beat extensions |
| D, Nim | by types; uniform call syntax | `a.f(b)` finds a free `f(a, b)` |
| Go, Zig | none | Zig uses `anytype` and compile-time branches |

Fool is closest to C++ in its generics and rulesets, so C++'s *ranking* fits it; it should **not** copy C++'s name hiding, ADL or
implicit chains, nor Swift's return-type overloading. Kotlin's levels solve the import problem the table in section 1 shows.

## 3. What can be overloaded

**Decision 1: overloading by parameter types and count.** Options:
- (a) none, as Rust: keep distinct names (`appendI64`, `printU64`) and rulesets with `@if`; or
- (b) free functions, static functions, methods and named constructors may share a name when their parameter lists differ in
  count or in types; `operator<op>` methods too.

Recommendation: (b). Generics with `@if` already cover "one body, many types" (`min`, `abs`), and should stay the first tool. But
whenever the bodies really differ by type (a C call per float type, `append` of a number vs. a view), Fool today invents a name
per type. Overloading removes that without the cost Swift pays, because of the limits below.

What never takes part:
- **The return type alone.** `fn parse(s) -> i32` and `fn parse(s) -> f64` is a declaration error. (The expected type only picks
  among overloads for function values, section 6.)
- **Argument labels alone.** Labels are optional at the call, so `fn make(width: f32)` and `fn make(radius: f32)` could not be
  told apart by `make(2.0)`: a declaration error. Labels may still *choose* among overloads whose types differ.
- **Receivers other than the const pair.** `this &self` vs. `this &const self` stays (it becomes an ordinary case of the rules,
  section 4); `this self` vs. `this &self` (C++'s `&&` qualifier) is not added.
- **`@extern("C")`, `main`, and the planned `@export`.** A C name is one symbol. Section 7.

Declaration checks (all errors at the declaration, not at some later call):

| Rule | Error |
| --- | --- |
| two declarations with the same parameter types (and the same condition) | `'put(x: i32)' is declared twice in 'C'` |
| defaults make one call fit both | `'f(a: i32, b: i32 = 0)' and 'f(a: i32)' can both be called as 'f(i32)': remove the default or rename one` |
| differ only in result or labels | `'parse(s: StringView) -> f64' differs from 'parse(s: StringView) -> i32' only in its result` |
| `.fl` definition with no matching `.fo` declaration of an overloaded name | `no declaration of 'put(x: f64)' in 'C'; declared: 'put(x: i32)', 'put(x: StringView)'` |

The last rule matters: today a definition that differs from its declaration is an error; with overloading it could silently
become a new, private overload. So when a name is declared in the class (or the `.fo`), every definition must match one
declaration by parameter types, and an `impl` method (which writes no receiver) is matched the same way.

## 4. How a call picks one

1. **Gather** the candidates by name: the innermost *level* that declares the name (section 5 for modules, section 8 for
   classes).
2. **Viable** ones: the arguments fit by count (defaults, labels and a pack included), each argument converts implicitly to its
   parameter, a generic's type arguments are deduced, and its `requires` condition holds. Only those four things; an error in a
   generic's body never removes a candidate (no SFINAE).
3. **Rank** each argument's conversion, best first:

| Rank | Conversion | Example |
| --- | --- | --- |
| 1. exact | same type; a place bound to `&T` / `&const T` of its own type; a literal to its default type | `i64` to `i64`; `7` to `i32`; `1.5` to `f64` |
| 2. qualification | adding `const` to a view; `&T` ⇄ `*T` | `&Vec<T>` to `&const Vec<T>` |
| 3. literal fit | a literal to another type of its kind that holds it | `7` to `u8`, `i64`; `1.5` to `f32` |
| 4. widening | wider integer, `f32` to `f64`, `T` to `T?`, derived view to base view | `i32` to `i64`; `x` to `T?` |
| 5. cross literal | an integer literal to a float type | `3` to `f64` (accepted today) |
| 6. user | one `ctor ~From<T>` | `"text"` to `String` |

4. **Best:** the candidate that is no worse than every other in each argument and better in at least one (C++'s rule). If none
   stands out, the tie-breakers, in order: a non-generic beats a generic; a generic whose condition *implies* the other's beats
   it (section 9); a candidate without a pack beats one with a pack; a candidate that needs no default beats one that does (C#).
5. Still more than one: **an error**, never a silent pick.

The receiver of a method is the first argument: a mutable object binds `this &self` exactly and `this &const self` by
qualification, so `this &self` wins; a const object fits only the `&const self` one. That is today's const pair, with no special
case, and the `name const` renaming goes away.

`~From` stays one conversion at most, never chained, and two `~From`s that fit one argument stay an error, as today. Between
overloads, though, it ranks last: `scale(m: Meters)` vs. `scale(x: i64)` called with `5` takes the `i64` one.

**Arguments without a type of their own.** A typeless brace list (`{ 1, 2 }`), `null` and a variant without payload
(`Option::None`) take the type of the parameter. When two viable candidates differ in that parameter's type, the call is
ambiguous and must write the type (`Vec<i32> { 1, 2 }`). Lambdas always write their parameter types in Fool, so they have a type
and rank like any value. Because arguments are typed before the callee is chosen and results never steer the choice, resolution
stays one pass per call, with no Swift-style search.

## 5. Modules and imports

**Decision 2: same name from several places.** Today the module's own function hides imports, and between two imports the first
wins in silence (section 1). Options:
- (a) **one merged set** of every visible declaration (C++ using-directives);
- (b) **levels**, as Kotlin and C#: the current namespace, its parents, the module, the named imports (`#import {f} from a`), then
  the star imports (`#import * from a`). The first level with a *viable* candidate is where the best one is picked; all star
  imports are one level, so two of them with an `f` are overloads of each other, and an exact duplicate is ambiguous.

Recommendation: (b). A function added to an imported module can never take over a call the importer's own code already resolves,
and nothing depends on the order of the import lines. The silent "first import wins" should be fixed in any case, overloading or
not: two star imports that both give `f` and are both viable must be an error naming both modules.

No argument-dependent lookup: a function is found because it is declared or imported, never because of an argument's type.

## 6. Function values

`const g = twice;` keeps working when `twice` is one function. When it is overloaded, the expected type picks the one whose
type is exactly the expected one (no conversions):

```fool
const g: fn(i32) -> i32 = twice;          // the i32 overload
apply(twice, 5);                          // apply's parameter is fn(i64) -> i64: that overload
const h = twice;                          // error
```
```
error: 'twice' is overloaded (2 functions), so its value needs a type: `const h: fn(i32) -> i32 = twice;`
  note: twice(x: i32) -> i32
  note: twice(x: i64) -> i64
```

A parameter of function type that is itself overloaded (`apply(f: fn(i32))` and `apply(f: fn(i64))` with `twice` passed) is
ambiguous: write the type. Generic functions as values remain unsupported, as today.

## 7. C functions and symbols

**Decision 3: symbol names.** Overloads need distinct symbols. The LLVM symbols are already quoted free-form text, so they can
spell the parameter list the way a C++ demangler prints it:

| Function | Symbol |
| --- | --- |
| `fn f(x: i32)` in module `app` | `"app.f(i32)"` |
| `fn Vec<T>::push(this &self, x: T)` for `i64` | `"std:core:vec.Vec<i64>::push(T)"` |
| const pair | `"app.S::at()"` and `"app.S::at() const"` |
| generic instance | `"app.max<i64>(T, T)"` (the declared parameter types, then the instance's arguments before them) |
| two generics differing only in their condition | `"app.find<Span<i32>>(&const C, &const T) requires Contiguous<C>"` |
| `@extern("C")`, `main`, `@export` | the C name, unchanged |

Options: (a) the parameter list on **every** function, or (b) only on names that are overloaded. Recommendation: (a). Adding a
second overload must not rename the first one's symbol (the planned hot reloading swaps modules through a stable interface), and
one rule is easier to read in a debugger and in `--emit-llvm`. Parameter types are written as declared (`T`, not `i64`), so the
symbol names the declaration and the `<...>` names the instance, as now. A symbol longer than, say, 1 KiB (deep generic types)
keeps its first part and ends with a hash.

**C functions cannot be overloaded by name**: an `@extern("C") fn sqrt` is one C symbol. The exception: declarations that each
give a **distinct `link_name`** may share a Fool name, because each still has one C symbol:

```fool
@extern("C", link_name = "sqrtf") pub fn sqrt(x: f32) -> f32;
@extern("C", link_name = "sqrt")  pub fn sqrt(x: f64) -> f64;
```
```
error: '@extern("C") fn sqrt' is overloaded: give each declaration its own link_name
```

The BMI needs no new record: it already stores every declaration. What changes is the symbol table (a group becomes an overload
set, keyed by parameter types) and the `.fo` / `.fl` matching (section 3).

## 8. Inheritance and interfaces

**Decision 4: a derived method with the name of a base method but other parameters.** Today it must say `shadow` and it hides
every base method of that name (C++).
- (a) keep **hiding**, as C++, perhaps with a way to bring the base ones back (C++'s `using Base::put;`);
- (b) **one set**, as Java, C#, Kotlin and Swift: different parameters add an overload, the base ones stay callable on the
  derived object; the same parameters still need `shadow` / `override`, exactly as today.

Recommendation: (b). C++'s hiding is a well-known trap (`d.put(1)` fails although `Base::put(i32)` is public), and Fool's
`shadow` keyword already makes the intended case visible. `shadow` then means only "same parameters, replaces the base one";
writing it on a method whose parameters differ from every base method is an error (nothing to shadow).

Interfaces: a class implements an interface function by declaring a method with the same name **and** parameters, as today; an
overload of it with other parameters is just another method. An interface may declare overloads itself (`fn write(x: i64)`,
`fn write(x: StringView)`), each a requirement. Rulesets already match a function by its whole signature, so `requires` with
`fn find(this &const self, x: &const T) -> usize?;` keeps working when a type has several `find`s.

## 9. Overloading by condition

The algorithms design wants one name, `find`, that is a linear search for spans, arrays and vectors and the container's own
`find` for a tree or hash set. Section 4's tie-breaker allows that:

```fool
fn find<C, T>(c: &const C, x: &const T) -> usize? requires Contiguous<C, T>;      // linear
fn find<C, T>(c: &const C, x: &const T) -> usize? requires HasFind<C, T>;         // c.find(x)
```

**Decision 5: when both conditions hold.** A type that is contiguous **and** has its own `find` makes both viable.
- (a) **implication** (C++ concepts): a candidate wins if its condition implies the other's. Conditions are compared as written:
  `A && B` implies `A`; `Implements<C, I>` implies the conditions `I`'s requirements give. Anything else is ambiguous.
- (b) **exclusive conditions**: the author writes `requires Contiguous<C, T> && !HasFind<C, T>`; the compiler only checks that
  at most one is viable per call.
- (c) no overloading by condition: one function with `@if HasFind<C, T> { ... } @else { ... }`, as today.

Recommendation: (a), with (b) and (c) always available. (a) is what `language.md` already lists as "not done yet: choosing between
overloads by the more specific condition". The user's suggestion fits here too: an **interface** is the simplest condition to
compare (nominal, so implication is a lookup), so `requires Implements<C, Searchable>` beats a structural `Contiguous<C, T>`
when it implies it, and otherwise the error says so:

```
error: call to 'find' is ambiguous: 'TreeSet<i32>' meets both conditions
  note: find(c: &const C, x: &const T) requires Contiguous<C, T>
  note: find(c: &const C, x: &const T) requires HasFind<C, T>
  help: neither condition implies the other; add '&& !HasFind<C, T>' to one, or call 'set.find(x)'
```

## 10. Defaults, labels, packs, generics

- **Defaults**: filled in after a candidate is chosen; a candidate that needs none wins a tie. Two declarations that a single
  call could fit through defaults are rejected where they are declared (section 3).
- **Labels**: an unknown label makes a candidate non-viable rather than an error, so `make(radius = 2.0)` picks the overload
  that has `radius`. If no candidate is viable, the error lists the labels each one has.
- **Packs**: a candidate with a pack is viable for any count from its fixed parameters up, and loses a tie to one without, so
  `fn min<T>(a: T, b: T)` and `fn min<T, Ts...>(a: T, b: T, rest: Ts...)` can share the name (the algorithms design's `minOf`
  could then just be `min`). A call that passes a pack on (`args...`) is resolved per instance.
- **Generics**: deduced per candidate; deduction failure removes it. An exact match through a generic beats a non-generic that
  needs widening (`abs<T>(x: T)` beats `abs(x: i64)` for an `i32`), as in C++; the non-generic wins only a tie.
- **`this &auto self`**: one method, as now; it cannot be overloaded with a `this &self` or `&const self` method of the same
  parameters (the receiver rule could not tell them apart).

## 11. Operators

Today a class declares each `operator<op>` once. With overloading the same rules apply to operators, so
`fn operator*(this &const self, k: f32) -> Vec2` and `fn operator*(this &const self, o: &const Vec2) -> f32` may both exist, and
`String`'s `<<` could take a view, a number or a character. The left operand stays the receiver: `2.0 * v` (a scalar on the
left) is still not expressible; that would need free operator functions, which this proposal leaves out.

## 12. Uniform call syntax (separate decision)

**Decision 6: may `a.f(b)` find a free function?** D and Nim treat `a.f(b)` as `f(a, b)` when `a` has no method `f`; Kotlin and
C# do it only for functions declared as extensions. It would let one free `find` in `@std:algo` be called as `arr.find(x)`, and
would answer the algorithms design's Decision 1 (arrays calling span methods) without a special compiler rule.

| | For | Against |
| --- | --- | --- |
| (a) none | nothing new; a method call always names a method of the type | `find(arr, x)` reads differently from `set.find(x)`; arrays need a compiler rule |
| (b) full UFCS (D, Nim) | any free function chains: `v.asSpan().sort().find(x)` | which `f` runs depends on imports; adding a method to a type silently changes calls; IDE completion after `.` must search every visible function; C++ rejected it for these reasons |
| (c) opt-in extensions (Kotlin, C#) | the author marks the first parameter, `fn find<C, T>(this c: &const C, x: &const T)`; only those are found after `.` | a new kind of declaration (today a free function with `this` is an error, so the spelling is free) |

Rules for (c): members (and inherited ones) are tried first, and if the type has *any* method of that name, extensions are not
considered at all, so `set.find(x)` always means the set's own `find` and an import cannot change it. Otherwise the extensions in
scope form the overload set, by the levels of section 5.

Recommendation: (c), but **after** overloading itself, as its own step. Overloading is useful alone; extensions are useful mainly
for the algorithms, and the two should be judged separately.

## 13. Error messages

Every overload error lists the candidates (at most 8, then "and N more") with the reason each one failed or tied:

```
error: no overload of 'append' takes (bool)
  --> app.fl:12:9
  note: append(view: StringView) -- argument 1: 'bool' does not convert to 'StringView'
  note: append(value: i64)       -- argument 1: 'bool' does not convert to 'i64' (use 'as i64')
  note: append(rune: char)       -- argument 1: 'bool' does not convert to 'char'

error: call to 'clampTo' is ambiguous
  note: clampTo(x: i64, hi: u64) -- argument 1 exact, argument 2 literal fit
  note: clampTo(x: u64, hi: i64) -- argument 1 literal fit, argument 2 exact
  help: write a type: '5 as i64'
```

A call with one candidate keeps today's messages exactly (`too many arguments in call to 'g'`, `cannot convert ... in argument
'x' of call to 'f'`), so existing tests and habits do not change.

## 14. Tooling and compile time

- **Diagnostics and IDE**: hover and go-to-definition use the `ResolvedCall` callee, which the checker already records; `--dump-hir`
  prints the chosen overload's full symbol. HIR must stop looking methods up again by name (`bound_function(type, name)`) and take
  the checker's choice instead.
- **Compile time**: overload sets are small (a handful), a call ranks each candidate once, and arguments are typed before the
  callee is chosen, so cost grows with the number of candidates, not exponentially. The no-return-type and no-label-only rules are
  what keep Swift's problem out. Condition implication is checked only on a tie, and the result can be cached per pair of
  declarations. Per the "optimize after implementing" rule, the overload set per name is built once per module and kept sorted by
  parameter count, so most calls test one or two candidates.

## 15. What the standard library gains

| Today | With overloading |
| --- | --- |
| `String::append(view)`, `appendI64`, `appendU64`, `appendI128`, `appendU128`, `appendChar` | `append(x)` for each; `appendRepeated` stays a name (it does something else) |
| `IO::printI64`, `printU64`, `printlnI64`, ... | `IO::print(x)` / `IO::println(x)` beside `print(msg: StringView)` |
| math: `sqrt`, `sin`, `exp`, ... for `f32` and `f64` | two `@extern("C", link_name = ...)` declarations per function, or the intrinsic (algorithms Decision 4), under one name |
| math: `min`, `max`, `clamp`, `abs` | stay **generic** `constx fn` with `@if`, as the math module is being written now: one body; overloading adds nothing there |
| `min(a, b)` and `minOf(a, b, ...)` | one name `min`, with a pack overload |
| algorithms: free `find` (linear) vs. a container's `find` | one name by condition (section 9), or by extension (section 12) |
| `HashMap::insert(key, value)` and inserting a `KeyValue` | `insert(kv)` beside `insert(k, v)`; the C++-style inserter (algorithms discussion) could be an overload of `copy` that takes a container instead of a span |
| a future `Duration` built from whole or fractional seconds | one `fromSeconds` for `i64` and `f64` |
| `Vec2 * f32` and `Vec2 * Vec2` in user code | both operators (section 11) |

What stays a separate name: `find(x)` and `findIf(p)` on a `Span<T>`. A span of function values would make `find(f)` ambiguous
between "find this value" and "find by this predicate", which is why C++ separated them too.

## 16. Order of work

1. **Fix the import collision** (section 5): two star imports with the same viable name is an error. Independent of the rest.
2. Symbol table: a name maps to an overload set keyed by parameter types; `.fo` / `.fl` / `impl` matching by signature; the
   declaration checks of section 3 (and the garbled `this &self(, x: i32)` signature text fixed on the way).
3. Checker: `resolve_callee` gathers candidates, ranks them, records the winner in `ResolvedCall`; the ambiguity and no-match
   messages. HIR takes the method from the checker instead of `bound_function` by name. The const pair becomes an ordinary
   overload; the `name const` renaming goes.
4. Symbols with parameter lists (Decision 3), in the LLVM backend and the native backend's skip list.
5. Generics, packs and conditions (Decision 5), including implication.
6. Operators by argument type; function values by expected type; `@extern` with distinct `link_name`s.
7. Inheritance as one set (Decision 4).
8. Then, separately, extension functions (Decision 6).
9. Docs (`language.md`: Functions, Constructors, Operators of classes, Inheritance, "What does not exist yet"), negative tests for
   every error above, and the stdlib changes of section 15; an optimization pass on resolution time.

## 17. Decisions needed

1. Overloading by parameter types and count for free functions, static functions, methods, named constructors and operators; never
   by result or labels alone: **yes / no**.
2. Modules and imports resolved by levels (Kotlin / C#), star imports one level, no ADL: **yes / one merged set**.
3. Symbols carry the declared parameter list on every function (`"app.f(i32)"`, `"app.S::at() const"`): **always / only when
   overloaded**.
4. A derived method with other parameters adds an overload, base ones stay callable; `shadow` only for the same parameters:
   **one set / C++ hiding**.
5. Overloads by condition: the condition that implies the other wins (interfaces compare simply), else ambiguous: **implication /
   exclusive conditions only / no**.
6. Uniform call syntax: opt-in extension functions (`this` on a free function's first parameter), members always first, as a
   later step: **extensions / full UFCS / none**.
