/* The 8-byte tag that the runtime leaves at the end of every heap block and
 * that the analyzer reads back from the core dump.
 *
 *    63       56 55       48 47                                   0
 *   +-----------+-----------+--------------------------------------+
 *   |   check   |   slack   |  return address of the allocation    |
 *   +-----------+-----------+--------------------------------------+
 *
 * The return address is all that is needed to recover the allocated type
 * later, from debug info. `slack` is the number of usable bytes the program
 * did not ask for, so the exact requested size can be reconstructed; 255 means
 * "255 or more". `check` depends on the tag's own address, so a tag that was
 * copied elsewhere by memcpy or realloc does not validate there.
 *
 * Shared by C (runtime) and C++ (analyzer); keep it free of dependencies. */
#ifndef HEAPWHY_TAG_H
#define HEAPWHY_TAG_H

#include <stdint.h>

#define HW_TAG_SIZE 8u
#define HW_SLACK_UNKNOWN 255u
#define HW_CALLER_MASK 0x0000ffffffffffffull

static inline uint64_t hw_tag_check(uint64_t tag_addr, uint64_t low56) {
  uint64_t x = (tag_addr * 0x9e3779b97f4a7c15ull) ^ low56;
  x ^= x >> 32;
  x *= 0xd6e8feb86659fd93ull;
  x ^= x >> 32;
  return x & 0xff;
}

static inline uint64_t hw_tag_make(uint64_t tag_addr, uint64_t caller, uint64_t slack) {
  if (slack > HW_SLACK_UNKNOWN) slack = HW_SLACK_UNKNOWN;
  uint64_t low56 = (caller & HW_CALLER_MASK) | (slack << 48);
  return low56 | (hw_tag_check(tag_addr, low56) << 56);
}

static inline int hw_tag_valid(uint64_t tag_addr, uint64_t tag) {
  uint64_t low56 = tag & 0x00ffffffffffffffull;
  return (tag & HW_CALLER_MASK) != 0 && (tag >> 56) == hw_tag_check(tag_addr, low56);
}

/* End of the memory that belongs to a block, given the address of the block and
 * the raw size field in front of it. The tag occupies the last 8 bytes.
 *
 * An ordinary chunk extends into the first word of its successor. A chunk with
 * its own mapping ends where the mapping does; glibc 2.44 stopped counting the
 * 16-byte header in its size, and the page alignment of the end tells the two
 * conventions apart. */
static inline uint64_t hw_block_end(uint64_t block, uint64_t raw_size) {
  uint64_t size = raw_size & ~7ull;
  if (!(raw_size & 2)) return block + size - 8;
  uint64_t end = block - 16 + size;
  return end % 4096 == 0 ? end : end + 16;
}

static inline uint64_t hw_tag_caller(uint64_t tag) { return tag & HW_CALLER_MASK; }
static inline uint64_t hw_tag_slack(uint64_t tag) { return (tag >> 48) & 0xff; }

#endif
