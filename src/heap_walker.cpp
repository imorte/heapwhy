#include "heap_walker.h"

#include <algorithm>
#include <optional>
#include <unordered_map>

#include "../runtime/tag.h"

namespace heapwhy {
namespace {

constexpr uint64_t kPage = 4096;
constexpr uint64_t kPrevInUse = 1;
constexpr uint64_t kMmapped = 2;
constexpr uint64_t kFlags = 7;
constexpr uint64_t kMinChunk = 32;
constexpr uint64_t kHeader = 16;
constexpr uint64_t kArenaAlign = 64ull << 20;  // HEAP_MAX_SIZE on 64-bit

struct Chunk {
  uint64_t addr;
  uint64_t raw_size;
  uint64_t size() const { return raw_size & ~kFlags; }
};

class Walker {
 public:
  Walker(const CoreFile& core, const std::vector<HeapRange>& files, bool instrumented)
      : core_(core), files_(files), instrumented_(instrumented) {}

  Heap run() {
    const std::vector<Segment>& segments = core_.segments();
    for (size_t i = 0; i < segments.size(); ++i) {
      uint64_t lo = anonymous_start(segments[i]), hi = segments[i].data_hi;
      if (lo >= hi) continue;
      // Transparent huge pages make the kernel split a heap in the middle.
      while (i + 1 < segments.size() && segments[i + 1].lo == hi && hi < segments[i].run_hi &&
             anonymous_start(segments[i + 1]) == hi)
        hi = segments[++i].data_hi;
      walk_region(lo, hi);
    }
    // Free blocks are recognised by pointers into the heap, so all ranges have
    // to be known before any chunk can be classified.
    std::sort(heap_.ranges.begin(), heap_.ranges.end(),
              [](const HeapRange& a, const HeapRange& b) { return a.lo < b.lo; });
    find_cache_key();
    for (const auto& chain : chains_) classify(chain);
    std::sort(heap_.blocks.begin(), heap_.blocks.end(),
              [](const HeapBlock& a, const HeapBlock& b) { return a.addr < b.addr; });
    return std::move(heap_);
  }

 private:
  // First address in the segment that may belong to the allocator, or its end.
  // A segment can begin with the .bss of the program: the kernel merges it with
  // the heap behind it when address space randomisation is off.
  uint64_t anonymous_start(const Segment& s) const {
    if (!s.writable || core_.find_file(s.lo)) return s.hi;
    uint64_t start = s.lo;
    for (const HeapRange& r : files_)
      if (r.lo <= start && start < r.hi) start = (r.hi + kPage - 1) & ~(kPage - 1);
    return start;
  }

  // Follows chunk sizes from lo. A genuine heap ends exactly at hi, either with
  // the top chunk or with the small fenceposts glibc writes when it abandons a
  // heap; anything else runs into an impossible size almost immediately.
  bool follow_chain(uint64_t lo, uint64_t hi, std::vector<Chunk>* out) const {
    out->clear();
    const std::byte* mem = core_.view(lo, hi - lo);
    if (!mem) return false;
    uint64_t at = lo;
    while (at < hi) {
      if (hi - at < kHeader) return false;
      uint64_t raw;
      std::memcpy(&raw, mem + (at - lo) + 8, sizeof raw);
      uint64_t size = raw & ~kFlags;
      if (size == 0 || size == kHeader) return out->size() > 1 && hi - at <= 4 * kHeader;
      if (size < kMinChunk || size % 16 || size > hi - at || (raw & kMmapped)) return false;
      out->push_back({at, raw});
      at += size;
    }
    return out->size() > 1;
  }

  void walk_region(uint64_t lo, uint64_t hi) {
    if (walk_thread_arenas(lo, hi)) return;
    if (walk_main_heap(lo, hi)) return;
    walk_mmapped(lo, hi);
  }

  // The brk heap normally starts at the first byte of its mapping, but it may
  // have been merged with something in front of it.
  bool walk_main_heap(uint64_t lo, uint64_t hi) {
    std::vector<Chunk> chain;
    for (uint64_t start = lo; start < hi; start += kPage) {
      auto raw = core_.read<uint64_t>(start + 8);
      // The very first chunk has nothing in front of it.
      if (!raw || (*raw & kFlags) != kPrevInUse) continue;
      if (!follow_chain(start, hi, &chain)) continue;
      heap_.ranges.push_back({start, hi});
      heap_.stats.arenas++;
      chains_.push_back(std::move(chain));
      return true;
    }
    return false;
  }

