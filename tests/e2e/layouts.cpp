// Heaps whose parts end up right next to each other. The kernel merges such
// mappings into one, so heapwhy has to find the borders by itself.
#include <sys/mman.h>
#include <unistd.h>

#include <cstdint>
#include <cstdlib>
#include <thread>
#include <vector>

struct Small { long value[12]; };
struct FromThread { long value[4]; };

std::vector<Small*> g_small;
std::vector<FromThread*> g_from_thread;
std::vector<std::vector<double>> g_big;

int main() {
  // With something in the way of brk, glibc continues the main heap in pieces of
  // 1 MiB that it gets from mmap.
  uintptr_t end = (reinterpret_cast<uintptr_t>(sbrk(0)) + 4095) & ~uintptr_t{4095};
  mmap(reinterpret_cast<void*>(end), 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);

  // Another arena, then large blocks below it and between the pieces.
  std::thread([] { for (int i = 0; i < 1000; ++i) g_from_thread.push_back(new FromThread{}); }).join();
  g_big.reserve(40);
  for (int i = 0; i < 20; ++i) g_big.emplace_back(100'000, 1.0);
  for (int i = 0; i < 60'000; ++i) {
    g_small.push_back(new Small{});
    if (i % 3000 == 0) g_big.emplace_back(100'000, 1.0);
  }
  std::abort();
}
