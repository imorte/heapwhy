#include "debug_info.h"

#include <dwarf.h>
#include <fcntl.h>
#include <gelf.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <unordered_set>

#include "names.h"

namespace heapwhy {
namespace {

// LLVM extension, accepted for DWARF 6 as DW_AT_alloc_type.
constexpr unsigned kAttrLlvmAllocType = 0x3e0e;

// libdwfl passes no context to find_elf.
const std::string* g_sysroot = nullptr;

int find_elf(Dwfl_Module* mod, void** userdata, const char* name, Dwarf_Addr base,
             char** file_name, Elf** elf) {
  if (g_sysroot && !g_sysroot->empty() && name && name[0] == '/') {
    std::string path = *g_sysroot + name;
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
      *file_name = ::strdup(path.c_str());
      return fd;
    }
  }
  int fd = dwfl_build_id_find_elf(mod, userdata, name, base, file_name, elf);
  if (fd >= 0 || *elf) return fd;
  if (name && name[0] == '/') {
    fd = ::open(name, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) *file_name = ::strdup(name);
    return fd;
  }
  return -1;
}

bool attr_flag(Dwarf_Die* die, unsigned name) {
  Dwarf_Attribute attr;
  bool value = false;
  return dwarf_attr(die, name, &attr) && dwarf_formflag(&attr, &value) == 0 && value;
}

std::optional<uint64_t> attr_unsigned(Dwarf_Die* die, unsigned name) {
  Dwarf_Attribute attr;
  Dwarf_Word value;
  if (!dwarf_attr(die, name, &attr) || dwarf_formudata(&attr, &value) != 0) return std::nullopt;
  return value;
}

std::optional<Dwarf_Die> attr_die(Dwarf_Die* die, unsigned name) {
  Dwarf_Attribute attr;
  Dwarf_Die out;
  if (!dwarf_attr(die, name, &attr) || !dwarf_formref_die(&attr, &out)) return std::nullopt;
  return out;
}

// Also looks at the abstract origin and the declaration.
const char* inherited_string(Dwarf_Die* die, unsigned name) {
  Dwarf_Attribute attr;
  return dwarf_formstring(dwarf_attr_integrate(die, name, &attr));
}

const char* linkage_name(Dwarf_Die* die) {
  const char* name = inherited_string(die, DW_AT_linkage_name);
  return name ? name : inherited_string(die, DW_AT_MIPS_linkage_name);
}

// The file that DW_AT_decl_file or DW_AT_call_file of a DIE names.
// dwarf_decl_file does the same for the first, and libdw before 0.191 stops
// the program when it is asked about a unit in a .dwo file.
const char* source_file(Dwarf_Die* die, unsigned name) {
  Dwarf_Attribute attr;
  Dwarf_Word index;
  Dwarf_Die cu;
  Dwarf_Files* files;
  size_t count;
  if (dwarf_formudata(dwarf_attr_integrate(die, name, &attr), &index) != 0 ||
      !dwarf_diecu(die, &cu, nullptr, nullptr) || dwarf_getsrcfiles(&cu, &files, &count) != 0 || index >= count)
    return nullptr;
  return dwarf_filesrc(files, index, nullptr, nullptr);
}

std::string source_position(Dwarf_Die* die) {
  const char* file = source_file(die, DW_AT_decl_file);
  int line = 0;
  dwarf_decl_line(die, &line);
  if (!file) return "?";
  return std::filesystem::path(file).filename().string() + ":" + std::to_string(line);
}

template <typename F>
void for_each_child(Dwarf_Die* parent, F&& f) {
  Dwarf_Die child;
  if (dwarf_child(parent, &child) != 0) return;
  do {
    f(&child);
  } while (dwarf_siblingof(&child, &child) == 0);
}

// What a declaration stands for if the type is defined in a type unit.
std::optional<Dwarf_Die> definition_in_type_unit(Dwarf_Die* declaration) {
  auto defined = attr_die(declaration, DW_AT_signature);
  return defined && defined->addr != declaration->addr ? defined : std::nullopt;
}

bool is_type_scope(int tag) {
  return tag == DW_TAG_class_type || tag == DW_TAG_structure_type || tag == DW_TAG_union_type;
}

// Methods whose class is worth remembering: their template arguments say what
// is being allocated.
bool is_allocating_method(std::string_view name) {
  name = name.substr(0, name.find('<'));
  return name == "allocate" || name == "allocate_at_least" || name == "_M_allocate" ||
         name == "_M_create" || name == "_S_create";
}

bool is_allocating_template(std::string_view name) {
  return name.starts_with("make_unique") || name.starts_with("make_shared") ||
         name.starts_with("__libcpp_allocate");
}

bool is_library_function(std::string_view linkage) {
  return linkage.starts_with("_ZNSt") || linkage.starts_with("_ZNKSt") ||
         linkage.starts_with("_ZSt") || linkage.starts_with("_ZN9__gnu_cxx") ||
         linkage.starts_with("_ZNK9__gnu_cxx") || is_allocation_function(linkage);
}

bool returns_c_string(std::string_view symbol) {
  while (symbol.starts_with("_")) symbol.remove_prefix(1);
  return symbol == "strdup" || symbol == "strndup" || symbol == "getdelim" ||
         symbol == "getline" || symbol == "vasprintf" || symbol == "asprintf" ||
         symbol == "vasprintf_internal" || symbol == "realpath" || symbol == "getcwd" ||
         symbol == "GI_strdup" || symbol == "GI_strndup";
}

// The variants of a constructor or destructor (C1, C2, D0...) and the clones that
// GCC makes of a function (.isra.0, .part.1) count as the same function.
std::string function_identity(std::string_view symbol) {
  std::string out(symbol.substr(0, symbol.find('.')));
  for (size_t i = 0; i + 2 < out.size(); ++i)
    if ((out[i] == 'C' || out[i] == 'D') && out[i + 1] >= '0' && out[i + 1] <= '5' &&
        (out[i + 2] == 'E' || out[i + 2] == 'I' || out[i + 2] == 'B'))
      out[i + 1] = '_';
  return out;
}

std::string strip_parameters(std::string name) {
  // "ns::f(int) const" -> "ns::f"; the match must be the outermost list.
  size_t end = name.rfind(')');
  if (end == std::string::npos) return name;
  int depth = 0;
  for (size_t i = end + 1; i-- > 0;) {
    if (name[i] == ')') ++depth;
    if (name[i] == '(' && --depth == 0) return i ? name.substr(0, i) : name;
  }
  return name;
}

std::string function_label(Dwarf_Die* die) {
  if (const char* linkage = linkage_name(die)) return strip_parameters(demangle(linkage));
  const char* name = inherited_string(die, DW_AT_name);
  return name ? name : "?";
}

}  // namespace

