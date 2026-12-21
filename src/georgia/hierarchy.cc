#include "hierarchy.h"
#include "policy.h"

#include <algorithm>
#include <queue>

namespace valhalla::georgia::detail {
namespace {
constexpr int64_t unreached = std::numeric_limits<int64_t>::max();
constexpr size_t max_arcs = 6'000'000;
constexpr size_t max_degree = 4096;
using Key = std::pair<Cost, Id>;

// Overlap the independent reads of scattered arcs, labels and geometry on large surveys.
inline void prefetch([[maybe_unused]] const void* address) {
#if defined(__GNUC__) || defined(__clang__)
  __builtin_prefetch(address);
#endif
}

struct Vertex {
  std::vector<Id> in, out;
  uint32_t depth = 0;
};

class Builder {
public:
  Builder(const Graph& graph, const Policy& policy, const Budget& budget)
      : g(graph), budget(budget), vertices(g.lanes.size()), distance(g.lanes.size(), unreached) {
    h.policy = policy;
    h.roads.reserve(vertices.size());
    h.up.resize(vertices.size());
    h.down.resize(vertices.size());
  }

  Hierarchy run() {
    for (Id id = 0; id < vertices.size(); ++id) {
      const auto& lane = g.lanes[id];
      h.roads.push_back(lane.road);
      const auto& road = g.roads[lane.road];
      for (Id exit = road.first; exit < road.limit; ++exit) {
        for (auto movement : g.lanes[exit].outgoing) {
          tick();
          if (auto s = evaluate(g, h.policy, id, exit, 0, road.length(), movement))
            insert({id, g.moves[movement].to, cost_of(g, *s), movement, none, exit, s->end,
                    static_cast<uint32_t>(s->travel), static_cast<uint32_t>(s->time)});
        }
      }
    }
    std::priority_queue<Key, std::vector<Key>, std::greater<Key>> order;
    for (Id id = 0; id < vertices.size(); ++id)
      order.emplace(priority(id), id);
    // Stop before dense separators start generating more shortcuts than they save.
    while (!order.empty() && work < 64 * vertices.size()) {
      auto [score, id] = order.top();
      order.pop();
      tick();
      auto now = priority(id);
      if (score < now && !order.empty() && now > order.top().first)
        order.emplace(now, id);
      else if (fits(id))
        contract(id);
      else {
        order.emplace(now, id);
        break;
      }
    }
    h.core.resize(vertices.size(), none);
    std::vector<Id> residual;
    residual.reserve(order.size());
    size_t count = 0;
    while (!order.empty()) {
      auto id = order.top().second;
      order.pop();
      tick();
      h.core[id] = residual.size();
      residual.push_back(id);
      count += vertices[id].out.size() + vertices[id].in.size();
    }
    h.links.reserve(count);
    h.ranges.reserve(residual.size());
    for (Id id : residual) {
      tick();
      Id begin = h.links.size();
      for (Id edge : vertices[id].out) {
        tick();
        const auto& arc = h.arcs[edge];
        h.links.push_back({arc.weight, arc.to, edge});
      }
      Id split = h.links.size();
      for (Id edge : vertices[id].in) {
        tick();
        const auto& arc = h.arcs[edge];
        h.links.push_back({arc.weight, arc.from, edge});
      }
      h.ranges.push_back({begin, split, static_cast<Id>(h.links.size())});
      vertices[id] = {};
    }
    h.prepare_bounds(g, residual, budget);
    budget.check();
    return std::move(h);
  }

private:
  void tick() {
    if (++work % 4096 == 0) {
      budget.check();
      if (work >= 500000000)
        throw Error("index_limit");
    }
  }

  int64_t priority(Id id) const {
    const auto& v = vertices[id];
    const int64_t in = v.in.size(), out = v.out.size();
    return (in * out - in - out) * 4 + v.depth * 3;
  }

  // Each half of a simple path has at most one arc per lane. The meeting test doubles both.
  int64_t max_weight() const {
    return unreached / (8 * int64_t(vertices.size()) + 8);
  }

  // A contraction is optional. Leave the remaining lanes connected if its shortcuts might not fit.
  bool fits(Id id) const {
    const auto& via = vertices[id];
    if (via.in.size() * via.out.size() > max_arcs - h.arcs.size())
      return false;
    int64_t longest = 0;
    for (Id i : via.in) {
      const auto& left = h.arcs[i];
      if (vertices[left.from].out.size() + via.out.size() > max_degree)
        return false;
      longest = std::max(longest, left.weight.ms);
    }
    for (Id i : via.out) {
      const auto& right = h.arcs[i];
      if (vertices[right.to].in.size() + via.in.size() > max_degree ||
          longest + right.weight.ms > max_weight())
        return false;
    }
    return true;
  }

