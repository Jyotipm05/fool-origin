# Design: algorithms, ranges and math (proposal)

Status: **accepted, every decision settled; `@std:math` (section 5), `@std:range` and `@std:algo` (section 3, see language.md for what is left) are built.** It lists what the standard library would offer, the shape of each part, and the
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
@std:range    lazy sequences: sources (ranges, iter), adapters (map, filter, take, zip, ...), consumers (sum, collect, ...)
@std:math     scalar math: min/max/clamp, abs, integer math, floating point functions, constants, overflow-aware arithmetic
```

Each is its own module, as `@std:crypto` and `@std:toml` are, so a program that needs only `min` does not pull in ranges.
`@std:algo` and `@std:range` import `@std:core`; neither imports the other.

## 3. `@std:algo`: eager algorithms

### Free functions, and members where the container knows better

Algorithms are **free functions** in `@std:algo`: `sort(&v)`, `reverse(&a)`, `find(&v, x)`, `merge(&a, &b, sink)`. One generic
function serves every container whose elements lie side by side, through one ruleset:

```fool
ruleset Contiguous<C, T> {                  // Span<T>, Vec<T>, String (T = char8), and every [T; N] (the compiler's own)
    fn asSpan(this &self) -> Span<T>;
}
```

A user's own algorithm is written the same way, and looks the same at the call. The methods `Span` has today (`sort`,
`binarySearch`, `lowerBound`, ...) stay, so nothing written now breaks; no new algorithm is added as a member of `Span`.

**Containers keep the operations their structure makes faster.** A linear `find` is right for a vector and wrong for a
`TreeMap` (O(log n)) or a `HashSet` (O(1)). So the lookups and changes that depend on how a container stores its elements are
**members**, named by generic interfaces that every container implements its own way:

```fool
pub interface Searchable<T> {
    fn contains(this &const self, x: &const T) -> bool;
    fn count(this &const self, x: &const T) -> usize;
}
pub interface Growable<T> {
    fn insert(this &self, x: T) -> bool;
    fn remove(this &self, x: &const T) -> bool;
}
```

`Vec`, `Span` and arrays implement `Searchable` with a linear scan, `TreeMap`/`TreeSet` with the tree, `HashMap`/`HashSet` with the
hash (`find` itself stays a member with each container's own result: an index for a vector, the value for a map). Generic code
asks for the interface and calls the member, which is specialized per type, so it is never the slow one:

```fool
fn hasAll<C: Searchable<i32>>(c: &const C, wanted: &const Span<i32>) -> bool {
    return all(wanted, (x: &const i32) capture=[c] -> bool { return c.contains(x); });
}
```

The free `find(c, x)` / `contains(c, x)` work on `Contiguous` containers only; there is nothing to forward, so `@if` needs no
ruleset test.

**Decision 1 (settled: interfaces).** Interfaces name the capability (a container opts in with `impl Searchable<T> for ...`)
and generic code calls the member. C++ does it differently: `std::find` is always linear, `std::set::find` is the member, and the
programmer picks; generic C++ code that wants the fast one tests with `if constexpr (requires { c.find(x); })`, or the library
hides the choice in a "customization point object" (as `std::ranges::begin` prefers a member and falls back to a free function).
The interface gives the same speed with no test.

### Where results go: sinks (C++'s inserters)

An algorithm that produces elements writes them into a **sink**, the counterpart of C++'s output iterators:

```fool
ruleset Sink<S, T> {
    fn put(this &self, value: T);
}
```

| Sink | Does | C++ |
| --- | --- | --- |
| `appendTo(&v)` | `v.push(x)` | `std::back_inserter` |
| `prependTo(&d)` | at the front of a deque | `std::front_inserter` |
| `insertInto(&c)` | `c.insert(x)`: a set, a map of pairs | `std::inserter` |
| `writeTo(span)` | the next element of a span; stops the program past its end | a plain output iterator |
| `countInto(&n)` | counts and drops the values | |

So `copy(&from, appendTo(&v))`, `setUnion(&a, &b, insertInto(&set))`, `merge(&a, &b, writeTo(out))`. A sink is a small struct
holding a reference; the call is inlined like the lambdas in section 4.

### Spans: cutting from the start or the end

`Span` has only `slice(start, end)` today. Added as members (they are what a view is, not algorithms), with one vocabulary,
`front` and `back`:

| Member | Gives | C++ / Rust |
| --- | --- | --- |
| `front()`, `back()` | `&T`: the first or last element | `span::front`, `back` |
| `first(n)`, `last(n)` | a span of the first or last `n` | `span::first`, `last` |
| `dropFront(n)`, `dropBack(n)` | a span of all but the first or last `n` | `subspan(n)`; Rust `&s[n..]` |
| `cutFront(n)`, `cutBack(n)` | shrink this span in place | `string_view::remove_prefix` / `remove_suffix` |
| `splitAt(i)` | `(Span<T>, Span<T>)` | Rust `split_at` |
| `stripFront(p)`, `stripBack(p)` | the rest, or null when it does not start (end) with `p` | Rust `strip_prefix` |

`slice(start, end)` stays. Past the end (`first(n)` with `n > len()`) stops the program with the place and the length, as an
array index does.

### The list

Names follow Fool's existing camelCase. A predicate is `fn(&const T) -> bool`; positions are `usize?` (null when not found).
`c` is anything `Contiguous`; `m` marks the functions that forward to a container's member.

**Queries**

| Function | Result | C++ / note |
| --- | --- | --- |
| `find(c, x)` m, `findIf(c, p)`, `findLast(c, x)`, `findLastIf(c, p)` | `usize?` (a member's own result when forwarded) | `find`, `find_if`, `find_last` |
| `contains(c, x)` m | `bool` | |
| `count(c, x)` m, `countIf(c, p)` | `usize` | |
| `all(c, p)`, `any(c, p)`, `none(c, p)` | `bool` | `all_of`, `any_of`, `none_of` |
| `startsWith(c, s)`, `endsWith(c, s)` | `bool` | |
| `search(c, s)`, `searchLast(c, s)` | `usize?` | a sub-sequence (`search`, `find_end`) |
| `minIndex(c)`, `maxIndex(c)`, `minMaxIndex(c)` | `usize?`, `(usize, usize)?` | `min_element`, ...; `...By(c, less)` forms |
| `lowerBound(c, x)` m, `upperBound(c, x)` m, `equalRange(c, x)`, `binarySearch(c, x)` | | sorted data |
| `isSorted(c)`, `isSortedUntil(c)` | | |
| `equal(a, b)`, `mismatch(a, b)` -> `usize?`, `lexCompare(a, b)` -> `i32` | | |
| `includes(a, b)` | `bool` | sorted |

**Changing the elements in place**

| Function | C++ / note |
| --- | --- |
| `sort(c)`, `stableSort(c)`, `sortBy(c, less)`, `sortByKey(c, key)` | |
| `partialSort(c, k)`, `nthElement(c, k)` | |
| `fill(c, x)`, `fillWith(c, f)`, `iota(c, start)` | `fill`, `generate`, `iota` |
| `reverse(c)`, `rotateLeft(c, n)`, `rotateRight(c, n)` | `rotate` |
| `swapRanges(a, b)` | same length, else the program stops |
| `replace(c, old, new)`, `replaceIf(c, p, new)`, `apply(c, f)` | `apply` is an in-place `transform` |
| `partition(c, p)` -> `usize`, `stablePartition(c, p)` -> `usize` | the split point |
| `unique(c)` -> `usize` | as C++: the kept elements move to the front |
| `nextPermutation(c)`, `prevPermutation(c)` -> `bool` | |
| `shuffle(c, rng)` | needs `@std:random` (section 6) |

**Inserting and removing** belong to the container (only it can grow or shrink its storage):
`Vec` gets the members `insertAt(i, x)`, `removeAt(i)`, `removeRange(from, to)`, `retain(p)`, `removeIf(p)`, `dedup()`,
`truncate(n)`, `extend(c)`; the free `insert(&c, x)` and `remove(&c, x)` forward to the container's member (m), as `find` does.

**Producing elements (into a sink)**

| Function | C++ / note |
| --- | --- |
| `copy(c, sink)`, `copyIf(c, p, sink)` | |
| `transform(c, f, sink)` | |
| `merge(a, b, sink)` | sorted inputs |
| `setUnion`, `setIntersection`, `setDifference`, `setSymmetricDifference` (a, b, sink) | sorted |
| `partitionCopy(c, p, yes, no)` | |
| `uniqueCopy(c, sink)`, `reverseCopy(c, sink)`, `rotateCopy(c, n, sink)` | |

**Numeric**

| Function | Note |
| --- | --- |
| `sum(c)`, `product(c)` | integer overflow wraps as `+` does in release builds |
| `fold(c, init, f)` | `accumulate` / `reduce` |
| `prefixSum(c, sink)`, `inclusiveScan(c, f, sink)`, `exclusiveScan(c, init, f, sink)` | |
| `dot(a, b)` | `inner_product`; uses `Math<SIMD>` for `f32` |
| `adjacentDifference(c, sink)` | |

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

A **view** (`View<S, T>`, as C++20's `std::views`) is the lazy object everything is applied to: it wraps a sequence, costs
nothing to make, owns no elements, and has every adapter and consumer as a method. `walk()`, the ranges and every adapter give
views. `Iter<T>` and `ConstIter<T>` are left exactly as they are (positions and the `hasNext`/`next` walk of `for`): views are a
separate, simpler type, so neither design complicates the other.

One call per element, as Rust's `Iterator` has. Today's `Iter<T>` uses two calls (`hasNext`, then `next` returning `&T`), which
does not fit computed values: `map` makes new values, it has nothing to return a reference to. Borrowed elements are pointers,
`*const T?` (a nullable pointer, so no extra flag), so walking a vector copies nothing.

**Decision 2: `for (x in s)` accepts a `Seq`.** Today `for` calls `iter()` and walks with `hasNext`/`next`. Proposed: if the value
is a view, or has a `next() -> T?` method, `for` uses it:
`for (x in range(0, 10).filter(isOdd)) { ... }`. The old form stays, so nothing written today breaks.

One object (`iter()`, C++20's ranges, Rust's iterators) rather than a `begin`/`end` pair for walking: it carries its own end, so
two positions of different containers cannot be mixed up, it is one value to hand to an adapter, and its bounds are checked in
one place. The `begin()`/`end()` positions stay for work that needs a position (insert here, the distance between two places,
an algorithm on a sub-range): C++20 itself kept both.

### Sources

| Source | Gives |
| --- | --- |
| `range(a, b)`, `rangeInclusive(a, b)`, `rangeStep(a, b, step)` | integers, `a` up to (not including) `b` |
| `s.walk()` on a span, array, vector or string | a view of `*T`, the elements in order (Fool is mutable by default) |
| `s.walkConst()` | a view of `*const T`, read-only |
| `.rev()` on those | from the last element (they know both ends) |
| `view(x)` | a view of a user's own sequence (anything with `next() -> T?`) |
| `repeat(x)`, `repeatN(x, n)` | |
| `generate(f)` | `f()` each time; null ends it |
| `s.windows(n)`, `s.chunks(n)` | spans of `n` elements (overlapping or not), from a span |
| `text.chars()`, `text.lines()`, `text.split(sep)` | for `StringView` (some exist as methods; they would also be sequences) |

### Ranges written as literals

`..` is already an operator the parser reads (it has had no meaning since `for` stopped using it). Proposed:

| Written | Is | Same as |
| --- | --- | --- |
| `a..b` | `a`, `a + 1`, ..., `b - 1` | `range(a, b)` |
| `a..=b` | ... and `b` too | `rangeInclusive(a, b)` (`..=` is a new token) |
| `(a..b).stepBy(k)` | every `k`-th | `rangeStep(a, b, k)` |

So `for (i in 0..n)`, `(1..=100).filter(isPrime).count()`, `sum(&{ 3, 1, 4 })`... A value in braces gets its type from where it
goes, so a literal list becomes a sequence through an array: `([i32; 3]){ 3, 1, 4 }` is too long, and `{ 3, 1, 4 }.walkConst()`
has no type to start from. Proposed: `@list(3, 1, 4)` makes a `[T; N]` (T from the elements, N their count), so
`@list(3, 1, 4).walkConst().max()` works. **Decision 7: `a..b` and `a..=b` as range literals** (a language change: the meaning
of an operator), and `@list(...)` for an array from its elements.

### Adapters (methods every `Seq` has)

`map(f)`, `filter(p)`, `filterMap(f)` (f returns `U?`), `take(n)`, `skip(n)`, `takeWhile(p)`, `skipWhile(p)`, `enumerate()`
(gives `(usize, T)`), `chain(other)`, `stepBy(n)`, `inspect(f)`, `flatMap(f)` (later: needs a sequence of sequences).

**`zip(a, b, ...)`**, as C++23's `std::views::zip`: a free function taking any number of containers or views (a pack), giving
a view of tuples of their elements, as long as the shortest: `for ((x, y, z) in zip(&xs, &ys, &zs)) { ... }`. Its elements are
pointers into the inputs, so writing `*x = ...` changes `xs` (read-only inputs give `*const` ones).

**Decision 3: how adapters reach every sequence: through the view (settled).** A ruleset cannot carry method bodies, so `map`
is written once, on `View`. Every source gives a view, and `view(x)` makes one of a sequence type a user writes. If rulesets
ever get default methods (as Rust traits have), a user's type could get the adapters without `view(...)`; nothing else would
change.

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
    return words.walkConst().filter((w: &const *const String) -> bool { return (*w).len() > 5; }).count();
}
```

