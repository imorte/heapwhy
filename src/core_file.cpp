#include "core_file.h"

#include <elf.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <stdexcept>

namespace heapwhy {
namespace {

// Where the general purpose registers live inside NT_PRSTATUS. The preamble is
// the same on every 64-bit Linux architecture.
constexpr uint64_t kPidOffset = 32;
constexpr uint64_t kRegsOffset = 112;

struct RegisterLayout {
  size_t count, sp, pc;
};

std::optional<RegisterLayout> register_layout(uint16_t machine) {
  switch (machine) {
    case EM_X86_64: return RegisterLayout{27, 19, 16};
    case EM_AARCH64: return RegisterLayout{34, 31, 32};
    default: return std::nullopt;
  }
}

template <typename T>
T load(const std::byte* p) {
  T value;
  std::memcpy(&value, p, sizeof(T));
  return value;
}

uint64_t align4(uint64_t n) { return (n + 3) & ~uint64_t{3}; }

}  // namespace

CoreFile::CoreFile(const std::string& path) : path_(path) {
  fd_ = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd_ < 0) throw std::runtime_error("cannot open " + path + ": " + std::strerror(errno));

  struct stat st {};
  if (::fstat(fd_, &st) != 0 || st.st_size < static_cast<off_t>(sizeof(Elf64_Ehdr))) {
    ::close(fd_);
    throw std::runtime_error(path + ": too small to be a core dump");
  }
  size_ = static_cast<uint64_t>(st.st_size);
  void* map = ::mmap(nullptr, size_, PROT_READ, MAP_PRIVATE, fd_, 0);
  if (map == MAP_FAILED) {
    ::close(fd_);
    throw std::runtime_error("cannot map " + path + ": " + std::strerror(errno));
  }
  base_ = static_cast<const std::byte*>(map);

  auto fail = [&](const char* why) {
    ::munmap(const_cast<std::byte*>(base_), size_);
    ::close(fd_);
    throw std::runtime_error(path + ": " + why);
  };

  auto eh = load<Elf64_Ehdr>(base_);
  if (std::memcmp(eh.e_ident, ELFMAG, SELFMAG) != 0) fail("not an ELF file");
  if (eh.e_ident[EI_CLASS] != ELFCLASS64 || eh.e_ident[EI_DATA] != ELFDATA2LSB)
    fail("only 64-bit little-endian cores are supported");
  if (eh.e_type != ET_CORE) fail("this ELF file is not a core dump");
  machine_ = eh.e_machine;
  if (!register_layout(machine_)) fail("unsupported architecture (need x86-64 or aarch64)");

  // With 65535 or more segments the real count is in the first section header.
  uint64_t phnum = eh.e_phnum;
  if (phnum == PN_XNUM && eh.e_shoff && eh.e_shoff + sizeof(Elf64_Shdr) <= size_)
    phnum = load<Elf64_Shdr>(base_ + eh.e_shoff).sh_info;
  if (eh.e_phoff > size_ || phnum > (size_ - eh.e_phoff) / sizeof(Elf64_Phdr))
    fail("program headers are truncated");

  for (uint64_t i = 0; i < phnum; ++i) {
    auto ph = load<Elf64_Phdr>(base_ + eh.e_phoff + i * sizeof(Elf64_Phdr));
    // A truncated core still has useful memory in it.
    if (ph.p_filesz > 0 && (ph.p_offset > size_ || ph.p_filesz > size_ - ph.p_offset)) truncated_ = true;
    if (ph.p_offset > size_) continue;
    uint64_t present = std::min<uint64_t>(ph.p_filesz, size_ - ph.p_offset);
    if (ph.p_type == PT_NOTE) {
      parse_notes(base_ + ph.p_offset, present);
    } else if (ph.p_type == PT_LOAD && ph.p_memsz > 0) {
      Segment s;
      s.lo = ph.p_vaddr;
      s.hi = ph.p_vaddr + ph.p_memsz;
      s.data_hi = ph.p_vaddr + std::min<uint64_t>(present, ph.p_memsz);
      s.data = base_ + ph.p_offset;
      s.readable = ph.p_flags & PF_R;
      s.writable = ph.p_flags & PF_W;
      s.executable = ph.p_flags & PF_X;
      segments_.push_back(s);
    }
  }
  auto by_address = [](const auto& a, const auto& b) { return a.lo < b.lo; };
  std::sort(segments_.begin(), segments_.end(), by_address);
  std::sort(files_.begin(), files_.end(), by_address);

