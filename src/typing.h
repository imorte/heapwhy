// Assigns a C++ type to every heap block.
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "core_file.h"
#include "debug_info.h"
#include "heap_walker.h"

namespace heapwhy {

// Where a block's type came from, best evidence first.
enum class Origin : uint8_t {
  Untyped,
  AllocAttribute,
  Allocator,
  Vtable,
  ReturnType,
  CString,
  Pointer,  // a typed pointer elsewhere refers to it
  Sibling,  // allocated by the same `new` as a block of known type
  kCount,
};
const char* origin_name(Origin o);

// How much a reference says about ownership. Higher is stronger.
enum class Strength : uint8_t {
  Guess = 1,  // a word that happens to look like a pointer
  Raw = 2,    // a declared pointer that does not imply ownership
  Owning = 3, // the pointer a container or smart pointer frees through
};

// Pointers that come with neighbours which say how much of a buffer is in use.
enum class Buffer : uint8_t { None, Vector, Deque };

// A place inside a type that may hold a reference to a heap block.
struct Slot {
  uint32_t offset = 0;
  uint32_t label = 0;        // index into Typing::labels()
  TypeId pointee = kNoType;
  Strength strength = Strength::Raw;
  Buffer buffer = Buffer::None;
};

struct BlockType {
  TypeId type = kNoType;
  Origin origin = Origin::Untyped;
  uint32_t header = 0;   // bytes before the first element (operator new[] count)
  uint64_t count = 0;    // number of elements the block has room for
  // Elements in use: [live_from, live_to). The rest of a container's buffer is
  // uninitialised or holds the remains of old objects.
  uint64_t live_from = 0;
  uint64_t live_to = 0;
  uint32_t site = 0;     // index into Typing::sites()
  bool bounded = false;  // the live range was confirmed by the container
  bool visited = false;
  // A memory pool: the program places objects of its own in the block. It has
  // no type then, and what is inside of it is not told apart.
  bool pool = false;
};

struct TypingStats {
  std::array<uint64_t, static_cast<size_t>(Origin::kCount)> blocks{};
  std::array<uint64_t, static_cast<size_t>(Origin::kCount)> bytes{};
  // Blocks for which both the allocation site and the vtable name a type, and
  // how often they agree. An independent check on the site-based typing.
  uint64_t cross_checked = 0;
  uint64_t cross_agreed = 0;
  uint64_t spare_bytes = 0;  // vector capacity beyond its size
  uint64_t distrusted_sites = 0;
  uint64_t pool_blocks = 0;
  uint64_t pool_bytes = 0;
};

// Which evidence to use. Everything by default; less for measurements.
struct TypingOptions {
  bool alloc_attribute = true;
  bool sites = true;
};

class Typing {
 public:
  Typing(const CoreFile& core, DebugInfo& debug, const Heap& heap, TypingOptions options = {});

  void run();

  const std::vector<BlockType>& blocks() const { return blocks_; }
  const std::vector<AllocSite>& sites() const { return sites_; }
  const std::vector<std::string>& labels() const { return labels_; }
  const TypingStats& stats() const { return stats_; }

  // Every slot of `type`, with nested members flattened. Offsets that are not
  // covered by any slot are known not to hold pointers.
  const std::vector<Slot>& slots(TypeId type);

  std::string block_name(size_t block) const;

 private:
  void infer();
  void seed();
  bool find_contradictions();
  bool find_pools(const std::vector<uint8_t>& hints);
  bool first_object_only(size_t block);
  bool explains(size_t block, uint64_t offset, TypeId pointee);
  bool holds(TypeId type, uint64_t offset, TypeId pointee, int depth = 0);
  bool informative(TypeId pointee);
  const Member* flexible_member(TypeId type);
  bool compatible(TypeId allocated, TypeId pointee, int depth = 0);
  void adopt_siblings();
  void visit_locals();
  void propagate();
  void visit_region(uint64_t addr, TypeId type, uint64_t count);
  void visit_pointer(const Slot& slot, uint64_t target);
  bool assign(size_t block, TypeId type, Origin origin, bool array_new);
  uint64_t array_count(const HeapBlock& block, uint64_t element_size) const;
  void bound_buffer(Buffer kind, uint64_t slot_addr, TypeId pointee);
  void set_live(uint64_t first, uint64_t from, uint64_t to, TypeId element);

  // Where a container keeps its elements.
  struct Span {
    uint64_t first = 0;  // start of the buffer
    uint64_t from = 0;   // the part of it that is in use
    uint64_t to = 0;
    uint64_t limit = 0;  // end of the buffer
    TypeId element = kNoType;
  };
  template <typename Fn>
  void each_buffer(Buffer kind, uint64_t slot_addr, TypeId pointee, Fn&& fn);
  template <typename Fn>
  void each_pointer_in(uint64_t addr, TypeId type, uint64_t count, Fn&& fn);
  template <typename Fn>
  void each_pointer(Fn&& fn);

  // What the surrounding type says about the pointers inside it.
  enum class Context : uint8_t {
    User,      // program code: a raw pointer promises nothing
    Owner,     // a standard container or smart pointer
    Observer,  // an iterator, weak_ptr, string_view...
  };
  struct Scope {
    Context context = Context::User;
    TypeId node = kNoType;  // real type behind this container's node base
    bool tree_header = false;
    int depth = 0;
  };
  void flatten(TypeId type, uint64_t base, const std::string& path, Scope scope,
               std::vector<Slot>* out);
  void add_guesses(uint64_t base, uint64_t size, const std::string& path, std::vector<Slot>* out);
  bool opaque(TypeId id);
  bool starts_with(TypeId outer, TypeId inner, int depth = 0);
  uint32_t label(const std::string& text);
  TypeId node_type(TypeId container);

  const CoreFile& core_;
  DebugInfo& debug_;
  const Heap& heap_;
  const TypingOptions options_;

  std::vector<BlockType> blocks_;
  std::vector<AllocSite> sites_;
  std::vector<bool> distrusted_;  // parallel to sites_
  std::unordered_map<uint64_t, uint32_t> site_of_;
  std::vector<uint32_t> work_;
  std::vector<uint32_t> buffers_;  // visited last, in case their container turns up
  std::unordered_map<TypeId, std::vector<Slot>> slots_;
  std::vector<std::string> labels_;
  std::unordered_map<std::string, uint32_t> label_ids_;
  TypingStats stats_;
};

}  // namespace heapwhy
