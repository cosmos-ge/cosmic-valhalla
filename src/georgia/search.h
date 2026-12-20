#ifndef VALHALLA_GEORGIA_SEARCH_H_
#define VALHALLA_GEORGIA_SEARCH_H_
#include "graph.h"
#include "hierarchy.h"

#include <functional>
#include <tuple>

namespace valhalla::georgia::detail {
class Tree {
public:
  IndexedSearch accelerator;
  void discard_live_search() {
    profile_.reset();
    queue_.clear();
  }
  Plan solve(const Graph& g, const Query& q, const Budget& budget, Stats& stats);

private:
  struct Label {
    Cost weight;
    Id move, exit;
    uint32_t epoch;
    bool settled;
  };
  using Key = std::tuple<Cost, Cost, Id>;
  void update(const Graph& g, const Step& s, Cost weight);
  void reanchor(const Graph& g, Id origin, const Budget& budget);
  void initialize(const Graph& g, const Query& q);
  Plan
  attempt(const Graph& g, const Query& q, const Budget& budget, Stats& stats, int64_t& conditional);
  Plan reverse(const Graph& g, const Query& q, const Budget& budget, Stats& stats);
  std::vector<Label> labels_;
  uint32_t epoch_ = 0;
  Id anchor_ = none;
  std::vector<Key> queue_;
  Position goal_;
  std::optional<Policy> profile_;
  bool traffic_conflict_ = false;
};
} // namespace valhalla::georgia::detail
#endif
