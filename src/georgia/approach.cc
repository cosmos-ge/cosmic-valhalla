#include "approach.h"
#include "components.h"

#include <functional>
#include <iterator>
#include <queue>
#include <ranges>

namespace valhalla::georgia::detail {

namespace {
using Price = Approach::Price;

void offer(std::vector<Price>& prices, Price candidate) {
  if (!prices.empty() && prices.back().earliest <= candidate.earliest &&
      prices.back().weight <= candidate.weight)
    return;
  auto first = std::lower_bound(prices.begin(), prices.end(), candidate.earliest,
                                [](const Price& p, int64_t time) { return p.earliest < time; });
  if (first != prices.begin() && std::prev(first)->weight <= candidate.weight)
    return;
  if (first != prices.end() && first->earliest == candidate.earliest &&
      first->weight <= candidate.weight)
    return;
  auto stop = first;
  while (stop != prices.end() && stop->weight >= candidate.weight)
    ++stop;
  prices.insert(prices.erase(first, stop), candidate);
  // Relax adjacent prices in the cheaper direction. Compression must never exclude a route.
  constexpr size_t max_prices = 31;
  if (prices.size() > max_prices) {
    auto loss = [&](size_t j) {
      return uint64_t{prices[j - 1].weight - prices[j].weight} *
             (prices[j].earliest - prices[j - 1].earliest);
    };
    size_t i = 1;
    for (size_t j = 2; j < prices.size(); ++j) {
      if (loss(j) < loss(i))
        i = j;
    }
    prices[i - 1].weight = prices[i].weight;
    prices.erase(prices.begin() + i);
  }
}
} // namespace

int64_t Approach::bound(int64_t elapsed, Phase& phase) const {
  if (phase != Bypass) {
    const auto prices = this->prices(phase);
    auto it = std::upper_bound(prices.begin(), prices.end(), elapsed,
                               [](int64_t t, const Price& p) { return t < p.earliest; });
    if (it != prices.begin())
      return std::min(bypass, std::max<int64_t>(std::prev(it)->weight, finish[phase] - elapsed));
    phase = Bypass;
  }
  return bypass;
}

bool Approach::advance(const Approach& next,
                       int64_t ms,
                       int64_t cost,
                       int64_t travel,
                       bool through,
                       Phase phase,
                       Phase& after) const {
  // A one-way exit from a component cannot lead back to the same loop.
  if (controlled || component != next.component) {
    const bool new_corridor = leg != next.leg || intersection != none || forced;
    after = controlled || new_corridor || phase == Outward || (phase == Connector && through)
                ? Outward
                : Inward;
    return true;
  }
  const bool toward = ms + next.to == to;
  const bool away = from + ms == next.from;
  if (phase == Outward && (away || (uncertain && from + travel <= next.from))) {
    after = Outward;
    return true;
  }
  if (phase == Connector && through && next.progress < progress) {
    after = phase;
    return true;
  }
  // A signal on the entry turn can delay the fastest approach to a connecting street.
  const bool entry = next.distance_from > distance_from && next.distance_to < distance_to &&
                     from + travel <= next.from;
  after = phase == Outward && (!toward || through || forced || entry) ? Connector : Inward;
  // At a pickup a slower lane can avoid a change on the next leg.
  const bool advancing = next.distance_to < distance_to &&
                         (pickup || (fork && through && away && next.distance_from > distance_from));
  // A shortest prefix can turn directly onto a controlled street at the end of an avenue.
  return phase != Inward || toward ||
         (next.controlled && away && next.distance_from > distance_from) ||
         (next.to < to && (cost + next.cheapest == cheapest ||
                           (next.controlled && from + travel <= next.from) || advancing));
}

namespace {

using Item = std::pair<int64_t, Id>;
using Queue = std::priority_queue<Item, std::pmr::vector<Item>, std::greater<Item>>;
constexpr auto unreachable = Approach::unreachable;

struct ApproachVertex {
  Id incoming, first, end;
  Id peer = none;
  int64_t earliest_finish = 0;
  bool gate = false;
  bool terminal = false;
  bool stop = false;
  bool outside = false;
};

struct Intersection {
  int64_t origin = unreachable;
  int64_t remaining = unreachable;
  int64_t access = unreachable;
};

struct Corridor {
  int64_t corridor = 0;
  int64_t turn = 0;

  void include(const Corridor& other) {
    corridor = std::max(corridor, other.corridor);
    turn = std::max(turn, other.turn);
  }

  // A parallel block needs three movements. A longer corridor already includes its exit.
  int64_t allowance() const {
    return std::max(3 * turn, corridor + turn);
  }
};

struct Leg : Corridor {
  int64_t direct = unreachable;
  int64_t stop = 0;
  int64_t earliest_finish = unreachable;
  int64_t travel = 0;
  bool restricted = false;
};

// All endpoint directions share sink zero. The graph contains only statically legal movements.
struct Bounds {
  std::span<Approach> rows;
  std::pmr::deque<ApproachLink>& links;
  PriceBlocks& storage;
  const Budget& budget;
  Stats& stats;
  std::pmr::vector<ApproachVertex> vertices;
  std::pmr::vector<Id> adjacency{&budget.memory};
  std::vector<Price> prices{};
  std::pmr::vector<int64_t> before{&budget.memory};

