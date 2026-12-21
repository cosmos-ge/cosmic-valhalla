#include "input.h"

#include <unordered_set>

namespace valhalla::georgia::detail {
namespace {
constexpr Input in{"invalid_survey"};

void append_points(const Json& j, Ring& out) {
  for (const auto& p : j.GetArray()) {
    in.list(p, 2, 2);
    out.push_back(in.point(p[0], p[1]));
  }
}

Ring polygon(const Json& j) {
  Ring ring;
  ring.reserve(in.list(j, 3, 4096).Size());
  append_points(j, ring);
  validate_ring(ring);
  return ring;
}

Text label(const Json& j) {
  return {in.text(in.get(j, "ka")), in.text(in.get(j, "en"))};
}

uint16_t calendar_mask(const Json& j, uint16_t max) {
  uint16_t mask = 0;
  for (const auto& v : in.list(j, 1, max)) {
    auto b = bit(in.number(v, 1, max) - 1);
    in.require(!(b & mask));
    mask |= b;
  }
  return mask;
}

Calendar calendar(const Json& parent, Graph& g) {
  Calendar calendar;
  if (!parent.HasMember("closed"))
    return calendar;
  for (const auto& c : in.list(parent["closed"], 1, 32)) {
    Window w{};
    in.require(c.IsObject());
    if (c.HasMember("months")) {
      in.fields(c, {"modes", "months"});
      w.months = calendar_mask(c["months"], 12);
    } else {
      in.fields(c, {"modes", "days", "from_minute", "to_minute"});
      w.days = calendar_mask(in.get(c, "days"), 7);
      w.start = in.number(in.get(c, "from_minute"), 0, 1439);
      w.end = in.number(in.get(c, "to_minute"), 0, 1440);
      in.require(w.start != w.end);
    }
    w.modes = in.mask<Mode>(in.get(c, "modes"), modes);
    calendar.push_back(w);
    g.timed_modes |= w.modes;
  }
  // Within each local day, overlapping prohibitions can be merged in one pass.
  std::sort(calendar.begin(), calendar.end(),
            [](const Window& a, const Window& b) { return a.start < b.start; });
  return calendar;
}

Road read_road(const Json& j, Graph& g) {
  in.fields(j, {"id", "name", "shape", "type", "surface", "charge", "level", "end_level", "speed_kph",
                "flags", "limits", "lanes", "difficulty", "ascent_m", "descent_m", "closed",
                "edge_id", "way_id", "lane_edges_cm"});
  Road r{};
  r.id = in.id(in.get(j, "id"));
  const auto& name = in.get(j, "name");
  in.fields(name, {"ka", "en"});
  r.name = label(name);
  auto begin = g.points.size();
  append_points(in.get(j, "shape"), g.points);
  r.shape = std::span(g.points).subspan(begin);
  r.type = in.choice<Type>(in.get(j, "type"), types);
  r.surface = in.choice<Surface>(in.get(j, "surface"), surfaces);
  r.free = in.choice<int>(in.get(j, "charge"), std::array{"free", "paid", "unknown"}) == 0;
  r.level = in.level(in.get(j, "level"));
  r.end_level = j.HasMember("end_level") ? in.level(j["end_level"]) : r.level;
  r.speed = in.number(in.get(j, "speed_kph"), 1, 130);
  if (j.HasMember("flags"))
    r.flags = in.mask<Flag>(j["flags"], flags, 0);
  in.require(!r.has(Flag::Signal) || !r.has(Flag::Uncontrolled));
  if (j.HasMember("limits"))
    r.limits = in.vehicle(j["limits"], false);
  else
    r.limits.hazmat = true;
  r.up = in.optional(j, "ascent_m", 0, 10000);
  r.down = in.optional(j, "descent_m", 0, 10000);
  r.difficulty = in.optional(j, "difficulty", 1, 6);
  in.require((r.type == Type::Trail) == (r.difficulty != 0));
  r.closed = calendar(j, g);
  r.first = g.lanes.size();
  r.limit = r.first + in.list(in.get(j, "lanes"), 1, max_lanes).Size();
  if (j.HasMember("edge_id") || j.HasMember("way_id")) {
    r.edge_id = in.number(in.get(j, "edge_id"), 0, (uint64_t{1} << 46) - 2);
    r.way_id = in.number(in.get(j, "way_id"), 1, (uint64_t{1} << 63) - 1);
  }
  return r;
}

std::vector<Span> spans(const Json& j, const char* key, uint32_t length, bool adjacent) {
  std::vector<Span> result;
  if (j.HasMember(key)) {
    in.require(adjacent);
    for (const auto& pair : in.list(j[key], 1, 12)) {
      in.list(pair, 2, 2);
      uint32_t start = uint32_t(std::ceil(in.real(pair[0], 0, 1) * length));
      uint32_t end = uint32_t(std::floor(in.real(pair[1], 0, 1) * length));
      in.require(start < end && (result.empty() || start > result.back().end));
      result.push_back({start, end});
    }
  }
  return result;
}

void read_lane(const Json& j, Graph& g, Id id) {
  in.fields(j,
            {"kind", "access", "arrows", "change_left", "change_right", "speed_kph", "closed", "to"});
  auto& lane = g.lanes[id];
  const auto& road = g.roads[lane.road];
  lane.kind = in.choice<Kind>(in.get(j, "kind"), kinds);
  lane.access = in.mask<Mode>(in.get(j, "access"), modes);
  g.roads[lane.road].access |= lane.access;
  lane.arrows = in.mask<Turn>(in.get(j, "arrows"), turns, 0);
  lane.left = spans(j, "change_left", road.length(), id > road.first);
  lane.right = spans(j, "change_right", road.length(), id + 1 < road.limit);
  lane.closed = calendar(j, g);
  lane.speed = in.optional(j, "speed_kph", 1, road.speed, road.speed);
  switch (lane.kind) {
    case Kind::Bus:
      in.require((lane.access & bit(Mode::Bus)) &&
                 !(lane.access &
                   ~(bit(Mode::Bus) | bit(Mode::Taxi) | bit(Mode::Moped) | bit(Mode::Motorcycle))));
      break;
    case Kind::Contraflow:
      in.require(lane.access == bit(Mode::Bus));
      break;
    case Kind::Cycle:
      in.require(lane.access == bit(Mode::Bicycle));
      break;
    case Kind::Foot:
      in.require(!(lane.access & ~(bit(Mode::Pedestrian) | bit(Mode::Hiking))));
      break;
    default:
      break;
  }
  if (lane.kind == Kind::Contraflow)
    in.require(road.limit == road.first + 1);
}

bool consistent_turn(Type from, Type to, Turn turn, int rotation) {
  if (from == Type::Roundabout)
    return turn == (to == Type::Roundabout ? Turn::StayRoundabout : Turn::ExitRoundabout);
  if (to == Type::Roundabout)
    return turn == Turn::EnterRoundabout;
  switch (turn) {
    case Turn::Through:
      return rotation <= 55 || rotation >= 305;
    case Turn::Left:
      return rotation >= 195 && rotation <= 340;
    case Turn::Right:
      return rotation >= 20 && rotation <= 165;
    case Turn::SlightLeft:
      return rotation >= 285 && rotation <= 355;
    case Turn::SlightRight:
      return rotation >= 5 && rotation <= 75;
    case Turn::SharpLeft:
      return rotation >= 190 && rotation <= 250;
    case Turn::SharpRight:
      return rotation >= 110 && rotation <= 170;
    case Turn::Uturn:
      return rotation >= 145 && rotation <= 215;
    case Turn::MergeLeft:
      return rotation >= 285 || rotation <= 10;
    case Turn::MergeRight:
      return rotation >= 350 || rotation <= 75;
    default:
      return false;
  }
}

void connect(const Json& j, Graph& g, Id from) {
  auto& lane = g.lanes[from];
  const auto& road = g.roads[lane.road];
  uint16_t connected = 0;
  for (const auto& item : in.list(in.get(j, "to"), 0, 32)) {
    in.fields(item, {"road", "lane", "turn", "rotation", "delay_s", "access", "closed", "sign"});
    auto dest = g.ids.find(in.id(in.get(item, "road")));
    in.require(dest != g.ids.end());
    const auto& next = g.roads[dest->second];
    in.require(road.shape.back() == next.shape.front() && road.end_level == next.level);
    auto number = in.number(in.get(item, "lane"), 1, next.limit - next.first);
    Movement m{};
    m.from = from;
    m.to = next.first + number - 1;
    m.turn = in.choice<Turn>(in.get(item, "turn"), turns);
    in.require(m.turn < Turn::Arrive);
    auto before = bearing(road.shape[road.shape.size() - 2], road.shape.back());
    auto after = bearing(next.shape[0], next.shape[1]);
    auto rotation = (std::lround(after - before) + 360) % 360;
    m.rotation = in.optional(item, "rotation", 0, 359, rotation);
    in.require(std::abs(std::remainder(m.rotation - rotation, 360.)) <= 45);
    in.require(consistent_turn(road.type, next.type, m.turn, rotation) &&
               consistent_turn(road.type, next.type, m.turn, m.rotation));
    connected |= bit(m.turn);
    m.delay_s = in.optional(item, "delay_s", 0, 1800);
    m.closed = calendar(item, g);
    m.access = lane.access & g.lanes[m.to].access;
    if (item.HasMember("access")) {
      auto access = in.mask<Mode>(item["access"], modes);
      in.require((access & m.access) == access);
      m.access = access;
    }
    in.require(m.access);
    for (Id other : lane.outgoing)
      in.require(g.moves[other].to != m.to);
    if (item.HasMember("sign")) {
      const auto& s = item["sign"];
      in.fields(s, {"ka", "en", "bearing"});
      m.sign = Sign{label(s), static_cast<uint16_t>(in.number(in.get(s, "bearing"), 0, 359))};
      in.require(std::abs(std::remainder(m.sign->bearing - after, 360.)) <= 45);
    }
    lane.outgoing.push_back(g.moves.size());
    g.lanes[m.to].incoming.push_back(g.moves.size());
    if (g.lanes[m.to].incoming.size() > 128 || g.moves.size() >= 3000000)
      throw Error("survey_limit");
    g.moves.push_back(std::move(m));
  }
  in.require(connected == lane.arrows);
}
} // namespace

Id Graph::find(const std::string& id) const {
  auto it = ids.find(id);
  if (it == ids.end())
    throw Error("generation_mismatch");
  return it->second;
}

Id Graph::lane(Id road, uint32_t number) const {
  const auto& r = roads[road];
  if (!number || number > r.limit - r.first)
    throw Error("invalid_request");
  return r.first + number - 1;
}

std::shared_ptr<Graph> load(std::string_view json, const Settings& settings, bool native) {
  if (json.empty() || json.size() > (256u << 20))
    throw Error("invalid_survey");
  if (settings.verify_package && !settings.verify_package(json))
    throw Error("package_mismatch");
  auto doc = in.read(json, 256u << 20);
  in.fields(doc, {"version", "generation", "kind", "country", "valid_from", "valid_until", "coverage",
                  "exclusions", "roads", "tiles"});
  in.number(in.get(doc, "version"), 1, 1);
  in.require(in.text(in.get(doc, "country")) == "GE");
  auto g = std::make_shared<Graph>();
  g->generation = in.id(in.get(doc, "generation"));
  if (settings.verify_package)
    g->traffic_release = settings.traffic_release;
  g->synthetic = in.choice<int>(in.get(doc, "kind"), std::array{"synthetic", "survey"}) == 0;
  if (g->synthetic && !settings.allow_synthetic)
    throw Error("synthetic_disabled");
  if ((!g->synthetic || !settings.generation.empty()) && g->generation != settings.generation)
    throw Error("generation_mismatch");
  if (native)
    g->binding = Binding::Native;
  else if (!g->synthetic && !settings.verify_package)
    throw Error("package_unverified");
  if (doc.HasMember("tiles")) {
    for (const auto& t : in.list(doc["tiles"], 1, 65536)) {
      auto row = in.list(t, 4, 4);
      uint32_t base = in.number(row[0], 0, (1u << 25) - 1);
      in.require((base & 7) <= 2);
      in.require(g->tiles
                     .emplace(base, Tiles::mapped_type{in.number(row[1], 0, UINT64_MAX),
                                                       in.number(row[2], 0, UINT16_MAX),
                                                       in.number(row[3], 0, (uint64_t{1} << 48) - 1)})
                     .second);
    }
  } else if (!g->synthetic) {
    throw Error("missing_tiles");
  }
  g->valid_from = in.number(in.get(doc, "valid_from"), min_time, max_time);
  g->valid_until = in.number(in.get(doc, "valid_until"), min_time, max_time);
  in.require(g->valid_from < g->valid_until);
  size_t vertices = 0;
  for (const auto& ring : in.list(in.get(doc, "coverage"), 1, 64)) {
    g->coverage.emplace_back(polygon(ring));
    vertices += g->coverage.back().points.size();
  }
  for (const auto& ring : in.list(in.get(doc, "exclusions"), 0, 64)) {
    g->exclusions.emplace_back(polygon(ring));
    vertices += g->exclusions.back().points.size();
  }
  if (vertices > 16384)
    throw Error("survey_limit");
  auto roads = in.list(in.get(doc, "roads"), 1, 250000);
  g->roads.reserve(roads.Size());
  g->ids.reserve(roads.Size());
  std::unordered_set<uint64_t> edges;
  size_t points = 0, lanes = 0;
  for (const auto& j : roads) {
    points += in.list(in.get(j, "shape"), 2, 20000).Size();
    lanes += in.list(in.get(j, "lanes"), 1, max_lanes).Size();
    if (points > 2000000 || lanes > max_graph_lanes)
      throw Error("survey_limit");
  }
  g->points.reserve(points);
  g->lanes.reserve(lanes);
  for (const auto& j : roads) {
    auto road = read_road(j, *g);
    Id id = g->roads.size();
    in.require(g->ids.emplace(road.id, id).second);
    if (road.edge_id) {
      in.require(edges.insert(*road.edge_id).second);
      if (!g->tiles.empty() && !g->tiles.contains(*road.edge_id & ((1u << 25) - 1)))
        throw Error("tile_mismatch");
    } else if (!g->synthetic) {
      throw Error("unbound_road");
    }
    g->lanes.resize(road.limit);
    for (Id lane = road.first; lane < road.limit; ++lane)
      g->lanes[lane].road = id;
    if (j.HasMember("lane_edges_cm")) {
      auto n = road.limit - road.first + 1;
      const auto& edges = in.list(j["lane_edges_cm"], n, n);
      for (Id i = 0; i < n; ++i) {
        const auto& edge = edges[i];
        in.require(edge.IsInt() && edge.GetInt() >= -4000 && edge.GetInt() <= 4000);
        const auto cm = static_cast<int16_t>(edge.GetInt());
        if (i > 0) {
          auto& lane = g->lanes[road.first + i - 1];
          in.require(lane.left_cm < cm);
          lane.right_cm = cm;
        }
        if (i + 1 < n)
          g->lanes[road.first + i].left_cm = cm;
      }
    }
    g->roads.push_back(std::move(road));
  }
  if (!native && settings.verify_package && !g->tiles.empty() && edges.size() == g->roads.size())
    g->binding = Binding::Package;
  g->build_index();
  for (Id i = 0; i < g->lanes.size(); ++i) {
    Id r = g->lanes[i].road;
    read_lane(roads[r]["lanes"][i - g->roads[r].first], *g, i);
  }
  for (Id i = 0; i < g->lanes.size(); ++i) {
    Id r = g->lanes[i].road;
    connect(roads[r]["lanes"][i - g->roads[r].first], *g, i);
  }
  g->prepare_corridors();
  g->prepare_bounds();
  return g;
}
} // namespace valhalla::georgia::detail
