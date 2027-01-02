// A program whose heap is known in advance. check.py lists what must be found.
#include <atomic>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <variant>
#include <vector>

#define NOINLINE __attribute__((noinline))

struct Order { int id; double price; std::string symbol; };
struct Event { long time; void* tag; };
struct Session {
  std::string user;
  std::vector<Event> events;
  Session* previous = nullptr;
};
struct Node { Node* next; long value; };

struct Shape { virtual ~Shape() = default; virtual double area() const = 0; };
struct Circle : Shape { double r = 1; double area() const override { return 3 * r * r; } };
struct Square : Shape { double a = 1, b = 2; double area() const override { return a * b; } };

struct Matrix { double* cells; Matrix() : cells(new double[16]) {} ~Matrix() { delete[] cells; } };
struct Leaky { Leaky* friend_; long payload[5]; };
struct Widget { long id; long more[2]; };
struct Config { std::string path; int level; };
struct Peer { std::shared_ptr<Peer> other; long data[4]; };
struct Job { int priority; std::unique_ptr<Order> order; };
struct Task { long id; Task* chain; };
struct CRecord { struct CRecord* next; char name[24]; };
struct Temp { long junk[6]; };
struct Payload { std::variant<int, std::string, std::unique_ptr<Widget>> value; std::optional<std::string> note; };

// The vtable at the start of these blocks is that of an Engine, which is a
// member of the object in them. A Tank has one of its own.
struct Trip { long distance; };
struct Engine { virtual ~Engine() = default; long power = 0; };
struct Car { Engine engine; Trip* trips = nullptr; };
struct Truck : Car { long load = 0; };
struct Fleet { Engine spare[3]; Trip* log = nullptr; };
struct Tank : Circle, Engine { long armour = 0; };
Engine* g_engines[10];
Car* g_cars[25];
Truck* g_trucks[15];
Fleet* g_fleets[5];
Tank* g_tanks[7];
Engine* g_tank_engines[7];

// Same size, same code: compilers merge the functions that create these.
struct Twin1 { long a[3]; };
struct Twin2 { double b[3]; };
template <typename T> NOINLINE T* clone(const T& t) { return new T(t); }
Twin1* g_twins1[30];
Twin2* g_twins2[30];
std::vector<std::vector<long*>> g_pointers;
std::vector<std::vector<Order*>> g_order_pointers;

std::map<int, Order> g_orders;
std::unordered_map<std::string, std::unique_ptr<Session>> g_sessions;
std::vector<Session*> g_recent;  // observes, does not own
Node* g_list;
std::vector<std::unique_ptr<Shape>> g_shapes;
Matrix* g_matrices;
Widget* g_widgets[40];
std::shared_ptr<Config> g_config;
Peer* g_peer;
std::list<Job> g_jobs;
std::deque<Job> g_queue;
CRecord* g_records;
std::function<long()> g_callback;
std::vector<Payload> g_payloads;
std::vector<double> g_samples;
std::atomic<int> g_ready{0};

namespace hidden {
struct Secret { long key[3]; Secret* next; };
static Secret* chain;
}  // namespace hidden

NOINLINE Widget* make_widget() { return new Widget; }  // becomes a tail call

// With link-time optimisation the compiler sees that nobody reads some of the
// variables above. It then removes them, and what they held is leaked for real.
template <typename... T>
void keep(T&... variables) {
  for (void* variable : {static_cast<void*>(&variables)...}) asm volatile("" : : "r"(variable) : "memory");
}

