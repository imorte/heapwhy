// The reference graph over heap blocks, and what each object keeps alive.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "core_file.h"
#include "debug_info.h"
#include "heap_walker.h"
#include "typing.h"

namespace heapwhy {

inline constexpr uint32_t kNoNode = UINT32_MAX;

struct Edge {
  uint32_t to = 0;
  uint32_t label = 0;  // index into Typing::labels()
  Strength strength = Strength::Guess;
};

// Compressed adjacency lists. Node 0 is the root of everything.
struct Digraph {
  std::vector<uint64_t> first;  // size() == nodes + 1
  std::vector<Edge> edges;
  uint32_t nodes() const { return first.empty() ? 0 : static_cast<uint32_t>(first.size() - 1); }
};

// Decides which references matter.
//
// A plain "who can reach whom" analysis treats every pointer alike, so one
// stale word on a stack, or a cache that merely observes an object, is enough
// to stop its real owner from being credited for it. Instead, a node only
// keeps its strongest incoming references: if something owns it, raw pointers
// to it are ignored, and if anything points to it properly, guesses are.
//
// Weaker references are taken back where they are all that makes a node
// reachable, e.g. for a cycle of shared_ptr that is entered through a raw
// pointer. Reachability is therefore exactly that of the full graph.
//
// Returns, for each node, the weakest strength it accepts; 0 if unreachable.
std::vector<uint8_t> accepted_strength(const Digraph& g);

// Immediate dominators from node 0 (Lengauer-Tarjan). Unreachable nodes get
// kNoNode. Only edges with strength >= accept[to] are followed.
std::vector<uint32_t> immediate_dominators(const Digraph& g, const std::vector<uint8_t>& accept);

struct Root {
  enum class Kind : uint8_t { Global, Local, ModuleData, Stack, Memory, Leaked } kind;
  std::string name;
};

class Graph {
 public:
  Graph(const CoreFile& core, DebugInfo& debug, const Heap& heap, Typing& typing);

  // Nodes: 0, then the roots, then the heap blocks in address order.
  uint32_t nodes() const { return digraph_.nodes(); }
  uint32_t first_block() const { return 1 + static_cast<uint32_t>(roots_.size()); }
  bool is_block(uint32_t node) const { return node >= first_block(); }
  bool is_root(uint32_t node) const { return node > 0 && node < first_block(); }
  size_t block_of(uint32_t node) const { return node - first_block(); }
  uint32_t node_of(size_t block) const { return first_block() + static_cast<uint32_t>(block); }

  const Digraph& digraph() const { return digraph_; }
  const std::vector<Root>& roots() const { return roots_; }
  const std::vector<uint8_t>& accept() const { return accept_; }
  const std::vector<uint32_t>& idom() const { return idom_; }
  // Bytes that would become free if the node went away, itself included.
  const std::vector<uint64_t>& retained() const { return retained_; }

  uint64_t self_size(uint32_t node) const;
  bool leaked(uint32_t node) const { return leaked_[node]; }
  uint64_t leaked_blocks() const { return leaked_blocks_; }
  uint64_t leaked_bytes() const { return leaked_bytes_; }

  std::string node_name(uint32_t node) const;

  struct Step {
    uint32_t node;
    uint32_t label;      // of the edge that leads to `node`
    Strength strength;
  };
  // Shortest chain of accepted references from a root to the node.
  std::vector<Step> path_to(uint32_t node) const;

 private:
  void build();
  void find_leaks();
  void compute_retained();

  const CoreFile& core_;
  DebugInfo& debug_;
  const Heap& heap_;
  Typing& typing_;

  Digraph digraph_;
  std::vector<Root> roots_;
  std::vector<uint8_t> accept_;
  std::vector<uint32_t> idom_;
  std::vector<uint64_t> retained_;
  std::vector<bool> leaked_;
  uint64_t leaked_blocks_ = 0;
  uint64_t leaked_bytes_ = 0;
  mutable std::vector<uint32_t> bfs_parent_;
  mutable std::vector<uint64_t> bfs_edge_;
};

}  // namespace heapwhy
