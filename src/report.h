// Text output of the command line tool.
#pragma once

#include <cstdio>
#include <string>

#include "graph.h"

namespace heapwhy {

struct Analysis {
  const CoreFile& core;
  DebugInfo& debug;
  const Heap& heap;
  Typing& typing;
  Graph& graph;
};

struct ReportOptions {
  size_t rows = 20;
};

void print_report(const Analysis& a, const ReportOptions& options, std::FILE* out);

// `query` is an address or part of a type name. Returns false if nothing matches.
bool print_explanation(const Analysis& a, const std::string& query, const ReportOptions& options, std::FILE* out);

void print_evaluation(const CoreFile& core, DebugInfo& debug, const Heap& heap, std::FILE* out);

std::string human_bytes(uint64_t bytes);

}  // namespace heapwhy
