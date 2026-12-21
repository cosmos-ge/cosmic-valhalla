#include "policy.h"
#include "traffic.h"

#include <algorithm>
#include <cmath>

namespace valhalla::georgia::detail {
namespace {
bool fits(const Vehicle& truck, const Vehicle& limits) {
  auto within = [](uint32_t size, uint32_t limit) { return !limit || (size && size <= limit); };
  return within(truck.height, limits.height) && within(truck.width, limits.width) &&
         within(truck.length, limits.length) && within(truck.mass, limits.mass) &&
         within(truck.axle, limits.axle) && (!truck.hazmat || limits.hazmat);
}

bool blocked(const std::vector<Id>& ids, Id id) {
  return !ids.empty() && std::binary_search(ids.begin(), ids.end(), id);
}

// Inspect at most one local week. Include the previous day for overnight rules.
bool weekly_closed(const Calendar& calendar,
                   Mode mode,
                   int64_t from,
                   int64_t until,
                   bool throughout) {
  using namespace std::chrono;
  until = std::min(until, from + 7 * day_ms);
  int64_t covered = from;
  for (int64_t d = from / day_ms - 1; d * day_ms < until; ++d) {
    const auto today = bit(weekday(sys_days{days{d}}).iso_encoding() - 1);
    for (const auto& rule : calendar) {
      if (!(rule.modes & bit(mode)) || !(rule.days & today))
        continue;
      const auto start = d * day_ms + rule.start * 60000;
      const auto finish = d * day_ms + rule.end * 60000 + (rule.start > rule.end ? day_ms : 0);
      if (!throughout) {
        if (start < until && finish > from)
          return true;
      } else {
        // Sorted starts make a gap conclusive, including between adjacent bans.
        if (start > covered)
          return false;
        covered = std::max(covered, finish);
        if (covered >= until)
          return true;
      }
    }
  }
  return false;
}

bool closed(const Calendar& calendar, Mode mode, int64_t from, int64_t until, bool throughout) {
  if (calendar.empty())
    return false;
  using namespace std::chrono;
  constexpr int64_t tbilisi = 4 * 3600000;
  from += tbilisi;
  until = std::max(from + 1, until + tbilisi);
  uint16_t blocked_months = 0;
  for (const auto& rule : calendar)
    if (rule.modes & bit(mode))
      blocked_months |= rule.months;
  if (!blocked_months)
    return weekly_closed(calendar, mode, from, until, throughout);
  if (blocked_months == 0xfff)
    return true;
  while (from < until) {
    auto date = year_month_day{sys_days{days{from / day_ms}}};
    auto next = sys_days{(date.year() / date.month() + months{1}) / day{1}};
    auto end = std::min(until, next.time_since_epoch().count() * day_ms);
    if (blocked_months & bit(unsigned(date.month()) - 1)) {
      if (!throughout)
        return true;
    } else {
      const bool denied = weekly_closed(calendar, mode, from, end, throughout);
      if (denied != throughout)
        return denied;
      // A full closed week repeats even beyond the current month.
      if (throughout && end - from >= 7 * day_ms)
        return true;
    }
    from = end;
  }
  return throughout;
}

int64_t travel_ms(const Road& road, const Policy& p, uint16_t limit, uint32_t length) {
  static constexpr std::array caps = {130, 80, 110, 85, 100, 45, 20, 5, 5};
  int speed = std::min<int>(limit, caps[static_cast<size_t>(p.mode)]);
  bool cycling = p.mode == Mode::Bicycle && !road.has(Flag::Dismount);
  bool on_foot =
      p.mode == Mode::Hiking || p.mode == Mode::Pedestrian || (p.mode == Mode::Bicycle && !cycling);
  if (on_foot || cycling) {
    if (road.type == Type::Steps)
      speed = std::min(speed, 2);
    if (road.surface != Surface::Paved || road.type == Type::Trail) {
      bool rough = road.surface == Surface::Dirt || road.surface == Surface::Rock;
      speed = std::min(speed, cycling ? (rough ? 8 : 14) : (rough ? 3 : 4));
    }
    if (p.mode == Mode::Bicycle && !cycling)
      speed = std::min(speed, 4);
    if (p.step_free)
      speed = std::min(speed, 4);
  } else if (road.surface != Surface::Paved) {
    speed = std::min(speed, road.surface == Surface::Gravel ? 30 : 15);
  }
  int64_t time = (int64_t(length) * 36 + 10 * speed - 1) / (10 * speed);
  if (on_foot || cycling) {
    int64_t climb = int64_t(road.up) * (cycling ? 4000 : 6000);
    int64_t descent = int64_t(road.down) * (road.difficulty >= 2 ? 2500 : 1000);
    time += (climb + descent) * length / road.length();
  }
  return time;
}

int64_t preference(const Road& r, Mode mode, int64_t travel) {
  int64_t penalty = 0;
  if (mode == Mode::Bicycle) {
    if (r.has(Flag::Stress))
      penalty += travel * 2;
    if (!r.has(Flag::Protected) && r.type != Type::Cycleway)
      penalty += travel / 5;
    if (r.has(Flag::Dismount))
      penalty += 12000;
  }
  if (mode == Mode::Bicycle || mode == Mode::Pedestrian || mode == Mode::Hiking) {
    if (r.has(Flag::Uncontrolled))
      penalty += r.has(Flag::Stress) ? 120000 : 30000;
    if (r.type == Type::Steps)
      penalty += 15000;
    if (mode == Mode::Hiking && r.has(Flag::Exposed))
      penalty += travel / 3;
  }
  if ((mode == Mode::Moped || mode == Mode::Motorcycle) && r.surface != Surface::Paved)
    penalty += travel / 2;
  return penalty;
}

uint32_t change_distance(const Policy& p, const Road& r) {
  uint32_t seconds = p.mode == Mode::Truck || p.mode == Mode::Bus ? 4 : 3;
  return std::max(12000u, (r.speed * seconds * 10000 + 35) / 36);
}
} // namespace

int64_t motor_time(const Graph& g, const Road& road, Mode mode, uint32_t length) {
  // A road-level observation cannot distinguish lanes. Use one reference speed per mode.
  uint16_t speed = 0;
  for (Id i = road.first; i < road.limit; ++i) {
    if (g.lanes[i].access & bit(mode))
      speed = std::max<uint16_t>(speed, g.lanes[i].speed);
  }
  Policy profile{};
  profile.mode = mode;
  return travel_ms(road, profile, speed ? speed : road.speed, length);
}

int64_t minimum_weight(const Road& road, Mode mode) {
  Policy policy{};
  policy.mode = mode;
  const auto travel = travel_ms(road, policy, road.speed, road.length());
  return travel + preference(road, mode, travel);
}

bool eligible(const Lane& lane, const Policy& p) {
  if (!(lane.access & bit(p.mode)))
    return false;
  if (lane.kind == Kind::Bus)
    return p.mode == Mode::Bus || (p.mode == Mode::Taxi && p.permissions.taxi_through) ||
           ((p.mode == Mode::Motorcycle || p.mode == Mode::Moped) && p.permissions.two_wheels);
  return true;
}

bool allowed(const Graph& g, const Policy& p, Id id) {
  const auto& lane = g.lanes[id];
  const auto& road = g.roads[lane.road];
  if (!eligible(lane, p) || !road.free || road.type == Type::Ferry || road.type == Type::RailFerry ||
      road.has(Flag::TollBooth) || road.has(Flag::Closed) || road.has(Flag::Ford) ||
      road.has(Flag::ViaFerrata) || blocked(p.blocked_lanes, id) ||
      blocked(p.blocked_roads, lane.road) || (p.traffic && p.traffic->closed[lane.road]))
    return false;
  if (road.type == Type::Motorway && (p.mode == Mode::Moped || p.mode == Mode::Bicycle ||
                                      p.mode == Mode::Pedestrian || p.mode == Mode::Hiking))
    return false;
  if (road.type == Type::Trail &&
      (p.mode != Mode::Hiking && p.mode != Mode::Pedestrian && p.mode != Mode::Bicycle))
    return false;
  if ((road.type == Type::Steps || road.type == Type::Footway || road.type == Type::Cycleway) &&
      p.mode != Mode::Pedestrian && p.mode != Mode::Hiking && p.mode != Mode::Bicycle)
    return false;
  if (p.mode == Mode::Bicycle && road.type == Type::Steps && !road.has(Flag::Dismount))
    return false;
  if (p.step_free && (road.type == Type::Steps || road.has(Flag::WheelchairBlocked)))
    return false;
  if (road.difficulty > p.difficulty || (road.has(Flag::Exposed) && !p.exposed))
    return false;
  return p.mode == Mode::Pedestrian || p.mode == Mode::Hiking || p.mode == Mode::Bicycle ||
         fits(p.vehicle, road.limits);
}

bool permitted_turn(const Movement& move, const Policy& p, Id id) {
  return (move.access & bit(p.mode)) && !blocked(p.blocked_moves, id);
}

bool change_plan(const Graph& g, const Policy& p, const Step& s, Changes* out) {
  if (s.entry == s.exit)
    return true;
  bool right = s.entry < s.exit;
  auto length = change_distance(p, g.roads[g.lanes[s.entry].road]);
  auto cursor = s.start;
  size_t n = 0;
  for (Id id = s.entry; id != s.exit;) {
    const auto& spans = right ? g.lanes[id].right : g.lanes[id].left;
    auto next = right ? id + 1 : id - 1;
    if (!allowed(g, p, next))
      return false;
    auto it = std::find_if(spans.begin(), spans.end(), [&](auto span) {
      return std::max(cursor, span.begin + s.margin) + length + s.margin <= std::min(s.end, span.end);
    });
    if (it == spans.end())
      return false;
    auto start = std::max(cursor, it->begin + s.margin);
    cursor = start + length;
    if (out)
      (*out)[n++] = {next, start, cursor, it->end - length - s.margin};
    id = next;
  }
  if (out) {
    // A later dashed span cannot extend the continuous window across a solid line.
    cursor = s.end - s.margin;
    while (n) {
      auto& change = (*out)[--n];
      change.latest = std::min(change.latest, cursor - length);
      cursor = change.latest;
    }
  }
  return true;
}

std::optional<Step> evaluate(const Graph& g,
                             const Policy& p,
                             Id entry,
                             Id exit,
                             uint32_t start,
                             uint32_t end,
                             Id movement,
                             uint32_t margin) {
  if (end < start || !allowed(g, p, entry))
    return {};
  const auto& lane = g.lanes[entry];
  Step step{entry, exit, movement, start, end, lane.road, 0, 0, 0, 0, margin};
  const auto& road = g.roads[lane.road];
  int64_t delay = 0, penalty = 0;
  if (movement != none) {
    const auto& m = g.moves[movement];
    if (!permitted_turn(m, p, movement))
      return {};
    delay = m.delay_s * 1000;
    if (m.turn == Turn::Uturn)
      penalty += 30000;
  }
  if (!change_plan(g, p, step, nullptr))
    return {};
  auto speed = lane.speed;
  for (auto id = std::min(entry, exit); id <= std::max(entry, exit); ++id)
    speed = std::min(speed, g.lanes[id].speed);
  uint32_t length = end - start;
  step.travel = travel_ms(road, p, speed, length);
  if (!p.delays.empty()) {
    auto it = std::lower_bound(p.delays.begin(), p.delays.end(), std::pair{lane.road, 0u});
    if (it != p.delays.end() && it->first == lane.road)
      step.travel += int64_t(it->second) * 1000 * length / road.length();
  }
  step.time = step.travel + delay;
  penalty += std::abs(int(entry) - int(exit)) * change_penalty(p.mode);
  step.weight = step.time + penalty + (length ? preference(road, p.mode, step.travel) : 0);
  // A traffic estimate must never advance the legal clock past a scheduled restriction.
  if (p.traffic)
    step.weight += p.traffic->impact(step, p.mode).penalty;
  return step;
}

bool open_at_departure(const Road& road, const Policy& policy, int64_t seconds) {
  return !closed(road.closed, policy.mode, seconds * 1000, seconds * 1000 + 1, false);
}

bool open_at(const Graph& g,
             const Policy& p,
             const Step& s,
             int64_t arrival,
             int64_t horizon,
             int64_t reserve) {
  const auto& road = g.roads[g.lanes[s.entry].road];
  // Occupancy is half-open, but an instantaneous turn includes the last possible crossing.
  auto end = arrival + (horizon ? horizon : std::max<int64_t>(1, s.time) + reserve);
  if (closed(road.closed, p.mode, arrival, end, horizon != 0))
    return false;
  for (auto i = std::min(s.entry, s.exit); i <= std::max(s.entry, s.exit); ++i) {
    if (closed(g.lanes[i].closed, p.mode, arrival, end, horizon != 0))
      return false;
  }
  // A turn cannot begin before the approach is traversed. For a one-instant
  // snapshot, keep the sample inside the requested half-open window.
  const auto turn = horizon ? std::min(arrival + s.travel, end - 1) : arrival + s.travel;
  const auto turn_end = end + (!horizon && s.time && s.time == s.travel);
  return s.move == none || !closed(g.moves[s.move].closed, p.mode, turn, turn_end, horizon != 0);
}

// Find the last reopening and the start of a ban that covers the rest of the trip.
void constrain_access(const Graph& g,
                      const Query& q,
                      const Step& s,
                      int64_t horizon,
                      AccessWindow& window) {
  const auto start = q.departure * 1000;
  auto restrict = [&](const Calendar& calendar, int64_t offset, int64_t duration) {
    if (calendar.empty())
      return;
    const auto mode = q.policy.mode;
    auto end = start + horizon;
    if (!closed(calendar, mode, start, end, false))
      return;
    auto last = [&](bool blocked) {
      auto low = start, high = end;
      while (high - low > 1) {
        auto mid = low + (high - low) / 2;
        if (closed(calendar, mode, mid, end, blocked) == blocked)
          high = mid;
        else
          low = mid;
      }
      return high;
    };
    if (closed(calendar, mode, end - 1, end, false)) {
      if (closed(calendar, mode, start, end, true)) {
        window.deadline = 0;
        return;
      }
      end = last(true);
      window.deadline = std::min(window.deadline, end - start - duration + 1);
      if (!closed(calendar, mode, start, end, false))
        return;
    }
    window.last_opening = std::max(window.last_opening, last(false) - start - offset);
  };
  const auto occupancy = std::max<int64_t>(1, s.time);
  restrict(g.roads[s.road].closed, 0, occupancy);
  for (Id i = std::min(s.entry, s.exit); i <= std::max(s.entry, s.exit); ++i)
    restrict(g.lanes[i].closed, 0, occupancy);
  if (s.move != none)
    restrict(g.moves[s.move].closed, s.travel, s.time + (s.time == s.travel));
}

// At least one traveller occupies the section until its earliest possible reserved finish.
int64_t required_entry(const Graph& g,
                       const Query& q,
                       const Step& s,
                       int64_t earliest_finish,
                       int64_t reserve) {
  int64_t required = 0;
  const auto limit = (g.valid_until - q.departure) * 1000;
  auto constrain = [&](const Calendar& calendar, int64_t offset, int64_t end) {
    if (calendar.empty())
      return;
    auto from = q.departure * 1000;
    auto after = required + offset;
    // A ban covering the earliest exit forces entry past the entire continuous ban.
    auto overlaps = [&](int64_t t) {
      if (t < end)
        return closed(calendar, q.policy.mode, from + t, from + end, false);
      return closed(calendar, q.policy.mode, from + end - 1, from + t + 1, true);
    };
    if (after >= end || !overlaps(after))
      return;
    auto high = std::max(limit, end);
    while (high - after > 1) {
      auto mid = after + (high - after) / 2;
      if (overlaps(mid))
        after = mid;
      else
        high = mid;
    }
    required = std::max(required, high - offset);
  };
  // A road reopening may push the entire traversal into a lane or turn ban.
  // A bounded number of passes is sufficient for a lower bound. The route
  // itself is always checked against all three calendars at its actual time.
  for (int i = 0; i < 4; ++i) {
    const auto end = earliest_finish + !s.time;
    constrain(g.roads[s.road].closed, 0, end);
    for (Id id = std::min(s.entry, s.exit); id <= std::max(s.entry, s.exit); ++id)
      constrain(g.lanes[id].closed, 0, end);
    if (s.move != none)
      constrain(g.moves[s.move].closed, s.travel, end + (s.time && s.time == s.travel));
    if (!required || required + s.time + reserve <= earliest_finish || required >= limit)
      break;
    earliest_finish = required + s.time + reserve;
  }
  return required;
}

// Bound elapsed time by lane visits, allowing a partial start on each leg.
int64_t trip_bound(const Graph& g, const Query& q, const Budget& budget, bool reserved) {
  int64_t total = 0, longest = 0;
  uint32_t shortest = none;
  auto delay = q.policy.delays.begin();
  for (Id id = 0; id < g.roads.size(); ++id) {
    if (id % 128 == 0)
      budget.check();
    const auto& road = g.roads[id];
    auto slowest = road.speed;
    int64_t signal = 0;
    for (Id lane = road.first; lane < road.limit; ++lane) {
      slowest = std::min(slowest, g.lanes[lane].speed);
      for (Id move : g.lanes[lane].outgoing)
        signal = std::max(signal, int64_t(g.moves[move].delay_s) * 1000);
    }
    auto travel = travel_ms(road, q.policy, slowest, road.length());
    if (delay != q.policy.delays.end() && delay->first == id) {
      travel += int64_t(delay->second) * 1000;
      ++delay;
    }
    if (reserved && q.policy.traffic) {
      Step section{};
      section.road = id;
      section.end = road.length();
      travel += q.policy.traffic->impact(section, q.policy.mode).penalty;
    }
    // Each representative lane can travel with any subset of the other lanes.
    int64_t width = road.limit - road.first;
    int64_t visits = q.possible_lanes.empty() ? width : width << (width - 1);
    total += visits * (travel + signal);
    longest = std::max(longest, travel + signal);
    shortest = std::min(shortest, road.length());
  }
  // Until the GPS margin clears, revisiting a lane can restore a missed change window.
  const int64_t prefix = 1 + (q.origin_margin + shortest - 1) / shortest;
  const auto legs = int64_t(q.locations.size() - 1);
  const auto limit = int64_t(max_steps) * longest;
  return std::min(limit, (std::min(total, limit) + prefix * longest) * legs) + 1;
}

// A ban spanning the last permissible reopening leaves only the earlier arrival window.
int64_t destination_horizon(const Graph& g, const Query& q, int64_t cutoff, int64_t horizon) {
  const auto& end = q.locations.back();
  if (cutoff >= horizon || end.opposite != none)
    return horizon;
  const auto& rules = g.roads[end.road].closed;
  const auto at = q.departure * 1000;
  if (!closed(rules, q.policy.mode, at + cutoff, at + cutoff + 1, false))
    return horizon;
  int64_t low = 0, high = cutoff;
  while (low < high) {
    auto mid = (low + high) / 2;
    if (closed(rules, q.policy.mode, at + mid, at + cutoff + 1, true))
      high = mid;
    else
      low = mid + 1;
  }
  return low + 1;
}

// Every arrival window includes at least the unavoidable reserve on the first road.
bool destination_conflict(const Graph& g, const Query& q, const Budget& budget, int64_t horizon) {
  const auto& start = q.locations.front();
  const auto& end = q.locations.back();
  if (start.opposite != none || end.opposite != none || start.road == end.road ||
      g.roads[end.road].closed.empty())
    return false;
  Step approach{};
  approach.road = start.road;
  approach.start = start.offset;
  approach.end = g.roads[start.road].length();
  auto reserve = q.policy.traffic->impact(approach, q.policy.mode).penalty;
  if (reserve >= horizon)
    return true;
  auto latest = std::min(horizon - reserve, trip_bound(g, q, budget));
  // Each arrival interval intersects [reserve, latest), or contains reserve if latest is smaller.
  auto at = q.departure * 1000;
  return closed(g.roads[end.road].closed, q.policy.mode, at + reserve, at + latest, true);
}

} // namespace valhalla::georgia::detail
