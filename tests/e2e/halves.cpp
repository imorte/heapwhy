// A program of which only one half has debug info, like one that uses a library
// without it. check.py compiles this file twice, and the second time without -g
// and with -DWITHOUT_DEBUG_INFO.
//
// Compilers describe a class with virtual functions only where the first of
// them is defined. For Engine that is the half without debug info, so all that
// is known about it is its name. The classes around it are known in full:
// where an Engine is inside of them, but not what is in it.
#include <cstdlib>
#include <string>
#include <vector>

struct Part {
  long number = 0;
  std::string label;
};

struct Engine {
  Engine();
  virtual ~Engine();
  virtual long power() const;

  std::vector<Part> parts;
  long* counters = nullptr;
};

constexpr int kParts = 5, kCounters = 7;

#ifdef WITHOUT_DEBUG_INFO

Engine::Engine() : counters(new long[kCounters]()) {
  for (int i = 0; i < kParts; ++i) parts.push_back({i, "a label that is too long to be stored inline " + std::to_string(i)});
  parts.shrink_to_fit();
}
Engine::~Engine() { delete[] counters; }
long Engine::power() const { return static_cast<long>(parts.size()); }

#else

struct Car {
  long id = 0;
  Engine engine;  // a member
  long* trips = nullptr;
};

struct Boat : Engine {  // a base class
  long* depths = nullptr;
};

struct Garage {
  Engine spare[3];  // an array
  long* log = nullptr;
};

constexpr int kCars = 100, kBoats = 40;
std::vector<Car*> g_cars;
std::vector<Boat*> g_boats;
Garage* g_garage;

// Whatever the functions above left in registers and on the stack must not
// count as a reference.
[[gnu::noinline]] void scrub_stack() {
  volatile char junk[16384];
  for (size_t i = 0; i < sizeof junk; ++i) junk[i] = 0;
}

int main() {
  for (int i = 0; i < kCars; ++i) {
    g_cars.push_back(new Car);
    g_cars.back()->trips = new long[3]();
  }
  for (int i = 0; i < kBoats; ++i) {
    g_boats.push_back(new Boat);
    g_boats.back()->depths = new long[3]();
  }
  g_garage = new Garage;
  g_garage->log = new long[3]();
  scrub_stack();
  std::abort();
}

#endif
