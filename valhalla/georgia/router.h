#ifndef VALHALLA_GEORGIA_ROUTER_H_
#define VALHALLA_GEORGIA_ROUTER_H_

#include <cstdint>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

namespace valhalla::tyr {
class actor_t;
}
namespace valhalla::georgia {
namespace detail {
struct Graph;
}

struct Error : std::runtime_error {
  explicit Error(const char* code) : std::runtime_error(code) {
  }
};

struct Permissions {
  bool taxi_through = false;
  bool two_wheels = false;
  bool operator==(const Permissions&) const = default;
};

// Pins from the trusted manifest used to verify this package and its directed section map.
struct TrafficRelease {
  std::string package_sha256, source_sha256, layout;
};

struct Settings {
  std::string generation;
  bool allow_synthetic = false;
  // The host pins the exact bytes against its authenticated release manifest.
  std::function<bool(std::string_view)> verify_package = {};
  TrafficRelease traffic_release = {};
};

struct Stats {
  uint32_t settled = 0;
  uint32_t maintenance = 0;
  uint32_t core_searches = 0;
  bool reused_destination = false;
  bool scheduled_search = false;
  bool indexed = false;
  bool overlay = false;
  bool repaired = false;
  // Peak simultaneous search scratch, excluding the graph, worker caches and result.
  uint32_t peak_scratch_bytes = 0;
};

using Interrupt = std::function<void()>;

// Workers share immutable survey data, prepared index and an optional replay snapshot.
class Router {
public:
  Router(std::string_view survey, const Settings& settings);
  Router(Router&&) noexcept;
  Router& operator=(Router&&) noexcept;
  ~Router();
  Router fork() const;
  // Only use trusted observations. Existing forks keep the old snapshot on replacement.
  void set_traffic(std::string_view snapshot, const Interrupt& interrupt = {});

  // An unrestricted prepared profile can also bound later closures and delays.
  void
  prepare(std::string_view request, Permissions permissions = {}, const Interrupt& interrupt = {});

  std::string
  route(std::string_view request, Permissions permissions = {}, const Interrupt& interrupt = {});
  const Stats& stats() const;
  const std::string& generation() const;
  std::string tile_manifest() const;

private:
  struct Impl;
  friend class tyr::actor_t;
  explicit Router(std::shared_ptr<const detail::Graph> graph);
  std::unique_ptr<Impl> impl_;
};

} // namespace valhalla::georgia

#endif
