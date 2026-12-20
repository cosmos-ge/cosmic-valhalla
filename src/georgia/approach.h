#ifndef VALHALLA_GEORGIA_APPROACH_H_
#define VALHALLA_GEORGIA_APPROACH_H_

#include "graph.h"

namespace valhalla::georgia::detail {

// Each label is one physical lane choice before considering arrival time.
struct Approach {
  static constexpr auto unreachable = std::numeric_limits<int64_t>::max();
  Id component = none;
  Id group = none;
  bool controlled = false;
  bool forced = false;
  bool separate_stop = false;
  bool fork = false;
  uint32_t leg = 0;
  uint32_t distance_from = 0, distance_to = 0;
  int64_t from = unreachable;
  int64_t to = unreachable;
  Id intersection = none;
  Id road = none;
  int64_t nominal = unreachable;
  int64_t bypass = unreachable;
  enum Phase : uint8_t { Outward, Connector, Inward, Bypass };
  struct Price {
    int64_t earliest, weight;
  };
  std::array<std::vector<Price>, 3> bounds;
  std::array<int64_t, 3> finish = {unreachable, unreachable, unreachable};
  int64_t progress = unreachable;
  int64_t bound(int64_t elapsed, Phase& phase) const;

  bool advance(const Approach& next, int64_t ms, bool through, Phase phase, Phase& after) const;
};

struct ApproachLink {
  Id from;
  Id to;
  int64_t weight;
  int64_t opening;
  uint32_t duration;
  uint32_t fastest;
  uint32_t reserved;
  uint32_t travel;
  Id movement;
  uint32_t crossing;
  uint16_t lane_cost;
  bool through;
  bool uturn;
};

void bound_approaches(std::span<Approach> rows,
                      std::span<ApproachLink> links,
                      const Budget& budget,
                      Stats& stats);
} // namespace valhalla::georgia::detail
#endif