  std::pmr::vector<Intersection> intersections{&budget.memory};
  std::span<Id> incoming(Id u) {
    const auto begin = vertices[u].incoming;
    const auto end = u + 1 < vertices.size() ? vertices[u + 1].incoming : adjacency.size();
    return std::span(adjacency).subspan(begin, end - begin);
  }

  auto outgoing(Id u) const {
    return std::views::iota(vertices[u].first, vertices[u].end);
  }

  size_t work = 0;

  void tick() {
    if (++work % 1024 == 0)
      budget.check();
  }

  void visit() {
    budget.visit(stats);
  }

  void index() {
    for (Id i = 1; i < rows.size(); ++i) {
      tick();
      auto leader = rows[i].group;
      if (leader != none && leader != i) {
        vertices[i].peer = vertices[leader].peer;
        vertices[leader].peer = i;
      }
    }
    // Each state emits its links together. Only incoming links need a separate index.
    for (Id i = 0; i < links.size(); ++i) {
      tick();
      const auto& link = links[i];
      auto& from = vertices[link.from];
      if (!from.end)
        from.first = i;
      else if (from.end != i)
        throw Error("invalid_plan");
      from.end = i + 1;
      ++vertices[link.to].incoming;
      if (!link.to)
        from.terminal = true;
      else if (rows[link.from].leg != rows[link.to].leg)
        from.stop = true;
    }
    Id cursor = 0;
    for (auto& vertex : vertices) {
      tick();
      cursor += vertex.incoming;
      vertex.incoming = cursor;
    }
    adjacency.resize(links.size());
    for (size_t i = links.size(); i > 0; --i) {
      tick();
      adjacency[--vertices[links[i - 1].to].incoming] = i - 1;
    }
  }

  // A queue or a slower possible lane can change which path reaches a junction first.
  void nominal_arrivals() {
    Queue pending(&budget.memory);
    auto improve = [&](const ApproachLink& link) {
      tick();
      auto time = rows[link.from].nominal + link.fastest();
      auto& best = rows[link.to].nominal;
      if (time < best) {
        best = time;
        pending.emplace(time, link.to);
      }
    };
    for (const auto& link : links)
      improve(link);
    while (!pending.empty()) {
      tick();
      auto [time, id] = pending.top();
      pending.pop();
      if (time != rows[id].nominal)
        continue;
      visit();
      for (auto i : outgoing(id))
        improve(links[i]);
    }
  }

  void mark_gates() {
    for (auto& link : links) {
      tick();
      if (!link.opening())
        continue;
      if (link.opening() <= rows[link.from].nominal)
        link.gated = false;
      else
        vertices[link.from].gate = rows[link.from].controlled = true;
    }
    // A restriction can force a turn away from the cheapest approach at the next junction.
    for (const auto& link : links) {
      tick();
      if (vertices[link.from].gate && !link.opening())
        rows[link.to].controlled = true;
    }
  }

  void group_components() {
    auto neighbours = [&](Id u, bool reverse, const auto& emit) {
      // Resolving the starting lane does not leave a physical loop.
      if (rows[u].same_lane != none)
        emit(rows[u].same_lane, 0);
      if (reverse) {
        for (auto id : incoming(u))
          emit(links[id].from, links[id].reserved());
      } else {
        for (auto id : outgoing(u))
          emit(links[id].to, links[id].reserved());
      }
    };
    Id group = 0;
    components(
        rows.size(), neighbours, [&] { tick(); },
        [&](const auto& members) {
          // Only visits inside this component can lead to a lap. Track gates first on large maps.
          constexpr auto bits = std::numeric_limits<uint64_t>::digits;
          for (auto id : members) {
            tick();
            rows[id].component = group;
          }
          uint8_t used = 0;
          auto mark = [&](Id id) {
            const auto leader = rows[id].group;
            if (leader != none && rows[leader].component == group)
              id = leader;
            if (!rows[id].visit_bit && rows[id].to != unreachable && used < bits)
              rows[id].visit_bit = ++used;
          };
          for (auto id : members) {
            tick();
            if (members.size() <= bits || vertices[id].gate)
              mark(id);
          }
          for (auto id : members) {
            if (used == bits)
              break;
            tick();
            if (rows[id].controlled)
              mark(id);
          }
          // Every full entry of an interchangeable section has the same timed exits.
          for (auto id : members) {
            tick();
            auto leader = rows[id].group;
            if (leader != none && rows[leader].component == group)
              rows[id].visit_bit = rows[leader].visit_bit;
          }
          ++group;
          return true;
        },
        0, &budget.memory);
  }

