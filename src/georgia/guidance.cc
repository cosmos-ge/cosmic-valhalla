#include "policy.h"
#include "traffic.h"

#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include <algorithm>
#include <cmath>
#include <span>

namespace valhalla::georgia::detail {
namespace {
using Writer = rapidjson::Writer<rapidjson::StringBuffer>;

const char* instruction(Turn turn, bool english) {
  static constexpr std::array en = {"Continue straight",
                                    "Bear left",
                                    "Turn left",
                                    "Turn sharply left",
                                    "Bear right",
                                    "Turn right",
                                    "Turn sharply right",
                                    "Make a U-turn",
                                    "Enter the roundabout",
                                    "Stay on the roundabout",
                                    "Exit the roundabout",
                                    "Merge left",
                                    "Merge right",
                                    "You have arrived",
                                    "Waypoint"};
  static constexpr std::array ka = {"გააგრძელეთ პირდაპირ",
                                    "ოდნავ მარცხნივ",
                                    "მოუხვიეთ მარცხნივ",
                                    "მკვეთრად მოუხვიეთ მარცხნივ",
                                    "ოდნავ მარჯვნივ",
                                    "მოუხვიეთ მარჯვნივ",
                                    "მკვეთრად მოუხვიეთ მარჯვნივ",
                                    "მობრუნდით",
                                    "შედით წრეზე",
                                    "გააგრძელეთ წრეზე",
                                    "გადით წრიდან",
                                    "გადადით მარცხენა ზოლში",
                                    "გადადით მარჯვენა ზოლში",
                                    "თქვენ მიხვედით დანიშნულების ადგილზე",
                                    "შუალედური გაჩერება"};
  static_assert(en.size() == turns.size() && ka.size() == turns.size());
  return (english ? en : ka)[static_cast<size_t>(turn)];
}

void write_point(Writer& w, Point p) {
  w.StartArray();
  w.Double(p.lon_e6 / 1e6);
  w.Double(p.lat_e6 / 1e6);
  w.EndArray();
}

void append_delta(std::string& encoded, int32_t delta) {
  auto value = static_cast<uint32_t>(delta < 0 ? -2 * delta - 1 : 2 * delta);
  while (value >= 32) {
    encoded.push_back(static_cast<char>((value & 31) + 95));
    value >>= 5;
  }
  encoded.push_back(static_cast<char>(value + 63));
}

// A corridor must preserve every lane, and no other shallow exit may look like the continuation.
Id straight(const Graph& g, const Lane& lane) {
  Id found = none;
  if (!lane.closed.empty())
    return none;
  for (auto edge : lane.outgoing) {
    const auto& m = g.moves[edge];
    if (m.turn != Turn::Through) {
      if (m.turn == Turn::SlightLeft || m.turn == Turn::SlightRight || m.turn == Turn::MergeLeft ||
          m.turn == Turn::MergeRight || m.rotation <= 55 || m.rotation >= 305)
        return none;
      continue;
    }
    if (found != none || m.sign || !m.closed.empty() || m.access != lane.access || m.delay_s ||
        (m.rotation > 25 && m.rotation < 335))
      return none;
    found = edge;
  }
  return found;
}

bool uniform(const Graph& g, const Road& left, const Road& right) {
  if (left.level != right.level || left.end_level != right.end_level ||
      left.level != left.end_level || left.name != right.name || left.flags != right.flags ||
      left.type != right.type || left.speed != right.speed || left.difficulty != right.difficulty ||
      left.surface != right.surface || left.limit - left.first != right.limit - right.first ||
      left.limits != right.limits || !left.closed.empty() || !right.closed.empty())
    return false;
  for (Id x = left.first, y = right.first; x < left.limit; ++x, ++y) {
    const auto& from = g.lanes[x];
    const auto& to = g.lanes[y];
    if (from.kind != to.kind || from.speed != to.speed || from.access != to.access ||
        from.left_cm != to.left_cm || from.right_cm != to.right_cm || !to.closed.empty() ||
        g.continuations[x] == none || g.moves[g.continuations[x]].to != y)
      return false;
  }
  return true;
}

bool continuous(const Graph& g, const Policy& p, const Step& before, const Step& after) {
  if (before.move == none || before.entry != before.exit || after.entry != after.exit ||
      g.continuations[before.exit] != before.move)
    return false;
  if (p.blocked_moves.empty() && p.blocked_lanes.empty())
    return true;
  const auto& left = g.roads[g.lanes[before.exit].road];
  const auto& right = g.roads[g.lanes[after.entry].road];
  for (Id x = left.first, y = right.first; x < left.limit; ++x, ++y) {
    if (allowed(g, p, x) != allowed(g, p, y) ||
        std::binary_search(p.blocked_moves.begin(), p.blocked_moves.end(), g.continuations[x]))
      return false;
  }
  return true;
}

struct Run {
  int64_t length = 0, time = 0, weight = 0;
  void add(const Step& s) {
    length += s.end - s.start;
    time += s.time;
    weight += s.weight;
  }
};

void write_changes(Writer& w, const Graph& g, const Query& q, const Step& s, const Road& r) {
  w.Key("changes");
  w.StartArray();
  if (s.entry != s.exit) {
    Changes changes;
    if (!change_plan(g, q.policy, s, &changes))
      throw Error("invalid_plan");
    for (auto i = 0; i < std::abs(int(s.exit) - int(s.entry)); ++i) {
      const auto& c = changes[i];
      w.StartObject();
      w.Key("lane");
      w.Uint(c.lane - r.first + 1);
      w.Key("after_m");
      w.Double((c.begin - s.start) / 1000.);
      w.Key("by_m");
      w.Double((c.end - s.start) / 1000.);
      w.Key("latest_start_m");
      w.Double((c.latest - s.start) / 1000.);
      w.EndObject();
    }
  }
  w.EndArray();
}

struct Arrival {
  int64_t latest;
  std::vector<int64_t> earlier;
  int64_t reserve = 0;
};

bool lane_access(const Graph& g, const Query& q, const Step& s, Id id, const Arrival& at) {
  if (g.lanes[id].closed.empty() && g.roads[s.road].closed.empty())
    return allowed(g, q.policy, id);
  // A lane can clear the section before a slower neighbour reaches a timed closure.
  auto stay = evaluate(g, q.policy, id, id, s.start, s.end);
  if (!stay || !open_at(g, q.policy, *stay, at.latest, 0, at.reserve))
    return false;
  for (auto delta : at.earlier)
    if (!open_at(g, q.policy, *stay, at.latest + delta, 0, at.reserve))
      return false;
  return true;
}

void write_lanes(Writer& w,
                 const Graph& g,
                 const Query& q,
                 const Step& s,
                 const Road& r,
                 const Arrival& arrival,
                 std::span<const LaneOption> options) {
  w.Key("lanes");
  w.StartArray();
  for (Id id = r.first; id < r.limit; ++id) {
    const auto& lane = g.lanes[id];
    w.StartObject();
    w.Key("lane");
    w.Uint(id - r.first + 1);
    w.Key("kind");
    w.String(kinds[static_cast<size_t>(lane.kind)]);
    if (lane.measured()) {
      w.Key("left_cm");
      w.Int(lane.left_cm);
      w.Key("right_cm");
      w.Int(lane.right_cm);
    }
    w.Key("indications");
    w.StartArray();
    for (size_t turn = 0; turn < turns.size(); ++turn) {
      if (lane.arrows & bit(turn))
        w.String(turns[turn]);
    }
    w.EndArray();
    w.Key("access");
    w.Bool(lane_access(g, q, s, id, arrival));
    w.Key("active");
    w.Bool(id == s.exit ||
           std::any_of(options.begin(), options.end(), [&](auto x) { return x.exit == id; }));
    w.EndObject();
  }
  w.EndArray();
}

// Count distinct arms and suppress ordinals when the exit order is uncertain.
struct Exit {
  uint32_t number = 0;
  const Text* destination = nullptr;
};

Exit roundabout_exit(const Graph& g, Mode mode, const Plan& plan, size_t i, const Budget& budget) {
  uint32_t number = 0;
  while (++i < plan.steps.size()) {
    if (i % 64 == 0)
      budget.check();
    const auto& step = plan.steps[i];
    if (step.move == none)
      break;
    auto turn = g.moves[step.move].turn;
    if (turn != Turn::StayRoundabout && turn != Turn::ExitRoundabout)
      break;
    const auto& road = g.roads[g.lanes[step.exit].road];
    Id arm = none;
    for (Id lane = road.first; lane < road.limit; ++lane) {
      for (Id edge : g.lanes[lane].outgoing) {
        const auto& move = g.moves[edge];
        if (move.turn == Turn::ExitRoundabout) {
          auto dest = g.lanes[move.to].road;
          auto type = g.roads[dest].type;
          if (mode != Mode::Pedestrian && mode != Mode::Bicycle && mode != Mode::Hiking &&
              (type == Type::Cycleway || type == Type::Footway || type == Type::Steps ||
               type == Type::Trail))
            continue;
          if (arm != none && dest != arm)
            return {};
          arm = dest;
        }
      }
    }
    if (arm != none)
      ++number;
    if (turn == Turn::ExitRoundabout) {
      const auto& m = g.moves[step.move];
      return {number, m.sign ? &m.sign->text : &g.roads[g.lanes[m.to].road].name};
    }
  }
  return {};
}

void write_limits(Writer& w, const Vehicle& limits) {
  if (!limits.height && !limits.width && !limits.length && !limits.mass && !limits.axle &&
      limits.hazmat)
    return;
  w.Key("limits");
  w.StartObject();
  auto dimension = [&](const char* key, uint32_t value) {
    if (value) {
      w.Key(key);
      w.Uint(value);
    }
  };
  dimension("height_cm", limits.height);
  dimension("width_cm", limits.width);
  dimension("length_cm", limits.length);
  dimension("mass_kg", limits.mass);
  dimension("axle_kg", limits.axle);
  if (!limits.hazmat) {
    w.Key("hazmat");
    w.Bool(false);
  }
  w.EndObject();
}

bool scheduled(const Graph& g, Mode mode, const Step& s, std::span<const LaneOption> options) {
  auto applies = [&](const Calendar& rules) {
    return std::any_of(rules.begin(), rules.end(),
                       [&](auto& rule) { return rule.modes & bit(mode); });
  };
  if (applies(g.roads[s.road].closed))
    return true;
  auto uses = [&](const LaneOption& choice) {
    for (Id i = std::min(choice.entry, choice.exit); i <= std::max(choice.entry, choice.exit); ++i)
      if (applies(g.lanes[i].closed))
        return true;
    return choice.movement != none && applies(g.moves[choice.movement].closed);
  };
  return options.empty() ? uses({s.entry, s.exit, s.move})
                         : std::any_of(options.begin(), options.end(), uses);
}

void write_step(Writer& w,
                const Graph& g,
                const Query& q,
                const Step& s,
                const Run& run,
                size_t begin,
                size_t end,
                const Arrival& arrival,
                std::span<const LaneOption> options,
                Exit circle,
                bool last,
                bool first) {
  const auto& lane = g.lanes[s.exit];
  const auto& r = g.roads[lane.road];
  auto movement = s.move == none ? nullptr : &g.moves[s.move];
  Turn turn = movement ? movement->turn : (last ? Turn::Arrive : Turn::Stop);
  w.StartObject();
  w.Key("leg");
  w.Uint(s.leg);
  if (!q.compact) {
    w.Key("road");
    w.String(r.id.c_str());
  }
  w.Key("name");
  w.String(r.name.get(q.english).c_str());
  if (r.edge_id && !q.compact) {
    w.Key("edge_id");
    w.Uint64(*r.edge_id);
    w.Key("way_id");
    w.Uint64(*r.way_id);
  }
  w.Key("begin");
  w.Uint(begin);
  w.Key("end");
  w.Uint(end);
  if (!q.compact) {
    w.Key("from");
    w.Double(double(s.start) / r.length());
    w.Key("to");
    w.Double(double(s.end) / r.length());
  }
  w.Key("distance_m");
  w.Double(run.length / 1000.);
  w.Key("time_ms");
  w.Int64(run.time);
  w.Key("weight_ms");
  w.Int64(run.weight);
  w.Key("level");
  w.Int(r.level);
  if (r.end_level != r.level) {
    w.Key("end_level");
    w.Int(r.end_level);
  }
  w.Key("lane_count");
  w.Uint(r.limit - r.first);
  w.Key("entry_lane");
  bool uncertain = !options.empty();
  if (uncertain || (first && q.locations.front().lane == none)) {
    w.Null();
    if (!uncertain) {
      w.Key("recommended_entry_lane");
      w.Uint(s.entry - r.first + 1);
    }
  } else {
    w.Uint(s.entry - r.first + 1);
  }
  w.Key("exit_lane");
  if (std::any_of(options.begin(), options.end(), [&](auto x) { return x.exit != s.exit; }))
    w.Null();
  else
    w.Uint(s.exit - r.first + 1);
  w.Key("lane_kind");
  if (std::any_of(options.begin(), options.end(),
                  [&](auto x) { return g.lanes[x.exit].kind != lane.kind; }))
    w.Null();
  else
    w.String(kinds[static_cast<size_t>(lane.kind)]);
  if (!q.compact || r.limit - r.first > 1)
    write_lanes(w, g, q, s, r, arrival, options);
  if (uncertain) {
    w.Key("lane_options");
    w.StartArray();
    for (auto option : options) {
      w.StartObject();
      w.Key("entry_lane");
      w.Uint(option.entry - r.first + 1);
      w.Key("exit_lane");
      w.Uint(option.exit - r.first + 1);
      if (option.movement != none) {
        auto target = g.moves[option.movement].to;
        w.Key("next_lane");
        w.Uint(target - g.roads[g.lanes[target].road].first + 1);
      }
      auto variant = s;
      variant.entry = option.entry;
      variant.exit = option.exit;
      write_changes(w, g, q, variant, r);
      w.EndObject();
    }
    w.EndArray();
  } else {
    write_changes(w, g, q, s, r);
  }
  w.Key("turn");
  w.String(turns[static_cast<size_t>(turn)]);
  std::string prompt = instruction(turn, q.english);
  if (circle.number && (turn == Turn::EnterRoundabout || turn == Turn::ExitRoundabout)) {
    w.Key("exit_number");
    w.Uint(circle.number);
    if (turn == Turn::EnterRoundabout) {
      prompt += q.english ? " · Take exit " : " · აირჩიეთ გასასვლელი №";
      prompt += std::to_string(circle.number);
    }
  }
  if (movement) {
    const auto& next = g.roads[g.lanes[movement->to].road];
    w.Key("turn_degrees");
    w.Uint(movement->rotation);
    w.Key("next_lane");
    if (std::any_of(options.begin(), options.end(),
                    [&](auto x) { return g.moves[x.movement].to != movement->to; }))
      w.Null();
    else
      w.Uint(movement->to - next.first + 1);
    if (movement->sign) {
      const auto& sign = *movement->sign;
      w.Key("sign");
      w.StartObject();
      w.Key("ka");
      w.String(sign.text.ka.c_str());
      w.Key("en");
      w.String(sign.text.en.c_str());
      w.Key("bearing");
      w.Uint(sign.bearing);
      w.EndObject();
    }
    prompt += " · ";
    const auto& destination =
        turn == Turn::EnterRoundabout && circle.destination ? *circle.destination : next.name;
    prompt += (movement->sign ? movement->sign->text : destination).get(q.english);
  }
  w.Key("instruction");
  w.String(prompt.c_str());
  if (q.policy.mode != Mode::Pedestrian && q.policy.mode != Mode::Hiking &&
      q.policy.mode != Mode::Bicycle)
    write_limits(w, r.limits);
  w.Key("warnings");
  w.StartArray();
  if ((g.timed_modes & bit(q.policy.mode)) && scheduled(g, q.policy.mode, s, options))
    w.String("time_restriction");
  auto uses_bus = [&](Id entry, Id exit) {
    return std::any_of(g.lanes.begin() + std::min(entry, exit),
                       g.lanes.begin() + std::max(entry, exit) + 1,
                       [](const auto& l) { return l.kind == Kind::Bus; });
  };
  if (q.policy.mode != Mode::Bus &&
      (uses_bus(s.entry, s.exit) || std::any_of(options.begin(), options.end(),
                                                [&](auto x) { return uses_bus(x.entry, x.exit); })))
    w.String("yield_to_bus");
  if (r.has(Flag::Dismount) && q.policy.mode == Mode::Bicycle)
    w.String("dismount");
  if (r.type == Type::Steps)
    w.String("steps");
  if (r.has(Flag::Uncontrolled))
    w.String("uncontrolled_crossing");
  if (r.has(Flag::Stress))
    w.String("busy_road");
  if (r.has(Flag::Exposed))
    w.String("exposed");
  w.EndArray();
  if (r.difficulty) {
    w.Key("difficulty");
    w.Uint(r.difficulty);
  }
  w.EndObject();
}
} // namespace

void Graph::prepare_corridors() {
  continuations.reserve(lanes.size());
  for (const auto& lane : lanes)
    continuations.push_back(straight(*this, lane));
  for (auto& road : roads) {
    // Whole-section deltas start from the previous section's endpoint.
    auto previous = road.shape.front();
    for (auto point : road.shape.subspan(1)) {
      append_delta(road.deltas, point.lat_e6 - previous.lat_e6);
      append_delta(road.deltas, point.lon_e6 - previous.lon_e6);
      previous = point;
    }
    auto edge = continuations[road.first];
    if (edge != none && uniform(*this, road, roads[lanes[moves[edge].to].road]))
      continue;
    for (auto i = road.first; i < road.limit; ++i)
      continuations[i] = none;
  }
}

std::string serialize(const Graph& g, const Query& q, const Plan& plan, const Budget& budget) {
  if (plan.steps.empty() || plan.steps.size() > max_steps)
    throw Error("route_limit");
  rapidjson::StringBuffer out(nullptr, 1024 + plan.steps.size() * (q.compact ? 64 : 256));
  Writer w(out);
  w.StartObject();
  w.Key("version");
  w.Uint(1);
  w.Key("generation");
  w.String(g.generation.c_str());
  w.Key("tile_binding");
  w.String(g.binding == Binding::Native    ? "native"
           : g.binding == Binding::Package ? "package"
                                           : "unbound");
  w.Key("kind");
  w.String(g.synthetic ? "synthetic" : "survey");
  w.Key("mode");
  w.String(modes[static_cast<size_t>(q.policy.mode)]);
  w.Key("departure");
  w.Int64(q.departure);
  w.Key("reroute");
  w.Bool(q.reroute);
  if (q.origin_margin) {
    w.Key("origin_accuracy_m");
    w.Double(q.origin_margin / 1000.);
  }
  w.Key("origin_lane_known");
  w.Bool(q.locations.front().lane != none);
  std::string encoded;
  Point previous{};
  if (q.compact) {
    encoded.reserve(plan.steps.size() * 6);
    w.Key("sections");
  } else {
    w.Key("shape");
  }
  w.StartArray();
  auto point = [&](Point p) {
    if (!q.compact) {
      write_point(w, p);
      return;
    }
    append_delta(encoded, p.lat_e6 - previous.lat_e6);
    append_delta(encoded, p.lon_e6 - previous.lon_e6);
    previous = p;
  };
  std::vector<size_t> ends;
  ends.reserve(plan.steps.size());
  int64_t time = 0, weight = 0, length = 0;
  Traffic::Impact totals;
  double climb = 0, drop = 0;
  size_t count = 0;
  for (const auto& s : plan.steps) {
    if (!(ends.size() % 64))
      budget.check();
    const auto& road = g.roads[s.road];
    if (!count) {
      point(at(road, s.start));
      ++count;
    }
    if (q.compact && !s.start && s.end == road.length()) {
      if (road.shape.size() >= 256)
        budget.check();
      encoded.append(road.deltas);
      count += road.shape.size() - 1;
    } else {
      if (q.compact)
        previous = at(road, s.start);
      auto vertex = std::upper_bound(road.offsets.begin(), road.offsets.end(), s.start);
      for (; vertex != road.offsets.end() && *vertex < s.end; ++vertex) {
        if (count % 256 == 0)
          budget.check();
        point(road.shape[vertex - road.offsets.begin()]);
        ++count;
      }
      if (s.start != s.end) {
        point(at(road, s.end));
        ++count;
      }
    }
    if (count > max_points)
      throw Error("route_limit");
    ends.push_back(count - 1);
    if (q.compact) {
      w.StartArray();
      w.String(road.id.c_str());
      w.Uint(count - 1);
      if (road.edge_id)
        w.Uint64(*road.edge_id);
      w.EndArray();
    }
    length += s.end - s.start;
    if (q.origin_margin && length <= q.origin_margin && s.move != none) {
      auto fork = [&](Id lane) { return g.lanes[lane].outgoing.size() > 1; };
      const size_t i = ends.size() - 1;
      if (g.moves[s.move].turn != Turn::Through || fork(s.exit) ||
          (i < plan.options.size() && std::any_of(plan.options[i].begin(), plan.options[i].end(),
                                                  [&](auto x) { return fork(x.exit); })))
        throw Error("ambiguous_location");
    }
    time += s.time;
    weight += s.weight;
    if (q.policy.traffic) {
      auto part = q.policy.traffic->impact(s, q.policy.mode);
      totals.penalty += part.penalty;
      totals.covered += part.covered;
    }
    double fraction = double(s.end - s.start) / road.length();
    climb += road.up * fraction;
    drop += road.down * fraction;
  }
  if (q.departure * 1000 + time >= g.valid_until * 1000)
    throw Error("stale_survey");
  w.EndArray();
  if (q.compact) {
    w.Key("polyline6");
    w.String(encoded.c_str(), encoded.size());
  }
  w.Key("distance_m");
  w.Double(length / 1000.);
  w.Key("time_ms");
  w.Int64(time);
  w.Key("weight_ms");
  w.Int64(weight);
  if (q.policy.traffic) {
    const auto& traffic = *q.policy.traffic;
    w.Key("traffic");
    w.StartObject();
    w.Key("as_of_ms");
    w.Int64(traffic.as_of);
    w.Key("oldest_ms");
    w.Int64(traffic.oldest);
    w.Key("expires_ms");
    w.Int64(traffic.expires);
    w.Key("penalty_ms");
    w.Int64(totals.penalty);
    w.Key("reserved_time_ms");
    w.Int64(time + totals.penalty);
    w.Key("covered_m");
    w.Double(totals.covered / 1000.);
    w.Key("unknown_m");
    w.Double((length - totals.covered) / 1000.);
    w.EndObject();
  }
  w.Key("ascent_m");
  w.Double(climb);
  w.Key("descent_m");
  w.Double(drop);
  w.Key("steps");
  w.StartArray();
  Run run;
  Exit circle;
  size_t begin = 0, first = 0;
  Arrival arrival{q.departure * 1000, {}};
  for (size_t i = 0; i < plan.steps.size(); ++i) {
    if (!(i % 64))
      budget.check();
    auto& step = plan.steps[i];
    run.add(step);
    if (q.policy.traffic)
      arrival.reserve += q.policy.traffic->impact(step, q.policy.mode).penalty;
    if (i)
      arrival.latest += plan.steps[i - 1].time;
    bool last = i + 1 == plan.steps.size();
    if (q.compact && !last && i >= plan.options.size() &&
        continuous(g, q.policy, step, plan.steps[i + 1]))
      continue;
    if (step.move == none)
      circle = {};
    else if (g.moves[step.move].turn == Turn::EnterRoundabout)
      circle = roundabout_exit(g, q.policy.mode, plan, i, budget);
    std::span<const LaneOption> options;
    if (i < plan.options.size())
      options = plan.options[i];
    write_step(w, g, q, step, run, begin, ends[i], arrival, options, circle, last, first == 0);
    // After the first common lane, every driver's time difference remains constant.
    if (!last && (g.timed_modes & bit(q.policy.mode)) && i + 1 == plan.options.size()) {
      for (const auto& option : options) {
        auto variant = evaluate(g, q.policy, option.entry, option.exit, step.start, step.end,
                                option.movement, step.margin);
        if (!variant)
          throw Error("invalid_plan");
        if (variant->time != step.time)
          arrival.earlier.push_back(variant->time - step.time);
      }
    }
    first = i + 1;
    begin = ends[i];
    run = {};
    if (out.GetSize() > 16 * 1024 * 1024 - 2)
      throw Error("route_limit");
  }
  w.EndArray();
  w.EndObject();
  std::string result(out.GetString(), out.GetSize());
  budget.check();
  return result;
}
} // namespace valhalla::georgia::detail
