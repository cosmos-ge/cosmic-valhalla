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
int64_t required_entry(const Graph& g,
                       const Query& q,
                       const Step& s,
                       int64_t earliest_finish,
                       int64_t reserve);
int64_t trip_bound(const Graph& g, const Query& q, const Budget& budget);
bool destination_conflict(const Graph& g, const Query& q, const Budget& budget, int64_t horizon);
} // namespace valhalla::georgia::detail
#endif
