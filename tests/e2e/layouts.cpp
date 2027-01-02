// Heaps whose parts end up right next to each other. The kernel merges such
// mappings into one, so heapwhy has to find the borders by itself.
#include <malloc.h>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#include "../../runtime/tag.h"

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
std::vector<void*> g_fillers;
std::atomic<bool> g_running{false};

constexpr size_t kStack = 256 << 10;

// A block that the runtime never saw, with data at its end that passes for a
// tag of the runtime: the check bits are right and the size it claims is
// possible, but what should be the calling code is a variable of this program.
struct Forged { long value[5]; };
Forged* g_forged;
extern "C" void* __libc_malloc(size_t);

void forge() {
  g_forged = static_cast<Forged*>(__libc_malloc(sizeof(Forged)));
  auto block = reinterpret_cast<uint64_t>(g_forged);
  uint64_t at = hw_block_end(block, reinterpret_cast<uint64_t*>(g_forged)[-1]) - HW_TAG_SIZE;
  uint64_t tag = hw_tag_make(at, reinterpret_cast<uint64_t>(&g_forged), 16);
  std::memcpy(reinterpret_cast<void*>(at), &tag, sizeof tag);
}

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

// Fills the current piece of the main heap until exactly `rest` bytes are left.
// What glibc writes at the end of a piece depends on that number.
void leave(size_t rest) {
  constexpr size_t kStep = 64 << 10;
  for (;;) {
    size_t top = mallinfo2().keepcost;
    if (top == rest) return;
    // The smallest chunk has 32 bytes. If that is too much, start a new piece.
    size_t chunk = top < rest + 32 || top - rest >= kStep + 32 ? kStep : top - rest;
    g_fillers.push_back(malloc(chunk - 16));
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
  g_fillers.reserve(1000);
  for (size_t rest = 32; rest <= 128; rest += 16) {
    leave(rest);
    g_small.push_back(new Small{});  // needs a new piece
  }

  forge();

  pthread_attr_t attributes;
  pthread_attr_init(&attributes);
  pthread_attr_setstack(&attributes, stack_next_to_a_leak(), kStack);
  scrub_stack();
  pthread_t thread;
  if (pthread_create(&thread, &attributes, idle, nullptr) != 0) return 1;
  while (!g_running) usleep(1000);
  std::abort();
}