  // Arenas other than the main one live in 64 MiB aligned heaps that begin with
  // struct heap_info { arena, prev, size, mprotect_size, ... }.
  bool walk_thread_arenas(uint64_t lo, uint64_t hi) {
    bool found = false;
    uint64_t base = (lo + kArenaAlign - 1) & ~(kArenaAlign - 1);
    for (; base < hi; base += kArenaAlign) {
      auto arena = core_.read<uint64_t>(base);
      auto prev = core_.read<uint64_t>(base + 8);
      auto size = core_.read<uint64_t>(base + 16);
      auto committed = core_.read<uint64_t>(base + 24);
      if (!arena || !prev || !size || !committed) continue;
      if (*size == 0 || *size % kPage || *size > kArenaAlign || *committed < *size) continue;
      if (*size > hi - base || *prev % kArenaAlign) continue;
      uint64_t arena_offset = *arena % kArenaAlign;
      if (arena_offset < 32 || arena_offset > 128 || !core_.find(*arena)) continue;

      // The first heap of an arena also holds its malloc_state, whose size
      // depends on the glibc version: probe for the chunk that comes after it.
      bool first = *arena - arena_offset == base;
      uint64_t from = base + (first ? arena_offset + 512 : 32);
      uint64_t to = base + (first ? 8192 : 256);
      std::vector<Chunk> chain;
      for (uint64_t start = (from + 15) & ~15ull; start < to; start += 16) {
        if (!follow_chain(start, base + *size, &chain)) continue;
        heap_.ranges.push_back({base, base + *size});
        if (first) heap_.stats.arenas++;
        chains_.push_back(std::move(chain));
        found = true;
        break;
      }
    }
    return found;
  }

  // Large blocks get their own mapping: { offset from the start of the mapping,
  // size | 2 }, then the block. The offset is zero unless the program asked for
  // a particular alignment. The kernel merges neighbouring mappings, so every
  // page may start one.
  void walk_mmapped(uint64_t lo, uint64_t hi) {
    const std::byte* mem = core_.view(lo, hi - lo);
    if (!mem) return;
    auto word = [&](uint64_t addr) {
      uint64_t w;
      std::memcpy(&w, mem + (addr - lo), sizeof w);
      return w;
    };
    // Returns the end of the mapping if there is a chunk header at `header`.
    auto accept = [&](uint64_t header) -> uint64_t {
      uint64_t offset = word(header), raw = word(header + 8);
      if ((raw & kFlags) != kMmapped || offset > header - lo) return 0;
      uint64_t start = header - offset;
      if (start % kPage || (offset && !instrumented_)) return 0;
      if ((raw & ~kFlags) < kMinChunk || (raw & ~kFlags) > hi - header) return 0;
      HeapBlock b;
      b.addr = header + kHeader;
      uint64_t end = hw_block_end(b.addr, raw);
      if (end % kPage || end > hi || end < b.addr + HW_TAG_SIZE) return 0;
      b.chunk_size = end - start;
      b.size = end - b.addr;
      bool tagged = apply_tag(end - HW_TAG_SIZE, &b);
      if (!tagged && instrumented_) return 0;
      heap_.ranges.push_back({start, end});
      heap_.stats.mmapped++;
      add_live(b, tagged);
      return end;
    };
    for (uint64_t page = lo; page < hi;) {
      uint64_t end = accept(page);
      if (!end && instrumented_) {
        // Aligned to more than a page: the header ends right at the boundary.
        if (page > lo) end = accept(page - kHeader);
        // Aligned to less: the offset must match the position in this page.
        for (uint64_t h = page + 16; !end && h < page + kPage; h += 16)
          if (word(h) == h - page) end = accept(h);
      }
      page = end ? end : page + kPage;
    }
  }

  bool apply_tag(uint64_t tag_addr, HeapBlock* b) const {
    if (!instrumented_) return false;
    auto tag = core_.read<uint64_t>(tag_addr);
    if (!tag || !hw_tag_valid(tag_addr, *tag)) return false;
    // One random word in 256 passes the check. Hardly any also names code.
    const Segment* code = core_.find(hw_tag_caller(*tag) - 1);
    if (!code || !code->executable) return false;
    uint64_t slack = hw_tag_slack(*tag);
    uint64_t room = b->size - HW_TAG_SIZE;
    if (slack != HW_SLACK_UNKNOWN && slack > room) return false;
    b->caller = hw_tag_caller(*tag);
    b->exact = slack != HW_SLACK_UNKNOWN;
    b->size = b->exact ? room - slack : room;
    return true;
  }

  void add_live(const HeapBlock& b, bool tagged) {
    heap_.stats.live_blocks++;
    heap_.stats.live_bytes += b.size;
    heap_.stats.live_chunk_bytes += b.chunk_size;
    heap_.stats.tagged_blocks += tagged;
    heap_.blocks.push_back(b);
  }

