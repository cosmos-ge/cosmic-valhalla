#include "baldr/rapidjson_utils.h"
#include "georgia/offline.h"
#include "gurka.h"
#include "tyr/actor.h"

#include <gtest/gtest.h>

#include <iomanip>
#include <sstream>

using namespace valhalla;

namespace {
const std::string modes = R"(["auto","taxi","bus"])";
const std::string terminal =
    R"([{"kind":"general","access":["auto","taxi","bus"],"arrows":[],"to":[]}])";
const std::string approach = R"([
  {"kind":"general","access":["auto","taxi","bus"],"arrows":["through"],
   "to":[{"road":"BC","lane":1,"turn":"through"}]},
  {"kind":"bus","access":["bus","taxi"],"arrows":["right"],
   "to":[{"road":"BD","lane":1,"turn":"right","sign":{"ka":"პარკი","en":"Park","bearing":180}}]}
])";

std::string lane(const std::string& target, const std::string& turn) {
  return R"([{"kind":"general","access":)" + modes + R"(,"arrows":[")" + turn +
         R"("],"to":[{"road":")" + target + R"(","lane":1,"turn":")" + turn + R"("}]}])";
}

std::string
survey(baldr::GraphReader& reader, const gurka::map& map, std::string_view single_mode = {}) {
  std::ostringstream json;
  json << std::fixed << std::setprecision(6)
       << R"({"version":1,"kind":"synthetic","country":"GE","generation":"vake-1",
             "coverage":[[[44.74,41.69],[44.78,41.69],[44.78,41.73],[44.74,41.73]]],
             "exclusions":[],"valid_from":1735689600,"valid_until":1893456000,"roads":[)";
  auto road = [&](const std::string& name, const std::string& lanes) {
    auto id = std::get<0>(gurka::findEdge(reader, map.nodes, name, name.substr(1)));
    auto tile = reader.GetGraphTile(id);
    auto* edge = tile->directededge(id);
    auto info = tile->edgeinfo(edge);
    auto shape = info.shape();
    if (!edge->forward())
      std::reverse(shape.begin(), shape.end());
    if (single_mode.empty() && name != "AB")
      json << ',';
    json << R"({"id":")" << name << R"(","name":{"ka":"ქუჩა","en":"Road"},"type":"street",)"
         << R"("speed_kph":40,"level":0,"surface":"paved","charge":"free","way_id":)" << info.wayid()
         << R"(,"edge_id":)" << id.value << R"(,"shape":[)";
    for (size_t i = 0; i < shape.size(); ++i)
      json << (i ? ",[" : "[") << shape[i].lng() << ',' << shape[i].lat() << ']';
    json << R"(],"lanes":)" << lanes << "}";
  };
  if (!single_mode.empty()) {
    road("BD", R"([{"kind":"general","access":[")" + std::string(single_mode) +
                   R"("],"arrows":[],"to":[]}])");
    return json.str() + "]}";
  }
  road("AB", approach);
  road("BD", lane("DE", "through"));
  road("BC", lane("CF", "right"));
  road("CF", lane("FD", "right"));
  road("FD", lane("DE", "left"));
  road("DE", terminal);
  json << "]}";
  return json.str();
}

const std::string query = R"({"version":1,"mode":"auto","generation":"vake-1","departure":1767585600,
  "locations":[{"road":"AB","along":0},{"road":"DE","along":1}]})";

gurka::map district(const std::string& directory, std::string_view restriction = {}) {
  const auto layout = gurka::detail::map_to_coordinates(R"(
    A----B----C
         |    |
         D----F
         |
         E)",
                                                        35, {44.758, 41.711});
  gurka::ways ways = {
      {"AB",
       {{"highway", "primary"},
        {"oneway", "yes"},
        {"lanes", "2"},
        {"bus:lanes", "yes|designated"},
        {"motorcar:lanes", "yes|no"},
        {"turn:lanes", "through|right"}}},
      {"BC", {{"highway", "primary"}}},
      {"CF", {{"highway", "primary"}}},
      {"FD", {{"highway", "primary"}}},
      {"BD", {{"highway", "primary"}}},
      {"DE", {{"highway", "primary"}}},
  };
  gurka::nodes nodes;
  gurka::relations relations;
  if (restriction == "ferry")
    ways["BD"] = {{"route", "ferry"}, {"motor_vehicle", "yes"}, {"duration", "00:03"}};
  else if (restriction == "booth")
    nodes["D"] = {{"barrier", "toll_booth"}};
  else if (restriction == "private")
    nodes["D"] = {{"barrier", "gate"}, {"access", "private"}};
  else if (restriction == "trail")
    ways["BD"] = {{"highway", "path"}, {"surface", "paved"}, {"sac_scale", "mountain_hiking"}};
  else if (restriction == "via_ferrata" || restriction == "ladder" || restriction == "steps")
    ways["BD"] = {{"highway", std::string(restriction)}, {"surface", "paved"}};
  else if (restriction == "gravel")
    ways["BD"]["surface"] = "gravel";
  else if (restriction == "dismount")
    ways["BD"]["bicycle"] = "dismount";
  else if (restriction == "turn")
    relations.push_back({{{gurka::way_member, "AB", "from"},
                          {gurka::way_member, "BD", "to"},
                          {gurka::node_member, "B", "via"}},
                         {{"type", "restriction"}, {"restriction", "no_right_turn"}}});
  else if (restriction == "low")
    ways["BD"]["maxheight"] = "3.5";
  else if (restriction == "access")
    ways["BD"]["bus"] = "no";
  else if (restriction == "toll")
    ways["BD"]["toll"] = "yes";
  return gurka::buildtiles(layout, ways, nodes, relations, directory);
}
} // namespace