DebugInfo::DebugInfo(const CoreFile& core, const DebugInfoOptions& options)
    : sysroot_(options.sysroot) {
  add_type({});  // kNoType
  load_modules(core, options);
  name_globals();
  link_vtables();
  std::sort(functions_.begin(), functions_.end(),
            [](const Function& a, const Function& b) { return a.lo < b.lo; });
  find_locals();
  std::sort(globals_.begin(), globals_.end(),
            [](const Global& a, const Global& b) { return a.addr < b.addr; });
  globals_.erase(std::unique(globals_.begin(), globals_.end(),
                             [](const Global& a, const Global& b) { return a.addr == b.addr; }),
                 globals_.end());
}

DebugInfo::~DebugInfo() {
  if (dwfl_) dwfl_end(dwfl_);
  if (core_elf_) elf_end(core_elf_);
  if (core_fd_ >= 0) ::close(core_fd_);
}

// ---- Loading -------------------------------------------------------------

void DebugInfo::load_modules(const CoreFile& core, const DebugInfoOptions& options) {
  callbacks_.find_elf = find_elf;
  callbacks_.find_debuginfo = dwfl_standard_find_debuginfo;
  callbacks_.debuginfo_path = &debuginfo_path_;
  g_sysroot = &sysroot_;

  dwfl_ = dwfl_begin(&callbacks_);
  if (!dwfl_) throw std::runtime_error(std::string("libdwfl: ") + dwfl_errmsg(-1));

  elf_version(EV_CURRENT);
  core_fd_ = ::open(core.path().c_str(), O_RDONLY | O_CLOEXEC);
  core_elf_ = elf_begin(core_fd_, ELF_C_READ_MMAP, nullptr);
  const char* exe = options.executable.empty() ? nullptr : options.executable.c_str();
  int found = core_elf_ ? dwfl_core_file_report(dwfl_, core_elf_, exe) : -1;
  dwfl_report_end(dwfl_, nullptr, nullptr);
  if (found < 0) {
    const char* why = dwfl_errmsg(-1);
    throw std::runtime_error("cannot find the modules of " + core.path() + ": " + (why ? why : "?"));
  }

  dwfl_getmodules(
      dwfl_,
      [](Dwfl_Module* mod, void**, const char*, Dwarf_Addr, void* self) {
        auto* info = static_cast<DebugInfo*>(self);
        Dwarf_Addr lo, hi;
        const char* main_file = nullptr;
        const char* name = dwfl_module_info(mod, nullptr, &lo, &hi, nullptr, nullptr, nullptr, nullptr);
        info->load_symbols(mod);
        Dwarf_Addr bias;
        ModuleSummary summary;
        summary.has_dwarf = dwfl_module_getdwarf(mod, &bias) != nullptr;
        dwfl_module_info(mod, nullptr, nullptr, nullptr, nullptr, nullptr, &main_file, nullptr);
        summary.name = main_file ? main_file : name ? name : "?";
        info->modules_.push_back(summary);
        info->module_ranges_.push_back({lo, hi});
        info->module_handles_.push_back(mod);
        GElf_Addr elf_bias;
        size_t headers = 0;
        if (Elf* elf = dwfl_module_getelf(mod, &elf_bias); elf && elf_getphdrnum(elf, &headers) == 0) {
          for (size_t i = 0; i < headers; ++i) {
            GElf_Phdr header;
            if (gelf_getphdr(elf, static_cast<int>(i), &header) && header.p_type == PT_LOAD && (header.p_flags & PF_X))
              info->code_ranges_.push_back({header.p_vaddr + elf_bias, header.p_vaddr + elf_bias + header.p_memsz});
          }
        }
        if (summary.has_dwarf) info->index_module(mod);
        return static_cast<int>(DWARF_CB_OK);
      },
      this, 0);
}

void DebugInfo::load_symbols(Dwfl_Module* mod) {
  int count = dwfl_module_getsymtab(mod);
  std::unordered_map<uint64_t, std::string> function_names;
  for (int i = 1; i < count; ++i) {
    GElf_Sym sym;
    GElf_Addr addr;
    const char* name = dwfl_module_getsym_info(mod, i, &sym, &addr, nullptr, nullptr, nullptr);
    if (!name || sym.st_shndx == SHN_UNDEF) continue;
    if (std::string_view(name).starts_with("_ZTV")) {
      vtables_.push_back({addr, addr + sym.st_size, name, kNoType});
    } else if (std::string_view(name) == "heapwhy_rt_info") {
      instrumented_ = true;
    } else if (GELF_ST_TYPE(sym.st_info) == STT_FUNC && std::string_view(name).starts_with("_Z")) {
      auto [it, inserted] = function_names.try_emplace(addr, function_identity(name));
      if (!inserted && it->second != function_identity(name)) folded_.insert(addr);
    }
  }
}

namespace {

// Where libdw looks for the file that a stub says its debug info is in: from
// the directory of the program, and then from the one it was compiled in.
std::vector<std::string> split_files(Dwfl_Module* mod, Dwarf_Die* stub) {
  Dwarf_Attribute attr;
  const char* name = dwarf_formstring(dwarf_attr(stub, DW_AT_dwo_name, &attr));
  if (!name) name = dwarf_formstring(dwarf_attr(stub, DW_AT_GNU_dwo_name, &attr));
  const char* directory = dwarf_formstring(dwarf_attr(stub, DW_AT_comp_dir, &attr));
  std::filesystem::path path = name ? name : "?";
  if (path.is_absolute()) return {path.string()};
  const char* program = nullptr;
  const char* separate = nullptr;
  dwfl_module_info(mod, nullptr, nullptr, nullptr, nullptr, nullptr, &program, &separate);
  std::vector<std::string> places;
  if (const char* file = separate ? separate : program)
    places.push_back((std::filesystem::path(file).parent_path() / path).string());
  if (directory) places.push_back((directory / path).string());
  if (places.empty()) places.push_back(path.string());
  return places;
}

// With -fdebug-types-section GCC writes every type unit of a .dwo file into a
// section of its own, all with the same name, as it does for object files,
// where the linker joins them. Nothing joins those of a .dwo file, and libdw
// reads the first section of a name.
bool scattered(Elf* elf) {
  size_t names = 0, info = 0, types = 0;
  if (!elf || elf_getshdrstrndx(elf, &names) != 0) return false;
  for (Elf_Scn* section = nullptr; (section = elf_nextscn(elf, section));) {
    GElf_Shdr header;
    const char* name = gelf_getshdr(section, &header) ? elf_strptr(elf, names, header.sh_name) : nullptr;
    if (!name) continue;
    info += !std::strcmp(name, ".debug_info.dwo");
    types += !std::strcmp(name, ".debug_types.dwo");
  }
  return info > 1 || types > 1;
}

}  // namespace

