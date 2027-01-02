#include "report.h"

#include <algorithm>
#include <cinttypes>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <unordered_map>

#include "names.h"

namespace heapwhy {
namespace {

std::string with_commas(uint64_t n) {
  std::string s = std::to_string(n);
  for (size_t at = s.size(); at > 3;) s.insert(at -= 3, ",");
  return s;
}

double percent(uint64_t part, uint64_t whole) {
  return whole ? 100.0 * static_cast<double>(part) / static_cast<double>(whole) : 0.0;
}

std::string clip(std::string s, size_t width) {
  if (s.size() <= width) return s;
  // Cut in the middle: both ends of a template name are informative.
  size_t tail = width / 3;
  return s.substr(0, width - tail - 3) + "..." + s.substr(s.size() - tail);
}

// Maps every block to a small integer that stands for its display name.
struct NameTable {
  std::vector<std::string> names;
  std::vector<uint32_t> of_node;

  explicit NameTable(const Graph& g) : of_node(g.nodes()) {
    std::unordered_map<std::string, uint32_t> ids;
    for (uint32_t v = 0; v < g.nodes(); ++v) {
      auto [it, inserted] = ids.try_emplace(g.node_name(v), static_cast<uint32_t>(names.size()));
      if (inserted) names.push_back(it->first);
      of_node[v] = it->second;
    }
  }
};

// Children in the dominator tree.
struct DominatorTree {
  std::vector<uint64_t> first;
  std::vector<uint32_t> children;

  explicit DominatorTree(const Graph& g) : first(g.nodes() + 1, 0) {
    const auto& idom = g.idom();
    for (uint32_t v = 1; v < g.nodes(); ++v)
      if (idom[v] != kNoNode) first[idom[v] + 1]++;
    for (uint32_t v = 0; v < g.nodes(); ++v) first[v + 1] += first[v];
    children.resize(first.back());
    std::vector<uint64_t> next(first.begin(), first.end() - 1);
    for (uint32_t v = 1; v < g.nodes(); ++v)
      if (idom[v] != kNoNode) children[next[idom[v]]++] = v;
  }
};

// Objects with one name below a common parent. Members that are dominated by
// other members, like the nodes of a list or a tree, are folded into it.
struct Group {
  uint32_t name = 0;
  uint64_t retained = 0;
  uint64_t self = 0;
  std::vector<uint32_t> members;
};

class TreePrinter {
 public:
  TreePrinter(const Analysis& a, const NameTable& names, const DominatorTree& tree, std::FILE* out)
      : a_(a), names_(names), tree_(tree), out_(out), total_(a.heap.stats.live_bytes) {}

  void print() {
    for (const Group& g : expand({0}, UINT32_MAX)) {
      if (percent(g.retained, total_) < 0.1) break;
      print_group(g, 0, a_.graph.nodes());
    }
  }

 private:
  std::vector<Group> expand(const std::vector<uint32_t>& parents, uint32_t parent_name) {
    std::map<uint32_t, Group> groups;
    for (uint32_t p : parents) {
      for (uint64_t c = tree_.first[p]; c < tree_.first[p + 1]; ++c) {
        uint32_t v = tree_.children[c];
        uint32_t name = names_.of_node[v];
        if (name == parent_name) continue;  // folded into the parent
        Group& g = groups[name];
        g.name = name;
        g.retained += a_.graph.retained()[v];
        std::vector<uint32_t> stack{v};
        while (!stack.empty()) {
          uint32_t u = stack.back();
          stack.pop_back();
          g.members.push_back(u);
          g.self += a_.graph.self_size(u);
          for (uint64_t k = tree_.first[u]; k < tree_.first[u + 1]; ++k)
            if (names_.of_node[tree_.children[k]] == name) stack.push_back(tree_.children[k]);
        }
      }
    }
    std::vector<Group> out;
    for (auto& [_, g] : groups) out.push_back(std::move(g));
    std::sort(out.begin(), out.end(), [](const Group& x, const Group& y) { return x.retained > y.retained; });
    return out;
  }

