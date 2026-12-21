#include "input.h"
#include "policy.h"
#include "traffic.h"

namespace valhalla::georgia::detail {
namespace {
constexpr Input request_input{"invalid_request"};

Position locate(const Graph& g, const Json& p, Query& q, const Budget& budget) {
  request_input.require(p.IsObject());
  Position pos;
  if (p.HasMember("road")) {
    request_input.fields(p, {"road", "along", "lane"});
    pos.road = g.find(request_input.id(p["road"]));
    double fraction = request_input.real(request_input.get(p, "along"), 0, 1);
    pos.offset = std::lround(g.roads[pos.road].length() * fraction);
  } else {
    request_input.fields(p, {"lon", "lat", "accuracy", "heading", "heading_accuracy", "level", "lane",
                             "lane_count"});
    Fix fix{};
    fix.point = request_input.point(request_input.get(p, "lon"), request_input.get(p, "lat"));
    fix.accuracy = p.HasMember("accuracy") ? request_input.real(p["accuracy"], .1, 45) : 5;
    if (p.HasMember("level"))
      fix.level = request_input.level(p["level"]);
    if (p.HasMember("heading") || p.HasMember("heading_accuracy")) {
      double degrees = request_input.real(request_input.get(p, "heading"), 0, 360);
      fix.heading_accuracy = request_input.real(request_input.get(p, "heading_accuracy"), 0, 180);
      if (fix.heading_accuracy <= 25)
        fix.heading = degrees;
    }
    fix.reroute = q.locations.empty() && q.reroute;
    if (fix.reroute)
      q.origin_margin = std::ceil(fix.accuracy * 1000);
    fix.lane = request_input.optional(p, "lane", 1, max_lanes);
    if (p.HasMember("lane_count")) {
      request_input.require(fix.lane && p.HasMember("heading"));
      fix.lane_count = request_input.number(p["lane_count"], fix.lane, max_lanes);
    }
    pos = snap(g, fix, q.policy, budget);
    if (fix.lane > g.roads[pos.road].limit - g.roads[pos.road].first)
      throw Error("ambiguous_location");
    if (pos.opposite != none && p.HasMember("lane"))
      throw Error("ambiguous_location");
  }
  if (p.HasMember("lane"))
    pos.lane = g.lane(pos.road, request_input.number(p["lane"], 1, max_lanes));
  return pos;
}

void block(const Graph& g, Policy& policy, const Json& j) {
  request_input.fields(j, {"road", "lane", "to", "to_lane"});
  auto road = g.find(request_input.id(request_input.get(j, "road")));
  if (!j.HasMember("lane")) {
    request_input.require(!j.HasMember("to") && !j.HasMember("to_lane"));
    policy.blocked_roads.push_back(road);
    return;
  }
  Id lane = g.lane(road, request_input.number(j["lane"], 1, max_lanes));
  if (!j.HasMember("to")) {
    request_input.require(!j.HasMember("to_lane"));
    policy.blocked_lanes.push_back(lane);
    return;
  }
  Id to = g.lane(g.find(request_input.id(j["to"])),
                 request_input.number(request_input.get(j, "to_lane"), 1, max_lanes));
  for (auto id : g.lanes[lane].outgoing) {
    if (g.moves[id].to == to) {
      policy.blocked_moves.push_back(id);
      return;
    }
  }
  throw Error("generation_mismatch");
}
} // namespace

Query parse(const Graph& g,
            std::string_view request,
            Permissions permissions,
            Budget& budget,
            std::shared_ptr<const Traffic> traffic) {
  auto doc = request_input.read(request, 64u << 10);
  request_input.fields(doc, {"version", "generation", "mode", "departure", "arrive_by", "language",
                             "format", "locations", "reroute", "vehicle", "truck", "step_free",
                             "exposed", "max_difficulty", "blocked", "delays", "budget_ms"});
  request_input.number(request_input.get(doc, "version"), 1, 1);
  budget.deadline +=
      std::chrono::milliseconds(request_input.optional(doc, "budget_ms", 1, 5000, 2000));
  budget.check();
  if (request_input.id(request_input.get(doc, "generation")) != g.generation)
    throw Error("generation_mismatch");
  Query q{};
  q.departure = request_input.number(request_input.get(doc, "departure"), min_time, max_time);
  if (q.departure < g.valid_from || q.departure >= g.valid_until)
    throw Error("stale_survey");
  if (doc.HasMember("arrive_by")) {
    int64_t latest = request_input.number(doc["arrive_by"], q.departure, max_time);
    q.arrival_limit = (latest - q.departure) * 1000 + 1;
  }
  q.english =
      doc.HasMember("language") && request_input.choice<int>(doc["language"], std::array{"ka", "en"});
  q.compact = doc.HasMember("format") &&
              request_input.choice<int>(doc["format"], std::array{"detail", "navigation"});
  q.reroute = request_input.boolean(doc, "reroute");
  auto& policy = q.policy;
  policy.mode = request_input.choice<Mode>(request_input.get(doc, "mode"), modes);
  policy.permissions = permissions;
  if (traffic && policy.mode != Mode::Pedestrian && policy.mode != Mode::Hiking &&
      policy.mode != Mode::Bicycle) {
    const auto departure = q.departure * 1000;
    if (departure < traffic->as_of || departure >= traffic->expires)
      throw Error("stale_traffic");
    policy.traffic = std::move(traffic);
  }
  request_input.require((policy.mode == Mode::Truck) == doc.HasMember("truck"));
  if (doc.HasMember("vehicle")) {
    request_input.require(policy.mode == Mode::Bus || policy.mode == Mode::Auto ||
                          policy.mode == Mode::Taxi || policy.mode == Mode::Moped ||
                          policy.mode == Mode::Motorcycle);
    policy.vehicle = request_input.vehicle(doc["vehicle"], true);
  } else if (policy.mode == Mode::Truck) {
    policy.vehicle = request_input.vehicle(doc["truck"], true);
  } else if (policy.mode == Mode::Auto || policy.mode == Mode::Taxi) {
    policy.vehicle = {210, 200, 500, 2500, 1500, false};
  } else if (policy.mode == Mode::Moped || policy.mode == Mode::Motorcycle) {
    policy.vehicle = {210, 110, 250, 500, 350, false};
  }
  request_input.require(policy.mode == Mode::Pedestrian || !doc.HasMember("step_free"));
  policy.step_free = request_input.boolean(doc, "step_free");
  request_input.require(policy.mode == Mode::Hiking ||
                        (!doc.HasMember("exposed") && !doc.HasMember("max_difficulty")));
  policy.difficulty = request_input.optional(doc, "max_difficulty", 1, 3, 1);
  policy.exposed = request_input.boolean(doc, "exposed");

  if (doc.HasMember("blocked")) {
    for (const auto& item : request_input.list(doc["blocked"], 0, 512))
      block(g, policy, item);
    for (auto v : {&policy.blocked_roads, &policy.blocked_lanes, &policy.blocked_moves}) {
      std::sort(v->begin(), v->end());
      request_input.require(std::adjacent_find(v->begin(), v->end()) == v->end());
    }
  }
  if (doc.HasMember("delays")) {
    for (const auto& item : request_input.list(doc["delays"], 0, 512)) {
      request_input.fields(item, {"road", "seconds"});
      policy.delays.emplace_back(g.find(request_input.id(request_input.get(item, "road"))),
                                 request_input.number(request_input.get(item, "seconds"), 1, 7200));
    }
    std::sort(policy.delays.begin(), policy.delays.end());
    for (size_t i = 1; i < policy.delays.size(); ++i)
      request_input.require(policy.delays[i - 1].first != policy.delays[i].first);
  }
  for (const auto& p : request_input.list(request_input.get(doc, "locations"), 2, 5))
    q.locations.push_back(locate(g, p, q, budget));
  const auto& origin = q.locations.front();
  if (q.reroute && origin.opposite != none && policy.mode != Mode::Pedestrian &&
      policy.mode != Mode::Hiking)
    throw Error("ambiguous_location");
  budget.check();
  return q;
}
} // namespace valhalla::georgia::detail
