#include "approach.h"
#include "components.h"

#include <functional>
#include <iterator>
#include <queue>

namespace valhalla::georgia::detail {

namespace {
using Price = Approach::Price;

void offer(std::vector<Price>& prices, Price candidate) {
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
    size_t i = 1;
    for (size_t j = 2; j < prices.size(); ++j) {
      if (prices[j - 1].weight - prices[j].weight < prices[i - 1].weight - prices[i].weight)
        i = j;
    }
    prices[i - 1].weight = prices[i].weight;
    prices.erase(prices.begin() + i);
  }
}
} // namespace

int64_t Approach::bound(int64_t elapsed, Phase& phase) const {
  if (phase != Bypass) {
    const auto& prices = bounds[phase];
    auto it = std::upper_bound(prices.begin(), prices.end(), elapsed,
                               [](int64_t t, const Price& p) { return t < p.earliest; });
    if (it != prices.begin())
      return std::min(bypass, std::max(std::prev(it)->weight, finish[phase] - elapsed));
    phase = Bypass;
  }
  return bypass;
}

bool Approach::advance(const Approach& next,
                       int64_t ms,
                       bool through,
                       Phase phase,
                       Phase& after) const {
  // A one-way exit from a component cannot lead back to the same loop.
  if (controlled || component != next.component) {
    const bool new_corridor = leg == next.leg ? intersection != none || forced : separate_stop;
    after = controlled || new_corridor || phase == Outward || (phase == Connector && through)
                ? Outward
                : Inward;
    return true;
  }
  const bool toward = ms + next.to == to;
  const bool away = from + ms == next.from;
  if (phase == Outward && away) {
    after = Outward;
    return true;
  }
  if (phase == Connector && through && next.progress < progress) {
    after = phase;
    return true;
  }
  // A connector may need both an entry and an exit turn.
  after = phase == Outward && (!toward || through || forced) ? Connector : Inward;
  // A fork may offer a cheaper lane or one still open when the traveller gets there.
  const bool advancing =
      fork && through && next.distance_to < distance_to && next.distance_from > distance_from;
  return phase != Inward || toward || (away && next.to < to && (next.controlled || advancing));
}

namespace {

using Item = std::pair<int64_t, Id>;
using Queue = std::priority_queue<Item, std::vector<Item>, std::greater<Item>>;
constexpr auto unreachable = Approach::unreachable;

struct ApproachVertex {
  std::vector<Id> in, out;
  bool gate = false;
  bool terminal = false;
  bool outside = false;
  int64_t origin = unreachable;
  int64_t remaining = unreachable;
  int64_t access = unreachable;
  Id peer = none;
  int64_t earliest_finish = 0;
};

struct Leg {
  int64_t direct = unreachable;
  int64_t corridor = 0;
  int64_t turn = 0;
  bool restricted = false;

  // A parallel block needs three movements. A longer corridor already includes its exit.
  int64_t allowance() const {
    return std::max(3 * turn, corridor + turn);
  }
};

// All endpoint directions share sink zero. The graph contains only statically legal movements.
struct Bounds {
  std::span<Approach> rows;
  std::span<ApproachLink> links;
  const Budget& budget;
  Stats& stats;
  std::vector<ApproachVertex> vertices;
  size_t work = 0;

  void tick() {
    if (++work % 1024 == 0)
      budget.check();
  }

  void visit() {
    if (++stats.settled > max_visits)
      throw Error("search_limit");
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
    for (Id i = 0; i < links.size(); ++i) {
      tick();
      const auto& link = links[i];
      vertices[link.from].out.push_back(i);
      vertices[link.to].in.push_back(i);
      if (link.to == 0)
        vertices[link.from].terminal = true;
    }
  }

  // A queue or a slower possible lane can change which path reaches a junction first.
  void nominal_arrivals() {
    Queue pending;
    auto improve = [&](const ApproachLink& link) {
      tick();
      auto time = rows[link.from].nominal + link.fastest;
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
      for (auto i : vertices[id].out)
        improve(links[i]);
    }
  }

  void mark_gates() {
    for (auto& link : links) {
      tick();
      if (link.opening <= rows[link.from].nominal)
        link.opening = 0;
      else
        vertices[link.from].gate = rows[link.from].controlled = true;
    }
    // A restriction can force a turn away from the cheapest approach at the next junction.
    for (const auto& link : links) {
      tick();
      if (vertices[link.from].gate && !link.opening)
        rows[link.to].controlled = true;
    }
  }

