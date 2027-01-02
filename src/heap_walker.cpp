#include "heap_walker.h"

#include <algorithm>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>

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
  Walker(const CoreFile& core, const std::vector<HeapRange>& files, std::vector<HeapRange> code, bool instrumented)
      : core_(core), files_(files), code_(std::move(code)), instrumented_(instrumented) {
    std::sort(code_.begin(), code_.end(), [](const HeapRange& a, const HeapRange& b) { return a.lo < b.lo; });
  }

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
    find_tops();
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

  // Neighbouring mappings with the same protection are merged by the kernel, so
  // one region can hold any mix of heaps, large blocks and unrelated memory.
  void walk_region(uint64_t lo, uint64_t hi) {
    region_ = core_.view(lo, hi - lo);
    if (!region_) return;
    region_lo_ = lo, region_hi_ = hi;
    uint64_t rest = lo;  // end of the last part that was recognised
    for (uint64_t at = lo; at < hi;) {
      uint64_t end = walk_thread_heap(at, hi);
      if (!end) end = walk_main_heap(at, hi);
      if (!end) end = walk_mmapped(at, rest, hi);
      if (end) rest = end;
      at = end ? end : at + kPage;
    }
  }

  // Reads from the current region; zero outside of it.
  uint64_t word(uint64_t addr) const {
    uint64_t w = 0;
    if (addr >= region_lo_ && addr < region_hi_ && region_hi_ - addr >= sizeof w)
      std::memcpy(&w, region_ + (addr - region_lo_), sizeof w);
    return w;
  }

  // Follows chunk sizes from lo and returns the end of the heap, or 0 if this is
  // not one. Anything but a genuine heap runs into an impossible size almost
  // immediately. The chain ends with the top chunk, or with a fencepost if glibc
  // had to continue the heap elsewhere.
  uint64_t follow_chain(uint64_t lo, uint64_t hi, std::vector<Chunk>* out) const {
    out->clear();
    uint64_t at = lo;
    while (at < hi) {
      if (hi - at < kHeader) return 0;
      uint64_t raw = word(at + 8);
      uint64_t size = raw & ~kFlags;
      bool last = hi - at <= 4 * kHeader && out->size() > 1;
      if (size == 0 && last) return hi;
      if (size == kHeader && !out->empty()) {
        // Its flag tells whether the block in front of it is in use.
        out->push_back({at, raw});
        if (last) return hi;
        // Always two in a row at the end of a page, or three if what was left of
        // the top chunk is too small to be of use.
        uint64_t end = (at + kPage) & ~(kPage - 1);
        if (end > hi || end - at < 2 * kHeader || end - at > 3 * kHeader) return 0;
        for (uint64_t next = at + kHeader; next < end; next += kHeader)
          if (word(next + 8) != (kHeader | kPrevInUse)) return 0;
        return end;
      }
      if (size < kMinChunk || size % 16 || size > hi - at || (raw & kMmapped))
        return at % kPage == 0 && out->size() > 1 && may_end_at(at, hi, *out) ? at : 0;
      out->push_back({at, raw});
      at += size;
    }
    return out->size() > 1 ? hi : 0;
  }

  // Whether a chain that stops making sense at a page boundary was a heap up to
  // there: something else of the allocator follows, or it has tagged blocks.
  bool may_end_at(uint64_t at, uint64_t hi, const std::vector<Chunk>& chain) const {
    HeapBlock b;
    if (thread_heap_size(at, hi) || mmapped_end(at, at, hi, &b)) return true;
    return std::any_of(chain.begin(), chain.end(), [&](const Chunk& c) {
      HeapBlock block;
      block.addr = c.addr + kHeader;
      block.size = c.size() - 8;
      return apply_tag(hw_block_end(block.addr, c.raw_size) - HW_TAG_SIZE, &block);
    });
  }

  // The main heap starts on a page boundary, but not always at the beginning of
  // a mapping. If brk cannot grow, it consists of several pieces.
  uint64_t walk_main_heap(uint64_t at, uint64_t hi) {
    // The very first chunk has nothing in front of it.
    if ((word(at + 8) & kFlags) != kPrevInUse) return 0;
    std::vector<Chunk> chain;
    uint64_t end = follow_chain(at, hi, &chain);
    if (!end) return 0;
    heap_.ranges.push_back({at, end});
    chains_.push_back(std::move(chain));
    return end;
  }

  // Arenas other than the main one live in 64 MiB aligned heaps that begin with
  // struct heap_info { arena, prev, size, mprotect_size, ... }. Returns the size
  // of the heap at `base`, or 0.
  uint64_t thread_heap_size(uint64_t base, uint64_t hi) const {
    if (base % kArenaAlign || hi - base < kPage) return 0;
    uint64_t arena = word(base), prev = word(base + 8), size = word(base + 16);
    if (!arena || size == 0 || size % kPage || size > kArenaAlign || word(base + 24) < size) return 0;
    if (size > hi - base || prev % kArenaAlign) return 0;
    uint64_t arena_offset = arena % kArenaAlign;
    return arena_offset >= 32 && arena_offset <= 128 && core_.find(arena) ? size : 0;
  }

  uint64_t walk_thread_heap(uint64_t base, uint64_t hi) {
    uint64_t size = thread_heap_size(base, hi);
    if (!size) return 0;
    // The first heap of an arena also holds its malloc_state, whose size
    // depends on the glibc version: probe for the chunk that comes after it.
    uint64_t arena = word(base), arena_offset = arena % kArenaAlign;
    bool first = arena - arena_offset == base;
    uint64_t from = base + (first ? arena_offset + 512 : 32);
    uint64_t to = base + (first ? 8192 : 256);
    std::vector<Chunk> chain;
    for (uint64_t start = (from + 15) & ~15ull; start < to; start += 16) {
      if (follow_chain(start, base + size, &chain) != base + size) continue;
      heap_.ranges.push_back({base, base + size});
      chains_.push_back(std::move(chain));
      return base + size;
    }
    return 0;
  }

  // Large blocks get their own mapping: { offset from the start of the mapping,
  // size | 2 }, then the block. The offset is zero unless the program asked for
  // a particular alignment. Returns the end of the mapping if there is such a
  // header at `header`, or 0.
  uint64_t mmapped_end(uint64_t header, uint64_t lo, uint64_t hi, HeapBlock* b, bool* tagged = nullptr) const {
    uint64_t offset = word(header), raw = word(header + 8);
    if ((raw & kFlags) != kMmapped || offset > header - lo) return 0;
    uint64_t start = header - offset;
    if (start % kPage || (offset && !instrumented_)) return 0;
    if ((raw & ~kFlags) < kMinChunk || (raw & ~kFlags) > hi - header) return 0;
    b->addr = header + kHeader;
    uint64_t end = hw_block_end(b->addr, raw);
    if (end % kPage || end > hi || end < b->addr + HW_TAG_SIZE) return 0;
    b->chunk_size = end - start;
    b->size = end - b->addr;
    b->mapped = true;
    bool has_tag = apply_tag(end - HW_TAG_SIZE, b);
    if (tagged) *tagged = has_tag;
    return has_tag || !instrumented_ ? end : 0;
  }

  uint64_t walk_mmapped(uint64_t page, uint64_t lo, uint64_t hi) {
    HeapBlock b;
    bool tagged = false;
    uint64_t end = mmapped_end(page, lo, hi, &b, &tagged);
    if (!end && instrumented_) {
      // Aligned to more than a page: the header ends right at the boundary.
      if (page > lo) end = mmapped_end(page - kHeader, lo, hi, &b, &tagged);
      // Aligned to less: the offset must match the position in this page.
      for (uint64_t h = page + 16; !end && h < page + kPage; h += 16)
        if (word(h) == h - page) end = mmapped_end(h, lo, hi, &b, &tagged);
    }
    if (!end) return 0;
    heap_.ranges.push_back({end - b.chunk_size, end});
    add_live(b, tagged);
    return end;
  }

  bool apply_tag(uint64_t tag_addr, HeapBlock* b) const {
    if (!instrumented_) return false;
    auto tag = core_.read<uint64_t>(tag_addr);
    if (!tag || !hw_tag_valid(tag_addr, *tag)) return false;
    // One random word in 256 passes the check. Hardly any also names code.
    if (!is_code(hw_tag_caller(*tag) - 1)) return false;
    uint64_t slack = hw_tag_slack(*tag);
    uint64_t room = b->size - HW_TAG_SIZE;
    if (slack != HW_SLACK_UNKNOWN && slack > room) return false;
    b->caller = hw_tag_caller(*tag);
    b->exact = slack != HW_SLACK_UNKNOWN;
    b->size = b->exact ? room - slack : room;
    return true;
  }

  bool is_code(uint64_t addr) const {
    // The modules come first. If a mapping is just what is in the file, gdb
    // writes nothing about it into the dump, unless the file starts there.
    // With ld.bfd the code is at the start of a program, with lld it is not.
    auto next = std::upper_bound(code_.begin(), code_.end(), addr, [](uint64_t a, const HeapRange& r) { return a < r.lo; });
    if (next != code_.begin() && addr < std::prev(next)->hi) return true;
    // Code that belongs to no module, such as what a JIT compiler wrote.
    const Segment* segment = core_.find(addr);
    return segment && segment->executable;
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

  // If a new piece of the main heap ends where an older one begins, its top chunk
  // is not the last of the chain and looks like a block in use. Only libc's own
  // data points to the header of a chunk, though, and never to one in use.
  void find_tops() {
    std::unordered_set<uint64_t> candidates;
    for (const auto& chain : chains_)
      for (size_t i = 0; i + 1 < chain.size(); ++i)
        if (chain[i + 1].addr % kPage == 0 && (chain[i + 1].raw_size & kPrevInUse)) candidates.insert(chain[i].addr);
    if (candidates.empty()) return;
    for (const Segment& s : core_.segments()) {
      if (!s.writable) continue;
      for (const HeapRange& r : files_) {
        uint64_t lo = (std::max(s.lo, r.lo) + 7) & ~7ull, hi = std::min(s.data_hi, r.hi);
        for (; lo < hi && hi - lo >= 8; lo += 8)
          if (auto w = core_.read<uint64_t>(lo); w && candidates.contains(*w)) tops_.insert(*w);
      }
    }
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
      if (i + 1 == chain.size() || tops_.contains(c.addr)) {
        heap_.stats.top_bytes += c.size();
        continue;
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
  std::vector<HeapRange> code_;  // sorted
  const bool instrumented_;
  const std::byte* region_ = nullptr;
  uint64_t region_lo_ = 0, region_hi_ = 0;
  std::vector<std::vector<Chunk>> chains_;
  std::unordered_set<uint64_t> tops_;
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
                     const std::vector<HeapRange>& code_ranges, bool instrumented) {
  return Walker(core, file_ranges, code_ranges, instrumented).run();
}

}  // namespace heapwhy
