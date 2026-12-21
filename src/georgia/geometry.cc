#include "policy.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <numbers>
#include <set>

namespace valhalla::georgia::detail {
namespace {
constexpr double rad = std::numbers::pi / 180.;
constexpr double mm_per_e6 = 6371008.8 * rad / 1000.;
constexpr int32_t cell_width = 2000;
constexpr double max_snap = 45000.;
const Polygon country({
#include "georgia.inc"
});

int64_t orient(Point a, Point b, Point c) {
  return int64_t(b.lon_e6 - a.lon_e6) * (c.lat_e6 - a.lat_e6) -
         int64_t(b.lat_e6 - a.lat_e6) * (c.lon_e6 - a.lon_e6);
}

bool intersects(Point a, Point b, Point c, Point d) {
  if (std::max(a.lat_e6, b.lat_e6) < std::min(c.lat_e6, d.lat_e6) ||
      std::min(a.lat_e6, b.lat_e6) > std::max(c.lat_e6, d.lat_e6) ||
      std::max(a.lon_e6, b.lon_e6) < std::min(c.lon_e6, d.lon_e6) ||
      std::min(a.lon_e6, b.lon_e6) > std::max(c.lon_e6, d.lon_e6))
    return false;
  auto opposite = [](int64_t x, int64_t y) { return x == 0 || y == 0 || (x < 0) != (y < 0); };
  return opposite(orient(a, b, c), orient(a, b, d)) && opposite(orient(c, d, a), orient(c, d, b));
}

} // namespace

Polygon::Polygon(Ring ring) : points(std::move(ring)) {
  south = north = points.front().lat_e6;
  west = east = points.front().lon_e6;
  for (const auto p : points) {
    south = std::min(south, p.lat_e6);
    north = std::max(north, p.lat_e6);
    west = std::min(west, p.lon_e6);
    east = std::max(east, p.lon_e6);
  }
  stride = 1 + (north - south) / std::clamp<size_t>(points.size() / 8, 1, 512);
  bands.resize(band(north) + 1);
  auto prev = points.back();
  for (Id i = 0; i < points.size(); ++i) {
    auto a = band(prev.lat_e6), b = band(points[i].lat_e6);
    for (size_t k = std::min(a, b); k <= std::max(a, b); ++k)
      bands[k].push_back(i);
    prev = points[i];
  }
}

bool Polygon::crosses(Point a, Point b) const {
  if (std::max(a.lon_e6, b.lon_e6) < west || std::min(a.lon_e6, b.lon_e6) > east ||
      std::max(a.lat_e6, b.lat_e6) < south || std::min(a.lat_e6, b.lat_e6) > north)
    return false;
  auto first = band(std::min(a.lat_e6, b.lat_e6));
  auto last = band(std::max(a.lat_e6, b.lat_e6));
  for (auto k = first; k <= last; ++k) {
    for (auto i : bands[k]) {
      auto c = i ? points[i - 1] : points.back();
      if (intersects(a, b, c, points[i]))
        return true;
    }
  }
  return false;
}

bool Polygon::contains(Point p) const {
  if (p.lon_e6 < west || p.lon_e6 > east || p.lat_e6 < south || p.lat_e6 > north)
    return false;
  bool result = false;
  for (auto i : bands[band(p.lat_e6)]) {
    auto a = i ? points[i - 1] : points.back();
    auto b = points[i];
    if ((a.lat_e6 > p.lat_e6) != (b.lat_e6 > p.lat_e6) &&
        (orient(a, b, p) > 0) == (b.lat_e6 > a.lat_e6))
      result = !result;
  }
  return result;
}

namespace {
bool covered(const Graph& g, Point a, Point b) {
  for (const auto& ring : g.exclusions) {
    if (ring.contains(a) || ring.crosses(a, b))
      return false;
  }
  for (const auto& ring : g.coverage) {
    if (ring.contains(a) && !ring.crosses(a, b))
      return true;
  }
  return false;
}

long double area(const Ring& ring) {
  long double sum = 0;
  Point a = ring.back();
  for (auto b : ring) {
    sum += int64_t(a.lon_e6) * b.lat_e6 - int64_t(a.lat_e6) * b.lon_e6;
    a = b;
  }
  return sum;
}

// Cancel only opposite seams so holes remain excluded.
void join_districts(std::vector<Polygon>& coverage) {
  if (coverage.size() < 2)
    return;
  using Edge = std::pair<Point, Point>;
  std::set<Edge> edges;
  for (const auto& district : coverage) {
    const auto& points = district.points;
    bool clockwise = area(points) < 0;
    auto prev = points.back();
    for (auto p : points) {
      if (!edges.emplace(clockwise ? p : prev, clockwise ? prev : p).second)
        throw Error("invalid_survey");
      prev = p;
    }
  }
  std::map<Point, Point> next;
  for (const auto& [a, b] : edges) {
    if (!edges.contains({b, a}) && !next.emplace(a, b).second)
      throw Error("invalid_survey");
  }
  coverage.clear();
  while (!next.empty()) {
    Ring outline;
    auto p = next.begin()->first;
    do {
      auto found = next.find(p);
      if (found == next.end() || outline.size() >= 16384)
        throw Error("invalid_survey");
      outline.push_back(p);
      p = found->second;
      next.erase(found);
    } while (p != outline.front());
    if (outline.size() < 3 || area(outline) <= 0)
      throw Error("invalid_survey");
    validate_ring(outline);
    coverage.emplace_back(std::move(outline));
  }
}

int64_t cell(int32_t x, int32_t y) {
  return (int64_t(x) << 32) | uint32_t(y);
}

double lon_scale(int32_t lat) {
  return std::cos(lat * (rad / 1e6));
}
} // namespace

void validate_ring(const Ring& ring) {
  auto n = ring.size();
  for (size_t i = 0; i < n; ++i) {
    Point a = ring[i], b = ring[(i + 1) % n], c = ring[(i + 2) % n];
    if (a == b || (orient(a, b, c) == 0 && intersects(a, b, c, c)) ||
        (orient(a, b, c) == 0 && intersects(b, c, a, a)))
      throw Error("invalid_survey");
    for (size_t j = i + 2; j < n; ++j) {
      if (i == 0 && j == n - 1)
        continue;
      if (intersects(a, b, ring[j], ring[(j + 1) % n]))
        throw Error("invalid_survey");
    }
  }
}

void Graph::check_point(Point p) const {
  if (!country.contains(p) || country.crosses(p, p))
    throw Error("outside_georgia");
  if (!covered(*this, p, p))
    throw Error("outside_coverage");
}

void Graph::build_index() {
  for (const auto& ring : coverage) {
    Point prev = ring.points.back();
    for (const auto p : ring.points) {
      if (!country.contains(p) || country.crosses(prev, p))
        throw Error("outside_georgia");
      prev = p;
    }
  }
  join_districts(coverage);
  size_t entries = 0;
  offsets.resize(points.size());
  Id base = 0;
  for (Id r = 0; r < roads.size(); ++r) {
    auto& road = roads[r];
    road.offsets = std::span(offsets).subspan(base, road.shape.size());
    for (Id i = 1; i < road.shape.size(); ++i) {
      auto a = road.shape[i - 1], b = road.shape[i];
      if (!covered(*this, a, b))
        throw Error("outside_coverage");
      auto length = distance(a, b);
      if (!length || length > 10000000 || road.offsets[i - 1] + length > 100000000)
        throw Error("invalid_survey");
      offsets[base + i] = road.offsets[i - 1] + length;
      int parts = 1 + std::max(std::abs(a.lon_e6 - b.lon_e6), std::abs(a.lat_e6 - b.lat_e6)) /
                          (cell_width / 2);
      int64_t last = -1;
      for (int j = 0; j <= parts; ++j) {
        auto p = interpolate(a, b, double(j) / parts);
        auto key = cell(p.lon_e6 / cell_width, p.lat_e6 / cell_width);
        if (key != last) {
          if (++entries > 4000000)
            throw Error("survey_limit");
          cells[key].push_back({r, base + i});
          last = key;
        }
      }
    }
    road.length_mm = road.offsets.back();
    base += road.shape.size();
  }
}

uint32_t distance(Point a, Point b) {
  return static_cast<uint32_t>(
      std::lround(mm_per_e6 * std::hypot((a.lon_e6 - b.lon_e6) * lon_scale((a.lat_e6 + b.lat_e6) / 2),
                                         a.lat_e6 - b.lat_e6)));
}

double bearing(Point a, Point b) {
  double degrees =
      std::atan2((b.lon_e6 - a.lon_e6) * lon_scale((a.lat_e6 + b.lat_e6) / 2), b.lat_e6 - a.lat_e6) /
      rad;
  return degrees < 0 ? degrees + 360 : degrees;
}

Point interpolate(Point a, Point b, double fraction) {
  return {static_cast<int32_t>(std::lround(a.lon_e6 + (b.lon_e6 - a.lon_e6) * fraction)),
          static_cast<int32_t>(std::lround(a.lat_e6 + (b.lat_e6 - a.lat_e6) * fraction))};
}

Point at(const Road& road, uint32_t offset) {
  auto p = std::lower_bound(road.offsets.begin(), road.offsets.end(), offset);
  size_t i = p - road.offsets.begin();
  if (*p == offset)
    return road.shape[i];
  return interpolate(road.shape[i - 1], road.shape[i],
                     double(offset - road.offsets[i - 1]) / (*p - road.offsets[i - 1]));
}

namespace {
bool opposite(const Road& a, const Road& b) {
  return a.level == b.end_level && a.end_level == b.level && a.way_id == b.way_id &&
         a.shape.size() == b.shape.size() &&
         std::equal(a.shape.begin(), a.shape.end(), b.shape.rbegin());
}

bool same_stretch(const Road& r, uint32_t first, uint32_t second) {
  auto delta = std::abs(int64_t(first) - second);
  return delta < 3000 || delta <= 3000 + 1.4 * distance(at(r, first), at(r, second));
}

bool continuation(const Graph& g, const Position& a, const Position& b, Mode mode) {
  const auto& r = g.roads[a.road];
  const auto& s = g.roads[b.road];
  if (r.shape.back() != s.shape.front() || r.length() - a.offset > 45000 || b.offset > 45000)
    return false;
  for (auto lane = r.first; lane < r.limit; ++lane) {
    for (auto id : g.lanes[lane].outgoing) {
      const auto& m = g.moves[id];
      if (m.turn == Turn::Through && (m.access & bit(mode)) && g.lanes[m.to].road == b.road)
        return true;
    }
  }
  return false;
}

// A lane's width cannot extend a road beyond its endpoints.
bool beside_road(const Road& road, uint32_t offset, const Fix& fix, double scale) {
  if (offset && offset != road.length())
    return true;
  Point end = offset ? road.shape.back() : road.shape.front();
  Point inside = offset ? road.shape[road.shape.size() - 2] : road.shape[1];
  double vx = (inside.lon_e6 - end.lon_e6) * scale, vy = inside.lat_e6 - end.lat_e6;
  double wx = (fix.point.lon_e6 - end.lon_e6) * scale, wy = fix.point.lat_e6 - end.lat_e6;
  return (vx * wx + vy * wy) * mm_per_e6 >= -fix.accuracy * 1000 * std::hypot(vx, vy);
}

// Inside the error margin the traveller may still have to cross this junction.
bool plain_join(const Graph& g, Id from, Id to, const Policy& policy, uint32_t observed) {
  const auto& a = g.roads[from];
  const auto& b = g.roads[to];
  if (a.limit - a.first != b.limit - b.first || !a.closed.empty())
    return false;
  bool joined = false;
  for (Id i = a.first; i < a.limit; ++i) {
    const auto& lane = g.lanes[i];
    const auto& other = g.lanes[b.first + i - a.first];
    if (eligible(lane, policy) != eligible(other, policy))
      return false;
    if (!eligible(lane, policy))
      continue;
    joined = true;
    if (!lane.closed.empty() || !other.closed.empty() || lane.kind != other.kind ||
        lane.left_cm != other.left_cm || lane.right_cm != other.right_cm)
      return false;
    Id edge = none;
    for (auto movement : lane.outgoing) {
      const auto& m = g.moves[movement];
      if (observed && i - a.first + 1 != observed && m.turn != Turn::Through && m.rotation > 55 &&
          m.rotation < 305)
        continue;
      if (edge != none)
        return false;
      edge = movement;
    }
    if (edge == none)
      return false;
    const auto& move = g.moves[edge];
    if (move.turn != Turn::Through || move.to != b.first + (i - a.first) || !move.closed.empty() ||
        !allowed(g, policy, move.to) || !evaluate(g, policy, i, i, a.length(), a.length(), edge))
      return false;
  }
  return joined;
}

// Only identical strips may continue around a surveyed seam.
std::optional<Point> adjacent(const Graph& g, const Road& r, size_t vertex, bool before) {
  if (before ? g.offsets[vertex] > 0 : g.offsets[vertex] < r.length())
    return g.points[before ? vertex - 1 : vertex + 1];
  Id neighbour = none;
  for (Id i = r.first; i < r.limit; ++i) {
    const auto& lane = g.lanes[i];
    const auto& edges = before ? lane.incoming : lane.outgoing;
    if (edges.size() != 1)
      return {};
    const auto& move = g.moves[edges.front()];
    const auto& other = g.lanes[before ? move.from : move.to];
    const auto& road = g.roads[other.road];
    if (move.turn != Turn::Through || (neighbour != none && neighbour != other.road) ||
        (before ? other.outgoing : other.incoming).size() != 1 ||
        road.limit - road.first != r.limit - r.first ||
        (before ? move.from : move.to) - road.first != i - r.first || lane.left_cm != other.left_cm ||
        lane.right_cm != other.right_cm)
      return {};
    neighbour = other.road;
  }
  const auto shape = g.roads[neighbour].shape;
  return before ? shape[shape.size() - 2] : shape[1];
}

// Mitre the outside of a bend unless the acute angle needs a bounded round join.
void corner(const Graph& g,
            const Road& r,
            size_t vertex,
            bool before,
            double vx,
            double vy,
            double ex,
            double ey,
            double scale,
            double& along,
            double& across) {
  auto other = adjacent(g, r, vertex, before);
  if (!other)
    return;
  auto p = g.points[vertex];
  double ux = (other->lon_e6 - p.lon_e6) * scale, uy = other->lat_e6 - p.lat_e6;
  if (ux * ex + uy * ey > 0)
    return;
  auto factor = (before ? -1. : 1.) / std::hypot(ux, uy);
  ux *= factor;
  uy *= factor;
  auto side = (uy * ex - ux * ey) * mm_per_e6;
  auto angle = (vx * uy - vy * ux) * (before ? -1. : 1.);
  if (std::abs(angle) < 1e-9)
    return;
  if (vx * ux + vy * uy < -.5 * std::hypot(vx, vy))
    across = std::copysign(std::hypot(across, along), angle);
  else
    across = std::copysign(std::max(std::abs(across), std::abs(side)), angle);
  along = 0;
}

bool snaps_to(const Road& road, Mode mode) {
  uint16_t modes = bit(mode);
  // A driver on a restricted motor road must not jump to the nearest legal road.
  if (mode != Mode::Pedestrian && mode != Mode::Hiking && mode != Mode::Bicycle)
    modes = bit(Mode::Auto) | bit(Mode::Taxi) | bit(Mode::Truck) | bit(Mode::Bus) | bit(Mode::Moped) |
            bit(Mode::Motorcycle);
  return road.access & modes;
}
} // namespace

Position snap(const Graph& g, const Fix& fix, const Policy& policy, const Budget& budget) {
  g.check_point(fix.point);
  const auto mode = policy.mode;
  double scale = lon_scale(fix.point.lat_e6);
  const auto uncertainty = 2000 * fix.accuracy;
  const bool riding = mode != Mode::Pedestrian && mode != Mode::Hiking;
  // An outer lane can be closer to the axis of a parallel street, even with a bearing.
  auto plausible = [&](const Road& road, double score, double physical, double best_score) {
    return score <= best_score + uncertainty ||
           (riding && physical <= 1000 * fix.accuracy + (g.lanes[road.first].measured()
                                                             ? 150
                                                             : 3500 * (road.limit - road.first)));
  };
  struct Candidate {
    double score;
    double physical;
    Position position;
  };
  struct Match {
    Position position;
    double score = std::numeric_limits<double>::infinity();
    double distance = 0, across = 0, axis = 0;
  };
  // Allow for half a sampling interval plus one unit of rounding.
  constexpr auto padding = cell_width / 4 + 1;
  const int32_t rx = padding + int32_t(std::ceil(max_snap / (mm_per_e6 * scale)));
  const int32_t ry = padding + int32_t(std::ceil(max_snap / mm_per_e6));
  auto scan = [&](const auto& emit) {
    Match current;
    uint32_t count = 0;
    for (auto x = (fix.point.lon_e6 - rx) / cell_width; x <= (fix.point.lon_e6 + rx) / cell_width;
         ++x) {
      for (auto y = (fix.point.lat_e6 - ry) / cell_width; y <= (fix.point.lat_e6 + ry) / cell_width;
           ++y) {
        auto found = g.cells.find(cell(x, y));
        if (found == g.cells.end())
          continue;
        for (auto [id, i] : found->second) {
          if (++count % 128 == 0)
            budget.check();
          const auto& r = g.roads[id];
          if (fix.level && *fix.level != r.level && *fix.level != r.end_level)
            continue;
          auto a = g.points[i - 1], b = g.points[i];
          double vx = (b.lon_e6 - a.lon_e6) * scale, vy = b.lat_e6 - a.lat_e6;
          double wx = (fix.point.lon_e6 - a.lon_e6) * scale, wy = fix.point.lat_e6 - a.lat_e6;
          double t = std::clamp((vx * wx + vy * wy) / (vx * vx + vy * vy), 0., 1.);
          auto ex = wx - vx * t, ey = wy - vy * t;
          if (std::abs(ex) * mm_per_e6 > max_snap || std::abs(ey) * mm_per_e6 > max_snap)
            continue;
          const auto axis = mm_per_e6 * std::hypot(ex, ey);
          if (axis > max_snap || !snaps_to(r, mode))
            continue;
          double across = 0, d = axis;
          if (g.lanes[r.first].measured()) {
            // Retain the longitudinal overshoot. A wide road cannot extend past a junction.
            const auto k = mm_per_e6 / std::hypot(vx, vy);
            across = (vy * ex - vx * ey) * k;
            auto along = (vx * ex + vy * ey) * k;
            if ((t == 0 || t == 1) && std::abs(along) > 1e-6)
              corner(g, r, t == 0 ? i - 1 : i, t == 0, vx, vy, ex, ey, scale, along, across);
            const auto left = g.lanes[r.first].left_cm * 10.;
            const auto right = g.lanes[r.limit - 1].right_cm * 10.;
            d = std::hypot(along, across - std::clamp(across, left, right));
          }
          if (fix.heading && !plausible(r, d, d, current.score))
            continue;
          const auto physical = d;
          if (fix.heading) {
            double delta = std::abs(std::remainder(bearing(a, b) - *fix.heading, 360.));
            if (delta > 45) {
              // A reversed copy can establish shared width, never travel direction.
              if (fix.reroute && d > fix.accuracy * 1000 + 4000)
                emit(Candidate{std::numeric_limits<double>::infinity(),
                               std::numeric_limits<double>::infinity(), Position{id}});
              continue;
            }
            d += std::max(0., delta - fix.heading_accuracy) * 200;
          }
          uint32_t start = g.offsets[i - 1];
          uint32_t offset = start + uint32_t(std::lround(t * (g.offsets[i] - start)));
          if (d < current.score || (d == current.score && axis < current.axis)) {
            if (current.position.road != none)
              emit(Candidate{current.score, current.distance, current.position});
            current = {{id, offset}, d, physical, across, axis};
          } else if (id != current.position.road || offset != current.position.offset) {
            emit(Candidate{d, physical, Position{id, offset}});
          }
        }
      }
    }
    return current;
  };
  // Dense cells can be replayed without truncating the ambiguity or shared-axis checks.
  constexpr size_t cache_size = 256;
  std::vector<Candidate> near;
  bool replay = false;
  auto match = scan([&](Candidate c) {
    if (near.size() < cache_size)
      near.push_back(c);
    else
      replay = true;
  });
  auto& best = match.position;
  auto candidates = [&](const auto& check) {
    if (replay)
      scan(check);
    else
      for (const auto& c : near)
        check(c);
  };
  if (best.road == none || !covered(g, fix.point, at(g.roads[best.road], best.offset)))
    throw Error("unsnappable");
  const auto& road = g.roads[best.road];
  // Find the reversed shape before classifying its neighbouring segments.
  size_t examined = 0;
  Id twin = none;
  candidates([&](const Candidate& c) {
    const auto& [score, physical, candidate] = c;
    if (++examined % 128 == 0)
      budget.check();
    if (candidate.road == best.road ||
        (fix.heading && score > match.score + uncertainty && std::isfinite(score)))
      return;
    if (twin == none && opposite(road, g.roads[candidate.road]))
      twin = candidate.road;
    if (twin == candidate.road && std::isfinite(score))
      best.opposite = twin;
  });
  // A shared axis can be a full carriageway away from the outer lane.
  const auto width = (twin == none ? 2000u : 3500u) * (road.limit - road.first);
  const bool measured = g.lanes[road.first].measured();
  const double allowance = measured ? 150 : std::max(4000u, width);
  if (fix.reroute && match.distance > fix.accuracy * 1000 + allowance)
    throw Error("unsnappable");
  // A count can confirm the best mid-block strip, never change the winning road.
  if (fix.lane_count && fix.lane_count != road.limit - road.first)
    throw Error("ambiguous_location");
  auto interior = [&](const Position& p) {
    const auto& r = g.roads[p.road];
    return r.level == road.level && r.end_level == road.level && g.lanes[r.first].measured() &&
           std::min(p.offset, r.length() - p.offset) > uncertainty;
  };
  bool confirmed = false;
  if (fix.lane_count && fix.heading && match.score <= 150 && interior(best)) {
    const auto& lane = g.lanes[road.first + fix.lane - 1];
    confirmed = match.across >= lane.left_cm * 10 && match.across <= lane.right_cm * 10;
  }
  auto follows = [&](const Position& a, const Position& b) {
    bool forward = continuation(g, a, b, mode);
    if (!forward && !continuation(g, b, a, mode))
      return false;
    const auto& before = forward ? a : b;
    const auto& after = forward ? b : a;
    const auto& in = g.roads[before.road];
    const auto& out = g.roads[after.road];
    if (in.length() - before.offset + after.offset >
        3000 + 1.4 * distance(at(in, before.offset), at(out, after.offset)))
      return false;
    // The offset on a branch does not prove that the fork is behind us.
    return !beside_road(g.roads[b.road], b.offset, fix, scale) ||
           plain_join(g, before.road, after.road, policy, fix.lane);
  };
  candidates([&](const Candidate& c) {
    const auto& [score, physical, candidate] = c;
    if (++examined % 128 == 0)
      budget.check();
    if (!plausible(g.roads[candidate.road], score, physical, match.score) ||
        (score > match.score + uncertainty &&
         !beside_road(g.roads[candidate.road], candidate.offset, fix, scale)))
      return;
    const auto& other = g.roads[candidate.road];
    if (confirmed && physical > 150 && other.limit - other.first != fix.lane_count &&
        interior(candidate))
      return;
    if (candidate.road == best.road && same_stretch(road, best.offset, candidate.offset))
      return;
    if (candidate.road == best.opposite &&
        same_stretch(road, best.offset, road.length() - candidate.offset))
      return;
    if (candidate.road != best.road && candidate.road != best.opposite &&
        (follows(best, candidate) ||
         (best.opposite != none && follows({best.opposite, road.length() - best.offset}, candidate))))
      return;
    throw Error("ambiguous_location");
  });
  if ((fix.reroute || fix.lane) && measured && best.opposite == none) {
    // A fix can contradict a lane report. It cannot grant permission or prove occupancy.
    auto fits = [&](const Lane& lane) {
      return match.across + fix.accuracy * 1000 + allowance >= lane.left_cm * 10 &&
             match.across - fix.accuracy * 1000 - allowance <= lane.right_cm * 10;
    };
    if (fix.lane && !fits(g.lanes[g.lane(best.road, fix.lane)]))
      throw Error("ambiguous_location");
    if (std::none_of(g.lanes.begin() + road.first, g.lanes.begin() + road.limit,
                     [&](const Lane& lane) { return fits(lane) && eligible(lane, policy); }))
      throw Error("no_route");
  }
  return best;
}

} // namespace valhalla::georgia::detail
