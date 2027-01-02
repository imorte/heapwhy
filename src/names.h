// Name handling: demangling, and comparing type names that were spelled by
// different tools.
#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace heapwhy {

// Returns the input unchanged if it is not a mangled name.
std::string demangle(const std::string& mangled);

// Compilers and demanglers disagree about whitespace ("> >" or ">>") and about
// the suffix of integer template arguments ("3", "3ul", "3UL"). Names that are
// equal after normalisation denote the same type.
std::string normalize_type_name(std::string_view name);

// "std::vector<Foo, std::allocator<Foo> >" -> "std::vector"
std::string_view template_base(std::string_view name);

// Shortens a type name for people: default template arguments and inline
// namespaces of the standard library are dropped.
std::string pretty_type_name(std::string_view name);

// The part of a mangled name that identifies a class, both as it appears after
// _ZTV ("N2ns3FooE") and inside the name of a member function. Empty if the
// symbol is not a vtable.
std::string_view vtable_class_encoding(std::string_view symbol);

// The nested-name part of a mangled member function, which starts with the
// encoding of its class. Empty if the function is not a class member.
std::string_view member_encoding(std::string_view symbol);

// Is this the linkage name of malloc, operator new or one of their relatives?
bool is_allocation_function(std::string_view name);

// What a standard allocator allocates, from the name of its class:
// "allocator_traits<std::allocator<Foo> >" -> "Foo". Empty if the name does
// not tell, as for an allocator of the program's own.
std::string allocated_type_name(std::string_view class_name);

// Splits "A, B<C, D>, E" at the top level.
std::vector<std::string_view> split_template_args(std::string_view args);

}  // namespace heapwhy
