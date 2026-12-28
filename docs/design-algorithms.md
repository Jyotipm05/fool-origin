# Design: algorithms, ranges and math (proposal)

Status: **proposal, nothing built yet.** It lists what the standard library would offer, the shape of each part, and the
decisions that change the language (marked **Decision**). Code starts only after those are settled.

## 1. What exists today

| Where | What |
| --- | --- |
| `@std:core` `Span<T>` | `len`, `get`, `slice`, positions (`begin`/`end`, reverse), `sort`, `sortBy`, `stableSort`, `isSorted`, `binarySearch`, `lowerBound`, `upperBound` |
| `@std:core` sort | `Ordered<T>`, `compare`, `less`, `Comparator<C, T>`, `NaturalOrder`, `ReverseOrder`, `FnOrder`, `sortWith`, `stableSortWith`, `lowerBoundWith`, `upperBoundWith`, `isSortedWith` (pointer + length) |
| `@std:core` `Iter<T>` / `ConstIter<T>` | `hasNext`/`next` walks (what `for (x in v)` uses) and random-access positions with `+`, `-`, `[]`, `<`, `to` |
| `Vec<T>`, `[T; N]`, `String` | `asSpan()` (arrays and vectors), `iter()` |
| `@std:math` | a `Math<SIMD>` blueprint with `dotProduct` and `addScalar` only: no `sqrt`, `abs`, `min`, `max`, constants |

The language already has what this needs: generic functions and methods with their own type parameters
(`fn map<U>(this &const self, f: fn(&const T) -> U) -> Box<U>` works, and `U` is inferred from the lambda), rulesets for
constraints, function values and lambdas, `T?`, fixed arrays and `@extern("C")`.

## 2. Layout

```
@std:algo     eager algorithms over spans: find, count, fill, reverse, rotate, partition, merge, set operations, numeric
@std:range    lazy sequences: sources (range, walk), adapters (map, filter, take, zip, ...), consumers (sum, collect, ...)
@std:math     scalar math: min/max/clamp, abs, integer math, floating point functions, constants, overflow-aware arithmetic
```

Each is its own module, as `@std:crypto` and `@std:toml` are, so a program that needs only `min` does not pull in ranges.
`@std:algo` and `@std:range` import `@std:core`; neither imports the other.

## 3. `@std:algo`: eager algorithms

### What they work on

