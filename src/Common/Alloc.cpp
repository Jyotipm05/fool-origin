/**
 * @file Alloc.cpp
 * @brief foolc's own small-object allocator: it replaces the global operator new and delete.
 * @details The compiler makes millions of small allocations (strings, vectors, nodes, map entries) and frees most of them late or
 * never; the Windows heap takes a lock and walks its lists for each one. This allocator serves sizes up to kMaxSmall from size
 * classes instead:
 *  - one address range is reserved at the first allocation (kReserve bytes, nothing committed) and committed in kCommitStep steps;
 *  - the range is cut into kPageSize pages, and each page holds objects of one size class only; a byte per page (s_page_class)
 *    records the class, so an unsized delete finds the size from the address alone;
 *  - each thread has a free list and a bump region per class, so new and delete take no lock and make no system call in the
 *    common case; a thread takes fresh pages from the shared range with one atomic add;
 *  - an object freed on another thread goes to that thread's list (memory moves between threads, it is never lost); when a
 *    thread ends, its lists go to a shared pool, from which other threads refill.
 * Larger blocks, alignments above 16 and anything once the range is used up go to malloc / free; an address outside the range is
 * by construction one of those. Pages are never given back to the system: the compiler is a short-lived process.
 *
 * Other modules (Windows, /MD): the replacement covers foolc.exe only; msvcp140.dll and vcruntime140.dll keep their own operator
 * new, which calls malloc. A block made by a DLL and freed here is safe (outside the range, so it goes to free). The other way, a
 * block made here and freed inside a DLL, would reach the CRT heap's free with a foreign pointer; the MSVC STL does not hand such
 * ownership across: its containers, strings, std::thread's start record and std::function allocate and free in inline header
 * code (so in foolc.exe), a facet is deleted through its virtual deleting destructor, which lives in the module that defined
 * its vtable and made it, and the filesystem and locale entry points of msvcp140 take caller buffers. On ELF and Mach-O targets
 * the replacement interposes for libstdc++ / libc++ as well, so there is one allocator for the whole process.
 * Built only when FOOL_ALLOCATOR is ON (CMakeLists.txt); with it OFF the C runtime's operator new is used.
 */

#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>

#if defined(_WIN32)
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <malloc.h>
#else
#  include <sys/mman.h>
#endif

