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

struct Settings {
  std::string generation;
  bool allow_synthetic = false;
  // The host pins the exact bytes against its authenticated release manifest.
  std::function<bool(std::string_view)> verify_package = {};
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
};

using Interrupt = std::function<void()>;

// One mutable search per worker. fork() shares only the immutable survey and prepared index.
class Router {
public:
  Router(std::string_view survey, const Settings& settings);
  Router(Router&&) noexcept;
  Router& operator=(Router&&) noexcept;
  ~Router();
  Router fork() const;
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
