// Replaces the whole family of global allocation and release functions for the test program this file is linked into.
//
// Why the whole family: a program that replaces only some forms leaves the others to the standard library, and a block
// that one form took can reach a release of the other family. Under the address sanitizer the standard library's stable
// sort takes a temporary buffer with the no-throw form of operator new and returns it through the program's replaced
// operator delete: "alloc-dealloc-mismatch (operator new vs free)". In an ordinary build the no-throw form forwards to
// the replaced plain form, so nothing shows.
//
// The forms replaced are the ones the standard lists in [new.delete] (the build uses C++17, ISO/IEC 14882:2017
// [new.delete.single], [new.delete.array]; C++20 lists the same replaceable forms; the placement forms and the class
// specific destroying delete are not replaceable and not part of this file). Twenty forms:
//
//   operator new:
//     void* operator new(std::size_t)
//     void* operator new(std::size_t, std::align_val_t)
//     void* operator new(std::size_t, const std::nothrow_t&) noexcept
//     void* operator new(std::size_t, std::align_val_t, const std::nothrow_t&) noexcept
//     void* operator new[](std::size_t)
//     void* operator new[](std::size_t, std::align_val_t)
//     void* operator new[](std::size_t, const std::nothrow_t&) noexcept
//     void* operator new[](std::size_t, std::align_val_t, const std::nothrow_t&) noexcept
//   operator delete:
//     void operator delete(void*) noexcept
//     void operator delete(void*, std::size_t) noexcept
//     void operator delete(void*, std::align_val_t) noexcept
//     void operator delete(void*, std::size_t, std::align_val_t) noexcept
//     void operator delete(void*, const std::nothrow_t&) noexcept
//     void operator delete(void*, std::align_val_t, const std::nothrow_t&) noexcept
//     void operator delete[](void*) noexcept
//     void operator delete[](void*, std::size_t) noexcept
//     void operator delete[](void*, std::align_val_t) noexcept
//     void operator delete[](void*, std::size_t, std::align_val_t) noexcept
//     void operator delete[](void*, const std::nothrow_t&) noexcept
//     void operator delete[](void*, std::align_val_t, const std::nothrow_t&) noexcept
//
// Every allocation form takes its block from obtain() and every release form gives it back through release(): one
// underlying allocation (malloc, or aligned_alloc for the aligned forms) and one underlying release (free). Where the
// platform needs a different release for over-aligned blocks (the Microsoft C runtime), the aligned forms use the
// matching pair and the standard's rule that an aligned allocation is released by an aligned release keeps them apart.
//
// Controls (tests/allocation_family.h): counting on and off for the calling thread, and "make the next N allocations of
// the calling thread fail". The replacement takes no lock and makes no allocation itself: its state is two
// constant-initialised thread_local scalars of the calling thread, and the failure of a throwing form is thrown from
// the exception runtime, which takes its storage from malloc. The new-handler is not called: a test program that
// replaces the family does not install one, and calling it would take the runtime's lock.
#include "allocation_family.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>

#if defined(_MSC_VER)
#include <malloc.h>
#endif

namespace {

// Where the calling thread's allocations are counted, and how many of its next allocations fail.
thread_local std::uint64_t* t_count_target     = nullptr;
thread_local std::uint64_t  t_forced_failures  = 0;

// The block of an allocation of `size` bytes, or nullptr when the allocation fails. `alignment` is 0 for the plain
// forms and the requested alignment for the aligned forms.
void* obtain(std::size_t size, std::size_t alignment) noexcept {
    if (t_forced_failures != 0) {
        --t_forced_failures;
        return nullptr;
    }
    if (size == 0) size = 1;
    void* block = nullptr;
    if (alignment == 0) {
        block = std::malloc(size);
    } else {
#if defined(_MSC_VER)
        block = _aligned_malloc(size, alignment);
#else
        // aligned_alloc wants a size that is a multiple of the alignment and an alignment the system can serve.
        if (alignment < sizeof(void*)) alignment = sizeof(void*);
        const std::size_t rest = size % alignment;
        if (rest != 0) {
            const std::size_t padding = alignment - rest;
            if (size > SIZE_MAX - padding) return nullptr;
            size += padding;
        }
        block = std::aligned_alloc(alignment, size);
#endif
    }
    if (block != nullptr && t_count_target != nullptr) ++*t_count_target;
    return block;
}

void release(void* block, bool aligned) noexcept {
    if (block == nullptr) return;
#if defined(_MSC_VER)
    if (aligned) {
        _aligned_free(block);
        return;
    }
#else
    (void)aligned;
#endif
    std::free(block);
}

constexpr std::size_t plain = 0;

[[noreturn]] void fail() { throw std::bad_alloc(); }

void* obtain_or_throw(std::size_t size, std::size_t alignment) {
    if (void* block = obtain(size, alignment)) return block;
    fail();
}

std::size_t value_of(std::align_val_t alignment) noexcept { return static_cast<std::size_t>(alignment); }

}  // namespace

namespace neograph::test::allocation {

std::uint64_t* exchange_count_target(std::uint64_t* target) noexcept {
    std::uint64_t* const previous = t_count_target;
    t_count_target                = target;
    return previous;
}

std::uint64_t exchange_forced_failures(std::uint64_t remaining) noexcept {
    const std::uint64_t previous = t_forced_failures;
    t_forced_failures            = remaining;
    return previous;
}

std::uint64_t forced_failures_pending() noexcept { return t_forced_failures; }

}  // namespace neograph::test::allocation

// ── operator new ────────────────────────────────────────────────────────────

void* operator new(std::size_t size) { return obtain_or_throw(size, plain); }
void* operator new(std::size_t size, std::align_val_t alignment) { return obtain_or_throw(size, value_of(alignment)); }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept { return obtain(size, plain); }
void* operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    return obtain(size, value_of(alignment));
}

void* operator new[](std::size_t size) { return obtain_or_throw(size, plain); }
void* operator new[](std::size_t size, std::align_val_t alignment) { return obtain_or_throw(size, value_of(alignment)); }
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept { return obtain(size, plain); }
void* operator new[](std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    return obtain(size, value_of(alignment));
}

// ── operator delete ─────────────────────────────────────────────────────────

void operator delete(void* block) noexcept { release(block, false); }
void operator delete(void* block, std::size_t) noexcept { release(block, false); }
void operator delete(void* block, std::align_val_t) noexcept { release(block, true); }
void operator delete(void* block, std::size_t, std::align_val_t) noexcept { release(block, true); }
void operator delete(void* block, const std::nothrow_t&) noexcept { release(block, false); }
void operator delete(void* block, std::align_val_t, const std::nothrow_t&) noexcept { release(block, true); }

void operator delete[](void* block) noexcept { release(block, false); }
void operator delete[](void* block, std::size_t) noexcept { release(block, false); }
void operator delete[](void* block, std::align_val_t) noexcept { release(block, true); }
void operator delete[](void* block, std::size_t, std::align_val_t) noexcept { release(block, true); }
void operator delete[](void* block, const std::nothrow_t&) noexcept { release(block, false); }
void operator delete[](void* block, std::align_val_t, const std::nothrow_t&) noexcept { release(block, true); }
