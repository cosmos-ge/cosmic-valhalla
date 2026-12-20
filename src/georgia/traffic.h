#ifndef VALHALLA_GEORGIA_TRAFFIC_H_
#define VALHALLA_GEORGIA_TRAFFIC_H_
#include "graph.h"

namespace valhalla::georgia::detail {

// The host supplies a complete, direction-resolved snapshot independently of route requests.
struct Traffic {
  struct Part {
    uint32_t start, end, before_mm, raw_total;
    std::array<uint32_t, static_cast<size_t>(Mode::Bicycle)> cumulative_ms{};
  };
  struct Impact {
    int64_t penalty = 0, covered = 0;
  };

  Impact impact(const Step& step, Mode mode) const;
  std::string package, layout, source;
  int64_t as_of, oldest, expires;
  std::vector<bool> closed;
  std::vector<std::vector<Part>> parts;
};

std::shared_ptr<const Traffic>
read_traffic(const Graph& g, std::string_view bytes, const Traffic* previous, const Budget& budget);
} // namespace valhalla::georgia::detail
#endif
