#ifndef VALHALLA_GEORGIA_HIERARCHY_H_
#define VALHALLA_GEORGIA_HIERARCHY_H_
#include "graph.h"

#include <algorithm>
#include <tuple>

namespace valhalla::georgia::detail {

// Never exchange a millisecond of route cost for a simpler equal-time path.
constexpr int64_t turn_order = int64_t{1} << 46;
constexpr int64_t uncertain_order = int64_t{1} << 32;
constexpr int64_t order_limit = int64_t{1} << 61;

struct Cost {
  int64_t ms, tie;
  constexpr Cost(int64_t weight = 0, int64_t order = 0) : ms(weight), tie(order) {
  }
  auto operator<=>(const Cost&) const = default;
  constexpr Cost operator+(Cost other) const {
    return {ms + other.ms, std::min(tie + other.tie, order_limit)};
  }
  constexpr Cost operator-() const {
    return {-ms, -tie};
  }
  constexpr Cost operator-(Cost other) const {
    return *this + -other;
  }
};

inline Cost cost_of(const Graph& graph, const Step& step, bool uncertain = false) {
  // Prioritize fewer turns, then earlier lane resolution, then a stable order on grid ties.
  constexpr uint32_t mask = (1u << 18) - 1;
  static_assert((mask + 1) * int64_t(max_steps) < uncertain_order);
  static_assert((uncertain_order + mask) * max_steps < turn_order);
  static_assert((turn_order + uncertain_order + mask) * (2 * max_steps) < order_limit);
  const bool decision = step.move != none && graph.moves[step.move].turn != Turn::Through;
  uint32_t key = step.entry * 2654435761u + step.move * 2246822519u + step.exit;
  key ^= key >> 16;
  key *= 3266489917u;
  key ^= key >> 13;
  return {step.weight,
          (decision ? turn_order : 0) + (uncertain ? uncertain_order : 0) + (key & mask)};
}

// Keep every lane option until parallel approaches converge.
struct Origins {
  explicit Origins(std::pmr::memory_resource* memory) : prefixes(memory), seeds(memory) {
  }

  struct Prefix {
    Cost weight;
    Step step;
    Id previous = none;
    Options choices = {};
  };
  std::pmr::vector<Prefix> prefixes;
  std::pmr::vector<Id> seeds;
  Plan recover(Id id, const Budget& budget) const;
};

struct IndexedPathLimit : Error {
  IndexedPathLimit() : Error("route_limit") {
  }
};

struct Arc {
  Id from;
  Id to;
  Cost weight;
  // A base arc stores its surveyed movement in left. A shortcut stores two older arcs.
  Id left;
  Id right;
  // Only full sections have immutable timing under the prepared policy.
  Id exit = none;
  uint32_t length = 0, travel = 0, time = 0;
};

struct Hierarchy {
  Policy policy;
  std::vector<Arc> arcs;
  std::vector<Id> roads;
  std::vector<Id> contracted;
  // Only residual lanes need landmarks. Contracted lanes have no row.
  std::vector<Id> core;
  std::vector<Distances> bounds;
  std::vector<std::vector<Id>> up, down;

  // The two frontiers scan the same residual lanes many times. Keep each scan contiguous.
  struct Link {
    Cost weight;
    Id next, arc;
  };
  struct Range {
    Id begin, split, end;
  };
  std::vector<Link> links;
  std::vector<Range> ranges;
  std::span<const Link> neighbours(Id row, bool reverse) const {
    const auto& [begin, split, end] = ranges[row];
    const std::span<const Link> all{links};
    return reverse ? all.subspan(split, end - split) : all.subspan(begin, split - begin);
  }

  void prepare_bounds(const Graph& graph, std::span<const Id> residual, const Budget& budget);
  static std::shared_ptr<const Hierarchy>
  build(const Graph& g, const Policy& policy, const Budget& budget);
};

// A lane has at most one pending distance. Updating the heap in place bounds it by lane count.
class LaneQueue {
public:
  using Rank = std::tuple<Cost, Cost, Id, Id>;
  LaneQueue() = default;
  explicit LaneQueue(std::pmr::memory_resource* memory) : heap_(memory) {
  }

  bool empty() const {
    return heap_.empty();
  }
  size_t size() const {
    return heap_.size();
  }
  Cost minimum() const {
    return std::get<0>(heap_.front());
  }
  void clear() {
    heap_.clear();
  }
  template <class Labels> void reset(Labels& labels, const Budget& budget) {
    size_t work = 0;
    for (const auto& rank : heap_) {
      if (++work % 256 == 0)
        budget.check();
      labels[std::get<3>(rank)].slot = none;
    }
    clear();
  }