  // Time includes the reserve. Bypass weight includes preferences and excludes future openings.
  enum class Metric : uint8_t { Duration, Cost, Bypass };
  void reverse(Metric metric, std::span<const uint8_t> keep = {}) {
    auto distance = [&](Id id) -> int64_t& {
      if (metric == Metric::Cost)
        return rows[id].cheapest;
      return metric == Metric::Bypass ? rows[id].bypass : rows[id].to;
    };
    const bool grouped = metric == Metric::Duration && keep.empty();
    Queue pending(&budget.memory);
    distance(0) = 0;
    pending.emplace(0, 0);
    while (!pending.empty()) {
      tick();
      auto [ms, u] = pending.top();
      pending.pop();
      if (ms != distance(u))
        continue;
      visit();
      for (Id v = u; v != none; v = grouped ? vertices[v].peer : none) {
        distance(v) = ms;
        for (auto i : incoming(v)) {
          tick();
          const auto& link = links[i];
          if ((metric == Metric::Bypass && link.opening()) ||
              (metric == Metric::Cost && rows[link.from].to == unreachable) ||
              (!keep.empty() && !keep[link.from]) ||
              ((metric == Metric::Cost || !keep.empty()) &&
               link.opening() > rows[link.from].opening_limit))
            continue;
          const auto price = ms + (metric == Metric::Duration ? link.reserved() : link.weight());
          Id from = link.from;
          if (grouped && rows[from].group != none && from != rows[from].group)
            continue;
          auto& best = distance(from);
          if (price < best) {
            best = price;
            pending.emplace(price, from);
          }
        }
      }
    }
  }

  Intersection& crossing(Id id) {
    auto junction = rows[id].intersection;
    return intersections[junction == none ? id : junction];
  }

  std::vector<Leg> progress() {
    intersections.resize(rows.size());
    std::pmr::vector<Id> ordered(&budget.memory);
    ordered.reserve(rows.size());
    std::vector<Leg> legs;
    if (std::any_of(vertices.begin(), vertices.end(), [&](const auto& v) {
          tick();
          return v.gate && !v.terminal;
        }))
      before.resize(rows.size());
    for (Id i = 1; i < rows.size(); ++i) {
      tick();
      auto& row = rows[i];
      if (row.intersection != none) {
        auto& point = crossing(i);
        point.origin = std::min(point.origin, row.nominal);
        point.remaining = std::min(point.remaining, row.to);
      }
      if (row.to == unreachable)
        continue;
      ordered.push_back(i);
      if (row.leg >= legs.size())
        legs.resize(row.leg + 1);
      auto& leg = legs[row.leg];
      for (Id j : outgoing(i)) {
        tick();
        const auto& link = links[j];
        const auto& target = rows[link.to];
        if ((!link.to || row.leg != target.leg) && target.to != unreachable) {
          leg.stop = std::max(leg.stop, target.nominal);
          // Include earlier gates but exclude this stop's own opening and any accumulated queue.
          leg.earliest_finish =
              std::min(leg.earliest_finish, row.from - row.reserve + link.fastest());
        }
      }
      auto& via = crossing(i).access;
      via = std::min(via, row.from + row.to);
    }

    // At an intersection lanes share physical progress unless a turn is forced.
    for (Id i : ordered) {
      tick();
      auto& row = rows[i];
      row.forced = outgoing(i).size() == 1;
      row.pickup = row.leg + 1u < legs.size();
      row.progress = row.to - row.from;
      Id continuation = none;
      for (auto j : outgoing(i)) {
        tick();
        const auto& link = links[j];
        if (!link.to)
          continue;
        const auto& next = vertices[link.to];
        // Parallel lanes can diverge before the next gate or pickup.
        const bool stop = row.pickup || next.terminal;
        if (!(stop ? link.straight : link.through))
          continue;
        if (continuation != none && continuation != link.to)
          row.fork = true;
        continuation = link.to;
      }
      if (row.intersection != none) {
        intersections[i].origin = crossing(i).origin;
        intersections[i].remaining = crossing(i).remaining;
      }
    }
    for (Id i : ordered) {
      if (rows[i].forced) {
        intersections[i].origin = rows[i].nominal;
        intersections[i].remaining = rows[i].to;
      }
    }
    std::sort(ordered.begin(), ordered.end(), [&](Id a, Id b) {
      tick();
      return intersections[a].origin < intersections[b].origin;
    });
    std::pmr::vector<int64_t> advancing(rows.size(), &budget.memory);
    for (Id u : ordered) {
      auto& leg = legs[rows[u].leg];
      const auto& first = intersections[u];
      for (auto i : outgoing(u)) {
        tick();
        const auto& link = links[i];
        const auto v = link.to;
        if (!v || rows[v].to == unreachable)
          continue;
        const auto& last = intersections[v];
        leg.turn = std::max<int64_t>(leg.turn, link.crossing());
        leg.travel = std::max<int64_t>(leg.travel, link.travel);
        if (first.origin < last.origin && first.remaining > last.remaining) {
          // A turn out of a component cannot lead back to this junction in the same lane.
          const bool forward =
              link.through || (!link.uturn && rows[u].component != rows[v].component);
          const auto duration = legs.size() > 1 && rows[u].forced ? link.crossing() : link.travel;
          auto length = (forward ? advancing[u] : 0) + duration;
          leg.corridor = std::max(leg.corridor, length);
          if (!before.empty())
            before[v] = std::max(before[v], length);
          if (rows[u].leg == rows[v].leg)
            advancing[v] = std::max(advancing[v], length);
        }
      }
      leg.corridor = std::max(leg.corridor, leg.turn);
    }
    // A gap in the cross streets can reverse the travel-time ordering along a continuous avenue.
    std::sort(ordered.begin(), ordered.end(), [&](Id a, Id b) {
      tick();
      return rows[a].distance_from < rows[b].distance_from;
    });
    std::fill(advancing.begin(), advancing.end(), 0);
    for (Id u : ordered) {
      for (auto i : outgoing(u)) {
        tick();
        const auto& link = links[i];
        const auto v = link.to;
        if (!v || !link.through || rows[v].to == unreachable || rows[u].leg != rows[v].leg ||
            rows[u].distance_from >= rows[v].distance_from ||
            rows[u].distance_to <= rows[v].distance_to)
          continue;
        rows[v].progress = std::min(rows[v].progress, rows[u].progress - 1);
        advancing[v] = std::max(advancing[v], advancing[u] + link.travel);
        auto& leg = legs[rows[u].leg];
        leg.corridor = std::max(leg.corridor, advancing[v]);
        if (!before.empty())
          before[v] = std::max(before[v], advancing[v]);
      }
    }
    // A winding two-way road is a single continuous approach between real junctions.
    // Count a chain backwards from its exit. A ring without an exit contributes nothing.
    auto interior = [&](Id u) {
      const auto& out = outgoing(u);
      return u != 0 && out.size() == 2 && links[out[0]].uturn != links[out[1]].uturn;
    };
    std::pmr::vector<Id> onward(rows.size(), none, &budget.memory);
    std::fill(advancing.begin(), advancing.end(), 0);
    ordered.clear();
    for (Id u = 1; u < rows.size(); ++u) {
      tick();
      if (rows[u].to == unreachable)
        continue;
      if (interior(u)) {
        const auto& out = outgoing(u);
        Id i = links[out[0]].uturn ? out[1] : out[0];
        Id v = links[i].to;
        if (!links[i].opening() && interior(v) && rows[v].to != unreachable &&
            rows[u].leg == rows[v].leg)
          onward[u] = i;
      }
      if (onward[u] == none)
        ordered.push_back(u);
    }
    for (size_t j = 0; j < ordered.size(); ++j) {
      Id v = ordered[j];
      for (auto i : incoming(v)) {
        tick();
        const auto& link = links[i];
        Id u = link.from;
        if (onward[u] == i) {
          advancing[u] = advancing[v] + link.fastest();
          auto& leg = legs[rows[u].leg];
          leg.corridor = std::max(leg.corridor, advancing[u]);
          if (!before.empty())
            before[u] = std::max(before[u], advancing[u]);
          ordered.push_back(u);
        }
      }
    }
    return legs;
  }

