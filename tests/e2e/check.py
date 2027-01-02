#!/usr/bin/env python3
"""Builds zoo.cpp in many configurations, dumps its core and checks the result.
layouts.cpp does the same for heaps that are laid out in unusual ways,
pools.cpp for blocks in which the program places objects of its own, and
halves.cpp for a program that has debug info for a part of it only.

Every configuration runs in its own directory, so they can run in parallel.
Configurations that need a compiler or emulator that isn't installed are skipped,
unless --all or HEAPWHY_E2E_ALL=1 is given.
"""
import argparse, collections, concurrent.futures, ctypes, functools, glob, json, os, platform, re, shutil, struct
import subprocess, sys, time

# What a program is built with. `flags` are further ones for the compiler. The
# dump is written by the kernel when the program aborts, or by gdb.
Config = collections.namedtuple("Config", "compiler arch opt tracked flags dump", defaults=((), "kernel"))

HERE = os.path.dirname(os.path.abspath(__file__))
RUNTIME = os.path.join(HERE, "../../runtime/heapwhy_rt.c")
HOST = platform.machine()

# Type name -> number of blocks. True for every compiler and architecture.
EXPECTED = {
    "std::_Rb_tree_node<std::pair<int const, Order>>": 1000,
    "std::_Hash_node<std::pair<std::string const, std::unique_ptr<Session>>, true>": 500,
    "Session": 500,
    "Event[]": 500,
    "Node": 2000,
    "Circle": 200,
    "Square": 100,
    "Matrix[]": 1,
    "double[]": 7 + 1,
    "Widget": 40 + 1,
    "std::_Sp_counted_ptr_inplace<Config>": 1,
    "std::_Sp_counted_ptr_inplace<Peer>": 2,
    "std::_List_node<Job>": 60,
    "Order": 60,
    "CRecord": 90,
    "hidden::Secret": 70,
    "Task": 100,
    "Payload[]": 1,
    "Twin1": 30,
    "Twin2": 30,
    "long*[]": 20,
    "Order*[]": 20,
    "Engine": 10,
    "Car": 25,
    "Truck": 15,
    "Fleet": 5,
    "Tank": 7,
    "Trip[]": 25 + 15 + 5,
}
LEAKED = 50
EXPECTED_LAYOUTS = {"Small": 60_000 + 7, "FromThread": 1000, "double[]": 40, "Forged": 1}
# What is not a pool in pools.cpp, although pointers lead into the middle of it.
EXPECTED_BESIDE_POOLS = {"Row[]": 2, "Row*[]": 2, "double[]": 1, "Packet": 1, "Scratch": 1}
# These only exist inside of pools. A block with such a name is a pool that got
# the type of the first object in it.
POOLED = ("Particle", "Sample", "Label", "Shape", "Circle", "Link", "int")
# halves.cpp: the objects that contain an Engine, which has no debug info.
EXPECTED_AROUND_ENGINES = {"Car": 100, "Boat": 40, "Garage": 1}
ENGINES = 100 + 40 + 3


def run(cmd, **kw):
    r = subprocess.run(cmd, capture_output=True, text=True, **kw)
    if r.returncode != 0 and not kw.get("expect_crash"):
        raise RuntimeError(f"{' '.join(cmd)}\n{r.stdout[-2000:]}{r.stderr[-4000:]}")
    return r


def canonical(name):
    """Compilers disagree about where const goes and how to name lambdas."""
    name = re.sub(r"const (int|std::string)\b", r"\1 const", name)
    return re.sub(r"\blong int\b", "long", name).replace(" *", "*")


