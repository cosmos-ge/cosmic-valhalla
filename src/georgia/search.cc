#include "search.h"
#include "approach.h"
#include "deadline.h"
#include "policy.h"
#include "traffic.h"

#include <algorithm>
#include <queue>
#include <set>
#include <tuple>
#include <unordered_set>
#include <utility>

namespace valhalla::georgia::detail {
namespace {
constexpr int64_t infinity = std::numeric_limits<int64_t>::max();
constexpr size_t probe_limit = 8192;
constexpr size_t prefix_limit = 4096;

// After a merge, earlier arrivals retain their offsets from the slowest lane.
using Offsets = std::vector<int64_t>;

bool converge(const Graph& g,
              const Query& q,
              const std::vector<Id>& lanes,
              Step& s,
              int64_t at,
              Offsets* offsets) {
  for (Id entry : lanes) {
    auto variant = evaluate(g, q.policy, entry, s.exit, s.start, s.end, s.move, s.margin);
    if (!variant || (at && !open_at(g, q.policy, *variant, at)))
      return false;
    s.weight = std::max(s.weight, variant->weight);
    s.time = std::max(s.time, variant->time);
    s.travel = std::max(s.travel, variant->travel);
    if (offsets)
      offsets->push_back(variant->time);
  }
  if (offsets) {
    std::sort(offsets->begin(), offsets->end());
    offsets->erase(std::unique(offsets->begin(), offsets->end()), offsets->end());
    offsets->pop_back();
    for (auto& delta : *offsets)
      delta -= s.time;
  }
  return true;
}

bool open_for_all(const Graph& g,
                  const Query& q,
                  const Step& s,
                  int64_t at,
                  std::span<const int64_t> offsets,
                  int64_t reserve = 0) {
  return open_at(g, q.policy, s, at, 0, reserve) &&
         std::all_of(offsets.begin(), offsets.end(),
                     [&](int64_t delta) { return open_at(g, q.policy, s, at + delta, 0, reserve); });
}

// Parallel approaches must share an instruction and sign until they merge.
bool parallel_step(const Graph& g,
                   const Query& q,
                   Step& step,
                   int64_t at,
                   const std::vector<Id>& lanes,
                   Options& options) {
  if (step.entry != step.exit)
    return false;
  for (Id entry : lanes) {
    Id edge = none;
    if (step.move != none) {
      const auto& chosen = g.moves[step.move];
      for (Id id : g.lanes[entry].outgoing) {
        const auto& m = g.moves[id];
        if (g.lanes[m.to].road == g.lanes[chosen.to].road && m.turn == chosen.turn &&
            m.rotation == chosen.rotation && m.sign == chosen.sign &&
            permitted_turn(m, q.policy, id) && allowed(g, q.policy, m.to)) {
          if (edge != none)
            return false;
          edge = id;
        }
      }
      if (edge == none || (entry == step.entry && edge != step.move))
        return false;
    } else if (q.locations[step.leg + 1].lane != none) {
      return false;
    }
    auto leg = evaluate(g, q.policy, entry, entry, step.start, step.end, edge, step.margin);
    if (!leg || (at && !open_at(g, q.policy, *leg, at)))
      return false;
    if (step.move == none && step.leg + 2 == q.locations.size()) {
      step.weight = std::max(step.weight, leg->weight);
      step.travel = std::max(step.travel, leg->travel);
      step.time = std::max(step.time, leg->time);
    } else if (leg->time != step.time || leg->weight != step.weight) {
      return false;
    }
    options.push_back({entry, entry, edge});
  }
  return true;
}

bool unchanged_suffix(const Graph& g, const Query& q, const Plan& plan, const Budget& budget) {
  // Starts already use the current snapshot, including possible-lane reachability.
  for (size_t i = std::max<size_t>(1, plan.options.size()); i < plan.steps.size(); ++i) {
    if (i % 64 == 0)
      budget.check();
    const auto& s = plan.steps[i];
    auto current = evaluate(g, q.policy, s.entry, s.exit, s.start, s.end, s.move);
    if (!current || current->time != s.time || current->weight != s.weight)
      return false;
  }
  return true;
}

struct State {
  Id entry;
  uint32_t offset, leg;
  Id timing = 0;
  uint16_t possible = 0;
  Approach::Phase phase = Approach::Outward;
  uint32_t margin = 0;
  int64_t instant = 0;
  Id history = none;
  Id reversal = none;
  Id gate = none;
  uint64_t traversed = 0;
  int64_t reserve = 0;
  bool operator==(const State&) const = default;
};
struct Hash {
  size_t operator()(const State& s) const {
    return (size_t(s.entry) * 23 + s.leg) * 65537 + s.offset + size_t(s.instant) * 179 +
           s.timing * 71 + s.possible * 997 + s.phase * 1871 + s.margin + size_t(s.history) * 43 +
           size_t(s.reversal) * 53 + size_t(s.gate) * 59 + size_t(s.traversed) * 131 +
           size_t(s.reserve) * 283;
  }
};
struct Node {
  State state;
  Id previous;
  int64_t elapsed;
  Step via;
  Id option = none;
  int64_t weight = 0;
};

bool finishes_here(const Graph& g, const Query& q, const State& state) {
  const auto& end = q.locations.back();
  if (state.leg + 2 != q.locations.size() || end.lane != none)
    return false;
  const auto road = g.lanes[state.entry].road;
  return (road == end.road && state.offset <= end.offset) ||
         (road == end.opposite && state.offset <= g.roads[road].length() - end.offset);
}

// Only a common exit resolves uncertainty about the current lane.
template <class Emit>
void expand_choices(const Graph& g,
                    const Query& q,
                    const Node& node,
                    bool clocked,
                    const Emit& emit,
                    bool earlier_merges = false) {
  auto entry = node.state.entry;
  auto leg = node.state.leg;
  const auto& r = g.roads[g.lanes[entry].road];
  std::vector<Id> lanes;
  if (node.state.possible) {
    for (Id id = r.first; id < r.limit; ++id)
      if (node.state.possible & bit(id - r.first))
        lanes.push_back(id);
  }
  Position pos{g.lanes[entry].road, node.state.offset, entry};
  auto at = clocked ? q.departure * 1000 + node.elapsed : 0;
  const auto& dest = q.locations[leg + 1];
  // Once every lane can arrive, driving beyond the destination cannot improve the route.
  const bool finish = finishes_here(g, q, node.state);
  expand(g, q.policy, pos, dest, node.state.margin, [&](Step s) {
    if (finish && s.move != none)
      return;
    s.leg = leg;
    if (lanes.empty()) {
      emit(s, Options{}, Offsets{}, 0);
      return;
    }
    Options options;
    auto staying = s;
    if (parallel_step(g, q, staying, at, lanes, options)) {
      uint16_t mask = 0;
      for (const auto& choice : options) {
        Id id = choice.movement == none ? choice.exit : g.moves[choice.movement].to;
        mask |= bit(id - g.roads[g.lanes[id].road].first);
      }
      emit(staying, std::move(options), Offsets{}, (mask & (mask - 1)) ? mask : 0);
    }
    // An earlier merge can take this exit without another lane change.
    if (earlier_merges && (node.state.possible & bit(s.exit - r.first)))
      return;
    Offsets earlier;
    if (converge(g, q, lanes, s, at, clocked ? &earlier : nullptr)) {
      options.clear();
      for (Id id : lanes)
        options.push_back({id, s.exit, s.move});
      emit(s, std::move(options), std::move(earlier), 0);
    }
  });
}

// Each possible merge ends a prefix and seeds the same two-ended search.
std::optional<Origins> sources(const Graph& g,
                               const Query& q,
                               const Budget& budget,
                               Stats& stats,
                               const IndexedSearch& index) {
  const auto& start = q.locations.front();
  Origins result(&budget.memory);
  if (q.possible_lanes.empty()) {
    directions(g, start, [&](const Position& pos) {
      expand(g, q.policy, pos, q.locations[1], q.origin_margin, [&](Step s) {
        result.seeds.push_back(result.prefixes.size());
        result.prefixes.push_back({cost_of(g, s), s});
      });
    });
    return result;
  }
  const auto& road = g.roads[start.road];
  uint16_t initial = 0;
  for (Id lane : q.possible_lanes)
    initial |= bit(lane - road.first);
  struct Item {
    Cost cost;
    Id prefix;
    uint16_t mask;
    bool earlier_merges;
    auto operator<=>(const Item&) const = default;
  };
  std::priority_queue<Item, std::pmr::vector<Item>, std::greater<Item>> pending(&budget.memory);
  pending.push({0, none, initial, false});
  std::pmr::vector<Item> parallel(&budget.memory);
  std::pmr::unordered_set<State, Hash> visited(&budget.memory);
  const auto* tree = q.locations.size() == 2 && index.has_tree(q.locations.back()) ? &index : nullptr;
  Cost best = infinity;
  while (!pending.empty()) {
    const auto item = pending.top();
    const auto cost = item.cost;
    const auto id = item.prefix;
    const auto mask = item.mask;
    if (cost >= best)
      break;
    pending.pop();
    State state{q.possible_lanes.front(), start.offset, 0, 0, mask};
    state.margin = q.origin_margin;
    if (id != none) {
      const auto& previous = result.prefixes[id].step;
      state = {g.moves[previous.move].to, 0, 0, 0, mask};
    }
    if (!visited.insert(state).second)
      continue;
    if (tree && id != none) {
      // The bounds share turns and an unresolved step, but not the lane hashes.
      const auto& current = g.roads[g.lanes[state.entry].road];
      Cost lower;
      for (Id lane = current.first; lane < current.limit; ++lane) {
        if (mask & bit(lane - current.first)) {
          auto suffix = tree->distance_to_goal(lane);
          suffix.tie -= suffix.tie % turn_order;
          lower = std::max(lower, suffix);
        }
      }
      if (lower == infinity || cost + lower + Cost{0, uncertain_order} >= best)
        continue;
    }
    budget.visit(stats);
    const Node node{state, id, 0, {}};
    auto enqueue = [&](Step s, Options options, const Offsets&, uint16_t possible) {
      Id next = result.prefixes.size();
      auto weight = cost + cost_of(g, s, true);
      result.prefixes.push_back({weight, s, id, std::move(options)});
      if (s.move != none && possible)
        parallel.push_back({weight, next, possible, item.earlier_merges});
      else {
        if (!tree && s.move == none)
          best = std::min(best, weight);
        if (tree) {
          Cost suffix = s.move == none ? Cost{} : tree->distance_to_goal(g.moves[s.move].to);
          if (suffix == infinity || weight + suffix >= best)
            return;
          best = weight + suffix;
          result.seeds.clear();
        }
        result.seeds.push_back(next);
      }
    };
    const auto first = result.seeds.size();
    parallel.clear();
    expand_choices(g, q, node, false, enqueue, item.earlier_merges);
    for (auto& next : parallel) {
      if (!tree && !next.earlier_merges) {
        const auto& options = result.prefixes[next.prefix].choices;
        auto merged = [&](const LaneOption& lane) {
          for (size_t i = first; i < result.seeds.size(); ++i) {
            const auto& seed = result.prefixes[result.seeds[i]];
            if (seed.step.move == lane.movement &&
                seed.weight.ms <= next.cost.ms + change_penalty(q.policy.mode))
              return true;
          }
          return false;
        };
        // The same parallel turns preserve the extra cost of every earlier merge.
        next.earlier_merges = std::all_of(options.begin(), options.end(), merged);
      }
      pending.push(next);
    }
    if (result.prefixes.size() > prefix_limit)
      return {};
  }
  return result;
}

// Each pickup lane can have a different cheapest continuation. Keep its full prefix cost.
std::optional<Plan> indexed_stops(const Graph& g,
                                  const Query& q,
                                  IndexedSearch& index,
                                  const Budget& budget,
                                  Stats& stats) {
  if (q.origin_margin) {
    // A stop on the approach supplies no new position fix.
    const auto& stop = q.locations[1];
    const auto& origin = q.locations.front();
    if (stop.road == origin.road || stop.road == origin.opposite || stop.opposite == origin.road ||
        (stop.opposite != none && stop.opposite == origin.opposite))
      return std::nullopt;
  }
  auto start = sources(g, q, budget, stats, index);
  if (!start)
    return std::nullopt;
  // An unresolved lane set can extend through a pickup. Only the joint search carries it.
  if (!q.possible_lanes.empty() && std::any_of(start->seeds.begin(), start->seeds.end(), [&](Id id) {
        return start->prefixes[id].step.move == none;
      }))
    return std::nullopt;
  Query leg = q;
  leg.reroute = false;
  leg.locations.resize(2);
  try {
    for (size_t i = 1; i + 1 < q.locations.size(); ++i) {
      const auto seeds = std::move(start->seeds);
      Origins onward(&budget.memory);
      directions(g, q.locations[i], [&](Position stop) {
        const auto& road = g.roads[stop.road];
        for (Id lane = road.first; lane < road.limit; ++lane) {
          if ((stop.lane != none && stop.lane != lane) || !allowed(g, q.policy, lane))
            continue;
          start->seeds.clear();
          for (auto seed : seeds) {
            const auto& step = start->prefixes[seed].step;
            if (step.move != none || step.exit == lane)
              start->seeds.push_back(seed);
          }
          if (start->seeds.empty())
            continue;
          leg.locations.back() = Position{stop.road, stop.offset, lane};
          auto path = index.solve(g, leg, *start, budget, stats);
          if (path.steps.empty())
            continue;
          if (onward.prefixes.size() + path.steps.size() > prefix_limit)
            throw IndexedPathLimit{};
          Id prev = none;
          Cost total;
          for (size_t n = 0; n < path.steps.size(); ++n) {
            if (n % 128 == 0)
              budget.check();
            const auto& step = path.steps[n];
            total = total + cost_of(g, step, n < path.options.size());
            onward.prefixes.push_back(
                {total, step, prev,
                 n < path.options.size() ? std::move(path.options[n]) : Options{}});
            prev = onward.prefixes.size() - 1;
          }
          expand(g, q.policy, leg.locations.back(), q.locations[i + 1], 0, [&](const Step& s) {
            if (onward.prefixes.size() >= prefix_limit)
              throw IndexedPathLimit{};
            onward.seeds.push_back(onward.prefixes.size());
            onward.prefixes.push_back({total + cost_of(g, s), s, prev});
          });
        }
      });
      if (onward.seeds.empty())
        return Plan{};
      *start = std::move(onward);
    }
  } catch (const IndexedPathLimit&) {
    // An uncompetitive pickup lane may be longer than the entire winning trip.
    return std::nullopt;
  }
  leg.locations.back() = q.locations.back();
  Plan result;
  try {
    result = index.solve(g, leg, *start, budget, stats);
  } catch (const IndexedPathLimit&) {
    if (index.matches(q.policy))
      throw;
    return std::nullopt;
  }
  Id current = 0;
  for (auto& step : result.steps) {
    step.leg = current;
    if (step.move == none)
      ++current;
  }
  return result;
}

int64_t optimistic(const Graph& g,
                   Id road,
                   uint32_t offset,
                   const Position& end,
                   const Policy* reserved = nullptr) {
  const auto& r = g.roads[road];
  auto lower = [&](Id target, uint32_t end_offset) {
    auto time = g.lower_bound(road, target) + int64_t(end_offset) * 36 / (10 * g.roads[target].speed);
    if (reserved) {
      // A stop partway along this road may have consumed some of its queue already.
      Step last{};
      last.road = target;
      last.end = end_offset;
      last.start = target == road && offset <= end_offset ? offset : 0;
      time += reserved->traffic->impact(last, reserved->mode).penalty;
    }
    return time;
  };
  int64_t bound = lower(end.road, end.offset);
  if (end.opposite != none)
    bound = std::min(bound, lower(end.opposite, g.roads[end.road].length() - end.offset));
  return std::max<int64_t>(0, bound - (int64_t(offset) * 36 + 10 * r.speed - 1) / (10 * r.speed));
}

// A stop may be reached from either side. The cheaper onward bound holds for both.
class TripBound {
public:
  TripBound(const Graph& graph, const Query& query, bool with_traffic)
      : g(graph), stops(query.locations), reserved(with_traffic ? &query.policy : nullptr) {
    if (stops.size() <= 2)
      return;
    remaining.resize(stops.size());
    for (size_t i = stops.size() - 2; i > 0; --i) {
      int64_t leg = infinity;
      directions(g, stops[i], [&](const Position& start) {
        leg = std::min(leg, optimistic(g, start.road, start.offset, stops[i + 1], reserved));
      });
      remaining[i] = remaining[i + 1] + leg;
    }
  }

