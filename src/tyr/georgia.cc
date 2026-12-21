#include "georgia.h"

#include <cmath>

namespace valhalla::tyr {
namespace georgia_validation {
namespace {
using namespace georgia::detail;
using namespace baldr;

void require(bool matches) {
  if (!matches)
    throw georgia::Error("tile_mismatch");
}

bool within_limits(const Vehicle& truck, const AccessRestriction& restriction) {
  const auto limit = restriction.value();
  switch (restriction.type()) {
    case AccessType::kHazmat:
      return limit || !truck.hazmat;
    case AccessType::kMaxHeight:
      return truck.height && truck.height <= limit;
    case AccessType::kMaxWidth:
      return truck.width && truck.width <= limit;
    case AccessType::kMaxLength:
      return truck.length && truck.length <= limit;
    case AccessType::kMaxWeight:
      return truck.mass && truck.mass <= limit * 10;
    case AccessType::kMaxAxleLoad:
      return truck.axle && truck.axle <= limit * 10;
    default:
      return false;
  }
}

uint32_t native_access(uint16_t modes) {
  static constexpr std::array access = {kAutoAccess,    kBusAccess,        kTaxiAccess,
                                        kTruckAccess,   kMotorcycleAccess, kMopedAccess,
                                        kBicycleAccess, kPedestrianAccess, kPedestrianAccess};
  static_assert(access.size() == georgia::detail::modes.size());
  uint32_t result = 0;
  for (size_t i = 0; i < access.size(); ++i)
    if (modes & bit(i))
      result |= access[i];
  return result;
}

struct Edge {
  GraphId start, end;
  uint32_t restrictions, local;
};

void record_tile(const GraphTileHeader& header, GraphId expected, Tiles& tiles) {
  const auto base = expected.tile_base();
  require(header.graphid() == base);
  Tiles::mapped_type stamp{header.dataset_id(), header.build_id(), header.tile_checksum()};
  const auto [it, fresh] = tiles.emplace(base.value, stamp);
  require(fresh || stamp == it->second);
}

Edge check_edge(GraphReader& reader, const Graph& graph, const Road& road, Tiles& tiles) {
  if (!road.edge_id)
    throw georgia::Error("unbound_road");
  GraphId id(*road.edge_id);
  require(id.is_valid() && id.level() <= 2);
  auto tile = reader.GetGraphTile(id);
  require(tile && id.id() < tile->header()->directededgecount());
  record_tile(*tile->header(), id, tiles);
  const auto* edge = tile->directededge(id);
  require(!edge->is_shortcut());
  const auto info = tile->edgeinfo(edge);
  require(info.wayid() == *road.way_id);
  auto shape = info.shape();
  require(shape.size() == road.shape.size());
  if (!edge->forward())
    std::reverse(shape.begin(), shape.end());
  for (size_t i = 0; i < shape.size(); ++i)
    require(std::lround(shape[i].lng() * 1e6) == road.shape[i].lon_e6 &&
            std::lround(shape[i].lat() * 1e6) == road.shape[i].lat_e6);
  auto [start, end] = reader.GetDirectedEdgeNodes(tile, edge);
  require(start.is_valid() && end.is_valid());

  const bool traversable = road.free && road.type != Type::Ferry && road.type != Type::RailFerry &&
                           !road.has(Flag::Closed) && !road.has(Flag::TollBooth) &&
                           !road.has(Flag::Ford) && !road.has(Flag::ViaFerrata);
  uint32_t access = 0;
  if (traversable) {
    require(!edge->toll() && edge->use() != Use::kFerry && edge->use() != Use::kRailFerry &&
            edge->use() != Use::kConstruction && edge->surface() != baldr::Surface::kImpassable);
    require(edge->use() != Use::kLadder && edge->use() != Use::kTransitConnection &&
            edge->use() != Use::kEgressConnection && edge->use() != Use::kPlatformConnection);
    require(static_cast<uint16_t>(edge->sac_scale()) <= road.difficulty);
    if (edge->surface() > baldr::Surface::kCompacted)
      require(road.surface != georgia::detail::Surface::Paved);
    for (Id i = road.first; i < road.limit; ++i)
      access |= native_access(graph.lanes[i].access);
    require(!(edge->is_hov_only() && (access & kVehicularAccess)));
    if (edge->use() == Use::kSteps)
      require(road.type == Type::Steps);
    if ((access & kPedestrianAccess) && road.type != Type::Steps &&
        !road.has(Flag::WheelchairBlocked))
      access |= kWheelchairAccess;
    require(!(access & ~edge->forwardaccess()));
    require(!(access & kBicycleAccess) || !edge->dismount() || road.has(Flag::Dismount));
    require(!(access & kWheelchairAccess) || edge->surface() <= baldr::Surface::kCompacted);
    require(!(access & kMopedAccess) || edge->surface() <= baldr::Surface::kDirt);
    // Unrepresented native restrictions must never disappear in the portable graph.
    require(!(edge->start_restriction() & access) && !(edge->end_restriction() & access));
    require(!(edge->destonly() && (access & kVehicularAccess)) &&
            !(edge->destonly_hgv() && (access & kTruckAccess)));
    for (auto& r : tile->GetAccessRestrictions(id.id(), access))
      require(!((r.modes() & access) & ~(kTruckAccess | kAutoAccess | kTaxiAccess | kBusAccess |
                                         kMopedAccess | kMotorcycleAccess)) &&
              within_limits(road.limits, r));
  }
  for (auto node_id : {start, end}) {
    auto node_tile = reader.GetGraphTile(node_id);
    require(node_tile && node_id.id() < node_tile->header()->nodecount());
    record_tile(*node_tile->header(), node_id, tiles);
    if (traversable) {
      auto node = node_tile->node(node_id);
      require(!node->private_access() && node->type() != NodeType::kBorderControl &&
              node->type() != NodeType::kTollBooth && node->type() != NodeType::kTollGantry &&
              !(access & ~node->access()));
    }
  }
  return {start, end, edge->restrictions(), edge->localedgeidx()};
}

bool connected(GraphReader& reader, GraphId end, GraphId start) {
  if (end == start)
    return true;
  if (end.level() == start.level())
    return false;
  auto tile = reader.GetGraphTile(end);
  if (!tile)
    return false;
  for (auto& t : tile->GetNodeTransitions(end))
    if (t.endnode() == start)
      return true;
  return false;
}
} // namespace

void validate(baldr::GraphReader& reader, georgia::detail::Graph& graph) {
  try {
    Tiles tiles;
    std::vector<Edge> edges;
    edges.reserve(graph.roads.size());
    for (const auto& road : graph.roads)
      edges.push_back(check_edge(reader, graph, road, tiles));
    if (!graph.tiles.empty())
      require(graph.tiles == tiles);
    graph.tiles = std::move(tiles);
    for (const auto& move : graph.moves) {
      const auto& from = edges[graph.lanes[move.from].road];
      const auto& to = edges[graph.lanes[move.to].road];
      require(connected(reader, from.end, to.start));
      if (native_access(move.access) & kSimpleTurnRestrictionAccess)
        require(to.local < 32 && !(from.restrictions & (1u << to.local)));
    }
  } catch (const georgia::Error&) { throw; } catch (const std::exception&) {
    throw georgia::Error("tile_mismatch");
  }
}
} // namespace georgia_validation

void validate_georgia_tiles(baldr::GraphReader& reader, georgia::detail::Graph& graph) {
  georgia_validation::validate(reader, graph);
}
} // namespace valhalla::tyr
