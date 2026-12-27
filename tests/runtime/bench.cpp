// malloc/free pairs in a pattern that touches the allocator's fast and slow
// paths. Prints nanoseconds per pair.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

int main() {
  constexpr int kLive = 100000, kOps = 20'000'000;
  std::mt19937 rng(1);
  std::vector<void*> live(kLive);
  std::vector<unsigned> slot(1 << 16), size(1 << 16);
  for (auto& s : slot) s = rng() % kLive;
  for (auto& s : size) s = 8 + rng() % 256;
  auto start = std::chrono::steady_clock::now();
  for (int i = 0; i < kOps; ++i) {
    void*& p = live[slot[i & 0xffff]];
    free(p);
    p = malloc(size[(i * 7) & 0xffff]);
    *static_cast<volatile char*>(p) = 1;
  }
  std::chrono::duration<double, std::nano> took = std::chrono::steady_clock::now() - start;
  std::printf("%.1f\n", took.count() / kOps);
}
