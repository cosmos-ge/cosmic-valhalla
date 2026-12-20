#include "baldr/graphreader.h"
#include "midgard/logging.h"

#include <boost/property_tree/json_parser.hpp>

#include <algorithm>
#include <cmath>
#include <iostream>
#include <vector>

namespace {
using namespace valhalla::baldr;

// The ordinary way index omits base edges without car access.
void export_edges(GraphReader& reader) {
  const auto tiles = reader.GetTileSet();
  std::vector<GraphId> order(tiles.begin(), tiles.end());
  std::sort(order.begin(), order.end());
  uint64_t scanned = 0, total = 0, shortcuts = 0, transit = 0, anonymous = 0, written = 0;
  for (auto id : order) {
    if (id.level() > 2)
      continue;
    if (reader.OverCommitted())
      reader.Trim();
    const auto tile = reader.GetGraphTile(id);
    if (!tile || tile->header()->graphid() != id)
      throw std::runtime_error("missing tile");
    ++scanned;
    total += tile->header()->directededgecount();
    for (uint32_t n = 0; n < tile->header()->directededgecount(); ++n, ++id) {
      const auto* edge = tile->directededge(n);
      if (edge->is_shortcut()) {
        ++shortcuts;
        continue;
      }
      if (edge->IsTransitLine() || edge->use() == Use::kTransitConnection ||
          edge->use() == Use::kEgressConnection || edge->use() == Use::kPlatformConnection) {
        ++transit;
        continue;
      }
      const auto info = tile->edgeinfo(edge);
      if (!info.wayid()) {
        ++anonymous;
        continue;
      }
      auto shape = info.shape();
      if (!edge->forward())
        std::reverse(shape.begin(), shape.end());
      std::cout << info.wayid() << ',' << id.value;
      for (const auto& point : shape)
        std::cout << ',' << std::lround(point.lng() * 1e6) << ',' << std::lround(point.lat() * 1e6);
      std::cout << '\n';
      ++written;
    }
  }
  // Count exclusions too, so a truncated stream cannot be mistaken for missing survey roads.
  std::cout << "#v1," << scanned << ',' << total << ',' << shortcuts << ',' << transit << ','
            << anonymous << ',' << written << '\n';
  if (!written || !std::cout.flush())
    throw std::runtime_error("incomplete edge export");
}
} // namespace

int main(int argc, char** argv) {
  if (argc != 2) {
    std::cerr << "Usage: valhalla_georgia_edges valhalla.json\n";
    return 2;
  }
  std::ios::sync_with_stdio(false);
  try {
    boost::property_tree::ptree config;
    boost::property_tree::read_json(argv[1], config);
    config.put("logging.type", "");
    valhalla::midgard::logging::ConfigureFromPtree(config);
    auto& tiles = config.get_child("mjolnir");
    if (!tiles.get<std::string>("tile_url", "").empty()) {
      std::cerr << "remote_tiles_disabled\n";
      return 1;
    }
    // A broken archive must not silently select an adjacent directory of loose tiles.
    if (!tiles.get<std::string>("tile_extract", "").empty())
      tiles.put("tile_dir", "");
    GraphReader reader(tiles);
    export_edges(reader);
    return 0;
  } catch (const std::exception&) {
    std::cerr << "edge_export_failed\n";
    return 1;
  }
}