void DebugInfo::index_module(Dwfl_Module* mod) {
  auto index_unit = [&](Dwarf_Die* unit, Dwarf_Addr bias) {
    // In C, and only there, unrelated types may share a name.
    int lang = dwarf_srclang(unit);
    bool is_c = lang == DW_LANG_C89 || lang == DW_LANG_C || lang == DW_LANG_C99 || lang == DW_LANG_C11;
    index_children(unit, {"", is_c}, bias, false);
  };
  std::unordered_set<const void*> indexed;
  std::vector<Dwarf*> files;
  auto unread = [&] { return absent_.units + foreign_.units + scattered_.units; };
  size_t units = 0, unread_before = unread();
  Dwarf_Die* cu = nullptr;
  Dwarf_Addr bias = 0;
  while ((cu = dwfl_module_nextcu(mod, cu, &bias))) {
    indexed.insert(cu->addr);
    ++units;
    // With -gsplit-dwarf the unit in the program is a stub. What it stands
    // for is in a .dwo file of its own, or with all the others in a .dwp file,
    // and libdw goes and gets it.
    uint8_t unit_type = 0;
    Dwarf_Die split = {};
    if (dwarf_cu_info(cu->cu, nullptr, &unit_type, nullptr, &split, nullptr, nullptr, nullptr) != 0 ||
        unit_type != DW_UT_skeleton) {
      index_unit(cu, bias);
    } else if (!split.cu || !split.addr) {
      note_missing_split_unit(mod, cu);
      index_unit(cu, bias);  // little as it is
    } else {
      index_unit(&split, bias);
      Dwarf* file = dwarf_cu_getdwarf(split.cu);
      if (std::find(files.begin(), files.end(), file) != files.end()) continue;
      files.push_back(file);
      // The unit is there, and its types are not.
      if (scattered(dwarf_getelf(file)) && scattered_.units++ == 0) {
        std::error_code ignored;
        for (const std::string& place : split_files(mod, cu))
          if (scattered_.example.empty() && std::filesystem::exists(place, ignored)) scattered_.example = place;
      }
    }
  }
  if (unread() != unread_before) {
    units_beside_ += units;
    note_package(mod);
  }

  // With -fdebug-types-section a class is defined in a type unit of its own,
  // and the compilation units only declare it. DWARF 4 keeps those units in a
  // section that the loop above does not go through, and with -gsplit-dwarf
  // they are in the other files.
  files.push_back(dwfl_module_getdwarf(mod, &bias));
  for (Dwarf* file : files) {
    Dwarf_CU* unit = nullptr;
    Dwarf_Die die;
    uint8_t unit_type;
    while (file && dwarf_get_units(file, unit, &unit, nullptr, &unit_type, &die, nullptr) == 0)
      if ((unit_type == DW_UT_type || unit_type == DW_UT_split_type) && indexed.insert(die.addr).second)
        index_unit(&die, bias);
  }
}

void DebugInfo::note_missing_split_unit(Dwfl_Module* mod, Dwarf_Die* stub) {
  std::vector<std::string> places = split_files(mod, stub);
  SplitUnits* reason = &absent_;
  std::string example = places.back();
  for (const std::string& place : places) {
    int fd = open(place.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) continue;
    Elf* elf = elf_begin(fd, ELF_C_READ_MMAP, nullptr);
    reason = scattered(elf) ? &scattered_ : &foreign_;
    example = place;
    elf_end(elf);
    close(fd);
    break;
  }
  if (reason->units++ == 0) reason->example = example;
}

// The one file that can stand in for all .dwo files of a program. libdw looks
// for it next to the file with the debug info.
void DebugInfo::note_package(Dwfl_Module* mod) {
  const char* program = nullptr;
  const char* separate = nullptr;
  dwfl_module_info(mod, nullptr, nullptr, nullptr, nullptr, nullptr, &program, &separate);
  std::error_code ignored;
  for (const char* file : {separate, program})
    if (file && package_.empty() && std::filesystem::exists(std::string(file) + ".dwp", ignored))
      package_ = std::string(file) + ".dwp";
}

std::vector<std::string> DebugInfo::warnings() const {
  std::vector<std::string> out;
  auto units = [&](const SplitUnits& u) {
    return std::to_string(u.units) + " of " + std::to_string(units_beside_) + " compilation units";
  };
  const char* nothing = "; nothing is known about the types and the functions in them";
  // libdw reads .dwp files since elfutils 0.191.
  std::string library = dwfl_version(nullptr);
  bool reads_packages = std::atof(library.c_str()) >= 0.191;
  const char* pack = "llvm-dwp -e <program> -o <program>.dwp";
  if (absent_.units) {
    std::string package;
    if (package_.empty() && reads_packages)
      package = std::string(". One file that packs them, made where the program was built (") + pack +
                ") and put next to the program, does as well";
    else if (!package_.empty())
      package = reads_packages ? ". " + package_ + " does not have them either"
                               : ". " + package_ + " is there, but it takes elfutils 0.191 or later to read .dwp "
                                     "files, and this is " + library;
    out.push_back("the debug info of " + units(absent_) + " is in .dwo files that are not there, for example " +
                  absent_.example + nothing + package);
  }
  if (foreign_.units)
    out.push_back("the debug info of " + units(foreign_) + " is not in the .dwo file that the program names, for "
                  "example " + foreign_.example + ", which may be from another build" + nothing);
  if (scattered_.units)
    out.push_back("the .dwo files of " + units(scattered_) + ", for example " + scattered_.example +
                  ", have their types in many sections of the same name, as GCC writes them with "
                  "-fdebug-types-section, and elfutils reads only the first; little or nothing is known about the "
                  "types in them" +
                  (reads_packages ? std::string(". A file that packs them (") + pack + ") is read in full"
                                  : std::string()));
  return out;
}

