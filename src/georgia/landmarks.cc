#include "hierarchy.h"
#include "policy.h"

#include <algorithm>
#include <queue>

namespace valhalla::georgia::detail {

namespace {
// A landmark on a disconnected road gives the same saturated bound across the city.
template <class Neighbours, class Tick>
std::vector<uint8_t> majority_component(size_t size, const Neighbours& neighbours, const Tick& tick) {
  std::vector<uint8_t> seen(size);
  std::vector<Id> order;
  order.reserve(size);
  std::vector<std::pair<Id, bool>> stack;
  for (Id root = 0; root < size; ++root) {
    if (seen[root])
      continue;
    stack.emplace_back(root, false);
    while (!stack.empty()) {
      tick();
      auto [v, finish] = stack.back();
      stack.pop_back();
      if (finish) {
        order.push_back(v);
        continue;
      }
      if (seen[v])
        continue;
      seen[v] = 1;
      stack.emplace_back(v, true);
      neighbours(v, false, [&](Id next, int64_t) {
        tick();
        if (!seen[next])
          stack.emplace_back(next, false);
      });
    }
  }

  std::vector<Id> group;
  while (order.size() > size / 2) {
    tick();
    auto root = order.back();
    order.pop_back();
    if (!seen[root])
      continue;
    group.clear();
    group.push_back(root);
    seen[root] = 0;
    for (size_t i = 0; i < group.size(); ++i) {
      tick();
      neighbours(group[i], true, [&](Id next, int64_t) {
        tick();
        if (seen[next]) {
          seen[next] = 0;
          group.push_back(next);
        }
      });
    }
    if (group.size() > size / 2) {
      std::fill(seen.begin(), seen.end(), 0);
      for (auto id : group)
        seen[id] = 1;
      return seen;
    }
  }
  return {};
}

template <size_t Columns, class PointAt, class Neighbours>
void build_landmarks(std::vector<std::array<int32_t, Columns>>& bounds,
                     size_t size,
                     const PointAt& point_at,
                     const Neighbours& neighbours,
                     const Budget* budget) {
  static_assert(Columns % 2 == 0 && Columns <= 2 * landmarks);
  if (size < 32)
    return;
  bounds.resize(size);
  size_t work = 0;
  auto tick = [&] {
    if (budget && ++work % 4096 == 0)
      budget->check();
  };
  constexpr int32_t cap = std::numeric_limits<int32_t>::max();
  constexpr int directions[landmarks][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1},
                                            {-1, 0},  {1, 0},  {0, 1}, {0, -1}};
  const auto main = majority_component(size, neighbours, tick);
  using Key = std::pair<int32_t, Id>;
  std::vector<Id> selected;
  for (const auto& [dx, dy] : directions) {
    if (selected.size() == Columns / 2)
      break;
    Id pivot = none;
    int64_t extreme = std::numeric_limits<int64_t>::min();
    for (Id id = 0; id < size; ++id) {
      tick();
      if (!main.empty() && !main[id])
        continue;
      auto p = point_at(id);
      if (!p)
        continue;
      int64_t score = dx * p->lon_e6 + dy * p->lat_e6;
      if (score <= extreme || std::find(selected.begin(), selected.end(), id) != selected.end())
        continue;
      pivot = id;
      extreme = score;
    }
    if (pivot == none)
      break;
    for (bool reverse : {false, true}) {
      size_t col = 2 * selected.size() + reverse;
      for (auto& row : bounds) {
        tick();
        row[col] = cap;
      }
      bounds[pivot][col] = 0;
      std::priority_queue<Key, std::vector<Key>, std::greater<Key>> queue;
      queue.emplace(0, pivot);
      while (!queue.empty()) {
        tick();
        const auto cost = queue.top().first;
        const auto r = queue.top().second;
        queue.pop();
        if (bounds[r][col] != cost)
          continue;
        neighbours(r, reverse, [&](Id next, int64_t weight) {
          tick();
          auto candidate = cost + weight;
          if (candidate < bounds[next][col]) {
            bounds[next][col] = static_cast<int32_t>(candidate);
            queue.emplace(candidate, next);
          }
        });
      }
      // Translate reverse distances to [0, cap] so all differences fit signed 32-bit lanes.
      if (reverse)
        for (auto& row : bounds) {
          tick();
          row[col] = cap - row[col];
        }
    }
    selected.push_back(pivot);
  }
}

template <size_t Columns>
int64_t estimate(const std::vector<std::array<int32_t, Columns>>& rows, Id from, Id to) {
  if (rows.empty())
    return 0;
  int32_t result = 0;
  for (size_t i = 0; i < Columns; ++i)
    result = std::max(result, rows[to][i] - rows[from][i]);
  return result;
}

} // namespace

