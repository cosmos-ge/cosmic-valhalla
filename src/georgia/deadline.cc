#include "deadline.h"
#include "hierarchy.h"
#include "policy.h"
#include "traffic.h"

namespace valhalla::georgia::detail {
struct DeadlineBounds::Reverse {
  struct Charge {
    Id entry;
    uint32_t duration;
    int64_t weight;
  };

  // A full lane traversal has the same costs on every leg and at every multiplier.
  class Traversals {
  public:
    Traversals(const Graph& g, const Policy& policy, const Budget& budget, bool reserved)
        : graph(g), policy(policy), budget(budget), reserved(reserved), links(&budget.memory),
          rows(g.lanes.size(), &budget.memory) {
      links.reserve(std::min<size_t>(g.moves.size() * 2, 1u << 20));
    }

    Charge price(const Step& s) const {
      const auto extra =
          reserved && policy.traffic ? policy.traffic->impact(s, policy.mode).penalty : 0;
      return {s.entry, uint32_t(s.time + extra), s.weight};
    }

    template <class Emit> void incoming(Id lane, const Emit& emit) {
      auto& row = rows[lane];
      size_t work = 0;
      if (row.begin != none) {
        for (Id i = row.begin; i < row.end; ++i) {
          if (++work % 256 == 0)
            budget.check();
          emit(links[i]);
        }
        return;
      }

      const auto first = links.size();
      bool save = first < links.capacity();
      for (Id move : graph.lanes[lane].incoming) {
        if (++work % 256 == 0)
          budget.check();
        const auto exit = graph.moves[move].from;
        const auto& road = graph.roads[graph.lanes[exit].road];
        for (Id entry = road.first; entry < road.limit; ++entry) {
          if (auto s = evaluate(graph, policy, entry, exit, 0, road.length(), move)) {
            auto cost = price(*s);
            if (links.size() < links.capacity())
              links.push_back(cost);
            else
              save = false;
            emit(cost);
          }
        }
      }
      if (save)
        row = {Id(first), Id(links.size())};
    }

  private:
    struct Range {
      Id begin = none;
      Id end = none;
    };
    const Graph& graph;
    const Policy& policy;
    const Budget& budget;
    bool reserved;
    std::pmr::vector<Charge> links;
    std::pmr::vector<Range> rows;
  };

  struct Label {
    Cost weight;
    Id slot = none;
  };
  DeadlineBounds& bounds;
  const Graph& g;
  const Query& q;
  const Budget& budget;
  Stats& stats;
  int64_t horizon;
  Traversals traversal;
  std::pmr::vector<Label> labels;
  LaneQueue pending;

  Reverse(DeadlineBounds& bounds,
          const Graph& g,
          const Query& q,
          const Budget& budget,
          Stats& stats,
          int64_t horizon,
          bool with_traffic)
      : bounds(bounds), g(g), q(q), budget(budget), stats(stats), horizon(horizon),
        traversal(g, q.policy, budget, with_traffic), labels(bounds.width_, &budget.memory),
        pending(&budget.memory) {
  }

