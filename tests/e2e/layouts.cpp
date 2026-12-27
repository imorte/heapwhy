// Heaps whose parts end up right next to each other. The kernel merges such
// mappings into one, so heapwhy has to find the borders by itself.
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <thread>
#include <vector>

struct Small { long value[12]; };
struct FromThread { long value[4]; };
// Without a vtable gcc leaves no trace of this type, so references between these
// objects are only guesses, no better than those from a stack.
struct Leaked {
  Leaked* next;
  long filler[100'000];
};

std::vector<Small*> g_small;
std::vector<FromThread*> g_from_thread;
std::vector<std::vector<double>> g_big;
std::vector<Leaked*> g_reachable;
std::atomic<bool> g_running{false};

constexpr size_t kStack = 256 << 10;

// Leaks two blocks, one of which points to the other, and puts a stack right
// below the first. Pointers in a leaked block don't keep anything alive.
[[gnu::noinline]] void* stack_next_to_a_leak() {
  Leaked* last = new Leaked{};
  for (;;) {
    Leaked* first = new Leaked{last, {}};
    asm volatile("" : : "r"(first) : "memory");  // or the compiler drops first->next
    auto* wanted = reinterpret_cast<char*>(reinterpret_cast<uintptr_t>(first) & ~uintptr_t{4095}) - kStack;
    void* stack = mmap(wanted, kStack, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (stack == wanted) return stack;
    first->next = nullptr;  // something else is there already
    g_reachable.push_back(first);
  }
}

[[gnu::noinline]] void scrub_stack() {
  volatile char junk[16384];
  for (size_t i = 0; i < sizeof junk; ++i) junk[i] = 0;
}

void* idle(void*) {
  g_running = true;
  for (;;) pause();
}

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

  pthread_attr_t attributes;
  pthread_attr_init(&attributes);
  pthread_attr_setstack(&attributes, stack_next_to_a_leak(), kStack);
  scrub_stack();
  pthread_t thread;
  if (pthread_create(&thread, &attributes, idle, nullptr) != 0) return 1;
  while (!g_running) usleep(1000);
  std::abort();
}
