#include "hot_path_guard.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <new>

#ifdef _WIN32
#include <malloc.h>
#endif

namespace {
std::atomic<bool> g_armed{false};

[[noreturn]] void trap(const char* what, std::size_t bytes) {
    std::fprintf(stderr, "HotPathGuard: %s of %zu bytes while armed (hot-path allocation)\n", what, bytes);
    std::fflush(stderr);
    std::abort();
}
}  // namespace

namespace ome::testing {

void HotPathGuard::arm() noexcept { g_armed.store(true, std::memory_order_relaxed); }
void HotPathGuard::disarm() noexcept { g_armed.store(false, std::memory_order_relaxed); }
bool HotPathGuard::is_armed() noexcept { return g_armed.load(std::memory_order_relaxed); }

}  // namespace ome::testing

// Global operator new/delete replacement (cppreference-canonical form). This
// is the mechanism, not malloc hooking, because it is portable across MSVC,
// GCC, and Clang and it is the allocator std::vector/std::string/std::function
// actually go through.

void* operator new(std::size_t sz) {
    if (ome::testing::HotPathGuard::is_armed()) trap("operator new", sz);
    if (void* p = std::malloc(sz ? sz : 1)) return p;
    throw std::bad_alloc();
}

void* operator new[](std::size_t sz) {
    if (ome::testing::HotPathGuard::is_armed()) trap("operator new[]", sz);
    if (void* p = std::malloc(sz ? sz : 1)) return p;
    throw std::bad_alloc();
}

// Two allocator paths: POSIX/glibc aligned_alloc (Linux, and MinGW's aligned_alloc
// declaration is unavailable on the UCRT target) vs Windows _aligned_malloc/_aligned_free,
// which is not free()-compatible and must be paired with its own free. __int128
// elsewhere in engine/ (fixed.hpp) still rules out MSVC for this project.
// aligned_alloc requires size to be a multiple of alignment; _aligned_malloc does not.
void* operator new(std::size_t sz, std::align_val_t al) {
    if (ome::testing::HotPathGuard::is_armed()) trap("operator new (aligned)", sz);
    std::size_t alignment = static_cast<std::size_t>(al);
    if (alignment < sizeof(void*)) alignment = sizeof(void*);
#ifdef _WIN32
    if (void* p = _aligned_malloc(sz ? sz : 1, alignment)) return p;
#else
    const std::size_t padded = ((sz ? sz : 1) + alignment - 1) / alignment * alignment;
    if (void* p = std::aligned_alloc(alignment, padded)) return p;
#endif
    throw std::bad_alloc();
}

void* operator new[](std::size_t sz, std::align_val_t al) { return ::operator new(sz, al); }

void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
#ifdef _WIN32
void operator delete(void* p, std::align_val_t) noexcept { _aligned_free(p); }
void operator delete[](void* p, std::align_val_t) noexcept { _aligned_free(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { _aligned_free(p); }
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { _aligned_free(p); }
#else
void operator delete(void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }
#endif