  // A pickup cannot justify touring a different district to delay a later arrival.
  void limit_legs(std::span<Leg> legs) {
    if (legs.size() <= 1)
      return;
    // A sealed pickup lane cannot set the allowance for an open approach.
    for (const auto& link : links) {
      tick();
      const auto& a = rows[link.from];
      const auto& b = rows[link.to];
      if ((link.to && a.leg == b.leg) || a.to == unreachable || b.to == unreachable ||
          link.opening() > a.opening_limit)
        continue;
      auto& leg = legs[a.leg];
      leg.direct = std::min(leg.direct, a.from + link.reserved() + b.to);
    }
    for (const auto& link : links) {
      tick();
      const auto& a = rows[link.from];
      const auto& b = rows[link.to];
      if (!link.opening() || !link.to || vertices[link.from].terminal || a.leg != b.leg ||
          b.to == unreachable)
        continue;
      auto& leg = legs[a.leg];
      if (leg.direct == unreachable ||
          a.from + link.reserved() + b.to <= leg.direct + leg.corridor + leg.turn)
        leg.restricted = true;
    }
    for (Id i = 1; i < rows.size(); ++i) {
      tick();
      const auto& row = rows[i];
      if (row.controlled || row.to == unreachable)
        continue;
      const auto& leg = legs[row.leg];
      vertices[i].outside = !leg.restricted && leg.direct != unreachable &&
                            crossing(i).access > leg.direct + leg.allowance();
    }
  }

