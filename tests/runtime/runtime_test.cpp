// Run with libheapwhy_rt.so preloaded: the allocator must behave exactly as
// the C and C++ standards and glibc say, tags or not.
#include <malloc.h>
#include <pthread.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <random>
#include <thread>
#include <vector>

#include "../../runtime/tag.h"

static int failures = 0;
#define CHECK(cond) \
  do { if (!(cond)) { std::printf("%s:%d: failed: %s\n", __FILE__, __LINE__, #cond); ++failures; } } while (0)

static uint64_t* tag_of(void* p) {
  return reinterpret_cast<uint64_t*>(hw_block_end(reinterpret_cast<uintptr_t>(p), static_cast<size_t*>(p)[-1]) - 8);
}
static bool tagged(void* p) { return hw_tag_valid(reinterpret_cast<uintptr_t>(tag_of(p)), *tag_of(p)); }
// Hides where a value comes from. Without it _FORTIFY_SOURCE, which Ubuntu turns
// on by default, knows the requested size and forbids using the rest of a block.
template <typename T> static T* opaque(T* p) { asm volatile("" : "+r"(p) : : "memory"); return p; }
static size_t opaque(size_t n) { asm volatile("" : "+r"(n)); return n; }

struct Block { unsigned char* p; size_t n; unsigned char fill; };

// Random operations with every byte checked: would catch a tag that overlaps
// with user data, or a realloc that loses some of it.
static void hammer(unsigned seed) {
  std::mt19937 rng(seed);
  std::vector<Block> blocks;
  auto intact = [](const Block& b, size_t upto) {
    for (size_t i = 0; i < upto; ++i) if (b.p[i] != b.fill) return false;
    return true;
  };
  bool ok = true;
  for (int i = 0; i < 30000; ++i) {
    size_t n = rng() % 100 < 97 ? rng() % 3000 : 120000 + rng() % 200000;
    unsigned op = rng() % 8;
    if (op < 4 || blocks.empty()) {
      Block b{nullptr, n, static_cast<unsigned char>(rng())};
      size_t align = size_t{16} << (rng() % 9);
      if (op == 0) b.p = static_cast<unsigned char*>(aligned_alloc(align, n)), ok &= reinterpret_cast<uintptr_t>(b.p) % align == 0;
      else if (op == 1) b.p = static_cast<unsigned char*>(calloc(n, 1)), b.fill = 0, ok &= intact(b, n);
      else if (op == 2) b.p = static_cast<unsigned char*>(::operator new(n));
      else b.p = static_cast<unsigned char*>(malloc(n));
      ok &= b.p && tagged(b.p) && malloc_usable_size(b.p) >= n;
      if (b.p) {
        // Everything malloc_usable_size reports may be written to.
        b.p = opaque(b.p);
        memset(b.p, b.fill, malloc_usable_size(b.p));
        ok &= tagged(b.p) && hw_tag_slack(*tag_of(b.p)) == std::min<size_t>(255, malloc_usable_size(b.p) - n);
        blocks.push_back(b);
      }
    } else {
      size_t k = rng() % blocks.size();
      Block& b = blocks[k];
      if (op < 6) {
        auto* q = static_cast<unsigned char*>(realloc(b.p, n + 1));
        b.p = q;
        ok &= q && intact(b, std::min(b.n, n + 1)) && tagged(q);
        b.n = n + 1;
        memset(b.p, b.fill, b.n);
      } else {
        ok &= intact(b, b.n);
        free(b.p);
        b = blocks.back();
        blocks.pop_back();
      }
    }
  }
  for (Block& b : blocks) ok &= intact(b, b.n), free(b.p);
  CHECK(ok);
}

int main() {
  void* probe = opaque(malloc(100));
  if (!tagged(probe)) {
    std::printf("the runtime is not loaded\n");
    return 1;
  }
  CHECK(hw_tag_caller(*tag_of(probe)) != 0);
  free(probe);

  // Sizes that are hopeless must fail, not wrap around.
  errno = 0;
  CHECK(opaque(malloc(opaque(SIZE_MAX))) == nullptr && errno == ENOMEM);
  CHECK(opaque(malloc(opaque(SIZE_MAX - 7))) == nullptr);
  CHECK(opaque(malloc(opaque(PTRDIFF_MAX))) == nullptr);
  CHECK(opaque(calloc(opaque(SIZE_MAX / 2), 4)) == nullptr);
  CHECK(opaque(reallocarray(nullptr, opaque(SIZE_MAX / 2), 4)) == nullptr);
  bool threw = false;
  try { opaque(::operator new(opaque(PTRDIFF_MAX))); } catch (const std::bad_alloc&) { threw = true; }
  CHECK(threw);
  CHECK(opaque(::operator new(opaque(PTRDIFF_MAX), std::nothrow)) == nullptr);
  static int handler_calls = 0;
  std::set_new_handler([] { ++handler_calls; std::set_new_handler(nullptr); });
  CHECK(opaque(new (std::nothrow) char[opaque(PTRDIFF_MAX)]) == nullptr);
  CHECK(handler_calls == 1);

  // A failed realloc leaves the block alone.
  char* p = static_cast<char*>(malloc(20));
  strcpy(p, "still here");
  CHECK(opaque(realloc(opaque(p), opaque(PTRDIFF_MAX))) == nullptr);
  CHECK(strcmp(opaque(p), "still here") == 0 && tagged(p));
  free(p);

  CHECK(opaque(malloc(opaque(0))) != nullptr);
  CHECK(opaque(realloc(malloc(5), opaque(0))) == nullptr);
  void* a = nullptr;
  CHECK(posix_memalign(&a, 3, 10) == EINVAL);
  CHECK(posix_memalign(&a, 4096, 10) == 0 && reinterpret_cast<uintptr_t>(a) % 4096 == 0 && tagged(a));
  free(a);
  for (size_t align : {size_t{64}, size_t{4096}, size_t{65536}, size_t{1} << 20}) {
    void* big = opaque(aligned_alloc(align, 700000));  // with a mapping of its own
    CHECK(reinterpret_cast<uintptr_t>(big) % align == 0 && tagged(big));
    memset(big, 1, malloc_usable_size(big));
    CHECK(tagged(big));
    free(big);
  }
  a = ::operator new(100, std::align_val_t{256});
  CHECK(reinterpret_cast<uintptr_t>(a) % 256 == 0 && tagged(a));
  ::operator delete(a, std::align_val_t{256});
  char* s = strdup("allocated inside libc");
  CHECK(tagged(s));
  free(s);

  std::vector<std::thread> threads;
  for (unsigned i = 0; i < 4; ++i) threads.emplace_back(hammer, i);
  for (auto& t : threads) t.join();

  if (!failures) std::printf("all runtime tests passed\n");
  return failures ? 1 : 0;
}