  void insert(const Arc& arc) {
    if (arc.weight.ms > max_weight())
      throw Error("index_limit");
    if (arc.from == arc.to)
      return;
    auto& out = vertices[arc.from].out;
    if (out.size() >= 64)
      budget.check();
    for (Id old : out) {
      if (h.arcs[old].to == arc.to) {
        // Active arcs are never children of a shortcut until their endpoint is contracted.
        if (arc.weight < h.arcs[old].weight)
          h.arcs[old] = arc;
        return;
      }
    }
    auto& in = vertices[arc.to].in;
    if (h.arcs.size() >= max_arcs || out.size() >= max_degree || in.size() >= max_degree)
      throw Error("index_limit");
    out.push_back(h.arcs.size());
    in.push_back(h.arcs.size());
    h.arcs.push_back(arc);
  }

  // A bounded witness search can only miss a shortcut reduction. Every retained path stays exact.
  void witnesses(Id start, Id avoid, Cost limit) {
    for (auto id : touched)
      distance[id] = unreached;
    touched.clear();
    queue.clear();
    queue.emplace_back(0, start);
    distance[start] = 0;
    touched.push_back(start);
    for (int n = 0; n < 64 && !queue.empty(); ++n) {
      std::pop_heap(queue.begin(), queue.end(), std::greater<Key>());
      auto [cost, node] = queue.back();
      queue.pop_back();
      if (cost != distance[node])
        continue;
      for (auto m : vertices[node].out) {
        tick();
        const auto& arc = h.arcs[m];
        auto next = cost + arc.weight;
        if (arc.to == avoid || next > limit || next >= distance[arc.to])
          continue;
        if (distance[arc.to] == unreached)
          touched.push_back(arc.to);
        distance[arc.to] = next;
        queue.emplace_back(next, arc.to);
        std::push_heap(queue.begin(), queue.end(), std::greater<Key>());
      }
    }
  }

  void contract(Id id) {
    h.contracted.push_back(id);
    auto& via = vertices[id];
    Cost longest;
    for (auto m : via.out)
      longest = std::max(longest, h.arcs[m].weight);
    for (auto left : via.in) {
      if (via.out.empty())
        break;
      const auto a = h.arcs[left];
      witnesses(a.from, id, a.weight + longest);
      for (auto right : via.out) {
        tick();
        const auto b = h.arcs[right];
        const auto cost = a.weight + b.weight;
        if (cost < distance[b.to])
          insert({a.from, b.to, cost, left, right});
      }
    }
    for (auto m : via.in) {
      auto& other = vertices[h.arcs[m].from];
      std::erase(other.out, m);
      other.depth = std::max(other.depth, via.depth + 1);
    }
    for (auto m : via.out) {
      auto& other = vertices[h.arcs[m].to];
      std::erase(other.in, m);
      other.depth = std::max(other.depth, via.depth + 1);
    }
    h.up[id] = std::move(via.out);
    h.down[id] = std::move(via.in);
  }