  int64_t operator()(Id road, uint32_t offset, uint32_t leg) const {
    if (leg + 1 == stops.size())
      return 0;
    return optimistic(g, road, offset, stops[leg + 1], reserved) +
           (remaining.empty() ? 0 : remaining[leg + 1]);
  }

private:
  const Graph& g;
  std::span<const Position> stops;
  const Policy* reserved;
  std::vector<int64_t> remaining;
};

using Junction = std::pair<Point, int>;
using Watch = std::pmr::set<std::pair<uint32_t, Junction>>;

Junction junction(const Road& road) {
  return {road.shape.back(), road.end_level};
}

struct Visit {
  Id entry;
  uint16_t possible;
  uint32_t offset, margin;
  int64_t arrival, weight, reserve, spread;
};

// A loop can recover a missed change window but cannot wait out a ban.
bool redundant_lap(const Graph& g,
                   const Query& q,
                   const Visit& prior,
                   int64_t revisit,
                   int64_t weight,
                   const Step& next,
                   std::span<const LaneOption> choices) {
  auto [first, entries, offset, margin, arrival, cost, reserve, spread] = prior;
  const auto before = g.lanes[first].road;
  const bool different = before != next.road;
  if (different && next.move == none)
    return false;
  const auto distance = different ? g.roads[before].length() : next.end;
  const LaneOption single{next.entry, next.exit, next.move};
  if (choices.empty())
    choices = std::span(&single, 1);
  const auto finish = revisit + next.time;
  const auto& end = q.locations.back();
  const bool last = next.leg + 2 == q.locations.size() && end.lane == none;
  auto equivalent = [&](const LaneOption& option) {
    const auto direct =
        evaluate(g, q.policy, option.entry, option.exit, offset, distance, option.movement, margin);
    // A temporary turn ban and a later entry closure cannot justify circling.
    // A middle lane closed for the entire interval can force a different approach.
    if (!direct || arrival + direct->time > finish)
      return false;
    // A queue can close the direct lane change, even during the nominal search.
    const auto extra =
        q.policy.traffic ? q.policy.traffic->impact(*direct, q.policy.mode).penalty : 0;
    if (different) {
      if (cost + direct->weight > weight + next.weight ||
          !open_at(g, q.policy, *direct, arrival - spread, 0, reserve + extra + spread))
        return false;
    } else {
      if (!open_at(g, q.policy, *direct, arrival, finish - arrival + 1))
        return false;
      if (reserve + extra) {
        const auto start = q.departure * 1000;
        auto required =
            required_entry(g, q, *direct, arrival - start + direct->time + reserve + extra,
                           reserve + extra);
        if (start + required + direct->time > finish)
          return false;
      }
    }
    if (option.movement == none)
      return last || std::any_of(choices.begin(), choices.end(),
                                 [&](auto lane) { return lane.exit == option.exit; });
    const auto target = g.moves[option.movement].to;
    const auto road = g.lanes[target].road;
    if (road != g.lanes[g.moves[next.move].to].road)
      return false;
    uint32_t length = 0;
    if (std::none_of(choices.begin(), choices.end(),
                     [&](auto lane) { return g.moves[lane.movement].to == target; })) {
      if (different || !last || (road != end.road && road != end.opposite)) {
        // The earlier entrance must preserve every possible exit of the next section.
        const auto& section = g.roads[road];
        const auto& goal = q.locations[next.leg + 1];
        auto limit = section.length();
        if (road == goal.road)
          limit = goal.offset;
        else if (road == goal.opposite)
          limit -= goal.offset;
        if (next.margin)
          return false;
        for (Id exit = section.first; exit < section.limit; ++exit) {
          if (!g.lanes[exit].closed.empty())
            return false;
          for (const auto& choice : choices) {
            auto later = evaluate(g, q.policy, g.moves[choice.movement].to, exit, 0, limit);
            if (!later)
              continue;
            auto earlier = evaluate(g, q.policy, target, exit, 0, limit);
            if (!earlier || arrival + direct->time + earlier->time > finish + later->time ||
                cost + direct->weight + earlier->weight > weight + next.weight + later->weight)
              return false;
          }
        }
        return true;
      }
      length = road == end.road ? end.offset : g.roads[road].length() - end.offset;
    }
    const auto onward = evaluate(g, q.policy, target, target, 0, length);
    const auto crossing = arrival + direct->time;
    return onward && open_at(g, q.policy, *onward, crossing, finish - crossing + 1);
  };

  State origin{first, offset, next.leg};
  origin.possible = entries;
  origin.margin = margin;
  if (next.move != none && distance - offset + next.margin < margin)
    return false;
  // With a known entry we only need to evaluate turns into the same outgoing road.
  if (!entries && next.move != none) {
    if (finishes_here(g, q, origin))
      return false;
    const auto& road = g.roads[before];
    const auto target = g.lanes[g.moves[next.move].to].road;
    for (Id exit = road.first; exit < road.limit; ++exit) {
      for (Id m : g.lanes[exit].outgoing) {
        if (g.lanes[g.moves[m].to].road == target && equivalent({first, exit, m}))
          return true;
      }
    }
    return false;
  }

  // A driver with an unknown lane needs a single instruction valid from every approach.
  bool reachable = false;
  expand_choices(g, q, {origin, none, 0, {}}, false,
                 [&](const Step& s, const Options& options, const Offsets&, uint16_t) {
                   if (reachable || (s.move == none) != (next.move == none) || s.end != distance)
                     return;
                   reachable = options.empty()
                                   ? equivalent({s.entry, s.exit, s.move})
                                   : std::all_of(options.begin(), options.end(), equivalent);
                 });
  return reachable;
}

// A single open street to the same exit makes a circuit unnecessary.
bool shorter_crossing(const Graph& g,
                      const Query& q,
                      const Visit& prior,
                      int64_t at,
                      int64_t weight,
                      const Step& next,
                      std::span<const LaneOption> choices) {
  if (next.move == none || next.margin)
    return false;
  auto lane = g.moves[next.move].to;
  for (const auto& choice : choices)
    if (g.moves[choice.movement].to != lane)
      return false;
  const auto& approach = g.roads[g.lanes[prior.entry].road];
  if (junction(approach) == junction(g.roads[next.road]))
    return false;
  auto reserve = [&](const Step& s) {
    return q.policy.traffic ? q.policy.traffic->impact(s, q.policy.mode).penalty : 0;
  };
  for (auto id : g.lanes[lane].incoming) {
    Id via = g.lanes[g.moves[id].from].road;
    const auto& road = g.roads[via];
    if (via == next.road || via == g.lanes[prior.entry].road ||
        road.shape.front() != approach.shape.back() || road.level != approach.end_level)
      continue;
    auto connects = [&](const LaneOption& choice) {
      auto entry = g.moves[choice.movement].to;
      auto first = evaluate(g, q.policy, choice.entry, choice.exit, prior.offset, approach.length(),
                            choice.movement, prior.margin);
      if (!first || prior.offset + prior.margin > first->end)
        return false;
      auto second = evaluate(g, q.policy, entry, g.moves[id].from, 0, road.length(), id);
      if (!second || prior.arrival + first->time + second->time >= at + next.time ||
          prior.weight + first->weight + second->weight > weight + next.weight)
        return false;
      auto start = prior.arrival - prior.spread;
      auto slack = prior.reserve + prior.spread + reserve(*first);
      const auto arrival = start + first->time + second->time;
      const auto onward = evaluate(g, q.policy, lane, lane, 0, 0);
      return onward && open_at(g, q.policy, *first, start, 0, slack) &&
             open_at(g, q.policy, *second, start + first->time, 0, slack + reserve(*second)) &&
             open_at(g, q.policy, *onward, arrival, 0,
                     std::max(slack + reserve(*second), at + next.time - arrival));
    };
    State origin{prior.entry, prior.offset, next.leg};
    origin.possible = prior.possible;
    origin.margin = prior.margin;
    bool found = false;
    expand_choices(g, q, {origin, none, 0, {}}, false,
                   [&](const Step& s, const Options& variants, const Offsets&, uint16_t) {
                     if (found || s.move == none || g.lanes[g.moves[s.move].to].road != via)
                       return;
                     found = variants.empty()
                                 ? connects({s.entry, s.exit, s.move})
                                 : std::all_of(variants.begin(), variants.end(), connects);
                   });
    if (found)
      return true;
  }
  return false;
}

bool valid_at(const Graph& g,
              const Query& q,
              const Plan& plan,
              const Budget& budget,
              Watch* conflicts = nullptr,
              bool check_laps = true,
              bool with_traffic = false) {
  int64_t at = q.departure * 1000, reserve = 0, weight = 0, delay = 0;
  Offsets offsets;
  std::pmr::multimap<Junction, Visit> history(&budget.memory);
  bool legal = true;
  const Visit* turnaround = nullptr;
  const Visit* previous = nullptr;
  for (size_t i = 0; i < plan.steps.size(); ++i) {
    if (i % 128 == 0)
      budget.check();
    const auto& s = plan.steps[i];
    if (check_laps) {
      if (i && plan.steps[i - 1].leg != s.leg) {
        history.clear();
        turnaround = previous = nullptr;
      }
      // A detour must also pass the no-wait check before it bounds a search.
      auto key = junction(g.roads[s.road]);
      auto [first, end] = history.equal_range(key);
      std::span<const LaneOption> choices;
      uint16_t entries = 0;
      if (i < plan.options.size()) {
        choices = plan.options[i];
        for (auto lane : choices)
          entries |= bit(lane.entry - g.roads[s.road].first);
      }
      for (; first != end; ++first) {
        if (redundant_lap(g, q, first->second, at, weight, s, choices)) {
          if (!conflicts)
            return false;
          conflicts->emplace(s.leg, key);
          legal = false;
          break;
        }
      }
      if (turnaround && shorter_crossing(g, q, *turnaround, at, weight, s, choices)) {
        if (!conflicts)
          return false;
        conflicts->emplace(s.leg, junction(g.roads[g.lanes[turnaround->entry].road]));
        legal = false;
      }
      if (s.move != none && g.moves[s.move].turn == Turn::Uturn) {
        const auto& back = g.roads[g.lanes[g.moves[s.move].to].road];
        turnaround = previous && junction(g.roads[g.lanes[previous->entry].road]) == junction(back)
                         ? previous
                         : nullptr;
      }
      auto spread = offsets.empty() ? 0 : -*std::min_element(offsets.begin(), offsets.end());
      previous =
          &history
               .emplace(key, Visit{s.entry, entries, s.start, s.margin, at, weight, delay, spread})
               ->second;
      weight += s.weight;
    }
    if ((check_laps || with_traffic) && q.policy.traffic)
      delay += q.policy.traffic->impact(s, q.policy.mode).penalty;
    reserve = with_traffic ? delay : 0;
    if (i < plan.options.size()) {
      for (auto option : plan.options[i]) {
        auto variant = evaluate(g, q.policy, option.entry, option.exit, s.start, s.end,
                                option.movement, s.margin);
        if (!variant || !open_at(g, q.policy, *variant, at, 0, reserve))
          return false;
        if (variant->time != s.time)
          offsets.push_back(variant->time - s.time);
      }
    } else if (!open_for_all(g, q, s, at, offsets, reserve)) {
      return false;
    }
    at += s.time;
  }
  return legal && (!q.arrival_limit || at + reserve - q.departure * 1000 < q.arrival_limit) &&
         (!reserve || at + reserve < g.valid_until * 1000);
}

enum class Schedule : uint8_t { Ignore, Departure, Continuous, Fixed, Earliest, Deadline, Clock };

template <class Emit> void start_states(const Graph& g, const Query& q, const Emit& emit) {
  directions(g, q.locations.front(), [&](const Position& start) {
    const auto& r = g.roads[start.road];
    uint16_t mask = 0;
    for (Id lane : q.possible_lanes)
      mask |= bit(lane - r.first);
    for (Id entry = r.first; entry < r.limit; ++entry) {
      if (mask && entry != q.possible_lanes.front())
        continue;
      if (start.lane == none || start.lane == entry) {
        State origin{entry, start.offset, 0, 0, mask};
        origin.margin = q.origin_margin;
        emit(origin);
      }
    }
  });
}

State successor(const Graph& g, const Step& s, uint16_t mask) {
  State next;
  if (s.move == none) {
    next = {s.exit, s.end, s.leg + 1};
  } else {
    next = {g.moves[s.move].to, 0, s.leg};
  }
  next.possible = mask;
  // Passing a stop on this road supplies no new position fix.
  if (s.move == none)
    next.margin = s.margin;
  else if (s.end - s.start < s.margin)
    next.margin = s.margin - (s.end - s.start);
  return next;
}

struct EntryWindow {
  int64_t opening;
  int64_t fastest;
};

// The last possible exit belongs to one lane. Check each shorter crossing at its own time.
EntryWindow entry_window(const Graph& g,
                         const Query& q,
                         const Step& s,
                         const Options& choices,
                         int64_t arrival,
                         int64_t reserve,
                         AccessWindow* window = nullptr,
                         int64_t horizon = 0) {
  auto fastest = s.time;
  if (window && choices.empty())
    constrain_access(g, q, s, horizon, *window);
  auto end = arrival + s.time + reserve;
  int64_t opening = choices.empty() ? required_entry(g, q, s, end, reserve) : 0;
  for (auto option : choices) {
    auto variant =
        evaluate(g, q.policy, option.entry, option.exit, s.start, s.end, option.movement, s.margin);
    if (!variant)
      throw Error("invalid_plan");
    if (window)
      constrain_access(g, q, *variant, horizon, *window);
    fastest = std::min(fastest, variant->time);
    opening =
        std::max(opening, required_entry(g, q, *variant, end - s.time + variant->time, reserve));
  }
  return {opening, fastest};
}

bool continues(const Graph& g, const Policy& p, Id entry, Id exit, Id movement) {
  if (movement == none)
    return true;
  if (entry != exit) {
    auto target = g.moves[movement].to;
    for (auto id : g.lanes[entry].outgoing) {
      const auto& other = g.moves[id];
      if (g.lanes[other.to].road != g.lanes[target].road || !permitted_turn(other, p, id) ||
          !allowed(g, p, other.to))
        continue;
      // The current lane may lead into a turn pocket on the next block.
      if (other.to == target || std::any_of(g.lanes[other.to].outgoing.begin(),
                                            g.lanes[other.to].outgoing.end(), [&](Id next) {
                                              return g.moves[next].turn == Turn::Through &&
                                                     permitted_turn(g.moves[next], p, next) &&
                                                     allowed(g, p, g.moves[next].to);
                                            }))
        return false;
    }
  }
  auto turn = g.moves[movement].turn;
  return turn == Turn::Through || turn == Turn::SlightLeft || turn == Turn::SlightRight ||
         (turn != Turn::Uturn && g.lanes[exit].outgoing.size() == 1);
}

// Share full-section timing only when every entry can reach every exit at the same speed.
bool interchangeable(const Graph& g, const Policy& policy, const Road& r) {
  if (r.limit == r.first + 1 || !r.closed.empty())
    return false;
  for (Id id = r.first; id < r.limit; ++id) {
    const auto& lane = g.lanes[id];
    if (!lane.closed.empty() || lane.speed != g.lanes[r.first].speed)
      return false;
    for (Id m : lane.outgoing)
      if (!g.moves[m].closed.empty())
        return false;
  }
  return evaluate(g, policy, r.first, r.limit - 1, 0, r.length()) &&
         evaluate(g, policy, r.limit - 1, r.first, 0, r.length());
}

// An optional move into a slower lane must not increase the detour allowance.
int64_t approach_travel(const Graph& g, const Policy& policy, const State& state, bool origin) {
  const auto& r = g.roads[g.lanes[state.entry].road];
  if (r.limit - r.first == 1)
    return infinity;
  auto best = infinity;
  for (Id lane = r.first; lane < r.limit; ++lane) {
    if (origin && !state.possible && lane != state.entry)
      continue;
    auto straight = evaluate(g, policy, lane, lane, state.offset, r.length());
    if (straight)
      best = std::min(best, straight->travel);
  }
  return best;
}

struct Approaches {
  std::pmr::unordered_map<State, Id, Hash> ids;
  std::pmr::vector<Id> full;
  std::pmr::vector<Approach> rows;
  size_t lanes;
  size_t legs;
  ArrivalBounds arrivals;

