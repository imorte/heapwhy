/* libheapwhy_rt.so: load it with LD_PRELOAD.
 *
 * Every allocation is forwarded to glibc with 8 extra bytes, and those bytes
 * record who asked for the memory (see tag.h). There is no stack unwinding, no
 * lock and no global state, so the cost is one store per malloc and one load
 * plus one store per free.
 *
 * Written in C, with the mangled names of operator new spelled out, so that the
 * library does not pull libstdc++ into processes that do not use it. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <unistd.h>

#include "tag.h"

#ifndef __GLIBC__
#error "heapwhy_rt currently supports glibc only"
#endif

#define EXPORT __attribute__((visibility("default")))
#define CALLER ((uintptr_t)__builtin_extract_return_addr(__builtin_return_address(0)))

extern void* __libc_malloc(size_t);
extern void* __libc_calloc(size_t, size_t);
extern void* __libc_realloc(void*, size_t);
extern void* __libc_memalign(size_t, size_t);
extern void __libc_free(void*);

/* The analyzer looks this symbol up to know that the process was instrumented. */
EXPORT const struct {
  char magic[8];
  uint32_t version;
  uint32_t tag_size;
} heapwhy_rt_info = {{'H', 'E', 'A', 'P', 'W', 'H', 'Y'}, 1, HW_TAG_SIZE};

/* glibc keeps the chunk size, with three flag bits, right before the block. */
static inline size_t usable_size(const void* p) {
  return hw_block_end((uintptr_t)p, ((const size_t*)p)[-1]) - (uintptr_t)p;
}

static inline uint64_t* tag_of(void* p) {
  return (uint64_t*)((char*)p + usable_size(p) - HW_TAG_SIZE);
}

static inline void* tag_block(void* p, size_t requested, uintptr_t caller) {
  if (p) {
    uint64_t* tag = tag_of(p);
    *tag = hw_tag_make((uintptr_t)tag, caller, usable_size(p) - HW_TAG_SIZE - requested);
  }
  return p;
}

/* Saturates instead of wrapping, so that absurd sizes still fail with ENOMEM. */
static inline size_t with_tag(size_t n) {
  size_t total;
  return __builtin_add_overflow(n, HW_TAG_SIZE, &total) ? SIZE_MAX : total;
}

static inline void* alloc(size_t n, uintptr_t caller) {
  return tag_block(__libc_malloc(with_tag(n)), n, caller);
}

static inline void* alloc_aligned(size_t align, size_t n, uintptr_t caller) {
  return tag_block(__libc_memalign(align, with_tag(n)), n, caller);
}

/* ---- C allocation functions ------------------------------------------- */

EXPORT void* malloc(size_t n) { return alloc(n, CALLER); }

EXPORT void* calloc(size_t count, size_t size) {
  size_t n;
  if (__builtin_mul_overflow(count, size, &n)) {
    errno = ENOMEM;
    return NULL;
  }
  return tag_block(__libc_calloc(1, with_tag(n)), n, CALLER);
}

EXPORT void free(void* p) {
  /* Clearing the tag is what lets the analyzer tell a live block from one that
   * is parked in a thread cache: glibc marks both as in use. */
  if (p) {
    uint64_t* tag = tag_of(p);
    if (hw_tag_valid((uintptr_t)tag, *tag)) *tag = 0;
  }
  __libc_free(p);
}

EXPORT void free_sized(void* p, size_t n) {
  (void)n;
  free(p);
}

EXPORT void free_aligned_sized(void* p, size_t align, size_t n) {
  (void)align;
  (void)n;
  free(p);
}

EXPORT void cfree(void* p) { free(p); }

static void* realloc_tagged(void* p, size_t n, uintptr_t caller) {
  if (!p) return alloc(n, caller);
  if (n == 0) {
    free(p);
    return NULL;
  }
  uint64_t* tag = tag_of(p);
  uint64_t saved = *tag;
  int tagged = hw_tag_valid((uintptr_t)tag, saved);
  if (tagged) *tag = 0;
  void* q = __libc_realloc(p, with_tag(n));
  if (!q) {
    if (tagged) *tag = saved;
    return NULL;
  }
  return tag_block(q, n, caller);
}

EXPORT void* realloc(void* p, size_t n) { return realloc_tagged(p, n, CALLER); }

EXPORT void* reallocarray(void* p, size_t count, size_t size) {
  size_t n;
  if (__builtin_mul_overflow(count, size, &n)) {
    errno = ENOMEM;
    return NULL;
  }
  return realloc_tagged(p, n, CALLER);
}

