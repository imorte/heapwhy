// What the analysis found, as plain data: the numbers and names that every kind
// of output shows. Nothing here refers to memory contents.
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include "graph.h"

namespace heapwhy {

struct Analysis {
  const CoreFile& core;
  DebugInfo& debug;
  const Heap& heap;
  Typing& typing;
  Graph& graph;
};

// Maps every node of the graph to a small integer that stands for its display
// name.
struct NameTable {
  std::vector<std::string> names;
  std::vector<uint32_t> of_node;

  explicit NameTable(const Graph& g);
  const std::string& name(uint32_t node) const { return names[of_node[node]]; }
};

// Children in the dominator tree.
struct DominatorTree {
  std::vector<uint64_t> first;
  std::vector<uint32_t> children;

  explicit DominatorTree(const Graph& g);
};

struct Summary {
  struct Heap {
    uint64_t live_bytes = 0;
    uint64_t live_blocks = 0;
    uint64_t overhead_bytes = 0;  // malloc headers, padding and tags
    uint64_t freed_bytes = 0;     // freed, but kept by the allocator
    uint64_t spare_bytes = 0;     // vector capacity beyond its size; part of the live bytes
    bool tracked = false;         // the process ran with the runtime
    bool debug_info = false;      // at least one module has it
  };

  // How many blocks got their type from one kind of evidence.
  struct Evidence {
    Origin origin = Origin::Untyped;
    uint64_t blocks = 0;
    uint64_t bytes = 0;
  };
  struct Coverage {
    std::vector<Evidence> by_origin;  // one for each Origin, untyped blocks first
    uint64_t cross_checked = 0;       // objects with both an allocation site and a vtable
    uint64_t cross_agreed = 0;        // ... for which the two name the same type
    uint64_t distrusted_sites = 0;
    uint64_t pool_blocks = 0;
    uint64_t pool_bytes = 0;
  };

  struct Type {
    std::string name;
    uint64_t blocks = 0;
    uint64_t own = 0;
    uint64_t retained = 0;  // by the outermost objects: nested ones are not counted twice
  };

  // A node of the ownership tree: all objects with one name that the parent
  // keeps alive. Objects that are kept alive by others of the same name, like
  // the nodes of a list or a tree, are part of the same node.
  struct Node {
    enum class Kind : uint8_t {
      Root,
      Global,
      Local,
      ModuleData,
      Stack,
      Memory,
      Unreachable,
      Type,
      Untyped,
      Pool,
      Other,  // what was cut off: small nodes, and everything below the deepest level
    };
    std::string name;
    Kind kind = Kind::Type;
    std::string field;      // through which the parent refers to it, if that is always the same one
    uint64_t objects = 0;   // variables or blocks; for Other, all blocks in it
    uint64_t own = 0;
    uint64_t retained = 0;  // always own + the retained bytes of the children
    bool shared = false;    // held from several places, so nothing owns it alone
    std::vector<Node> children;  // biggest first, Other last
  };

  Heap heap;
  Coverage coverage;
  std::vector<Type> types;  // biggest own size first
  Node tree;
  uint64_t leaked_blocks = 0;
  uint64_t leaked_bytes = 0;
};

struct SummaryOptions {
  static constexpr uint32_t kMaxDepth = 256;

  // Nodes of the ownership tree that retain less than this share of the live
  // bytes are merged into an Other node.
  double min_percent = 0.1;
  // Levels below the root. What the nodes of the last one hold is an Other node.
  uint32_t max_depth = 8;
};

Summary summarize(const Analysis& a, const SummaryOptions& options = {});

// One JSON document. README.md describes it; increase "format" when a reader
// of the old one would get it wrong.
void write_json(const Summary& s, std::FILE* out);

// With the quotes around it. Bytes that are not UTF-8 become U+FFFD.
std::string json_string(std::string_view text);

inline double percent(uint64_t part, uint64_t whole) {
  return whole ? 100.0 * static_cast<double>(part) / static_cast<double>(whole) : 0.0;
}

}  // namespace heapwhy