  // Credit completed streets only, and carry the same approach across a series of openings.
  void opening_limits(std::span<const Leg> legs) {
    if (before.empty())
      return;
    struct Arrival {
      Corridor used;
      int64_t approach = 0;
      bool reached = false;
      bool queued = false;
    };
    std::pmr::vector<Arrival> arrivals(rows.size(), &budget.memory);
    std::pmr::deque<Id> pending(&budget.memory);
    auto offer = [&](Id id, Corridor credit, int64_t via = 0) {
      auto& at = arrivals[id];
      credit.corridor = std::max(credit.corridor, before[id]);
      if (at.reached && credit.turn <= at.used.turn && credit.corridor <= at.used.corridor &&
          via <= at.approach)
        return;
      at.reached = true;
      at.approach = std::max(at.approach, via);
      at.used.include(credit);
      if (!at.queued) {
        at.queued = true;
        pending.push_back(id);
      }
    };
    for (Id id = 1; id < rows.size(); ++id) {
      tick();
      if (vertices[id].gate && !vertices[id].terminal)
        rows[id].opening_limit = 0;
      if (!rows[id].from)
        offer(id, {});
    }
    while (!pending.empty()) {
      auto u = pending.front();
      pending.pop_front();
      arrivals[u].queued = false;
      const auto credit = arrivals[u].used;
      auto& row = rows[u];
      if (vertices[u].gate && !vertices[u].terminal) {
        row.opening_limit =
            std::max(row.from - row.reserve, arrivals[u].approach) + credit.allowance();
        for (Id i = 0; i < row.leg; ++i)
          row.opening_limit += legs[i].allowance();
      }
      for (auto id : outgoing(u)) {
        tick();
        const auto& link = links[id];
        if (!link.to || link.opening() > row.opening_limit || rows[link.to].to == unreachable)
          continue;
        auto next = credit;
        next.turn = std::max<int64_t>(next.turn, link.crossing());
        const auto& target = vertices[link.to];
        // Carry a slower arrival through a merge only while making strict progress toward the stop.
        const auto& tail = rows[link.to];
        const bool inward = !link.uturn && (row.to > tail.to || row.leg != tail.leg);
        const auto time = inward ? std::max(row.nominal, arrivals[u].approach) : row.nominal;
        const auto via = (inward && tail.forced) || (target.gate && !link.uturn) || target.stop
                             ? time + link.fastest()
                             : 0;
        offer(link.to, row.leg == rows[link.to].leg ? next : Corridor{}, via);
      }
    }
    before.clear();
    before.shrink_to_fit();
  }

  // Only a mandatory reopening can rule out every bypass. Traffic never adds driving time here.
  bool reachable(std::span<const Leg> legs, ArrivalBounds& arrivals) {
    // Later stops cannot buy time before this one. Keep every viable arrival lane.
    std::vector<int64_t> cutoffs;
    int64_t blocks = 0, street = 0, driving = 0;
    for (const auto& leg : legs) {
      blocks += 3 * leg.turn;
      street = std::max(street, leg.allowance() - 3 * leg.turn);
      auto cutoff = leg.stop + blocks + street;
      // A signal on a side street cannot earn another block of driving at every pickup.
      const auto stretch = std::max(3 * leg.travel, leg.corridor);
      driving += stretch;
      if (!cutoffs.empty() && leg.earliest_finish != unreachable) {
        const auto via = std::max(leg.stop + driving, leg.earliest_finish + stretch);
        cutoff = std::min(cutoff, via);
      }
      cutoffs.push_back(cutoff);
    }
    arrivals.last_stop = cutoffs.back();
    // A sealed destination needs no propagation through the intermediate streets.
    if (std::none_of(incoming(0).begin(), incoming(0).end(), [&](Id id) {
          tick();
          const auto& link = links[id];
          return link.opening() <= cutoffs[rows[link.from].leg];
        }))
      return false;
    opening_limits(legs);
    std::pmr::vector<uint8_t> seen(rows.size(), &budget.memory);
    seen[0] = true;
    std::pmr::vector<Id> pending(&budget.memory);
    pending.push_back(0);
    for (size_t pos = 0; pos < pending.size(); ++pos) {
      tick();
      for (auto i : incoming(pending[pos])) {
        tick();
        const auto& link = links[i];
        if (!seen[link.from] && link.opening() <= cutoffs[rows[link.from].leg] &&
            link.opening() <= rows[link.from].opening_limit) {
          seen[link.from] = true;
          pending.push_back(link.from);
        }
      }
    }
    bool possible = false;
    for (Id u = 1; u < rows.size(); ++u) {
      tick();
      if (!seen[u])
        rows[u].to = unreachable;
      else if (!rows[u].from)
        possible = true;
    }
    if (!possible)
      return false;
    // Reorient the incoming paths when the shortest one led into a closed street.
    if (std::any_of(links.begin(), links.end(), [&](const auto& link) {
          tick();
          return seen[link.from] &&
                 (!seen[link.to] || link.opening() > rows[link.from].opening_limit);
        })) {
      for (auto& row : rows)
        row.to = unreachable;
      reverse(Metric::Duration, seen);
    }
    return true;
  }

  // A closure on the next street can force a turn at this junction.
  void entering_closed_streets() {
    for (Id id = 1; id < rows.size(); ++id) {
      tick();
      const auto& vertex = vertices[id];
      if (!vertex.gate || vertex.terminal || rows[id].to == unreachable ||
          !std::all_of(outgoing(id).begin(), outgoing(id).end(),
                       [&](Id i) { return links[i].opening() > 0; }))
        continue;
      for (auto in : incoming(id)) {
        tick();
        const auto& edge = links[in];
        auto& prev = rows[edge.from];
        if (prev.to == rows[id].to + edge.reserved() && prev.bypass == unreachable)
          prev.controlled = true;
      }
    }
  }

