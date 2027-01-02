// Finds every malloc block in a glibc heap, without symbols or debug info for
// libc. It relies only on the chunk header format, which has been stable for
// decades, and never on the layout of malloc_state or the thread caches, which
// changes between releases (recent ones no longer have fastbins, for example).
#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "core_file.h"

namespace heapwhy {

struct HeapBlock {
  uint64_t addr = 0;
  uint64_t size = 0;        // requested size if exact, otherwise the usable size
  uint64_t caller = 0;      // return address of the allocation, 0 if unknown
  uint64_t chunk_size = 0;  // what the allocator really spent on it
  bool exact = false;
  bool mapped = false;      // has a mapping of its own, so it ends with the page
};

struct HeapRange {
  uint64_t lo = 0;
  uint64_t hi = 0;
};

struct HeapStats {
  uint64_t live_blocks = 0;
  uint64_t live_bytes = 0;      // sum of HeapBlock::size
  uint64_t live_chunk_bytes = 0;
  uint64_t tagged_blocks = 0;
  uint64_t free_bytes = 0;      // in the allocator's bins
  uint64_t cached_bytes = 0;    // freed, but parked in thread caches or fastbins
  uint64_t top_bytes = 0;       // never used tail of each arena
};

struct Heap {
  std::vector<HeapBlock> blocks;  // sorted by address
  std::vector<HeapRange> ranges;  // memory that belongs to the allocator, sorted
  HeapStats stats;

  // Index of the block that contains addr, or -1.
  int64_t find(uint64_t addr) const;
  bool owns(uint64_t addr) const;
};

// `file_ranges` are address ranges known to be backed by loaded modules; they
// are skipped. `code_ranges` are the parts of them that hold code: gdb leaves
// such memory out of a dump. `instrumented` says whether the runtime was
// loaded, which makes a missing tag meaningful.
Heap walk_glibc_heap(const CoreFile& core, const std::vector<HeapRange>& file_ranges,
                     const std::vector<HeapRange>& code_ranges, bool instrumented);

}  // namespace heapwhy