  Approaches(const Graph& g, const Query& q, const Budget& budget)
      : ids(&budget.memory), full(g.lanes.size() * (q.locations.size() - 1), none, &budget.memory),
        rows(&budget.memory), lanes(g.lanes.size()), legs(q.locations.size() - 1), arrivals(budget) {
  }

  static bool direct(const State& state) {
    return !state.offset && !state.possible && !state.margin;
  }

  Id add(const State& state) {
    if (state.leg == legs)
      return 0;
    if (!direct(state))
      return ids.try_emplace(state, rows.size()).first->second;
    auto& id = full[state.leg * lanes + state.entry];
    if (id == none)
      id = rows.size();
    return id;
  }

  Id index(const State& state) const {
    if (state.leg == legs)
      return 0;
    if (direct(state))
      return full[state.leg * lanes + state.entry];
    State place{state.entry, state.offset, state.leg};
    place.possible = state.possible;
    place.margin = state.margin;
    auto it = ids.find(place);
    return it == ids.end() ? none : it->second;
  }
};

// Prices and clocks differ. Only movement time contributes to reaching an opening.
std::optional<Approaches> approaches(const Graph& g,
                                     const Query& q,
                                     const Budget& budget,
                                     Stats& stats,
                                     bool with_traffic,
                                     int64_t horizon,
                                     PriceBlocks& prices,
                                     int64_t trip_limit,
                                     bool local) {
  const TripBound lower(g, q, with_traffic);
  bool truncated = false;
  const auto extent = local ? horizon : trip_limit;
  Approaches result(g, q, budget);
  auto& rows = result.rows;
  rows.emplace_back();
  std::pmr::deque<ApproachLink> links(&budget.memory);
  std::pmr::deque<ApproachLink::Timing> times(&budget.memory);
  {
    std::pmr::deque<State> states(1, &budget.memory);
    std::pmr::vector<Id> leaders(g.roads.size() * result.legs, none, &budget.memory);
    std::pmr::vector<std::pair<Id, Id>> ranges(&budget.memory);
    auto group = [&](const State& state, Id id) {
      if (!result.direct(state))
        return none;
      Id road = g.lanes[state.entry].road;
      auto& leader = leaders[state.leg * g.roads.size() + road];
      const auto& end = q.locations[state.leg + 1];
      if (leader == none)
        leader =
            road != end.road && road != end.opposite && interchangeable(g, q.policy, g.roads[road])
                ? id
                : 0;
      return leader ? leader : none;
    };

    using Label = std::pair<int64_t, Id>;
    std::priority_queue<Label, std::pmr::vector<Label>, std::greater<Label>> pending(&budget.memory);
    auto discover = [&](const State& next, int64_t ms, int64_t reserve = 0) {
      Id v = result.add(next);
      if (v == rows.size()) {
        if (v == rows.capacity() && v < result.full.size() && 2 * v >= result.full.size()) {
          rows.reserve(result.full.size() + std::min<size_t>(v, 4096));
        }
        rows.emplace_back();
        states.push_back(next);
      }
      if (ms < rows[v].from) {
        rows[v].from = ms;
        rows[v].reserve = reserve;
        if (v)
          pending.emplace(ms, v);
      }
      return v;
    };
    start_states(g, q, [&](State start) { rows[discover(start, 0)].nominal = 0; });
    size_t work = 0;
    while (!pending.empty()) {
      if (++work % 256 == 0)
        budget.check();
      auto [ms, u] = pending.top();
      pending.pop();
      if (rows[u].from != ms)
        continue;
      rows[u].group = group(states[u], u);
      if (rows[u].group != none && rows[u].group != u)
        continue;
      Id first = links.size();
      budget.visit(stats);
      Node node{states[u], none, ms, {}};
      auto reference = approach_travel(g, q.policy, node.state, ms == 0);
      expand_choices(g, q, node, false,
                     [&](const Step& s, const Options& choices, const Offsets&, uint16_t mask) {
                       if (++work % 256 == 0)
                         budget.check();
                       auto reserve =
                           with_traffic ? q.policy.traffic->impact(s, q.policy.mode).penalty : 0;
                       auto end = ms + s.time + reserve;
                       const auto remaining =
                           s.move == none ? 0 : lower(g.lanes[g.moves[s.move].to].road, 0, s.leg);
                       if (end + remaining >= extent) {
                         truncated = true;
                         return;
                       }
                       AccessWindow window;
                       auto [opening, fastest] =
                           entry_window(g, q, s, choices, ms, reserve, &window, horizon);
                       // Even immediate access after reopening must leave time to reach the stop.
                       if (opening + s.time + reserve + remaining >= extent) {
                         truncated = true;
                         return;
                       }
                       result.arrivals.observe(u, window.last_opening);
                       auto v =
                           discover(successor(g, s, mask), std::max(ms, opening) + s.time + reserve,
                                    rows[u].reserve + reserve);
                       rows[v].nominal = std::min(rows[v].nominal, rows[u].nominal + fastest);
                       if (s.time + reserve > std::numeric_limits<uint32_t>::max())
                         throw Error("search_limit");
                       auto travel = std::min(s.travel, reference);
                       auto crossing = std::min(fastest, travel + s.time - s.travel);
                       auto change = static_cast<uint16_t>(std::abs(int(s.exit) - int(s.entry)) *
                                                           change_penalty(q.policy.mode));
                       ApproachLink::Timing* timing = nullptr;
                       if (s.weight - change != s.time || reserve || fastest != s.time ||
                           crossing != s.time || opening || window.deadline < none) {
                         timing = &times.emplace_back(
                             ApproachLink::Timing{s.weight - change, opening, uint32_t(fastest),
                                                  uint32_t(s.time + reserve), uint32_t(crossing),
                                                  uint32_t(std::clamp<int64_t>(window.deadline, 0,
                                                                               none))});
                       }
                       links.push_back({u, v, uint32_t(s.time), uint32_t(travel), s.move, change,
                                        continues(g, q.policy, choices.empty() ? s.entry : s.exit,
                                                  s.exit, s.move),
                                        continues(g, q.policy, s.exit, s.exit, s.move),
                                        s.move != none && g.moves[s.move].turn == Turn::Uturn,
                                        opening != 0, timing});
                     });
      if (rows[u].group == u) {
        if (u >= ranges.size())
          ranges.resize(u + 1);
        ranges[u] = {first, links.size()};
      }
    }
    // Restore lane-specific prices and turn choices before computing the bounds.
    static_assert((max_lanes - 1) * 3000 <= std::numeric_limits<uint16_t>::max());
    for (Id u = 1; u < rows.size(); ++u) {
      auto leader = rows[u].group;
      if (leader == none || u == leader)
        continue;
      const auto [begin, end] = ranges[leader];
      for (Id i = begin; i < end; ++i) {
        if (++work % 256 == 0)
          budget.check();
        auto copy = links[i];
        auto move = copy.movement;
        auto exit = g.moves[move].from;
        auto entry = states[u].entry;
        auto next = g.lanes[g.moves[move].to].road;
        if (rows[u].from + copy.reserved() + lower(next, 0, states[u].leg) >= extent) {
          rows[u].group = none;
          truncated = true;
          continue;
        }
        copy.from = u;
        copy.lane_cost = std::abs(int(entry) - int(exit)) * change_penalty(q.policy.mode);
        copy.through = continues(g, q.policy, entry, exit, move);
        links.push_back(copy);
      }
    }
    // Only a reopening can make the topology beyond the appointment relevant to a detour.
    if (rows[0].from >= horizon)
      return result;
    if (truncated && extent < trip_limit && result.arrivals.last)
      return std::nullopt;
    std::vector<Point> stops;
    stops.reserve(q.locations.size());
    for (const auto& p : q.locations)
      stops.push_back(at(g.roads[p.road], p.offset));
    std::pmr::map<std::tuple<Point, int, uint32_t>, Id> junctions(&budget.memory);
    for (Id id = 1; id < states.size(); ++id) {
      if (id % 256 == 0)
        budget.check();
      const auto& place = states[id];
      rows[id].leg = place.leg;
      rows[id].uncertain = place.possible != 0;
      rows[id].full = Approaches::direct(place);
      if (place.possible) {
        auto known = place;
        known.possible = 0;
        auto peer = result.index(known);
        if (peer != none) {
          rows[id].same_lane = rows[peer].same_lane == none ? peer : rows[peer].same_lane;
          rows[peer].same_lane = id;
        }
      }
      auto& road = g.roads[g.lanes[place.entry].road];
      const auto point = at(road, place.offset);
      rows[id].distance_from = distance(point, stops[place.leg]);
      rows[id].distance_to = distance(point, stops[place.leg + 1]);
      if (place.offset)
        continue;
      auto key = std::tuple{road.shape.front(), road.level, place.leg};
      rows[id].intersection = junctions.try_emplace(key, id).first->second;
    }
  }
  bound_approaches(rows, result.arrivals, q.arrival_limit != 0, horizon, links, prices, budget,
                   stats);
  return result;
}

// A settled label is immutable because later labels may already refer to it as a parent.
class ForwardQueue {
public:
  ForwardQueue(const Graph& g,
               const Query& q,
               Schedule schedule,
               const Budget& budget,
               const Approaches* windows,
               bool track)
      : lanes(g.lanes.size()), legs(q.locations.size() - 1), windows(windows),
        clocked(schedule == Schedule::Clock), deadline(schedule == Schedule::Deadline),
        tracking(track), pending(&budget.memory), labels(&budget.memory), special(&budget.memory),
        options(&budget.memory), ids(&budget.memory), clocks(&budget.memory),
        earliest(&budget.memory), pages(&budget.memory), offsets(&budget.memory),
        arrivals(1, &budget.memory) {
    if (!clocked && !deadline)
      pages.resize((lanes * legs + page_size - 1) / page_size);
  }

