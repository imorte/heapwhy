// Export to the .heapsnapshot format of Chrome DevTools.
#pragma once

#include <string>

#include "graph.h"

namespace heapwhy {

// References that Graph decided to ignore are written as weak edges, so the
// retained sizes that DevTools computes on its own match ours.
void write_heapsnapshot(const Graph& graph, const Typing& typing, const std::string& path);

}  // namespace heapwhy
