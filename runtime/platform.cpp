#include "platform.hpp"

#ifdef __linux__
// pthread_setaffinity_np and the CPU_ZERO/CPU_SET macros are glibc GNU
// extensions ("_np" = non-portable); their declarations are gated behind
// _GNU_SOURCE. CMakeLists.txt sets CMAKE_CXX_EXTENSIONS OFF (strict
// -std=c++20, not -std=gnu++20), so this isn't implicitly defined --
// without it, this translation unit would fail to compile on real glibc.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#elif defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace ome::runtime {

bool pin_current_thread(int core) noexcept {
    if (core < 0) return false;
#ifdef __linux__
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(core, &set);
    return pthread_setaffinity_np(pthread_self(), sizeof(set), &set) == 0;
#elif defined(_WIN32)
    if (core >= 64) return false;  // DWORD_PTR affinity mask is 64 bits per processor group
    const DWORD_PTR mask = DWORD_PTR{1} << core;
    return SetThreadAffinityMask(GetCurrentThread(), mask) != 0;
#else
    (void)core;
    return false;
#endif
}

bool lock_process_memory() noexcept {
#ifdef __linux__
    return mlockall(MCL_CURRENT | MCL_FUTURE) == 0;
#else
    return false;  // no process-wide "lock everything, now and forever" primitive outside Linux
#endif
}

bool lock_memory_region(void* addr, std::size_t len) noexcept {
    if (addr == nullptr || len == 0) return false;
#ifdef __linux__
    return mlock(addr, len) == 0;
#elif defined(_WIN32)
    return VirtualLock(addr, len) != 0;
#else
    (void)addr;
    (void)len;
    return false;
#endif
}

bool advise_hugepage(void* addr, std::size_t len) noexcept {
    if (addr == nullptr || len == 0) return false;
#ifdef __linux__
    return madvise(addr, len, MADV_HUGEPAGE) == 0;
#else
    (void)addr;
    (void)len;
    return false;  // Windows large pages are an allocation-time flag, not an advisory; see header
#endif
}

bool large_pages_available() noexcept {
#ifdef __linux__
    return true;  // transparent hugepages / MAP_HUGETLB, subject to the running kernel's config
#elif defined(_WIN32)
    return GetLargePageMinimum() != 0;
#else
    return false;
#endif
}

}  // namespace ome::runtime