TEST(Georgia, SignedRightOnlyFromBusLane) {
  auto map = district("test/data/gurka_georgia_lanes");
  auto direct = gurka::do_action(Options::route, map, {"A", "E"}, "auto");
  gurka::assert::raw::expect_path(direct, {"AB", "BD", "DE"});

  baldr::GraphReader reader(map.config.get_child("mjolnir"));
  tyr::actor_t actor(map.config, reader);
  auto data = survey(reader, map);
  georgia::Settings settings{"vake-1", true};
  auto router = actor.georgia_router(data, settings);
  auto offline = georgia::Router(data, settings);
  for (const auto& mode : {"auto", "taxi", "bus"}) {
    auto q = query;
    q.replace(q.find("auto"), 4, mode);
    for (bool licensed : {false, true}) {
      auto response = router.route(q, {licensed, false});
      rapidjson::Document unbound;
      unbound.Parse(offline.route(q, {licensed, false}).c_str());
      ASSERT_FALSE(unbound.HasParseError());
      EXPECT_STREQ(unbound["tile_binding"].GetString(), "unbound");
      rapidjson::Document doc;
      doc.Parse(response.c_str());
      ASSERT_FALSE(doc.HasParseError());
      EXPECT_STREQ(doc["tile_binding"].GetString(), "native");
      doc.RemoveMember("tile_binding");
      unbound.RemoveMember("tile_binding");
      EXPECT_EQ(doc, unbound);
      std::vector<std::string> names;
      for (const auto& step : doc["steps"].GetArray()) {
        auto id = baldr::GraphId(step["edge_id"].GetUint64());
        auto tile = reader.GetGraphTile(id);
        EXPECT_EQ(tile->edgeinfo(tile->directededge(id)).wayid(), step["way_id"].GetUint64());
        names.emplace_back(step["road"].GetString());
      }
      if (std::string(mode) == "bus" || (std::string(mode) == "taxi" && licensed))
        EXPECT_EQ(names, (std::vector<std::string>{"AB", "BD", "DE"}));
      else
        EXPECT_EQ(names, (std::vector<std::string>{"AB", "BC", "CF", "FD", "DE"}));
    }
  }
  auto changed = data;
  changed.insert(changed.find("\"way_id\":") + 9, "99");
  EXPECT_THROW(actor.georgia_router(changed, settings), georgia::Error);
  EXPECT_THROW(actor.georgia_router(data, {"vake-2", true}), georgia::Error);
  EXPECT_THROW(actor.georgia_router(data, {"vake-1", false}), georgia::Error);
}

TEST(Georgia, NativeRestrictionsVetoSurvey) {
  for (const auto& rule : {"toll", "booth", "turn", "access", "ferry", "low", "private"}) {
    SCOPED_TRACE(rule);
    auto map = district(std::string("test/data/gurka_georgia_") + rule, rule);
    baldr::GraphReader reader(map.config.get_child("mjolnir"));
    tyr::actor_t actor(map.config, reader);
    auto data = survey(reader, map);
    try {
      actor.georgia_router(data, {"vake-1", true});
      FAIL() << "Native restriction was not enforced";
    } catch (const georgia::Error& e) { EXPECT_STREQ(e.what(), "tile_mismatch"); }
    if (std::string_view(rule) == "low") {
      data.insert(data.find(R"("id":"BD")"), R"("limits":{"height_cm":350},)");
      auto router = actor.georgia_router(data, {"vake-1", true});
      auto bus = query;
      bus.replace(bus.find("auto"), 4, "bus");
      EXPECT_EQ(router.route(bus).find(R"("road":"BD")"), std::string::npos);
      bus.insert(
          1,
          R"("vehicle":{"height_cm":350,"width_cm":230,"length_cm":900,"mass_kg":7000,"axle_kg":4000,"hazmat":false},)");
      EXPECT_NE(router.route(bus).find(R"("road":"BD")"), std::string::npos);
    }
  }
}