void Graph::prepare_bounds() {
  auto prepare = [&](auto& rows, uint16_t access, Mode mode) {
    if (access &&
        std::none_of(roads.begin(), roads.end(), [&](const Road& r) { return r.access & access; }))
      return;
    std::vector<int64_t> weights;
    weights.reserve(roads.size());
    for (const auto& r : roads)
      weights.push_back(access ? minimum_weight(r, mode)
                               : (int64_t(r.length()) * 36 + 10 * r.speed - 1) / (10 * r.speed));
    auto point = [&](Id r) -> std::optional<Point> {
      const auto& lane = lanes[roads[r].first];
      if ((access && !(roads[r].access & access)) || lane.incoming.empty() || lane.outgoing.empty())
        return {};
      return roads[r].shape.front();
    };
    auto neighbours = [&](Id r, bool reverse, const auto& relax) {
      for (auto i = roads[r].first; i < roads[r].limit; ++i) {
        for (auto m : (reverse ? lanes[i].incoming : lanes[i].outgoing)) {
          const auto& movement = moves[m];
          if (access && !(movement.access & access))
            continue;
          Id next = lanes[reverse ? movement.from : movement.to].road;
          relax(next, weights[lanes[movement.from].road] + 1000 * movement.delay_s);
        }
      }
    };
    build_landmarks(rows, roads.size(), point, neighbours, nullptr);
  };
  // The unrestricted time table is also the lower bound for meeting deadlines.
  prepare(bounds, 0, Mode::Auto);
  // A hiker pays at least the pedestrian cost along every common traversal.
  prepare(walking_bounds, bit(Mode::Pedestrian) | bit(Mode::Hiking), Mode::Pedestrian);
  prepare(cycling_bounds, bit(Mode::Bicycle), Mode::Bicycle);
}

void Hierarchy::prepare_bounds(const Graph& graph,
                               std::span<const Id> residual,
                               const Budget& budget) {
  // Residual landmarks retain lane costs that the road relaxation drops.
  auto point = [&](Id row) -> std::optional<Point> {
    auto lane = residual[row];
    if (neighbours(row, false).empty() || neighbours(row, true).empty())
      return {};
    return graph.roads[roads[lane]].shape.front();
  };
  auto visit = [&](Id row, bool reverse, const auto& relax) {
    for (const auto& link : neighbours(row, reverse))
      relax(core[link.next], link.weight.ms);
  };
  build_landmarks(bounds, residual.size(), point, visit, &budget);
}

int64_t Graph::lower_bound(Id from, Id to) const {
  return estimate(bounds, from, to);
}

// A whole-section weight includes crossing and surface preferences. It is only
// admissible between full entry labels, never as the time left to meet a deadline.
int64_t Graph::weight_bound(Id from, Id to, Mode mode) const {
  auto time = lower_bound(from, to);
  if (mode == Mode::Pedestrian || mode == Mode::Hiking)
    return std::max(time, estimate(walking_bounds, from, to));
  if (mode == Mode::Bicycle)
    return std::max(time, estimate(cycling_bounds, from, to));
  return time;
}
} // namespace valhalla::georgia::detail
