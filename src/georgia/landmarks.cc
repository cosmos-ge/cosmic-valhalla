#include "hierarchy.h"

#include <algorithm>
#include <queue>

namespace valhalla::georgia::detail {

namespace {
template <class PointAt, class Neighbours>
void build_landmarks(std::vector<Distances>& bounds,
                     size_t size,
                     const PointAt& point_at,
                     const Neighbours& neighbours,
                     const Budget* budget) {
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
  using Key = std::pair<int32_t, Id>;
  std::vector<Id> selected;
  for (const auto& [dx, dy] : directions) {
    Id pivot = none;
    int64_t extreme = std::numeric_limits<int64_t>::min();
    for (Id id = 0; id < size; ++id) {
      tick();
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
      // Store -d(v,L) beside d(L,v) so both directed triangle inequalities use subtraction.
      if (reverse)
        for (auto& row : bounds) {
          tick();
          row[col] = -row[col];
        }
    }
    selected.push_back(pivot);
  }
}

} // namespace

void Graph::prepare_bounds() {
  // Dropping lane and mode restrictions makes this table optimistic for every profile.
  auto point = [&](Id r) -> std::optional<Point> {
    const auto& lane = lanes[roads[r].first];
    if (lane.incoming.empty() || lane.outgoing.empty())
      return {};
    return roads[r].shape.front();
  };
  auto neighbours = [&](Id r, bool reverse, const auto& relax) {
    for (auto i = roads[r].first; i < roads[r].limit; ++i) {
      for (auto m : (reverse ? lanes[i].incoming : lanes[i].outgoing)) {
        const auto& movement = moves[m];
        const auto& from = roads[lanes[movement.from].road];
        Id next = lanes[reverse ? movement.from : movement.to].road;
        auto travel = (int64_t(from.length()) * 36 + 10 * from.speed - 1) / (10 * from.speed);
        relax(next, travel + 1000 * movement.delay_s);
      }
    }
  };
  build_landmarks(bounds, roads.size(), point, neighbours, nullptr);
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
  if (bounds.empty())
    return 0;
  int32_t result = 0;
  for (size_t i = 0; i < 2 * landmarks; ++i)
    result = std::max(result, bounds[to][i] - bounds[from][i]);
  return result;
}
} // namespace valhalla::georgia::detail