TEST(Georgia, NativeSpecialtyRestrictions) {
  for (const auto& [rule, mode] :
       std::vector<std::pair<std::string, std::string>>{{"trail", "hiking"},
                                                        {"via_ferrata", "pedestrian"},
                                                        {"ladder", "pedestrian"},
                                                        {"steps", "pedestrian"},
                                                        {"dismount", "bicycle"},
                                                        {"gravel", "pedestrian"},
                                                        {"gravel", "moped"}}) {
    SCOPED_TRACE(::testing::Message() << rule << " " << mode);
    std::string folder = "test/data/gurka_georgia_";
    auto map = district(folder.append(rule).append(mode), rule);
    baldr::GraphReader reader(map.config.get_child("mjolnir"));
    tyr::actor_t actor(map.config, reader);
    auto data = survey(reader, map, mode);
    EXPECT_THROW(actor.georgia_router(data, {"vake-1", true}), georgia::Error);
    auto type = data.find(R"("type":"street")");
    if (rule == "trail") {
      data.replace(type, 15, R"("type":"trail","difficulty":2,"flags":["wheelchair_blocked"])");
      auto router = actor.georgia_router(data, {"vake-1", true});
      std::string q =
          R"({"version":1,"mode":"hiking","generation":"vake-1","departure":1767585600,"locations":[{"road":"BD","along":0},{"road":"BD","along":1}]})";
      EXPECT_THROW(router.route(q), georgia::Error);
      q.insert(1, R"("max_difficulty":2,)");
      EXPECT_NE(router.route(q).find(R"("road":"BD")"), std::string::npos);
    } else if (rule == "dismount") {
      data.insert(type, R"("flags":["dismount"],)");
      EXPECT_NO_THROW(actor.georgia_router(data, {"vake-1", true}));
    }
  }
}

TEST(Georgia, TileBoundPackage) {
  auto map = district("test/data/gurka_georgia_package");
  baldr::GraphReader reader(map.config.get_child("mjolnir"));
  tyr::actor_t actor(map.config, reader);
  auto data = survey(reader, map);
  auto router = actor.georgia_router(data, {"vake-1", true});
  auto tiles = router.tile_manifest();
  ASSERT_NE(tiles, "[]");
  data.replace(data.find("synthetic"), 9, "survey");
  EXPECT_THROW(actor.georgia_router(data, {"vake-1"}), georgia::Error);
  data.insert(1, R"("tiles":)" + tiles + ",");
  auto native = actor.georgia_router(data, {"vake-1"});
  EXPECT_THROW(georgia::Router(data, {"vake-1"}), georgia::Error);
  georgia::Settings pinned{"vake-1", false,
                           [&data](std::string_view bytes) { return bytes == data; }};
  auto offline = georgia::Router(data, pinned);
  auto expected = native.route(query);
  expected.replace(expected.find("native"), 6, "package");
  EXPECT_EQ(offline.route(query), expected);
  EXPECT_EQ(offline.tile_manifest(), tiles);
  valhalla_georgia_error error{};
  EXPECT_FALSE(
      valhalla_georgia_open(data.data(), data.size(), "vake-1", 0, nullptr, nullptr, &error));
  EXPECT_STREQ(error.code, "package_unverified");
  auto verifier = [](const char* bytes, size_t n, void* ctx) {
    return std::string_view(bytes, n) == *static_cast<std::string*>(ctx) ? 1 : 0;
  };
  std::unique_ptr<valhalla_georgia_worker, decltype(&valhalla_georgia_close)>
      worker(valhalla_georgia_open(data.data(), data.size(), "vake-1", 0, verifier, &data, &error),
             valhalla_georgia_close);
  ASSERT_TRUE(worker);
  size_t size = 0;
  const auto* output = valhalla_georgia_route(worker.get(), query.data(), query.size(), 0, nullptr,
                                              nullptr, &size, &error);
  ASSERT_NE(output, nullptr);
  EXPECT_EQ(std::string_view(output, size), expected);
  auto changed = data;
  auto checksum = changed.find("]]") - 1;
  changed[checksum] = changed[checksum] == '9' ? '8' : '9';
  EXPECT_THROW(actor.georgia_router(changed, {"vake-1"}), georgia::Error);
  EXPECT_THROW(georgia::Router(changed, pinned), georgia::Error);
  auto reverse = std::get<0>(gurka::findEdge(reader, map.nodes, "BD", "B"));
  auto position = data.find(R"("edge_id":)", data.find(R"("id":"BD")")) + 10;
  changed = data;
  changed.replace(position, changed.find(',', position) - position, std::to_string(reverse.value));
  EXPECT_THROW(actor.georgia_router(changed, {"vake-1"}), georgia::Error);
}
