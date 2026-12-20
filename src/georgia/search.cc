#include "search.h"
#include "approach.h"
#include "policy.h"
#include "traffic.h"

#include <algorithm>
#include <queue>
#include <set>
#include <tuple>
#include <unordered_set>

namespace valhalla::georgia::detail {
namespace {
constexpr int64_t infinity = std::numeric_limits<int64_t>::max();
constexpr size_t probe_limit = 8192;

void visit(Stats& stats, const Budget& budget) {
  if (++stats.settled > max_visits)
    throw Error("search_limit");
  if (stats.settled % 64 == 0)
    budget.check();
}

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
                  const Offsets& offsets,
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
  int64_t instant = 0;
  uint32_t margin = 0;
  Approach::Phase phase = Approach::Outward;
  Id history = none;
  Id reversal = none;
  uint64_t traversed = 0;
  int64_t reserve = 0;
  bool operator==(const State&) const = default;
};
struct Hash {
  size_t operator()(const State& s) const {
    return (size_t(s.entry) * 23 + s.leg) * 65537 + s.offset + size_t(s.instant) * 179 +
           s.timing * 71 + s.possible * 997 + s.phase * 1871 + s.margin + size_t(s.history) * 43 +
           size_t(s.reversal) * 53 + size_t(s.traversed) * 131 + size_t(s.reserve) * 283;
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
  expand(g, q.policy, pos, q.locations[leg + 1], node.state.margin, [&](Step s) {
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
  Origins result;
  if (q.possible_lanes.empty()) {
    directions(g, start, [&](const Position& pos) {
      expand(g, q.policy, pos, q.locations.back(), q.origin_margin, [&](Step s) {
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
  std::priority_queue<Item, std::vector<Item>, std::greater<Item>> pending;
  pending.push({0, none, initial, false});
  std::vector<Item> parallel;
  std::unordered_set<State, Hash> visited;
  const auto* tree = index.has_tree(q.locations.back()) ? &index : nullptr;
  Cost best = infinity;
  while (!pending.empty()) {
    const auto item = pending.top();
    const auto cost = item.cost;
    const auto id = item.prefix;
    const auto mask = item.mask;
    if (cost >= best)
      break;
    pending.pop();
    State state{q.possible_lanes.front(), start.offset, 0, 0, mask, 0, q.origin_margin};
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
    visit(stats, budget);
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
    if (result.prefixes.size() > 4096)
      return {};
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
using Watch = std::set<Junction>;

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

  // A driver with an unknown lane needs a single instruction valid from every approach.
  State origin{first, offset, next.leg};
  origin.possible = entries;
  origin.margin = margin;
  bool reachable = false;
  expand_choices(g, q, {origin, none, 0, {}}, false,
                 [&](const Step& s, const Options& options, const Offsets&, uint16_t) {
                   if (reachable || (s.move == none) != (next.move == none) || s.end != distance)
                     return;
                   if (s.move != none && s.end - offset + next.margin < margin)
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
              Id* conflict = nullptr,
              bool check_laps = true,
              bool with_traffic = false) {
  int64_t at = q.departure * 1000, reserve = 0, weight = 0, delay = 0;
  Offsets offsets;
  std::multimap<Junction, Visit> history;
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
          if (conflict)
            *conflict = s.road;
          return false;
        }
      }
      if (turnaround && shorter_crossing(g, q, *turnaround, at, weight, s, choices)) {
        if (conflict)
          *conflict = g.lanes[turnaround->entry].road;
        return false;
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
  return (!q.arrival_limit || at + reserve - q.departure * 1000 < q.arrival_limit) &&
         (!reserve || at + reserve < g.valid_until * 1000);
}

enum class Schedule : uint8_t { Ignore, Departure, Continuous, Fixed, Earliest, Deadline, Clock };

// For a small reachable network, retain exactly the visits that could start a lap.
class CycleMask {
public:
  void build(const Graph& g, const Query& q) {
    std::array<Id, bits> pending{};
    auto add = [&](Id lane) {
      auto [it, added] = index.emplace(lane, uint32_t(index.size()));
      if (it->second >= bits)
        return false;
      if (added)
        pending[it->second] = lane;
      return true;
    };
    // A stop can start a leg on a lane reached by changing lanes within the road.
    for (size_t i = 0; i + 1 < q.locations.size(); ++i) {
      directions(g, q.locations[i], [&](const Position& p) {
        const auto& road = g.roads[p.road];
        for (Id lane = road.first; lane < road.limit; ++lane)
          add(lane);
      });
      if (index.size() > bits) {
        index.clear();
        return;
      }
    }
    for (size_t i = 0; i < index.size(); ++i) {
      const auto& road = g.roads[g.lanes[pending[i]].road];
      // Include every exit, even when a lane change is currently impossible.
      for (Id exit = road.first; exit < road.limit; ++exit) {
        for (Id m : g.lanes[exit].outgoing) {
          Id to = g.moves[m].to;
          if (!add(to)) {
            index.clear();
            return;
          }
          reachable[i] |= uint64_t{1} << index.at(to);
        }
      }
    }
    for (size_t i = 0; i < index.size(); ++i)
      for (auto& row : reachable)
        if (row & (uint64_t{1} << i))
          row |= reachable[i];
  }

  bool advance(const State& previous, const Step& step, State& next) const {
    if (index.empty())
      return true;
    auto id = index.at(step.entry);
    auto bit = uint64_t{1} << id;
    if (previous.traversed & bit)
      return false;
    // The same full lane is redundant. A return can still recover an earlier offset,
    // a missed lane change or a manoeuvre that required knowing the starting lane.
    if (step.move != none) {
      auto remaining = reachable[index.at(next.entry)];
      bool whole = !step.start && !step.margin && !previous.possible;
      next.traversed = (previous.traversed | (whole ? bit : 0)) & remaining;
    }
    return true;
  }

private:
  static constexpr size_t bits = std::numeric_limits<uint64_t>::digits;
  std::array<uint64_t, bits> reachable{};
  std::unordered_map<Id, uint32_t> index;
};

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
        emit(State{entry, start.offset, 0, 0, mask, 0, q.origin_margin});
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
                         int64_t reserve) {
  auto fastest = s.time;
  auto end = arrival + s.time + reserve;
  int64_t opening = choices.empty() ? required_entry(g, q, s, end, reserve) : 0;
  for (auto option : choices) {
    auto variant =
        evaluate(g, q.policy, option.entry, option.exit, s.start, s.end, option.movement, s.margin);
    if (!variant)
      throw Error("invalid_plan");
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

// A timing label can serve every full-length entry if all exits take exactly the same
// time from every lane. The actual search still evaluates each lane change and its cost.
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
  std::unordered_map<State, Id, Hash> ids;
  std::vector<Id> full;
  std::vector<Approach> rows;
  uint32_t legs = 0;

  bool direct(const State& state) const {
    return !full.empty() && !state.offset && !state.possible && !state.margin;
  }

  Id add(const State& state) {
    if (state.leg == legs)
      return 0;
    if (!direct(state))
      return ids.try_emplace(state, rows.size()).first->second;
    auto& id = full[state.entry];
    if (id == none)
      id = rows.size();
    return id;
  }

  Id index(const State& state) const {
    if (state.leg == legs)
      return 0;
    if (direct(state))
      return full[state.entry];
    State place{state.entry, state.offset, state.leg};
    place.possible = state.possible;
    place.margin = state.margin;
    auto it = ids.find(place);
    return it == ids.end() ? none : it->second;
  }
};

// Prices and clocks differ. Only movement time contributes to reaching an opening.
Approaches approaches(const Graph& g,
                      const Query& q,
                      const Budget& budget,
                      Stats& stats,
                      bool with_traffic,
                      int64_t horizon) {
  const TripBound lower(g, q, with_traffic);
  Approaches result;
  result.legs = q.locations.size() - 1;
  auto& rows = result.rows;
  rows.emplace_back();
  std::vector<State> states(1);
  std::vector<ApproachLink> links;
  std::vector<Id> leaders;
  if (q.locations.size() == 2) {
    leaders.assign(g.roads.size(), none);
    result.full.assign(g.lanes.size(), none);
  }
  std::vector<std::pair<Id, Id>> ranges;
  auto group = [&](const State& state, Id id) {
    if (!result.direct(state))
      return none;
    Id road = g.lanes[state.entry].road;
    auto& leader = leaders[road];
    const auto& end = q.locations.back();
    if (leader == none)
      leader = road != end.road && road != end.opposite && interchangeable(g, q.policy, g.roads[road])
                   ? id
                   : 0;
    return leader ? leader : none;
  };

  using Label = std::pair<int64_t, Id>;
  std::priority_queue<Label, std::vector<Label>, std::greater<Label>> pending;
  auto discover = [&](const State& next, int64_t ms) {
    Id v = result.add(next);
    if (v == rows.size()) {
      rows.emplace_back();
      states.push_back(next);
    }
    if (ms < rows[v].from) {
      rows[v].from = ms;
      if (v)
        pending.emplace(ms, v);
    }
    return v;
  };
  start_states(g, q, [&](State start) { rows[discover(start, 0)].nominal = 0; });
  size_t work = 0;
  const auto limit = stats.settled + (max_visits - stats.settled) / 2;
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
    // Partial distances cannot decide which way a street progresses.
    if (stats.settled >= limit || links.size() > 2 * max_visits)
      throw Error("search_limit");
    visit(stats, budget);
    Node node{states[u], none, ms, {}};
    auto reference = approach_travel(g, q.policy, node.state, ms == 0);
    expand_choices(g, q, node, false,
                   [&](const Step& s, const Options& choices, const Offsets&, uint16_t mask) {
                     if (++work % 256 == 0)
                       budget.check();
                     auto reserve =
                         with_traffic ? q.policy.traffic->impact(s, q.policy.mode).penalty : 0;
                     auto end = ms + s.time + reserve;
                     if (end >= horizon)
                       return;
                     if (s.move != none &&
                         end + lower(g.lanes[g.moves[s.move].to].road, 0, s.leg) >= horizon)
                       return;
                     auto [opening, fastest] = entry_window(g, q, s, choices, ms, reserve);
                     auto v =
                         discover(successor(g, s, mask), std::max(ms, opening) + s.time + reserve);
                     rows[v].nominal = std::min(rows[v].nominal, rows[u].nominal + fastest);
                     if (s.time + reserve > std::numeric_limits<uint32_t>::max())
                       throw Error("search_limit");
                     auto travel = std::min(s.travel, reference);
                     auto crossing = std::min(fastest, travel + s.time - s.travel);
                     links.push_back({u, v, s.weight, opening, uint32_t(s.time), uint32_t(fastest),
                                      uint32_t(s.time + reserve), uint32_t(travel), s.move,
                                      uint32_t(crossing),
                                      static_cast<uint16_t>(std::abs(int(s.exit) - int(s.entry)) *
                                                            change_penalty(q.policy.mode)),
                                      continues(g, q.policy, s.entry, s.exit, s.move),
                                      s.move != none && g.moves[s.move].turn == Turn::Uturn});
                   });
    if (rows[u].group == u) {
      if (u >= ranges.size())
        ranges.resize(u + 1);
      ranges[u] = {first, links.size()};
    }
  }
  // Restore lane-specific prices and turn choices before computing the bounds.
  constexpr size_t link_bytes = 64'000'000;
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
      if (rows[u].from + copy.reserved + lower(next, 0, 0) >= horizon) {
        rows[u].group = none;
        continue;
      }
      if (links.size() >= link_bytes / sizeof(ApproachLink))
        throw Error("search_limit");
      copy.from = u;
      copy.weight -= copy.lane_cost;
      copy.lane_cost = std::abs(int(entry) - int(exit)) * change_penalty(q.policy.mode);
      copy.weight += copy.lane_cost;
      copy.through = continues(g, q.policy, entry, exit, move);
      links.push_back(copy);
    }
  }
  std::vector<Point> stops;
  stops.reserve(q.locations.size());
  for (const auto& p : q.locations)
    stops.push_back(at(g.roads[p.road], p.offset));
  std::map<std::tuple<Point, int, uint32_t>, Id> junctions;
  for (Id id = 1; id < states.size(); ++id) {
    if (id % 256 == 0)
      budget.check();
    const auto& place = states[id];
    rows[id].leg = place.leg;
    rows[id].road = g.lanes[place.entry].road;
    auto& road = g.roads[g.lanes[place.entry].road];
    const auto point = at(road, place.offset);
    rows[id].distance_from = distance(point, stops[place.leg]);
    rows[id].distance_to = distance(point, stops[place.leg + 1]);
    if (place.offset)
      continue;
    auto key = std::tuple{road.shape.front(), road.level, place.leg};
    rows[id].intersection = junctions.try_emplace(key, id).first->second;
  }
  bound_approaches(rows, links, budget, stats);
  return result;
}

struct Repair {
  const IndexedSearch& index;
  bool capped = false;
};

Plan forward(const Graph& g,
             const Query& q,
             const Budget& budget,
             Stats& stats,
             Schedule schedule,
             int64_t horizon = 0,
             Repair* repair = nullptr,
             const Watch* watched = nullptr,
             bool with_traffic = false,
             const Approaches* windows = nullptr) {
  using Key = std::tuple<Cost, Cost, Id>;
  std::priority_queue<Key, std::vector<Key>, std::greater<Key>> queue;
  std::vector<Node> nodes;
  std::unordered_map<State, int64_t, Hash> settled;
  const TripBound lower(g, q, with_traffic || (schedule == Schedule::Ignore && q.policy.traffic));
  const bool deadline = schedule == Schedule::Deadline;
  const bool clocked = schedule == Schedule::Clock;
  // The nominal clock cannot spend a queue to reach an opening. The route still pays for it.
  std::optional<TripBound> queued;
  if (windows && !with_traffic && q.policy.traffic)
    queued.emplace(g, q, true);
  CycleMask cycles;
  if (clocked)
    cycles.build(g, q);
  std::vector<Offsets> arrivals(1);
  std::vector<Options> options;
  start_states(g, q, [&](State start) {
    if (windows) {
      const auto& first = windows->rows[windows->index(start)];
      if (first.bound(0, start.phase) == Approach::unreachable)
        return;
    }
    queue.emplace(0, 0, nodes.size());
    nodes.push_back({start, none, 0, {}});
  });
  size_t pops = 0;
  while (!queue.empty()) {
    if (++pops % 256 == 0)
      budget.check();
    // A sealed goal may be much cheaper to search in reverse.
    if ((repair || schedule == Schedule::Continuous) && nodes.size() >= probe_limit) {
      if (repair)
        repair->capped = true;
      return {};
    }
    auto id = std::get<2>(queue.top());
    auto cost = -std::get<1>(queue.top());
    queue.pop();
    const auto node = nodes[id];
    auto leg = node.state.leg;
    if (leg + 1 == q.locations.size()) {
      Plan plan;
      while (nodes[id].previous != none) {
        if (plan.steps.size() >= max_steps)
          throw Error("route_limit");
        if (plan.steps.size() % 128 == 0)
          budget.check();
        plan.steps.push_back(nodes[id].via);
        if (nodes[id].option != none)
          plan.options.push_back(std::move(options[nodes[id].option]));
        id = nodes[id].previous;
      }
      std::reverse(plan.steps.begin(), plan.steps.end());
      std::reverse(plan.options.begin(), plan.options.end());
      return plan;
    }
    // Without calendars, a cheaper label dominates any equally late or later arrival.
    auto [previous, fresh] = settled.try_emplace(node.state, node.elapsed);
    if (!fresh) {
      if (!deadline || node.elapsed >= previous->second)
        continue;
      previous->second = node.elapsed;
    }
    visit(stats, budget);
    const auto current = windows ? windows->index(node.state) : none;
    auto enqueue = [&](Step s, Options choices, Offsets earlier, uint16_t mask) {
      auto next = successor(g, s, mask);
      auto weight =
          cost + (schedule == Schedule::Earliest ? Cost{s.time} : cost_of(g, s, !choices.empty()));
      // A completed tree gives exact unblocked suffix costs for the two-stop repair.
      Cost suffix = repair && s.move != none
                        ? repair->index.distance_to_goal(next.entry)
                        : Cost(lower(g.lanes[next.entry].road, next.offset, next.leg));
      auto elapsed_bound = suffix.ms;
      if (suffix == infinity)
        return;
      auto bound = weight + suffix;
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
      if (schedule == Schedule::Continuous &&
          entry_window(g, q, s, choices, node.elapsed, extra).opening)
        return;
      if (windows) {
        const auto id = windows->index(next);
        if (id == none)
          return;
        const auto& row = windows->rows[id];
        auto duration = s.time + extra;
        if (row.to == Approach::unreachable)
          return;
        const auto& here = windows->rows[current];
        if (node.state.phase == Approach::Bypass) {
          if (here.controlled &&
              entry_window(g, q, s, choices, here.from, duration - s.time).opening > here.nominal)
            return;
          next.phase = Approach::Bypass;
        } else if (!here.advance(row, duration, continues(g, q.policy, s.entry, s.exit, s.move),
                                 node.state.phase, next.phase)) {
          next.phase = Approach::Bypass;
        }
        const auto price = row.bound(elapsed, next.phase);
        if (price == Approach::unreachable)
          return;
        elapsed_bound = std::max(elapsed_bound, row.to);
        suffix.ms = std::max(suffix.ms, price);
        if (queued)
          suffix.ms = std::max(suffix.ms, (*queued)(g.lanes[next.entry].road, next.offset, next.leg));
        bound = weight + suffix;
      }
      if (horizon && elapsed + reserve + elapsed_bound >= horizon)
        return;
      if (clocked) {
        if (!cycles.advance(node.state, s, next))
          return;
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
          if (!earlier.empty()) {
            next.timing = arrivals.size();
            arrivals.push_back(std::move(earlier));
          }
        } else if (!open_for_all(g, q, s, q.departure * 1000 + node.elapsed, arrivals[next.timing],
                                 reserve)) {
          return;
        }
        next.instant = elapsed;
        if (watched) {
          next.history = node.state.history;
          next.reversal = node.state.reversal;
          const bool track = watched->contains(junction(g.roads[s.road]));
          if (track || next.reversal != none) {
            size_t depth = 0;
            for (Id cursor = next.history; cursor != none; cursor = nodes[cursor].state.history) {
              if (++depth % 128 == 0)
                budget.check();
              const auto& before = nodes[cursor];
              const auto& prior = before.state;
              const bool same =
                  junction(g.roads[g.lanes[prior.entry].road]) == junction(g.roads[s.road]);
              if (!same && (next.reversal == none || cursor != next.reversal))
                continue;
              const auto& times = arrivals[prior.timing];
              Visit v{prior.entry,
                      prior.possible,
                      prior.offset,
                      prior.margin,
                      q.departure * 1000 + before.elapsed,
                      before.weight,
                      prior.reserve,
                      times.empty() ? 0 : -times.front()};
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
        }
      }
      auto found = settled.find(next);
      if (found != settled.end() && (!deadline || elapsed >= found->second))
        return;
      if (schedule == Schedule::Departure && !open_at(g, q.policy, s, q.departure * 1000, 1))
        return;
      if ((schedule == Schedule::Fixed || schedule == Schedule::Earliest) &&
          !open_at(g, q.policy, s, q.departure * 1000, horizon - suffix.ms))
        return;
      if (nodes.size() >= max_visits)
        throw Error("search_limit");
      Id option = none;
      if (!choices.empty()) {
        option = options.size();
        options.push_back(std::move(choices));
      }
      queue.emplace(deadline ? weight : bound, -weight, nodes.size());
      nodes.push_back({next, id, elapsed, s, option, node.weight + s.weight});
    };
    expand_choices(g, q, node, clocked, enqueue);
  }
  return {};
}

Plan timed_search(const Graph& g,
                  const Query& q,
                  const Budget& budget,
                  Stats& stats,
                  int64_t horizon,
                  bool with_traffic) {
  // Track histories only where equal-clock dominance produced a forbidden lap.
  Watch watched;
  if (with_traffic && destination_conflict(g, q, budget, horizon))
    return {};
  // A verified bypass with no reopening bounds the district we need to examine for a faster approach.
  if (stats.settled + probe_limit < max_visits &&
      std::none_of(q.locations.begin(), q.locations.end(), [&](const auto& p) {
        return p.opposite == none && !open_at_departure(g.roads[p.road], q.policy, q.departure);
      })) {
    auto bypass =
        forward(g, q, budget, stats, Schedule::Continuous, horizon, nullptr, nullptr, with_traffic);
    if (!bypass.steps.empty() && valid_at(g, q, bypass, budget, nullptr, true, with_traffic)) {
      int64_t ceiling = 1;
      for (const auto& step : bypass.steps)
        ceiling += step.weight;
      horizon = std::min(horizon, ceiling);
    }
  }
  auto windows = approaches(g, q, budget, stats, with_traffic, horizon);
  for (;;) {
    auto plan = forward(g, q, budget, stats, Schedule::Clock, horizon, nullptr,
                        watched.empty() ? nullptr : &watched, with_traffic, &windows);
    Id conflict = none;
    if (valid_at(g, q, plan, budget, &conflict, true, with_traffic))
      return plan;
    if (conflict == none || !watched.insert(junction(g.roads[conflict])).second)
      throw Error("invalid_plan");
  }
}

void apply_calendar(const Graph& g, const Query& q, const Budget& budget, Stats& stats, Plan& best) {
  if (!best.steps.empty() && (q.arrival_limit || (g.timed_modes & bit(q.policy.mode))) &&
      !valid_at(g, q, best, budget, nullptr, false)) {
    stats.scheduled_search = true;
    if (q.arrival_limit) {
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
    int64_t horizon = 0;
    if (!incumbent.steps.empty() && valid_at(g, q, incumbent, budget)) {
      for (const auto& step : incumbent.steps)
        horizon += step.weight;
      ++horizon;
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
      best = timed_search(g, q, budget, stats, horizon, false);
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
  if (queue_.size() >= 2 * max_visits)
    throw Error("search_limit");
  label = {weight, s.move, s.exit, epoch_, false};
  queue_.emplace_back(weight + g.weight_bound(anchor_, g.lanes[s.entry].road, profile_->mode),
                      -weight, s.entry);
  std::push_heap(queue_.begin(), queue_.end(), std::greater<Key>{});
}

void Tree::reanchor(const Graph& g, Id origin, const Budget& budget) {
  anchor_ = origin;
  size_t n = 0;
  for (auto [bound, negative, id] : queue_) {
    if (n % 256 == 0)
      budget.check();
    const auto& label = labels_[id];
    if (!label.settled && label.weight == -negative)
      queue_[n++] = {label.weight + g.weight_bound(anchor_, g.lanes[id].road, profile_->mode),
                     negative, id};
  }
  queue_.resize(n);
  std::make_heap(queue_.begin(), queue_.end(), std::greater<Key>{});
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
    if (label.epoch == epoch_ && label.settled)
      consider(s, label.weight);
  }

  // The settled suffixes remain exact after the fix moves. Re-key only the remaining frontier.
  auto threshold = [&] {
    Cost offset = infinity;
    for (const auto& [target, s] : first) {
      const auto& label = labels_[target];
      auto road = g.lanes[target].road;
      if ((label.epoch == epoch_ && label.settled) ||
          cost_of(g, s) + optimistic(g, road, 0, goal_) >= best)
        continue;
      offset = std::min(offset, cost_of(g, s) - g.weight_bound(anchor_, road, q.policy.mode));
    }
    return offset;
  };
  auto origin = q.locations.front().road;
  auto offset = threshold();
  if (offset != infinity && anchor_ != origin && !queue_.empty() &&
      std::get<0>(queue_.front()) + offset < best) {
    reanchor(g, origin, budget);
    offset = threshold();
  }

  size_t pops = 0;
  while (offset != infinity && !queue_.empty() && std::get<0>(queue_.front()) + offset < best) {
    if (++pops % 256 == 0)
      budget.check();
    std::pop_heap(queue_.begin(), queue_.end(), std::greater<Key>{});
    auto [bound, negative, id] = queue_.back();
    queue_.pop_back();
    auto cost = -negative;
    auto& current = labels_[id];
    if (current.settled || cost != current.weight)
      continue;
    visit(stats, budget);
    current.settled = true;
    auto prefix = first.find(id);
    if (prefix != first.end()) {
      consider(prefix->second, cost);
      offset = threshold();
    }
    for (auto move : g.lanes[id].incoming) {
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
    if (!traversal || label.epoch != epoch_ || !label.settled)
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
  auto live = [&] {
    try {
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
    best = forward_search();
  } else if (q.possible_lanes.empty() && overlay && goal_ == q.locations.back() &&
             profile_ == q.policy) {
    stats.overlay = stats.repaired = true;
    best = live();
  } else if (indexed || overlay) {
    stats.overlay = overlay;
    auto starts = sources(g, q, budget, stats, accelerator);
    if (!starts)
      best = forward_search();
    else if (!starts->seeds.empty())
      best = accelerator.solve(g, q, *starts, budget, stats);
    // New closures and delays cannot improve a competing suffix.
    if (starts && overlay && !unchanged_suffix(g, q, best, budget)) {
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
