#include "search.h"
#include "policy.h"
#include "traffic.h"

#include <algorithm>
#include <queue>
#include <tuple>
#include <unordered_set>

namespace valhalla::georgia::detail {
namespace {
constexpr int64_t infinity = std::numeric_limits<int64_t>::max();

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
  Id history = none;
  uint64_t traversed = 0;
  int64_t reserve = 0;
  bool operator==(const State&) const = default;
};
struct Hash {
  size_t operator()(const State& s) const {
    return (size_t(s.entry) * 23 + s.leg) * 65537 + s.offset + size_t(s.instant) * 179 +
           s.timing * 71 + s.possible * 997 + s.margin + size_t(s.history) * 43 +
           size_t(s.traversed) * 131 + size_t(s.reserve) * 283;
  }
};
struct Node {
  State state;
  Id previous;
  int64_t elapsed;
  Step via;
  Id option = none;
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

int64_t optimistic(const Graph& g, Id road, uint32_t offset, const Position& end) {
  const auto& r = g.roads[road];
  auto lower = [&](Id target, uint32_t end_offset) {
    return g.lower_bound(road, target) + int64_t(end_offset) * 36 / (10 * g.roads[target].speed);
  };
  int64_t bound = lower(end.road, end.offset);
  if (end.opposite != none)
    bound = std::min(bound, lower(end.opposite, g.roads[end.road].length() - end.offset));
  return std::max<int64_t>(0, bound - (int64_t(offset) * 36 + 10 * r.speed - 1) / (10 * r.speed));
}

// A loop can recover a missed change window but cannot wait out a ban.
bool redundant_lap(const Graph& g,
                   const Query& q,
                   Id first,
                   uint16_t entries,
                   uint32_t offset,
                   uint32_t margin,
                   int64_t arrival,
                   int64_t revisit,
                   const Step& next,
                   std::span<const LaneOption> choices) {
  const LaneOption single{next.entry, next.exit, next.move};
  if (choices.empty())
    choices = std::span(&single, 1);
  const auto finish = revisit + next.time;
  const auto& end = q.locations.back();
  const bool last = next.leg + 2 == q.locations.size() && end.lane == none;
  auto equivalent = [&](const LaneOption& option) {
    const auto direct =
        evaluate(g, q.policy, option.entry, option.exit, offset, next.end, option.movement, margin);
    // A temporary turn ban and a later entry closure cannot justify circling.
    // A middle lane closed for the entire interval can force a different approach.
    if (!direct || arrival + direct->time > finish ||
        !open_at(g, q.policy, *direct, arrival, finish - arrival + 1))
      return false;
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
      // Different target lanes are interchangeable only at an unrestricted destination.
      if (!last || (road != end.road && road != end.opposite))
        return false;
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
                   if (reachable || (s.move == none) != (next.move == none) || s.end != next.end)
                     return;
                   if (s.move != none && s.end - offset + next.margin < margin)
                     return;
                   reachable = options.empty()
                                   ? equivalent({s.entry, s.exit, s.move})
                                   : std::all_of(options.begin(), options.end(), equivalent);
                 });
  return reachable;
}

bool valid_at(const Graph& g,
              const Query& q,
              const Plan& plan,
              const Budget& budget,
              Id* conflict = nullptr,
              bool check_laps = true,
              bool with_traffic = false) {
  int64_t at = q.departure * 1000, reserve = 0;
  Offsets offsets;
  std::unordered_multimap<Id, std::pair<size_t, int64_t>> history;
  for (size_t i = 0; i < plan.steps.size(); ++i) {
    if (i % 128 == 0)
      budget.check();
    const auto& s = plan.steps[i];
    if (check_laps) {
      if (i && plan.steps[i - 1].leg != s.leg)
        history.clear();
      // A detour must also pass the no-wait check before it bounds a search.
      auto [first, end] = history.equal_range(s.road);
      for (; first != end; ++first) {
        auto [j, arrival] = first->second;
        uint16_t entries = 0;
        if (j < plan.options.size())
          for (auto lane : plan.options[j])
            entries |= bit(lane.entry - g.roads[s.road].first);
        const auto& earlier = plan.steps[j];
        std::span<const LaneOption> choices;
        if (i < plan.options.size())
          choices = plan.options[i];
        if (redundant_lap(g, q, earlier.entry, entries, earlier.start, earlier.margin, arrival, at, s,
                          choices)) {
          if (conflict)
            *conflict = s.road;
          return false;
        }
      }
      history.emplace(s.road, std::pair{i, at});
    }
    if (with_traffic)
      reserve += q.policy.traffic->impact(s, q.policy.mode).penalty;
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

enum class Schedule : uint8_t { Ignore, Departure, Fixed, Earliest, Deadline, Clock };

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

// Truncated reverse Dijkstra bounds remaining travel plus queues even on a partial search.
std::vector<int64_t>
reserved_suffix(const Graph& g, const Query& q, const Budget& budget, Stats& stats) {
  using Item = std::pair<int64_t, Id>;
  std::priority_queue<Item, std::vector<Item>, std::greater<Item>> pending;
  std::vector<int64_t> distance(g.lanes.size(), infinity);
  auto relax = [&](const Step& step, int64_t tail) {
    auto ms = tail + step.time + q.policy.traffic->impact(step, q.policy.mode).penalty;
    if (ms < distance[step.entry]) {
      distance[step.entry] = ms;
      pending.emplace(ms, step.entry);
    }
  };
  directions(g, q.locations.back(), [&](const Position& target) {
    const auto& r = g.roads[target.road];
    for (Id entry = r.first; entry < r.limit; ++entry)
      for (Id exit = r.first; exit < r.limit; ++exit)
        if (target.lane == none || target.lane == exit)
          if (auto s = evaluate(g, q.policy, entry, exit, 0, target.offset))
            relax(*s, 0);
  });
  const auto limit = stats.settled + (max_visits - stats.settled) / 8;
  size_t work = 0;
  while (!pending.empty()) {
    auto [ms, id] = pending.top();
    if (stats.settled >= limit || pending.size() >= max_visits / 4) {
      // Only the minimum pending distance is guaranteed for unsettled lanes.
      for (auto& d : distance)
        d = std::min(d, ms);
      break;
    }
    pending.pop();
    if (++work % 256 == 0)
      budget.check();
    if (ms != distance[id])
      continue;
    visit(stats, budget);
    for (auto m : g.lanes[id].incoming) {
      if (++work % 256 == 0)
        budget.check();
      auto exit = g.moves[m].from;
      const auto& r = g.roads[g.lanes[exit].road];
      for (Id entry = r.first; entry < r.limit; ++entry)
        if (auto s = evaluate(g, q.policy, entry, exit, 0, r.length(), m))
          relax(*s, ms);
    }
  }
  return distance;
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
             const std::unordered_set<Id>* watched = nullptr,
             bool with_traffic = false,
             std::span<const int64_t> reserved = {}) {
  using Key = std::tuple<Cost, Cost, Id>;
  std::priority_queue<Key, std::vector<Key>, std::greater<Key>> queue;
  std::vector<Node> nodes;
  std::unordered_map<State, int64_t, Hash> settled;
  const bool deadline = schedule == Schedule::Deadline;
  const bool clocked = schedule == Schedule::Clock;
  CycleMask cycles;
  if (clocked)
    cycles.build(g, q);
  std::vector<Offsets> arrivals(1);
  std::vector<Options> options;
  directions(g, q.locations.front(), [&](const Position& start) {
    const auto& r = g.roads[start.road];
    uint16_t mask = 0;
    for (Id lane : q.possible_lanes)
      mask |= bit(lane - r.first);
    for (Id entry = r.first; entry < r.limit; ++entry) {
      if (mask && entry != q.possible_lanes.front())
        continue;
      if (start.lane == none || start.lane == entry) {
        queue.emplace(0, 0, nodes.size());
        nodes.push_back({{entry, start.offset, 0, 0, mask, 0, q.origin_margin}, none, 0, {}});
      }
    }
  });
  while (!queue.empty()) {
    // A sealed goal may be much cheaper to search in reverse.
    if (repair && nodes.size() >= 8192) {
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
    auto enqueue = [&](Step s, Options choices, Offsets earlier, uint16_t mask) {
      State next;
      if (s.move == none) {
        next = {s.exit, s.end, leg + 1};
      } else {
        next = {g.moves[s.move].to, 0, leg};
      }
      next.possible = mask;
      // Passing a stop on this road supplies no new position fix.
      if (s.move == none)
        next.margin = s.margin;
      else if (s.end - s.start < s.margin)
        next.margin = s.margin - (s.end - s.start);
      auto weight =
          cost + (schedule == Schedule::Earliest ? Cost{s.time} : cost_of(g, s, !choices.empty()));
      // A completed tree gives exact unblocked suffix costs for the two-stop repair.
      Cost suffix =
          repair && s.move != none
              ? repair->index.distance_to_goal(next.entry)
              : Cost(optimistic(g, g.lanes[next.entry].road, next.offset, q.locations.back()));
      auto elapsed_bound = suffix.ms;
      if (!reserved.empty() && s.move != none && leg + 2 == q.locations.size()) {
        suffix.ms = std::max(suffix.ms, reserved[next.entry]);
        // The first pass scores congestion but tests deadlines on the nominal clock.
        if (with_traffic)
          elapsed_bound = suffix.ms;
      }
      if (suffix == infinity)
        return;
      auto bound = weight + suffix;
      // A later arrival can catch an opening, but a queue grants no access.
      auto elapsed = node.elapsed + s.time;
      if (with_traffic) {
        auto extra = q.policy.traffic->impact(s, q.policy.mode).penalty;
        if (clocked)
          next.reserve = node.state.reserve + extra;
        else
          elapsed += extra;
      }
      if (horizon && elapsed + next.reserve + elapsed_bound >= horizon)
        return;
      if (clocked) {
        if (!cycles.advance(node.state, s, next))
          return;
        next.timing = node.state.timing;
        if (node.state.possible) {
          if (next.reserve) {
            for (const auto& option : choices) {
              auto variant = evaluate(g, q.policy, option.entry, option.exit, s.start, s.end,
                                      option.movement, s.margin);
              if (!variant ||
                  !open_at(g, q.policy, *variant, q.departure * 1000 + node.elapsed, 0, next.reserve))
                return;
            }
          }
          if (!earlier.empty()) {
            next.timing = arrivals.size();
            arrivals.push_back(std::move(earlier));
          }
        } else if (!open_for_all(g, q, s, q.departure * 1000 + node.elapsed, arrivals[next.timing],
                                 next.reserve)) {
          return;
        }
        next.instant = elapsed;
        if (watched) {
          next.history = node.state.history;
          if (watched->contains(s.road)) {
            size_t depth = 0;
            for (Id cursor = next.history; cursor != none; cursor = nodes[cursor].state.history) {
              if (++depth % 128 == 0)
                budget.check();
              const auto& before = nodes[cursor];
              const auto& prior = before.state;
              if (g.lanes[prior.entry].road == s.road &&
                  redundant_lap(g, q, prior.entry, prior.possible, prior.offset, prior.margin,
                                q.departure * 1000 + before.elapsed,
                                q.departure * 1000 + node.elapsed, s, choices))
                return;
            }
            next.history = id;
          }
          if (next.leg != leg)
            next.history = none;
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
      nodes.push_back({next, id, elapsed, s, option});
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
  std::unordered_set<Id> watched;
  std::vector<int64_t> reserved;
  if (with_traffic && destination_conflict(g, q, budget, horizon))
    return {};
  if (q.policy.traffic)
    reserved = reserved_suffix(g, q, budget, stats);
  for (;;) {
    auto plan = forward(g, q, budget, stats, Schedule::Clock, horizon, nullptr,
                        watched.empty() ? nullptr : &watched, with_traffic, reserved);
    Id conflict = none;
    if (valid_at(g, q, plan, budget, &conflict, true, with_traffic))
      return plan;
    if (conflict == none || !watched.insert(conflict).second)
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
    auto incumbent = forward(g, q, budget, stats, Schedule::Departure, 0);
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

  while (offset != infinity && !queue_.empty() && std::get<0>(queue_.front()) + offset < best) {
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