  // An opening can distinguish two arrivals only if some continuation reaches it in time.
  void reopening_times(std::span<int64_t> openings) {
    Queue pending(&budget.memory);
    for (Id id = 1; id < rows.size(); ++id) {
      tick();
      const auto& row = rows[id];
      if (row.to != unreachable && openings[id] > row.nominal)
        pending.emplace(-openings[id], id);
    }
    while (!pending.empty()) {
      tick();
      auto [negative, v] = pending.top();
      pending.pop();
      if (-negative != openings[v])
        continue;
      visit();
      for (Id i : incoming(v)) {
        tick();
        const auto& link = links[i];
        auto& row = rows[link.from];
        const auto latest = -negative - link.fastest();
        if (row.to != unreachable && latest > std::max(openings[link.from], row.nominal)) {
          openings[link.from] = latest;
          pending.emplace(-latest, link.from);
        }
      }
    }
  }

  // The final closing on every possible exit bounds the latest arrival at a junction.
  bool closing_times(int64_t horizon, bool appointment) {
    if (rows[0].from >= horizon)
      return false;
    if (std::none_of(links.begin(), links.end(), [&](const auto& link) {
          tick();
          return link.closes() != none || (appointment && link.opening() > 0);
        }))
      return true;
    for (auto& row : rows) {
      tick();
      row.deadline = 0;
    }
    rows[0].deadline = horizon;
    Queue pending(&budget.memory);
    pending.emplace(-horizon, 0);
    bool possible = false;
    while (!pending.empty()) {
      tick();
      auto [negative, v] = pending.top();
      pending.pop();
      auto end = -negative;
      if (end != rows[v].deadline)
        continue;
      visit();
      if (!rows[v].from)
        possible = true;
      for (Id i : incoming(v)) {
        tick();
        const auto& link = links[i];
        auto& row = rows[link.from];
        if (row.to == unreachable || link.opening() > row.opening_limit)
          continue;
        auto limit = end - link.reserved();
        if (link.closes() != none)
          limit = std::min<int64_t>(limit, link.closes());
        if (limit > std::max({row.deadline, row.nominal, link.opening()})) {
          row.deadline = limit;
          pending.emplace(-limit, link.from);
        }
      }
    }
    return possible;
  }

  // A driver reaching a reopening at its first legal instant still owes the entire traffic reserve.
  void reserve_limits(std::pmr::vector<int64_t>& limits, int64_t horizon) {
    if (rows.size() > ArrivalBounds::local_limit ||
        std::none_of(links.begin(), links.end(), [&](const auto& link) {
          tick();
          return link.reserved() > link.duration;
        }))
      return;
    limits.resize(rows.size());
    limits[0] = horizon;
    Queue pending(&budget.memory);
    pending.emplace(-horizon, 0);
    while (!pending.empty()) {
      tick();
      auto [negative, v] = pending.top();
      pending.pop();
      if (-negative != limits[v])
        continue;
      visit();
      for (auto i : incoming(v)) {
        tick();
        const auto& link = links[i];
        const auto& row = rows[link.from];
        if (row.to == unreachable || link.opening() > row.opening_limit)
          continue;
        const auto start = std::max(row.nominal, link.opening());
        const auto delay = link.reserved() - link.duration;
        auto slack = std::min(limits[v], rows[v].deadline - start - link.duration);
        if (link.closes() != none)
          slack = std::min(slack, link.closes() - start);
        slack -= delay;
        auto& limit = limits[link.from];
        if (slack > limit) {
          limit = slack;
          pending.emplace(-limit, link.from);
        }
      }
    }
  }

  // A later gate can constrain the finish even before an unrelated diversion.
  void finishes() {
    if (std::none_of(vertices.begin(), vertices.end(), [&](const ApproachVertex& v) {
          tick();
          return v.gate && !v.terminal;
        }))
      return;
    // Beyond a reopening, a fast but uncomfortable crossing still costs its full penalty.
    for (auto& v : vertices) {
      tick();
      v.earliest_finish = unreachable;
    }
    vertices[0].earliest_finish = 0;
    Queue pending(&budget.memory);
    pending.emplace(0, 0);
    while (!pending.empty()) {
      tick();
      auto [finish, v] = pending.top();
      pending.pop();
      if (finish != vertices[v].earliest_finish)
        continue;
      visit();
      for (auto i : incoming(v)) {
        tick();
        const auto& link = links[i];
        if (rows[v].to == unreachable || rows[link.from].to == unreachable)
          continue;
        auto candidate = std::max(link.opening() + link.weight() + rows[v].cheapest,
                                  finish + link.weight() - link.duration);
        auto& best = vertices[link.from].earliest_finish;
        if (candidate < best) {
          best = candidate;
          pending.emplace(best, link.from);
        }
      }
    }
  }