  // Thread caches and fastbins keep freed chunks marked as in use, but link them
  // through the first word, xor-ed with its own address shifted by a page
  // ("safe linking", since glibc 2.32). Returns the decoded link if it is null
  // or points into the heap.
  std::optional<uint64_t> cache_link(uint64_t user) const {
    auto link = core_.read<uint64_t>(user);
    if (!link || *link == 0) return std::nullopt;
    uint64_t next = *link ^ (user >> 12);
    if (next == 0 || (next % 16 == 0 && in_heap(next))) return next;
    return std::nullopt;
  }

  // The link alone is not proof, because it stays behind when the block is
  // handed out again and the program does not initialise it. Thread caches also
  // put a key into the second word, the same one everywhere, and remove it on
  // reuse. The key is random, so it has to be found by majority.
  void find_cache_key() {
    std::unordered_map<uint64_t, uint64_t> votes;
    for (const auto& chain : chains_)
      for (const Chunk& c : chain)
        if (c.size() >= kMinChunk && cache_link(c.addr + kHeader))
          if (auto key = core_.read<uint64_t>(c.addr + kHeader + 8); key && *key) votes[*key]++;
    uint64_t best = 1;  // a single vote proves nothing
    for (auto [key, count] : votes)
      if (count > best) best = count, cache_key_ = key;
  }

  bool looks_cached(uint64_t user, uint64_t size, bool untagged) const {
    auto next = cache_link(user);
    if (!next && untagged) {
      // Before 2.32 links were plain, and the key was the address of the cache.
      auto link = core_.read<uint64_t>(user), key = core_.read<uint64_t>(user + 8);
      return link && key && (*link == 0 || in_heap(*link)) && *key % 16 == 0 && in_heap(*key);
    }
    if (!next) return false;
    // The runtime wipes the tag on free, so no further proof is needed.
    if (untagged) return true;
    if (cache_key_ && core_.read<uint64_t>(user + 8) == cache_key_) return true;
    // Fastbins (gone in recent releases) have no key; they link chunk headers
    // of the same size.
    if (*next == 0) return false;
    auto other = core_.read<uint64_t>(*next + 8);
    return other && (*other & ~kFlags) == size && size <= 176;
  }

  bool in_heap(uint64_t addr) const {
    auto it = std::upper_bound(heap_.ranges.begin(), heap_.ranges.end(), addr,
                               [](uint64_t a, const HeapRange& r) { return a < r.lo; });
    return it != heap_.ranges.begin() && addr < std::prev(it)->hi;
  }

  void classify(const std::vector<Chunk>& chain) {
    for (size_t i = 0; i < chain.size(); ++i) {
      const Chunk& c = chain[i];
      if (i + 1 == chain.size()) {
        heap_.stats.top_bytes += c.size();
        break;
      }
      if (!(chain[i + 1].raw_size & kPrevInUse)) {
        heap_.stats.free_bytes += c.size();
        continue;
      }
      HeapBlock b;
      b.addr = c.addr + kHeader;
      b.chunk_size = c.size();
      b.size = c.size() - 8;
      bool tagged = apply_tag(hw_block_end(b.addr, c.raw_size) - HW_TAG_SIZE, &b);
      bool wiped = instrumented_ && core_.read<uint64_t>(hw_block_end(b.addr, c.raw_size) - HW_TAG_SIZE) == 0u;
      if (!tagged && looks_cached(b.addr, c.size(), wiped)) {
        heap_.stats.cached_bytes += c.size();
        continue;
      }
      add_live(b, tagged);
    }
  }

  const CoreFile& core_;
  const std::vector<HeapRange>& files_;
  const bool instrumented_;
  std::vector<std::vector<Chunk>> chains_;
  uint64_t cache_key_ = 0;
  Heap heap_;
};

}  // namespace

int64_t Heap::find(uint64_t addr) const {
  auto it = std::upper_bound(blocks.begin(), blocks.end(), addr,
                             [](uint64_t a, const HeapBlock& b) { return a < b.addr; });
  if (it == blocks.begin()) return -1;
  --it;
  // A zero-sized block still has an identity: a pointer to its start.
  if (addr - it->addr >= std::max<uint64_t>(it->size, 1)) return -1;
  return it - blocks.begin();
}

bool Heap::owns(uint64_t addr) const {
  auto it = std::upper_bound(ranges.begin(), ranges.end(), addr,
                             [](uint64_t a, const HeapRange& r) { return a < r.lo; });
  return it != ranges.begin() && addr < std::prev(it)->hi;
}

Heap walk_glibc_heap(const CoreFile& core, const std::vector<HeapRange>& file_ranges,
                     bool instrumented) {
  return Walker(core, file_ranges, instrumented).run();
}

}  // namespace heapwhy