  // The field through which the parent refers to the group, if it is always
  // the same one.
  std::string field(const Group& g, uint32_t sample_limit = 64) const {
    const Digraph& d = a_.graph.digraph();
    std::string found;
    uint32_t looked = 0;
    for (uint32_t v : g.members) {
      uint32_t p = a_.graph.idom()[v];
      if (names_.of_node[p] == g.name) continue;
      if (++looked > sample_limit) break;
      bool direct = false;
      for (uint64_t e = d.first[p]; e < d.first[p + 1]; ++e) {
        if (d.edges[e].to != v) continue;
        const std::string& label = a_.typing.labels()[d.edges[e].label];
        if (!found.empty() && found != label) return "";
        found = label;
        direct = true;
        break;
      }
      if (!direct) return "";
    }
    return found;
  }

  void print_group(const Group& g, int depth, size_t) {
    std::string line(static_cast<size_t>(depth) * 2, ' ');
    if (g.members.size() > 1) line += with_commas(g.members.size()) + " x ";
    line += names_.names[g.name];
    if (depth > 0) {
      if (std::string f = field(g); !f.empty()) line += "  via " + f;
    } else if (a_.graph.is_block(g.members.front())) {
      line += "  (held from several places)";
    }
    std::fprintf(out_, "  %10s %5.1f%%  %s\n", human_bytes(g.retained).c_str(), percent(g.retained, total_),
                 clip(line, 150).c_str());
    if (depth >= 7) return;
    size_t shown = 0;
    for (const Group& child : expand(g.members, g.name)) {
      if (percent(child.retained, total_) < 1.0 || shown++ == 6) break;
      print_group(child, depth + 1, 0);
    }
  }