EXPORT void* memalign(size_t align, size_t n) { return alloc_aligned(align, n, CALLER); }

EXPORT void* aligned_alloc(size_t align, size_t n) {
  if (align == 0 || (align & (align - 1))) {
    errno = EINVAL;
    return NULL;
  }
  return alloc_aligned(align, n, CALLER);
}

EXPORT int posix_memalign(void** out, size_t align, size_t n) {
  if (align == 0 || align % sizeof(void*) || (align & (align - 1))) return EINVAL;
  int saved_errno = errno;
  void* p = alloc_aligned(align, n, CALLER);
  errno = saved_errno;
  if (!p) return ENOMEM;
  *out = p;
  return 0;
}

EXPORT void* valloc(size_t n) {
  return alloc_aligned((size_t)sysconf(_SC_PAGESIZE), n, CALLER);
}

EXPORT void* pvalloc(size_t n) {
  size_t page = (size_t)sysconf(_SC_PAGESIZE), rounded;
  if (__builtin_add_overflow(n, page - 1, &rounded)) {
    errno = ENOMEM;
    return NULL;
  }
  return alloc_aligned(page, rounded & ~(page - 1), CALLER);
}

EXPORT size_t malloc_usable_size(void* p) {
  if (!p) return 0;
  uint64_t* tag = tag_of(p);
  /* Hide the tag: callers are allowed to write to everything we report. */
  return usable_size(p) - (hw_tag_valid((uintptr_t)tag, *tag) ? HW_TAG_SIZE : 0);
}

/* ---- operator new ------------------------------------------------------ *
 *
 * Without these, the caller of malloc would be libstdc++'s operator new. When
 * memory runs out the real operator takes over: it knows about new_handler and
 * how to throw. operator delete already ends up in free(). */

typedef size_t align_val_t;

static void* next_symbol(const char* name) { return dlsym(RTLD_NEXT, name); }

#define DEFINE_NEW(symbol)                                          \
  EXPORT void* symbol(size_t n) {                                   \
    void* p = alloc(n, CALLER);                                     \
    if (__builtin_expect(p != NULL, 1)) return p;                   \
    void* (*real)(size_t) = (void* (*)(size_t))next_symbol(#symbol); \
    return real ? real(n) : NULL;                                   \
  }

#define DEFINE_NEW_NOTHROW(symbol)                      \
  EXPORT void* symbol(size_t n, const void* nothrow) {  \
    void* p = alloc(n, CALLER);                         \
    if (__builtin_expect(p != NULL, 1)) return p;       \
    void* (*real)(size_t, const void*) =                \
        (void* (*)(size_t, const void*))next_symbol(#symbol); \
    return real ? real(n, nothrow) : NULL;              \
  }

#define DEFINE_NEW_ALIGNED(symbol)                      \
  EXPORT void* symbol(size_t n, align_val_t align) {    \
    void* p = alloc_aligned(align, n, CALLER);          \
    if (__builtin_expect(p != NULL, 1)) return p;       \
    void* (*real)(size_t, align_val_t) =                \
        (void* (*)(size_t, align_val_t))next_symbol(#symbol); \
    return real ? real(n, align) : NULL;                \
  }

#define DEFINE_NEW_ALIGNED_NOTHROW(symbol)                              \
  EXPORT void* symbol(size_t n, align_val_t align, const void* nothrow) { \
    void* p = alloc_aligned(align, n, CALLER);                          \
    if (__builtin_expect(p != NULL, 1)) return p;                       \
    void* (*real)(size_t, align_val_t, const void*) =                   \
        (void* (*)(size_t, align_val_t, const void*))next_symbol(#symbol); \
    return real ? real(n, align, nothrow) : NULL;                       \
  }

DEFINE_NEW(_Znwm)
DEFINE_NEW(_Znam)
DEFINE_NEW_NOTHROW(_ZnwmRKSt9nothrow_t)
DEFINE_NEW_NOTHROW(_ZnamRKSt9nothrow_t)
DEFINE_NEW_ALIGNED(_ZnwmSt11align_val_t)
DEFINE_NEW_ALIGNED(_ZnamSt11align_val_t)
DEFINE_NEW_ALIGNED_NOTHROW(_ZnwmSt11align_val_tRKSt9nothrow_t)
DEFINE_NEW_ALIGNED_NOTHROW(_ZnamSt11align_val_tRKSt9nothrow_t)