### More examples, on vectors and arrays

```fool
const passed = scores.walkConst().filter((s: &const *const i32) -> bool { return **s >= 50; }).count();

// two (or more) sequences side by side, as C++23's views::zip
for ((x, y) in zip(&xs, &ys)) { plot(*x, *y); }

// the dot product has its own function in @std:algo
const d = dot(&a, &b);

// a moving average over 3 samples: windows are spans
samples.asSpan().windows(3).map((w: Span<f64>) -> f64 { return sum(w) / 3.0; }).forEach(plot);

// the position of the first negative number, and the last three readings, newest first
const firstBad = readings.walkConst().position((r: &const *const i32) -> bool { return **r < 0; });
for (r in readings.walkConst().rev().take(3)) { show(*r); }

// a block at a time, as SHA-256 reads its input; the last block may be shorter
data.asSpan().chunks(64).forEach((block: Span<u8>) capture=[hasher] { hasher.update(&block); });

// double every element in place, then keep the large ones in a new vector
values.walk().forEach((p: *i64) -> void { *p = *p * 2; });
const large = values.walkConst().filter(isLarge).map(deref).collect(&HEAP);

// numbered lines
for ((i, line) in text.lines().enumerate()) { println("{}: {}", i + 1, line); }
```

### Cost and safety