  bool empty() const {
    return pending.empty();
  }
  size_t size() const {
    return labels.size();
  }

  Id timing(const Offsets& earlier) {
    auto [same, added] =
        offsets.try_emplace(std::pmr::vector<int64_t>(earlier.begin(), earlier.end(),
                                                      offsets.get_allocator().resource()),
                            arrivals.size());
    if (added)
      arrivals.emplace_back(same->first);
    return same->second;
  }

  std::span<const int64_t> times(Id id) const {
    return arrivals[id];
  }

  void push(Node node, Cost weight, Cost estimate, const Options& choices = {}) {
    auto& state = node.state;
    if (monotone(node)) {
      state.instant = 0;
      // After the final reopening an earlier, no-costlier arrival has every later option.
      state.traversed = 0;
      state.gate = none;
      auto found = earliest.find(state);
      if (found != earliest.end() && node.elapsed >= found->second.time &&
          weight >= found->second.weight)
        return;
      state.instant = node.elapsed;
    }
    const bool simple = clocked && Approaches::direct(state) && !state.timing &&
                        state.history == none && state.reversal == none && state.gate == none;
    auto& id = simple ? clocks
                            .try_emplace(ClockKey{state.instant, state.reserve, state.traversed,
                                                  state.entry, 4 * state.leg + state.phase},
                                         none)
                            .first->second
                      : locate(state);
    if (id != none && labels[id].weight <= weight)
      return;
    // A compressed time bound can be inconsistent. Reopen without changing an earlier parent chain.
    if (id == none || labels[id].slot == none) {
      id = labels.size();
      labels.emplace_back();
    }
    auto& label = labels[id];
    label.weight = weight;
    label.elapsed = node.elapsed;
    label.previous = node.previous;
    label.lane = state.entry;
    label.leg = state.leg;
    label.phase = state.phase;
    label.reserve = state.reserve;
    label.traversed = state.traversed;
    // Re-evaluate only whole, observed traversals along the winning path.
    if (node.previous != none && (!clocked || (simple && !tracking)) && node.via.move != none &&
        !node.via.start && !node.via.margin && choices.empty()) {
      label.move = node.via.move;
    } else {
      label.move = none;
      if (label.detail == none) {
        label.detail = special.size();
        special.emplace_back();
      }
      auto& detail = special[label.detail];
      if (!choices.empty()) {
        node.option = detail.option;
        if (node.option == none) {
          node.option = options.size();
          options.emplace_back();
        }
        options[node.option].assign(choices.begin(), choices.end());
      }
      detail = node;
    }
    pending.improve(labels, id, estimate, serial++);
  }