void DebugInfo::index_children(Dwarf_Die* parent, const Scope& scope, Dwarf_Addr bias,
                               bool in_class) {
  auto qualify = [&](std::string_view name) {
    return scope.name.empty() ? std::string(name) : scope.name + "::" + std::string(name);
  };
  bool recorded_method = false;

  for_each_child(parent, [&](Dwarf_Die* die) {
    switch (int tag = dwarf_tag(die); tag) {
      case DW_TAG_namespace: {
        const char* name = dwarf_diename(die);
        index_children(die, {qualify(name ? name : "(anonymous namespace)"), scope.local || !name},
                       bias, false);
        break;
      }
      case DW_TAG_class_type:
      case DW_TAG_structure_type:
      case DW_TAG_union_type:
      case DW_TAG_enumeration_type: {
        const char* raw = dwarf_diename(die);
        // clang declares a class from a type unit without its name.
        if (auto defined = raw ? std::nullopt : definition_in_type_unit(die)) raw = dwarf_diename(&*defined);
        bool local = scope.local;
        std::string full;
        if (auto declared = attr_die(die, DW_AT_specification)) {
          // Defined outside of the scope that it was declared in, which is the
          // one it belongs to: a nested class that is defined later, and every
          // class that GCC puts into a type unit.
          if (auto it = die_names_.find(declared->addr); it != die_names_.end()) {
            full = it->second.substr(0, it->second.find('\n'));
            local = full.size() != it->second.size();
          }
        }
        if (!full.empty()) {
          // Named already.
        } else if (raw && !std::string_view(raw).starts_with("<lambda")) {
          full = qualify(raw);
        } else {
          bool lambda = raw != nullptr;
          for_each_child(die, [&](Dwarf_Die* c) {
            const char* n = dwarf_tag(c) == DW_TAG_subprogram ? dwarf_diename(c) : nullptr;
            lambda = lambda || (n && std::string_view(n).starts_with("operator()"));
          });
          full = qualify((lambda ? "{lambda@" : "{unnamed@") + source_position(die) + "}");
          local = true;
        }
        if (is_type_scope(tag)) {
          if (!attr_flag(die, DW_AT_declaration)) definitions_.try_emplace(full, *die);
          index_children(die, {full, local}, bias, true);
        }
        // Local types are distinguished by position, see struct_from_die.
        die_names_.emplace(die->addr, local ? full + "\n" + source_position(die) : std::move(full));
        break;
      }
      case DW_TAG_subprogram: {
        if (in_class) {
          const char* name = dwarf_diename(die);
          if (name && is_allocating_method(name)) method_class_.emplace(die->addr, *parent);
          Dwarf_Attribute virt;
          if (!recorded_method && dwarf_attr(die, DW_AT_virtuality, &virt)) {
            if (const char* linkage = linkage_name(die)) {
              polymorphic_.emplace_back(linkage, *parent);
              recorded_method = true;
            }
          }
        }
        index_function(die, bias);
        break;
      }
      case DW_TAG_lexical_block:
        index_children(die, scope, bias, false);
        break;
      case DW_TAG_variable:
        index_variable(die, scope, bias);
        break;
      default:
        break;
    }
  });
}

void DebugInfo::index_function(Dwarf_Die* die, Dwarf_Addr bias) {
  Dwarf_Addr base, lo, hi;
  for (ptrdiff_t at = 0; (at = dwarf_ranges(die, at, &base, &lo, &hi)) > 0;)
    if (hi > lo && lo + bias != 0) functions_.push_back({lo + bias, hi + bias, *die});
  if (!dwarf_haschildren(die)) return;

  // Static variables and local types.
  const char* name = inherited_string(die, DW_AT_name);
  index_children(die, {std::string(name ? name : "?") + "()", true}, bias, false);
}

void DebugInfo::index_variable(Dwarf_Die* die, const Scope& scope, Dwarf_Addr bias) {
  // dwarf_diename would follow the reference to the declaration, and the
  // declaration is the one that knows the enclosing namespace or class.
  Dwarf_Attribute attr;
  const char* own = dwarf_formstring(dwarf_attr(die, DW_AT_name, &attr));
  if (!dwarf_attr(die, DW_AT_location, &attr)) {
    if (own) die_names_.emplace(die->addr, scope.name.empty() ? own : scope.name + "::" + own);
    return;
  }
  Dwarf_Op* ops;
  size_t count;
  if (dwarf_getlocation(&attr, &ops, &count) != 0 || count == 0) return;
  uint64_t addr;
  if (ops[0].atom == DW_OP_addr) {
    addr = ops[0].number;
  } else if (ops[0].atom == DW_OP_addrx || ops[0].atom == DW_OP_GNU_addr_index) {
    Dwarf_Attribute indexed;
    Dwarf_Addr value;
    if (dwarf_getlocation_attr(&attr, &ops[0], &indexed) != 0 || dwarf_formaddr(&indexed, &value) != 0)
      return;
    addr = value;
  } else {
    return;
  }
  if (count == 2 && ops[1].atom == DW_OP_plus_uconst) addr += ops[1].number;
  else if (count != 1) return;

  // The rest has to wait until everything is indexed, see name_globals.
  Global g;
  g.addr = addr + bias;
  if (own) g.name = scope.name.empty() ? own : scope.name + "::" + own;
  globals_.push_back(std::move(g));
  global_dies_.push_back(*die);
}

// Gives the variables their names and types. Both may be with a declaration
// that the variable refers to, and the declaration with another one. With
// link-time optimisation they are in different units, and the one with the
// addresses may come first.
void DebugInfo::name_globals() {
  std::vector<Global> named;
  for (size_t i = 0; i < globals_.size(); ++i) {
    Global& g = globals_[i];
    Dwarf_Die at = global_dies_[i];
    for (int hops = 0; g.name.empty() && hops < 8; ++hops) {
      auto next = attr_die(&at, DW_AT_specification);
      if (!next) next = attr_die(&at, DW_AT_abstract_origin);
      if (!next) break;
      at = *next;
      if (auto it = die_names_.find(at.addr); it != die_names_.end()) g.name = it->second;
    }
    if (const char* plain = g.name.empty() ? dwarf_diename(&global_dies_[i]) : nullptr) g.name = plain;
    Dwarf_Attribute attr;
    Dwarf_Die type;
    if (g.name.empty() || !dwarf_formref_die(dwarf_attr_integrate(&global_dies_[i], DW_AT_type, &attr), &type))
      continue;
    g.type = from_die(type);
    named.push_back(std::move(g));
  }
  globals_ = std::move(named);
  global_dies_.clear();
}

// A vtable symbol encodes its class the same way as the symbols of the member
// functions do, which avoids comparing human-readable names. Those are the
// fallback for classes without a usable linkage name.
void DebugInfo::link_vtables() {
  std::unordered_map<std::string_view, std::vector<size_t>> wanted;
  for (size_t i = 0; i < vtables_.size(); ++i)
    wanted[vtable_class_encoding(vtables_[i].symbol)].push_back(i);

  for (auto& [linkage, die] : polymorphic_) {
    std::string_view member = member_encoding(linkage);
    for (size_t len = member.size(); len > 0; --len) {
      auto it = wanted.find(member.substr(0, len));
      if (it == wanted.end()) continue;
      for (size_t i : it->second)
        if (vtables_[i].type == kNoType) vtables_[i].type = from_die(die);
      break;
    }
  }
  polymorphic_.clear();

  std::unordered_map<std::string, std::vector<size_t>> by_name;
  for (size_t i = 0; i < vtables_.size(); ++i) {
    if (vtables_[i].type != kNoType) continue;
    std::string name = demangle(vtables_[i].symbol);
    constexpr std::string_view kPrefix = "vtable for ";
    if (name.starts_with(kPrefix)) by_name[normalize_type_name(name.substr(kPrefix.size()))].push_back(i);
  }
  if (!by_name.empty()) {
    for (auto& [name, die] : definitions_) {
      auto it = by_name.find(normalize_type_name(name));
      if (it == by_name.end()) continue;
      for (size_t i : it->second) vtables_[i].type = from_die(die);
    }
    // A class without debug info still has a name worth showing.
    for (auto& [name, indices] : by_name) {
      for (size_t i : indices) {
        if (vtables_[i].type != kNoType) continue;
        Type t;
        t.kind = Kind::Struct;
        t.incomplete = true;
        t.name = demangle(vtables_[i].symbol).substr(11);
        auto [it, inserted] = named_types_.try_emplace(t.name, kNoType);
        if (inserted) it->second = add_type(t);
        vtables_[i].type = it->second;
      }
    }
  }
  std::sort(vtables_.begin(), vtables_.end(),
            [](const VtableRange& a, const VtableRange& b) { return a.lo < b.lo; });
}

