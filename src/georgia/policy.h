#ifndef VALHALLA_GEORGIA_POLICY_H_
#define VALHALLA_GEORGIA_POLICY_H_
#include "graph.h"

namespace valhalla::georgia::detail {
struct Change {
  Id lane;
  uint32_t begin, end, latest;
};
using Changes = std::array<Change, max_lanes - 1>;

constexpr int64_t change_penalty(Mode mode) {
  return mode == Mode::Bus || mode == Mode::Truck ? 3000 : 1500;
}

int64_t minimum_weight(const Road& road, Mode mode);
int64_t motor_time(const Graph& g, const Road& road, Mode mode, uint32_t length);
bool eligible(const Lane& lane, const Policy& p);
bool allowed(const Graph& g, const Policy& p, Id lane);
bool permitted_turn(const Movement& move, const Policy& p, Id id);
bool change_plan(const Graph& g, const Policy& p, const Step& s, Changes* out);
std::optional<Step> evaluate(const Graph& g,
                             const Policy& policy,
                             Id entry,
                             Id exit,
                             uint32_t start,
                             uint32_t end,
                             Id movement = none,
                             uint32_t margin = 0);
bool open_at_departure(const Road& road, const Policy& policy, int64_t seconds);
bool open_at(const Graph& g,
             const Policy& p,
             const Step& step,
             int64_t arrival,
             int64_t horizon = 0,
             int64_t reserve = 0);
struct AccessWindow {
  int64_t last_opening = 0;
  int64_t deadline = std::numeric_limits<int64_t>::max();
};
void constrain_access(const Graph& g,
                      const Query& q,
                      const Step& s,
                      int64_t horizon,
                      AccessWindow& window);
int64_t required_entry(const Graph& g,
                       const Query& q,
                       const Step& s,
                       int64_t earliest_finish,
                       int64_t reserve);
int64_t trip_bound(const Graph& g, const Query& q, const Budget& budget, bool reserved = false);
int64_t destination_horizon(const Graph& g, const Query& q, int64_t cutoff, int64_t horizon);
bool destination_conflict(const Graph& g, const Query& q, const Budget& budget, int64_t horizon);

template <class Emit> void directions(const Graph& g, const Position& pos, const Emit& emit) {
  emit(Position{pos.road, pos.offset, pos.lane});
  if (pos.opposite != none)
    emit(Position{pos.opposite, g.roads[pos.road].length() - pos.offset});
}

template <class Emit>
void expand(const Graph& g,
            const Policy& policy,
            const Position& start,
            const Position& end,
            uint32_t margin,
            const Emit& emit) {
  auto& r = g.roads[start.road];
  for (Id entry = r.first; entry < r.limit; ++entry) {
    if (start.lane != none && start.lane != entry)
      continue;
    for (Id exit = r.first; exit < r.limit; ++exit) {
      if ((start.road == end.road || start.road == end.opposite) &&
          (end.lane == none || end.lane == exit)) {
        auto offset = start.road == end.road ? end.offset : r.length() - end.offset;
        if (auto s = evaluate(g, policy, entry, exit, start.offset, offset, none, margin))
          emit(*s);
      }
      for (Id m : g.lanes[exit].outgoing) {
        if (auto s = evaluate(g, policy, entry, exit, start.offset, r.length(), m, margin))
          emit(*s);
      }
    }
  }
}
} // namespace valhalla::georgia::detail
#endif
