#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <vector>

#include "../../runtime/tag.h"
#include "graph.h"
#include "names.h"
#include "summary.h"

using namespace heapwhy;

static int g_failures = 0;

#define CHECK(cond)                                                   \
  do {                                                                \
    if (!(cond)) {                                                    \
      std::printf("%s:%d: failed: %s\n", __FILE__, __LINE__, #cond);  \
      ++g_failures;                                                   \
    }                                                                 \
  } while (0)

static void check_equal(const std::string& got, const std::string& want, int line) {
  if (got == want) return;
  std::printf("%s:%d:\n   got: %s\n  want: %s\n", __FILE__, line, got.c_str(), want.c_str());
  ++g_failures;
}
#define CHECK_EQ(got, want) check_equal(std::string(got), want, __LINE__)

static void test_tag() {
  uint64_t addr = 0x7f1234567890, caller = 0x55d0c0ffee12;
  uint64_t tag = hw_tag_make(addr, caller, 13);
  CHECK(hw_tag_valid(addr, tag));
  CHECK(hw_tag_caller(tag) == caller);
  CHECK(hw_tag_slack(tag) == 13);
  CHECK(!hw_tag_valid(addr, 0));
  CHECK(hw_tag_slack(hw_tag_make(addr, caller, 100000)) == HW_SLACK_UNKNOWN);
  // A tag that was copied to another address must not validate, up to the 1/256
  // chance that an 8-bit check allows.
  int accepted = 0;
  for (int i = 1; i <= 25600; ++i) accepted += hw_tag_valid(addr + 16 * static_cast<uint64_t>(i), tag);
  CHECK(accepted > 50 && accepted < 160);
}

static void test_names() {
  CHECK_EQ(normalize_type_name("std::vector<Foo, std::allocator<Foo> >"), "std::vector<Foo,std::allocator<Foo>>");
  CHECK_EQ(normalize_type_name("Buf<unsigned int, 16ul>"), "Buf<unsigned int,16>");
  CHECK_EQ(normalize_type_name("Buf<unsigned int, 16UL >"), "Buf<unsigned int,16>");
  CHECK_EQ(normalize_type_name("Vec3 "), "Vec3");
  CHECK_EQ(template_base("std::map<int, std::vector<Foo> >"), "std::map");
  CHECK_EQ(template_base("ns::Outer<int>::Inner"), "ns::Outer<int>::Inner");
  CHECK_EQ(template_base("ns::Outer<int>::Inner<char>"), "ns::Outer<int>::Inner");

  CHECK_EQ(pretty_type_name("std::vector<Order, std::allocator<Order> >"), "std::vector<Order>");
  CHECK_EQ(pretty_type_name("std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >"),
           "std::string");
  CHECK_EQ(pretty_type_name("std::_Rb_tree_node<std::pair<int const, Order> >"),
           "std::_Rb_tree_node<std::pair<int const, Order>>");
  CHECK_EQ(pretty_type_name("std::_Sp_counted_ptr_inplace<Foo, std::allocator<void>, (__gnu_cxx::_Lock_policy)2>"),
           "std::_Sp_counted_ptr_inplace<Foo>");
  CHECK_EQ(pretty_type_name("std::allocator<Foo>"), "std::allocator<Foo>");

  CHECK(split_template_args("int, Foo<a, b>, char").size() == 3);
  CHECK(split_template_args("").empty());

  CHECK_EQ(vtable_class_encoding("_ZTV3Foo"), "3Foo");
  CHECK_EQ(vtable_class_encoding("_ZTVN2ns3FooIiEE"), "2ns3FooIiE");
  CHECK(vtable_class_encoding("_ZTI3Foo").empty());
  CHECK(member_encoding("_ZN2ns3FooIiED4Ev").starts_with("2ns3FooIiE"));
  CHECK(member_encoding("_ZNK3Foo3getEv").starts_with("3Foo"));
  CHECK(member_encoding("main").empty());

  CHECK_EQ(allocated_type_name("__new_allocator<Job*>"), "Job*");
  CHECK_EQ(allocated_type_name("allocator<std::pair<const int, Order> >"), "std::pair<const int,Order>");
  CHECK_EQ(allocated_type_name("allocator_traits<std::allocator<unsigned long> >"), "unsigned long");
  CHECK_EQ(allocated_type_name("std::allocator_traits<std::allocator<std::vector<int, std::allocator<int> > > >"),
           "std::vector<int,std::allocator<int>>");
  CHECK_EQ(allocated_type_name("allocator"), "");
  CHECK_EQ(allocated_type_name("Pool<>"), "");
  CHECK_EQ(allocated_type_name("std::vector<int, std::allocator<int> >"), "");
  CHECK_EQ(allocated_type_name("allocator_traits<TaggedAllocator<const Token *, 9ul> >"), "");

  CHECK(is_allocation_function("_Znwm"));
  CHECK(is_allocation_function("_ZnamSt11align_val_t"));
  CHECK(is_allocation_function("malloc"));
  CHECK(!is_allocation_function("xmalloc"));
}

struct RawEdge {
  uint32_t from, to;
  Strength strength;
};

static Digraph make_graph(uint32_t n, std::vector<RawEdge> edges) {
  std::stable_sort(edges.begin(), edges.end(), [](const RawEdge& a, const RawEdge& b) { return a.from < b.from; });
  Digraph g;
  g.first.assign(n + 1, 0);
  for (const RawEdge& e : edges) {
    g.first[e.from + 1]++;
    g.edges.push_back({e.to, 0, e.strength});
  }
  for (uint32_t v = 0; v < n; ++v) g.first[v + 1] += g.first[v];
  return g;
}

static std::vector<bool> reach(const Digraph& g, const std::vector<uint8_t>* accept, uint32_t without) {
  std::vector<bool> seen(g.nodes(), false);
  if (without == 0) return seen;
  std::vector<uint32_t> stack{0};
  seen[0] = true;
  while (!stack.empty()) {
    uint32_t v = stack.back();
    stack.pop_back();
    for (uint64_t e = g.first[v]; e < g.first[v + 1]; ++e) {
      const Edge& edge = g.edges[e];
      if (seen[edge.to] || edge.to == without) continue;
      if (accept && static_cast<uint8_t>(edge.strength) < (*accept)[edge.to]) continue;
      seen[edge.to] = true;
      stack.push_back(edge.to);
    }
  }
  return seen;
}

// Checks dominators against their definition: d dominates v if removing d
// makes v unreachable. The immediate one is dominated by all the others.
static void test_dominators() {
  std::mt19937 rng(12345);
  for (int round = 0; round < 1500; ++round) {
    uint32_t n = 2 + rng() % 14;
    std::vector<RawEdge> edges;
    for (uint32_t i = 0, m = rng() % (3 * n); i < m; ++i)
      edges.push_back({static_cast<uint32_t>(rng() % n), static_cast<uint32_t>(rng() % n), static_cast<Strength>(1 + rng() % 3)});
    Digraph g = make_graph(n, edges);
    std::vector<uint8_t> accept = accepted_strength(g);
    std::vector<uint32_t> idom = immediate_dominators(g, accept);

    std::vector<bool> full = reach(g, nullptr, kNoNode), kept = reach(g, &accept, kNoNode);
    bool same = full == kept;
    CHECK(same);  // ignoring weak references never makes anything unreachable

    std::vector<std::vector<bool>> without;
    for (uint32_t d = 0; d < n; ++d) without.push_back(reach(g, &accept, d));
    auto dominates = [&](uint32_t d, uint32_t v) { return d == v || !without[d][v]; };
    for (uint32_t v = 1; v < n; ++v) {
      if (!full[v]) {
        CHECK(idom[v] == kNoNode && accept[v] == 0);
        continue;
      }
      bool ok = idom[v] != v && idom[v] < n && dominates(idom[v], v);
      for (uint32_t d = 0; ok && d < n; ++d)
        if (d != v && full[d] && dominates(d, v)) ok = dominates(d, idom[v]);
      CHECK(ok);
    }
  }
}

static void test_ownership() {
  using enum Strength;
  // 0 root, 1 cache (global), 2 observer (global), 3 object, 4 its data
  Digraph g = make_graph(5, {{0, 1, Raw}, {0, 2, Raw}, {1, 3, Owning}, {2, 3, Raw}, {3, 4, Owning}, {2, 4, Guess}});
  auto idom = immediate_dominators(g, accepted_strength(g));
  CHECK(idom[3] == 1);  // the observer does not share the credit
  CHECK(idom[4] == 3);  // nor does a stale word that looks like a pointer

  // Two owners do share.
  g = make_graph(4, {{0, 1, Raw}, {0, 2, Raw}, {1, 3, Owning}, {2, 3, Owning}});
  CHECK(immediate_dominators(g, accepted_strength(g))[3] == 0);

  // A cycle of owners that is only entered through a raw pointer stays alive.
  g = make_graph(4, {{0, 1, Raw}, {1, 2, Raw}, {2, 3, Owning}, {3, 2, Owning}});
  idom = immediate_dominators(g, accepted_strength(g));
  CHECK(idom[2] == 1 && idom[3] == 2);

  // An owner that is itself garbage must not hide the real reference.
  g = make_graph(4, {{0, 1, Raw}, {1, 2, Raw}, {3, 2, Owning}});
  CHECK(immediate_dominators(g, accepted_strength(g))[2] == 1);
}

// A list with a million nodes must neither overflow the stack nor take long.
static void test_long_chain() {
  const uint32_t n = 1'000'000;
  std::vector<RawEdge> edges;
  for (uint32_t v = 0; v + 1 < n; ++v) edges.push_back({v, v + 1, Strength::Owning});
  Digraph g = make_graph(n, std::move(edges));
  auto idom = immediate_dominators(g, accepted_strength(g));
  bool ok = true;
  for (uint32_t v = 1; v < n; ++v) ok = ok && idom[v] == v - 1;
  CHECK(ok);
}

static void test_json() {
  CHECK_EQ(json_string("Foo<\"a\\b\">"), R"("Foo<\"a\\b\">")");
  CHECK_EQ(json_string(std::string("a\n\0b\x7f", 5)), R"("a\u000a\u0000b\u007f")");
  // UTF-8 stays as it is: two, three and four bytes.
  CHECK_EQ(json_string("gr\xc3\xbc\xc3\x9f \xe2\x82\xac \xf0\x9f\x98\x80"),
           "\"gr\xc3\xbc\xc3\x9f \xe2\x82\xac \xf0\x9f\x98\x80\"");
  // Everything else would make the document unreadable: a byte of Latin-1, a
  // sequence that ends early, an overlong form, half of a surrogate pair, and
  // a code point that does not exist.
  CHECK_EQ(json_string("caf\xe9"), R"("caf\ufffd")");
  CHECK_EQ(json_string("a\x80z"), R"("a\ufffdz")");
  CHECK_EQ(json_string("\xe2\x82"), R"("\ufffd\ufffd")");
  CHECK_EQ(json_string("\xc0\xaf"), R"("\ufffd\ufffd")");
  CHECK_EQ(json_string("\xed\xa0\x80"), R"("\ufffd\ufffd\ufffd")");
  CHECK_EQ(json_string("\xf4\x90\x80\x80"), R"("\ufffd\ufffd\ufffd\ufffd")");

  Summary s;
  s.tree.name = "(root)";
  s.tree.kind = Summary::Node::Kind::Root;
  s.tree.retained = 48;
  Summary::Node child;
  child.name = "Quote<'\"'>";
  child.field = ".a\tb";
  child.objects = 2;
  child.own = child.retained = 48;
  s.tree.children.push_back(child);
  s.types.push_back({"Quote<'\"'>", 2, 48, 48});

  char* text = nullptr;
  size_t size = 0;
  std::FILE* f = open_memstream(&text, &size);
  write_json(s, f);
  std::fclose(f);
  std::string json(text, size);
  std::free(text);
  CHECK(json.starts_with("{\"format\":1,"));
  CHECK(json.find(R"({"name":"Quote<'\"'>","blocks":2,"own":48,"retained":48})") != std::string::npos);
  CHECK(json.find(R"({"name":"Quote<'\"'>","kind":"type","field":".a\u0009b","objects":2,"own":48,"retained":48})") !=
        std::string::npos);
  // What does not apply to a node is left out.
  CHECK(json.find(R"j({"name":"(root)","kind":"root","objects":0,"own":0,"retained":48,"children":[)j") != std::string::npos);
}

int main() {
  test_tag();
  test_names();
  test_dominators();
  test_ownership();
  test_long_chain();
  test_json();
  if (g_failures) std::printf("%d check(s) failed\n", g_failures);
  else std::printf("all unit tests passed\n");
  return g_failures ? 1 : 0;
}
