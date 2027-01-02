# heapwhy

[![CI](https://github.com/imorte/heapwhy/actions/workflows/ci.yml/badge.svg)](https://github.com/imorte/heapwhy/actions/workflows/ci.yml)

C++ heap snapshots from Linux core dumps.

heapwhy reads a core dump, works out the type of every heap block and which
blocks point to which, and shows where the memory went and what is holding it.
You can read the result in the terminal or open it in the Memory tab of Chrome
DevTools:

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/devtools-dark.png">
  <img src="docs/devtools-light.png" alt="A C++ heap in Chrome DevTools: an Order array is selected, and the Retainers pane shows it is held by history in Session, which is held by sessions in the local variable service in main">
</picture>

This is [examples/orders.cpp](examples/orders.cpp), a server that never removes
old sessions. A leak checker won't help here because every block is still
reachable. The Retainers pane shows the path to the selected `Order` array: it is
the `history` of a `Session`, which sits in `service.sessions` in `main`.

The same dump in the terminal:

```
$ heapwhy report core.4711
Heap
     32.1 MB  live, in 80,204 blocks
      1.4 MB  malloc headers, padding and tags
    850.9 KB  freed, but kept by the allocator
     11.0 MB  of the live bytes are unused vector capacity

Biggest types
        size       blocks   retained  type
     29.3 MB       20,000    29.3 MB  Order[]
      1.4 MB       20,000    31.3 MB  std::_Sp_counted_ptr_inplace<Session>
    625.0 KB       20,000    31.9 MB  std::_Hash_node<std::pair<int const, std::shared_ptr<Session>>, false>
    ...

Who keeps memory alive
     32.0 MB  99.8%  local service in main
     31.9 MB  99.2%    20,000 x std::_Hash_node<std::pair<int const, std::shared_ptr<Session>>, false>  via .sessions
     31.3 MB  97.3%      20,000 x std::_Sp_counted_ptr_inplace<Session>  via .second
     29.3 MB  91.2%        20,000 x Order[]  via .history
    ...

Unreachable (leaked): 0 B in 0 blocks
```

The project is young. It works on 64-bit Linux with glibc malloc, and there is a
list of [things it can't do yet](#known-problems).

## Usage

Compile your program with `-g`. Both gcc and clang work, with or without
optimisation.

```sh
heapwhy run ./orders             # start the program with the runtime preloaded
gcore -o core $(pgrep orders)    # from another terminal (gcore comes with gdb)

heapwhy report core.4711
heapwhy explain core.4711 Session              # what holds the Sessions?
heapwhy explain core.4711 0xaaab12f28020       # what holds this block?
heapwhy export core.4711 orders.heapsnapshot   # load it in DevTools > Memory
heapwhy report --json core.4711 > orders.json  # the report for other programs
```

The export is an ordinary `.heapsnapshot` file, the same format Chrome uses for
JavaScript. Chrome doesn't have to be on the Linux machine: copy the file to your
laptop and open it there.

With `-gsplit-dwarf` the debug info is in `.dwo` files. They have to be where
the compiler wrote them or next to the program, or packed into `<program>.dwp`
next to the program, which takes elfutils 0.191 or newer. heapwhy tells you how
many of them it could not read.

Core dumps from crashes work too. If the program wasn't started with
`heapwhy run`, you still get a report, but more blocks will have no type.

A core dump contains everything the process had in memory, including passwords
and keys. Reports and exported snapshots only contain names, sizes and addresses.

## JSON

`heapwhy report --json <core>` prints what the report shows as one JSON document.
Sizes are in bytes. This is [examples/orders.cpp](examples/orders.cpp) again, with
the lists of sources and types cut short:

```json
{"format": 1,
 "heap": {"live_bytes": 33675808, "live_blocks": 80204, "overhead_bytes": 1464880,
          "freed_bytes": 1719216, "spare_bytes": 11520000, "tracked": true, "debug_info": true},
 "coverage": {"sources": [{"source": "untyped", "blocks": 3, "bytes": 78584},
                          {"source": "allocator", "blocks": 80201, "bytes": 33597224}],
              "cross_checked": 20000, "cross_agreed": 20000, "distrusted_sites": 0,
              "pool_blocks": 0, "pool_bytes": 0},
 "types": [{"name": "Order[]", "blocks": 20000, "own": 30720000, "retained": 30720000}],
 "tree":
 {"name": "(root)", "kind": "root", "objects": 1, "own": 0, "retained": 33675808, "children": [
  {"name": "local service in main", "kind": "local", "objects": 1, "own": 0, "retained": 33597224, "children": [
   {"name": "std::_Hash_node<std::pair<int const, std::shared_ptr<Session>>, false>", "kind": "type",
    "field": ".sessions", "objects": 20000, "own": 640000, "retained": 33420000, "children": [
    {"name": "std::_Sp_counted_ptr_inplace<Session>", "kind": "type",
     "field": ".second", "objects": 20000, "own": 1440000, "retained": 32780000, "children": [
     {"name": "Order[]", "kind": "type", "field": ".history", "objects": 20000, "own": 30720000, "retained": 30720000},
     {"name": "char[]", "kind": "type", "field": ".user", "objects": 20000, "own": 620000, "retained": 620000}]}]},
   {"name": "std::_Hash_node_base*[]", "kind": "type", "field": ".sessions", "objects": 1, "own": 166024, "retained": 166024},
   {"name": "(other)", "kind": "other", "objects": 200, "own": 11200, "retained": 11200}]},
  {"name": "data of libstdc++.so.6", "kind": "module_data", "objects": 1, "own": 0, "retained": 73728, "children": [
   {"name": "(untyped from libstdc++.so.6)", "kind": "untyped", "objects": 1, "own": 73728, "retained": 73728}]},
  {"name": "(other)", "kind": "other", "objects": 2, "own": 4856, "retained": 4856}]},
 "leaked": {"blocks": 0, "bytes": 0}}
```

- `heap`: `overhead_bytes` are malloc headers, padding and tags. `freed_bytes` were
  freed, but the allocator still has them. `spare_bytes` are unused vector capacity
  and a part of `live_bytes`. `tracked` tells whether the program ran under
  `heapwhy run`, and `debug_info` whether any was found.
- `coverage.sources`: how many blocks got their type from each kind of evidence:
  `alloc_attribute`, `allocator`, `vtable`, `return_type`, `c_string`, `pointer` and
  `sibling`. Blocks without a type are under `untyped`. Of `cross_checked` objects
  both the allocation site and the vtable are known, and for `cross_agreed` of them
  the two name the same type.
- `types`: all of them, the biggest `own` size first. `--rows` has no effect here.
- `tree`: who keeps memory alive. A node stands for all objects with one name that
  its parent keeps alive. Objects that are kept alive by others of the same name,
  like the nodes of a list, are in the same node.
  - `kind` is `root` at the top, `global`, `local`, `stack`, `module_data` or
    `memory` for the places where references start, `unreachable` for leaked
    memory, and `type`, `untyped` or `pool` for blocks.
  - `objects` is the number of variables or blocks in the node.
  - `field` is the member through which the parent refers to the node. It is
    missing if there are several, or none with a name.
  - `shared` is set for blocks that are held from several places, so that no
    variable owns them alone.
  - `retained` is always `own` plus what the children retain. To keep that true,
    whatever is left out is in a child of the kind `other`, with the number of
    blocks in `objects`: nodes that retain less than 0.1% of the live bytes, and
    everything below the eighth level. `--min-share <percent>` and `--depth <n>`
    change the two limits, for the text report as well.

Fields may be added. `format` changes when a program that reads this would get it
wrong otherwise.

## Building

You need CMake, a C++20 compiler and elfutils 0.189 or newer (`libdw-dev` on
Debian and Ubuntu).

```sh
cmake -S . -B build && cmake --build build
ctest --test-dir build
```

The tests write core dumps, so they need `ulimit -c unlimited` and
`sudo sysctl kernel.core_pattern=core`.

On a Mac, `scripts/dev.sh <command>` runs a command in a Linux container with
everything installed.

## How it works

`heapwhy run` preloads a small library that adds 8 bytes to each allocation and
saves the address of the calling code there. It doesn't unwind the stack or take
locks. In a tight loop this made a malloc/free pair 7.5 ns slower (10.3 to
17.9 ns on an Apple M-series core).

The rest is done on the core dump. Most types come from the debug info at the
saved address:

- Containers, `make_shared` and `make_unique` allocate through
  `std::allocator<T>::allocate`, and DWARF knows what `T` is.
- For a plain `new T`, clang 22 and later record the type in the debug info
  (`DW_AT_LLVM_alloc_type`, on x86-64 with `-O1` or higher).

Blocks that are still unknown get their type from vtable pointers, from typed
pointers that lead to them (globals, locals, fields of other blocks), or from
other blocks allocated by the same `new`.

A typed pointer to the start of a block may just as well point to the first
object in a memory pool. If other pointers lead to places in the block where that
type has nothing of the kind, or if the buffer of a container is only a part of
the block, heapwhy takes the type back and shows the block as
`(pool from <function>)`.

The debug info may have no more of a class than its name, for example if it is
defined in a library that was built without `-g`. An object of such a class can
still be a member of one that is known. heapwhy then takes every word in its
place for a possible pointer, so that what it owns is not reported as leaked.

Compilers and linkers sometimes merge functions with identical code, so an address
inside `allocator<double>` may really be a call from `allocator<Foo*>`. If the
pointers in the heap disagree with an allocation site, heapwhy ignores the site.

To decide what holds a block, heapwhy prefers owners such as `std::vector` and
`std::unique_ptr` to raw pointers, and raw pointers to values that only look like
pointers. Otherwise one stale pointer on the stack would hide the real owner.

## Accuracy

`heapwhy evaluate <core>` hides part of the evidence, infers the types again and
compares the results. On cppcheck 2.16 checking one of its own files (about 600,000
blocks, clang 22, `-O2`):

| | Correct | Wrong | No type |
|---|--:|--:|--:|
| without the clang attribute | 100% | 0 | 0 |
| without the preloaded library | 97% | 0 | 3% |

So far this is the only large program it has been measured on, and an easy one,
because it barely uses custom allocators. If you try it on something else, please
open an issue with the numbers you get.

## Known problems

- jemalloc, tcmalloc, mimalloc and musl are not supported.
- Tested with glibc 2.39 and 2.44 on x86-64 and aarch64, and with 2.31 and 2.36 on
  aarch64 only.
- A memory pool shows up as one big block, and the objects inside of it are not
  listed. A pool that holds objects of a single type without gaps between them
  looks like an array of that type. Without `heapwhy run`, so does a chunk with
  only one object in it.
- If the program replaces `operator new` or links libstdc++ statically, the saved
  addresses are useless. In our test program 72% of blocks still got a type.
- GCC with `-gsplit-dwarf -fdebug-types-section` writes `.dwo` files that elfutils
  reads only a part of. heapwhy warns about it, and reads them in full from a
  `.dwp` file. `llvm-dwp` 22 did not finish on some `.dwo` files that GCC 16 wrote
  in DWARF 5, though.
- libc++ works less well than libstdc++ (86% of blocks typed in the same test).
- `malloc(sizeof(T))` only gets a type if a typed pointer leads to it.
- Memory held through several raw pointers has no single owner and is listed as
  "held from several places".
- 8 million blocks take 1.8 GB of RAM to analyse.

## Similar projects

- [Core Explorer](https://github.com/core-explorer/core-explorer) and
  [chap](https://github.com/vmware-archive/chap) also look at the heap in core
  dumps.
- [heaptrack](https://github.com/KDE/heaptrack) and
  [bytehound](https://github.com/koute/bytehound) record allocations while the
  program runs.
- [Postmortem Object Type Identification](https://arxiv.org/abs/cs/0309037) by
  Bryan Cantrill describes the idea of spreading types through pointers.

## License

[MIT](LICENSE)