// ---- Local variables -----------------------------------------------------

namespace {

// Evaluates the small subset of DWARF expressions that describe variables in
// memory or in a register. Anything else, such as a variable that is split over
// registers or computed on the fly, is not worth the trouble.
class Expression {
 public:
  Expression(Dwfl_Frame* frame, Dwfl_Module* module, Dwarf_Addr pc, Dwarf_Addr bias)
      : frame_(frame), module_(module), pc_(pc), bias_(bias) {}

  struct Result {
    bool is_value = false;
    uint64_t value = 0;
  };

  std::optional<Result> run(const Dwarf_Op* ops, size_t count, Dwarf_Die* function) {
    std::vector<uint64_t> stack;
    for (size_t i = 0; i < count; ++i) {
      const Dwarf_Op& op = ops[i];
      if (op.atom >= DW_OP_reg0 && op.atom <= DW_OP_reg31) {
        auto v = reg(op.atom - DW_OP_reg0);
        if (!v || count != 1) return std::nullopt;
        return Result{true, *v};
      }
      if (op.atom >= DW_OP_breg0 && op.atom <= DW_OP_breg31) {
        auto v = reg(op.atom - DW_OP_breg0);
        if (!v) return std::nullopt;
        stack.push_back(*v + op.number);
        continue;
      }
      switch (op.atom) {
        case DW_OP_bregx: {
          auto v = reg(static_cast<int>(op.number));
          if (!v) return std::nullopt;
          stack.push_back(*v + op.number2);
          break;
        }
        case DW_OP_fbreg: {
          auto v = function ? frame_base(function) : std::nullopt;
          if (!v) return std::nullopt;
          stack.push_back(*v + op.number);
          break;
        }
        case DW_OP_call_frame_cfa: {
          auto v = cfa();
          if (!v) return std::nullopt;
          stack.push_back(*v);
          break;
        }
        case DW_OP_plus_uconst:
          if (stack.empty()) return std::nullopt;
          stack.back() += op.number;
          break;
        case DW_OP_stack_value:
          if (stack.empty() || i + 1 != count) return std::nullopt;
          return Result{true, stack.back()};
        default:
          return std::nullopt;
      }
    }
    if (stack.size() != 1) return std::nullopt;
    return Result{false, stack.back()};
  }

 private:
  std::optional<uint64_t> reg(int number) {
    Dwarf_Word value;
    if (dwfl_frame_reg(frame_, static_cast<unsigned>(number), &value) != 0) return std::nullopt;
    return value;
  }

  std::optional<uint64_t> frame_base(Dwarf_Die* function) {
    Dwarf_Attribute attr;
    Dwarf_Op* ops;
    size_t count;
    if (!dwarf_attr_integrate(function, DW_AT_frame_base, &attr) ||
        dwarf_getlocation_addr(&attr, pc_ - bias_, &ops, &count, 1) != 1)
      return std::nullopt;
    auto r = run(ops, count, nullptr);
    return r ? std::optional(r->value) : std::nullopt;
  }

  std::optional<uint64_t> cfa() {
    Dwarf_Addr cfi_bias = 0;
    for (Dwarf_CFI* cfi : {dwfl_module_eh_cfi(module_, &cfi_bias), dwfl_module_dwarf_cfi(module_, &cfi_bias)}) {
      Dwarf_Frame* f = nullptr;
      if (!cfi || dwarf_cfi_addrframe(cfi, pc_ - cfi_bias, &f) != 0) continue;
      Dwarf_Op* ops;
      size_t count;
      std::optional<Result> r;
      if (dwarf_frame_cfa(f, &ops, &count) == 0) r = run(ops, count, nullptr);
      std::free(f);
      if (r) return r->value;
    }
    return std::nullopt;
  }

  Dwfl_Frame* frame_;
  Dwfl_Module* module_;
  Dwarf_Addr pc_, bias_;
};

}  // namespace

void DebugInfo::find_locals() {
  if (dwfl_core_file_attach(dwfl_, core_elf_) < 0) return;  // fine: stacks are still scanned
  dwfl_getthreads(
      dwfl_,
      [](Dwfl_Thread* thread, void* self) {
        struct Context {
          DebugInfo* info;
          uint32_t tid;
          int depth;
        } context{static_cast<DebugInfo*>(self), static_cast<uint32_t>(dwfl_thread_tid(thread)), 0};
        dwfl_thread_getframes(
            thread,
            [](Dwfl_Frame* frame, void* arg) {
              auto* c = static_cast<Context*>(arg);
              c->info->index_frame(frame, c->tid);
              return static_cast<int>(++c->depth < 1000 ? DWARF_CB_OK : DWARF_CB_ABORT);
            },
            &context);
        return static_cast<int>(DWARF_CB_OK);
      },
      this);
}

void DebugInfo::index_frame(Dwfl_Frame* frame, uint32_t tid) {
  Dwarf_Addr pc;
  bool activation;
  if (!dwfl_frame_pc(frame, &pc, &activation)) return;
  if (!activation) --pc;
  const Function* fn = function_at(pc);
  Dwfl_Module* mod = module_at(pc);
  Dwarf_Addr bias;
  if (!fn || !mod || !dwfl_module_getdwarf(mod, &bias)) return;
  Expression expression(frame, mod, pc, bias);

  // The innermost line; outer inlined frames are at their call lines.
  int line = 0;
  if (Dwfl_Line* l = dwfl_module_getsrc(mod, pc)) dwfl_lineinfo(l, nullptr, &line, nullptr, nullptr, nullptr);

  Dwarf_Die function = fn->die;
  auto visit = [&](auto&& self, Dwarf_Die* scope, const std::string& where) -> void {
    // Where execution stands within this scope: the call of the inlined function
    // it is in, or else the current line.
    int here = line;
    for_each_child(scope, [&](Dwarf_Die* c) {
      if (dwarf_tag(c) == DW_TAG_inlined_subroutine && dwarf_haspc(c, pc - bias) == 1)
        here = static_cast<int>(attr_unsigned(c, DW_AT_call_line).value_or(0));
    });
    for_each_child(scope, [&](Dwarf_Die* c) {
      int tag = dwarf_tag(c);
      if ((tag == DW_TAG_lexical_block || tag == DW_TAG_inlined_subroutine) && dwarf_haspc(c, pc - bias) == 1) {
        self(self, c, tag == DW_TAG_inlined_subroutine ? function_label(c) : where);
        return;
      }
      if (tag != DW_TAG_variable && tag != DW_TAG_formal_parameter) return;
      const char* name = inherited_string(c, DW_AT_name);
      Dwarf_Attribute attr;
      Dwarf_Op* ops;
      size_t count;
      if (!name || !dwarf_attr(c, DW_AT_location, &attr) ||
          dwarf_getlocation_addr(&attr, pc - bias, &ops, &count, 1) != 1)
        return;
      // A variable is in scope before it is constructed. Until then its memory
      // holds whatever was there before, which must not be trusted.
      Dwarf_Word declared = 0;
      if (dwarf_attr_integrate(c, DW_AT_decl_line, &attr)) dwarf_formudata(&attr, &declared);
      if (tag == DW_TAG_variable && here > 0 && static_cast<int>(declared) >= here) return;

      auto where_is_it = expression.run(ops, count, &function);
      Dwarf_Die type;
      if (!where_is_it || !dwarf_formref_die(dwarf_attr_integrate(c, DW_AT_type, &attr), &type)) return;
      Local local;
      local.name = name;
      local.function = where;
      local.tid = tid;
      local.type = from_die(type);
      local.in_register = where_is_it->is_value;
      (where_is_it->is_value ? local.value : local.addr) = where_is_it->value;
      locals_.push_back(std::move(local));
    });
  };
  visit(visit, &function, function_label(&function));
}