- **Speed: consumers push, `for` pulls.** Measured (release build, clang `-O2`, x86-64, the sum of the odd squares below 10^9):

  | Form | Time |
  | --- | --- |
  | hand-written loop (Fool, and C++: the same) | 0.57 s |
  | Fool chain pulled through `next() -> T?` | 2.5 s |
  | C++20 `views::iota \| views::filter \| views::transform` | 1.44 s |
  | Fool chain pushed: the source runs a plain loop, each stage a lambda | **0.57 s** |

  In both pulled forms every lambda is inlined (no call is left); the cost is the loop's shape: `filter`'s inner loop and the
  `T?` handed back at each step keep LLVM from making one simple loop of it. So every adapter has two ways to run:
  `next()` (pull: `for (x in s)`, `zip`, and anything that must stop and resume) and `forEachWhile(f)` (push: the source loops,
  and each stage calls the next; `f` returns `false` to stop early, as Rust's `try_fold`). The consumers (`sum`, `count`, `fold`,
  `find`, `any`, `all`, `collect`, ...) use the push form, which compiles to the hand loop; `take(n)` and `takeWhile` stop through
  the `false`. The benchmark stays in the test suite as the acceptance check.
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

1. `@std:math` and `@std:math:limits` (no dependencies, and the algorithms use `min`/`max`/`abs`), with `@intrinsic`
   (Decision 4) and `constx` evaluation of the math functions with foolc's own implementation (Decision 5).