class Snapshot:
    def __init__(self, path):
        d = json.load(open(path))
        meta, self.strings = d["snapshot"]["meta"], d["strings"]
        w, n = len(meta["node_fields"]), d["nodes"]
        self.weak = meta["edge_types"][0].index("weak")
        self.synthetic = meta["node_types"][0].index("synthetic")
        self.types, self.names = n[0::w], [canonical(self.strings[i]) for i in n[1::w]]
        self.sizes, counts = n[3::w], n[4::w]
        e, at = d["edges"], 0
        self.out = []
        for c in counts:
            self.out.append([(e[k], e[k + 1], e[k + 2] // w) for k in range(at, at + 3 * c, 3)])
            at += 3 * c
        assert at == len(e) == 3 * d["snapshot"]["edge_count"]
        assert len(self.names) == d["snapshot"]["node_count"]

    def reach(self, without=None):
        seen, todo = {0}, [0]
        while todo:
            for kind, _, to in self.out[todo.pop()]:
                if kind != self.weak and to != without and to not in seen:
                    seen.add(to)
                    todo.append(to)
        return seen

    def retained(self, node):
        """By definition: what becomes unreachable without the node."""
        return sum(self.sizes[v] for v in self.all_reachable() - self.reach(without=node))

    def leaked(self):
        """The names of all blocks that nothing keeps alive."""
        root = self.names.index("(unreachable)")
        return collections.Counter(self.names[v] for v in self.reach() - self.reach(without=root) - {root})

    def all_reachable(self):
        if not hasattr(self, "_all"):
            self._all = self.reach()
        return self._all


def missing_tools(cfg):
    compiler, arch = cfg.compiler, cfg.arch
    cross = arch != HOST
    need = ["clang", "clang++"] if compiler == "clang" else [] if cross else ["gcc", "g++"]
    if cross:
        need += [f"{arch}-linux-gnu-gcc", f"{arch}-linux-gnu-g++", f"qemu-{arch}"]
    missing = [tool for tool in need if not shutil.which(tool)]
    if "-fuse-ld=lld" in cfg.flags and not missing and not has_lld():
        missing.append("lld")
    if cfg.dump == "gdb" and not missing:
        missing = [tool for tool in ("gdb", "gcore") if not shutil.which(tool)]
        if not missing and not can_trace():
            missing = ["permission to trace a process"]
    return missing


@functools.lru_cache
def can_trace():
    """Containers and hardened systems may forbid gdb to attach to a process."""
    victim = subprocess.Popen(["sleep", "60"])
    try:
        r = subprocess.run(["gdb", "-batch", "-p", str(victim.pid), "-ex", "detach"], capture_output=True, text=True)
        return r.returncode == 0 and "ptrace" not in r.stderr
    finally:
        victim.kill()
        victim.wait()


@functools.lru_cache
def has_lld():
    """clang has a directory of its own for it, so it need not be in the PATH."""
    return os.path.isabs(run(["clang++", "-print-prog-name=ld.lld"]).stdout.strip())


@functools.lru_cache
def dwp_tool():
    """The program that packs .dwo files into a .dwp file. Distributions name it after the version of LLVM."""
    found = [shutil.which("llvm-dwp")] + sorted(glob.glob("/usr/lib/llvm-*/bin/llvm-dwp"), reverse=True)
    return next((tool for tool in found if tool), None)


@functools.lru_cache
def reads_packages():
    """libdw reads .dwp files since elfutils 0.191."""
    version = ctypes.CDLL("libdw.so.1").dwfl_version
    version.restype = ctypes.c_char_p
    return tuple(int(n) for n in version(None).decode().split(".")[:2]) >= (0, 191)


def split_files(tmp):
    return sorted(os.path.join(tmp, f) for f in os.listdir(tmp) if f.endswith(".dwo"))


@functools.lru_cache
def clang_major():
    return int(run(["clang++", "-dumpversion"]).stdout.split(".")[0])


def build(cfg, tmp, program="zoo", halves=False):
    compiler, arch, opt, tracked = cfg[:4]
    cross = arch != HOST
    triple = f"{arch}-linux-gnu"
    if compiler == "clang":
        cxx = ["clang++"] + ([f"--target={triple}"] if cross else [])
    else:
        cxx = [f"{triple}-g++" if cross else "g++"]
    exe, source = os.path.join(tmp, program), os.path.join(HERE, program + ".cpp")
    cxx += ["-std=c++20", opt, "-pthread", *cfg.flags]
    # In the directory of the program, where -gsplit-dwarf then puts its files.
    if halves:
        for obj, flags in (("with.o", ["-g"]), ("without.o", ["-DWITHOUT_DEBUG_INFO"])):
            run(cxx + flags + ["-c", source, "-o", os.path.join(tmp, obj)], cwd=tmp)
        run(cxx + [os.path.join(tmp, "with.o"), os.path.join(tmp, "without.o"), "-o", exe], cwd=tmp)
    else:
        run(cxx + ["-g", source, "-o", exe], cwd=tmp)
    rt = os.path.join(tmp, "libheapwhy_rt.so")
    if compiler == "clang":
        cc = ["clang"] + ([f"--target={triple}"] if cross else [])
    else:
        cc = [f"{triple}-gcc" if cross else "gcc"]
    run(cc + ["-O2", "-shared", "-fPIC", "-fvisibility=hidden", "-fno-builtin", "-Wall", "-Wextra", "-Werror",
              RUNTIME, "-o", rt])
    env = dict(os.environ)
    if tracked:
        env["LD_PRELOAD"] = rt if not cross else ""
    cmd = [exe]
    if cross:
        cmd = [f"qemu-{arch}"] + (["-E", f"LD_PRELOAD={rt}"] if tracked else []) + [exe]
        env.pop("LD_PRELOAD", None)
    if cfg.dump == "gdb":
        # What the README tells people to do: the program is running, and gcore attaches to it.
        waiting = subprocess.Popen(cmd, cwd=tmp, env=env | {"ZOO_WAITS_FOR_GDB": "1"}, stdout=subprocess.DEVNULL,
                                   stderr=subprocess.DEVNULL)
        try:
            stat = f"/proc/{waiting.pid}/stat"
            for _ in range(600):  # until it has stopped
                if open(stat).read().rsplit(")", 1)[1].split()[0] == "T":
                    break
                time.sleep(0.1)
            run(["gcore", "-o", os.path.join(tmp, "core"), str(waiting.pid)])
        finally:
            waiting.kill()
            waiting.wait()
    else:
        subprocess.run(cmd, cwd=tmp, env=env, capture_output=True, timeout=60)
    cores = [f for f in os.listdir(tmp) if f.startswith("core") or f.endswith(".core")]
    if len(cores) != 1:
        pattern = open("/proc/sys/kernel/core_pattern").read().strip()
        raise RuntimeError(f"expected one core dump, got {os.listdir(tmp)}; kernel.core_pattern is '{pattern}', "
                           "the test needs 'core', and 'ulimit -c unlimited'")
    return exe, os.path.join(tmp, cores[0])


def join_first_segment(exe, core):
    """Lets the segment with the start of the program begin a page earlier, as if a mapping in front of it were a part
    of the segment. qemu writes neighbouring mappings with the same rights as one segment, so this happens by chance.
    lld puts the start of a program into a segment without code, which is the case that libdwfl gets wrong."""
    head = open(exe, "rb").read(64)
    with open(core, "r+b") as f:
        ident = f.read(64)
        table, = struct.unpack_from("<Q", ident, 32)
        size, count = struct.unpack_from("<HH", ident, 54)
        for at in range(table, table + size * count, size):
            f.seek(at)
            kind, flags, offset, addr, physical, in_file, in_memory, align = struct.unpack("<IIQQQQQQ", f.read(56))
            for page in range(0, in_file - 63 if kind == 1 else 0, 4096):
                f.seek(offset + page)
                if f.read(64) != head:
                    continue
                if page == 0:  # otherwise qemu has done it already
                    f.seek(at)
                    f.write(struct.pack("<IIQQQQQQ", kind, flags, offset - 4096, addr - 4096, physical, in_file + 4096,
                                        in_memory + 4096, align))
                return
    raise RuntimeError(f"the start of {exe} is not in {core}")


def config_name(cfg):
    dump = "" if cfg.dump == "kernel" else "-" + cfg.dump
    return f"{cfg.compiler}-{cfg.arch}{cfg.opt}-{'tracked' if cfg.tracked else 'plain'}{''.join(cfg.flags)}{dump}"


def fresh_directory(keep, name):
    tmp = os.path.join(keep, name)
    shutil.rmtree(tmp, ignore_errors=True)
    os.makedirs(tmp)
    return tmp


def check_layouts(cfg, heapwhy, keep, round):
    name = "layouts-" + config_name(cfg) + (f"#{round}" if round else "")
    tmp = fresh_directory(keep, name)
    exe, core = build(cfg, tmp, "layouts")
    snap_path = os.path.join(tmp, "layouts.heapsnapshot")
    run([heapwhy, "export", "--exe", exe, core, snap_path])
    s = Snapshot(snap_path)
    counts, leaks = collections.Counter(s.names), s.leaked()
    problems = [f"{t}: {counts[t]} blocks instead of {want}" for t, want in EXPECTED_LAYOUTS.items() if counts[t] != want]
    if leaks.total() != 2:
        problems.append(f"{leaks.total()} leaked blocks instead of 2: {dict(leaks)}")
    # A tag that was forged says that 16 of the 40 bytes are unused.
    forged = [size for size, n in zip(s.sizes, s.names) if n == "Forged"]
    if forged != [40]:
        problems.append(f"the block with a forged tag has the size {forged} instead of 40")
    return name, problems


def check_halves(cfg, heapwhy, keep, round):
    name = "halves-" + config_name(cfg) + (f"#{round}" if round else "")
    tmp = fresh_directory(keep, name)
    exe, core = build(cfg, tmp, "halves", halves=True)
    snap_path = os.path.join(tmp, "halves.heapsnapshot")
    run([heapwhy, "export", "--exe", exe, core, snap_path])
    open(os.path.join(tmp, "report.txt"), "w").write(run([heapwhy, "report", "--exe", exe, "--rows", "60", core]).stdout)
    s = Snapshot(snap_path)
    counts = collections.Counter(s.names)
    problems = [f"{t}: {counts[t]} blocks instead of {want}" for t, want in EXPECTED_AROUND_ENGINES.items()
                if counts[t] != want]
    # What an engine owns is only reachable through the engine: its counters,
    # the buffer of its parts, and the label of each part.
    if s.leaked():
        problems.append(f"{s.leaked().total()} leaked blocks: {s.leaked().most_common(4)}")
    owned = sum(s.retained(s.names.index(v)) for v in ("g_cars", "g_boats", "g_garage"))
    engine, label = 8 + 24 + 8, 46 + 1
    least = (ENGINES * (7 * 8 + 5 * (16 + 24) + 5 * label) + 100 * (8 + engine + 8 + 24) + 40 * (engine + 8 + 24) +
             8 + 3 * engine + 24)
    if owned < least:
        problems.append(f"the cars, the boats and the garage retain {owned} bytes instead of at least {least}")
    return name, problems


def check_pools(cfg, heapwhy, keep, round):
    tracked = cfg.tracked
    name = "pools-" + config_name(cfg) + (f"#{round}" if round else "")
    tmp = fresh_directory(keep, name)
    exe, core = build(cfg, tmp, "pools")
    snap_path = os.path.join(tmp, "pools.heapsnapshot")
    run([heapwhy, "export", "--exe", exe, core, snap_path])
    open(os.path.join(tmp, "report.txt"), "w").write(run([heapwhy, "report", "--exe", exe, "--rows", "60", core]).stdout)
    s = Snapshot(snap_path)
    counts = collections.Counter(s.names)
    expected = dict(EXPECTED_BESIDE_POOLS)
    for t in POOLED:
        expected[t] = expected[t + "[]"] = 0
    # The fourth chunk of particles has one of them in it, and nothing but the
    # place it was allocated at tells such a chunk from an array.
    expected["Particle[]"] = 0 if tracked else 1
    problems = [f"{t}: {counts[t]} blocks instead of {want}" for t, want in expected.items() if counts[t] != want]

    pools = [v for v, n in enumerate(s.names) if n.startswith("(pool")]
    def chunks(size):  # without the runtime only the rounded size is known
        return [v for v in pools if size <= s.sizes[v] < size + 32]
    particles, mixed = chunks(16000), chunks(255 * 32)
    others = sum(s.sizes[v] for v in pools if v not in particles + mixed)
    if len(particles) != 4 - expected["Particle[]"]:
        problems.append(f"{len(particles)} pools of particles instead of {4 - expected['Particle[]']}")
    if len(mixed) != 10:
        problems.append(f"{len(mixed)} pools of mixed objects instead of 10")
    if tracked and {s.names[v] for v in particles + mixed} != {"(pool from Arena::grow)"}:
        problems.append(f"pools are called {sorted({s.names[v] for v in particles + mixed})}")
    if others < 1000 * 100 * 4 + 10 * 8:
        problems.append(f"the pools of std::pmr have only {others} bytes")

    # References that lead out of a pool: every label has a string.
    text = sum(s.retained(v) - s.sizes[v] for v in mixed)
    if text < 600 * 30:
        problems.append(f"the pools of mixed objects retain only {text} bytes of text")
    if tracked and s.leaked():
        problems.append(f"{s.leaked().total()} leaked blocks: {s.leaked().most_common(4)}")
    return name, problems


def summary_problems(heapwhy, exe, core, s, expected):
    """The JSON report: the expected objects are in it, its numbers add up, and they agree with the snapshot."""
    def load(*options):
        return json.loads(run([heapwhy, "report", "--json", "--exe", exe, *options, core]).stdout)

    def nodes(node, depth=0):
        yield node, depth
        for child in node.get("children", []):
            yield from nodes(child, depth + 1)

    d, pruned = load(), load("--depth", "1", "--min-share", "5")
    live = d["heap"]["live_bytes"]
    counts = collections.Counter()
    for t in d["types"]:
        counts[canonical(t["name"])] += t["blocks"]
    problems = [f"{t}: {counts[t]} blocks instead of {want}" for t, want in expected.items() if counts[t] != want]
    if d["format"] != 1 or pruned["types"] != d["types"]:
        problems.append("the format or the types are not what they should be")
    if not sum(t["own"] for t in d["types"]) == live == d["tree"]["retained"] == sum(s.sizes):
        problems.append("the types, the tree and the snapshot disagree about the size of the heap")
    if counts.total() != d["heap"]["live_blocks"] or d["leaked"]["blocks"] != s.leaked().total():
        problems.append("the types and the snapshot disagree about the number of blocks")

    # Pruning: by default at 0.1% of the heap and 8 levels. What is cut off is
    # in a node of its own, so every node retains what it has and what its
    # children retain.
    for tree, levels, share in ((d["tree"], 8, (1, 10)), (pruned["tree"], 1, (5, 1))):
        for node, depth in nodes(tree):
            children, other = node.get("children", []), node["kind"] == "other"
            if node["retained"] != node["own"] + sum(c["retained"] for c in children):
                problems.append(f"{node['name']} at level {depth} does not retain the sum of its parts")
            small = depth > 0 and node["retained"] * 100 * share[1] < share[0] * live
            if depth > levels + other or (other and children) or (small and not other):
                problems.append(f"{node['name']} at level {depth} should have been cut off")
    if {depth for n, depth in nodes(pruned["tree"]) if n["kind"] == "other"} != {1, 2}:
        problems.append("with one level and 5% of the heap, small nodes and those further down should be cut off")

    # A retained size of the tree against the definition.
    samples = [n for n in d["tree"]["children"] if n["name"] == "g_samples"]
    if len(samples) != 1 or samples[0]["kind"] != "global" or samples[0]["retained"] != s.retained(s.names.index("g_samples")):
        problems.append(f"g_samples is {samples}")
    return ["JSON: " + p for p in problems]


def check_joined(cfg, heapwhy, keep, round):
    return check(cfg, heapwhy, keep, round, joined=True)


def check_packed(cfg, heapwhy, keep, round):
    return check(cfg, heapwhy, keep, round, packed=True)


def check_unread(cfg, heapwhy, keep, round):
    """Split debug info that cannot be read. heapwhy has to say so, and to go on with what is left."""
    name = "unread-" + config_name(cfg) + (f"#{round}" if round else "")
    tmp = fresh_directory(keep, name)
    exe, core = build(cfg, tmp)
    files = split_files(tmp)
    if len(files) != 1:
        return name, [f"expected one .dwo file, got {os.listdir(tmp)}"]
    problems = []

    def complains(*want):
        report = run([heapwhy, "report", "--exe", exe, core])
        open(os.path.join(tmp, "report.txt"), "w").write(report.stdout)
        complaint = report.stderr.strip()
        problems.extend(f"'{w}' is not in what heapwhy says: {complaint}" for w in want if w not in complaint)
        if len(complaint.splitlines()) != 1:
            problems.append(f"expected one warning: {complaint}")

    if cfg.compiler == "gcc" and "-fdebug-types-section" in cfg.flags:
        # The file is there. GCC writes every type into a section of its own, and libdw reads one of them.
        complains("1 of 1 compilation units", files[0], "-fdebug-types-section", "llvm-dwp" if reads_packages() else "")
    else:
        # A file of that name that belongs to something else, and then none.
        shutil.copy(os.path.join(tmp, "libheapwhy_rt.so"), files[0])
        complains("1 of 1 compilation units", "another build", files[0])
        os.remove(files[0])
        complains("1 of 1 compilation units", "not there", files[0])
    # The blocks are all there, only most of them have no type.
    summary = json.loads(run([heapwhy, "report", "--json", "--exe", exe, core]).stdout)
    heap = summary["heap"]
    typed = sum(s["blocks"] for s in summary["coverage"]["sources"] if s["source"] != "untyped")
    if heap["live_bytes"] < 8_000_000 or not 0 < typed < heap["live_blocks"] // 2:
        problems.append(f"{typed} of {heap['live_blocks']} blocks have a type, in {heap['live_bytes']} bytes")
    return name, problems


def check(cfg, heapwhy, keep, round, joined=False, packed=False):
    compiler, arch, opt, tracked = cfg[:4]
    name = ("joined-" if joined else "packed-" if packed else "") + config_name(cfg) + (f"#{round}" if round else "")
    tmp = fresh_directory(keep, name)
    exe, core = build(cfg, tmp)
    if joined:
        join_first_segment(exe, core)
    if packed:
        run([dwp_tool(), "-e", exe, "-o", exe + ".dwp"], cwd=tmp, timeout=60)
        for f in split_files(tmp):
            os.remove(f)
        if not reads_packages():
            complaint = run([heapwhy, "report", "--exe", exe, core]).stderr
            want = [exe + ".dwp", "elfutils 0.191 or later"]
            return name, [f"'{w}' is not in what heapwhy says: {complaint}" for w in want if w not in complaint]
    snap_path = os.path.join(tmp, "zoo.heapsnapshot")
    run([heapwhy, "export", "--exe", exe, core, snap_path])
    report = run([heapwhy, "report", "--exe", exe, "--rows", "60", core])
    open(os.path.join(tmp, "report.txt"), "w").write(report.stdout)
    s = Snapshot(snap_path)
    problems = [f"heapwhy complains: {report.stderr.strip()}"] if report.stderr else []
    counts = collections.Counter(s.names)

    # Only the attribute that clang 22 emits for optimised x86-64 code names the
    # type of objects that no typed pointer refers to.
    attribute = compiler == "clang" and arch == "x86_64" and opt != "-O0" and tracked and clang_major() >= 22
    expected = dict(EXPECTED)
    if not attribute:
        del expected["Task"]  # held by a local variable of a thread
    if not tracked:
        expected["Widget"] -= 1  # one is inside of a std::variant

    for type_name, want in expected.items():
        if counts[type_name] != want:
            problems.append(f"{type_name}: {counts[type_name]} blocks instead of {want}")
    problems += summary_problems(heapwhy, exe, core, s, expected)
    if counts["Temp"] or counts["Temp[]"]:
        problems.append(f"{counts['Temp']} freed Temp objects are shown as live")

    leaks = s.leaked()
    if tracked and leaks.total() != LEAKED:
        problems.append(f"{leaks.total()} leaked blocks instead of {LEAKED}: {leaks.most_common(4)}")

    # Retained sizes: the ones heapwhy prints against the definition.
    def retained(var):
        return s.retained(s.names.index(var))
    size_of = lambda t: sum(sz for sz, n in zip(s.sizes, s.names) if n == t)
    if retained("g_list") != size_of("Node"):
        problems.append(f"g_list retains {retained('g_list')}, its nodes have {size_of('Node')}")
    # The sessions belong to the map although g_recent points at all of them.
    if retained("g_sessions") < size_of("Session") + size_of("Event[]"):
        problems.append(f"g_sessions retains only {retained('g_sessions')}")
    untyped = [(sz, n) for sz, n in zip(s.sizes, s.names) if n.startswith("(untyped")
               and not re.search(r"\.so|calloc|_dl_|\(untyped\)", n)]
    if not attribute:
        untyped = [u for u in untyped if u[1] not in ("(untyped from leak)", "(untyped from worker)")]
    if tracked and untyped:
        problems.append(f"{len(untyped)} blocks have no type: {sorted(untyped, reverse=True)[:3]}")
    if retained("g_samples") < 8_000_000:
        problems.append("g_samples does not retain its buffer")
    return name, problems


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--heapwhy", default="/build/rel/heapwhy")
    ap.add_argument("--keep", default="/tmp/heapwhy-e2e")
    ap.add_argument("--only", default="", help="substring of the names that are printed")
    ap.add_argument("--plain", action="store_true", help="also test without the runtime")
    ap.add_argument("--repeat", type=int, default=1, help="address space layout differs from run to run")
    ap.add_argument("--all", action="store_true", default=os.environ.get("HEAPWHY_E2E_ALL") == "1",
                    help="fail instead of skipping when a compiler or emulator is missing")
    ap.add_argument("-j", type=int, default=6)
    args = ap.parse_args()
    # The programs run in directories of their own.
    args.heapwhy, args.keep = os.path.abspath(args.heapwhy), os.path.abspath(args.keep)
    configs = [Config(c, a, o, t) for c in ("clang", "gcc") for a in ("x86_64", "aarch64") for o in ("-O0", "-O2")
               for t in ((True, False) if args.plain else (True,))]
    # Classes in type units, which DWARF 4 and 5 store in different places.
    type_units = [Config(c, a, "-O2", True, (f"-gdwarf-{v}", "-fdebug-types-section"))
                  for c in ("clang", "gcc") for a in ("x86_64", "aarch64") for v in (4, 5)]
    # Link-time optimisation. The compilers then describe a program in units
    # that refer to each other, and GCC merges functions with identical code
    # before it inlines them.
    lto = [Config(c, a, "-O2", True, flags) for a in ("x86_64", "aarch64") for c, flags in
           (("gcc", ("-flto",)), ("clang", ("-flto", "-fuse-ld=lld")), ("clang", ("-flto=thin", "-fuse-ld=lld")))]
    # gdb writes nothing about the code of a program into a dump, unless the
    # file starts with it, and with lld it does not. gdb cannot attach to a
    # program that runs in an emulator.
    by_gdb = [Config("clang", HOST, "-O2", True, ("-fuse-ld=lld",), "gdb")]
    # Debug info in a file of its own for every object, with a stub in the
    # program. Classes in type units are then in those files as well, and GCC
    # writes them in a way that takes a .dwp file to read.
    split = [Config(c, a, "-O2", True, (f"-gdwarf-{v}", "-gsplit-dwarf"))
             for c in ("clang", "gcc") for a in ("x86_64", "aarch64") for v in (4, 5)]
    split_types = [Config(c, HOST, "-O2", True, (f"-gdwarf-{v}", "-gsplit-dwarf", "-fdebug-types-section"))
                   for c in ("clang", "gcc") for v in (4, 5)]
    # llvm-dwp 22 never comes to an end with the location views that GCC writes
    # for x86-64 in DWARF 5.
    packed = [c._replace(flags=c.flags + ("-gno-variable-location-views",))
              if c.compiler == "gcc" and c.arch == "x86_64" and "-gdwarf-5" in c.flags else c
              for c in split + split_types]
    if not args.all:
        for c in configs:
            if missing := missing_tools(c):
                print(f"skip  {config_name(c)}: no {', '.join(missing)}")
        for c in lto + by_gdb:
            if missing := missing_tools(c):
                print(f"skip  {config_name(c)}: no {', '.join(missing)}")
        configs, type_units, lto, by_gdb, split, split_types, packed = (
            [c for c in group if not missing_tools(c)]
            for group in (configs, type_units, lto, by_gdb, split, split_types, packed))
        if packed and not dwp_tool():
            print("skip  packed-*: no llvm-dwp")
            packed = []
    # The compiler makes no difference to where blocks are.
    configs = ([(f, c) for f in (check, check_pools) for c in configs] + [(check, c) for c in type_units + lto + by_gdb] +
               [(check_halves, c) for c in configs if c.opt == "-O2"] +
               [(check_joined, c) for c in lto if "-fuse-ld=lld" in c.flags] +
               [(check_layouts, c) for c in configs if c.compiler == "gcc" and c.opt == "-O2"] +
               [(check, c) for c in split + split_types if c.compiler == "clang" or c in split] +
               [(check_packed, c) for c in packed] +
               [(check_unread, c) for c in split + split_types if c.arch == HOST and (c.compiler == "gcc" or c in split)])
    prefix = {check: "", check_pools: "pools-", check_halves: "halves-", check_joined: "joined-",
              check_layouts: "layouts-", check_packed: "packed-", check_unread: "unread-"}
    configs = [(f, c, r) for f, c in configs if args.only in prefix[f] + config_name(c) for r in range(args.repeat)]
    if not configs:
        print("nothing to test")
        return 1
    failed = 0
    with concurrent.futures.ThreadPoolExecutor(args.j) as pool:
        futures = {pool.submit(f, c, args.heapwhy, args.keep, r): f"{f.__name__} {config_name(c)}" for f, c, r in configs}
        for f in concurrent.futures.as_completed(futures):
            try:
                name, problems = f.result()
            except Exception as e:
                name, problems = futures[f], [repr(e)]
            print(("FAIL  " if problems else "ok    ") + name)
            for p in problems:
                print("        " + p)
            failed += bool(problems)
    print(f"{len(configs) - failed} of {len(configs)} configurations passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
