#include "names.h"

#include <cxxabi.h>

#include <array>
#include <cctype>
#include <cstdlib>

namespace heapwhy {
namespace {

bool is_ident(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '$'; }

void replace_all(std::string& s, std::string_view from, std::string_view to) {
  for (size_t at = s.find(from); at != std::string::npos; at = s.find(from, at + to.size()))
    s.replace(at, from.size(), to);
}

std::string_view trim(std::string_view s) {
  while (!s.empty() && s.front() == ' ') s.remove_prefix(1);
  while (!s.empty() && s.back() == ' ') s.remove_suffix(1);
  return s;
}

}  // namespace

std::string demangle(const std::string& mangled) {
  int status = 0;
  char* out = abi::__cxa_demangle(mangled.c_str(), nullptr, nullptr, &status);
  std::string result = status == 0 && out ? out : mangled;
  std::free(out);
  return result;
}

std::string normalize_type_name(std::string_view name) {
  std::string out;
  out.reserve(name.size());
  for (size_t i = 0; i < name.size(); ++i) {
    char c = name[i];
    if (c == ' ') {
      // Keep only spaces that separate two words, as in "unsigned int".
      size_t j = i;
      while (j < name.size() && name[j] == ' ') ++j;
      if (!out.empty() && j < name.size() && is_ident(out.back()) && is_ident(name[j]))
        out.push_back(' ');
      i = j - 1;
      continue;
    }
    bool starts_number = std::isdigit(static_cast<unsigned char>(c)) &&
                         (out.empty() || !is_ident(out.back()));
    if (starts_number) {
      while (i < name.size() && std::isdigit(static_cast<unsigned char>(name[i]))) out.push_back(name[i++]);
      while (i < name.size() && (name[i] == 'u' || name[i] == 'U' || name[i] == 'l' || name[i] == 'L')) ++i;
      --i;
      continue;
    }
    out.push_back(c);
  }
  return out;
}

std::string_view template_base(std::string_view name) {
  // "operator<" and friends are functions, never types, so the first '<' that
  // follows an identifier opens the argument list of the outermost template.
  if (name.empty() || name.back() != '>') return name;
  int depth = 0;
  for (size_t i = name.size(); i-- > 0;) {
    if (name[i] == '>') ++depth;
    else if (name[i] == '<' && --depth == 0) {
      return trim(name.substr(0, i));
    }
  }
  return name;
}

std::string allocated_type_name(std::string_view class_name) {
  for (int depth = 0; depth < 4; ++depth) {
    std::string_view base = template_base(class_name);
    size_t open = class_name.find('<', base.size());
    if (base.size() == class_name.size() || open == std::string_view::npos) break;
    auto args = split_template_args(class_name.substr(open + 1, class_name.size() - open - 2));
    if (args.empty()) break;
    if (size_t colons = base.rfind("::"); colons != std::string_view::npos) base.remove_prefix(colons + 2);
    if (base == "allocator" || base == "__new_allocator" || base == "new_allocator") return normalize_type_name(args[0]);
    // Of an allocator that the program wrote itself, only its own members know.
    if (base != "allocator_traits") break;
    class_name = args[0];
  }
  return "";
}

std::vector<std::string_view> split_template_args(std::string_view args) {
  std::vector<std::string_view> out;
  int depth = 0;
  size_t start = 0;
  for (size_t i = 0; i < args.size(); ++i) {
    char c = args[i];
    if (c == '<' || c == '(' || c == '[' || c == '{') ++depth;
    else if (c == '>' || c == ')' || c == ']' || c == '}') --depth;
    else if (c == ',' && depth == 0) {
      out.push_back(trim(args.substr(start, i - start)));
      start = i + 1;
    }
  }
  std::string_view last = trim(args.substr(std::min(start, args.size())));
  if (!last.empty()) out.push_back(last);
  return out;
}

std::string pretty_type_name(std::string_view name) {
  std::string_view base = template_base(name);
  std::string out;
  if (base.size() == name.size()) {
    out = std::string(name);
  } else {
    std::string_view inner = name.substr(name.find('<', base.size()) + 1);
    inner.remove_suffix(1);
    std::vector<std::string> kept;
    for (std::string_view arg : split_template_args(inner)) {
      std::string_view arg_base = template_base(arg);
      bool noise = arg_base == "std::allocator" || arg_base == "std::__1::allocator" ||
                   arg_base == "std::char_traits" || arg_base == "std::__1::char_traits" ||
                   arg_base == "std::less" || arg_base == "std::__1::less" ||
                   arg_base == "std::hash" || arg_base == "std::__1::hash" ||
                   arg_base == "std::equal_to" || arg_base == "std::__1::equal_to" ||
                   arg_base == "std::default_delete" || arg_base == "std::__1::default_delete" ||
                   arg_base == "std::_Select1st" || arg_base == "std::_Identity" ||
                   arg.starts_with("(__gnu_cxx::_Lock_policy)") ||
                   arg.starts_with("__gnu_cxx::_S_");
      if (!noise || kept.empty()) kept.push_back(pretty_type_name(arg));
    }
    out = std::string(base) + "<";
    for (size_t i = 0; i < kept.size(); ++i) out += (i ? ", " : "") + kept[i];
    out += ">";
  }
  replace_all(out, "std::__cxx11::", "std::");
  replace_all(out, "std::__1::", "std::");
  replace_all(out, "std::__detail::", "std::");
  replace_all(out, "std::basic_string<char>", "std::string");
  replace_all(out, "(anonymous namespace)", "{anon}");
  return out;
}

std::string_view vtable_class_encoding(std::string_view symbol) {
  if (!symbol.starts_with("_ZTV")) return {};
  symbol.remove_prefix(4);
  if (symbol.starts_with("N") && symbol.ends_with("E")) {
    symbol.remove_prefix(1);
    symbol.remove_suffix(1);
  }
  return symbol;
}

std::string_view member_encoding(std::string_view symbol) {
  if (!symbol.starts_with("_ZN")) return {};
  symbol.remove_prefix(3);
  while (!symbol.empty() && (symbol.front() == 'r' || symbol.front() == 'V' || symbol.front() == 'K' ||
                             symbol.front() == 'R' || symbol.front() == 'O'))
    symbol.remove_prefix(1);
  return symbol;
}

bool is_allocation_function(std::string_view name) {
  static constexpr std::array<std::string_view, 9> kC = {
      "malloc",        "calloc",         "realloc", "reallocarray", "aligned_alloc",
      "memalign",      "posix_memalign", "valloc",  "pvalloc"};
  for (std::string_view s : kC)
    if (name == s) return true;
  return name.starts_with("_Znwm") || name.starts_with("_Znam") ||
         name.starts_with("operator new");
}

}  // namespace heapwhy
