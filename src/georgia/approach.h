#ifndef VALHALLA_GEORGIA_APPROACH_H_
#define VALHALLA_GEORGIA_APPROACH_H_

#include "graph.h"

#include <algorithm>
#include <deque>

namespace valhalla::georgia::detail {

// Each label is one physical lane choice before considering arrival time.
struct Approach {
  static constexpr auto unreachable = std::numeric_limits<int64_t>::max();
  Id component = none;
  Id group = none;
  Id same_lane = none;
  bool controlled : 1 = false;
  bool forced : 1 = false;
  bool uncertain : 1 = false;
  bool fork : 1 = false;
  bool pickup : 1 = false;
  bool full : 1 = false;
  std::array<uint8_t, 3> counts{};
  uint8_t leg = 0, visit_bit = 0;
  Id intersection = none;
  uint32_t distance_from = 0, distance_to = 0;
  int64_t from = unreachable;
  int64_t reserve = 0;
  int64_t to = unreachable;
  int64_t cheapest = unreachable;
  int64_t nominal = unreachable;
  int64_t bypass = unreachable;
  int64_t opening_limit = unreachable;
  int64_t deadline = unreachable;
  enum Phase : uint8_t { Outward, Connector, Inward, Bypass };
  struct Price {
    uint32_t earliest, weight;

    // Saturating a lower bound can only make an approach look earlier or cheaper.
    static uint32_t lower(int64_t ms) {
      return static_cast<uint32_t>(std::clamp<int64_t>(ms, 0, std::numeric_limits<uint32_t>::max()));
    }
    Price(int64_t start, int64_t cost) : earliest(lower(start)), weight(lower(cost)) {
    }
  };
  std::array<const Price*, 3> bounds{};
  std::span<const Price> prices(Phase phase) const {
    return {bounds[phase], counts[phase]};
  }
  std::array<int64_t, 3> finish = {unreachable, unreachable, unreachable};
  int64_t progress = unreachable;
  int64_t bound(int64_t elapsed, Phase& phase) const;

  bool advance(const Approach& next,
               int64_t ms,
               int64_t cost,
               int64_t travel,
               bool through,
               Phase phase,
               Phase& after) const;
};

struct ApproachLink {
  // Only exceptional speeds, calendars, traffic or preferences need a second set of costs.
  struct Timing {
    int64_t base_weight, opening;
    uint32_t fastest, reserved, crossing, closes;
  };
  Id from;
  Id to;
  uint32_t duration;
  uint32_t travel;
  Id movement;
  uint16_t lane_cost;
  bool through : 1;
  bool straight : 1;
  bool uturn : 1;
  bool gated : 1;
  const Timing* timing;
  int64_t weight() const {
    return (timing ? timing->base_weight : duration) + lane_cost;
  }
  int64_t opening() const {
    return gated ? timing->opening : 0;
  }
  uint32_t fastest() const {
    return timing ? timing->fastest : duration;
  }
  uint32_t reserved() const {
    return timing ? timing->reserved : duration;
  }
  uint32_t crossing() const {
    return timing ? timing->crossing : duration;
  }
  uint32_t closes() const {
    return timing ? timing->closes : none;
  }
};

// Blocks keep each phase contiguous without reallocating earlier rows.
using PriceBlocks = std::pmr::deque<std::pmr::vector<Approach::Price>>;

struct ArrivalPrices {
  explicit ArrivalPrices(const Budget& budget) : costs(&budget.memory) {
  }
  std::pmr::vector<std::pmr::vector<Approach::Price>> costs;
  int64_t floor = 0;
  int64_t price(Id id, int64_t elapsed) const;
  int64_t earliest(Id id) const {
    if (floor != Approach::unreachable)
      return 0;
    return costs[id].empty() ? Approach::unreachable : costs[id].back().earliest;
  }
};

struct ArrivalBounds {
  // Local searches can afford a separate reopening time and price curve at each lane.
  static constexpr size_t local_limit = 4096;

  explicit ArrivalBounds(const Budget& budget)
      : openings(&budget.memory), reserve_limit(&budget.memory), cost(budget), duration(budget) {
  }

  void observe(Id lane, int64_t reopening) {
    if (!reopening)
      return;
    last = std::max(last, reopening);
    if (lane < local_limit) {
      if (lane >= openings.size())
        openings.resize(lane + 1);
      openings[lane] = std::max(openings[lane], reopening);
    }
  }

  int64_t last = 0, last_stop = Approach::unreachable;
  std::pmr::vector<int64_t> openings, reserve_limit;
  ArrivalPrices cost, duration;
};

void bound_approaches(std::span<Approach> rows,
                      ArrivalBounds& arrivals,
                      bool appointment,
                      int64_t horizon,
                      std::pmr::deque<ApproachLink>& links,
                      PriceBlocks& prices,
                      const Budget& budget,
                      Stats& stats);
} // namespace valhalla::georgia::detail
#endif