  // madvise and mprotect split mappings, so an object may well straddle two
  // segments. The kernel writes neighbours back to back.
  for (size_t i = segments_.size(); i-- > 0;) {
    Segment& s = segments_[i];
    s.run_hi = s.data_hi;
    if (i + 1 == segments_.size() || s.data_hi != s.hi) continue;
    const Segment& next = segments_[i + 1];
    if (next.lo == s.hi && next.data == s.data + (s.hi - s.lo)) s.run_hi = next.run_hi;
  }
}

CoreFile::~CoreFile() {
  if (base_) ::munmap(const_cast<std::byte*>(base_), size_);
  if (fd_ >= 0) ::close(fd_);
}

void CoreFile::parse_notes(const std::byte* data, uint64_t size) {
  const RegisterLayout regs = *register_layout(machine_);
  uint64_t at = 0;
  while (at + sizeof(Elf64_Nhdr) <= size) {
    auto nh = load<Elf64_Nhdr>(data + at);
    uint64_t name = at + sizeof(nh);
    uint64_t desc = name + align4(nh.n_namesz);
    uint64_t end = desc + align4(nh.n_descsz);
    if (end < at || desc + nh.n_descsz > size) break;
    bool is_core = nh.n_namesz == 5 && std::memcmp(data + name, "CORE", 5) == 0;
    const std::byte* d = data + desc;

    if (is_core && nh.n_type == NT_PRSTATUS &&
        nh.n_descsz >= kRegsOffset + regs.count * sizeof(uint64_t)) {
      Thread t;
      t.tid = load<uint32_t>(d + kPidOffset);
      for (size_t i = 0; i < regs.count; ++i)
        t.regs.push_back(load<uint64_t>(d + kRegsOffset + i * sizeof(uint64_t)));
      t.sp = t.regs[regs.sp];
      t.pc = t.regs[regs.pc];
      threads_.push_back(std::move(t));
    } else if (is_core && nh.n_type == NT_FILE && nh.n_descsz >= 16) {
      // count, page size, count * {start, end, page offset}, count * filename
      uint64_t count = load<uint64_t>(d);
      uint64_t page = load<uint64_t>(d + 8);
      if (count <= (nh.n_descsz - 16) / 24) {
        const char* names = reinterpret_cast<const char*>(d + 16 + count * 24);
        const char* limit = reinterpret_cast<const char*>(d + nh.n_descsz);
        for (uint64_t i = 0; i < count && names < limit; ++i) {
          size_t len = strnlen(names, static_cast<size_t>(limit - names));
          const std::byte* entry = d + 16 + i * 24;
          files_.push_back({load<uint64_t>(entry), load<uint64_t>(entry + 8),
                            load<uint64_t>(entry + 16) * page, std::string(names, len)});
          names += len + 1;
        }
      }
    } else if (is_core && nh.n_type == NT_PRPSINFO && nh.n_descsz >= 56) {
      const char* fname = reinterpret_cast<const char*>(d + 40);
      executable_.assign(fname, strnlen(fname, 16));
    }
    at = end;
  }
}

const Segment* CoreFile::find(uint64_t addr) const {
  if (last_hit_ < segments_.size()) {
    const Segment& s = segments_[last_hit_];
    if (addr >= s.lo && addr < s.hi) return &s;
  }
  auto it = std::upper_bound(segments_.begin(), segments_.end(), addr,
                             [](uint64_t a, const Segment& s) { return a < s.lo; });
  if (it == segments_.begin()) return nullptr;
  --it;
  if (addr >= it->hi) return nullptr;
  last_hit_ = static_cast<size_t>(it - segments_.begin());
  return &*it;
}

const std::byte* CoreFile::view(uint64_t addr, uint64_t len) const {
  const Segment* s = find(addr);
  if (!s || addr >= s->data_hi || len > s->run_hi - addr) return nullptr;
  return s->data + (addr - s->lo);
}

const FileMapping* CoreFile::find_file(uint64_t addr) const {
  auto it = std::upper_bound(files_.begin(), files_.end(), addr,
                             [](uint64_t a, const FileMapping& f) { return a < f.lo; });
  if (it == files_.begin()) return nullptr;
  --it;
  return addr < it->hi ? &*it : nullptr;
}

}  // namespace heapwhy
