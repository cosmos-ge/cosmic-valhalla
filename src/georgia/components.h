#ifndef VALHALLA_GEORGIA_COMPONENTS_H_
#define VALHALLA_GEORGIA_COMPONENTS_H_
#include "graph.h"

namespace valhalla::georgia::detail {

// Iterative Kosaraju traversal reports components in topological order.
template <class Neighbours, class Tick, class Emit>
void components(size_t size,
                const Neighbours& neighbours,
                const Tick& tick,
                const Emit& emit,
                size_t minimum = 0,
                std::pmr::memory_resource* memory = std::pmr::get_default_resource()) {
  std::pmr::vector<uint8_t> seen(size, memory);
  std::pmr::vector<Id> order(memory);
  order.reserve(size);
  std::pmr::vector<std::pair<Id, bool>> stack(memory);
  for (Id root = 0; root < size; ++root) {
    if (seen[root])
      continue;
    stack.emplace_back(root, false);
    while (!stack.empty()) {
      tick();
      auto [v, finish] = stack.back();
      stack.pop_back();
      if (finish) {
        order.push_back(v);
        continue;
      }
      if (seen[v])
        continue;
      seen[v] = 1;
      stack.emplace_back(v, true);
      neighbours(v, false, [&](Id next, int64_t) {
        tick();
        if (!seen[next])
          stack.emplace_back(next, false);
      });
    }
  }

  std::pmr::vector<Id> group(memory);
  while (order.size() > minimum) {
    tick();
    auto root = order.back();
    order.pop_back();
    if (!seen[root])
      continue;
    group.clear();
    group.push_back(root);
    seen[root] = 0;
    for (size_t i = 0; i < group.size(); ++i) {
      tick();
      neighbours(group[i], true, [&](Id next, int64_t) {
        tick();
        if (seen[next]) {
          seen[next] = 0;
          group.push_back(next);
        }
      });
    }
    if (group.size() > minimum && !emit(group))
      return;
  }
}
} // namespace valhalla::georgia::detail
#endif