Algorithms take **spans**, as Rust's slice methods do and C++20's `std::ranges` do over contiguous ranges. A span is the common
form of an array (`a.asSpan()`), a vector (`v.asSpan()`) and a part of either (`s.slice(2, 8)`), so one algorithm serves all.
Pointer-and-length forms (like today's `sortWith`) stay for C-style code.

The single-span algorithms become **methods of `Span<T>`**, next to `sort` and `binarySearch` that are there already; the ones
that take two spans or produce new data are **free functions** in `@std:algo`.

**Decision 1: arrays and vectors forward span methods.** Writing `a.asSpan().reverse()` every time is noise. Two ways:
- (a) the compiler lets an array call any `Span<T>` method directly (`a.reverse()` is `a.asSpan().reverse()`), and `Vec` and
  `String` declare thin forwarding methods in the library; or
- (b) no forwarding: write `asSpan()`.

Recommendation: (a). It is one rule for arrays (they have no declaration of their own to add methods to), and ordinary
library code for `Vec`.

### The list

Names follow Fool's existing camelCase (`binarySearch`, `stableSort`). C++ names are in brackets where they differ.
A predicate is `fn(&const T) -> bool`; "index" results are `usize?` (null when not found), like `binarySearch`.

**Queries (methods of `Span<T>`)**

| Method | Result | C++ / note |
| --- | --- | --- |
| `contains(x)` | `bool` | requires `Equatable` or a scalar |
| `find(x)`, `findIf(p)`, `findLast(x)`, `findLastIf(p)` | `usize?` | `find`, `find_if`, `find_last` |
| `count(x)`, `countIf(p)` | `usize` | |
| `all(p)`, `any(p)`, `none(p)` | `bool` | `all_of`, `any_of`, `none_of` |
| `startsWith(s)`, `endsWith(s)` | `bool` | |
| `search(s)`, `searchLast(s)` | `usize?` | a sub-span's position (`search`, `find_end`) |
| `minIndex()`, `maxIndex()`, `minMaxIndex()` | `usize?`, `(usize, usize)?` | `min_element`, ...; requires `Ordered`; `...By(less)` forms too |
| `equalRange(x)` | `(usize, usize)` | on sorted data, next to `lowerBound` / `upperBound` |
| `isSortedUntil()` | `usize` | |

**Changing the elements in place (methods of `Span<T>`)**

| Method | C++ / note |
| --- | --- |
| `fill(x)`, `fillWith(f)` | `fill`, `generate` |
| `reverse()` | |
| `rotateLeft(n)`, `rotateRight(n)` | `rotate` (Rust's names: no iterator in the middle to pass) |
| `swap(i, j)`, `swapWith(other)` | `swap_ranges` (same length, else the program stops) |
| `replace(old, new)`, `replaceIf(p, new)` | |
| `apply(f)` | `f(&T)` on each element: `for_each` / in-place `transform` |
| `partition(p)` -> `usize`, `stablePartition(p)` -> `usize` | the split point |
| `unique()` -> `usize` | moves the first of each run of equal elements to the front; returns how many (as C++) |
| `partialSort(k)`, `nthElement(k)` | |
| `sortByKey(key)` | `key: fn(&const T) -> K`, `K: Ordered` |
| `nextPermutation()`, `prevPermutation()` -> `bool` | |
| `shuffle(rng)` | needs a random source: see section 6 |

Removal in the C++ sense (`remove_if` then `erase`) belongs to the owner of the storage, so it goes on `Vec`:
`v.retain(p)`, `v.removeIf(p)`, `v.dedup()`, `v.truncate(n)` (`truncate` may exist; checked when built).

**Two spans or new data (free functions)**

| Function | C++ / note |
| --- | --- |
| `copy(from, to)` | lengths must match; overlapping spans are fine (memmove) |
| `equal(a, b)`, `mismatch(a, b)` -> `usize?` | |
| `lexCompare(a, b)` -> `i32` | `lexicographical_compare`, as `compare` returns |
| `merge(a, b, out)` | sorted inputs; `out.len() == a.len() + b.len()` |
| `includes(a, b)` | sorted |
| `setUnion`, `setIntersection`, `setDifference`, `setSymmetricDifference` (a, b, alloc) -> `Vec<T>` | sorted; return a vector rather than writing through an output iterator |

**Numeric (free functions, `<numeric>`)**

| Function | Note |
| --- | --- |
| `sum(s)`, `product(s)` | integer overflow wraps as `+` does in release builds (section 5) |
| `fold(s, init, f)` | `accumulate` / `reduce` |
| `prefixSum(s, out)`, `inclusiveScan(s, out, f)`, `exclusiveScan(s, out, init, f)` | |
| `dot(a, b)` | `inner_product`; uses `Math<SIMD>` for `f32` |
| `iota(s, start)` | fills `start, start + 1, ...` |
| `adjacentDifference(s, out)` | |

Heaps (`make_heap` and the rest) are left out: a `BinaryHeap<T>` container in `@std:core` serves that need better.
Parallel versions (C++ execution policies) are left for later, once `@std:async` has a thread pool to run them on.

## 4. `@std:range`: lazy sequences

### The protocol

A sequence is anything with one method:

```fool
ruleset Seq<S, T> {
    fn next(this &self) -> T?;      // the next value, or null when there are no more
}
```

One call per element, as Rust's `Iterator` has. Today's `Iter<T>` uses two calls (`hasNext`, then `next` returning `&T`), which
does not fit computed values: `map` makes new values, it has nothing to return a reference to. Borrowed elements are pointers,
`*const T?` (a nullable pointer, so no extra flag), so walking a vector copies nothing.

**Decision 2: `for (x in s)` accepts a `Seq`.** Today `for` calls `iter()` and walks with `hasNext`/`next`. Proposed: if the value
has a `next() -> T?` method (or an `iter()` whose result has one), `for` uses it:
`for (x in range(0, 10).filter(isOdd)) { ... }`. The old form stays, so nothing written today breaks.

### Sources

| Source | Gives |
| --- | --- |
| `range(a, b)`, `rangeInclusive(a, b)`, `rangeStep(a, b, step)` | integers, `a` up to (not including) `b` |
| `s.walk()` on a span, array or vector | `*const T`, the elements in order; `s.walkMut()` gives `*T` |
| `s.walkBack()` | from the last element |
| `repeat(x)`, `repeatN(x, n)` | |
| `generate(f)` | `f()` each time; null ends it |
| `s.windows(n)`, `s.chunks(n)` | spans of `n` elements (overlapping or not), from a span |
| `text.chars()`, `text.lines()`, `text.split(sep)` | for `StringView` (some exist as methods; they would also be sequences) |

### Adapters (methods every `Seq` has)

`map(f)`, `filter(p)`, `filterMap(f)` (f returns `U?`), `take(n)`, `skip(n)`, `takeWhile(p)`, `skipWhile(p)`, `enumerate()`
(gives `(usize, T)`), `zip(other)` (gives `(T, U)`, ends with the shorter), `chain(other)`, `stepBy(n)`, `inspect(f)`,
`flatMap(f)` (later: needs a sequence of sequences).

**Decision 3: how adapters reach every sequence.** A ruleset cannot carry method bodies today, so `map` cannot be written once for
every type that has `next`. Options:
- (a) **free functions plus a pipe:** `filter(map(range(0, 10), sq), isOdd)`. Works now, reads inside out.
- (b) **a wrapper:** `seq(x)` wraps any sequence in `Seq<S, T>`, a struct that has all the adapters as methods and returns
  wrapped results: `seq(range(0, 10)).map(sq).filter(isOdd).sum()`. Works now; `range`, `walk` and the others return the
  wrapper already, so `seq(...)` is needed only around a user's own type.
- (c) **default methods in rulesets** (a language feature, as Rust traits have them): every type with `next` gets `map` and
  the rest.

Recommendation: (b) now. It needs no compiler change, and the chain reads left to right. (c) can come later without breaking (b).

### Consumers (end a chain)

`count()`, `sum()`, `product()`, `min()`, `max()` (`T?`), `minBy(less)`, `maxBy(less)`, `fold(init, f)`, `reduce(f)` (`T?`),
`first()`, `last()`, `nth(n)`, `find(p)`, `position(p)`, `any(p)`, `all(p)`, `forEach(f)`, `collect(alloc)` -> `Vec<T>`,
`collectString(alloc)` for `char`s, `partitionInto(p, alloc)` -> `(Vec<T>, Vec<T>)`.

### Example

```fool
#import @std:range;

fn sumOfOddSquares(limit: i64) -> i64 {
    return range(1, limit).map((x: i64) -> i64 { return x * x; })
                          .filter((x: &const i64) -> bool { return x % 2 == 1; })
                          .sum();
}

fn countLong(words: &const Vec<String>) -> usize {
    return words.walk().filter((w: &const *const String) -> bool { return (*w).len() > 5; }).count();
}
```

### Cost and safety

- **Speed target:** a chain like `sumOfOddSquares` must compile, in a release build, to the same loop as the hand-written one.
  Adapters are generic structs, specialized for each use; a lambda is a `{ code, environment }` pair, and once the adapter's
  `next` is inlined the code address is a constant, so LLVM calls it directly and inlines it. This is checked with a benchmark
  (hand loop vs. chain) before the module is called done; if it misses, the adapters take the function's type as a type
  parameter instead.
- **Lifetimes:** a lambda refers to captured variables by address and must not outlive the function that wrote it (a known,
  unchecked rule today). A chain built and consumed in one function is fine; **returning** a chain that holds a capturing lambda
  is the danger. Proposed: the checker rejects returning a value whose type holds a lambda with captures (the same check that
  returning a capturing lambda needs anyway).
- **No allocation** unless `collect` (or a set operation) is called, and then through the allocator passed in.

## 5. `@std:math`

Scalar functions, generic over the number types where that makes sense (`T: IsInteger`, `T: IsFloat`, `T: Ordered`).

| Group | Functions |
| --- | --- |
| Ordering | `min(a, b)`, `max(a, b)`, `clamp(x, lo, hi)`, `minOf(a, b, ...)`, `maxOf(...)` (packs) |
| Sign | `abs`, `signum`, `copySign` |
| Integer | `gcd`, `lcm`, `isPowerOfTwo`, `nextPowerOfTwo`, `log2Floor`, `isqrt`, `pow(base, exp)`, `divCeil`, `divFloor`, `modFloor` (`%` that is never negative for a positive divisor), `midpoint` (no overflow) |
| Bits | `popCount`, `leadingZeros`, `trailingZeros`, `rotateLeft`, `rotateRight`, `byteSwap`, `bitReverse` (LLVM intrinsics) |
| Overflow | `checkedAdd/Sub/Mul` -> `T?`, `wrappingAdd/Sub/Mul`, `saturatingAdd/Sub/Mul`, `overflowingAdd` -> `(T, bool)` |
| Floating point | `sqrt`, `cbrt`, `hypot`, `exp`, `exp2`, `ln`, `log2`, `log10`, `pow`, `sin`, `cos`, `tan`, `asin`, `acos`, `atan`, `atan2`, `sinh`, `cosh`, `tanh`, `floor`, `ceil`, `round`, `trunc`, `fract`, `fma`, `lerp`, `isNan`, `isInfinite`, `isFinite`, `toRadians`, `toDegrees`, `approxEqual(a, b, tolerance)` |
| Constants | `PI`, `TAU`, `E`, `SQRT_2`, `LN_2`, `LN_10` (as `f64`, and `F32_PI` and the rest as `f32`) |

How the floating point ones are made: `sqrt`, `fabs`, `floor`, `ceil`, `round`, `trunc`, `fma`, `copysign`, `minnum`/`maxnum`
are **LLVM intrinsics** (one instruction on x86-64 and AArch64, folded for constants); the rest call the **C library** (`sin`,
`exp`, ...) through `@extern("C")`, which every target links already. Both `f32` and `f64` forms (`sinf` / `sin`).

**Decision 4: how a library function reaches an LLVM intrinsic.** Fool has no way to name `llvm.sqrt.f64` today. Options:
- (a) an attribute on a declaration: `@intrinsic("llvm.sqrt") fn sqrt(x: f64) -> f64;` the code generator calls the intrinsic,
  spelled for the argument type; or
- (b) call the C library for these too (`sqrt` from libm): clang often turns that into the instruction, but not always, and not
  in constant folding.

Recommendation: (a). A declaration such as `@intrinsic("llvm.sqrt") pub fn sqrt(x: f64) -> f64;` has no body: the code
generator emits the LLVM built-in for the argument type (`llvm.sqrt.f64`) where it is called. Only `@std` modules may write the
attribute, so user code calls `sqrt` and never depends on LLVM's names, which can change between LLVM versions. The native
backend, which has no LLVM, calls the C library function of the same meaning instead.

**Decision 5: `constx` math (settled: all of it).** `constx R: f64 = sqrt(2.0);` and `constx` tables of `sin` values (a game
engine's lookup tables) are folded at compile time. The integer, bit and rounding functions are exact. `sin`, `exp`, `ln`, `pow`
and the other C library functions are folded with **foolc's own portable implementation** (a port of a correctly rounded libm,
such as CORE-MATH, or of FreeBSD's msun), never the host's C library, so a build on Windows and one on Linux give the same
constants. A folded value may differ in the last bit from the same call made at run time, which uses the target's C library;
the docs say so.

### 5a. Limits (`<climits>`, `<cfloat>`)

`@std:math:limits`, re-exported by `@std:math`, so `#import @std:math:limits;` takes only these. Every one is a `constx`, usable
in other `constx` and in array lengths.

| Kind | Constants |
| --- | --- |
| Signed | `I8_MIN`, `I8_MAX`, `I16_MIN`, `I16_MAX`, `I32_MIN`, `I32_MAX`, `I64_MIN`, `I64_MAX`, `I128_MIN`, `I128_MAX`, `ISIZE_MIN`, `ISIZE_MAX` |
| Unsigned | `U8_MIN`, `U8_MAX`, ... `U128_MAX`, `USIZE_MIN`, `USIZE_MAX` (the `_MIN`s are 0, there for symmetry) |
| Characters | `CHAR_MAX` (`'\u{10FFFF}'`) |
| Floating point | `F32_MAX`, `F32_MIN_POSITIVE`, `F32_EPSILON`, `F32_INFINITY`, `F32_NAN`, `F32_DIGITS`, and the same for `F64` |
| Generic | `minValue<T>()`, `maxValue<T>()`, `epsilon<T>()`: for generic code, where the type is a parameter |

`ISIZE_*` and `USIZE_*` follow the target (folded per target, as `usize` itself is).

`Math<SIMD>` stays as it is, as the home of the vectorized forms (`dot` in `@std:algo` uses it).

## 6. Not in this proposal

- **Random numbers** (`shuffle` needs one): a separate `@std:random` (a seedable fast generator such as xoshiro256**, plus the
  operating system's source for seeds).
- **Big integers, rationals, complex numbers, matrices:** later modules, on top of this one.
- **Parallel algorithms:** after `@std:async` has a thread pool.

## 7. Order of work

1. `@std:math` (no dependencies, and the algorithms use `min`/`max`/`abs`), with Decision 4.
2. `@std:algo` span methods and free functions, with Decision 1; tests against small hand-checked cases and against the C++
   results for random inputs.
3. `@std:range` with the wrapper (Decision 3b), then `for` over a `Seq` (Decision 2), then the speed check.
4. Docs: a section per module in `language.md`'s standard library part; README bullets.

## 8. Decisions needed

1. Arrays call span methods directly (`a.reverse()`), and `Vec` / `String` forward them: **yes / no**.
2. `for (x in s)` accepts any value with `next() -> T?`: **yes / no**.
3. Adapters through the `seq(...)` wrapper now, default methods in rulesets later: **yes / other**.
4. `@intrinsic("llvm.x")` on declarations, for `@std` only: **yes / use the C library**.
5. `constx` evaluation of every math function, `sin` and `exp` included, with foolc's own implementation: **settled, yes**.
6. Module names `@std:algo`, `@std:range`, `@std:math` (with `@std:math:limits`): **keep / rename**.