2. `@std:algo` free functions, sinks and the new span and `Vec` members, with the interfaces; tests against small hand-checked cases and against the C++
   results for random inputs.
3. `@std:range` with views (pushed consumers, pulled `for`), `zip`, then `for` over a view (Decision 2), the `a..b` / `a..=b`
   literals and `@list(...)` (Decision 7), then the speed check against the hand loop.
4. Docs: a section per module in `language.md`'s standard library part; README bullets.

## 8. Decisions

Settled: Decision 1 through interfaces (`Searchable`, `Growable`); lazy pipelines are methods (`range(1, n).filter(f).map(g).sum()`); eager algorithms are free functions over
`Contiguous`, forwarding to a container's own member where it has one; results go into sinks; `constx` evaluates every math
function (section 5); `@intrinsic` for `@std` only (section 5). Arrays no longer need to forward span methods (the old
Decision 1): they meet `Contiguous` built in.

2. `for (x in s)` accepts a view or any value with `next() -> T?`: **settled, yes**.
3. Adapters as methods of a lazy `View`, made by `walk()` / `walkConst()` / `view(x)`, `iter()` left as it is: **settled**.
6. Module names `@std:algo`, `@std:range`, `@std:math` (with `@std:math:limits`): **settled, keep**.
7. `a..b` / `a..=b` range literals and `@list(...)`: **settled, yes**.

(All settled; their numbers are kept so the sections above still match.)