  template <class Labels> void improve(Labels& labels, Id id, Cost estimate, Id order = 0) {
    auto& label = labels[id];
    auto slot = label.slot;
    Rank rank{estimate, -label.weight, order, id};
    // A saturated estimate can stay equal while its secondary key increases.
    if (slot != none && heap_[slot] < rank)
      return sift_down(labels, slot, rank);
    if (slot == none) {
      slot = heap_.size();
      heap_.emplace_back();
    }
    while (slot) {
      auto parent = (slot - 1) / 2;
      if (heap_[parent] <= rank)
        break;
      put(labels, slot, heap_[parent]);
      slot = parent;
    }
    put(labels, slot, rank);
  }

  template <class Labels> Rank pop(Labels& labels) {
    auto result = heap_.front();
    labels[std::get<3>(result)].slot = none;
    auto rank = heap_.back();
    heap_.pop_back();
    if (empty())
      return result;
    sift_down(labels, 0, rank);
    return result;
  }

  template <class Labels, class Estimate>
  void rekey(Labels& labels, const Estimate& estimate, const Budget& budget) {
    size_t work = 0;
    for (auto& [bound, negative, order, id] : heap_) {
      if (++work % 256 == 0)
        budget.check();
      bound = -negative + estimate(id);
    }
    std::make_heap(heap_.begin(), heap_.end(), [&](const Rank& a, const Rank& b) {
      if (++work % 1024 == 0)
        budget.check();
      return a > b;
    });
    for (Id i = 0; i < size(); ++i) {
      if (i % 256 == 0)
        budget.check();
      labels[std::get<3>(heap_[i])].slot = i;
    }
  }

private:
  template <class Labels> void sift_down(Labels& labels, Id slot, const Rank& rank) {
    for (Id child = 2 * slot + 1; child < size(); child = 2 * slot + 1) {
      if (child + 1 < size() && heap_[child + 1] < heap_[child])
        ++child;
      if (rank <= heap_[child])
        break;
      put(labels, slot, heap_[child]);
      slot = child;
    }
    put(labels, slot, rank);
  }

  template <class Labels> void put(Labels& labels, Id slot, const Rank& rank) {
    heap_[slot] = rank;
    labels[std::get<3>(rank)].slot = slot;
  }
  std::pmr::vector<Rank> heap_{std::pmr::new_delete_resource()};
};

class IndexedSearch {
public:
  explicit IndexedSearch(std::shared_ptr<const Hierarchy> index = {},
                         size_t staging_limit = max_graph_lanes)
      : index_(std::move(index)), staging_limit_(staging_limit) {
  }
  std::shared_ptr<const Hierarchy> index() const {
    return index_;
  }
  bool matches(const Policy& p) const {
    return index_ && index_->policy == p;
  }
  bool base_for(const Policy& p) const;
  bool has_tree(const Position& goal) const {
    return sweep_ == Sweep::Complete && goal_ == goal;
  }
  Cost distance_to_goal(Id lane) const {
    auto& label = reverse_.labels[lane];
    return label.epoch == reverse_.epoch ? label.weight : Cost(std::numeric_limits<int64_t>::max());
  }
  Plan
  solve(const Graph& g, const Query& q, const Origins& starts, const Budget& budget, Stats& stats);

private:
  struct Label {
    Cost weight;
    Id arc, seed;
    uint32_t epoch;
    Id slot = none;
  };
  struct Search {
    std::vector<Label> labels;
    std::vector<Id> boundary;
    uint32_t epoch = 0;
    LaneQueue queue;
    void begin(size_t n);
    bool try_visit(size_t capacity, Id lane, Cost cost, Id arc, Id seed = none, Cost bound = {});
    void visit(Id lane, Cost cost, Id arc, Id seed = none, Cost bound = {}) {
      try_visit(none, lane, cost, arc, seed, bound);
    }
    LaneQueue::Rank pop() {
      return queue.pop(labels);
    }
  };
  struct Solution {
    Cost weight = std::numeric_limits<int64_t>::max();
    Id joint = none;
    Id direct = none;
  };
  struct Visits {
    const Budget& budget;
    Stats& stats;
    void count() {
      budget.visit(stats);
    }
  };
  void approach(Search& side, bool backward, Solution& answer, Visits& visits);
  void connect(Solution& answer, Visits& visits);
  void advance_tree(const Graph& g, Visits& visits);
  Plan reconstruct(const Graph& graph,
                   const Origins& starts,
                   const Solution& answer,
                   const Budget& budget) const;
  std::shared_ptr<const Hierarchy> index_;
  Search forward_, reverse_, staging_;
  enum class Sweep : uint8_t { Idle, Warming, Complete, Abandoned };
  Sweep sweep_ = Sweep::Idle;
  size_t staging_limit_;
  size_t remaining_ = 0;
  Position goal_;
  std::vector<Step> ends_;
};

} // namespace valhalla::georgia::detail
#endif
