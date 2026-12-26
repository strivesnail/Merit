#pragma once

#include <cstddef>
#include <cstdint>
#ifdef __linux__
#include <sys/mman.h>
#endif

namespace diskann::fusion {
// Only advise full 2 MiB spans inside this allocation. The kernel can fall
// back to ordinary pages without changing the layout or search semantics.
inline void advise_huge_pages(void *data, size_t bytes) {
#if defined(__linux__) && defined(MADV_HUGEPAGE)
    constexpr uintptr_t size = 2u << 20;
    const auto ptr = reinterpret_cast<uintptr_t>(data);
    const auto first = (ptr + size - 1) & ~(size - 1);
    const auto last = (ptr + bytes) & ~(size - 1);
    if (first < last)
        ::madvise(reinterpret_cast<void *>(first), last - first, MADV_HUGEPAGE);
#endif
}
}
