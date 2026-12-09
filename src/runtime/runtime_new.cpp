// americas_rt.dll's C++ allocations (operator new and delete; each module links its own) counted
// as ours for the memory line's owners (runtime\memory\heap_counts.h). The blocks still come from
// the CRT's heap; only the count is added. Everything this DLL allocates with new it also deletes
// (nothing it makes is freed by another module, nor C memory by delete).
#include <malloc.h>

#include <cstdint>
#include <cstdlib>
#include <new>

#include "runtime/memory/heap_counts.h"

namespace {

using am::rt::mem::count_heap;
using am::rt::mem::HeapUser;

[[maybe_unused]] const bool g_counted = (am::rt::mem::set_heap_counted(HeapUser::Runtime), true);

void* allocate(size_t size) {
  void* p = std::malloc(size ? size : 1);
  if (p) count_heap(HeapUser::Runtime, static_cast<int64_t>(_msize(p)));
  return p;
}

void release(void* p) {
  if (!p) return;
  count_heap(HeapUser::Runtime, -static_cast<int64_t>(_msize(p)));
  std::free(p);
}

// Over-aligned blocks: a larger block from the heap, its address kept just below the aligned
// pointer. new and delete get the same alignment, so both take the same branch.
constexpr size_t kHeapAlign = __STDCPP_DEFAULT_NEW_ALIGNMENT__;

void* allocate_aligned(size_t size, size_t align) {
  if (align <= kHeapAlign) return allocate(size);
  void* raw = allocate(size + align + sizeof(void*));
  if (!raw) return nullptr;
  const uintptr_t p = (reinterpret_cast<uintptr_t>(raw) + sizeof(void*) + align - 1) & ~(uintptr_t{align} - 1);
  reinterpret_cast<void**>(p)[-1] = raw;
  return reinterpret_cast<void*>(p);
}

void release_aligned(void* p, size_t align) {
  if (!p) return;
  release(align <= kHeapAlign ? p : reinterpret_cast<void**>(p)[-1]);
}

}  // namespace

void* operator new(size_t n) {
  if (void* p = allocate(n)) return p;
  throw std::bad_alloc();
}
void* operator new[](size_t n) {
  if (void* p = allocate(n)) return p;
  throw std::bad_alloc();
}
void* operator new(size_t n, const std::nothrow_t&) noexcept { return allocate(n); }
void* operator new[](size_t n, const std::nothrow_t&) noexcept { return allocate(n); }
void* operator new(size_t n, std::align_val_t a) {
  if (void* p = allocate_aligned(n, static_cast<size_t>(a))) return p;
  throw std::bad_alloc();
}
void* operator new[](size_t n, std::align_val_t a) {
  if (void* p = allocate_aligned(n, static_cast<size_t>(a))) return p;
  throw std::bad_alloc();
}
void* operator new(size_t n, std::align_val_t a, const std::nothrow_t&) noexcept { return allocate_aligned(n, static_cast<size_t>(a)); }
void* operator new[](size_t n, std::align_val_t a, const std::nothrow_t&) noexcept { return allocate_aligned(n, static_cast<size_t>(a)); }

void operator delete(void* p) noexcept { release(p); }
void operator delete[](void* p) noexcept { release(p); }
void operator delete(void* p, size_t) noexcept { release(p); }
void operator delete[](void* p, size_t) noexcept { release(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { release(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { release(p); }
void operator delete(void* p, std::align_val_t a) noexcept { release_aligned(p, static_cast<size_t>(a)); }
void operator delete[](void* p, std::align_val_t a) noexcept { release_aligned(p, static_cast<size_t>(a)); }
void operator delete(void* p, size_t, std::align_val_t a) noexcept { release_aligned(p, static_cast<size_t>(a)); }
void operator delete[](void* p, size_t, std::align_val_t a) noexcept { release_aligned(p, static_cast<size_t>(a)); }
void operator delete(void* p, std::align_val_t a, const std::nothrow_t&) noexcept { release_aligned(p, static_cast<size_t>(a)); }
void operator delete[](void* p, std::align_val_t a, const std::nothrow_t&) noexcept { release_aligned(p, static_cast<size_t>(a)); }
