#include "summary.h"

#include <algorithm>
#include <cinttypes>
#include <map>
#include <unordered_map>
#include <utility>

namespace heapwhy {

NameTable::NameTable(const Graph& g) : of_node(g.nodes()) {
  std::unordered_map<std::string, uint32_t> ids;
  for (uint32_t v = 0; v < g.nodes(); ++v) {
    auto [it, inserted] = ids.try_emplace(g.node_name(v), static_cast<uint32_t>(names.size()));
    if (inserted) names.push_back(it->first);
    of_node[v] = it->second;
  }
}

DominatorTree::DominatorTree(const Graph& g) : first(g.nodes() + 1, 0) {
  const auto& idom = g.idom();
  for (uint32_t v = 1; v < g.nodes(); ++v)
    if (idom[v] != kNoNode) first[idom[v] + 1]++;
  for (uint32_t v = 0; v < g.nodes(); ++v) first[v + 1] += first[v];
  children.resize(first.back());
  std::vector<uint64_t> next(first.begin(), first.end() - 1);
  for (uint32_t v = 1; v < g.nodes(); ++v)
    if (idom[v] != kNoNode) children[next[idom[v]]++] = v;
}

namespace {

using Node = Summary::Node;

// Objects with one name below a common parent. Members that are dominated by
// other members, like the nodes of a list or a tree, are folded into it.
// Without that a list with a million nodes would be a million levels deep.
struct Group {
  uint32_t name = 0;
  uint64_t retained = 0;
  uint64_t self = 0;
  std::vector<uint32_t> members;
};

class TreeBuilder {
 public:
  TreeBuilder(const Analysis& a, const NameTable& names, const DominatorTree& tree, const SummaryOptions& options)
      : a_(a),
        names_(names),
        tree_(tree),
        min_percent_(options.min_percent),
        max_depth_(std::clamp<uint32_t>(options.max_depth, 1, SummaryOptions::kMaxDepth)),
        total_(a.heap.stats.live_bytes) {}

  Node build() {
    Node root;
    root.name = names_.name(0);
    root.kind = Node::Kind::Root;
    root.objects = 1;
    root.retained = a_.graph.retained()[0];
    Group all;
    all.name = UINT32_MAX;  // no node has it, so nothing is folded into the root
    all.members = {0};
    add_children(root, all, 0);
    return root;
  }

 private:
  // `depth` is that of `node`, which stands for `g`.
  void add_children(Node& node, const Group& g, uint32_t depth) {
    Node other;
    other.name = "(other)";
    other.kind = Node::Kind::Other;
    if (depth == max_depth_) {
      other.objects = blocks_below(g);
      other.retained = node.retained - node.own;
    } else {
      for (const Group& child : expand(g.members, g.name)) {
        if (percent(child.retained, total_) < min_percent_) {
          for (uint32_t v : child.members) other.objects += a_.graph.is_block(v);
          other.objects += blocks_below(child);
          other.retained += child.retained;
          continue;
        }
        Node n = describe(child, depth + 1);
        add_children(n, child, depth + 1);
        node.children.push_back(std::move(n));
      }
    }
    if (!other.objects && !other.retained) return;
    other.own = other.retained;
    node.children.push_back(std::move(other));
  }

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

  Node describe(const Group& g, uint32_t depth) const {
    Node n;
    n.name = names_.names[g.name];
    n.kind = kind(g.members.front());
    n.objects = g.members.size();
    n.own = g.self;
    n.retained = g.retained;
    if (depth > 1) n.field = field(g);
    else n.shared = a_.graph.is_block(g.members.front());  // no root dominates it
    return n;
  }

