# heapwhy

**What is on your C++ heap, and what keeps it there.**

Heap profilers tell you where memory was *allocated*. heapwhy tells you what it
*is* and who *holds* it, the way the Chrome DevTools heap snapshot does for
JavaScript or Eclipse MAT does for Java. It reads a core dump and recovers the
C++ type of every heap block, the references between them, and how much memory
each object keeps alive.

```
$ heapwhy report core.4711
Heap
     32.1 MB  live, in 80,204 blocks
      1.4 MB  malloc headers, padding and tags
      1.4 MB  freed, but kept by the allocator
     11.0 MB  of the live bytes are unused vector capacity

Biggest types
        size       blocks   retained  type
     29.3 MB       20,000    29.3 MB  Order[]
      1.4 MB       20,000    31.3 MB  std::_Sp_counted_ptr_inplace<Session>
    ...

Who keeps memory alive
     32.0 MB  99.8%  local service in main
     31.9 MB  99.2%    20,000 x std::_Hash_node<std::pair<int const, std::shared_ptr<Session>>, false>  via .sessions
     31.3 MB  97.3%      20,000 x std::_Sp_counted_ptr_inplace<Session>  via .second
     29.3 MB  91.2%        20,000 x Order[]  via .history

Unreachable (leaked): 0 B in 0 blocks
```

Nothing leaks in this program ([examples/orders.cpp](examples/orders.cpp)), so
leak checkers are silent. It just never removes old sessions.

> **Status: early.** Linux only, glibc malloc only. See [Limitations](#limitations).

## Quick start

Build the program with `-g`; optimisation is fine. Then:

```sh
heapwhy run ./orders           # runs it with a small LD_PRELOAD library
gcore -o core $(pgrep orders)  # or let it crash, or send SIGQUIT

heapwhy report core.4711                         # overview
heapwhy explain core.4711 Session                # what keeps the Sessions alive?
heapwhy explain core.4711 0xaaab12f28020         # ... or this one?
heapwhy export core.4711 orders.heapsnapshot     # open in Chrome DevTools > Memory
```

Core dumps contain everything the process had in memory, secrets included. The
reports and exported snapshots contain names, sizes and addresses, but never the
contents of memory.

## Building

Needs CMake, a C++20 compiler and elfutils (`libdw-dev`).

```sh
cmake -S . -B build && cmake --build build && ctest --test-dir build
```

On macOS, `scripts/dev.sh` runs any command in a Linux container that has
everything, including a cross compiler and an emulator for the other
architecture: `scripts/dev.sh cmake -S . -B /build/rel`.

## How it works

`malloc` does not know types, and C++ objects without virtual functions carry no
trace of theirs. heapwhy combines several sources.

**One return address per block.** `libheapwhy_rt.so` appends 8 bytes to each
allocation and stores the caller's address there. No stack unwinding, no locks.
Everything else happens later, on the core dump. The address leads to a type in
one of these ways:

| Allocation | Evidence | clang | gcc |
|---|---|:-:|:-:|
| `new T`, `new T[n]` | `DW_AT_LLVM_alloc_type`, new in LLVM 22 (x86-64, `-O1` and up) | ✓ | |
| containers, `make_shared`, `make_unique`, `std::function` | the call is inlined from, or is in, `std::allocator<T>::allocate`; DWARF knows `T` | ✓ | ✓ |
| `return new T;` | compiled to a jump, so the block is what the function returns | ✓ | ✓ |

**The heap itself** fills in the rest: vtable pointers, typed pointers from
globals, local variables and other typed blocks, and blocks that come from the
same `new` expression as a block of known type.

**Contradictions are resolved.** Compilers merge functions with identical code, so
`allocator<double>` and `allocator<Foo*>` may share one address and debug info
describes only one of them. If typed pointers disagree with an allocation site,
the site is ignored.

**Ownership matters.** In a plain reachability analysis, a single stale pointer on
a stack is enough to stop the real owner of an object from being credited for it.
heapwhy ranks references: the pointer inside a `std::vector` or `std::unique_ptr`
*owns*, a raw pointer *points to*, a word that merely looks like a pointer *may
refer to*. Each object listens only to the strongest references it has. Weaker
ones count only where nothing better makes the object reachable, so nothing is
ever reported as leaked because of this. In the export they are weak edges, which
makes DevTools compute the same retained sizes.

## Does it get the types right?

`heapwhy evaluate <core>` hides some of the evidence and compares the remaining
conclusions with it, block by block. For cppcheck 2.16 checking one of its own
source files (about 600,000 live blocks, clang 22, `-O2`):

| Evidence used | Correct | Wrong | Untyped |
|---|--:|--:|--:|
| without the LLVM attribute | 100% | 0 | 0 |
| without the runtime, i.e. from a plain core dump | 97% | 0 | 3% |

That is **one program**, and a favourable one: it hardly uses custom allocators.
Please report what you see on yours. The analysis took under 4 seconds.

The runtime added about 7.5 ns to a malloc/free pair in a tight loop (10.3 to
17.9 ns on an Apple M-series core), and no measurable time to a real program.

## Limitations

- 64-bit Linux with glibc malloc, on x86-64 and aarch64. No jemalloc, tcmalloc,
  mimalloc or musl yet. Tested with glibc 2.44 on both (x86-64 only under
  emulation so far), and with 2.31 and 2.36 on aarch64.
- Memory pools and arenas look like one big block, without a type or, worse, with
  the type of the object that happens to come first (`std::pmr`, for example).
- If a program replaces `operator new`, or links libstdc++ statically, allocation
  sites point into that operator and say nothing about types. Vtables and pointers
  still work, but only 72% of the blocks in our test program got a type that way.
- libc++ containers are typed through their allocations, but their internals are
  not understood as well as those of libstdc++ (86% of blocks in the same test).
- A heap of many tiny objects takes a lot of memory to analyse: 1.8 GB for
  8 million blocks.
- `malloc(sizeof(T))` is typed only if a typed pointer leads to the block.
- A structure that is held through several raw pointers has no single owner, and
  its memory is shown as "held from several places".

## Related work

[Core Explorer](https://github.com/core-explorer/core-explorer) and
[chap](https://github.com/vmware-archive/chap) explore the heap in core dumps;
[heaptrack](https://github.com/KDE/heaptrack) and
[bytehound](https://github.com/koute/bytehound) profile allocations over time. The
idea of propagating types through pointers goes back to Bryan Cantrill's
[Postmortem Object Type Identification](https://arxiv.org/abs/cs/0309037).

## License

[MIT](LICENSE)