  struct Item {
    Id id;
    Node node;
    Cost weight;
  };
  std::optional<Item> pop() {
    auto [estimate, negative, order, id] = pending.pop(labels);
    const auto& label = labels[id];
    Node node = label.move == none
                    ? special[label.detail]
                    : Node{{label.lane, 0, label.leg}, label.previous, label.elapsed, {}};
    if (clocked && label.move != none) {
      node.state.reserve = label.reserve;
      node.state.traversed = label.traversed;
      node.state.phase = label.phase;
      node.state.instant = label.elapsed;
      node.weight = label.weight.ms;
    }
    if (monotone(node)) {
      node.state.instant = 0;
      auto [it, added] = earliest.try_emplace(node.state, Arrival{node.elapsed, label.weight});
      if (!added && node.elapsed >= it->second.time && label.weight >= it->second.weight)
        return std::nullopt;
      if (node.elapsed <= it->second.time)
        it->second = {node.elapsed, label.weight};
    }
    return Item{id, node, -negative};
  }

  std::pair<Id, Id> gate(Id id) const {
    const auto& label = labels[id];
    return {label.lane, label.move == none ? history(id).state.gate : none};
  }

  const Node& history(Id id) const {
    return special[labels[id].detail];
  }

  Plan recover(const Graph& g, const Query& q, Id id, const Budget& budget) const {
    Plan plan;
    while (labels[id].previous != none) {
      if (plan.steps.size() >= max_steps)
        throw Error("route_limit");
      if (plan.steps.size() % 128 == 0)
        budget.check();
      const auto& label = labels[id];
      if (label.move == none) {
        const auto& node = special[label.detail];
        plan.steps.push_back(node.via);
        if (node.option != none) {
          const auto& set = options[node.option];
          plan.options.emplace_back(set.begin(), set.end());
        }
      } else {
        auto entry = labels[label.previous].lane;
        auto exit = g.moves[label.move].from;
        auto end = g.roads[g.lanes[entry].road].length();
        auto step = evaluate(g, q.policy, entry, exit, 0, end, label.move);
        if (!step)
          throw Error("invalid_plan");
        step->leg = label.leg;
        plan.steps.push_back(*step);
      }
      id = label.previous;
    }
    std::reverse(plan.steps.begin(), plan.steps.end());
    std::reverse(plan.options.begin(), plan.options.end());
    return plan;
  }

private:
  struct Arrival {
    int64_t time;
    Cost weight;
  };
  bool monotone(const Node& node) const {
    if (!clocked)
      return deadline;
    // Every possible arrival must be past the last reopening, including the fastest lane.
    const auto earlier = times(node.state.timing);
    const auto first = node.elapsed + (earlier.empty() ? 0 : earlier.front());
    const auto& bounds = windows->arrivals;
    return first >= bounds.last ||
           (!bounds.openings.empty() && first >= bounds.openings[windows->index(node.state)]);
  }

  // Most arrivals at a full lane differ only by clock, queue, leg and approach phase.
  struct ClockKey {
    int64_t time, reserve;
    uint64_t traversed;
    Id lane, stage;
    bool operator==(const ClockKey&) const = default;
  };
  struct ClockHash {
    size_t operator()(const ClockKey& key) const noexcept {
      return size_t(key.lane) * 65537 + size_t(key.time) * 179 + size_t(key.reserve) * 283 +
             size_t(key.traversed ^ (key.traversed >> 32)) * 131 + key.stage;
    }
  };
  struct Label {
    Cost weight;
    int64_t elapsed = 0, reserve = 0;
    uint64_t traversed = 0;
    Id previous, lane, move;
    Id detail = none, slot = none;
    uint8_t leg;
    Approach::Phase phase;
  };

  // Only allocate lane IDs in parts of each leg that the search actually reaches.
  Id& locate(const State& state) {
    if (!pages.empty() && state.leg < legs && Approaches::direct(state)) {
      const auto index = state.leg * lanes + state.entry;
      auto& page = pages[index / page_size];
      if (page.empty())
        page.assign(page_size, none);
      return page[index % page_size];
    }
    return ids.try_emplace(state, none).first->second;
  }