  const Analysis& a_;
  const NameTable& names_;
  const DominatorTree& tree_;
  std::FILE* out_;
  uint64_t total_;
};

std::string where(const AllocSite& site) {
  if (site.function.empty() && site.file.empty()) return "";
  std::string out = pretty_type_name(site.function);
  if (!site.file.empty()) {
    out += out.empty() ? "" : "  ";
    out += std::filesystem::path(site.file).filename().string();
    if (site.line) out += ":" + std::to_string(site.line);
  }
  return out;
}

const char* verb(Strength s) {
  switch (s) {
    case Strength::Owning: return "owns";
    case Strength::Raw: return "points to";
    case Strength::Guess: return "may refer to";
  }
  return "?";
}

void print_path(const Analysis& a, uint32_t node, const NameTable& names, std::FILE* out) {
  auto path = a.graph.path_to(node);
  int depth = 0;
  for (size_t i = 0; i < path.size();) {
    // Walking a list or a tree: show the first link only.
    size_t j = i + 1;
    while (j < path.size() && names.of_node[path[j].node] == names.of_node[path[i].node]) ++j;
    std::string line(static_cast<size_t>(depth) * 2 + 4, ' ');
    if (i > 0) {
      const std::string& label = a.typing.labels()[path[i].label];
      line += label.empty() ? "" : label + " ";
      line += std::string(verb(path[i].strength)) + " ";
    }
    line += names.names[names.of_node[path[i].node]];
    if (j - i > 1) line += "  (" + with_commas(j - i) + " links)";
    std::fprintf(out, "%s\n", clip(line, 160).c_str());
    i = j;
    ++depth;
  }
}

}  // namespace

std::string human_bytes(uint64_t bytes) {
  char buf[32];
  double v = static_cast<double>(bytes);
  const char* units[] = {"B", "KB", "MB", "GB", "TB"};
  int u = 0;
  while (v >= 1000 && u < 4) {
    v /= 1024;
    ++u;
  }
  std::snprintf(buf, sizeof buf, u ? "%.1f %s" : "%.0f %s", v, units[u]);
  return buf;
}

void print_report(const Analysis& a, const ReportOptions& options, std::FILE* out) {
  const HeapStats& h = a.heap.stats;
  const TypingStats& t = a.typing.stats();

  std::fprintf(out, "Heap\n");
  std::fprintf(out, "  %10s  live, in %s blocks\n", human_bytes(h.live_bytes).c_str(), with_commas(h.live_blocks).c_str());
  std::fprintf(out, "  %10s  malloc headers, padding and tags\n", human_bytes(h.live_chunk_bytes - h.live_bytes).c_str());
  std::fprintf(out, "  %10s  freed, but kept by the allocator\n", human_bytes(h.free_bytes + h.cached_bytes + h.top_bytes).c_str());
  if (t.spare_bytes)
    std::fprintf(out, "  %10s  of the live bytes are unused vector capacity\n", human_bytes(t.spare_bytes).c_str());
  if (!a.debug.instrumented())
    std::fprintf(out, "  The process ran without libheapwhy_rt.so: allocation sites are unknown and\n"
                      "  types come from vtables and pointers only.\n");
  size_t with_dwarf = 0;
  for (const auto& m : a.debug.modules()) with_dwarf += m.has_dwarf;
  if (!with_dwarf)
    std::fprintf(out, "  No debug info was found. Build with -g, or pass --exe and --sysroot.\n");

  uint64_t untyped_blocks = t.blocks[0], untyped_bytes = t.bytes[0];
  std::fprintf(out, "\nTypes recovered for %.1f%% of blocks, %.1f%% of bytes\n",
               100 - percent(untyped_blocks, h.live_blocks), 100 - percent(untyped_bytes, h.live_bytes));
  for (size_t o = 1; o < t.blocks.size(); ++o)
    if (t.blocks[o])
      std::fprintf(out, "  %6.1f%%  by %s\n", percent(t.blocks[o], h.live_blocks), origin_name(static_cast<Origin>(o)));
  if (t.cross_checked)
    std::fprintf(out, "  Allocation site and vtable agree for %s of %s objects that have both\n",
                 with_commas(t.cross_agreed).c_str(), with_commas(t.cross_checked).c_str());

  if (t.distrusted_sites)
    std::fprintf(out, "  %s allocation sites were ignored, because their code is shared by several types\n",
                 with_commas(t.distrusted_sites).c_str());
  if (t.pool_blocks)
    std::fprintf(out, "  %s blocks with %s are memory pools: the objects inside of them are not told apart\n",
                 with_commas(t.pool_blocks).c_str(), human_bytes(t.pool_bytes).c_str());

  NameTable names(a.graph);
  DominatorTree tree(a.graph);

  struct Row {
    uint64_t blocks = 0, self = 0, retained = 0;
  };
  std::vector<Row> rows(names.names.size());
  // A type retains what its outermost instances retain. Walking down the
  // dominator tree with a counter per type avoids counting nested ones twice.
  std::vector<uint32_t> open(names.names.size(), 0);
  std::vector<std::pair<uint32_t, uint64_t>> stack{{0, tree.first[0]}};
  while (!stack.empty()) {
    auto& [v, next] = stack.back();
    if (next == tree.first[v + 1]) {
      if (a.graph.is_block(v)) open[names.of_node[v]]--;
      stack.pop_back();
      continue;
    }
    uint32_t w = tree.children[next++];
    if (a.graph.is_block(w)) {
      Row& row = rows[names.of_node[w]];
      row.blocks++;
      row.self += a.graph.self_size(w);
      if (open[names.of_node[w]]++ == 0) row.retained += a.graph.retained()[w];
    }
    stack.emplace_back(w, tree.first[w]);
  }
  std::vector<uint32_t> order;
  for (uint32_t i = 0; i < rows.size(); ++i)
    if (rows[i].blocks) order.push_back(i);
  std::sort(order.begin(), order.end(), [&](uint32_t x, uint32_t y) { return rows[x].self > rows[y].self; });

  std::fprintf(out, "\nBiggest types\n  %10s %12s %10s  %s\n", "size", "blocks", "retained", "type");
  for (size_t i = 0; i < order.size() && i < options.rows; ++i) {
    const Row& r = rows[order[i]];
    std::fprintf(out, "  %10s %12s %10s  %s\n", human_bytes(r.self).c_str(), with_commas(r.blocks).c_str(),
                 human_bytes(r.retained).c_str(), clip(names.names[order[i]], 110).c_str());
  }
  if (order.size() > options.rows) std::fprintf(out, "  ... and %zu more\n", order.size() - options.rows);

  std::fprintf(out, "\nWho keeps memory alive\n");
  TreePrinter(a, names, tree, out).print();

  std::fprintf(out, "\nUnreachable (leaked): %s in %s blocks\n", human_bytes(a.graph.leaked_bytes()).c_str(),
               with_commas(a.graph.leaked_blocks()).c_str());
}

// Hides evidence from the analysis and compares its conclusions with what the
// hidden evidence says, block by block.
void print_evaluation(const CoreFile& core, DebugInfo& debug, const Heap& heap, std::FILE* out) {
  Typing truth(core, debug, heap);
  truth.run();
  auto known = [&](size_t i) {
    Origin o = truth.blocks()[i].origin;
    return o == Origin::AllocAttribute || o == Origin::Allocator || o == Origin::Vtable || o == Origin::ReturnType;
  };
  auto compare = [&](const char* title, TypingOptions options, auto&& hidden) {
    Typing guess(core, debug, heap, options);
    guess.run();
    struct Score {
      uint64_t right = 0, wrong = 0;
    };
    std::map<Origin, Score> scores;
    std::map<std::pair<std::string, std::string>, uint64_t> mistakes;
    uint64_t total = 0, untyped = 0, right = 0;
    for (size_t i = 0; i < heap.blocks.size(); ++i) {
      if (!known(i) || !hidden(truth.blocks()[i].origin)) continue;
      ++total;
      const BlockType& g = guess.blocks()[i];
      if (g.type == kNoType) {
        ++untyped;
        continue;
      }
      bool same = g.type == truth.blocks()[i].type;
      right += same;
      (same ? scores[g.origin].right : scores[g.origin].wrong)++;
      if (!same) mistakes[{truth.block_name(i), guess.block_name(i)}]++;
    }
    std::fprintf(out, "%s\n  %s blocks with a known type: %.2f%% recovered correctly, %.2f%% wrong, %.2f%% left untyped\n",
                 title, with_commas(total).c_str(), percent(right, total), percent(total - right - untyped, total),
                 percent(untyped, total));
    for (auto& [origin, s] : scores)
      std::fprintf(out, "    %-36s %10s right %8s wrong\n", origin_name(origin), with_commas(s.right).c_str(),
                   with_commas(s.wrong).c_str());
    std::vector<std::pair<uint64_t, std::pair<std::string, std::string>>> worst;
    for (auto& [pair, n] : mistakes) worst.emplace_back(n, pair);
    std::sort(worst.rbegin(), worst.rend());
    for (size_t i = 0; i < worst.size() && i < 5; ++i)
      std::fprintf(out, "      %s x %s taken for %s\n", with_commas(worst[i].first).c_str(),
                   clip(worst[i].second.first, 60).c_str(), clip(worst[i].second.second, 60).c_str());
  };
  compare("Without the LLVM attribute (what a GCC build gets)", {false, true},
          [](Origin o) { return o == Origin::AllocAttribute; });
  compare("Without the runtime (vtables and pointers only)", {false, false}, [](Origin) { return true; });
}

bool print_explanation(const Analysis& a, const std::string& query, const ReportOptions& options, std::FILE* out) {
  const Graph& g = a.graph;
  NameTable names(g);

  char* end = nullptr;
  uint64_t addr = std::strtoull(query.c_str(), &end, 0);
  if (query.starts_with("0x") && end && *end == '\0') {
    int64_t b = a.heap.find(addr);
    if (b < 0) return false;
    uint32_t node = g.node_of(static_cast<size_t>(b));
    const HeapBlock& block = a.heap.blocks[static_cast<size_t>(b)];
    const BlockType& bt = a.typing.blocks()[static_cast<size_t>(b)];
    std::fprintf(out, "0x%" PRIx64 "  %s\n", block.addr, names.names[names.of_node[node]].c_str());
    std::fprintf(out, "  %s, keeps %s alive\n", human_bytes(block.size).c_str(), human_bytes(g.retained()[node]).c_str());
    if (bt.pool) std::fprintf(out, "  a memory pool: pointers lead to separate objects inside of it\n");
    else std::fprintf(out, "  type known from: %s\n", origin_name(bt.origin));
    if (std::string s = where(a.typing.sites()[bt.site]); !s.empty()) std::fprintf(out, "  allocated in %s\n", s.c_str());
    std::fprintf(out, "  %s\n", g.leaked(node) ? "nothing refers to it:" : "alive because:");
    print_path(a, node, names, out);
    return true;
  }

  // Classify all instances by the kind of path that leads to them. Computed
  // along the breadth-first tree, so long lists stay cheap.
  std::vector<uint32_t> matches;
  for (uint32_t v = g.first_block(); v < g.nodes(); ++v)
    if (names.names[names.of_node[v]].find(query) != std::string::npos) matches.push_back(v);
  if (matches.empty()) return false;

  const Digraph& d = g.digraph();
  struct Shape {
    uint32_t parent, name, label;
    auto operator<=>(const Shape&) const = default;
  };
  std::map<Shape, uint32_t> shapes;
  std::vector<uint32_t> shape_of(g.nodes(), kNoNode), queue{0};
  shape_of[0] = 0;
  for (size_t at = 0; at < queue.size(); ++at) {
    uint32_t v = queue[at];
    for (uint64_t e = d.first[v]; e < d.first[v + 1]; ++e) {
      const Edge& edge = d.edges[e];
      if (shape_of[edge.to] != kNoNode || static_cast<uint8_t>(edge.strength) < g.accept()[edge.to]) continue;
      uint32_t name = names.of_node[edge.to];
      if (v != 0 && names.of_node[v] == name) {
        shape_of[edge.to] = shape_of[v];
      } else {
        auto [it, inserted] = shapes.try_emplace({shape_of[v], name, edge.label}, static_cast<uint32_t>(shapes.size() + 1));
        shape_of[edge.to] = it->second;
      }
      queue.push_back(edge.to);
    }
  }
  struct Bucket {
    uint64_t blocks = 0, self = 0, retained = 0;
    uint32_t example = 0;
  };
  std::map<uint32_t, Bucket> buckets;
  uint64_t total = 0;
  for (uint32_t v : matches) {
    Bucket& b = buckets[shape_of[v]];
    if (!b.blocks++ || g.retained()[v] > g.retained()[b.example]) b.example = v;
    b.self += g.self_size(v);
    b.retained += g.retained()[v];
    total += g.self_size(v);
  }
  std::vector<Bucket> sorted;
  for (auto& [_, b] : buckets) sorted.push_back(b);
  std::sort(sorted.begin(), sorted.end(), [](const Bucket& x, const Bucket& y) { return x.self > y.self; });

  std::fprintf(out, "%s blocks match \"%s\", %s\n", with_commas(matches.size()).c_str(), query.c_str(), human_bytes(total).c_str());
  size_t shown = 0;
  for (const Bucket& b : sorted) {
    if (shown++ == options.rows) {
      std::fprintf(out, "\n... and %zu more kinds of paths\n", sorted.size() - options.rows);
      break;
    }
    const HeapBlock& block = a.heap.blocks[g.block_of(b.example)];
    std::fprintf(out, "\n%s blocks, %s", with_commas(b.blocks).c_str(), human_bytes(b.self).c_str());
    std::fprintf(out, ", for example 0x%" PRIx64 "\n", block.addr);
    if (std::string s = where(a.typing.sites()[a.typing.blocks()[g.block_of(b.example)].site]); !s.empty())
      std::fprintf(out, "  allocated in %s\n", s.c_str());
    print_path(a, b.example, names, out);
  }
  return true;
}

}  // namespace heapwhy
