# Workarounds

Fool's checks refuse some correct programs, because they are simple rules rather than full proofs. This page lists, for each such
check, what it refuses, the usual ways around it, and how to turn it down when you know better. A check is named so you can
turn it down for one compilation (`foolc --check-level name=warn`) or a whole project (`[checks]` in `fool.toml`); see
"Turning checks off" at the end.

---

## Moves and copies

### "use of moved value" after passing a value that needs dropping

A `String`, a `Vec`, a type with a `dtor` or a `@no_copy` type has one owner; passing it moves it.

| Workaround | When |
| :--- | :--- |
| Pass a reference: `f(&s)` / `f(&const s)` | the callee only looks at it or changes it in place |
| Build a copy: `f(String::fromView(s.asView()))` | the callee must own its own copy |
| Assign it again: `s = String::fromView("...");` | the variable is used again after the move |

### "cannot move 'x' out of its object"

A field that needs dropping cannot be moved out alone (the object would be left half empty).

| Workaround | When |
| :--- | :--- |
| Borrow it: `&holder.x` | you only need to look at it |
| Take the whole value apart: `var { x, .. } = holder;` | you are done with `holder`; the other fields are dropped |
| Make the field optional and take it: `holder.x` as `T?`, replaced by `null` | the object must stay usable |

### "'T' is @pinned"

A pinned value never moves. Reach it through a reference (`&a`), keep a pointer to it in containers (`Vec<*T>`), and build it
in its final place with its constructor.

---

## Async

### `spawn-borrow`: "the task may outlive what it points at"

A spawned task must not hold references, views (`StringView`) or raw pointers into its caller's data (design-async.md 6.1).

| Workaround | Cost | When |
| :--- | :--- | :--- |
| Move the data in: `spawn(handle(buf))` | none (a move) | the caller no longer needs it |
| Pass an owned copy: `spawn(log(String::fromView(name)))` | one allocation and copy | small data |
| Share it with `Arc<T>`: `spawn(work(cfg.clone()))` on an `Arc<Config>` | one allocation, a reference count | several tasks read the same data |
| Use `scope`: `await scope(\|s\| { s.spawn(work(&data)); })` | none; children share the parent's thread for now | the parent can wait for the children |
| Put it in a static or global | none | data that lives for the whole program (configuration, tables) |
| Turn the check down: `--check-level spawn-borrow=warn` or `[checks] spawn_borrow = "warn"` | you take the responsibility | you know the data outlives the task (a local of `main` that waits for every task) |

A string literal is fine as it is: `spawn(log("started"))` borrows static data. (`Arc<T>` is not in the standard library yet;
until it is, move the data in, use `scope`, or use a static. `Box<T>` is in `@std:core`.)

### `sendable`: "the frame is not Sendable"

A task given to a thread pool may run on another thread, so everything it holds across an `await` must be `Sendable`
(design-async.md section 7).

| Workaround | When |
| :--- | :--- |
| Use `spawnLocal` | the task can stay on the current thread |
| Replace `Rc<T>` with `Arc<T>`, a plain `T` shared by threads with `Mutex<T>` or atomics | the value really is shared across threads |
| Drop the value before the `await` (end its block first) | it is only needed before the `await` |
| Mark the type `@unsafe_sendable` | you have made it thread safe yourself (a C handle the library documents as thread safe) |
| Turn the check down: `--check-level sendable=warn` | prototyping on one thread; never for code that ships |

### `await-lock`: holding a blocking lock across `await` (a warning)

A `MutexGuard` held across an `await` blocks the whole worker thread while the task sleeps. Use the async lock
(`await mutex.lock()`), or release the guard before the `await` by ending its block.

### `lambda-escape`: a lambda that captures, kept past what it captures

A lambda with `capture=[...]` refers to the captured variables by address. It cannot be returned (also inside a view or a
struct), stored in a field or element through a reference, or given to a variable that lives longer than what it captures.

| Workaround | When |
| :--- | :--- |
| Pass the values as parameters instead of capturing them | the lambda is returned or stored |
| Capture nothing and copy what it needs into a struct passed along with it | the data must travel with the function |
| Return the result of the chain (`count()`, `collect()`) instead of the chain | a view built with a capturing lambda |
| Declare the variable in the same block as what is captured | a variable that only lives in that block |
| Turn the check down: `--check-level lambda-escape=warn` | you know the captured variables outlive every call |

### Recursion: "an async fn cannot await itself"

Its frame would contain itself. Box the recursive call: `await Box::pin(walk(child))`, which puts that frame on the heap.

---

## Turning checks off

| Where | How | Scope |
| :--- | :--- | :--- |
| One compilation | `foolc --check-level spawn-borrow=warn,sendable=off` | this run only |
| Every named check at once | `foolc --unchecked` | this run only |
| A project | `[checks]` in `fool.toml`: `spawn_borrow = "warn"` (`"error"`, `"warn"`, `"off"`) | the project's own code |
| Your machine only | the same `[checks]` table in `overwrite.toml` | your builds of the project |

- The command line wins over the files; `overwrite.toml` wins over `fool.toml`.
- A package's `[checks]` apply to its own code only: a dependency cannot switch a check off for you.
- `foolc --show-unchecked` lists every place a check that is turned down would have refused, so the risky spots stay findable.

The checks and their flags arrive with the features they guard: `spawn-borrow` with the first async runtime, `sendable`,
`shareable` and `await-lock` with the thread pool, `lambda-escape` with the first escape rule for lambdas.