  // Intersect the full lane entries needed on every path to the destination.
  std::pmr::vector<uint64_t> mandatory_entries(std::pmr::vector<uint64_t>& masks) {
    uint64_t bit = 1;
    for (const auto& link : links) {
      tick();
      const auto& row = rows[link.from];
      if (!row.full || (!vertices[link.to].gate && !vertices[link.to].terminal))
        continue;
      auto& mask = masks[row.group == none ? link.from : row.group];
      if (!mask) {
        mask = bit;
        bit <<= 1;
      }
    }
    for (Id id = 1; id < rows.size(); ++id) {
      tick();
      if (rows[id].group != none)
        masks[id] = masks[rows[id].group];
    }
    std::pmr::vector<uint64_t> required(rows.size(), ~uint64_t{}, &budget.memory);
    std::pmr::deque<Id> pending(&budget.memory);
    required[0] = 0;
    pending.push_back(0);
    while (!pending.empty()) {
      const auto v = pending.front();
      pending.pop_front();
      visit();
      for (auto i : incoming(v)) {
        tick();
        const auto& edge = links[i];
        auto& mask = required[edge.from];
        const auto common = mask & (masks[edge.from] | required[v]);
        if (common != mask) {
          mask = common;
          pending.push_back(edge.from);
        }
      }
    }
    return required;
  }

  void arrival_prices(ArrivalBounds& arrivals, bool appointment, int64_t horizon) {
    if (rows.size() > ArrivalBounds::local_limit || links.size() > 32768 ||
        std::none_of(vertices.begin(), vertices.end(),
                     [](const auto& v) { return v.gate && !v.terminal; }))
      return;
    std::pmr::vector<uint64_t> masks(rows.size(), &budget.memory);
    const auto required = mandatory_entries(masks);
    price_suffixes(arrivals.cost, false, horizon, masks, required);
    if (appointment)
      price_suffixes(arrivals.duration, true, horizon, masks, required);
  }

  // Each suffix trades its earliest feasible starting time for a lower cost.
  void price_suffixes(ArrivalPrices& table,
                      bool timed,
                      int64_t horizon,
                      std::span<const uint64_t> masks,
                      std::span<const uint64_t> required) {
    using Label = std::tuple<int64_t, int64_t, Id>;
    std::priority_queue<Label, std::pmr::vector<Label>, std::greater<Label>> pending(&budget.memory);
    table.costs.resize(rows.size());
    pending.emplace(0, 0, 0);
    size_t attempts = 0;
    while (!pending.empty()) {
      tick();
      auto [weight, earliest, u] = pending.top();
      pending.pop();
      auto& costs = table.costs[u];
      if (!costs.empty() && costs.back().earliest <= earliest)
        continue;
      visit();
      costs.emplace_back(earliest, weight);
      // Predecessors must inherit the same lower bound used to discard later suffixes.
      const int64_t settled = costs.back().earliest;
      for (auto i : incoming(u)) {
        tick();
        // Every suffix still in the queue costs at least the one being expanded.
        if (++attempts > (timed ? 1048576 : 262144)) {
          table.floor = weight;
          return;
        }
        const auto& link = links[i];
        const auto& row = rows[link.from];
        // Leaving an unavoidable entry and coming back cannot recover a missed lane.
        if (masks[link.from] & required[u])
          continue;
        auto at = std::max(link.opening(), settled - link.duration);
        if (row.to == unreachable || link.opening() > row.opening_limit)
          continue;
        const auto cost = weight + (timed ? link.reserved() : link.weight());
        if (timed && cost + std::max(at, row.nominal) >= horizon)
          continue;
        if (at <= row.nominal)
          at = 0;
        const auto& prior = table.costs[link.from];
        if (prior.empty() || prior.back().earliest > at)
          pending.emplace(cost, at, link.from);
      }
    }
    table.floor = unreachable;
  }

  void price(Id u, Approach::Phase phase, int64_t latest) {
    auto& row = rows[u];
    prices.clear();
    auto& finish = row.finish[phase];
    for (auto i : outgoing(u)) {
      tick();
      const auto& link = links[i];
      const auto& target = rows[link.to];
      if (target.to == unreachable || link.opening() > row.opening_limit)
        continue;
      if (row.controlled) {
        const auto cost = link.weight() + target.cheapest;
        offer(prices, {link.opening(), cost});
        auto later = vertices[link.to].earliest_finish;
        if (later != unreachable)
          finish = std::min(finish,
                            std::max(link.opening() + cost, later + link.weight() - link.duration));
        continue;
      }
      Approach::Phase after;
      if (!row.advance(target, link.reserved(), link.weight(), link.travel, link.through, phase,
                       after) ||
          target.prices(after).empty() || target.finish[after] == unreachable)
        continue;
      // Preserve the absolute finish bound even when the price list loses precision.
      const auto extra = link.weight() - link.duration;
      const auto minimum = link.weight() + target.prices(after).back().weight;
      finish = std::min(finish, std::max(target.finish[after] + extra, minimum));
      for (auto candidate : target.prices(after)) {
        // Breakpoints before the earliest arrival represent the same feasible suffix.
        if (candidate.earliest <= target.nominal)
          candidate.earliest = 0;
        const auto earliest = std::max(link.opening(), int64_t(candidate.earliest) - link.duration);
        // Later resets can arrive at any time. Keep the cheapest bound for that entire tail.
        if (earliest > latest) {
          offer(prices, {earliest, minimum});
          break;
        }
        offer(prices, {earliest <= row.nominal ? 0 : earliest, candidate.weight + link.weight()});
      }
    }
    if (prices.empty()) {
      finish = unreachable;
    } else {
      if (storage.empty() || storage.back().capacity() - storage.back().size() < prices.size())
        storage.emplace_back().reserve(4096);
      auto& block = storage.back();
      row.bounds[phase] = block.data() + block.size();
      block.insert(block.end(), prices.begin(), prices.end());
      row.counts[phase] = static_cast<uint8_t>(prices.size());
    }
  }

