# Async in Fool: design plan

Status: **building** (started 2026-12-25 with the defaults below; the open decisions in section 10 can still change names).
Built so far: async fns and `await`, cancellation by drop, `blockOn`, `join`, `sleep`, `spawnLocal` / `JoinHandle`, and the
spawn-borrow check with its levels (6.1, 6.3), and `scope` step 1 (6.2: children in the scope, polled by it; the call written
`scope((s: &Scope) capture=[...] { ... })`, since lambdas take a typed parameter and a capture list). Per-task wakers followed: a round polls only
what was woken. Then the Windows reactor: `blockOn` waits on an I/O completion port, and `AsyncFile` reads and writes are
overlapped operations completed there (section 6's buffer rule: the buffer moves into the operation; a dropped operation is
cancelled with `CancelIoEx` and freed when its completion comes). Linux waits in epoll and does file I/O through an io_uring
(raw system calls; submissions go to the kernel once per wait); macOS and the BSDs wait in a kqueue and do file I/O on the first
poll. `spawnBlocking(input, work)` runs a job on a thread of its own and wakes the reactor when it ends (a completion packet, an
eventfd, an `EVFILT_USER` event); the input moves in and the function captures nothing (the `sendable` check, until the
`Sendable` ruleset exists).
The local runtime keeps a queue of woken tasks, so a round polls only those (a waker adds its task once), and its timers sorted by
deadline, so the nearest is the first and the expired ones are a prefix.
The thread pool followed: `spawn(f)` queues a task for worker threads (`PoolRuntime::create(PoolConfig { .workers = n })
.blockOn(f)` sizes them; a plain `blockOn` starts one worker per logical processor at the first `spawn`). Pool and local tasks
share one reentrant runtime lock, which costs nothing while no pool runs; a task woken while a worker polls it is queued again
when that poll ends, never twice. A task header counts its references (the runtime's own and every clone of its waker) and is
freed, or kept for the next task while the pool runs, only when the last one goes, so a waker that another thread wakes late
never reaches freed memory. Without a pool, a wake from another thread goes to a queue under a lock of its own and ends the
runtime's wait in the reactor; the thread of `blockOn` takes the queue at the start of each round (`tests/run/async_remote_wake`). Idle workers sleep on a futex word; the thread of `blockOn` keeps the timers and the reactor, and is woken
there when a pool task finishes or a timer is added. `spawnBlocking` jobs now run on a pool of parked threads (up to 64).
TCP sockets (`async:net`: `TcpListener::bind`, `accept`, `TcpStream::connect`, `read`, `write`, `writeAll`, `parseAddr`) are
overlapped operations on the completion port on Windows (`AcceptEx`, `ConnectEx`, completions skipped when a call finishes at
once) and readiness-driven on Linux and macOS: each socket is registered once, edge-triggered, and an operation that would
block waits in its socket's read or write slot until the reactor retries it.
`AsyncMutex<T>` (`await m.lock()` gives a guard; waiters are served in order, the lock handed straight to the next) and bounded
channels (`channel<T>(n)` gives a `Sender<T>` that can be cloned and a `Receiver<T>`; `send` waits while full and gives false once
the receiver is gone, `recv` gives null once every sender is gone) work across workers; neither wakes a task while it holds its
own lock. `spawn` checks that the task's frame is Sendable (the `sendable` check): no raw pointer in its arguments or in a local
(by its written type, else the result type of the call that makes it, else its inferred type), directly, in a field of a class or
in a generic argument, unless the class pointed at is marked `@unsafe_sendable`. A generic class of the program is checked through
its fields with its arguments put in (`Holder<*u8>` is refused, `Holder<i64>` is not); a standard-library container through its
arguments (`Vec<*u8>` is refused); `Rc`, `Weak`, `MutexGuard` and `Scope` are always refused.
Not yet: work stealing, UDP and name lookup, and the `Shareable` ruleset.
Workarounds for the checks described here are collected in [workarounds.md](workarounds.md).

## 1. Goals

- **One model from a microcontroller to a 64-core server.** The language part (`async fn`, `await`, frames) needs no
  allocator, no OS and no runtime. Runtimes are ordinary library code on top of one small interface.
- **Zero cost when unused, small cost when used.** A chain of `await`s is one inline state machine, sized at compile time.
  A spawned task costs one allocation, made by the runtime, not by the language.
- **Freedom at every level.** You can use the default runtime in one line, configure a thread pool, assemble a runtime
  from parts, or poll frames yourself on bare metal.
- **Safe across threads by type.** A task that moves between threads must hold only values that can (`Sendable`), and the
  compiler checks that.

## 2. Layers

```
 your code       async fn / await / spawn / join / select / sleep / read / write
 ─────────────────────────────────────────────────────────────────────────────
 runtimes        @std:async:rt     LocalRuntime (1 thread) · PoolRuntime (work stealing) · your own
                 @std:async:io     Reactor (IOCP / epoll / kqueue) · TimerWheel
 ─────────────────────────────────────────────────────────────────────────────
 core            @std:async:core   Future<T> · Poll<T> · Context · Waker · WakerVTable
 ─────────────────────────────────────────────────────────────────────────────
 language        async fn → frame type (a state machine that implements Future<T>); await → poll in place
```

Only the bottom two layers are fixed. Everything above `core` can be replaced: a game engine can bring its own
frame-locked scheduler, and a kernel its own interrupt-driven one.

## 3. Syntax at four levels

### 3.1 Simple: one line in, `await` everywhere

```fool
#import @std:async;

async fn fetch(id: i32) -> i32 {
    await sleep(100ms);                 // gives the thread to other tasks for 100 ms
    return id * 10;
}

async fn app() -> i32 {
    var a = await fetch(1);             // one after the other: 200 ms in all
    var b = await fetch(2);
    var (c, d) = await join(fetch(3), fetch(4));   // both at once: 100 ms; a tuple (i32, i32)
    return a + b + c + d;
}

fn main() -> i32 {
    return block_on(app());             // the default runtime: one thread, IOCP / epoll underneath
}
```

`block_on` is the only bridge from ordinary code into async code. Inside async code you only write `await`.

### 3.2 Thread pool: many cores, configured once

```fool
#import @std:async;

async fn handle(conn: TcpStream) {
    var buf: [u8; 4096];
    while true {
        var n = await conn.read(&buf);
        if n == 0 { return; }
        await conn.writeAll(buf[0..n]);
    }
}

async fn serve() {
    var listener = await TcpListener::bind("0.0.0.0:8080");
    while true {
        var conn = await listener.accept();
        spawn(handle(conn));            // may run on any worker: `handle`'s frame must be Sendable
    }
}

fn main() -> i32 {
    var rt = PoolRuntime::create(PoolConfig {
        .workers = 8,                   // 0 = one per core
        .stackless = true,              // tasks are frames, never thread stacks
        .timerResolution = 1ms,
    });
    rt.blockOn(serve());
    return 0;
}
```

- `spawn(f)` → the task may move between workers, so `f` must be `Sendable` (checked).
- `spawnLocal(f)` → the task stays on the current worker and may hold non-`Sendable` values (an `Rc`, a raw handle).
- `spawnBlocking(fn)` → runs a blocking function on a separate thread pool and gives back a future of its result
  (file I/O on some systems, compression, a C library call).

### 3.3 Template: assemble a runtime from parts

`Runtime` is a generic class over three parts. The defaults are what `PoolRuntime` uses, and any part can be swapped for
yours, as long as it implements the part's interface.

```fool
#import @std:async;

pub class Runtime<S: Scheduler = WorkStealing, R: Reactor = OsReactor, T: Timers = TimerWheel> { ... }

// A game: tasks run only inside the frame, in a fixed budget, on the main thread.
class FrameScheduler {
    queue: Vec<TaskRef>;
    budget: Duration;
    // implements Scheduler: push(task), next() -> TaskRef?, park(timeout)
}

fn main() -> i32 {
    var rt = Runtime<FrameScheduler, OsReactor, TimerWheel>::create(FrameScheduler { .budget = 2ms });
    rt.spawn(loadLevel("forest"));
    while window.open() {
        input.poll();
        rt.runFor(2ms);                 // run ready tasks for at most 2 ms, then return
        world.update();
        renderer.draw();
    }
    return 0;
}
```

The three interfaces are small:

| Part | Interface | What it decides |
| :--- | :--- | :--- |
| `Scheduler` | `push(task)`, `next() -> TaskRef?`, `park(timeout)` | which ready task runs next, on which thread |
| `Reactor` | `register(source, interest, waker)`, `poll(timeout)` | which OS events wake which tasks |
| `Timers` | `insert(deadline, waker) -> TimerId`, `cancel(id)`, `next_deadline()`, `fire(now)` | when timers wake tasks |

Examples of parts you might write: a `PriorityScheduler` (audio first), a `NumaScheduler` (stay on one socket), an
`IoUringReactor`, a `SimReactor` for deterministic tests (time jumps instantly; no real sockets).

### 3.4 Bare metal: no allocator, no OS, you drive it

The language part works without any runtime. A frame is a plain value; you can put it in a static and poll it yourself.
The waker is yours too: here it sets a flag that an interrupt also sets.

```fool
#import @std:async:core;               // only Future, Poll, Context, Waker: no allocation anywhere

static var WOKEN: Atomic<bool> = Atomic<bool>::create(true);

// A leaf future written by hand: ready once the timer interrupt has fired.
class TimerTick: Future<void> {
    fired: *Atomic<bool>;
    pub fn poll(this &self, cx: &Context) -> Poll<void>;
}
fn TimerTick::poll(this &self, cx: &Context) -> Poll<void> {
    if (*self.fired).swap(false) { return Poll::Ready; }
    TIMER_WAKER = cx.waker().clone();     // the interrupt handler calls TIMER_WAKER.wake()
    return Poll::Pending;
}

async fn blink() -> ! {
    while true {
        led.toggle();
        await TimerTick { .fired = &TICK };
    }
}

static var TASK = blink();              // the frame lives in static memory: @size_of says how much

fn main() -> ! {
    const waker = Waker::fromFlag(&WOKEN);   // a waker that only sets WOKEN
    var cx = Context::create(&waker);
    while true {
        if WOKEN.swap(false) {
            TASK.poll(&cx);             // poll is callable here: TASK is a static, so it is never moved
        }
        wait_for_interrupt();           // sleep the core until any interrupt
    }
}
```

The whole runtime is the ten lines of `main`. The same `async fn` would run unchanged under `block_on` on a desktop.

## 4. What the compiler builds

### 4.1 An async fn becomes a frame type

```fool
async fn app(id: i32) -> i32 {
    var a = await fetch(id);
    var b = await fetch(a);
    return a + b;
}
```

is lowered to (shown as Fool-like pseudocode; the type has no name you can write):

```fool
struct app#Frame: Future<i32> {
    state: u32;                         // 0 = not started, 1 = waiting on the first fetch, 2 = on the second, 3 = done
    id: i32;                            // parameters
    a: i32;                             // locals that are alive across an await
    child: union {                      // only one await is in progress at a time, so children share storage
        f1: fetch#Frame;
        f2: fetch#Frame;
    };
}

fn app#Frame::poll(this &self, cx: &Context) -> Poll<i32> {
    {
        switch self.state {
            0 => { self.child.f1 = fetch(self.id); self.state = 1; goto s1; }
            1 => s1: {
                match self.child.f1.poll(cx) {
                    Poll::Pending  => return Poll::Pending,      // the next poll comes back here
                    Poll::Ready(v) => { self.a = v; drop(self.child.f1); }
                }
                self.child.f2 = fetch(self.a); self.state = 2; goto s2;
            }
            2 => s2: {
                match self.child.f2.poll(cx) {
                    Poll::Pending  => return Poll::Pending,
                    Poll::Ready(b) => { drop(self.child.f2); self.state = 3; return Poll::Ready(self.a + b); }
                }
            }
            3 => panic("polled after it finished"),
        }
    }
}
```

Points:

- **Size is static.** `@size_of(@type_of(app(1)))` = header + parameters + live locals + the largest child. A deep chain of
  awaits nests frames inside frames, so a whole task is one block.
- **Only what crosses an await is saved.** A temporary used between two awaits stays in a register or on the thread
  stack. The compiler's liveness analysis (MIR) decides which locals go in the frame.
- **Lowered in MIR, not with LLVM coroutines.** LLVM's coroutine frame size is only known after optimization, which rules
  out inline frames and static frames (bare metal).
- **Dropping a frame cancels it.** Its drop runs the destructors of exactly what is alive in its current state (the
  children, the saved locals). Cancellation is just `drop`; a socket read in progress deregisters itself in its own drop.
- **Recursion needs a box.** An async fn cannot await itself directly (its frame would contain itself). Write
  `await Box::pin(self_call(...))`, the same as Rust; the compiler's error says so.

### 4.2 The moving rule (instead of Rust's `Pin`)

A frame may hold a pointer into itself (`var r = &buf; await x; use(r)` saves both `buf` and `r`). Moving it after that
would leave `r` pointing at the old place. So:

- **Before the first poll a frame may move freely:** return it, store it, pass it to `spawn`.
- **Polling needs a place that will not move:** `poll` takes `this &self` on a type the compiler marks `@pinned` once
  polled. Only `await`, `block_on`, `spawn` (which moves it into the task's heap cell first) and a static or other fixed
  place may call `poll`. `var f = app(1); f.poll(&cx); var g = f;` is a compile error ("a frame cannot move after it was
  polled").

This keeps Rust's guarantee with no `Pin<&mut T>` type in user code.

## 5. Context: what it is and why every poll gets one

### 5.1 The problem it solves

When a leaf future (a timer, a socket read) cannot finish yet, it returns `Pending`. Someone must poll it again later,
**but only when it can make progress**: polling everything in a loop burns the CPU. The leaf knows *when* it can make
progress (the timer's deadline, the socket being readable), but not *who* is running it: which runtime, which task, which
thread. The `Context` is how the runner tells it.

### 5.2 Structure

```fool
pub class Context {
    waker: &const Waker;                // how to say "poll my task again"
    budget: *Budget?;                   // optional: cooperative fairness (see 5.4)
    ext: *void;                         // optional: the runtime's own data (task id, scheduler handle)
}

pub class Waker {                       // two pointers: works for every runtime without generics
    data: *void;                        // the runtime's handle to the task (a task header, a flag, a slot index)
    vtable: *const WakerVTable;
}

pub struct WakerVTable {
    clone: fn(*void) -> Waker;          // keep a copy (a task header's reference count goes up)
    wake: fn(*void);                    // schedule the task, consuming this waker
    wakeByRef: fn(*void);               // schedule the task, keeping this waker
    drop: fn(*void);                    // release the copy
}
```

Each runtime fills the vtable its own way:

| Runtime | `data` | `wake` does |
| :--- | :--- | :--- |
| Thread pool | pointer to the task's heap header | atomically mark it scheduled; push it on a worker's queue; unpark an idle worker |
| One thread | index of the task in a slab | push the index on the ready list |
| Bare metal | pointer to an `Atomic<bool>` | set the flag (the main loop wakes from `wait_for_interrupt`) |
| Test runtime | task id | record it, so tests can check "this future asked to be woken" |

### 5.3 The life of one wake-up

```
 task polls app#Frame ──► app polls fetch ──► fetch polls sleep(100ms)
                                                   │ deadline not reached
                                                   │ timers.insert(deadline, cx.waker().clone())
                                                   ▼
 task ◄── Pending ◄── Pending ◄──────────────── Pending        (the worker thread moves to other tasks)

 … 100 ms later: the reactor's poll(timeout) returns, timers.fire(now) calls waker.wake()
 wake(data) ──► task header marked scheduled ──► pushed on a run queue ──► a worker pops it

 task polls app#Frame again ──► state 1: polls fetch ──► polls sleep ──► Ready ──► … continues
```

Why it is passed down every poll instead of stored once:

- **The runner can change.** A task stolen by another worker is polled with that worker's context; a frame moved into a
  `spawn` gets a new waker. A leaf compares with `waker.willWake(&saved)` and re-registers only if it changed.
- **No globals or thread-locals.** Bare metal has none, and two runtimes in one process (a game's frame scheduler and a
  network pool) must not see each other's wakers.
- **It costs one pointer per poll call,** passed in a register.

### 5.4 Budget: fairness without preemption

A task that always finds data ready (a fast socket) would never return `Pending` and would starve others on its thread.
The runtime puts a budget in the context (for example 128 operations); each I/O leaf calls `cx.consume()` and returns
`Pending` (after waking itself) when it is spent. Tokio does the same. A bare-metal context passes no budget.

## 6. Spawned tasks: the heap cell

```
 TaskCell (one allocation per spawn, made by the runtime)
 ┌─────────────────────────────┐
 │ header                      │  state: atomic bits (scheduled, running, complete, cancelled, join-waiting)
 │                             │  refs: atomic count (the queue, wakers and the JoinHandle each hold one)
 │                             │  vtable: poll / drop / read-output for this frame type
 ├─────────────────────────────┤
 │ frame or output (a union)   │  the frame while running, the result once done
 └─────────────────────────────┘
```

`spawn` returns a `JoinHandle<T>`, which is itself a future: `await handle` gives the result (or the panic message);
dropping it detaches the task; `handle.cancel()` drops the frame at its next await.

### 6.1 The spawn-borrow rule

A spawned task runs on its own: the function that spawned it may return, and its locals go away, while the task still runs. So
**a frame given to `spawn` / `spawnLocal` must not borrow from its caller**:

```fool
async fn serve(cfg: &const Config) {
    var buf: [u8; 4096];
    spawnLocal(handle(&buf));         // error: the task borrows 'buf', a local of 'serve', which may end first
    spawnLocal(log(cfg.name));        // error: 'cfg.name' is a StringView into the caller's data
    spawnLocal(handle_owned(buf));    // fine: the array is moved into the task
    spawnLocal(log("started"));       // fine: a literal's view points at static data
}
```

What the check looks at, in the frame type of the future passed to `spawn` (its parameters and, through them, every field):

- **Refused:** a reference `&T` / `&const T`, a `StringView` or another view type, a struct, tuple, optional or enum holding one,
  and a generic argument that turns out to be one (checked when the generic code is instantiated, like `@pinned`).
- **Allowed:** owned values (`String`, `Vec<T>`, `Box<T>`), `Arc<T>`, references to statics and globals, and a string literal's
  view (the compiler knows it is static).
- **Raw pointers** `*T` are refused unless the pointee type is marked `@unsafe_sendable` or the check is turned off
  (section 6.3): a pointer says nothing about how long its target lives.
- The error names the path to the borrow: "'job.name' is a StringView: the task may outlive what it points at; pass a String,
  an Arc, or use 'scope' (see workarounds.md)".

Fool has no lifetimes, so the rule is coarse: it also refuses data that happens to live long enough (a local of `main`, a leaked
`Box`). If Fool ever gets lifetimes or regions, the rule can accept those without breaking code written for the strict rule.

### 6.2 `scope`: children that may borrow

`scope` runs child tasks that may borrow from the parent, because it does not return until every child has finished:

```fool
async fn checksum_all(files: &const Vec<String>) -> u64 {
    var total: u64 = 0;
    await scope(|s| {
        for (&const name in files) {
            s.spawn(add_checksum(name.asView(), &total));   // borrows `files` and `total`: fine inside a scope
        }
    });                                                      // every child is done here
    return total;
}
```

The danger is a parent that is **forgotten, not dropped**: Rust has no safe scoped spawn for futures because a future can be leaked
(`mem::forget`) while children on other threads still borrow its frame. Fool avoids it in two steps:

1. **First (built with the local runtime): children live inside the scope's frame.** The scope polls them itself, like `join`
   over a list. They run concurrently on the parent's thread, never on another one. If the parent is leaked, nothing polls the
   children any more, so nothing can touch the borrowed data: safe with no further rule. Cancelling the parent (dropping it)
   drops the children first.
2. **Later: parallel children** on the pool's threads. This needs the guarantee that a frame with live children is never leaked
   (no `@ptr_read` of it without a drop, no storing it where it is never dropped). That rule is decided before this step is built.

The IOCP buffer case follows the same idea: a read in flight keeps its buffer, and dropping the read cancels it and waits for the
OS to release the buffer before the frame is freed.

### 6.3 Turning checks off

Every check of this design that can refuse correct code can be lowered to a warning or turned off, for one compilation or for a
whole project. The checks are named:

| Check | What it refuses |
| :--- | :--- |
| `spawn-borrow` | a spawned frame that holds a reference, a view or a raw pointer (6.1) |
| `sendable` | a frame given to a thread pool that holds a value that is not `Sendable` (section 7) |
| `shareable` | `&const T` used from several threads when `T` is not `Shareable` (section 7) |
| `await-lock` | holding a blocking `MutexGuard` across an `await` (a warning by default) |

- **One compilation:** `foolc --check-level spawn-borrow=warn` (or `=off`, `=error`); several are separated by commas
  (`--check-level spawn-borrow=off,sendable=warn`). `--unchecked` is short for `=off` on every check above.
- **A project:** in `fool.toml` (or a personal `overwrite.toml`):

  ```toml
  [checks]
  spawn_borrow = "warn"     # "error" (default), "warn" or "off"
  sendable     = "error"
  await_lock   = "off"
  ```

  The command line wins over the file. A package's own `[checks]` apply to its own code only: a dependency cannot turn a check
  off for the project that uses it.
- A check that is off is still reported by `foolc --show-unchecked`, which lists every place it would have refused, so turning a
  check off never hides where the risk is.

## 7. Threads and safety

- **`Sendable`** (a ruleset): a type may move to another thread. Numbers, `Vec<T>` of sendable `T`, `Arc<T>`, `Mutex<T>` are;
  raw pointers and `Rc<T>` are not, unless a type opts in with `@unsafe_sendable`. A frame is sendable when every value it
  saves is.
- **`Shareable`**: `&const T` may be used from several threads (`Atomic`, `Mutex`, immutable data).
- `spawn` requires `Sendable`; `spawnLocal` does not. The error names the value that breaks it, and the await it is held
  across: "'rc' (Rc<Config>) is held across `await read(...)` on line 12, so `handle`'s frame is not Sendable".
- Async-aware locks: `await mutex.lock()` waits without blocking the worker. Holding a `std` (blocking) `MutexGuard`
  across an await is a warning.

## 8. What changes in the compiler

| Stage | Work |
| :--- | :--- |
| Checker | an `async fn` call has a frame type implementing `Future<T>`; `await` only inside `async fn`, on a `Future<T>`, gives `T`; the moving rule; `Sendable` for `spawn` |
| HIR | an await point (a new expression kind) keeps the child future and the resume target |
| MIR | the state machine transform: liveness across awaits → frame fields; resume blocks; the state switch; drop per state |
| LLVM | nothing new: the frame is a struct, `poll` an ordinary function |
| BMI | the frame type of an exported async fn (its layout is part of the interface, since callers embed it) |

## 9. Plan for this week (by 2026-12-31)

1. `@std:async:core`: `Future<T>`, `Poll<T>`, `Context`, `Waker`, `WakerVTable` (rewrite of today's skeleton).
2. Checker: frame types, `await` typing and placement, the moving rule.
3. MIR transform: state machine, frame layout, drop per state; tests on hand-written leaf futures.
4. `LocalRuntime`: `block_on`, `spawnLocal`, `JoinHandle`, `join`, a timer heap and `sleep`.
5. Windows reactor on IOCP: `TcpListener`, `TcpStream` read and write.
6. Run tests (frames nested 3 deep, 10 000 tasks, timers in order, cancellation by drop), docs.

After: `PoolRuntime` with work stealing (the WaveX design), `Sendable`, epoll and kqueue reactors, `select`, async locks
and channels, `scope`, `Runtime<S, R, T>` parts.

## 10. Open decisions

(Built with the proposed answer unless the user changes it.)

1. The four levels and the names above (`block_on`, `spawn` / `spawnLocal` / `spawnBlocking`, `PoolRuntime`, `Runtime<S, R, T>`).
2. The moving rule instead of a `Pin` type.
3. `Context` with `waker`, an optional `budget` and an `ext` slot.
4. `Sendable` / `Shareable` as compiler-checked rulesets.
5. Whether `async fn main()` should be allowed as shorthand for `block_on` (proposed: not at first).
6. The spawn-borrow rule (6.1), `scope` with children in the parent's frame first (6.2), and the check levels (6.3).
