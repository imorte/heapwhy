#include "graph.h"

#include <algorithm>
#include <map>

#include "names.h"

namespace heapwhy {

// ---- Algorithms ----------------------------------------------------------

std::vector<uint8_t> accepted_strength(const Digraph& g) {
  const uint32_t n = g.nodes();
  std::vector<uint8_t> accept(n, 0);
  if (n == 0) return accept;

  // Nodes reachable through any reference at all.
  std::vector<bool> reachable(n, false);
  std::vector<uint32_t> order{0};
  reachable[0] = true;
  for (size_t at = 0; at < order.size(); ++at) {
    uint32_t v = order[at];
    for (uint64_t e = g.first[v]; e < g.first[v + 1]; ++e) {
      uint32_t w = g.edges[e].to;
      if (!reachable[w]) {
        reachable[w] = true;
        order.push_back(w);
      }
    }
  }
  // References from garbage do not count, not even strong ones.
  for (uint32_t v : order)
    for (uint64_t e = g.first[v]; e < g.first[v + 1]; ++e)
      if (g.edges[e].to != v)
        accept[g.edges[e].to] = std::max(accept[g.edges[e].to], static_cast<uint8_t>(g.edges[e].strength));

  std::vector<bool> attached(n, false);
  std::vector<uint32_t> stack, done;
  auto attach = [&](uint32_t root) {
    attached[root] = true;
    stack.push_back(root);
    while (!stack.empty()) {
      uint32_t v = stack.back();
      stack.pop_back();
      done.push_back(v);
      for (uint64_t e = g.first[v]; e < g.first[v + 1]; ++e) {
        const Edge& edge = g.edges[e];
        if (!attached[edge.to] && static_cast<uint8_t>(edge.strength) >= accept[edge.to]) {
          attached[edge.to] = true;
          stack.push_back(edge.to);
        }
      }
    }
  };
  attach(0);

  // Lower the bar for what is still missing, strongest candidates first. Newly
  // attached nodes are appended to `done`, so each pass covers them as well.
  for (Strength level : {Strength::Raw, Strength::Guess}) {
    for (size_t at = 0; at < done.size(); ++at) {
      uint32_t v = done[at];
      for (uint64_t e = g.first[v]; e < g.first[v + 1]; ++e) {
        const Edge& edge = g.edges[e];
        if (attached[edge.to] || edge.strength < level) continue;
        accept[edge.to] = static_cast<uint8_t>(edge.strength);
        attach(edge.to);
      }
    }
  }
  accept[0] = static_cast<uint8_t>(Strength::Guess);
  return accept;
}

std::vector<uint32_t> immediate_dominators(const Digraph& g, const std::vector<uint8_t>& accept) {
  const uint32_t n = g.nodes();
  std::vector<uint32_t> idom(n, kNoNode);
  if (n == 0) return idom;
  auto usable = [&](const Edge& e) { return accept[e.to] && static_cast<uint8_t>(e.strength) >= accept[e.to]; };

  // Depth-first numbering, iterative because heaps contain very long lists.
  std::vector<uint32_t> number(n, kNoNode), vertex, parent;
  vertex.reserve(n);
  parent.reserve(n);
  std::vector<std::pair<uint32_t, uint64_t>> stack;
  number[0] = 0;
  vertex.push_back(0);
  parent.push_back(0);
  stack.emplace_back(0, g.first[0]);
  while (!stack.empty()) {
    auto& [v, e] = stack.back();
    if (e == g.first[v + 1]) {
      stack.pop_back();
      continue;
    }
    const Edge& edge = g.edges[e++];
    if (!usable(edge) || number[edge.to] != kNoNode) continue;
    uint32_t w = edge.to, from = number[v];
    number[w] = static_cast<uint32_t>(vertex.size());
    vertex.push_back(w);
    parent.push_back(from);
    stack.emplace_back(w, g.first[w]);
  }

  // Predecessors, in terms of the new numbers.
  const uint32_t m = static_cast<uint32_t>(vertex.size());
  std::vector<uint64_t> pred_first(m + 1, 0);
  for (uint32_t v = 0; v < m; ++v)
    for (uint64_t e = g.first[vertex[v]]; e < g.first[vertex[v] + 1]; ++e)
      if (usable(g.edges[e])) pred_first[number[g.edges[e].to] + 1]++;
  for (uint32_t v = 0; v < m; ++v) pred_first[v + 1] += pred_first[v];
  std::vector<uint32_t> preds(pred_first[m]);
  {
    std::vector<uint64_t> next(pred_first.begin(), pred_first.end() - 1);
    for (uint32_t v = 0; v < m; ++v)
      for (uint64_t e = g.first[vertex[v]]; e < g.first[vertex[v] + 1]; ++e)
        if (usable(g.edges[e])) preds[next[number[g.edges[e].to]]++] = v;
  }

  // Lengauer-Tarjan with path compression.
  std::vector<uint32_t> semi(m), best(m), ancestor(m, kNoNode), dom(m, 0);
  std::vector<uint32_t> bucket_head(m, kNoNode), bucket_next(m, kNoNode), path;
  for (uint32_t v = 0; v < m; ++v) semi[v] = best[v] = v;
  auto evaluate = [&](uint32_t v) {
    if (ancestor[v] == kNoNode) return v;
    path.clear();
    for (uint32_t u = v; ancestor[ancestor[u]] != kNoNode; u = ancestor[u]) path.push_back(u);
    while (!path.empty()) {
      uint32_t u = path.back(), a = ancestor[u];
      path.pop_back();
      if (semi[best[a]] < semi[best[u]]) best[u] = best[a];
      ancestor[u] = ancestor[a];
    }
    return best[v];
  };
  for (uint32_t w = m; w-- > 1;) {
    for (uint64_t i = pred_first[w]; i < pred_first[w + 1]; ++i)
      semi[w] = std::min(semi[w], semi[evaluate(preds[i])]);
    bucket_next[w] = bucket_head[semi[w]];
    bucket_head[semi[w]] = w;
    uint32_t p = parent[w];
    ancestor[w] = p;
    for (uint32_t v = bucket_head[p]; v != kNoNode; v = bucket_next[v]) {
      uint32_t u = evaluate(v);
      dom[v] = semi[u] < semi[v] ? u : p;
    }
    bucket_head[p] = kNoNode;
  }
  for (uint32_t w = 1; w < m; ++w)
    if (dom[w] != semi[w]) dom[w] = dom[dom[w]];
  for (uint32_t w = 1; w < m; ++w) idom[vertex[w]] = vertex[dom[w]];
  idom[0] = 0;
  return idom;
}

// ---- Construction --------------------------------------------------------

Graph::Graph(const CoreFile& core, DebugInfo& debug, const Heap& heap, Typing& typing)
    : core_(core), debug_(debug), heap_(heap), typing_(typing) {
  build();
  find_leaks();
  accept_ = accepted_strength(digraph_);
  idom_ = immediate_dominators(digraph_, accept_);
  compute_retained();
}

uint64_t Graph::self_size(uint32_t node) const {
  return is_block(node) ? heap_.blocks[block_of(node)].size : 0;
}

void Graph::build() {
  // Targets are block indices until the number of roots is known.
  std::vector<std::vector<Edge>> root_edges;
  auto add_root = [&](Root::Kind kind, std::string name, std::vector<Edge>&& edges) {
    if (edges.empty()) return;
    // One edge per target is enough, the strongest.
    std::sort(edges.begin(), edges.end(), [](const Edge& a, const Edge& b) {
      return a.to != b.to ? a.to < b.to : a.strength > b.strength;
    });
    edges.erase(std::unique(edges.begin(), edges.end(), [](const Edge& a, const Edge& b) { return a.to == b.to; }),
                edges.end());
    roots_.push_back({kind, std::move(name)});
    root_edges.push_back(std::move(edges));
  };
  auto point = [&](uint64_t word, uint32_t label, Strength strength, std::vector<Edge>* out) {
    if (int64_t b = heap_.find(word); b >= 0) out->push_back({static_cast<uint32_t>(b), label, strength});
  };
  auto scan_words = [&](uint64_t lo, uint64_t hi, std::vector<Edge>* out) {
    lo = (lo + 7) & ~7ull;
    if (hi < lo + 8) return;
    const std::byte* mem = core_.view(lo, hi - lo);
    if (!mem) return;
    for (uint64_t at = 0; at + 8 <= hi - lo; at += 8) {
      uint64_t word;
      std::memcpy(&word, mem + at, 8);
      point(word, 0, Strength::Guess, out);
    }
  };
  // A mapping can hold parts of the heap next to a stack or other memory. Blocks
  // are not roots, so pointers in them must not count as such.
  auto outside_heap = [&](uint64_t lo, uint64_t hi, auto&& scan) {
    auto it = std::upper_bound(heap_.ranges.begin(), heap_.ranges.end(), lo,
                               [](uint64_t a, const HeapRange& r) { return a < r.hi; });
    for (; it != heap_.ranges.end() && it->lo < hi; ++it) {
      if (lo < it->lo) scan(lo, it->lo);
      lo = it->hi;
    }
    if (lo < hi) scan(lo, hi);
  };
  auto scan_object = [&](uint64_t addr, TypeId type, std::vector<Edge>* out) {
    for (const Slot& s : typing_.slots(type))
      if (auto word = core_.read<uint64_t>(addr + s.offset)) point(*word, s.label, s.strength, out);
  };

  // Globals whose type is known.
  std::vector<HeapRange> covered;
  for (const Global& g : debug_.globals()) {
    uint64_t size = debug_.type(g.type).size;
    if (size == 0) continue;
    covered.push_back({g.addr, g.addr + size});
    std::vector<Edge> edges;
    scan_object(g.addr, g.type, &edges);
    add_root(Root::Kind::Global, g.name, std::move(edges));
  }
  auto is_covered = [&](uint64_t addr) {
    auto it = std::upper_bound(covered.begin(), covered.end(), addr,
                               [](uint64_t a, const HeapRange& r) { return a < r.lo; });
    return it != covered.begin() && addr < std::prev(it)->hi;
  };

  // Local variables. One that is itself a pointer is most often borrowed from
  // somebody else, so it only counts when there is nothing better.
  for (const Local& l : debug_.locals()) {
    std::vector<Edge> edges;
    if (l.in_register) point(l.value, 0, Strength::Guess, &edges);
    else scan_object(l.addr, l.type, &edges);
    if (debug_.type(l.type).kind == Kind::Pointer)
      for (Edge& e : edges) e.strength = Strength::Guess;
    add_root(Root::Kind::Local, "local " + l.name + " in " + l.function, std::move(edges));
  }

  // All other writable memory: scanned word by word.
  std::vector<bool> is_stack(core_.segments().size(), false);
  for (const Thread& t : core_.threads()) {
    std::string who = "thread " + std::to_string(t.tid);
    std::vector<Edge> edges;
    for (uint64_t r : t.regs) point(r, 0, Strength::Guess, &edges);
    if (const Segment* s = core_.find(t.sp)) {
      is_stack[static_cast<size_t>(s - core_.segments().data())] = true;
      uint64_t red_zone = 128;  // x86-64 functions may use memory below sp
      uint64_t lo = std::max(s->lo, t.sp - red_zone);
      if (int64_t b = heap_.find(t.sp); b >= 0) {
        // The program allocated this stack itself, as coroutine libraries do.
        const HeapBlock& block = heap_.blocks[static_cast<size_t>(b)];
        scan_words(std::max(lo, block.addr), block.addr + block.size, &edges);
      } else {
        outside_heap(lo, s->data_hi, [&](uint64_t from, uint64_t to) { scan_words(from, to, &edges); });
      }
    }
    add_root(Root::Kind::Stack, "stack of " + who, std::move(edges));
  }
  std::map<std::string, std::vector<Edge>> module_data;
  for (size_t i = 0; i < core_.segments().size(); ++i) {
    const Segment& s = core_.segments()[i];
    if (!s.writable || is_stack[i] || s.data_hi <= s.lo) continue;
    const std::byte* mem = core_.view(s.lo, s.data_hi - s.lo);
    if (!mem) continue;
    std::string module = debug_.module_name(s.lo);
    std::vector<Edge> memory;
    outside_heap(s.lo, s.data_hi, [&](uint64_t lo, uint64_t hi) {
      for (uint64_t at = lo; at + 8 <= hi; at += 8) {
        uint64_t word;
        std::memcpy(&word, mem + (at - s.lo), 8);
        int64_t b = heap_.find(word);
        if (b < 0 || is_covered(at)) continue;
        Edge e{static_cast<uint32_t>(b), 0, Strength::Guess};
        if (module.empty()) memory.push_back(e);
        else module_data[module].push_back(e);
      }
    });
    char where[64];
    std::snprintf(where, sizeof where, "memory at 0x%llx", static_cast<unsigned long long>(s.lo));
    add_root(Root::Kind::Memory, where, std::move(memory));
  }
  for (auto& [module, edges] : module_data)
    add_root(Root::Kind::ModuleData, "data of " + module, std::move(edges));

  // The last root collects what nothing points to; find_leaks fills it.
  roots_.push_back({Root::Kind::Leaked, "(unreachable)"});
  root_edges.emplace_back();

  const uint32_t base = first_block();
  digraph_.first.reserve(base + heap_.blocks.size() + 1);
  digraph_.first.push_back(0);
  for (uint32_t r = 0; r < roots_.size(); ++r) digraph_.edges.push_back({1 + r, 0, Strength::Raw});
  digraph_.first.push_back(digraph_.edges.size());
  for (auto& edges : root_edges) {
    for (Edge e : edges) {
      e.to += base;
      digraph_.edges.push_back(e);
    }
    digraph_.first.push_back(digraph_.edges.size());
  }

  std::vector<Edge> out;
  for (size_t i = 0; i < heap_.blocks.size(); ++i) {
    const HeapBlock& b = heap_.blocks[i];
    const BlockType& bt = typing_.blocks()[i];
    out.clear();
    if (bt.type == kNoType || debug_.type(bt.type).incomplete) {
      scan_words(b.addr, b.addr + b.size, &out);
    } else {
      uint64_t size = debug_.type(bt.type).size;
      const std::vector<Slot>& layout = typing_.slots(bt.type);
      const std::byte* mem = core_.view(b.addr, b.size);
      if (mem && !layout.empty() && size > 0) {
        for (uint64_t k = bt.live_from; k < bt.live_to; ++k) {
          uint64_t at = bt.header + k * size;
          for (const Slot& s : layout) {
            if (at + s.offset + 8 > b.size) break;
            uint64_t word;
            std::memcpy(&word, mem + at + s.offset, 8);
            point(word, s.label, s.strength, &out);
          }
        }
      }
      // Whatever lies behind the typed part could be anything.
      uint64_t typed = size ? bt.header + bt.count * size : 0;
      if (typed < b.size) scan_words(b.addr + typed, b.addr + b.size, &out);
    }
    std::sort(out.begin(), out.end(), [](const Edge& a, const Edge& c) {
      return a.to != c.to ? a.to < c.to : a.strength > c.strength;
    });
    out.erase(std::unique(out.begin(), out.end(), [](const Edge& a, const Edge& c) { return a.to == c.to; }), out.end());
    for (Edge e : out) {
      if (e.to == i) continue;
      e.to += base;
      digraph_.edges.push_back(e);
    }
    digraph_.first.push_back(digraph_.edges.size());
  }
}

// Attaches unreachable blocks to the last root. Only the entry points of each
// leaked structure are attached, so that a leaked list shows up as one item.
void Graph::find_leaks() {
  const uint32_t n = nodes(), base = first_block();
  std::vector<bool> seen(n, false);
  std::vector<uint32_t> stack;
  auto flood = [&](uint32_t from, auto&& visit) {
    if (seen[from]) return;
    seen[from] = true;
    stack.push_back(from);
    while (!stack.empty()) {
      uint32_t v = stack.back();
      stack.pop_back();
      visit(v);
      for (uint64_t e = digraph_.first[v]; e < digraph_.first[v + 1]; ++e) {
        uint32_t w = digraph_.edges[e].to;
        if (!seen[w]) {
          seen[w] = true;
          stack.push_back(w);
        }
      }
    }
  };
  flood(0, [](uint32_t) {});

  leaked_.assign(n, false);
  std::vector<uint8_t> referenced(n, 0);
  for (uint32_t v = base; v < n; ++v) {
    if (seen[v]) continue;
    leaked_[v] = true;
    leaked_blocks_++;
    leaked_bytes_ += self_size(v);
    for (uint64_t e = digraph_.first[v]; e < digraph_.first[v + 1]; ++e) referenced[digraph_.edges[e].to] = 1;
  }
  std::vector<Edge> entries;
  auto enter = [&](uint32_t v) {
    if (seen[v]) return;
    entries.push_back({v, 0, Strength::Raw});
    flood(v, [](uint32_t) {});
  };
  for (uint32_t v = base; v < n; ++v)
    if (leaked_[v] && !referenced[v]) enter(v);
  for (uint32_t v = base; v < n; ++v)  // what remains are cycles
    if (leaked_[v]) enter(v);

  uint32_t root = base - 1;
  digraph_.edges.insert(digraph_.edges.begin() + static_cast<ptrdiff_t>(digraph_.first[root + 1]),
                        entries.begin(), entries.end());
  for (uint32_t v = root + 1; v < digraph_.first.size(); ++v) digraph_.first[v] += entries.size();
}

void Graph::compute_retained() {
  const uint32_t n = nodes();
  retained_.resize(n);
  for (uint32_t v = 0; v < n; ++v) retained_[v] = self_size(v);

  // Children before parents: peel leaves off the dominator tree.
  std::vector<uint32_t> children(n, 0), ready;
  for (uint32_t v = 1; v < n; ++v)
    if (idom_[v] != kNoNode) children[idom_[v]]++;
  for (uint32_t v = 1; v < n; ++v)
    if (idom_[v] != kNoNode && children[v] == 0) ready.push_back(v);
  while (!ready.empty()) {
    uint32_t v = ready.back();
    ready.pop_back();
    uint32_t p = idom_[v];
    retained_[p] += retained_[v];
    if (--children[p] == 0 && p != 0) ready.push_back(p);
  }
}

std::string Graph::node_name(uint32_t node) const {
  if (node == 0) return "(root)";
  if (is_root(node)) return pretty_type_name(roots_[node - 1].name);
  return typing_.block_name(block_of(node));
}

std::vector<Graph::Step> Graph::path_to(uint32_t node) const {
  if (bfs_parent_.empty()) {
    bfs_parent_.assign(nodes(), kNoNode);
    bfs_edge_.assign(nodes(), 0);
    std::vector<uint32_t> queue{0};
    bfs_parent_[0] = 0;
    for (size_t at = 0; at < queue.size(); ++at) {
      uint32_t v = queue[at];
      for (uint64_t e = digraph_.first[v]; e < digraph_.first[v + 1]; ++e) {
        const Edge& edge = digraph_.edges[e];
        if (bfs_parent_[edge.to] != kNoNode || static_cast<uint8_t>(edge.strength) < accept_[edge.to]) continue;
        bfs_parent_[edge.to] = v;
        bfs_edge_[edge.to] = e;
        queue.push_back(edge.to);
      }
    }
  }
  std::vector<Step> path;
  for (uint32_t v = node; v != 0 && bfs_parent_[v] != kNoNode; v = bfs_parent_[v]) {
    const Edge& e = digraph_.edges[bfs_edge_[v]];
    path.push_back({v, e.label, e.strength});
  }
  std::reverse(path.begin(), path.end());
  return path;
}

}  // namespace heapwhy