// ---- Types ---------------------------------------------------------------

TypeId DebugInfo::add_type(Type type) {
  types_.push_back(std::move(type));
  return static_cast<TypeId>(types_.size() - 1);
}

TypeId DebugInfo::pointer_to(TypeId pointee) {
  auto [it, inserted] = pointers_.try_emplace(pointee, kNoType);
  if (inserted) {
    Type t;
    t.kind = Kind::Pointer;
    t.size = 8;
    t.elem = pointee;
    t.name = types_[pointee].name + "*";
    it->second = add_type(std::move(t));
  }
  return it->second;
}

TypeId DebugInfo::attr_type(Dwarf_Die* die, unsigned name) {
  auto target = attr_die(die, name);
  return target ? from_die(*target) : kNoType;
}

TypeId DebugInfo::from_die(Dwarf_Die die) {
  // Typedefs and qualifiers are transparent.
  for (;;) {
    int tag = dwarf_tag(&die);
    if (tag != DW_TAG_typedef && tag != DW_TAG_const_type && tag != DW_TAG_volatile_type &&
        tag != DW_TAG_restrict_type && tag != DW_TAG_atomic_type && tag != DW_TAG_template_alias)
      break;
    auto next = attr_die(&die, DW_AT_type);
    if (!next) {
      auto [it, inserted] = scalars_.try_emplace("void", kNoType);
      if (inserted) {
        Type t;
        t.kind = Kind::Void;
        t.name = "void";
        it->second = add_type(std::move(t));
      }
      return it->second;
    }
    die = *next;
  }
  if (auto it = die_types_.find(die.addr); it != die_types_.end()) return it->second;
  if (auto defined = definition_in_type_unit(&die)) {
    TypeId id = from_die(*defined);
    die_types_.emplace(die.addr, id);
    return id;
  }

  TypeId id = kNoType;
  int tag = dwarf_tag(&die);
  switch (tag) {
    case DW_TAG_class_type:
    case DW_TAG_structure_type:
      return struct_from_die(&die, Kind::Struct);
    case DW_TAG_union_type:
      return struct_from_die(&die, Kind::Union);
    case DW_TAG_pointer_type:
    case DW_TAG_reference_type:
    case DW_TAG_rvalue_reference_type: {
      // A missing type means void*.
      id = pointer_to(attr_type(&die, DW_AT_type));
      break;
    }
    case DW_TAG_array_type: {
      Type t;
      t.kind = Kind::Array;
      t.elem = attr_type(&die, DW_AT_type);
      t.count = 1;
      bool any = false;
      for_each_child(&die, [&](Dwarf_Die* c) {
        if (dwarf_tag(c) != DW_TAG_subrange_type) return;
        any = true;
        if (auto n = attr_unsigned(c, DW_AT_count)) t.count *= *n;
        else if (auto upper = attr_unsigned(c, DW_AT_upper_bound); upper && *upper != UINT64_MAX)
          t.count *= *upper + 1;
        else t.count = 0;  // flexible array member
      });
      if (!any) t.count = 0;
      const Type& elem = types_[t.elem];
      t.size = elem.size * t.count;
      t.name = elem.name + "[" + (t.count ? std::to_string(t.count) : "") + "]";
      id = add_type(std::move(t));
      break;
    }
    case DW_TAG_subroutine_type: {
      Type t;
      t.kind = Kind::Function;
      t.name = "function";
      id = add_type(std::move(t));
      break;
    }
    default: {
      Type t;
      t.kind = Kind::Scalar;
      const char* name = dwarf_diename(&die);
      if (auto it = die_names_.find(die.addr); it != die_names_.end())
        t.name = it->second.substr(0, it->second.find('\n'));
      else
        t.name = name ? name : "?";
      t.size = attr_unsigned(&die, DW_AT_byte_size).value_or(tag == DW_TAG_ptr_to_member_type ? 16 : 8);
      uint64_t enc = attr_unsigned(&die, DW_AT_encoding).value_or(0);
      t.is_char = t.size == 1 && (enc == DW_ATE_signed_char || enc == DW_ATE_unsigned_char ||
                                  enc == DW_ATE_UTF || t.name == "std::byte");
      t.is_float = enc == DW_ATE_float;
      std::string key = t.name + "/" + std::to_string(t.size);
      auto [it, inserted] = scalars_.try_emplace(key, kNoType);
      if (inserted) it->second = add_type(std::move(t));
      id = it->second;
      break;
    }
  }
  die_types_.emplace(die.addr, id);
  return id;
}

// Creates the type without looking at its members, because following those
// eagerly would pull in most of the program and recurse very deeply.
TypeId DebugInfo::struct_from_die(Dwarf_Die* die, Kind kind) {
  auto name_it = die_names_.find(die->addr);
  std::string key;
  if (name_it != die_names_.end()) key = name_it->second;
  else if (const char* plain = dwarf_diename(die)) key = plain;
  else key = "{unnamed}\n" + source_position(die);

  std::string name = key.substr(0, key.find('\n'));
  Dwarf_Die def = *die;
  bool defined = !attr_flag(die, DW_AT_declaration);
  if (!defined) {
    if (auto it = definitions_.find(name); it != definitions_.end()) {
      if (it->second.addr != die->addr) {
        TypeId id = struct_from_die(&it->second, kind);
        die_types_.emplace(die->addr, id);
        return id;
      }
    }
  }

  uint64_t size = attr_unsigned(&def, DW_AT_byte_size).value_or(0);
  auto [it, inserted] = named_types_.try_emplace(key, kNoType);
  if (!inserted && defined && types_[it->second].size != size && types_[it->second].size != 0) {
    // Two different types with one name: keep them apart.
    key += "\n" + std::to_string(size);
    std::tie(it, inserted) = named_types_.try_emplace(key, kNoType);
  }
  if (inserted) {
    Type t;
    t.kind = kind;
    t.name = name;
    t.size = size;
    t.incomplete = !defined;
    it->second = add_type(std::move(t));
    if (defined) layouts_.emplace(it->second, Definition{def, false});
  }
  TypeId id = it->second;
  die_types_.emplace(die->addr, id);
  return id;
}