NOINLINE void fill() {
  for (int i = 0; i < 1000; ++i) g_orders[i] = {i, i * 0.5, "a symbol that needs its own block"};
  for (int i = 0; i < 500; ++i) {
    auto s = std::make_unique<Session>();
    s->user = "user number " + std::to_string(i) + " with a long name";
    s->events.reserve(10);
    for (int k = 0; k < 3; ++k) s->events.push_back({k, nullptr});
    s->previous = g_recent.empty() ? nullptr : g_recent.back();
    g_recent.push_back(s.get());
    g_sessions["session key " + std::to_string(i) + " padded padded"] = std::move(s);
  }
  for (int i = 0; i < 2000; ++i) g_list = new Node{g_list, i};
  for (int i = 0; i < 300; ++i) {
    if (i % 3) g_shapes.push_back(std::make_unique<Circle>());
    else g_shapes.push_back(std::unique_ptr<Shape>(new Square));
  }
  g_matrices = new Matrix[7];
  for (auto& w : g_widgets) { w = make_widget(); w->id = 1; }
  g_config = std::make_shared<Config>(Config{"/a/fairly/long/path/to/some/file", 3});
  auto a = std::make_shared<Peer>(), b = std::make_shared<Peer>();
  a->other = b;
  b->other = a;
  g_peer = a.get();
  for (int i = 0; i < 60; ++i) g_jobs.push_back({i, std::make_unique<Order>()});
  for (int i = 0; i < 80; ++i) g_queue.push_back({i, nullptr});
  for (int i = 0; i < 90; ++i) {
    auto* r = static_cast<CRecord*>(std::malloc(sizeof(CRecord)));
    r->next = g_records;
    std::strcpy(r->name, "record");
    g_records = r;
  }
  Order captured{1, 2, "captured by a lambda, long enough"};
  g_callback = [captured, extra = 5L] { return captured.id + extra; };
  g_payloads.resize(3);
  g_payloads[0].value = std::string("a string inside of a variant, long");
  g_payloads[1].value = std::make_unique<Widget>();
  g_payloads[2].note = "a string inside of an optional, long";
  g_samples.assign(1'000'000, 1.5);
  for (int i = 0; i < 30; ++i) { g_twins1[i] = clone(Twin1{{i}}); g_twins2[i] = clone(Twin2{{1.0 * i}}); }
  for (int i = 0; i < 20; ++i) { g_pointers.emplace_back(i + 3); g_order_pointers.emplace_back(i + 3); }
  for (int i = 0; i < 70; ++i) hidden::chain = new hidden::Secret{{i}, hidden::chain};
  for (auto& e : g_engines) e = new Engine;
  for (auto& c : g_cars) { c = new Car; c->trips = new Trip[3](); }
  for (auto& t : g_trucks) { t = new Truck; t->trips = new Trip[3](); }
  for (auto& f : g_fleets) { f = new Fleet; f->log = new Trip[3](); }
  for (int i = 0; i < 7; ++i) g_tank_engines[i] = g_tanks[i] = new Tank;
}

NOINLINE void leak() {
  Leaky* first = nullptr;
  for (int i = 0; i < 50; ++i) first = new Leaky{first, {i}};
  asm volatile("" : : "r"(first) : "memory");
}

NOINLINE void churn() {
  std::vector<Temp*> temps;
  for (int i = 0; i < 5000; ++i) temps.push_back(new Temp{});
  for (Temp* t : temps) delete t;
}

NOINLINE void scrub_stack() {
  volatile char junk[16384];
  for (size_t i = 0; i < sizeof junk; ++i) junk[i] = 0;
}

NOINLINE void worker() {
  Task* tasks = nullptr;
  for (int i = 0; i < 100; ++i) tasks = new Task{i, tasks};
  asm volatile("" : : "r"(tasks) : "memory");
  g_ready = 1;
  while (g_ready != 2) std::this_thread::yield();
  asm volatile("" : : "r"(tasks) : "memory");
}

int main() {
  leak();
  fill();
  churn();
  scrub_stack();
  std::thread t(worker);
  while (g_ready != 1) std::this_thread::yield();
  keep(g_engines, g_cars, g_trucks, g_fleets, g_tanks, g_tank_engines, g_twins1, g_twins2, g_pointers,
       g_order_pointers, g_orders, g_sessions, g_recent, g_list, g_shapes, g_matrices, g_widgets, g_config, g_peer,
       g_jobs, g_queue, g_records, g_callback, g_payloads, g_samples, hidden::chain);
  // gdb can only take a dump of a program that is still there.
  if (std::getenv("ZOO_WAITS_FOR_GDB")) std::raise(SIGSTOP);
  std::abort();
}