  Cost run(size_t k) {
    const bool fastest = k == 0;
    const auto slope = bounds.slopes_[k];
    auto& values = bounds.costs_.emplace_back(bounds.width_ * bounds.legs_, infinity);
    std::pmr::map<std::pair<Id, Id>, Cost> tails(&budget.memory);
    auto onward = [&](Id leg, Id entry) -> Cost {
      if (leg == bounds.legs_)
        return {};
      auto it = tails.find({leg, entry});
      return it == tails.end() ? Cost(infinity) : it->second;
    };
    auto add = [&](Charge s, Cost tail) -> Cost {
      if (tail.ms == infinity)
        return infinity;
      // The second component recovers the path's other cost at the origin.
      if (fastest)
        return {tail.ms + s.duration, tail.tie + s.weight};
      return {tail.ms + scale * s.weight + slope * s.duration, tail.tie + s.duration};
    };
    Cost best;
    for (Id leg = bounds.legs_; leg-- > 0;) {
      auto here = std::span(values).subspan(leg * bounds.width_, bounds.width_);
      const auto& end = q.locations[leg + 1];
      auto offer = [&](Charge s, Cost tail) {
        if (!fastest && bounds.costs_.front()[leg * bounds.width_ + s.entry] >= horizon)
          return;
        const auto total = add(s, tail);
        if (total.ms == infinity || (fastest && total.ms >= horizon))
          return;
        auto& label = labels[s.entry];
        if (here[s.entry] != infinity && total >= label.weight)
          return;
        here[s.entry] = total.ms;
        label.weight = total;
        pending.improve(labels, s.entry, total);
      };
      directions(g, end, [&](const Position& dest) {
        const auto& road = g.roads[dest.road];
        for (Id exit = road.first; exit < road.limit; ++exit) {
          if (dest.lane != none && exit != dest.lane)
            continue;
          const auto tail = onward(leg + 1, exit);
          for (Id entry = road.first; entry < road.limit; ++entry)
            if (auto s = evaluate(g, q.policy, entry, exit, 0, dest.offset))
              offer(traversal.price(*s), tail);
        }
      });
      while (!pending.empty()) {
        const auto lane = std::get<3>(pending.pop(labels));
        budget.visit(stats);
        traversal.incoming(lane, [&](Charge s) { offer(s, labels[lane].weight); });
      }
      // A mid-block stop preserves the arrival lane and charges only the remaining length.
      best = infinity;
      directions(g, q.locations[leg], [&](const Position& start) {
        expand(g, q.policy, start, end, 0, [&](const Step& s) {
          Cost tail;
          if (s.move == none)
            tail = onward(leg + 1, s.exit);
          else {
            auto to = g.moves[s.move].to;
            if (here[to] == infinity)
              return;
            tail = labels[to].weight;
          }
          const auto total = add(traversal.price(s), tail);
          best = std::min(best, total);
          if (leg) {
            auto [stop, inserted] = tails.try_emplace({leg, s.entry}, total);
            if (!inserted)
              stop->second = std::min(stop->second, total);
            if (start.offset) {
              auto [it, fresh] = bounds.stops_.try_emplace({leg, s.entry});
              if (fresh)
                it->second.fill(infinity);
              it->second[k] = stop->second.ms;
            }
          }
        });
      });
      if (fastest && best.ms >= horizon)
        break;
    }
    return best;
  }
};

DeadlineBounds::DeadlineBounds(const Graph& g,
                               const Query& q,
                               const Budget& budget,
                               Stats& stats,
                               int64_t horizon,
                               bool with_traffic)
    : width_(g.lanes.size()), legs_(q.locations.size() - 1), costs_(&budget.memory),
      stops_(&budget.memory) {
  costs_.reserve(passes);
  Reverse reverse(*this, g, q, budget, stats, horizon, with_traffic);
  // Intersect the prices of the fastest on-time path and the cheaper late path.
  auto fast = reverse.run(0);
  if (fast.ms >= horizon)
    return;
  auto cheap = reverse.run(1);
  if (cheap.ms == infinity) {
    costs_.pop_back();
    return;
  }
  Cost timely{scale * fast.tie, fast.ms};
  const auto cells = width_ * legs_;
  for (size_t k = 2; k < passes && cheap.tie >= horizon && timely.ms > cheap.ms; ++k) {
    if ((k + 1) * cells * sizeof(int64_t) > (128u << 20))
      break;
    const auto gap = cheap.tie - timely.tie;
    const auto slope = std::clamp<int64_t>((timely.ms - cheap.ms + gap / 2) / gap, 1, 128 * scale);
    if (std::find(slopes_.begin(), slopes_.end(), slope) != slopes_.end())
      break;
    slopes_[k] = slope;
    auto path = reverse.run(k);
    if (path.ms == infinity) {
      costs_.pop_back();
      break;
    }
    path.ms -= slope * path.tie;
    (path.tie < horizon ? timely : cheap) = path;
  }
}

int64_t DeadlineBounds::get(size_t metric, Id leg, Id entry, uint32_t offset) const {
  if (leg == legs_)
    return 0;
  if (!offset)
    return costs_[metric][leg * width_ + entry];
  auto it = stops_.find({leg, entry});
  return it == stops_.end() ? infinity : it->second[metric];
}

int64_t DeadlineBounds::price(Id leg, Id entry, uint32_t offset, int64_t remaining) const {
  if (get(0, leg, entry, offset) > remaining)
    return infinity;
  // Every feasible suffix costs at least min(weight + k*time) - k*remaining for each k >= 0.
  int64_t cost = 0;
  for (size_t k = 1; k < costs_.size(); ++k) {
    const auto bound = get(k, leg, entry, offset);
    if (bound == infinity)
      return infinity;
    cost = std::max(cost, bound - slopes_[k] * remaining);
  }
  return (cost + scale - 1) / scale;
}

} // namespace valhalla::georgia::detail