void DebugInfo::complete(TypeId id) {
  auto it = layouts_.find(id);
  if (it == layouts_.end() || it->second.completed) return;
  it->second.completed = true;
  Dwarf_Die die = it->second.die;

  std::vector<Member> members;
  for_each_child(&die, [&](Dwarf_Die* c) {
    int tag = dwarf_tag(c);
    if (tag != DW_TAG_member && tag != DW_TAG_inheritance) return;
    // Static members, bit fields and virtual bases have no fixed slot.
    Dwarf_Attribute attr;
    if (attr_flag(c, DW_AT_external) || attr_flag(c, DW_AT_declaration)) return;
    if (dwarf_attr(c, DW_AT_bit_size, &attr)) return;
    if (tag == DW_TAG_inheritance && attr_unsigned(c, DW_AT_virtuality).value_or(0) != 0) return;
    Member m;
    m.is_base = tag == DW_TAG_inheritance;
    if (dwarf_attr(c, DW_AT_data_member_location, &attr)) {
      Dwarf_Word offset;
      if (dwarf_formudata(&attr, &offset) != 0) return;
      m.offset = offset;
    }
    m.type = attr_type(c, DW_AT_type);
    if (const char* name = dwarf_diename(c)) m.name = name;
    members.push_back(std::move(m));
  });
  std::vector<TypeId> args = template_args(&die);
  types_[id].members = std::move(members);
  types_[id].args = std::move(args);
}

std::vector<TypeId> DebugInfo::template_args(Dwarf_Die* die) {
  std::vector<TypeId> out;
  for_each_child(die, [&](Dwarf_Die* c) {
    int tag = dwarf_tag(c);
    if (tag == DW_TAG_template_type_parameter) {
      out.push_back(attr_type(c, DW_AT_type));
    } else if (tag == DW_TAG_GNU_template_parameter_pack) {
      for (TypeId t : template_args(c)) out.push_back(t);
    }
  });
  return out;
}

const Type& DebugInfo::type(TypeId id) {
  Kind kind = types_[id].kind;
  if (kind == Kind::Struct || kind == Kind::Union) complete(id);
  return types_[id];
}

TypeId DebugInfo::find_type(std::string_view name) {
  auto it = definitions_.find(std::string(name));
  return it == definitions_.end() ? kNoType : from_die(it->second);
}

// ---- Vtables and symbols -------------------------------------------------

const VtableRange* DebugInfo::vtable_at(uint64_t vptr) const {
  auto it = std::upper_bound(vtables_.begin(), vtables_.end(), vptr,
                             [](uint64_t a, const VtableRange& v) { return a < v.lo; });
  if (it == vtables_.begin()) return nullptr;
  --it;
  // The address point follows offset-to-top and the RTTI pointer. A class with
  // no virtual functions of its own can have it one past the end.
  return vptr >= it->lo + 16 && vptr <= it->hi && vptr % 8 == 0 ? &*it : nullptr;
}

TypeId DebugInfo::vtable_type(uint64_t vptr) {
  const VtableRange* v = vtable_at(vptr);
  return v ? v->type : kNoType;
}

// libdwfl has a function for this, but it goes by the segments of the core
// dump. qemu writes neighbouring mappings as one segment, and if that joins
// the start of a module to something else, the function finds no module for
// any address in it.
Dwfl_Module* DebugInfo::module_at(uint64_t addr) const {
  for (size_t i = 0; i < module_ranges_.size(); ++i)
    if (addr >= module_ranges_[i].lo && addr < module_ranges_[i].hi) return module_handles_[i];
  return nullptr;
}

std::string DebugInfo::module_name(uint64_t addr) const {
  Dwfl_Module* mod = module_at(addr);
  if (!mod) return "";
  const char* file = nullptr;
  const char* name = dwfl_module_info(mod, nullptr, nullptr, nullptr, nullptr, nullptr, &file, nullptr);
  return std::filesystem::path(file ? file : name ? name : "?").filename().string();
}

std::string DebugInfo::symbol_name(uint64_t addr) const {
  Dwfl_Module* mod = module_at(addr);
  const char* name = mod ? dwfl_module_addrname(mod, addr) : nullptr;
  return name ? name : "";
}

// ---- Allocation sites ----------------------------------------------------

const DebugInfo::Function* DebugInfo::function_at(uint64_t pc) const {
  auto it = std::upper_bound(functions_.begin(), functions_.end(), pc,
                             [](uint64_t a, const Function& f) { return a < f.lo; });
  if (it == functions_.begin()) return nullptr;
  --it;
  return pc < it->hi ? &*it : nullptr;
}

// The class of a member function that allocates, such as allocator<T>.
std::optional<Dwarf_Die> DebugInfo::allocating_class(Dwarf_Die* frame) {
  // Inlined call -> abstract function -> declaration inside of the class.
  Dwarf_Die at = *frame;
  for (int hops = 0; hops < 8; ++hops) {
    if (auto it = method_class_.find(at.addr); it != method_class_.end())
      return definition_in_type_unit(&it->second).value_or(it->second);
    auto next = attr_die(&at, DW_AT_abstract_origin);
    if (!next) next = attr_die(&at, DW_AT_specification);
    if (!next) break;
    at = *next;
  }
  return std::nullopt;
}

// If `frame` is a function whose template arguments name the allocated type,
// returns that type.
TypeId DebugInfo::type_from_frame(Dwarf_Die* frame) {
  const char* name = inherited_string(frame, DW_AT_name);
  if (!name) return kNoType;
  std::string_view base = std::string_view(name).substr(0, std::string_view(name).find('<'));

  // Follow the chain inlined call -> abstract function -> declaration.
  Dwarf_Die decl = *frame;
  for (int hops = 0; hops < 4; ++hops) {
    auto next = attr_die(&decl, DW_AT_abstract_origin);
    if (!next) next = attr_die(&decl, DW_AT_specification);
    if (!next) break;
    if (is_allocating_template(base)) {
      auto args = template_args(&decl);
      if (!args.empty()) break;
    }
    decl = *next;
  }

  std::vector<TypeId> args;
  if (is_allocating_template(base)) {
    args = template_args(&decl);
  } else if (is_allocating_method(base)) {
    if (auto cls = allocating_class(frame)) args = template_args(&*cls);
  }
  if (args.empty()) return kNoType;
  TypeId id = args[0];
  // allocator_traits<std::allocator<T>>::allocate
  while (true) {
    const Type& t = type(id);
    std::string_view outer = template_base(t.name);
    if (t.args.empty() || (outer != "std::allocator" && outer != "std::__1::allocator" &&
                           outer != "std::__new_allocator" && outer != "__gnu_cxx::new_allocator"))
      break;
    id = t.args[0];
  }
  if (types_[id].kind == Kind::Array) id = types_[id].elem;
  Kind kind = types_[id].kind;
  return kind == Kind::Unknown || kind == Kind::Void || kind == Kind::Function ? kNoType : id;
}