  void group_components() {
    auto neighbours = [&](Id u, bool reverse, const auto& emit) {
      for (auto id : reverse ? vertices[u].in : vertices[u].out) {
        const auto& link = links[id];
        emit(reverse ? link.from : link.to, link.reserved);
      }
    };
    Id group = 0;
    components(
        rows.size(), neighbours, [&] { tick(); },
        [&](const auto& members) {
          for (auto id : members)
            rows[id].component = group;
          ++group;
          return true;
        });
  }

  // Time includes the reserve. Bypass weight includes preferences and excludes future openings.
  void reverse(bool bypass, std::span<const uint8_t> keep = {}) {
    auto field = bypass ? &Approach::bypass : &Approach::to;
    const bool grouped = !bypass && keep.empty();
    Queue pending;
    rows[0].*field = 0;
    pending.emplace(0, 0);
    while (!pending.empty()) {
      tick();
      auto [ms, u] = pending.top();
      pending.pop();
      if (ms != rows[u].*field)
        continue;
      visit();
      for (Id v = u; v != none; v = grouped ? vertices[v].peer : none) {
        rows[v].*field = ms;
        for (auto i : vertices[v].in) {
          tick();
          const auto& link = links[i];
          if ((bypass && link.opening) || (!keep.empty() && !keep[link.from]))
            continue;
          const auto price = ms + (bypass ? link.weight : link.reserved);
          Id from = link.from;
          if (grouped && rows[from].group != none && from != rows[from].group)
            continue;
          auto& best = rows[from].*field;
          if (price < best) {
            best = price;
            pending.emplace(price, from);
          }
        }
      }
    }
  }

  ApproachVertex& crossing(Id id) {
    auto junction = rows[id].intersection;
    return vertices[junction == none ? id : junction];
  }

  // A lower-risk feeder can reach a stop after the quickest one. Preserve the
  // next leg's choice of approach without rewarding optional lane changes.
  bool cheaper_feeder(Id u) {
    int64_t first = unreachable, later = unreachable;
    for (Id i : vertices[u].in) {
      tick();
      const auto& link = links[i];
      auto start = rows[link.from].from;
      auto& price = start + link.reserved == rows[u].from ? first : later;
      price = std::min(price, start + link.weight - link.lane_cost);
    }
    return first != unreachable && later < first;
  }

  std::vector<Leg> progress() {
    std::vector<Id> ordered;
    std::vector<Leg> legs;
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
      leg.direct = std::min(leg.direct, row.from + row.to);
      auto& via = crossing(i).access;
      via = std::min(via, row.from + row.to);
    }