  void price_approaches() {
    struct Label {
      Id id;
      uint32_t rank;
      int64_t order;
      Approach::Phase phase() const {
        return static_cast<Approach::Phase>(rank % 4);
      }
    };
    std::pmr::vector<Label> labels(&budget.memory);
    labels.reserve(3 * rows.size());
    for (Id u = 1; u < rows.size(); ++u) {
      tick();
      auto& row = rows[u];
      if (row.to == unreachable || vertices[u].outside)
        continue;
      if (row.controlled) {
        for (auto phase : {Approach::Inward, Approach::Connector, Approach::Outward})
          price(u, phase, unreachable);
      } else {
        // The reverse pass replaces each latest arrival with its finish bound in dependency order.
        row.finish.fill(-1);
        if (!row.from)
          row.finish[Approach::Outward] = 0;
        const auto group = 4 * row.component;
        labels.push_back({u, group + Approach::Inward, row.to});
        labels.push_back({u, group + Approach::Connector, row.progress});
        labels.push_back({u, group + Approach::Outward, -row.from});
      }
    }
    // Each same-phase transition strictly decreases its order inside a component.
    std::sort(labels.begin(), labels.end(), [&](const Label& a, const Label& b) {
      tick();
      if (a.rank != b.rank)
        return a.rank > b.rank;
      return a.order < b.order;
    });
    // First propagate the latest nominal arrival. A queue cannot help reach an opening.
    for (auto it = labels.rbegin(); it != labels.rend(); ++it) {
      tick();
      auto until = rows[it->id].finish[it->phase()];
      if (until < 0)
        continue;
      const auto& row = rows[it->id];
      for (Id i : outgoing(it->id)) {
        tick();
        const auto& link = links[i];
        auto& target = rows[link.to];
        Approach::Phase after;
        if (target.to != unreachable && !target.controlled && !vertices[link.to].outside &&
            row.advance(target, link.reserved(), link.weight(), link.travel, link.through,
                        it->phase(), after)) {
          auto& end = target.finish[after];
          end = std::max(end, until + link.duration);
        }
      }
    }
    // Release the sort keys before allocating the price tables.
    std::pmr::vector<Id> order(&budget.memory);
    order.reserve(labels.size());
    for (const auto& label : labels) {
      tick();
      order.push_back(4 * label.id + label.phase());
    }
    labels.clear();
    labels.shrink_to_fit();
    for (auto index : order) {
      tick();
      Id id = index / 4;
      auto phase = static_cast<Approach::Phase>(index % 4);
      auto& row = rows[id];
      auto latest = std::max(row.finish[phase], row.nominal);
      row.finish[phase] = unreachable;
      price(id, phase, latest);
    }
  }
};
} // namespace

int64_t ArrivalPrices::price(Id id, int64_t elapsed) const {
  if (costs.empty())
    return 0;
  const auto& list = costs[id];
  auto it = std::lower_bound(list.begin(), list.end(), elapsed,
                             [](const auto& pair, int64_t t) { return pair.earliest > t; });
  return it != list.end() ? it->weight : floor;
}

void bound_approaches(std::span<Approach> rows,
                      ArrivalBounds& arrivals,
                      bool appointment,
                      int64_t horizon,
                      std::pmr::deque<ApproachLink>& links,
                      PriceBlocks& prices,
                      const Budget& budget,
                      Stats& stats) {
  if (rows[0].nominal == unreachable)
    return;
  Bounds bounds{rows,   links, prices,
                budget, stats, std::pmr::vector<ApproachVertex>(rows.size(), &budget.memory)};
  bounds.index();
  bounds.nominal_arrivals();
  bounds.mark_gates();
  bounds.reverse(Bounds::Metric::Duration);
  bounds.group_components();
  auto legs = bounds.progress();
  if (legs.empty() || !bounds.reachable(legs, arrivals) ||
      !bounds.closing_times(horizon, appointment))
    return;
  if (appointment)
    bounds.reserve_limits(arrivals.reserve_limit, horizon);
  bounds.limit_legs(legs);
  bounds.intersections.clear();
  bounds.intersections.shrink_to_fit();
  bounds.reverse(Bounds::Metric::Bypass);
  if (!arrivals.openings.empty() && rows.size() <= ArrivalBounds::local_limit) {
    arrivals.openings.resize(rows.size());
    bounds.reopening_times(arrivals.openings);
  } else {
    arrivals.openings.clear();
  }
  bounds.entering_closed_streets();
  bounds.reverse(Bounds::Metric::Cost);
  bounds.finishes();
  bounds.arrival_prices(arrivals, appointment, horizon);
  bounds.adjacency.clear();
  bounds.adjacency.shrink_to_fit();
  bounds.price_approaches();
}
} // namespace valhalla::georgia::detail