namespace {

constexpr size_t kPageShift = 16;
constexpr size_t kPageSize = size_t{1} << kPageShift;        // 64 KiB, one size class per page
constexpr size_t kReserve = size_t{64} << 30;                 // 64 GiB of address space, committed on demand
constexpr size_t kPageCount = kReserve >> kPageShift;
constexpr size_t kCommitStep = size_t{4} << 20;               // commit 4 MiB at a time
constexpr size_t kMaxSmall = 32 * 1024;
constexpr size_t kAlign = 16;

// Size classes: 16-byte steps up to 1 KiB (64 classes), then four per doubling up to 32 KiB (20 classes). Class 0 is unused, so
// a zero byte in s_page_class means "not a small-object page".
constexpr unsigned kLinearClasses = 1024 / 16;
constexpr unsigned kClassCount = kLinearClasses + 20 + 1;

constexpr unsigned class_of(size_t n) noexcept {
    if (n <= 1024) return n == 0 ? 1u : static_cast<unsigned>((n + 15) >> 4);
    // n in (2^k, 2^(k+1)] with k >= 10: four classes per doubling.
    unsigned k = 63u - static_cast<unsigned>(std::countl_zero(static_cast<std::uint64_t>(n - 1)));     // 2^k < n <= 2^(k+1)
    size_t quarter = size_t{1} << (k - 2);
    unsigned step = static_cast<unsigned>((n - 1 - (size_t{1} << k)) / quarter);  // 0..3
    return kLinearClasses + (k - 10) * 4 + step + 1;
}

constexpr size_t size_of_class(unsigned c) noexcept {
    if (c <= kLinearClasses) return size_t{c} << 4;
    unsigned i = c - kLinearClasses - 1;            // 0..19
    unsigned k = 10 + i / 4;
    return (size_t{1} << k) + (i % 4 + 1) * (size_t{1} << (k - 2));
}

static_assert(class_of(1) == 1 && class_of(16) == 1 && class_of(17) == 2 && class_of(1024) == kLinearClasses);
static_assert(size_of_class(class_of(1025)) == 1280 && size_of_class(class_of(1280)) == 1280);
static_assert(size_of_class(class_of(2048)) == 2048 && size_of_class(class_of(2049)) == 2560);
static_assert(class_of(kMaxSmall) == kClassCount - 1 && size_of_class(kClassCount - 1) == kMaxSmall);

struct FreeNode { FreeNode* next; };

/// A tiny lock for the rare shared paths (committing memory, the pool of ended threads' lists); it never allocates.
struct SpinLock {
    std::atomic_flag flag = ATOMIC_FLAG_INIT;
    void lock() noexcept { while (flag.test_and_set(std::memory_order_acquire)) { while (flag.test(std::memory_order_relaxed)) {} } }
    void unlock() noexcept { flag.clear(std::memory_order_release); }
};

// Start of the reserved range; null until the first allocation (or if reserving failed). Atomic because page_of() reads it on any
// thread; relaxed loads suffice there, since a pointer being freed was handed over with its own happens-before.
std::atomic<char*> s_base{nullptr};
std::atomic<size_t> s_next_page{0};              // pages handed out so far
size_t s_committed = 0;                          // bytes committed from s_base, guarded by s_commit_lock
std::atomic<size_t> s_committed_fast{0};         // a lock-free copy of s_committed for the fast check
SpinLock s_commit_lock;
SpinLock s_pool_lock;
FreeNode* s_pool[kClassCount] = {};              // lists of threads that ended
unsigned char s_page_class[kPageCount];          // class of each page; zero-initialized, touched only for pages in use

std::atomic<int> s_init_state{0};                // 0 not yet, 1 in progress, 2 done

bool reserve_range() noexcept {
#if defined(_WIN32)
    char* base = static_cast<char*>(VirtualAlloc(nullptr, kReserve, MEM_RESERVE, PAGE_NOACCESS));
#else
    void* p = mmap(nullptr, kReserve, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    char* base = p == MAP_FAILED ? nullptr : static_cast<char*>(p);
#endif
    s_base.store(base, std::memory_order_release);
    return base != nullptr;
}

bool commit(char* at, size_t bytes) noexcept {
#if defined(_WIN32)
    return VirtualAlloc(at, bytes, MEM_COMMIT, PAGE_READWRITE) != nullptr;
#else
    return mprotect(at, bytes, PROT_READ | PROT_WRITE) == 0;
#endif
}

void ensure_init() noexcept {
    if (s_init_state.load(std::memory_order_acquire) == 2) return;
    int expected = 0;
    if (s_init_state.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
        reserve_range();
        s_init_state.store(2, std::memory_order_release);
    } else {
        while (s_init_state.load(std::memory_order_acquire) != 2) {}
    }
}

/// A fresh page for size class @p cls, or null when the range is used up (or could not be reserved / committed).
char* take_page(unsigned cls) noexcept {
    ensure_init();
    char* base = s_base.load(std::memory_order_acquire);
    if (base == nullptr) return nullptr;
    size_t index = s_next_page.fetch_add(1, std::memory_order_relaxed);
    if (index >= kPageCount) return nullptr;
    size_t end = (index + 1) << kPageShift;
    if (end > s_committed_fast.load(std::memory_order_acquire)) {
        s_commit_lock.lock();
        while (s_committed < end) {
            if (!commit(base + s_committed, kCommitStep)) { s_commit_lock.unlock(); return nullptr; }
            s_committed += kCommitStep;
        }
        s_committed_fast.store(s_committed, std::memory_order_release);
        s_commit_lock.unlock();
    }
    s_page_class[index] = static_cast<unsigned char>(cls);
    return base + (index << kPageShift);
}

struct ThreadCache {
    FreeNode* free[kClassCount];
    char* bump[kClassCount];
    char* bump_end[kClassCount];
    bool armed;         // the thread's flusher is registered (it runs at thread exit)
    bool dead;          // set once the thread's flusher has run: later frees on this thread go to the shared pool
};

// Trivially constructible and destructible, so it is usable at any point of the thread's life, even during TLS destruction.
thread_local ThreadCache t_cache;

void pool_push(unsigned cls, FreeNode* node) noexcept {
    s_pool_lock.lock();
    node->next = s_pool[cls];
    s_pool[cls] = node;
    s_pool_lock.unlock();
}

/// Moves this thread's free lists to the shared pool when the thread ends.
struct ThreadFlusher {
    bool touched = false;
    ~ThreadFlusher() {
        ThreadCache& c = t_cache;
        s_pool_lock.lock();
        for (unsigned cls = 1; cls < kClassCount; ++cls) {
            FreeNode* list = c.free[cls];
            if (list == nullptr) continue;
            FreeNode* tail = list;
            while (tail->next != nullptr) tail = tail->next;
            tail->next = s_pool[cls];
            s_pool[cls] = list;
            c.free[cls] = nullptr;
        }
        s_pool_lock.unlock();
        c.dead = true;
        c.armed = false;    // sends every later free on this thread down small_free's slow path, to the pool
    }
};
thread_local ThreadFlusher t_flusher;

/// Registers this thread's flusher on the thread's first allocation or free, so lists filled by frees alone are flushed too.
[[gnu::noinline]] void arm_flusher(ThreadCache& c) noexcept {
    t_flusher.touched = true;      // odr-use constructs the thread_local and registers its destructor
    c.armed = true;
}

[[gnu::noinline]] void* refill(ThreadCache& c, unsigned cls) noexcept {
    // No loop here: a pooled object, a fresh page, or null (the caller then falls back to malloc).
    if (c.dead) [[unlikely]] {
        // The thread is ending and its lists were flushed: take one pooled object and keep no list (frees go to the pool); a
        // fresh page below is still carved by bumping, since t_cache stays valid to the end of the thread.
        s_pool_lock.lock();
        FreeNode* n = s_pool[cls];
        if (n != nullptr) s_pool[cls] = n->next;
        s_pool_lock.unlock();
        if (n != nullptr) return n;
    } else {
        if (!c.armed) arm_flusher(c);
        // Take the whole pooled list of this class, if any.
        s_pool_lock.lock();
        FreeNode* list = s_pool[cls];
        s_pool[cls] = nullptr;
        s_pool_lock.unlock();
        if (list != nullptr) {
            c.free[cls] = list->next;
            return list;
        }
    }
    char* page = take_page(cls);
    if (page == nullptr) return nullptr;
    size_t size = size_of_class(cls);
    c.bump[cls] = page + size;
    c.bump_end[cls] = page + (kPageSize / size) * size;
    return page;
}

inline void* small_alloc(size_t n) noexcept {
    unsigned cls = class_of(n);
    ThreadCache& c = t_cache;
    if (FreeNode* node = c.free[cls]) {
        c.free[cls] = node->next;
        return node;
    }
    char* b = c.bump[cls];
    if (b != nullptr && b < c.bump_end[cls]) {
        c.bump[cls] = b + size_of_class(cls);
        return b;
    }
    return refill(c, cls);
}

/// The page index of @p p if it lies in the reserved range, else kPageCount. A null s_base makes every address foreign.
inline size_t page_of(void* p) noexcept {
    char* base = s_base.load(std::memory_order_relaxed);
    std::uintptr_t offset = reinterpret_cast<std::uintptr_t>(p) - reinterpret_cast<std::uintptr_t>(base);
    return base != nullptr && offset < kReserve ? static_cast<size_t>(offset >> kPageShift) : kPageCount;
}

inline void small_free(void* p, unsigned cls) noexcept {
    FreeNode* node = static_cast<FreeNode*>(p);
    ThreadCache& c = t_cache;
    if (!c.armed) [[unlikely]] {
        if (c.dead) { pool_push(cls, node); return; }
        arm_flusher(c);
    }
    node->next = c.free[cls];
    c.free[cls] = node;
}

inline void* allocate(size_t n) noexcept {
    if (n <= kMaxSmall) [[likely]] {
        if (void* p = small_alloc(n)) return p;
    }
    return std::malloc(n == 0 ? 1 : n);
}

// Sized deletes take this path too: the class comes from the page, never from the size argument, so a mismatched size cannot put
// an object on the wrong list.
inline void deallocate(void* p) noexcept {
    if (p == nullptr) return;
    size_t index = page_of(p);
    if (index < kPageCount) {
        small_free(p, s_page_class[index]);
        return;
    }
    std::free(p);
}

inline void* allocate_or_throw(size_t n) {
    void* p = allocate(n);
    if (p == nullptr) [[unlikely]] throw std::bad_alloc();
    return p;
}

// Over-aligned blocks are rare (none in foolc today); they go to the C runtime's aligned allocator.
inline void* allocate_aligned(size_t n, std::align_val_t al) noexcept {
    size_t a = static_cast<size_t>(al);
    if (a <= kAlign) return allocate(n);
#if defined(_WIN32)
    return _aligned_malloc(n == 0 ? 1 : n, a);
#else
    void* p = nullptr;
    return posix_memalign(&p, a, n == 0 ? 1 : n) == 0 ? p : nullptr;
#endif
}

inline void deallocate_aligned(void* p, std::align_val_t al) noexcept {
    if (static_cast<size_t>(al) <= kAlign) { deallocate(p); return; }
#if defined(_WIN32)
    _aligned_free(p);
#else
    std::free(p);
#endif
}

inline void* allocate_aligned_or_throw(size_t n, std::align_val_t al) {
    void* p = allocate_aligned(n, al);
    if (p == nullptr) [[unlikely]] throw std::bad_alloc();
    return p;
}

} // namespace

// ---- Replacements of the global allocation functions ([new.delete]) ----

void* operator new(size_t n) { return allocate_or_throw(n); }
void* operator new[](size_t n) { return allocate_or_throw(n); }
void* operator new(size_t n, const std::nothrow_t&) noexcept { return allocate(n); }
void* operator new[](size_t n, const std::nothrow_t&) noexcept { return allocate(n); }

void operator delete(void* p) noexcept { deallocate(p); }
void operator delete[](void* p) noexcept { deallocate(p); }
void operator delete(void* p, size_t) noexcept { deallocate(p); }
void operator delete[](void* p, size_t) noexcept { deallocate(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { deallocate(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { deallocate(p); }

void* operator new(size_t n, std::align_val_t al) { return allocate_aligned_or_throw(n, al); }
void* operator new[](size_t n, std::align_val_t al) { return allocate_aligned_or_throw(n, al); }
void* operator new(size_t n, std::align_val_t al, const std::nothrow_t&) noexcept { return allocate_aligned(n, al); }
void* operator new[](size_t n, std::align_val_t al, const std::nothrow_t&) noexcept { return allocate_aligned(n, al); }

void operator delete(void* p, std::align_val_t al) noexcept { deallocate_aligned(p, al); }
void operator delete[](void* p, std::align_val_t al) noexcept { deallocate_aligned(p, al); }
void operator delete(void* p, size_t, std::align_val_t al) noexcept { deallocate_aligned(p, al); }
void operator delete[](void* p, size_t, std::align_val_t al) noexcept { deallocate_aligned(p, al); }
void operator delete(void* p, std::align_val_t al, const std::nothrow_t&) noexcept { deallocate_aligned(p, al); }
void operator delete[](void* p, std::align_val_t al, const std::nothrow_t&) noexcept { deallocate_aligned(p, al); }