    // At an intersection lanes share physical progress unless a turn is forced.
    for (Id i : ordered) {
      tick();
      auto& row = rows[i];
      row.forced = vertices[i].out.size() == 1;
      row.progress = row.to - row.from;
      Id continuation = none;
      for (auto j : vertices[i].out) {
        tick();
        const auto& link = links[j];
        if (link.to && row.leg != rows[link.to].leg)
          row.separate_stop = cheaper_feeder(i);
        if (!link.through || !link.to)
          continue;
        Id road = rows[link.to].road;
        if (continuation != none && continuation != road)
          row.fork = true;
        continuation = road;
      }
      if (row.intersection != none) {
        vertices[i].origin = crossing(i).origin;
        vertices[i].remaining = crossing(i).remaining;
      }
    }
    for (Id i : ordered) {
      if (rows[i].forced) {
        vertices[i].origin = rows[i].nominal;
        vertices[i].remaining = rows[i].to;
      }
    }
    std::sort(ordered.begin(), ordered.end(), [&](Id a, Id b) {
      tick();
      return vertices[a].origin < vertices[b].origin;
    });
    std::vector<int64_t> advancing(rows.size());
    for (Id u : ordered) {
      auto& leg = legs[rows[u].leg];
      const auto& first = vertices[u];
      for (auto i : first.out) {
        tick();
        const auto& link = links[i];
        const auto v = link.to;
        if (!v || rows[v].to == unreachable)
          continue;
        const auto& last = vertices[v];
        leg.turn = std::max<int64_t>(leg.turn, link.crossing);
        if (first.origin < last.origin && first.remaining > last.remaining) {
          auto length = (link.through ? advancing[u] : 0) + link.travel;
          leg.corridor = std::max(leg.corridor, length);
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
      for (auto i : vertices[u].out) {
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
      }
    }
    // A winding two-way road is a single continuous approach between real junctions.
    // Count a chain backwards from its exit. A ring without an exit contributes nothing.
    auto interior = [&](Id u) {
      const auto& out = vertices[u].out;
      return u != 0 && out.size() == 2 && links[out[0]].uturn != links[out[1]].uturn;
    };
    std::vector<Id> onward(rows.size(), none);
    std::fill(advancing.begin(), advancing.end(), 0);
    ordered.clear();
    for (Id u = 1; u < rows.size(); ++u) {
      tick();
      if (rows[u].to == unreachable)
        continue;
      if (interior(u)) {
        const auto& out = vertices[u].out;
        Id i = links[out[0]].uturn ? out[1] : out[0];
        Id v = links[i].to;
        if (interior(v) && rows[v].to != unreachable && rows[u].leg == rows[v].leg)
          onward[u] = i;
      }
      if (onward[u] == none)
        ordered.push_back(u);
    }
    for (size_t j = 0; j < ordered.size(); ++j) {
      Id v = ordered[j];
      for (auto i : vertices[v].in) {
        tick();
        const auto& link = links[i];
        Id u = link.from;
        if (onward[u] == i) {
          advancing[u] = advancing[v] + link.fastest;
          auto& leg = legs[rows[u].leg];
          leg.corridor = std::max(leg.corridor, advancing[u]);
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
    for (const auto& link : links) {
      tick();
      const auto& a = rows[link.from];
      const auto& b = rows[link.to];
      if (!link.opening || !link.to || vertices[link.from].terminal || a.leg != b.leg ||
          b.to == unreachable)
        continue;
      auto& leg = legs[a.leg];
      if (a.from + link.reserved + b.to <= leg.direct + leg.corridor + leg.turn)
        leg.restricted = true;
    }
    for (Id i = 1; i < rows.size(); ++i) {
      tick();
      const auto& row = rows[i];
      if (row.controlled || row.to == unreachable)
        continue;
      const auto& leg = legs[row.leg];
      vertices[i].outside = !leg.restricted && crossing(i).access > leg.direct + leg.allowance();
    }
  }

  // Only a mandatory reopening can rule out every bypass. Traffic never adds driving time here.
  bool reachable(std::span<const Leg> legs) {
    int64_t allowance = 0;
    for (const auto& leg : legs)
      allowance += leg.allowance();
    const auto direct = rows[0].nominal;
    const auto cutoff = direct + allowance;
    std::vector<uint8_t> seen(rows.size());
    seen[0] = true;
    std::vector<Id> pending{0};
    for (size_t pos = 0; pos < pending.size(); ++pos) {
      tick();
      for (auto i : vertices[pending[pos]].in) {
        tick();
        const auto& link = links[i];
        if (!seen[link.from] && link.opening <= cutoff) {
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
          return seen[link.from] && !seen[link.to];
        })) {
      for (auto& row : rows)
        row.to = unreachable;
      reverse(false, seen);
    }
    return true;
  }

  // A closure on the next street can force a turn at this junction.
  void entering_closed_streets() {
    for (Id id = 1; id < rows.size(); ++id) {
      tick();
      const auto& vertex = vertices[id];
      if (!vertex.gate || vertex.terminal || rows[id].to == unreachable ||
          !std::all_of(vertex.out.begin(), vertex.out.end(),
                       [&](Id i) { return links[i].opening > 0; }))
        continue;
      for (auto in : vertex.in) {
        tick();
        const auto& edge = links[in];
        auto& prev = rows[edge.from];
        if (prev.to == rows[id].to + edge.reserved && prev.bypass == unreachable)
          prev.controlled = true;
      }
    }
  }

  // A later gate can constrain the finish even before an unrelated diversion.
  void finishes() {
    // Reserve most of the remaining work for the timed search.
    if (vertices.size() > (max_visits - stats.settled) / 4 ||
        std::none_of(vertices.begin(), vertices.end(), [&](const ApproachVertex& v) {
          tick();
          return v.gate && !v.terminal;
        }))
      return;
    for (auto& v : vertices) {
      tick();
      v.earliest_finish = unreachable;
    }
    vertices[0].earliest_finish = 0;
    Queue pending;
    pending.emplace(0, 0);
    while (!pending.empty()) {
      tick();
      auto [finish, v] = pending.top();
      pending.pop();
      if (finish != vertices[v].earliest_finish)
        continue;
      visit();
      for (auto i : vertices[v].in) {
        tick();
        const auto& link = links[i];
        if (rows[v].to == unreachable || rows[link.from].to == unreachable)
          continue;
        auto candidate =
            std::max(link.opening + link.weight + rows[v].to, finish + link.weight - link.duration);
        auto& best = vertices[link.from].earliest_finish;
        if (candidate < best) {
          best = candidate;
          pending.emplace(best, link.from);
        }
      }
    }
  }

  void price(Id u, Approach::Phase phase) {
    auto& row = rows[u];
    auto& prices = row.bounds[phase];
    auto& finish = row.finish[phase];
    for (auto i : vertices[u].out) {
      tick();
      const auto& link = links[i];
      const auto& target = rows[link.to];
      if (target.to == unreachable)
        continue;
      if (row.controlled) {
        offer(prices, {link.opening, link.weight + target.to});
        auto later = vertices[link.to].earliest_finish;
        if (later != unreachable)
          finish = std::min(finish, std::max(link.opening + link.weight + target.to,
                                             later + link.weight - link.duration));
        continue;
      }
      Approach::Phase after;
      if (!row.advance(target, link.reserved, link.through, phase, after) ||
          target.finish[after] == unreachable)
        continue;
      // Preserve the absolute finish bound even when the price list loses precision.
      const auto extra = link.weight - link.duration;
      const auto minimum = link.weight + target.bounds[after].back().weight;
      finish = std::min(finish, std::max(target.finish[after] + extra, minimum));
      for (auto candidate : target.bounds[after]) {
        // Breakpoints before the earliest arrival represent the same feasible suffix.
        if (candidate.earliest <= target.nominal)
          candidate.earliest = 0;
        offer(prices, {std::max(link.opening, candidate.earliest - link.duration),
                       candidate.weight + link.weight});
      }
    }
  }

  void price_approaches() {
    struct Label {
      Id id;
      Approach::Phase phase;
      int64_t order;
    };
    std::vector<Label> labels;
    labels.reserve(3 * rows.size());
    for (Id u = 1; u < rows.size(); ++u) {
      tick();
      const auto& row = rows[u];
      if (row.to == unreachable || vertices[u].outside)
        continue;
      if (row.controlled) {
        for (auto phase : {Approach::Inward, Approach::Connector, Approach::Outward})
          price(u, phase);
      } else {
        labels.push_back({u, Approach::Inward, row.to});
        labels.push_back({u, Approach::Connector, row.progress});
        labels.push_back({u, Approach::Outward, -row.from});
      }
    }
    // Each same-phase transition strictly decreases its order inside a component.
    std::sort(labels.begin(), labels.end(), [&](const Label& a, const Label& b) {
      tick();
      auto left = rows[a.id].component;
      auto right = rows[b.id].component;
      if (left != right)
        return left > right;
      if (a.phase != b.phase)
        return a.phase > b.phase;
      return a.order < b.order;
    });
    for (const auto& label : labels)
      price(label.id, label.phase);
  }
};
} // namespace

void bound_approaches(std::span<Approach> rows,
                      std::span<ApproachLink> links,
                      const Budget& budget,
                      Stats& stats) {
  if (rows[0].nominal == unreachable)
    return;
  Bounds bounds{rows, links, budget, stats, std::vector<ApproachVertex>(rows.size())};
  bounds.index();
  bounds.nominal_arrivals();
  bounds.mark_gates();
  bounds.reverse(false);
  auto legs = bounds.progress();
  if (!bounds.reachable(legs))
    return;
  bounds.limit_legs(legs);
  bounds.reverse(true);
  bounds.entering_closed_streets();
  bounds.group_components();
  bounds.finishes();
  bounds.price_approaches();
}
} // namespace valhalla::georgia::detail