  static constexpr size_t page_size = 512;
  size_t lanes, legs;
  const Approaches* windows;
  bool clocked, deadline, tracking;
  Id serial = 0;
  LaneQueue pending;
  std::pmr::deque<Label> labels;
  std::pmr::deque<Node> special;
  std::pmr::deque<std::pmr::vector<LaneOption>> options;
  std::pmr::unordered_map<State, Id, Hash> ids;
  std::pmr::unordered_map<ClockKey, Id, ClockHash> clocks;
  std::pmr::unordered_map<State, Arrival, Hash> earliest;
  std::pmr::vector<std::pmr::vector<Id>> pages;
  std::pmr::map<std::pmr::vector<int64_t>, Id> offsets;
  std::pmr::vector<std::span<const int64_t>> arrivals;
};

struct Repair {
  const IndexedSearch& index;
  bool capped = false;
};

Visit visit_of(const Node& node, const Query& q, const ForwardQueue& queue) {
  const auto& s = node.state;
  const auto times = queue.times(s.timing);
  return {s.entry,
          s.possible,
          s.offset,
          s.margin,
          q.departure * 1000 + node.elapsed,
          node.weight,
          s.reserve,
          times.empty() ? 0 : -times.front()};
}

// A cut lists exits that would all require a redundant return to a previous junction.
struct StopCuts {
  // A cut before a pickup can also eliminate every continuation on later legs.
  StopCuts(const Budget& budget, bool pickups)
      : exits(&budget.memory), remaining(pickups ? ArrivalBounds::local_limit * max_lanes : 1024) {
  }
  std::pmr::unordered_map<Id, std::pmr::vector<Step>> exits;
  size_t remaining;
};

bool can_reach_stop(const Graph& g,
                    const Query& q,
                    const Approaches& windows,
                    const ForwardQueue& queue,
                    const State& start,
                    int64_t elapsed,
                    int64_t weight,
                    const Budget& budget,
                    Stats& stats,
                    StopCuts& cuts) {
  if (windows.rows.size() > ArrivalBounds::local_limit)
    return true;
  // A return that is already redundant stays so at any later time and higher cost.
  auto redundant = [&](const Step& step, int64_t at, std::span<const LaneOption> choices = {}) {
    const auto where = junction(g.roads[step.road]);
    size_t depth = 0;
    for (Id past = start.history; past != none; past = queue.history(past).state.history) {
      if (++depth % 128 == 0)
        budget.check();
      const auto& node = queue.history(past);
      if (junction(g.roads[g.lanes[node.state.entry].road]) == where &&
          redundant_lap(g, q, visit_of(node, q, queue), q.departure * 1000 + at,
                        weight + (at - elapsed), step, choices))
        return true;
    }
    return false;
  };
  const auto initial = windows.index(start);
  if (auto cached = cuts.exits.find(initial);
      cached != cuts.exits.end() &&
      std::all_of(cached->second.begin(), cached->second.end(), [&](const Step& step) {
        auto next = successor(g, step, 0);
        auto id = windows.index(next);
        const auto earliest = id == none ? 0 : windows.arrivals.cost.earliest(id);
        return earliest == infinity || redundant(step, std::max(elapsed, earliest - step.time));
      }))
    return false;

  if (!cuts.remaining)
    return true;
  const auto allowance = cuts.remaining;
  struct Label {
    State position{};
    Cost weight = infinity;
    Id slot = none;
  };
  std::pmr::vector<Label> labels(windows.rows.size(), &budget.memory);
  LaneQueue pending(&budget.memory);
  std::pmr::vector<Step> blocked(&budget.memory);
  bool remember = !start.possible;
  labels[initial] = {start, 0};
  pending.improve(labels, initial, 0);
  while (!pending.empty()) {
    if (!cuts.remaining)
      return true;
    --cuts.remaining;
    budget.visit(stats);
    const auto& label = labels[std::get<3>(pending.pop(labels))];
    const auto first = elapsed + label.weight.ms;
    bool reachable = false;
    expand_choices(g, q, {label.position, none, 0, {}}, false,
                   [&](const Step& step, const Options& choices, const Offsets&, uint16_t mask) {
                     if (reachable)
                       return;
                     const auto next = successor(g, step, mask);
                     Id row = windows.index(next);
                     auto duration = label.weight.ms + step.time;
                     if (row == none || windows.rows[row].to == Approach::unreachable ||
                         duration >= labels[row].weight.ms)
                       return;
                     auto at = std::max(first, entry_window(g, q, step, choices, first, 0).opening);
                     if (step.move != none) {
                       const auto target = g.lanes[next.entry].road;
                       Step arrival{next.entry, next.entry, none, 0, 0, target, 0, 0, 0};
                       at =
                           std::max(at, required_entry(g, q, arrival, at + step.time, 0) - step.time);
                     }
                     const auto earliest = windows.arrivals.cost.earliest(row);
                     if (earliest == infinity)
                       return;
                     at = std::max(at, earliest - step.time);
                     duration = at - elapsed + step.time;
                     if (duration >= labels[row].weight.ms)
                       return;
                     if (redundant(step, at, choices)) {
                       remember =
                           remember && choices.empty() && blocked.size() < max_lanes * max_lanes;
                       if (remember)
                         blocked.push_back(step);
                       return;
                     }
                     if (step.move == none)
                       reachable = true;
                     else {
                       labels[row].position = next;
                       labels[row].weight = duration;
                       pending.improve(labels, row, duration);
                     }
                   });
    if (reachable)
      return true;
  }
  if (remember) {
    cuts.exits.insert_or_assign(initial, std::move(blocked));
    cuts.remaining = allowance;
  }
  return false;
}

Plan forward(const Graph& g,
             const Query& q,
             const Budget& budget,
             Stats& stats,
             Schedule schedule,
             int64_t horizon = 0,
             Repair* repair = nullptr,
             const Watch* watched = nullptr,
             bool with_traffic = false,
             const Approaches* windows = nullptr,
             int64_t ceiling = infinity) {
  ForwardQueue queue(g, q, schedule, budget, windows, watched != nullptr);
  const TripBound lower(g, q, with_traffic || (schedule == Schedule::Ignore && q.policy.traffic));
  std::optional<DeadlineBounds> appointment;
  if (schedule == Schedule::Deadline) {
    appointment.emplace(g, q, budget, stats, horizon, with_traffic);
    if (!appointment->reachable())
      return {};
  }
  const bool clocked = schedule == Schedule::Clock;
  StopCuts cuts(budget, q.locations.size() > 2);
  // The nominal clock cannot spend a queue to reach an opening. The route still pays for it.
  std::optional<TripBound> queued;
  if (windows && !with_traffic && q.policy.traffic)
    queued.emplace(g, q, true);
  start_states(g, q, [&](State start) {
    if (windows) {
      const auto& first = windows->rows[windows->index(start)];
      if (first.bound(0, start.phase) == Approach::unreachable)
        return;
    }
    queue.push({start, none, 0, {}}, 0, 0);
  });
  size_t pops = 0;
  while (!queue.empty()) {
    if (++pops % 256 == 0)
      budget.check();
    // A sealed goal may be much cheaper to search in reverse.
    if ((repair || schedule == Schedule::Continuous) && queue.size() >= probe_limit) {
      if (repair)
        repair->capped = true;
      return {};
    }
    const auto item = queue.pop();
    if (!item)
      continue;
    const auto& [id, node, cost] = *item;
    auto leg = node.state.leg;
    if (leg + 1 == q.locations.size())
      return queue.recover(g, q, id, budget);
    budget.visit(stats);
    const auto current = windows ? windows->index(node.state) : none;
    const auto reference =
        windows && node.state.phase != Approach::Bypass
            ? approach_travel(g, q.policy, node.state, windows->rows[current].from == 0)
            : infinity;
    auto enqueue = [&](Step s, const Options& choices, const Offsets& earlier, uint16_t mask) {
      auto next = successor(g, s, mask);
      auto weight =
          cost + (schedule == Schedule::Earliest ? Cost{s.time} : cost_of(g, s, !choices.empty()));
      // A completed tree gives exact unblocked suffix costs for the two-stop repair.
      Cost suffix = repair && s.move != none
                        ? repair->index.distance_to_goal(next.entry)
                        : Cost(lower(g.lanes[next.entry].road, next.offset, next.leg));
      // A later arrival can catch an opening, but a queue grants no access.
      auto elapsed = node.elapsed + s.time;
      const auto delay = (with_traffic || watched) && q.policy.traffic
                             ? q.policy.traffic->impact(s, q.policy.mode).penalty
                             : 0;
      const auto extra = with_traffic ? delay : 0;
      if (clocked)
        next.reserve = node.state.reserve + delay;
      else
        elapsed += extra;
      const auto reserve = with_traffic ? next.reserve : 0;
      auto elapsed_bound = suffix.ms;
      if (appointment)
        suffix = appointment->price(next.leg, next.entry, next.offset, horizon - 1 - elapsed);
      if (suffix == infinity)
        return;
      auto bound = weight + suffix;
      if (schedule == Schedule::Continuous &&
          entry_window(g, q, s, choices, node.elapsed, extra).opening)
        return;
      if (windows) {
        const auto target = windows->index(next);
        if (target == none)
          return;
        const auto& row = windows->rows[target];
        auto duration = s.time + extra;
        const auto& limits = windows->arrivals.reserve_limit;
        if (row.to == Approach::unreachable || elapsed + reserve >= row.deadline ||
            (!limits.empty() && reserve >= limits[target]))
          return;
        const auto& here = windows->rows[current];
        next.traversed = node.state.traversed;
        next.gate = node.state.gate;
        if (Approaches::direct(node.state)) {
          if (here.visit_bit) {
            auto bit = uint64_t{1} << (here.visit_bit - 1);
            if (next.traversed & bit)
              return;
            next.traversed |= bit;
          } else if (here.controlled) {
            // Large components may have more gates than fit in the visit mask.
            size_t depth = 0;
            for (Id past = next.gate; past != none;) {
              if (++depth % 128 == 0)
                budget.check();
              auto [entry, prior] = queue.gate(past);
              if (entry == node.state.entry)
                return;
              past = prior;
            }
            next.gate = id;
          }
        }
        if (here.component != row.component) {
          next.traversed = 0;
          next.gate = none;
        }
        if (here.controlled) {
          auto ceiling = node.state.phase == Approach::Bypass ? here.nominal : here.opening_limit;
          if (ceiling != Approach::unreachable &&
              entry_window(g, q, s, choices, here.from, extra).opening > ceiling)
            return;
        }
        if (node.state.phase == Approach::Bypass) {
          next.phase = Approach::Bypass;
        } else if (!here.advance(row, duration, s.weight, std::min(reference, s.travel),
                                 continues(g, q.policy, choices.empty() ? s.entry : s.exit, s.exit,
                                           s.move),
                                 node.state.phase, next.phase)) {
          next.phase = Approach::Bypass;
        }
        const auto price =
            std::max(row.bound(elapsed, next.phase), windows->arrivals.cost.price(target, elapsed));
        if (price == Approach::unreachable)
          return;
        const auto fastest = windows->arrivals.duration.price(target, elapsed);
        if (fastest == Approach::unreachable)
          return;
        elapsed_bound = std::max({elapsed_bound, row.to, fastest});
        suffix.ms = std::max(suffix.ms, price);
        if (queued)
          suffix.ms = std::max(suffix.ms, (*queued)(g.lanes[next.entry].road, next.offset, next.leg));
        bound = weight + suffix;
        // A verified detour bounds cost, independently of the appointment and the nominal clock.
        if (bound.ms > ceiling)
          return;
      }
      if (horizon && !appointment && elapsed + reserve + elapsed_bound >= horizon)
        return;
      if (clocked) {
        next.timing = node.state.timing;
        if (node.state.possible) {
          if (reserve) {
            for (const auto& option : choices) {
              auto variant = evaluate(g, q.policy, option.entry, option.exit, s.start, s.end,
                                      option.movement, s.margin);
              if (!variant ||
                  !open_at(g, q.policy, *variant, q.departure * 1000 + node.elapsed, 0, reserve))
                return;
            }
          }
          if (!earlier.empty())
            next.timing = queue.timing(earlier);
        } else if (!open_for_all(g, q, s, q.departure * 1000 + node.elapsed, queue.times(next.timing),
                                 reserve)) {
          return;
        }
        next.instant = elapsed;
        if (watched) {
          next.history = node.state.history;
          next.reversal = node.state.reversal;
          const bool track = watched->contains({leg, junction(g.roads[s.road])});
          if (track || next.reversal != none) {
            size_t depth = 0;
            for (Id cursor = next.history; cursor != none;
                 cursor = queue.history(cursor).state.history) {
              if (++depth % 128 == 0)
                budget.check();
              const auto& before = queue.history(cursor);
              const auto& prior = before.state;
              const bool same =
                  junction(g.roads[g.lanes[prior.entry].road]) == junction(g.roads[s.road]);
              if (!same && (next.reversal == none || cursor != next.reversal))
                continue;
              auto v = visit_of(before, q, queue);
              if ((same ? redundant_lap : shorter_crossing)(g, q, v,
                                                            q.departure * 1000 + node.elapsed,
                                                            node.weight, s, choices))
                return;
            }
          }
          if (track)
            next.history = id;
          if (s.move != none && g.moves[s.move].turn == Turn::Uturn) {
            const auto& back = g.roads[g.lanes[g.moves[s.move].to].road];
            next.reversal = node.previous != none && node.previous == node.state.history &&
                                    junction(g.roads[node.via.road]) == junction(back)
                                ? node.previous
                                : none;
          }
          if (next.leg != leg)
            next.history = next.reversal = none;
          else if (track && !can_reach_stop(g, q, *windows, queue, next, elapsed,
                                            node.weight + s.weight, budget, stats, cuts))
            return;
        }
      }
      if (schedule == Schedule::Departure && !open_at(g, q.policy, s, q.departure * 1000, 1))
        return;
      if ((schedule == Schedule::Fixed || schedule == Schedule::Earliest) &&
          !open_at(g, q.policy, s, q.departure * 1000, horizon - suffix.ms))
        return;
      queue.push({next, id, elapsed, s, none, node.weight + s.weight}, weight, bound, choices);
    };
    expand_choices(g, q, node, clocked, enqueue);
  }
  return {};
}

int64_t plan_weight(const Plan& plan) {
  int64_t result = 0;
  for (const auto& step : plan.steps)
    result += step.weight;
  return result;
}

// Every alternative crosses the remaining start and destination spans of each leg.
int64_t bypass_horizon(const Graph& g, const Query& q, int64_t cost, bool with_traffic) {
  int64_t ceiling = cost + 1;
  if (with_traffic || !q.policy.traffic)
    return ceiling;

  auto penalty = [&](Id road, uint32_t start, uint32_t end) {
    Step part{};
    part.road = road;
    part.start = start;
    part.end = end;
    return q.policy.traffic->impact(part, q.policy.mode).penalty;
  };
  // On the nominal clock an unavoidable queue cannot buy more driving time.
  for (size_t i = 1; i < q.locations.size(); ++i) {
    int64_t required = infinity;
    directions(g, q.locations[i - 1], [&](const Position& start) {
      directions(g, q.locations[i], [&](const Position& end) {
        const auto delay = start.road == end.road && start.offset <= end.offset
                               ? penalty(start.road, start.offset, end.offset)
                               : penalty(start.road, start.offset, g.roads[start.road].length()) +
                                     penalty(end.road, 0, end.offset);
        required = std::min(required, delay);
      });
    });
    ceiling -= required;
  }
  return ceiling;
}

Plan timed_search(const Graph& g,
                  const Query& q,
                  const Budget& budget,
                  Stats& stats,
                  int64_t horizon,
                  bool with_traffic,
                  int64_t ceiling = infinity) {
  // Track histories only where equal-clock dominance produced a forbidden lap.
  Watch watched(&budget.memory);
  const auto trip_limit = trip_bound(g, q, budget, with_traffic);
  if (with_traffic) {
    horizon = std::min(horizon, trip_limit);
    if (destination_conflict(g, q, budget, horizon))
      return {};
  }
  // A verified bypass with no reopening bounds the district we need to examine for a faster approach.
  if (std::none_of(q.locations.begin(), q.locations.end(), [&](const auto& p) {
        return p.opposite == none && !open_at_departure(g.roads[p.road], q.policy, q.departure);
      })) {
    auto bypass =
        forward(g, q, budget, stats, Schedule::Continuous, horizon, nullptr, nullptr, with_traffic);
    if (!bypass.steps.empty() && valid_at(g, q, bypass, budget, nullptr, true, with_traffic)) {
      ceiling = std::min(ceiling, plan_weight(bypass));
      horizon = std::min(horizon, bypass_horizon(g, q, ceiling, with_traffic));
    }
  }
  PriceBlocks prices(&budget.memory);
  auto windows = approaches(g, q, budget, stats, with_traffic, horizon, prices, trip_limit, true);
  if (!windows)
    windows = approaches(g, q, budget, stats, with_traffic, horizon, prices, trip_limit, false);
  horizon = destination_horizon(g, q, windows->arrivals.last_stop, horizon);
  for (;;) {
    auto plan = forward(g, q, budget, stats, Schedule::Clock, horizon, nullptr,
                        watched.empty() ? nullptr : &watched, with_traffic, &*windows, ceiling);
    const auto count = watched.size();
    if (valid_at(g, q, plan, budget, &watched, true, with_traffic))
      return plan;
    if (count == watched.size())
      throw Error("invalid_plan");
  }
}

void apply_calendar(const Graph& g, const Query& q, const Budget& budget, Stats& stats, Plan& best) {
  if (!best.steps.empty() && (q.arrival_limit || (g.timed_modes & bit(q.policy.mode))) &&
      !valid_at(g, q, best, budget, nullptr, false)) {
    stats.scheduled_search = true;
    int64_t duration = 0;
    for (const auto& step : best.steps)
      duration += step.time;
    if (q.arrival_limit && duration >= q.arrival_limit) {
      auto on_time = forward(g, q, budget, stats, Schedule::Deadline, q.arrival_limit);
      if (on_time.steps.empty() || !(g.timed_modes & bit(q.policy.mode)) ||
          valid_at(g, q, on_time, budget, nullptr, false)) {
        best = std::move(on_time);
        return;
      }
    }
    // Subtract the optimistic suffix to bound each earlier traversal.
    Plan incumbent;
    const bool denied = std::any_of(best.steps.begin(), best.steps.end(), [&](const auto& s) {
      return !open_at(g, q.policy, s, q.departure * 1000, 1);
    });
    if (denied && !std::any_of(q.locations.begin(), q.locations.end(), [&](const auto& p) {
          return p.opposite == none && !open_at_departure(g.roads[p.road], q.policy, q.departure);
        }))
      incumbent = forward(g, q, budget, stats, Schedule::Departure, 0);
    int64_t horizon = 0, ceiling = infinity;
    if (!incumbent.steps.empty() && valid_at(g, q, incumbent, budget)) {
      ceiling = plan_weight(incumbent);
      horizon = bypass_horizon(g, q, ceiling, false);
    } else {
      incumbent = {};
      horizon = trip_bound(g, q, budget);
    }
    // Only the elapsed-time bound can prove that a deadline is impossible.
    bool limited = q.arrival_limit && q.arrival_limit < horizon;
    if (limited)
      horizon = q.arrival_limit;
    // An optimal path open at departure survives every whole-window exclusion.
    if (limited ||
        (denied && (horizon < (g.valid_until - q.departure) * 1000 || !incumbent.steps.empty())))
      best = forward(g, q, budget, stats, limited ? Schedule::Earliest : Schedule::Fixed, horizon);
    // The earliest feasible route need not be the preferred route.
    if (!best.steps.empty() && (limited || !valid_at(g, q, best, budget))) {
      best = timed_search(g, q, budget, stats, horizon, false, ceiling);
    }
    if (best.steps.empty())
      best = std::move(incumbent);
  }
}
} // namespace

void Tree::update(const Graph& g, const Step& s, Cost weight) {
  auto& label = labels_[s.entry];
  if (label.epoch == epoch_ && label.weight <= weight)
    return;
  label = {weight, s.move, s.exit, epoch_, label.epoch == epoch_ ? label.slot : none};
  queue_.improve(labels_, s.entry,
                 weight + g.weight_bound(anchor_, g.lanes[s.entry].road, profile_->mode));
}

void Tree::reanchor(const Graph& g, Id origin, const Budget& budget) {
  anchor_ = origin;
  queue_.rekey(
      labels_, [&](Id id) { return g.weight_bound(anchor_, g.lanes[id].road, profile_->mode); },
      budget);
}

void Tree::initialize(const Graph& g, const Query& q) {
  if (++epoch_ == 0) {
    labels_.clear();
    ++epoch_;
  }
  labels_.resize(g.lanes.size());
  anchor_ = q.locations.front().road;
  queue_.clear();
  goal_ = q.locations.back();
  profile_ = q.policy;
  directions(g, goal_, [&](const Position& dest) {
    auto& road = g.roads[dest.road];
    for (Id entry = road.first; entry < road.limit; ++entry) {
      for (Id exit = road.first; exit < road.limit; ++exit) {
        if (goal_.lane != none && goal_.lane != exit)
          continue;
        if (auto s = evaluate(g, q.policy, entry, exit, 0, dest.offset))
          update(g, *s, cost_of(g, *s));
      }
    }
  });
}

Plan Tree::reverse(const Graph& g, const Query& q, const Budget& budget, Stats& stats) {
  if (goal_ != q.locations.back() || profile_ != q.policy)
    initialize(g, q);
  else
    stats.reused_destination = true;
  std::unordered_map<Id, Step> first;
  Cost best = infinity;
  Step choice{};
  auto consider = [&](const Step& s, Cost tail) {
    if (std::tie(best, choice.entry, choice.exit, choice.move) >
        std::tuple{tail + cost_of(g, s), s.entry, s.exit, s.move}) {
      best = tail + cost_of(g, s);
      choice = s;
    }
  };
  directions(g, q.locations.front(), [&](const Position& start) {
    expand(g, q.policy, start, goal_, q.origin_margin, [&](Step s) {
      if (s.move == none) {
        consider(s, 0);
        return;
      }
      auto target = g.moves[s.move].to;
      auto [it, added] = first.try_emplace(target, s);
      if (!added && cost_of(g, it->second) > cost_of(g, s))
        it->second = s;
    });
  });
  for (const auto& [target, s] : first) {
    const auto& label = labels_[target];
    if (label.epoch == epoch_ && label.slot == none)
      consider(s, label.weight);
  }

  // The settled suffixes remain exact after the fix moves. Re-key only the remaining frontier.
  auto threshold = [&] {
    Cost offset = infinity;
    for (const auto& [target, s] : first) {
      const auto& label = labels_[target];
      auto road = g.lanes[target].road;
      if ((label.epoch == epoch_ && label.slot == none) ||
          cost_of(g, s) + optimistic(g, road, 0, goal_) >= best)
        continue;
      offset = std::min(offset, cost_of(g, s) - g.weight_bound(anchor_, road, q.policy.mode));
    }
    return offset;
  };
  auto origin = q.locations.front().road;
  auto offset = threshold();
  if (offset != infinity && anchor_ != origin && !queue_.empty() &&
      queue_.minimum() + offset < best) {
    reanchor(g, origin, budget);
    offset = threshold();
  }

  while (offset != infinity && !queue_.empty() && queue_.minimum() + offset < best) {
    auto [bound, negative, order, id] = queue_.pop(labels_);
    auto cost = -negative;
    budget.visit(stats);
    auto prefix = first.find(id);
    if (prefix != first.end()) {
      consider(prefix->second, cost);
      offset = threshold();
    }
    size_t work = 0;
    for (auto move : g.lanes[id].incoming) {
      if (++work % 256 == 0)
        budget.check();
      auto exit = g.moves[move].from;
      auto& r = g.roads[g.lanes[exit].road];
      for (Id entry = r.first; entry < r.limit; ++entry) {
        if (auto s = evaluate(g, q.policy, entry, exit, 0, r.length(), move))
          update(g, *s, cost + cost_of(g, *s));
      }
    }
  }
  if (best == infinity)
    return {};
  Plan plan;
  for (;;) {
    if (plan.steps.size() >= max_steps)
      throw Error("route_limit");
    if (plan.steps.size() % 128 == 0)
      budget.check();
    plan.steps.push_back(choice);
    if (choice.move == none)
      break;
    auto entry = g.moves[choice.move].to;
    auto& label = labels_[entry];
    auto road = g.lanes[entry].road;
    auto end = g.roads[road].length();
    if (label.move == none)
      end = road == goal_.road ? goal_.offset : end - goal_.offset;
    auto traversal = evaluate(g, q.policy, entry, label.exit, 0, end, label.move);
    if (!traversal || label.epoch != epoch_ || label.slot != none)
      throw Error("invalid_plan");
    choice = *traversal;
  }
  return plan;
}

Plan Tree::attempt(const Graph& g,
                   const Query& q,
                   const Budget& budget,
                   Stats& stats,
                   int64_t& conditional) {
  Plan best;
  bool indexed = q.locations.size() == 2 && accelerator.matches(q.policy);
  bool overlay = q.locations.size() == 2 && !indexed && accelerator.base_for(q.policy);
  // Consecutive fixes on the same overlay can skip the clean index while its tree warms.
  const bool consecutive = std::exchange(used_live_, false);
  auto live = [&] {
    try {
      used_live_ = true;
      return reverse(g, q, budget, stats);
    } catch (...) {
      // A throwing interrupt can leave the frontier only partly relaxed.
      profile_.reset();
      throw;
    }
  };
  const auto& origin = q.locations.front();
  const auto length = g.roads[origin.road].length();
  bool near = q.origin_margin && (length - origin.offset < q.origin_margin ||
                                  (origin.opposite != none && origin.offset < q.origin_margin));
  // A forced first merge could take the driver past a nearby stop.
  auto forward_search = [&] { return forward(g, q, budget, stats, Schedule::Ignore); };
  auto ordinary = [&] { return q.possible_lanes.empty() ? live() : forward_search(); };
  if (q.locations.size() > 2 || near) {
    const bool changed = !near && accelerator.base_for(q.policy);
    auto chain = !near && (changed || accelerator.matches(q.policy))
                     ? indexed_stops(g, q, accelerator, budget, stats)
                     : std::nullopt;
    if (chain && changed) {
      stats.overlay = true;
      if (!unchanged_suffix(g, q, *chain, budget)) {
        stats.repaired = true;
        chain.reset();
      }
    }
    best = chain ? std::move(*chain) : forward_search();
  } else if (consecutive && q.possible_lanes.empty() && overlay && goal_ == q.locations.back() &&
             profile_ == q.policy) {
    stats.overlay = stats.repaired = true;
    best = live();
  } else if (indexed || overlay) {
    stats.overlay = overlay;
    auto starts = sources(g, q, budget, stats, accelerator);
    bool overlong = false;
    if (!starts)
      best = forward_search();
    else if (!starts->seeds.empty()) {
      try {
        best = accelerator.solve(g, q, *starts, budget, stats);
      } catch (const IndexedPathLimit&) {
        if (!overlay)
          throw;
        overlong = true;
      }
    }
    // New closures and delays cannot improve a competing suffix.
    if (starts && overlay && (overlong || !unchanged_suffix(g, q, best, budget))) {
      stats.repaired = true;
      if (accelerator.has_tree(q.locations.back())) {
        Repair repair{accelerator};
        best = forward(g, q, budget, stats, Schedule::Ignore, 0, &repair);
        if (repair.capped)
          best = ordinary();
      } else {
        best = ordinary();
      }
    }
  } else {
    best = ordinary();
  }
  apply_calendar(g, q, budget, stats, best);
  if (q.policy.traffic && !best.steps.empty() &&
      !valid_at(g, q, best, budget, nullptr, false, true)) {
    stats.scheduled_search = true;
    auto limit = (g.valid_until - q.departure) * 1000;
    if (q.arrival_limit)
      limit = std::min(limit, q.arrival_limit);
    best = g.timed_modes & bit(q.policy.mode)
               ? timed_search(g, q, budget, stats, limit, true)
               : forward(g, q, budget, stats, Schedule::Deadline, limit, nullptr, nullptr, true);
    if (best.steps.empty())
      traffic_conflict_ = true;
  }
  if (!best.steps.empty())
    return best;
  if (!q.possible_lanes.empty()) {
    if (!origin.offset && !q.origin_margin && q.locations.size() == 2 &&
        q.locations.back().road != origin.road && q.locations.back().opposite != origin.road &&
        interchangeable(g, q.policy, g.roads[origin.road]))
      return {};
    auto unobserved = q;
    unobserved.possible_lanes.clear();
    auto candidate = attempt(g, unobserved, budget, stats, conditional);
    if (candidate.steps.empty())
      return {};
    int64_t weight = 0;
    for (const auto& step : candidate.steps)
      weight += step.weight;
    conditional = std::min(conditional, weight);
  }
  return {};
}

Plan Tree::solve(const Graph& g, const Query& q, const Budget& budget, Stats& stats) {
  traffic_conflict_ = false;
  for (const auto& location : q.locations) {
    bool accessible = false;
    directions(g, location, [&](const Position& pos) {
      const auto& r = g.roads[pos.road];
      for (Id lane = r.first; lane < r.limit; ++lane)
        if ((pos.lane == none || lane == pos.lane) && allowed(g, q.policy, lane)) {
          accessible = true;
          break;
        }
    });
    if (!accessible)
      throw Error("no_route");
  }
  const auto& origin = q.locations.front();
  auto multiple = [&](Id id) { return id != none && g.roads[id].limit > g.roads[id].first + 1; };
  Plan best;
  int64_t conditional = infinity;
  if (origin.lane == none && (q.reroute || origin.offset || origin.opposite != none) &&
      (multiple(origin.road) || multiple(origin.opposite))) {
    // Choosing a travel direction at a two-way planning fix never chooses the driver's lane.
    Cost weight = infinity;
    directions(g, origin, [&](const Position& start) {
      Query directed = q;
      directed.locations.front() = start;
      if (start.offset || q.reroute) {
        const auto& road = g.roads[start.road];
        for (Id lane = road.first; lane < road.limit; ++lane)
          if (eligible(g.lanes[lane], q.policy))
            directed.possible_lanes.push_back(lane);
        if (directed.possible_lanes.empty())
          return;
        if (directed.possible_lanes.size() == 1)
          directed.possible_lanes.clear();
      }
      auto plan = attempt(g, directed, budget, stats, conditional);
      if (plan.steps.empty())
        return;
      Cost cost;
      for (size_t i = 0; i < plan.steps.size(); ++i)
        cost = cost + cost_of(g, plan.steps[i], i < plan.options.size());
      if (cost < weight) {
        best = std::move(plan);
        weight = cost;
      }
    });
    if (conditional < weight.ms)
      throw Error("lane_required");
  } else {
    best = attempt(g, q, budget, stats, conditional);
  }
  if (best.steps.empty())
    throw Error(traffic_conflict_ ? "traffic_conflict" : "no_route");
  return best;
}
} // namespace valhalla::georgia::detail
