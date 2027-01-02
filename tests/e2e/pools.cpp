// Memory pools: blocks in which a program places many objects of its own. The
// first of them starts where the block starts, so a pointer to it looks just like
// a pointer to the block. check.py lists what must be found.
#include <cstddef>
#include <cstdlib>
#include <memory>
#include <memory_resource>
#include <new>
#include <string>
#include <utility>
#include <vector>

// A bump allocator of the kind that programs write by hand.
class Arena {
 public:
  explicit Arena(size_t chunk) : chunk_(chunk) {}

  template <typename T, typename... Args>
  T* make(Args&&... args) {
    return new (allocate(sizeof(T))) T{std::forward<Args>(args)...};
  }

 private:
  void* allocate(size_t size) {
    size = (size + 15) & ~size_t{15};  // aligned like the results of malloc
    if (size > static_cast<size_t>(end_ - next_)) grow();
    return std::exchange(next_, next_ + size);
  }
  [[gnu::noinline]] void grow() {
    next_ = static_cast<char*>(std::malloc(chunk_));
    end_ = next_ + chunk_;
    chunks_.push_back(next_);
  }

  size_t chunk_;
  char* next_ = nullptr;
  char* end_ = nullptr;
  std::vector<char*> chunks_;
};

// ---- One type -------------------------------------------------------------
// 24 bytes each, but 32 bytes apart: a chunk is not an array of them.
struct Particle { double x, y; Particle* next; };
constexpr size_t kParticleChunk = 16000;
Arena g_particle_arena(kParticleChunk);
std::vector<Particle*> g_particles;

// ---- Several types ----------------------------------------------------------
// 32 bytes each, and 255 fit into a chunk, so every chunk starts with another one.
struct Sample { double values[4]; };
struct Label { std::string text; };
struct Shape { virtual ~Shape() = default; double x = 0, y = 0; };
struct Circle : Shape { double r = 1; };
struct Link { Link* next; Label* label; Shape* shape; Sample* sample; };
constexpr size_t kMixedChunk = 255 * 32;
Arena g_mixed_arena(kMixedChunk);
std::vector<Sample*> g_samples;
std::vector<Label*> g_labels;
std::vector<Shape*> g_shapes;
std::vector<Link*> g_links;

// ---- std::pmr ---------------------------------------------------------------
std::pmr::monotonic_buffer_resource g_buffer;
std::vector<std::pmr::vector<int>> g_series;
// A pool that has handed out a single piece so far.
std::pmr::monotonic_buffer_resource g_spare;
std::pmr::vector<double> g_few{&g_spare};

// ---- Not pools, although pointers lead into the middle of them ----------------
struct Key { long id; };
struct Stamp { long time; };
struct Row : Key, Stamp { double cells[4]; long total; };
constexpr int kRows = 300;
Row* g_rows;                     // an array from malloc
Row* g_rows_end;                 // one past its end
std::vector<Row*> g_marked;      // some of its elements
Stamp* g_stamp;                  // a base class that is not the first one
double* g_cell;                  // a member of a member
std::shared_ptr<long> g_alias;   // owns one thing and points to another

std::vector<Row> g_table;
std::vector<Row>::iterator g_cursor;
std::vector<Row*> g_table_rows;
long* g_table_total;
// Reads two numbers of a row as something else. The vector knows better what
// its buffer holds.
struct Point { double x, y; };
Point* g_point;

double* g_curve;
double* g_peak;

// A flexible array member: one object, however long it is.
struct Packet { long length; Row rows[]; };
Packet* g_packet;
Row* g_packet_row;

// Hands out memory from a buffer of its own: the vector's elements are inside
// of this object, and it is still one object.
struct Scratch {
  std::byte storage[2048];
  std::pmr::monotonic_buffer_resource resource{storage, sizeof storage, std::pmr::null_memory_resource()};
  std::pmr::vector<int> numbers{&resource};
};
Scratch* g_scratch;

[[gnu::noinline]] void fill_pools() {
  // Three full chunks, and a fourth one with a single particle in it.
  for (int i = 0; i < 3 * 500 + 1; ++i) {
    Particle* last = g_particles.empty() ? nullptr : g_particles.back();
    g_particles.push_back(g_particle_arena.make<Particle>(1.0 * i, 2.0 * i, last));
  }

  Link* last = nullptr;
  for (int i = 0; i < 600; ++i) {
    g_samples.push_back(g_mixed_arena.make<Sample>());
    // Long enough to need a block of its own, which nothing else refers to.
    g_labels.push_back(g_mixed_arena.make<Label>("label number " + std::to_string(i) + ", kept in a pool"));
    g_shapes.push_back(g_mixed_arena.make<Circle>());
    last = g_mixed_arena.make<Link>(last, g_labels.back(), g_shapes.back(), g_samples.back());
    g_links.push_back(last);
  }

  g_series.reserve(1000);
  for (int i = 0; i < 1000; ++i) g_series.emplace_back(100, i, &g_buffer);
  g_few.assign(10, 0.5);
}

[[gnu::noinline]] void fill_others() {
  g_rows = static_cast<Row*>(std::malloc(kRows * sizeof(Row)));
  for (int i = 0; i < kRows; ++i) {
    new (&g_rows[i]) Row{};
    if (i % 3 == 0) g_marked.push_back(&g_rows[i]);
  }
  g_rows_end = g_rows + kRows;
  g_stamp = &g_rows[10];
  g_cell = &g_rows[20].cells[2];
  g_alias = std::shared_ptr<long>(std::make_shared<Key>(), &g_rows[40].total);

  g_table.resize(200);
  for (Row& row : g_table) g_table_rows.push_back(&row);
  g_cursor = g_table.begin() + 5;
  g_table_total = &g_table[7].total;
  g_point = reinterpret_cast<Point*>(&g_table[3].cells[1]);

  g_curve = new double[1000]{};
  g_peak = &g_curve[500];

  g_packet = static_cast<Packet*>(std::malloc(sizeof(Packet) + 5 * sizeof(Row)));
  g_packet->length = 5;
  for (int i = 0; i < 5; ++i) new (&g_packet->rows[i]) Row{};
  g_packet_row = &g_packet->rows[3];

  g_scratch = new Scratch;
  g_scratch->numbers.assign(200, 7);
}

// Pointers that the functions above left behind would be further references.
[[gnu::noinline]] void scrub_stack() {
  volatile char junk[16384];
  for (size_t i = 0; i < sizeof junk; ++i) junk[i] = 0;
}

int main() {
  fill_pools();
  fill_others();
  scrub_stack();
  std::abort();
}
