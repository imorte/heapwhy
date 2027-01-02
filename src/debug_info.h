// Everything the analyzer learns from ELF symbols and DWARF.
#pragma once

#include <elfutils/libdw.h>
#include <elfutils/libdwfl.h>

#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "core_file.h"
#include "heap_walker.h"
#include "types.h"

namespace heapwhy {

// How the type of an allocation site was recovered.
enum class SiteKind : uint8_t {
  Unknown,
  AllocAttribute,  // DW_AT_LLVM_alloc_type on the call site
  Allocator,       // an enclosing template such as std::allocator<T>::allocate
  ReturnType,      // tail call: the caller's return type is the block's type
  CString,         // strdup and friends
};

struct AllocSite {
  uint64_t pc = 0;
  TypeId type = kNoType;
  SiteKind how = SiteKind::Unknown;
  bool operator_new = false;
  // The function has several names: the compiler or linker merged functions with
  // identical code, and there is no telling which one this call belongs to.
  bool folded = false;
  bool array_new = false;   // operator new[], which may prepend an element count
  std::string function;     // innermost frame that is not library code
  std::string file;
  int line = 0;
};

struct Global {
  uint64_t addr = 0;
  std::string name;
  TypeId type = kNoType;
};

// A local variable or parameter of a function that was active at the time.
struct Local {
  std::string name;
  std::string function;
  uint32_t tid = 0;
  TypeId type = kNoType;
  bool in_register = false;
  uint64_t addr = 0;   // where it is, unless it is in a register
  uint64_t value = 0;  // what it is, if it is in a register
};

struct VtableRange {
  uint64_t lo = 0;
  uint64_t hi = 0;
  std::string symbol;
  TypeId type = kNoType;
};

struct DebugInfoOptions {
  std::string executable;  // needed when the core does not name it
  std::string sysroot;     // prefix for shared libraries
};

class DebugInfo {
 public:
  DebugInfo(const CoreFile& core, const DebugInfoOptions& options);
  ~DebugInfo();
  DebugInfo(const DebugInfo&) = delete;
  DebugInfo& operator=(const DebugInfo&) = delete;

  // Members are filled in on first use, hence non-const.
  const Type& type(TypeId id);
  size_t type_count() const { return types_.size(); }

  // Looks a class up by the name DWARF gives it. kNoType if there is none.
  TypeId find_type(std::string_view qualified_name);

  // `use_attribute` exists to measure how well the other methods do without it.
  AllocSite resolve(uint64_t return_pc, bool use_attribute = true);

  // Dynamic type of an object whose first word is `vptr`.
  TypeId vtable_type(uint64_t vptr);
  const VtableRange* vtable_at(uint64_t vptr) const;

  const std::vector<Global>& globals() const { return globals_; }
  const std::vector<Local>& locals() const { return locals_; }
  const std::vector<HeapRange>& module_ranges() const { return module_ranges_; }
  // The parts of the modules that hold code, according to the files themselves.
  const std::vector<HeapRange>& code_ranges() const { return code_ranges_; }
  bool instrumented() const { return instrumented_; }

  std::string module_name(uint64_t addr) const;
  std::string symbol_name(uint64_t addr) const;

  struct ModuleSummary {
    std::string name;
    bool has_dwarf = false;
  };
  const std::vector<ModuleSummary>& modules() const { return modules_; }

  // What went wrong while reading, one sentence each, for the user.
  std::vector<std::string> warnings() const;

 private:
  struct Function {
    uint64_t lo, hi;
    Dwarf_Die die;
  };
  struct Scope {
    std::string name;         // "" at the top level
    bool local = false;       // inside a function or an anonymous namespace
  };
  struct Definition {
    Dwarf_Die die;
    bool completed = false;
  };

  void load_modules(const CoreFile& core, const DebugInfoOptions& options);
  void load_symbols(Dwfl_Module* mod);
  void index_module(Dwfl_Module* mod);
  void note_missing_split_unit(Dwfl_Module* mod, Dwarf_Die* stub);
  void note_package(Dwfl_Module* mod);
  void index_children(Dwarf_Die* parent, const Scope& scope, Dwarf_Addr bias, bool in_class);
  void index_function(Dwarf_Die* die, Dwarf_Addr bias);
  void index_variable(Dwarf_Die* die, const Scope& scope, Dwarf_Addr bias);
  void name_globals();
  void link_vtables();
  void find_locals();
  void index_frame(Dwfl_Frame* frame, uint32_t tid);

  TypeId from_die(Dwarf_Die die);
  TypeId attr_type(Dwarf_Die* die, unsigned attr);
  TypeId struct_from_die(Dwarf_Die* die, Kind kind);
  TypeId pointer_to(TypeId pointee);
  TypeId add_type(Type type);
  void complete(TypeId id);
  std::vector<TypeId> template_args(Dwarf_Die* die);
  const Function* function_at(uint64_t pc) const;
  Dwfl_Module* module_at(uint64_t addr) const;
  TypeId type_from_frame(Dwarf_Die* frame);
  std::optional<Dwarf_Die> allocating_class(Dwarf_Die* frame);

  Dwfl* dwfl_ = nullptr;
  Dwfl_Callbacks callbacks_{};
  int core_fd_ = -1;
  Elf* core_elf_ = nullptr;
  std::string sysroot_;
  char* debuginfo_path_ = nullptr;
  bool instrumented_ = false;

  std::vector<ModuleSummary> modules_;
  // Compilation units of programs built with -gsplit-dwarf whose debug info,
  // which is in a .dwo file each, could not be read.
  struct SplitUnits {
    size_t units = 0;
    std::string example;  // one of the files
  };
  SplitUnits absent_;     // the file is not there
  SplitUnits foreign_;    // the file is there, and has something else in it
  SplitUnits scattered_;  // the file has sections that libdw leaves out
  size_t units_beside_ = 0;  // all units of the modules that those are from
  std::string package_;      // the .dwp file next to such a module
  std::vector<HeapRange> module_ranges_;
  std::vector<Dwfl_Module*> module_handles_;  // parallel to module_ranges_
  std::vector<HeapRange> code_ranges_;
  std::vector<Function> functions_;
  std::unordered_set<uint64_t> folded_;  // entry points shared by several functions
  std::vector<Global> globals_;
  std::vector<Local> locals_;
  std::vector<Dwarf_Die> global_dies_;  // parallel to globals_ while loading
  std::vector<VtableRange> vtables_;

  // DIEs are identified by the address of their encoding, which is unique
  // across files and stable for as long as dwfl_ is alive.
  std::unordered_map<const void*, std::string> die_names_;
  std::unordered_map<const void*, Dwarf_Die> method_class_;  // allocate() and the like
  std::unordered_map<std::string, Dwarf_Die> definitions_;
  std::vector<std::pair<std::string, Dwarf_Die>> polymorphic_;

  std::deque<Type> types_;
  std::unordered_map<TypeId, Definition> layouts_;
  std::unordered_map<const void*, TypeId> die_types_;
  std::unordered_map<std::string, TypeId> named_types_;
  std::unordered_map<TypeId, TypeId> pointers_;
  std::unordered_map<std::string, TypeId> scalars_;
};

}  // namespace heapwhy
