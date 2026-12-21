#ifndef VALHALLA_GEORGIA_GRAPH_H_
#define VALHALLA_GEORGIA_GRAPH_H_

#include <valhalla/georgia/router.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <limits>
#include <map>
#include <memory_resource>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

namespace valhalla::georgia::detail {
using Id = uint32_t;
constexpr Id none = std::numeric_limits<Id>::max();
constexpr size_t max_lanes = 12;
constexpr size_t max_steps = 15000;
constexpr size_t max_points = 100000;
constexpr size_t max_graph_lanes = 1'000'000;
constexpr int64_t day_ms = 86400000;
constexpr int64_t min_time = 1577836800;
constexpr int64_t max_time = 4102444800;
using Clock = std::chrono::steady_clock;

struct Point {
  int32_t lon_e6;
  int32_t lat_e6;
  auto operator<=>(const Point&) const = default;
};

// Limit simultaneous search allocations. A completed pass frees space for the next one.
class SearchMemory final : public std::pmr::memory_resource {
public:
  explicit SearchMemory(size_t bytes = 256u << 20) : limit_(bytes) {
  }
  size_t peak() const {
    return peak_;
  }

private:
  void* do_allocate(size_t bytes, size_t alignment) override {
    if (bytes > limit_ - used_)
      throw Error("search_limit");
    void* result;
    try {
      result = std::pmr::new_delete_resource()->allocate(bytes, alignment);
    } catch (const std::bad_alloc&) { throw Error("search_limit"); }
    used_ += bytes;
    peak_ = std::max(peak_, used_);
    return result;
  }
  void do_deallocate(void* p, size_t bytes, size_t alignment) override {
    std::pmr::new_delete_resource()->deallocate(p, bytes, alignment);
    used_ -= bytes;
  }
  bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override {
    return this == &other;
  }
  size_t limit_, used_ = 0, peak_ = 0;
};

struct Budget {
  Clock::time_point deadline;
  const Interrupt& interrupt;
  mutable SearchMemory memory{};
  void check() const {
    if (interrupt)
      interrupt();
    if (Clock::now() >= deadline)
      throw Error("deadline_exceeded");
  }
  void visit(Stats& stats) const {
    if (++stats.settled % 64 == 0)
      check();
  }
};

enum class Mode { Auto, Bus, Taxi, Truck, Motorcycle, Moped, Bicycle, Pedestrian, Hiking };
enum class Kind { General, Bus, Contraflow, Cycle, Foot, Shared };
enum class Type {
  Street,
  Motorway,
  Crossing,
  Cycleway,
  Footway,
  Steps,
  Trail,
  Roundabout,
  Ferry,
  RailFerry
};
enum class Turn {
  Through,
  SlightLeft,
  Left,
  SharpLeft,
  SlightRight,
  Right,
  SharpRight,
  Uturn,
  EnterRoundabout,
  StayRoundabout,
  ExitRoundabout,
  MergeLeft,
  MergeRight,
  Arrive,
  Stop
};
enum class Surface { Paved, Gravel, Dirt, Rock };
enum class Flag {
  Stress,
  Protected,
  Dismount,
  Uncontrolled,
  Signal,
  Lit,
  Ford,
  Exposed,
  ViaFerrata,
  WheelchairBlocked,
  Closed,
  TollBooth
};
template <typename T> constexpr uint16_t bit(T value) {
  return static_cast<uint16_t>(1u << static_cast<unsigned>(value));
}
constexpr std::array modes = {"auto",  "bus",     "taxi",       "truck", "motorcycle",
                              "moped", "bicycle", "pedestrian", "hiking"};
constexpr std::array turns = {"through",         "slight_left",     "left",
                              "sharp_left",      "slight_right",    "right",
                              "sharp_right",     "uturn",           "enter_roundabout",
                              "stay_roundabout", "exit_roundabout", "merge_left",
                              "merge_right",     "arrive",          "stop"};
constexpr std::array kinds = {"general", "bus", "contraflow_bus", "cycle", "foot", "shared"};
constexpr std::array types = {"street", "motorway", "crossing",   "cycleway", "footway",
                              "steps",  "trail",    "roundabout", "ferry",    "rail_ferry"};
constexpr std::array surfaces = {"paved", "gravel", "dirt", "rock"};
constexpr std::array flags = {"stress", "protected", "dismount", "uncontrolled", "signal",
                              "lit",    "ford",      "exposed",  "via_ferrata",  "wheelchair_blocked",
                              "closed", "toll_booth"};

struct Text {
  bool operator==(const Text&) const = default;
  std::string ka;
  std::string en;
  const std::string& get(bool english) const {
    return english ? en : ka;
  }
};

struct Sign {
  bool operator==(const Sign&) const = default;
  Text text;
  uint16_t bearing;
};

struct Window {
  uint16_t modes, days, months, start, end;
};
using Calendar = std::vector<Window>;

struct Vehicle {
  uint32_t height = 0, width = 0, length = 0, mass = 0, axle = 0;
  bool hazmat = false;
  bool operator==(const Vehicle&) const = default;
};

struct Movement {
  Id from;
  Id to;
  Turn turn;
  uint16_t rotation;
  uint16_t access;
  uint16_t delay_s;
  Calendar closed;
  std::optional<Sign> sign;
};

struct Span {
  uint32_t begin, end;
};

struct Lane {
  Id road;
  Kind kind;
  uint16_t access;
  uint16_t speed;
  uint16_t arrows;
  int16_t left_cm = 0, right_cm = 0;
  bool measured() const {
    return left_cm < right_cm;
  }
  std::vector<Span> left;
  std::vector<Span> right;
  Calendar closed;
  std::vector<Id> outgoing;
  std::vector<Id> incoming;
};

using Ring = std::vector<Point>;
struct Polygon {
  explicit Polygon(Ring ring);
  Ring points;
  std::vector<std::vector<Id>> bands;
  int32_t south, north, west, east, stride;
  size_t band(int32_t y) const {
    return (std::clamp(y, south, north) - south) / stride;
  }
  bool contains(Point p) const;
  bool crosses(Point a, Point b) const;
};

struct Road {
  std::string id;
  std::optional<uint64_t> edge_id;
  uint32_t up, down, length_mm;
  uint16_t access;
  std::string deltas;
  std::span<const Point> shape;
  std::span<const uint32_t> offsets;
  Text name;
  Id first, limit;
  uint32_t length() const {
    return length_mm;
  }
  Type type;
  Surface surface;
  bool free;
  int level, end_level;
  uint16_t speed, flags, difficulty;
  bool has(Flag f) const {
    return flags & bit(f);
  }
  Vehicle limits;
  Calendar closed;
  std::optional<uint64_t> way_id;
};

struct Segment {
  Id road, point;
};

constexpr size_t landmarks = 8;
using Distances = std::array<int32_t, 2 * landmarks>;

enum class Binding { Unbound, Package, Native };
using Tiles = std::map<uint32_t, std::array<uint64_t, 3>>;

struct Graph {
  Graph() = default;
  Graph(const Graph&) = delete;
  Graph& operator=(const Graph&) = delete;
  // Roads borrow from these arrays. Workers share a single immutable graph.
  Ring points;
  std::vector<uint32_t> offsets;
  std::string generation;
  TrafficRelease traffic_release;
  Tiles tiles;
  Binding binding = Binding::Unbound;
  bool synthetic = true;
  int64_t valid_from, valid_until;
  std::vector<Polygon> coverage, exclusions;
  std::vector<Road> roads;
  std::vector<Lane> lanes;
  std::vector<Id> continuations;
  std::vector<Movement> moves;
  std::vector<Distances> bounds;
  std::vector<std::array<int32_t, 4>> walking_bounds, cycling_bounds;
  void prepare_bounds();
  void prepare_corridors();
  int64_t lower_bound(Id from, Id to) const;
  int64_t weight_bound(Id from, Id to, Mode mode) const;
  std::unordered_map<std::string, Id> ids;
  std::unordered_map<int64_t, std::vector<Segment>> cells;
  uint16_t timed_modes = 0;
  Id find(const std::string& id) const;
  Id lane(Id road, uint32_t number) const;
  void build_index();
  void check_point(Point p) const;
};

struct Position {
  Id road = none;
  uint32_t offset = 0;
  Id lane = none;
  Id opposite = none;
  bool operator==(const Position&) const = default;
};
struct Fix {
  Point point;
  std::optional<int> level;
  std::optional<double> heading;
  double accuracy;
  double heading_accuracy = 0;
  uint32_t lane = 0;
  uint32_t lane_count = 0;
  bool reroute = false;
};

struct Traffic;

struct Policy {
  Mode mode;
  Permissions permissions;
  Vehicle vehicle;
  bool step_free = false;
  bool exposed = false;
  uint16_t difficulty = 1;
  std::vector<Id> blocked_roads, blocked_lanes, blocked_moves;
  std::vector<std::pair<Id, uint32_t>> delays;
  std::shared_ptr<const Traffic> traffic;
  bool operator==(const Policy&) const = default;
};

struct Query {
  Policy policy{};
  int64_t departure;
  int64_t arrival_limit = 0; // Exclusive elapsed milliseconds. Zero means no requested cutoff.
  bool english = false;
  bool compact = false;
  bool reroute = false;
  std::vector<Position> locations;
  std::vector<Id> possible_lanes;
  uint32_t origin_margin = 0;
};

struct Step {
  Id entry, exit, move;
  uint32_t start, end;
  Id road;
  int64_t travel, time, weight;
  uint32_t leg = 0;
  uint32_t margin = 0;
};

struct LaneOption {
  Id entry, exit;
  Id movement;
};
using Options = std::vector<LaneOption>;

struct Plan {
  std::vector<Step> steps;
  std::vector<Options> options = {};
};

std::shared_ptr<Graph> load(std::string_view json, const Settings& settings, bool native = false);
Query parse(const Graph& g,
            std::string_view request,
            Permissions permissions,
            Budget& budget,
            std::shared_ptr<const Traffic> traffic = {});
uint32_t distance(Point a, Point b);
double bearing(Point a, Point b);
Point interpolate(Point a, Point b, double fraction);
Point at(const Road& road, uint32_t offset);
Position snap(const Graph& g, const Fix& fix, const Policy& policy, const Budget& budget);
void validate_ring(const Ring& ring);
std::string serialize(const Graph& g, const Query& q, const Plan& plan, const Budget& budget);

} // namespace valhalla::georgia::detail
#endif