  const Graph& g;
  const Budget& budget;
  Hierarchy h;
  std::vector<Vertex> vertices;
  std::vector<Cost> distance;
  std::vector<Id> touched;
  std::vector<Key> queue;
  uint32_t work = 0;
};
} // namespace

std::shared_ptr<const Hierarchy>
Hierarchy::build(const Graph& g, const Policy& policy, const Budget& budget) {
  return std::make_shared<Hierarchy>(Builder(g, policy, budget).run());
}

void IndexedSearch::Search::begin(size_t n) {
  queue.clear();
  boundary.clear();
  if (++epoch == 0) {
    labels.clear();
    ++epoch;
  }
  labels.resize(n);
}

bool IndexedSearch::Search::try_visit(size_t capacity,
                                      Id lane,
                                      Cost cost,
                                      Id arc,
                                      Id seed,
                                      Cost bound) {
  auto& label = labels[lane];
  if (label.epoch == epoch && label.weight <= cost)
    return true;
  Id slot = label.epoch == epoch ? label.slot : none;
  if (slot == none && queue.size() >= capacity)
    return false;
  label = {cost, arc, seed, epoch, slot};
  queue.improve(labels, lane, cost + bound);
  return true;
}

void IndexedSearch::approach(Search& side, bool backward, Solution& answer, Visits& visits) {
  const auto& h = *index_;
  while (!side.queue.empty()) {
    const auto [cost, negative, order, id] = side.pop();
    if (cost >= answer.weight)
      break;
    visits.count();
    if (!backward) {
      const auto& suffix = reverse_.labels[id];
      if (suffix.epoch == reverse_.epoch && cost + suffix.weight < answer.weight) {
        answer.weight = cost + suffix.weight;
        answer.joint = id;
      }
      if (sweep_ == Sweep::Complete)
        continue;
    }
    if (h.core[id] != none) {
      side.boundary.push_back(id);
      continue;
    }
    const auto& edges = backward ? h.down[id] : h.up[id];
    for (Id edge : edges)
      prefetch(&h.arcs[edge]);
    for (Id edge : edges) {
      const auto& arc = h.arcs[edge];
      side.visit(backward ? arc.from : arc.to, cost + arc.weight, edge);
    }
  }
}

// Slice the sweep across calls and publish only a complete tree.
void IndexedSearch::advance_tree(const Graph& g, Visits& visits) {
  using namespace std::chrono;
  const auto& h = *index_;
  auto& stats = visits.stats;
  const auto now = Clock::now();
  if (visits.budget.deadline - now < milliseconds(10))
    return;
  auto pause = [&] {
    return stats.maintenance >= 4096 ||
           (stats.maintenance % 32 == 0 && Clock::now() - now >= milliseconds(1));
  };
  // A failed optional sweep cannot invalidate a route or restart on every fix.
  auto abandon = [&] {
    staging_ = {};
    sweep_ = Sweep::Abandoned;
  };
  if (sweep_ == Sweep::Idle) {
    // First-touching a large label array also belongs to the maintenance slice.
    staging_.labels.reserve(h.roads.size());
    while (staging_.labels.size() < h.roads.size()) {
      if (pause())
        return;
      if (stats.maintenance % 32 == 0)
        visits.budget.check();
      ++stats.maintenance;
      staging_.labels.resize(std::min(h.roads.size(), staging_.labels.size() + 64));
    }
    staging_.begin(h.roads.size());
    for (Id i = 0; i < ends_.size(); ++i)
      if (!staging_.try_visit(staging_limit_, ends_[i].entry, cost_of(g, ends_[i]), none, i))
        return abandon();
    remaining_ = h.contracted.size();
    sweep_ = Sweep::Warming;
  }
  while (!staging_.queue.empty() || remaining_) {
    if (pause())
      return;
    visits.count();
    ++stats.maintenance;
    if (!staging_.queue.empty()) {
      const auto [cost, negative, order, id] = staging_.pop();
      if (h.core[id] != none) {
        for (const auto& link : h.neighbours(h.core[id], true))
          if (!staging_.try_visit(staging_limit_, link.next, cost + link.weight, link.arc))
            return abandon();
      } else {
        for (Id edge : h.down[id]) {
          const auto& arc = h.arcs[edge];
          if (!staging_.try_visit(staging_limit_, arc.from, cost + arc.weight, edge))
            return abandon();
        }
      }
      continue;
    }
    // All core distances are final. Each remaining lane only needs its higher neighbours.
    Id id = h.contracted[--remaining_];
    auto& label = staging_.labels[id];
    for (Id edge : h.up[id]) {
      const auto& arc = h.arcs[edge];
      const auto& via = staging_.labels[arc.to];
      if (via.epoch == staging_.epoch &&
          (label.epoch != staging_.epoch || label.weight > arc.weight + via.weight))
        label = {arc.weight + via.weight, edge, none, staging_.epoch};
    }
  }
  std::swap(staging_, reverse_);
  sweep_ = Sweep::Complete;
}

void IndexedSearch::connect(Solution& answer, Visits& visits) {
  const auto& h = *index_;
  ++visits.stats.core_searches;
  // Each lane reaching the core is a possible endpoint, at its own partial-route cost.
  auto envelope = [&](const Search& side, bool backward) {
    std::array<int32_t, 2 * landmarks> limits;
    if (h.bounds.empty())
      return decltype(limits){};
    // Clamp upper envelopes before narrowing. This only weakens the lower bound.
    // Start offsets stay in [-cap, 0] and goal offsets in [0, cap].
    limits.fill(backward ? std::numeric_limits<int32_t>::max() : 0);
    uint32_t count = 0;
    for (Id id : side.boundary) {
      if (++count % 128 == 0)
        visits.budget.check();
      const auto& row = h.bounds[h.core[id]];
      for (size_t i = 0; i < row.size(); ++i) {
        const int64_t value = backward ? row[i] : -row[i];
        limits[i] =
            static_cast<int32_t>(std::min<int64_t>(limits[i], value + side.labels[id].weight.ms));
      }
    }
    return limits;
  };
  const auto start = envelope(forward_, false);
  const auto end = envelope(reverse_, true);
  auto potential = [&](Id id) {
    if (h.bounds.empty())
      return int64_t{0};
    const auto& row = h.bounds[h.core[id]];
    int32_t from = 0, to = 0;
    for (size_t i = 0; i < row.size(); ++i) {
      from = std::max(from, start[i] + row[i]);
      to = std::max(to, end[i] - row[i]);
    }
    return int64_t{to} - from;
  };

  // Opposite potentials cancel at the meeting lane. Doubling costs avoids rounding half-ms.
  auto seed = [&](Search& side, bool backward) {
    // The upward search may have stopped at an incumbent before exhausting the queue.
    side.queue.reset(side.labels, visits.budget);
    for (Id id : side.boundary) {
      if (!(side.queue.size() % 128))
        visits.budget.check();
      auto cost = side.labels[id].weight;
      auto p = potential(id);
      side.queue.improve(side.labels, id, cost + cost + (backward ? -p : p));
    }
  };
  seed(forward_, false);
  seed(reverse_, true);
  bool backward = false;
  while (!forward_.queue.empty() && !reverse_.queue.empty()) {
    const auto left = forward_.queue.minimum();
    const auto right = reverse_.queue.minimum();
    if (answer.weight != unreached && left + right >= answer.weight + answer.weight)
      break;
    backward = left == right ? !backward : right < left;
    auto& side = backward ? reverse_ : forward_;
    const auto& other = backward ? forward_ : reverse_;
    const auto [key, negative, order, id] = side.pop();
    visits.count();
    auto candidates = h.neighbours(h.core[id], backward);
    for (const auto& link : candidates) {
      prefetch(&side.labels[link.next]);
      prefetch(&other.labels[link.next]);
      if (!h.bounds.empty())
        prefetch(&h.bounds[h.core[link.next]]);
    }
    for (const auto& [weight, next, edge] : candidates) {
      auto cost = weight - negative;
      const auto& old = side.labels[next];
      if (cost >= answer.weight || (old.epoch == side.epoch && cost >= old.weight))
        continue;
      auto following = h.neighbours(h.core[next], backward);
      if (!following.empty())
        prefetch(following.data());
      auto p = potential(next);
      side.visit(next, cost, edge, none, cost + (backward ? -p : p));
      const auto& opposite = other.labels[next];
      if (opposite.epoch == other.epoch && cost + opposite.weight < answer.weight) {
        answer.weight = cost + opposite.weight;
        answer.joint = next;
      }
    }
  }
}

bool IndexedSearch::base_for(const Policy& p) const {
  if (!index_ || (p.blocked_roads.empty() && p.blocked_lanes.empty() && p.blocked_moves.empty() &&
                  p.delays.empty() && !p.traffic))
    return false;
  // Only restrictions and nonnegative costs may be added. Compare all grants.
  Policy base = p;
  base.blocked_roads.clear();
  base.blocked_lanes.clear();
  base.blocked_moves.clear();
  base.delays.clear();
  base.traffic.reset();
  return matches(base);
}

Plan IndexedSearch::solve(const Graph& g,
                          const Query& q,
                          const Origins& starts,
                          const Budget& budget,
                          Stats& stats) {
  stats.indexed = true;
  const auto& goal = q.locations.back();
  const bool same = goal_ == goal;
  stats.reused_destination = has_tree(goal);
  Visits visits{budget, stats};
  Solution answer;
  if (!stats.reused_destination) {
    if (!same)
      sweep_ = Sweep::Idle;
    goal_ = {};
    reverse_.begin(g.lanes.size());
    ends_.clear();
    for (auto road : {goal.road, goal.opposite}) {
      if (road == none)
        continue;
      const auto& r = g.roads[road];
      auto end = road == goal.road ? goal.offset : r.length() - goal.offset;
      for (Id entry = r.first; entry < r.limit; ++entry) {
        for (Id exit = r.first; exit < r.limit; ++exit) {
          if (goal.lane != none && goal.lane != exit)
            continue;
          if (auto s = evaluate(g, index_->policy, entry, exit, 0, end)) {
            reverse_.visit(entry, cost_of(g, *s), none, ends_.size());
            ends_.push_back(*s);
          }
        }
      }
    }
    approach(reverse_, true, answer, visits);
    goal_ = goal;
  }
  forward_.begin(g.lanes.size());
  for (Id i : starts.seeds) {
    const auto& seed = starts.prefixes[i];
    if (seed.step.move != none && !ends_.empty())
      forward_.visit(g.moves[seed.step.move].to, seed.weight, none, i);
    else if (seed.step.move == none && seed.weight < answer.weight) {
      answer.weight = seed.weight;
      answer.direct = i;
    }
  }
  approach(forward_, false, answer, visits);
  if (!forward_.boundary.empty() && !reverse_.boundary.empty())
    connect(answer, visits);
  auto plan = reconstruct(g, starts, answer, budget);
  if (same && !stats.reused_destination && sweep_ != Sweep::Abandoned && q.reroute &&
      !plan.steps.empty()) {
    try {
      advance_tree(g, visits);
    } catch (...) {
      sweep_ = Sweep::Idle;
      throw;
    }
  }
  return plan;
}

Plan Origins::recover(Id id, const Budget& budget) const {
  Plan result;
  while (id != none) {
    if (result.steps.size() >= max_steps)
      throw IndexedPathLimit{};
    if (result.steps.size() % 128 == 0)
      budget.check();
    const auto& via = prefixes[id];
    result.steps.push_back(via.step);
    if (!via.choices.empty())
      result.options.push_back(via.choices);
    id = via.previous;
  }
  std::reverse(result.steps.begin(), result.steps.end());
  std::reverse(result.options.begin(), result.options.end());
  return result;
}

Plan IndexedSearch::reconstruct(const Graph& g,
                                const Origins& starts,
                                const Solution& answer,
                                const Budget& budget) const {
  const auto& h = *index_;
  const auto [best, joint, direct] = answer;
  if (joint == none)
    return starts.recover(direct, budget);

  std::vector<Id> stack;
  auto cursor = joint;
  while (forward_.labels[cursor].arc != none) {
    Id arc = forward_.labels[cursor].arc;
    stack.push_back(arc);
    if (stack.size() > max_steps)
      throw IndexedPathLimit{};
    cursor = h.arcs[arc].from;
  }
  Id seed = forward_.labels[cursor].seed;
  auto result = starts.recover(seed, budget);
  auto remaining = best - starts.prefixes[seed].weight;
  Id entry = g.moves[result.steps.back().move].to;
  cursor = joint;
  while (!stack.empty() || reverse_.labels[cursor].arc != none) {
    if (stack.empty()) {
      Id arc = reverse_.labels[cursor].arc;
      stack.push_back(arc);
      cursor = h.arcs[arc].to;
      prefetch(&reverse_.labels[cursor]);
    }
    Id id = stack.back();
    stack.pop_back();
    const auto& arc = h.arcs[id];
    if (result.steps.size() + stack.size() >= max_steps)
      throw IndexedPathLimit{};
    if (arc.right != none) {
      prefetch(&h.arcs[arc.left]);
      prefetch(&h.arcs[arc.right]);
      stack.push_back(arc.right);
      stack.push_back(arc.left);
      continue;
    }
    if (result.steps.size() % 64 == 0)
      budget.check();
    if (arc.from != entry || arc.exit == none)
      throw Error("invalid_plan");
    const auto& section = g.roads[h.roads[entry]];
    prefetch(&section);
    prefetch(section.deltas.data());
    prefetch(&g.continuations[arc.exit]);
    result.steps.push_back({entry, arc.exit, arc.left, 0, arc.length, h.roads[entry], arc.travel,
                            arc.time, arc.weight.ms});
    entry = arc.to;
    remaining = remaining - arc.weight;
  }
  if (result.steps.size() >= max_steps)
    throw IndexedPathLimit{};
  const auto& last = ends_[reverse_.labels[cursor].seed];
  if (cost_of(g, last) != remaining || entry != last.entry)
    throw Error("invalid_plan");
  result.steps.push_back(last);
  return result;
}
} // namespace valhalla::georgia::detail
