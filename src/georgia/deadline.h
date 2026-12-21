#ifndef VALHALLA_GEORGIA_DEADLINE_H_
#define VALHALLA_GEORGIA_DEADLINE_H_
#include "graph.h"

namespace valhalla::georgia::detail {

// Lower bounds for trips with a binding appointment, ignoring calendar restrictions.
class DeadlineBounds {
public:
  DeadlineBounds(const Graph& g,
                 const Query& q,
                 const Budget& budget,
                 Stats& stats,
                 int64_t horizon,
                 bool with_traffic);

  bool reachable() const {
    return costs_.size() >= 2;
  }
  int64_t price(Id leg, Id entry, uint32_t offset, int64_t remaining) const;

private:
  struct Reverse;
  static constexpr int64_t scale = 16;
  static constexpr size_t passes = 8;
  std::array<int64_t, passes> slopes_{};
  static constexpr int64_t infinity = std::numeric_limits<int64_t>::max();

  int64_t get(size_t metric, Id leg, Id entry, uint32_t offset) const;
  size_t width_;
  Id legs_;
  std::pmr::vector<std::pmr::vector<int64_t>> costs_;
  std::pmr::map<std::pair<Id, Id>, std::array<int64_t, passes>> stops_;
};

} // namespace valhalla::georgia::detail
#endif
