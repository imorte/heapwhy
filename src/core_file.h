// Read-only view of an ELF core dump: memory, threads and file mappings.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

namespace heapwhy {

struct Segment {
  uint64_t lo = 0;
  uint64_t hi = 0;       // end of the mapping in the process
  uint64_t data_hi = 0;  // end of the part that is present in the dump
  uint64_t run_hi = 0;   // like data_hi, but including adjacent segments whose
                         // contents directly follow in the file
  const std::byte* data = nullptr;
  bool readable = false;
  bool writable = false;
  bool executable = false;
};

struct FileMapping {
  uint64_t lo = 0;
  uint64_t hi = 0;
  uint64_t offset = 0;
  std::string path;
};

struct Thread {
  uint32_t tid = 0;
  uint64_t sp = 0;
  uint64_t pc = 0;
  std::vector<uint64_t> regs;
};

class CoreFile {
 public:
  // Throws std::runtime_error when the file is not a 64-bit little-endian core.
  explicit CoreFile(const std::string& path);
  ~CoreFile();
  CoreFile(const CoreFile&) = delete;
  CoreFile& operator=(const CoreFile&) = delete;

  // Pointer to `len` consecutive bytes, or nullptr if any of them is missing.
  const std::byte* view(uint64_t addr, uint64_t len) const;

  template <typename T>
  std::optional<T> read(uint64_t addr) const {
    const std::byte* p = view(addr, sizeof(T));
    if (!p) return std::nullopt;
    T value;
    std::memcpy(&value, p, sizeof(T));
    return value;
  }

  const Segment* find(uint64_t addr) const;
  const FileMapping* find_file(uint64_t addr) const;

  const std::string& path() const { return path_; }
  const std::vector<Segment>& segments() const { return segments_; }
  const std::vector<FileMapping>& files() const { return files_; }
  const std::vector<Thread>& threads() const { return threads_; }
  uint16_t machine() const { return machine_; }
  // The file is shorter than its headers promise: disk full, or a size limit.
  bool truncated() const { return truncated_; }
  const std::string& executable() const { return executable_; }

 private:
  void parse_notes(const std::byte* data, uint64_t size);

  std::string path_;
  int fd_ = -1;
  const std::byte* base_ = nullptr;
  uint64_t size_ = 0;
  uint16_t machine_ = 0;
  bool truncated_ = false;
  std::string executable_;
  std::vector<Segment> segments_;   // sorted by address
  std::vector<FileMapping> files_;  // sorted by address
  std::vector<Thread> threads_;
  mutable size_t last_hit_ = 0;
};

}  // namespace heapwhy
