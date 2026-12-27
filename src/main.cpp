#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <string>
#include <vector>

#include "report.h"
#include "snapshot.h"

namespace {

namespace fs = std::filesystem;
using namespace heapwhy;

constexpr const char* kUsage =
    R"(heapwhy: what is on the C++ heap, and what keeps it there

  heapwhy run <program> [args...]        run a program with allocation tracking
  heapwhy report <core>                  types, retained sizes, leaks
  heapwhy explain <core> <type|0xaddress>
                                         why an object is still alive
  heapwhy export <core> <file.heapsnapshot>
                                         open the result in Chrome DevTools
  heapwhy evaluate <core>                measure how reliable the inferred types are

options for all commands that read a core:
  --exe <path>       the program that dumped core, if it cannot be found
  --sysroot <dir>    look for shared libraries below this directory
  --rows <n>         length of the tables (default 20)
  --timing           print how long each phase took
)";

int usage_error(const std::string& message) {
  std::fprintf(stderr, "heapwhy: %s\n\n%s", message.c_str(), kUsage);
  return 2;
}

int run(int argc, char** argv) {
  if (argc < 1) return usage_error("run needs a program");
  std::string runtime;
  if (const char* env = std::getenv("HEAPWHY_RT")) {
    runtime = env;
  } else {
    fs::path here = fs::read_symlink("/proc/self/exe").parent_path();
    for (const fs::path& p : {here / "libheapwhy_rt.so", here / "../lib/libheapwhy_rt.so"})
      if (fs::exists(p)) runtime = fs::canonical(p).string();
  }
  if (runtime.empty() || !fs::exists(runtime)) {
    std::fprintf(stderr, "heapwhy: libheapwhy_rt.so not found; set HEAPWHY_RT to its path\n");
    return 1;
  }
  if (const char* old = std::getenv("LD_PRELOAD"); old && *old) runtime += std::string(":") + old;
  ::setenv("LD_PRELOAD", runtime.c_str(), 1);
  std::vector<char*> args(argv, argv + argc);
  args.push_back(nullptr);
  ::execvp(args[0], args.data());
  std::fprintf(stderr, "heapwhy: cannot run %s: %s\n", args[0], std::strerror(errno));
  return 127;
}

int analyze(const std::string& command, int argc, char** argv) {
  DebugInfoOptions debug_options;
  ReportOptions report_options;
  bool timing = false;
  std::vector<std::string> args;
  for (int i = 0; i < argc; ++i) {
    std::string arg = argv[i];
    if (arg == "--timing") {
      timing = true;
    } else if (arg == "--exe" || arg == "--sysroot" || arg == "--rows") {
      if (i + 1 == argc) return usage_error(arg + " needs a value");
      std::string value = argv[++i];
      if (arg == "--exe") debug_options.executable = value;
      if (arg == "--sysroot") debug_options.sysroot = value;
      if (arg == "--rows") report_options.rows = std::strtoul(value.c_str(), nullptr, 10);
    } else if (arg.starts_with("--")) {
      return usage_error("unknown option " + arg);
    } else {
      args.push_back(arg);
    }
  }
  size_t expected = command == "report" || command == "evaluate" ? 1 : 2;
  if (args.size() != expected) return usage_error(command + " takes " + std::to_string(expected) + " argument(s)");

  auto last = std::chrono::steady_clock::now();
  auto lap = [&](const char* phase) {
    auto now = std::chrono::steady_clock::now();
    if (timing) std::fprintf(stderr, "%-8s %7.3f s\n", phase, std::chrono::duration<double>(now - last).count());
    last = now;
  };

  CoreFile core(args[0]);
  if (core.truncated())
    std::fprintf(stderr, "heapwhy: warning: %s is truncated, results will be incomplete\n", args[0].c_str());
  DebugInfo debug(core, debug_options);
  lap("dwarf");
  Heap heap = walk_glibc_heap(core, debug.module_ranges(), debug.instrumented());
  lap("heap");
  if (heap.blocks.empty()) {
    std::fprintf(stderr, "heapwhy: no glibc heap found in %s\n", args[0].c_str());
    return 1;
  }
  if (command == "evaluate") {
    print_evaluation(core, debug, heap, stdout);
    return 0;
  }
  Typing typing(core, debug, heap);
  typing.run();
  lap("typing");
  Graph graph(core, debug, heap, typing);
  lap("graph");
  Analysis analysis{core, debug, heap, typing, graph};

  int status = 0;
  if (command == "report") {
    print_report(analysis, report_options, stdout);
  } else if (command == "explain") {
    if (!print_explanation(analysis, args[1], report_options, stdout)) {
      std::fprintf(stderr, "heapwhy: nothing on the heap matches %s\n", args[1].c_str());
      status = 1;
    }
  } else {
    write_heapsnapshot(graph, typing, args[1]);
    std::fprintf(stderr, "Wrote %s. Open it in Chrome: DevTools > Memory > Load profile.\n", args[1].c_str());
  }
  lap("output");
  return status;
}

}  // namespace

int main(int argc, char** argv) {
  std::string command = argc > 1 ? argv[1] : "";
  if (command.empty() || command == "-h" || command == "--help" || command == "help") {
    std::fputs(kUsage, command.empty() ? stderr : stdout);
    return command.empty() ? 2 : 0;
  }
  try {
    if (command == "run") return run(argc - 2, argv + 2);
    if (command == "report" || command == "explain" || command == "export" || command == "evaluate")
      return analyze(command, argc - 2, argv + 2);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "heapwhy: %s\n", e.what());
    return 1;
  }
  return usage_error("unknown command " + command);
}
