#include "typing.h"

#include <algorithm>
#include <string_view>

#include "names.h"

namespace heapwhy {
namespace {

// Arrays inside a type are expanded element by element up to this many slots;
// anything longer is almost certainly raw storage.
constexpr size_t kMaxSlots = 4096;
constexpr int kMaxDepth = 64;

bool in_std(std::string_view name) {
  return name.starts_with("std::") || name.starts_with("__gnu_cxx::");
}

// Implementation details of the standard library: _M_impl, __begin_, ...
bool is_reserved(std::string_view name) {
  return name.starts_with("__") ||
         (name.size() > 1 && name[0] == '_' && name[1] >= 'A' && name[1] <= 'Z');
}

std::string_view unqualified(std::string_view name) {
  std::string_view base = template_base(name);
  size_t at = base.rfind("::");
  return at == std::string_view::npos ? base : base.substr(at + 2);
}

// Pointers inside standard types normally own what they point to. These are
// the exceptions: observers, iterators and links back up a structure.
bool is_observer_type(std::string_view name) {
  static constexpr std::string_view kNames[] = {
      "weak_ptr",       "__weak_ptr",          "__weak_count",      "reference_wrapper",
      "span",           "basic_string_view",   "__normal_iterator", "__wrap_iter",
      "_Rb_tree_iterator", "_Rb_tree_const_iterator", "_List_iterator", "_List_const_iterator",
      "_Deque_iterator", "_Node_iterator",     "_Node_const_iterator", "_Node_iterator_base",
      "__tree_iterator", "__tree_const_iterator", "__list_iterator", "__list_const_iterator",
      "__hash_iterator", "__hash_const_iterator", "enable_shared_from_this",
      "__enable_shared_from_this"};
  std::string_view base = unqualified(name);
  for (std::string_view n : kNames)
    if (base == n) return true;
  return false;
}

bool is_observer_member(std::string_view owner, std::string_view member, bool tree_header) {
  // The header of a std::map looks like a node, but its "parent" is the root of
  // the tree, and the other two are shortcuts to the first and last element.
  if (tree_header && member == "_M_parent") return false;
  if (tree_header && (member == "_M_left" || member == "_M_right")) return true;
  // Links that point back towards the root of a container.
  if (member == "_M_parent" || member == "_M_prev" || member == "__parent_" || member == "__prev_" ||
      member == "_M_finish" || member == "_M_end_of_storage" || member == "__end_" || member == "__cap_")
    return true;
  // shared_ptr: the control block owns the object, this is only a shortcut.
  std::string_view base = unqualified(owner);
  if ((base == "__shared_ptr" || base == "shared_ptr") && (member == "_M_ptr" || member == "__ptr_"))
    return true;
  return false;
}

bool is_node_base(std::string_view name) {
  std::string_view base = unqualified(name);
  return base == "_Rb_tree_node_base" || base == "_List_node_base" || base == "_Hash_node_base" ||
         base == "_Fwd_list_node_base";
}

// Untyped storage that is really a T: node payloads, make_shared, optional.
bool is_storage_for_argument(std::string_view name) {
  std::string_view base = unqualified(name);
  return base == "__aligned_membuf" || base == "__aligned_buffer";
}

}  // namespace

const char* origin_name(Origin o) {
  switch (o) {
    case Origin::Untyped: return "untyped";
    case Origin::AllocAttribute: return "allocation attribute (LLVM)";
    case Origin::Allocator: return "allocator instantiation";
    case Origin::Vtable: return "vtable";
    case Origin::ReturnType: return "return type of a tail call";
    case Origin::CString: return "libc string function";
    case Origin::Pointer: return "typed pointer to it";
    case Origin::Sibling: return "other blocks from the same `new`";
    case Origin::kCount: break;
  }
  return "?";
}

Typing::Typing(const CoreFile& core, DebugInfo& debug, const Heap& heap, TypingOptions options)
    : core_(core), debug_(debug), heap_(heap), options_(options), blocks_(heap.blocks.size()) {
  label("");
}

uint32_t Typing::label(const std::string& text) {
  auto [it, inserted] = label_ids_.try_emplace(text, static_cast<uint32_t>(labels_.size()));
  if (inserted) labels_.push_back(text);
  return it->second;
}

void Typing::run() {
  sites_.emplace_back();  // unknown site
  distrusted_.push_back(false);
  // A wrong type at one site can make others look wrong, hence more than one
  // round, but it settles quickly.
  infer();
  for (int round = 0; round < 4 && find_contradictions(); ++round) infer();

  for (size_t i = 0; i < blocks_.size(); ++i) {
    size_t o = static_cast<size_t>(blocks_[i].origin);
    stats_.blocks[o]++;
    stats_.bytes[o] += heap_.blocks[i].size;
  }
  stats_.distrusted_sites = static_cast<uint64_t>(std::count(distrusted_.begin(), distrusted_.end(), true));
}

// From solid evidence to heuristics. Each step only touches blocks that are
// still untyped, and what it finds may lead to further blocks.
void Typing::infer() {
  std::fill(blocks_.begin(), blocks_.end(), BlockType{});
  stats_ = {};
  seed();
  for (const Global& g : debug_.globals()) visit_region(g.addr, g.type, 1);
  propagate();
  adopt_siblings();
  propagate();
  visit_locals();
  propagate();
  adopt_siblings();
  propagate();
}

// ---- Direct evidence -----------------------------------------------------

void Typing::seed() {
  for (size_t i = 0; i < blocks_.size(); ++i) {
    const HeapBlock& b = heap_.blocks[i];
    const AllocSite* site = nullptr;
    if (b.caller && options_.sites) {
      auto [it, inserted] = site_of_.try_emplace(b.caller, static_cast<uint32_t>(sites_.size()));
      if (inserted) {
        sites_.push_back(debug_.resolve(b.caller, options_.alloc_attribute));
        distrusted_.push_back(sites_.back().folded);
      }
      blocks_[i].site = it->second;
      if (!distrusted_[it->second]) site = &sites_[it->second];
    }

    TypeId dynamic = kNoType;
    if (auto vptr = core_.read<uint64_t>(b.addr); vptr && b.size >= 8) dynamic = debug_.vtable_type(*vptr);

    if (site && site->type != kNoType) {
      Origin origin = Origin::Allocator;
      if (site->how == SiteKind::AllocAttribute) origin = Origin::AllocAttribute;
      if (site->how == SiteKind::ReturnType) origin = Origin::ReturnType;
      if (site->how == SiteKind::CString) origin = Origin::CString;
      if (dynamic != kNoType) {
        stats_.cross_checked++;
        stats_.cross_agreed += dynamic == site->type;
      }
      // A declared return type may be a base class; the object knows better.
      bool refine = origin == Origin::ReturnType && dynamic != kNoType;
      if (!refine && assign(i, site->type, origin, site->array_new)) continue;
    }
    if (dynamic != kNoType) assign(i, dynamic, Origin::Vtable, false);
  }
}

// Comes late, because a local variable may already be dead or not yet alive.
void Typing::visit_locals() {
  for (const Local& l : debug_.locals()) {
    if (!l.in_register) {
      visit_region(l.addr, l.type, 1);
      continue;
    }
    const Type& t = debug_.type(l.type);
    if (t.kind == Kind::Pointer) visit_pointer({0, 0, t.elem, Strength::Guess, Buffer::None}, l.value);
  }
}

// One `new` expression always creates the same type.
void Typing::adopt_siblings() {
  constexpr TypeId kMixed = UINT32_MAX;
  std::vector<TypeId> type_of(sites_.size(), kNoType);
  for (const BlockType& b : blocks_) {
    if (b.type == kNoType || !sites_[b.site].operator_new || distrusted_[b.site]) continue;
    TypeId& t = type_of[b.site];
    t = t == kNoType || t == b.type ? b.type : kMixed;
  }
  for (size_t i = 0; i < blocks_.size(); ++i) {
    uint32_t site = blocks_[i].site;
    if (blocks_[i].type != kNoType || type_of[site] == kNoType || type_of[site] == kMixed) continue;
    const HeapBlock& b = heap_.blocks[i];
    if (sites_[site].array_new || (b.exact && b.size == debug_.type(type_of[site]).size))
      assign(i, type_of[site], Origin::Sibling, sites_[site].array_new);
  }
}

// `new T[n]` stores n in front of the elements if T has a destructor. Returns n
// if the block looks like that, otherwise 0.
uint64_t Typing::array_count(const HeapBlock& b, uint64_t element_size) const {
  if (element_size == 0 || b.size < 8 + element_size) return 0;
  uint64_t room = b.size - 8;
  uint64_t n = core_.read<uint64_t>(b.addr).value_or(0);
  if (n == 0 || n > room / element_size) return 0;
  // malloc rounds sizes up by less than 32 bytes.
  uint64_t rest = room - n * element_size;
  return b.exact ? (rest == 0 ? n : 0) : (rest < 32 ? n : 0);
}

// Records the type if the block is large enough to hold it.
bool Typing::assign(size_t i, TypeId type, Origin origin, bool array_new) {
  const HeapBlock& b = heap_.blocks[i];
  const Type& t = debug_.type(type);
  if (t.kind == Kind::Unknown || t.kind == Kind::Void || t.kind == Kind::Function) return false;
  uint64_t size = t.size;
  // A class known only by the name of its vtable has no size.
  if (size == 0 && t.kind == Kind::Struct && origin == Origin::Vtable) size = b.size;
  if (size == 0 || size > b.size) return false;
  // Nobody allocates arrays of an empty class: that is a tag type or an
  // allocator which was mistaken for the element.
  if (t.kind == Kind::Struct && size == 1 && b.size > 1 && t.members.empty()) return false;

  BlockType& out = blocks_[i];
  out.type = type;
  out.origin = origin;
  out.header = 0;
  uint64_t counted = array_new ? array_count(b, size) : 0;
  if (counted) out.header = 8;
  out.count = counted ? counted : b.size / size;
  // One object followed by extra room, e.g. a flexible array member.
  if (b.exact && !counted && b.size % size != 0 && t.kind == Kind::Struct) out.count = 1;
  // A vtable proves the first element only.
  if (origin == Origin::Vtable) out.count = 1;
  out.live_from = 0;
  out.live_to = out.count;
  bool may_be_partial = out.count > 1 && (origin == Origin::Allocator || origin == Origin::Pointer);
  (may_be_partial ? buffers_ : work_).push_back(static_cast<uint32_t>(i));
  return true;
}

// Could a block that was allocated as `allocated` be referred to by a pointer to
// `pointee`? True if one is the other, starts with it, or says nothing.
bool Typing::compatible(TypeId allocated, TypeId pointee, int depth) {
  if (allocated == pointee || depth > 16) return true;
  // The links at the end of a list point to the list object, not to a node.
  if (depth == 0 && node_type(pointee) == pointee) return node_type(allocated) != allocated;
  const Type& a = debug_.type(allocated);
  const Type& p = debug_.type(pointee);
  if (p.size == 0 || p.is_char || p.kind == Kind::Function || p.kind == Kind::Unknown || is_node_base(p.name)) return true;
  if (a.size == 0 || a.is_char || a.kind == Kind::Union || a.name == p.name) return true;
  if (a.kind == Kind::Array) return compatible(a.elem, pointee, depth + 1);
  if (a.kind == Kind::Struct)
    for (const Member& m : a.members)
      if (m.offset == 0 && compatible(m.type, pointee, depth + 1)) return true;
  return false;
}

// Compilers merge functions that compile to the same code, for example
// allocator<double>::allocate and allocator<Foo*>::allocate. Debug info then
// describes only one of them, and every block allocated there appears to have
// that type. GCC does not even leave a trace in the symbol table, but the
// pointers that lead to those blocks disagree. Returns whether any more sites
// had to be crossed out.
bool Typing::find_contradictions() {
  struct Votes {
    uint64_t agree = 0, disagree = 0;
  };
  std::vector<Votes> votes(sites_.size());
  auto inspect = [&](uint64_t addr, TypeId type, uint64_t count) {
    const std::vector<Slot>& layout = slots(type);
    uint64_t stride = debug_.type(type).size;
    for (uint64_t k = 0; k < count && !layout.empty(); ++k) {
      for (const Slot& s : layout) {
        if (s.pointee == kNoType) continue;
        auto target = core_.read<uint64_t>(addr + k * stride + s.offset);
        int64_t found = target ? heap_.find(*target) : -1;
        if (found < 0) continue;
        size_t i = static_cast<size_t>(found);
        const BlockType& b = blocks_[i];
        bool from_site = b.origin == Origin::AllocAttribute || b.origin == Origin::Allocator || b.origin == Origin::ReturnType;
        if (!from_site || *target != heap_.blocks[i].addr + b.header) continue;
        (compatible(b.type, s.pointee) ? votes[b.site].agree : votes[b.site].disagree)++;
      }
    }
  };
  for (const Global& g : debug_.globals()) inspect(g.addr, g.type, 1);
  for (size_t i = 0; i < blocks_.size(); ++i)
    if (const BlockType& b = blocks_[i]; b.type != kNoType)
      inspect(heap_.blocks[i].addr + b.header + b.live_from * debug_.type(b.type).size, b.type, b.live_to - b.live_from);

  bool any = false;
  for (size_t i = 0; i < votes.size(); ++i) {
    // A few dangling pointers are normal in a program with raw pointers.
    if (votes[i].disagree * 10 < std::max<uint64_t>(votes[i].agree, 1)) continue;
    distrusted_[i] = any = true;
  }
  return any;
}

// ---- Layouts -------------------------------------------------------------

const std::vector<Slot>& Typing::slots(TypeId type) {
  auto it = slots_.find(type);
  if (it != slots_.end()) return it->second;
  std::vector<Slot> out;
  flatten(type, 0, "", {}, &out);
  std::stable_sort(out.begin(), out.end(), [](const Slot& a, const Slot& b) {
    return a.offset != b.offset ? a.offset < b.offset : a.strength > b.strength;
  });
  out.erase(std::unique(out.begin(), out.end(),
                        [](const Slot& a, const Slot& b) { return a.offset == b.offset; }),
            out.end());
  return slots_.emplace(type, std::move(out)).first->second;
}

void Typing::add_guesses(uint64_t base, uint64_t size, const std::string& path,
                         std::vector<Slot>* out) {
  for (uint64_t at = (base + 7) & ~7ull; at + 8 <= base + size && out->size() < kMaxSlots; at += 8)
    out->push_back({static_cast<uint32_t>(at), label(path), kNoType, Strength::Guess, Buffer::None});
}

void Typing::flatten(TypeId id, uint64_t base, const std::string& path, Scope scope,
                     std::vector<Slot>* out) {
  if (++scope.depth > kMaxDepth || out->size() >= kMaxSlots) return;
  const Type& t = debug_.type(id);
  switch (t.kind) {
    case Kind::Pointer: {
      if (base % 8) return;
      Slot s{static_cast<uint32_t>(base), label(path), t.elem, Strength::Raw, Buffer::None};
      if (scope.context == Context::Owner) s.strength = Strength::Owning;
      if (scope.node != kNoType && is_node_base(debug_.type(t.elem).name)) s.pointee = scope.node;
      out->push_back(s);
      return;
    }

    case Kind::Scalar:
      // Integers may be pointers in disguise: tagged words, uintptr_t handles.
      if (t.size == 8 && !t.is_float) add_guesses(base, 8, path, out);
      return;

    case Kind::Array: {
      const Type& elem = debug_.type(t.elem);
      if (elem.size == 0) return;
      if (elem.kind == Kind::Scalar) {
        if (!elem.is_float && (elem.is_char || elem.size == 8)) add_guesses(base, t.size, path, out);
        return;
      }
      for (uint64_t i = 0; i < t.count && out->size() < kMaxSlots; ++i) {
        std::string index = t.count <= 16 ? std::to_string(i) : "*";
        flatten(t.elem, base + i * elem.size, path + "[" + index + "]", scope, out);
      }
      return;
    }

    case Kind::Union: {
      // optional<T> and friends: a single real member next to placeholders.
      const Member* only = nullptr;
      bool ambiguous = false;
      for (const Member& m : t.members) {
        if (debug_.type(m.type).size <= 1) continue;
        ambiguous = ambiguous || only;
        only = &m;
      }
      if (only && !ambiguous) flatten(only->type, base + only->offset, path, scope, out);
      else add_guesses(base, t.size, path, out);
      return;
    }

    case Kind::Struct: {
      bool standard = in_std(t.name);
      if (standard && is_storage_for_argument(t.name) && !t.args.empty()) {
        // The payload is user data again.
        flatten(t.args[0], base, path, {Context::User, kNoType, false, scope.depth}, out);
        return;
      }
      if (!standard) {
        scope = {Context::User, kNoType, false, scope.depth};
      } else {
        if (is_observer_type(t.name)) scope.context = Context::Observer;
        else if (scope.context == Context::User) scope.context = Context::Owner;
        if (TypeId node = node_type(id); node != kNoType) scope.node = node;
        if (unqualified(t.name) == "_Rb_tree_header") scope.tree_header = true;
      }
      for (const Member& m : t.members) {
        std::string sub = path;
        if (!m.is_base && !m.name.empty() && !is_reserved(m.name)) sub += "." + m.name;
        Scope inner = scope;
        if (standard && is_observer_member(t.name, m.name, scope.tree_header)) inner.context = Context::Observer;
        size_t first = out->size();
        flatten(m.type, base + m.offset, sub, inner, out);
        if (standard && out->size() == first + 1) {
          if (m.name == "_M_start" && unqualified(t.name) == "_Vector_impl_data") out->back().buffer = Buffer::Vector;
          if (m.name == "_M_map" && unqualified(t.name) == "_Deque_impl_data") out->back().buffer = Buffer::Deque;
        }
      }
      return;
    }

    case Kind::Unknown:
    case Kind::Void:
    case Kind::Function:
      return;
  }
}

// ---- Inference -----------------------------------------------------------

// Containers link their nodes through a base class that does not mention the
// element type. Given the container, or a node, find the real node type.
TypeId Typing::node_type(TypeId container) {
  const Type& t = debug_.type(container);
  if (t.args.empty()) return kNoType;
  std::string_view base = unqualified(t.name);
  if (base == "_Rb_tree_node" || base == "_List_node" || base == "_Hash_node" || base == "_Fwd_list_node")
    return container;

  auto lookup = [&](std::string_view node, size_t element, std::string_view rest) {
    if (element >= t.args.size()) return kNoType;
    std::string name = std::string(node) + "<" + debug_.type(t.args[element]).name + std::string(rest);
    // DWARF producers write "> >" where the demangler and people write ">>".
    TypeId id = name.ends_with(">") ? debug_.find_type(name + " >") : kNoType;
    return id != kNoType ? id : debug_.find_type(name + ">");
  };
  if (base == "_Rb_tree") return lookup("std::_Rb_tree_node", 1, "");
  if (base == "_List_base") return lookup("std::_List_node", 0, "");
  if (base == "_Fwd_list_base") return lookup("std::_Fwd_list_node", 0, "");
  if (base == "_Hashtable") {
    TypeId id = lookup("std::__detail::_Hash_node", 1, ", true");
    return id != kNoType ? id : lookup("std::__detail::_Hash_node", 1, ", false");
  }
  return kNoType;
}

void Typing::propagate() {
  while (!work_.empty() || !buffers_.empty()) {
    std::vector<uint32_t>& queue = work_.empty() ? buffers_ : work_;
    uint32_t i = queue.back();
    queue.pop_back();
    if (blocks_[i].visited) continue;
    blocks_[i].visited = true;
    const BlockType b = blocks_[i];
    uint64_t size = debug_.type(b.type).size;
    visit_region(heap_.blocks[i].addr + b.header + b.live_from * size, b.type, b.live_to - b.live_from);
  }
}

void Typing::visit_region(uint64_t addr, TypeId type, uint64_t count) {
  const std::vector<Slot> layout = slots(type);
  if (layout.empty()) return;
  uint64_t size = debug_.type(type).size;
  for (uint64_t i = 0; i < count; ++i) {
    uint64_t base = addr + i * size;
    for (const Slot& s : layout) {
      if (s.pointee == kNoType) continue;
      if (auto target = core_.read<uint64_t>(base + s.offset)) visit_pointer(s, *target);
      if (s.buffer != Buffer::None) bound_buffer(s.buffer, base + s.offset, s.pointee);
    }
  }
}

void Typing::visit_pointer(const Slot& slot, uint64_t target) {
  int64_t found = heap_.find(target);
  if (found < 0) return;
  size_t i = static_cast<size_t>(found);
  const HeapBlock& b = heap_.blocks[i];
  if (blocks_[i].type != kNoType) return;
  const Type& t = debug_.type(slot.pointee);
  // The result of `new T[n]` points behind the element count.
  bool counted = target == b.addr + 8 && t.kind == Kind::Struct && array_count(b, t.size) > 0;
  if (b.addr != target && !counted) return;
  // char* and void* carry no information about what is stored.
  if (t.kind == Kind::Void || (t.kind == Kind::Scalar && t.is_char)) return;
  if (t.kind == Kind::Struct && in_std(t.name)) {
    if (is_node_base(t.name)) return;
    // The end of a list is the list itself, which may start a block of its own.
    // Only a block of exactly the right size can be a node.
    if (node_type(slot.pointee) == slot.pointee) {
      // Without a tag only the rounded size is known, and malloc adds another 16
      // bytes when the remainder would be too small to become a chunk.
      uint64_t rounded = std::max<uint64_t>(24, (t.size + 7) / 16 * 16 + 8);
      if (b.exact ? b.size != t.size : b.size != rounded && b.size != rounded + 16) return;
    }
  }
  assign(i, slot.pointee, Origin::Pointer, counted);
}

// Records which elements of the buffer that starts at `first` are in use.
void Typing::set_live(uint64_t first, uint64_t from, uint64_t to, TypeId element) {
  int64_t found = heap_.find(first);
  if (found < 0) return;
  size_t i = static_cast<size_t>(found);
  BlockType& b = blocks_[i];
  uint64_t size = debug_.type(element).size;
  if (heap_.blocks[i].addr != first || b.type != element || b.bounded || size == 0) return;
  if (from < first || to < from || (from - first) % size || (to - from) % size) return;
  if ((to - first) / size > b.count) return;
  b.bounded = true;
  b.live_from = (from - first) / size;
  b.live_to = (to - first) / size;
  if (!b.visited) work_.push_back(static_cast<uint32_t>(i));
}

void Typing::bound_buffer(Buffer kind, uint64_t at, TypeId pointee) {
  auto word = [&](uint64_t index) { return core_.read<uint64_t>(at + 8 * index).value_or(0); };
  if (kind == Buffer::Vector) {
    // begin, end, end of storage
    uint64_t begin = word(0), end = word(1), limit = word(2);
    if (!begin || end < begin || limit < end) return;
    int64_t found = heap_.find(begin);
    if (found >= 0 && !blocks_[static_cast<size_t>(found)].bounded) stats_.spare_bytes += limit - end;
    set_live(begin, begin, end, pointee);
    return;
  }
  // map, map size, then two iterators: { cur, first, last, node }. The map holds
  // pointers to buffers, and those from start.node to finish.node are in use.
  uint64_t map = word(0), start_cur = word(2), start_node = word(5), finish_cur = word(6), finish_node = word(9);
  TypeId element = debug_.type(pointee).elem;
  if (!map || start_node < map || finish_node < start_node || finish_node - start_node > (1ull << 32)) return;
  set_live(map, start_node, finish_node + 8, pointee);
  for (uint64_t node = start_node; node <= finish_node; node += 8) {
    uint64_t first = core_.read<uint64_t>(node).value_or(0);
    uint64_t size = debug_.type(element).size;
    if (!first || !size) return;
    // libstdc++ uses 512-byte buffers, or one element if it is bigger.
    uint64_t end = first + (size < 512 ? 512 / size * size : size);
    visit_pointer({0, 0, element, Strength::Owning, Buffer::None}, first);
    set_live(first, node == start_node ? start_cur : first, node == finish_node ? finish_cur : end, element);
  }
}

std::string Typing::block_name(size_t i) const {
  const BlockType& b = blocks_[i];
  if (b.type != kNoType) {
    std::string name = pretty_type_name(debug_.type(b.type).name);
    const Type& t = debug_.type(b.type);
    if (b.count != 1 || t.kind == Kind::Scalar || t.kind == Kind::Pointer) name += "[]";
    return name;
  }
  const AllocSite& site = sites_[b.site];
  if (site.function.empty()) return site.file.empty() ? "(untyped)" : "(untyped from " + site.file + ")";
  return "(untyped from " + pretty_type_name(site.function) + ")";
}

}  // namespace heapwhy
