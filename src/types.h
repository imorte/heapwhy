// C++ types as the analyzer needs them: sizes, layouts and where the pointers
// are. Built lazily from DWARF by DebugInfo.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace heapwhy {

using TypeId = uint32_t;
inline constexpr TypeId kNoType = 0;

enum class Kind : uint8_t {
  Unknown,
  Void,
  Scalar,
  Pointer,
  Struct,
  Union,
  Array,
  Function,
};

struct Member {
  std::string name;
  uint64_t offset = 0;
  TypeId type = kNoType;
  bool is_base = false;
};

struct Type {
  Kind kind = Kind::Unknown;
  bool is_char = false;    // char, unsigned char, std::byte: may be raw storage
  bool is_float = false;
  std::string name;        // fully qualified
  // A class that the debug info only declares: what is in it is not known, and
  // that is not the same as nothing.
  bool incomplete = false;
  uint64_t size = 0;
  TypeId elem = kNoType;   // pointee or array element
  uint64_t count = 0;      // array length
  std::vector<Member> members;
  std::vector<TypeId> args;  // template type arguments, in order
};

}  // namespace heapwhy