  Node::Kind kind(uint32_t v) const {
    if (a_.graph.is_root(v)) {
      switch (a_.graph.roots()[v - 1].kind) {
        case Root::Kind::Global: return Node::Kind::Global;
        case Root::Kind::Local: return Node::Kind::Local;
        case Root::Kind::ModuleData: return Node::Kind::ModuleData;
        case Root::Kind::Stack: return Node::Kind::Stack;
        case Root::Kind::Memory: return Node::Kind::Memory;
        case Root::Kind::Leaked: return Node::Kind::Unreachable;
      }
    }
    const BlockType& b = a_.typing.blocks()[a_.graph.block_of(v)];
    return b.pool ? Node::Kind::Pool : b.type == kNoType ? Node::Kind::Untyped : Node::Kind::Type;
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

  // The blocks that the members of the group keep alive, without the members.
  uint64_t blocks_below(const Group& g) {
    uint64_t blocks = 0;
    for (uint32_t m : g.members) {
      for (uint64_t c = tree_.first[m]; c < tree_.first[m + 1]; ++c) {
        if (names_.of_node[tree_.children[c]] == g.name) continue;  // a member
        scratch_.assign(1, tree_.children[c]);
        while (!scratch_.empty()) {
          uint32_t v = scratch_.back();
          scratch_.pop_back();
          blocks += a_.graph.is_block(v);
          scratch_.insert(scratch_.end(), tree_.children.begin() + static_cast<ptrdiff_t>(tree_.first[v]),
                          tree_.children.begin() + static_cast<ptrdiff_t>(tree_.first[v + 1]));
        }
      }
    }
    return blocks;
  }

  const Analysis& a_;
  const NameTable& names_;
  const DominatorTree& tree_;
  double min_percent_;
  uint32_t max_depth_;
  uint64_t total_;
  std::vector<uint32_t> scratch_;
};

std::vector<Summary::Type> types_by_size(const Graph& graph, const NameTable& names, const DominatorTree& tree) {
  std::vector<Summary::Type> rows(names.names.size());
  // A type retains what its outermost instances retain. Walking down the
  // dominator tree with a counter per type avoids counting nested ones twice.
  std::vector<uint32_t> open(names.names.size(), 0);
  std::vector<std::pair<uint32_t, uint64_t>> stack{{0, tree.first[0]}};
  while (!stack.empty()) {
    auto& [v, next] = stack.back();
    if (next == tree.first[v + 1]) {
      if (graph.is_block(v)) open[names.of_node[v]]--;
      stack.pop_back();
      continue;
    }
    uint32_t w = tree.children[next++];
    if (graph.is_block(w)) {
      Summary::Type& row = rows[names.of_node[w]];
      row.blocks++;
      row.own += graph.self_size(w);
      if (open[names.of_node[w]]++ == 0) row.retained += graph.retained()[w];
    }
    stack.emplace_back(w, tree.first[w]);
  }
  std::vector<uint32_t> order;
  for (uint32_t i = 0; i < rows.size(); ++i)
    if (rows[i].blocks) order.push_back(i);
  std::sort(order.begin(), order.end(), [&](uint32_t x, uint32_t y) { return rows[x].own > rows[y].own; });

  std::vector<Summary::Type> out;
  out.reserve(order.size());
  for (uint32_t i : order) {
    rows[i].name = names.names[i];
    out.push_back(std::move(rows[i]));
  }
  return out;
}

const char* origin_id(Origin o) {
  switch (o) {
    case Origin::Untyped: return "untyped";
    case Origin::AllocAttribute: return "alloc_attribute";
    case Origin::Allocator: return "allocator";
    case Origin::Vtable: return "vtable";
    case Origin::ReturnType: return "return_type";
    case Origin::CString: return "c_string";
    case Origin::Pointer: return "pointer";
    case Origin::Sibling: return "sibling";
    case Origin::kCount: break;
  }
  return "?";
}

const char* kind_id(Node::Kind k) {
  switch (k) {
    case Node::Kind::Root: return "root";
    case Node::Kind::Global: return "global";
    case Node::Kind::Local: return "local";
    case Node::Kind::ModuleData: return "module_data";
    case Node::Kind::Stack: return "stack";
    case Node::Kind::Memory: return "memory";
    case Node::Kind::Unreachable: return "unreachable";
    case Node::Kind::Type: return "type";
    case Node::Kind::Untyped: return "untyped";
    case Node::Kind::Pool: return "pool";
    case Node::Kind::Other: return "other";
  }
  return "?";
}

// The length of the UTF-8 sequence that starts at s[at], or 0 if there is none.
size_t utf8_length(std::string_view s, size_t at) {
  auto byte = [&](size_t i) { return i < s.size() ? static_cast<unsigned char>(s[i]) : 0u; };
  auto tail = [&](size_t i) { return (byte(i) & 0xC0) == 0x80; };
  unsigned b = byte(at), second = byte(at + 1);
  if (b < 0x80) return 1;
  if (b >= 0xC2 && b <= 0xDF) return tail(at + 1) ? 2 : 0;
  if (b >= 0xE0 && b <= 0xEF) {
    // Not an overlong form, and not half of a surrogate pair.
    if ((b == 0xE0 && second < 0xA0) || (b == 0xED && second > 0x9F)) return 0;
    return tail(at + 1) && tail(at + 2) ? 3 : 0;
  }
  if (b >= 0xF0 && b <= 0xF4) {
    if ((b == 0xF0 && second < 0x90) || (b == 0xF4 && second > 0x8F)) return 0;
    return tail(at + 1) && tail(at + 2) && tail(at + 3) ? 4 : 0;
  }
  return 0;
}

void write_node(const Node& n, int depth, std::FILE* out) {
  std::fprintf(out, "%*s{\"name\":%s,\"kind\":\"%s\"", depth, "", json_string(n.name).c_str(), kind_id(n.kind));
  if (!n.field.empty()) std::fprintf(out, ",\"field\":%s", json_string(n.field).c_str());
  std::fprintf(out, ",\"objects\":%" PRIu64 ",\"own\":%" PRIu64 ",\"retained\":%" PRIu64, n.objects, n.own, n.retained);
  if (n.shared) std::fputs(",\"shared\":true", out);
  if (!n.children.empty()) {
    std::fputs(",\"children\":[\n", out);
    for (size_t i = 0; i < n.children.size(); ++i) {
      write_node(n.children[i], depth + 1, out);
      std::fputs(i + 1 < n.children.size() ? ",\n" : "]", out);
    }
  }
  std::fputc('}', out);
}

}  // namespace

Summary summarize(const Analysis& a, const SummaryOptions& options) {
  const HeapStats& h = a.heap.stats;
  const TypingStats& t = a.typing.stats();
  Summary s;

  s.heap.live_bytes = h.live_bytes;
  s.heap.live_blocks = h.live_blocks;
  s.heap.overhead_bytes = h.live_chunk_bytes - h.live_bytes;
  s.heap.freed_bytes = h.free_bytes + h.cached_bytes + h.top_bytes;
  s.heap.spare_bytes = t.spare_bytes;
  s.heap.tracked = a.debug.instrumented();
  for (const auto& m : a.debug.modules()) s.heap.debug_info |= m.has_dwarf;

  for (size_t o = 0; o < t.blocks.size(); ++o)
    s.coverage.by_origin.push_back({static_cast<Origin>(o), t.blocks[o], t.bytes[o]});
  s.coverage.cross_checked = t.cross_checked;
  s.coverage.cross_agreed = t.cross_agreed;
  s.coverage.distrusted_sites = t.distrusted_sites;
  s.coverage.pool_blocks = t.pool_blocks;
  s.coverage.pool_bytes = t.pool_bytes;

  NameTable names(a.graph);
  DominatorTree tree(a.graph);
  s.types = types_by_size(a.graph, names, tree);
  s.tree = TreeBuilder(a, names, tree, options).build();

  s.leaked_blocks = a.graph.leaked_blocks();
  s.leaked_bytes = a.graph.leaked_bytes();
  return s;
}

std::string json_string(std::string_view text) {
  std::string out = "\"";
  for (size_t at = 0; at < text.size();) {
    size_t length = utf8_length(text, at);
    unsigned char c = static_cast<unsigned char>(text[at]);
    if (length == 0) {
      out += "\\ufffd";
      ++at;
    } else if (c == '"' || c == '\\') {
      out += '\\';
      out += text[at++];
    } else if (c < 0x20 || c == 0x7f) {
      char buf[8];
      std::snprintf(buf, sizeof buf, "\\u%04x", c);
      out += buf;
      ++at;
    } else {
      out.append(text, at, length);
      at += length;
    }
  }
  out += '"';
  return out;
}

void write_json(const Summary& s, std::FILE* out) {
  const Summary::Heap& h = s.heap;
  const Summary::Coverage& c = s.coverage;
  std::fprintf(out,
               "{\"format\":1,\n"
               "\"heap\":{\"live_bytes\":%" PRIu64 ",\"live_blocks\":%" PRIu64 ",\"overhead_bytes\":%" PRIu64
               ",\"freed_bytes\":%" PRIu64 ",\"spare_bytes\":%" PRIu64 ",\"tracked\":%s,\"debug_info\":%s},\n",
               h.live_bytes, h.live_blocks, h.overhead_bytes, h.freed_bytes, h.spare_bytes, h.tracked ? "true" : "false",
               h.debug_info ? "true" : "false");

  std::fputs("\"coverage\":{\"sources\":[\n", out);
  for (size_t i = 0; i < c.by_origin.size(); ++i)
    std::fprintf(out, " {\"source\":\"%s\",\"blocks\":%" PRIu64 ",\"bytes\":%" PRIu64 "}%s\n",
                 origin_id(c.by_origin[i].origin), c.by_origin[i].blocks, c.by_origin[i].bytes,
                 i + 1 < c.by_origin.size() ? "," : "],");
  std::fprintf(out,
               " \"cross_checked\":%" PRIu64 ",\"cross_agreed\":%" PRIu64 ",\"distrusted_sites\":%" PRIu64
               ",\"pool_blocks\":%" PRIu64 ",\"pool_bytes\":%" PRIu64 "},\n",
               c.cross_checked, c.cross_agreed, c.distrusted_sites, c.pool_blocks, c.pool_bytes);

  std::fputs("\"types\":[", out);
  for (size_t i = 0; i < s.types.size(); ++i)
    std::fprintf(out, "%s\n {\"name\":%s,\"blocks\":%" PRIu64 ",\"own\":%" PRIu64 ",\"retained\":%" PRIu64 "}",
                 i ? "," : "", json_string(s.types[i].name).c_str(), s.types[i].blocks, s.types[i].own,
                 s.types[i].retained);
  std::fputs("],\n\"tree\":\n", out);
  write_node(s.tree, 0, out);
  std::fprintf(out, ",\n\"leaked\":{\"blocks\":%" PRIu64 ",\"bytes\":%" PRIu64 "}}\n", s.leaked_blocks, s.leaked_bytes);
}

}  // namespace heapwhy