AllocSite DebugInfo::resolve(uint64_t return_pc, bool use_attribute) {
  AllocSite site;
  site.pc = return_pc;
  uint64_t pc = return_pc - 1;  // inside the call instruction

  Dwfl_Module* mod = module_at(pc);
  Dwarf_Addr bias = 0;
  const Function* fn = mod && dwfl_module_getdwarf(mod, &bias) ? function_at(pc) : nullptr;
  if (!fn) {
    std::string symbol = symbol_name(pc);
    site.function = symbol.empty() ? "" : strip_parameters(demangle(symbol));
    site.file = module_name(pc);
  } else {
    site.folded = folded_.contains(fn->lo);
    std::vector<Dwarf_Die> frames{fn->die};  // outermost first
    std::optional<Dwarf_Die> call_site;
    Dwarf_Die scope = fn->die;
    for (bool descend = true; descend;) {
      descend = false;
      Dwarf_Die next{};
      for_each_child(&scope, [&](Dwarf_Die* c) {
        int tag = dwarf_tag(c);
        if (tag == DW_TAG_call_site || tag == DW_TAG_GNU_call_site) {
          Dwarf_Attribute attr;
          Dwarf_Addr addr;
          unsigned name = tag == DW_TAG_call_site ? DW_AT_call_return_pc : DW_AT_low_pc;
          if (dwarf_attr(c, name, &attr) && dwarf_formaddr(&attr, &addr) == 0 && addr + bias == return_pc)
            call_site = *c;
        } else if (!descend &&
                   (tag == DW_TAG_inlined_subroutine || tag == DW_TAG_lexical_block ||
                    tag == DW_TAG_try_block || tag == DW_TAG_catch_block) &&
                   dwarf_haspc(c, pc - bias) == 1) {
          next = *c;
          descend = true;
        }
      });
      if (descend) {
        scope = next;
        if (dwarf_tag(&scope) == DW_TAG_inlined_subroutine) frames.push_back(scope);
      }
    }

    std::optional<Dwarf_Die> callee;
    if (call_site) {
      callee = attr_die(&*call_site, DW_AT_call_origin);
      if (!callee) callee = attr_die(&*call_site, DW_AT_abstract_origin);
    }
    std::string callee_name;
    if (callee) {
      const char* linkage = linkage_name(&*callee);
      const char* plain = inherited_string(&*callee, DW_AT_name);
      callee_name = linkage ? linkage : plain ? plain : "";
    }
    site.array_new = callee_name.starts_with("_Znam");

    // 1. The compiler says it outright.
    if (call_site && use_attribute) {
      site.type = attr_type(&*call_site, kAttrLlvmAllocType);
      if (site.type != kNoType) site.how = SiteKind::AllocAttribute;
    }
    // 2. The call returns to code that called something other than an allocator,
    //    so that function must have tail-called one: `return new Node;` becomes
    //    a jump, and the block is exactly what the function returns.
    if (site.type == kNoType && callee && !callee_name.empty() && !is_allocation_function(callee_name)) {
      Dwarf_Attribute attr;
      Dwarf_Die result;
      if (dwarf_formref_die(dwarf_attr_integrate(&*callee, DW_AT_type, &attr), &result)) {
        TypeId pointer = from_die(result);
        TypeId pointee = types_[pointer].kind == Kind::Pointer ? types_[pointer].elem : kNoType;
        if (types_[pointee].kind == Kind::Struct || types_[pointee].kind == Kind::Scalar) {
          site.type = pointee;
          site.how = SiteKind::ReturnType;
        }
      }
    }
    // 3. An enclosing template is instantiated for the type.
    if (site.type == kNoType) {
      for (size_t i = frames.size(); i-- > 0 && site.type == kNoType;) site.type = type_from_frame(&frames[i]);
      if (site.type != kNoType) site.how = SiteKind::Allocator;
      // allocator<T>::allocate calls __new_allocator<T>::allocate for the same
      // T. If the two disagree, the compiler merged functions with identical
      // code before it inlined them, and one of them has the name of another.
      // The names are compared, since GCC leaves out the template arguments
      // of some of these classes.
      std::string allocated;
      for (Dwarf_Die& frame : frames) {
        const char* name = inherited_string(&frame, DW_AT_name);
        auto cls = name && std::string_view(name) == "allocate" ? allocating_class(&frame) : std::nullopt;
        const char* class_name = cls ? dwarf_diename(&*cls) : nullptr;
        std::string what = class_name ? allocated_type_name(class_name) : "";
        if (what.empty()) continue;
        site.folded = site.folded || (!allocated.empty() && what != allocated);
        allocated = std::move(what);
      }
    }
    site.operator_new = callee_name.starts_with("_Zn");

    // Report the innermost frame that belongs to the program.
    size_t shown = frames.size() - 1;
    while (shown > 0) {
      const char* linkage = linkage_name(&frames[shown]);
      if (!linkage || !is_library_function(linkage)) break;
      --shown;
    }
    site.function = function_label(&frames[shown]);
    if (shown + 1 == frames.size()) {
      if (Dwfl_Line* line = dwfl_module_getsrc(mod, pc)) {
        if (const char* file = dwfl_lineinfo(line, nullptr, &site.line, nullptr, nullptr, nullptr))
          site.file = file;
      }
    } else {
      Dwarf_Die* inner = &frames[shown + 1];
      site.line = static_cast<int>(attr_unsigned(inner, DW_AT_call_line).value_or(0));
      if (const char* file = source_file(inner, DW_AT_call_file)) site.file = file;
    }
  }

  // Without debug info a symbol name still tells some things: strdup returns
  // text, and libstdc++.so contains the common instantiations of std::string.
  if (site.type == kNoType) {
    std::string symbol = symbol_name(pc);
    bool text = returns_c_string(symbol);
    if (text || demangle(symbol).starts_with("std::__cxx11::basic_string<char,")) {
      Type t;
      t.kind = Kind::Scalar;
      t.is_char = true;
      t.size = 1;
      t.name = "char";
      auto [it, inserted] = scalars_.try_emplace("char/1", kNoType);
      if (inserted) it->second = add_type(std::move(t));
      site.type = it->second;
      site.how = text ? SiteKind::CString : SiteKind::Allocator;
    }
  }
  return site;
}

}  // namespace heapwhy
