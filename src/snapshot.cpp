#include "snapshot.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <unordered_map>

namespace heapwhy {
namespace {

// Positions in the type tables of the header below.
enum NodeType { kArray = 1, kObject = 3, kNative = 8, kSynthetic = 9 };
enum EdgeType { kElement = 1, kProperty = 2, kInternal = 3, kWeak = 6 };

constexpr const char* kMeta =
    R"("meta":{"node_fields":["type","name","id","self_size","edge_count","detachedness"],)"
    R"("node_types":[["hidden","array","string","object","code","closure","regexp","number","native",)"
    R"("synthetic","concatenated string","sliced string","symbol","bigint","object shape"],)"
    R"("string","number","number","number","number"],)"
    R"("edge_fields":["type","name_or_index","to_node"],)"
    R"("edge_types":[["context","element","property","internal","hidden","shortcut","weak"],)"
    R"("string_or_number","node"],)"
    R"("trace_function_info_fields":[],"trace_node_fields":[],"sample_fields":[],"location_fields":[]})";
constexpr uint64_t kNodeFields = 6;

class Strings {
 public:
  uint32_t id(const std::string& s) {
    auto [it, inserted] = ids_.try_emplace(s, static_cast<uint32_t>(order_.size()));
    if (inserted) order_.push_back(&it->first);
    return it->second;
  }
  void write(std::FILE* f) const {
    for (size_t i = 0; i < order_.size(); ++i) {
      std::fputs(i ? ",\n\"" : "\"", f);
      for (char c : *order_[i]) {
        unsigned char u = static_cast<unsigned char>(c);
        if (c == '"' || c == '\\') std::fprintf(f, "\\%c", c);
        else if (u < 0x20) std::fprintf(f, "\\u%04x", u);
        else std::fputc(c, f);
      }
      std::fputc('"', f);
    }
  }

 private:
  std::unordered_map<std::string, uint32_t> ids_;
  std::vector<const std::string*> order_;
};

}  // namespace

void write_heapsnapshot(const Graph& graph, const Typing& typing, const std::string& path) {
  std::unique_ptr<std::FILE, int (*)(std::FILE*)> file(std::fopen(path.c_str(), "w"), std::fclose);
  if (!file) throw std::runtime_error("cannot write " + path + ": " + std::strerror(errno));
  std::FILE* f = file.get();
  const Digraph& g = graph.digraph();
  Strings strings;

  std::fprintf(f, "{\"snapshot\":{%s,\"node_count\":%u,\"edge_count\":%zu,\"trace_function_count\":0},\n",
               kMeta, g.nodes(), g.edges.size());

  std::fputs("\"nodes\":[", f);
  for (uint32_t v = 0; v < g.nodes(); ++v) {
    int type = kNative;
    if (v == 0) type = kSynthetic;
    else if (graph.is_root(v)) {
      Root::Kind kind = graph.roots()[v - 1].kind;
      type = kind == Root::Kind::Global || kind == Root::Kind::Local ? kObject : kSynthetic;
    }
    std::fprintf(f, "%s%d,%u,%u,%llu,%llu,0", v ? ",\n" : "", type, strings.id(graph.node_name(v)),
                 2 * v + 1, static_cast<unsigned long long>(graph.self_size(v)),
                 static_cast<unsigned long long>(g.first[v + 1] - g.first[v]));
  }

  std::fputs("],\n\"edges\":[", f);
  bool comma = false;
  for (uint32_t v = 0; v < g.nodes(); ++v) {
    uint64_t index = 0;
    for (uint64_t e = g.first[v]; e < g.first[v + 1]; ++e, ++index) {
      const Edge& edge = g.edges[e];
      const std::string& label = typing.labels()[edge.label];
      bool accepted = static_cast<uint8_t>(edge.strength) >= graph.accept()[edge.to];
      int type = v == 0 ? kElement : label.empty() ? kInternal : kProperty;
      uint64_t name = v == 0 ? index + 1 : 0;
      if (v != 0) {
        name = strings.id(!label.empty()                      ? label.substr(label[0] == '.')
                          : edge.strength == Strength::Guess ? "(possible reference)"
                                                             : "(contents)");
      }
      if (!accepted) type = kWeak;
      std::fprintf(f, "%s%d,%llu,%llu", comma ? ",\n" : "", type, static_cast<unsigned long long>(name),
                   static_cast<unsigned long long>(edge.to * kNodeFields));
      comma = true;
    }
  }

  std::fputs("],\n\"trace_function_infos\":[],\"trace_tree\":[],\"samples\":[],\"locations\":[],\n\"strings\":[", f);
  strings.write(f);
  std::fputs("]}\n", f);
  if (std::fflush(f) != 0 || std::ferror(f)) throw std::runtime_error("error while writing " + path);
}

}  // namespace heapwhy
