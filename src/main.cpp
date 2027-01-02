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
  heapwhy report --json <core>           the same for other programs to read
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

options for report:
  --depth <n>        levels of the tree of owners (default 8)
  --min-share <p>    what keeps less than p percent of the heap alive gets no
                     line of its own in that tree (default 0.1)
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
  SummaryOptions summary_options;
  bool timing = false, json = false;
  std::vector<std::string> args;
  for (int i = 0; i < argc; ++i) {
    std::string arg = argv[i];
    if (arg == "--timing") {
      timing = true;
    } else if (arg == "--json") {
      json = true;
    } else if (arg == "--exe" || arg == "--sysroot" || arg == "--rows" || arg == "--depth" || arg == "--min-share") {
      if (i + 1 == argc) return usage_error(arg + " needs a value");
      std::string value = argv[++i];
      char* end = nullptr;
      if (arg == "--exe") debug_options.executable = value;
      if (arg == "--sysroot") debug_options.sysroot = value;
      if (arg == "--rows") report_options.rows = std::strtoul(value.c_str(), nullptr, 10);
      if (arg == "--depth") {
        unsigned long depth = std::strtoul(value.c_str(), &end, 10);
        if (*end || depth < 1 || depth > SummaryOptions::kMaxDepth)
          return usage_error("--depth takes a number from 1 to " + std::to_string(SummaryOptions::kMaxDepth));
        summary_options.max_depth = static_cast<uint32_t>(depth);
      }
      if (arg == "--min-share") {
        summary_options.min_percent = std::strtod(value.c_str(), &end);
        if (value.empty() || *end || !(summary_options.min_percent >= 0 && summary_options.min_percent <= 100))
          return usage_error("--min-share takes a number from 0 to 100");
      }
    } else if (arg.starts_with("--")) {
      return usage_error("unknown option " + arg);
    } else {
      args.push_back(arg);
    }
  }
  size_t expected = command == "report" || command == "evaluate" ? 1 : 2;
  if (args.size() != expected) return usage_error(command + " takes " + std::to_string(expected) + " argument(s)");
  if (json && command != "report") return usage_error("--json only works with report");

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
  for (const std::string& warning : debug.warnings()) std::fprintf(stderr, "heapwhy: warning: %s\n", warning.c_str());
  Heap heap = walk_glibc_heap(core, debug.module_ranges(), debug.code_ranges(), debug.instrumented());
  lap("heap");
  if (heap.blocks.empty()) {
    std::fprintf(stderr, "heapwhy: no glibc heap found in %s\n", args[0].c_str());
    return 1;
  }
  // The runtime marks every block. If most have no mark that holds, something
  // went wrong, and the result is as good as without the runtime at best.
  if (debug.instrumented() && heap.stats.tagged_blocks < heap.stats.live_blocks / 2)
    std::fprintf(stderr,
                 "heapwhy: warning: the program ran with libheapwhy_rt.so, but only %llu of %llu blocks have an "
                 "allocation site that makes sense; sizes and types are less exact for the others\n",
                 static_cast<unsigned long long>(heap.stats.tagged_blocks),
                 static_cast<unsigned long long>(heap.stats.live_blocks));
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
    Summary summary = summarize(analysis, summary_options);
    if (json) write_json(summary, stdout);
    else print_report(summary, report_options, stdout);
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
