#include "traffic.h"
#include "input.h"
#include "policy.h"

#include <cmath>

namespace valhalla::georgia::detail {
namespace {
constexpr Input traffic_input{"invalid_traffic"};
constexpr int64_t freshness_ms = 55800;

std::string digest(const Json& doc, const char* key) {
  auto value = traffic_input.text(traffic_input.get(doc, key), 64);
  traffic_input.require(value.size() == 64 &&
                        value.find_first_not_of("0123456789abcdef") == std::string::npos);
  return value;
}

int64_t instant(const Json& item, const char* key) {
  return traffic_input.number(traffic_input.get(item, key), min_time * 1000, max_time * 1000);
}
} // namespace

std::shared_ptr<const Traffic>
read_traffic(const Graph& g, std::string_view bytes, const Traffic* previous, const Budget& budget) {
  budget.check();
  auto doc = traffic_input.read(bytes, 64u << 20);
  budget.check();
  const auto& input = traffic_input;
  input.fields(doc, {"version", "generation", "package_sha256", "source_sha256", "layout", "as_of_ms",
                     "closures", "penalties", "reopened"});
  input.number(input.get(doc, "version"), 1, 1);
  auto result = std::make_shared<Traffic>();
  auto& traffic = *result;
  traffic.layout = input.id(input.get(doc, "layout"));
  input.require(traffic.layout.size() == 22 && traffic.layout.starts_with("eyes1-") &&
                traffic.layout.find_first_not_of("0123456789abcdef", 6) == std::string::npos);
  traffic.package = digest(doc, "package_sha256");
  traffic.source = digest(doc, "source_sha256");
  const auto& release = g.traffic_release;
  if (release.package_sha256.empty())
    throw Error("package_unverified");
  if (input.id(input.get(doc, "generation")) != g.generation ||
      traffic.package != release.package_sha256 || traffic.layout != release.layout ||
      traffic.source != release.source_sha256)
    throw Error("traffic_mismatch");
  traffic.as_of = traffic.oldest = instant(doc, "as_of_ms");
  if (previous && previous->as_of >= traffic.as_of)
    throw Error("stale_traffic");
  traffic.closed.resize(g.roads.size());
  traffic.parts.resize(g.roads.size());
  size_t work = 0;
  auto read_road = [&](const Json& item) {
    if (++work % 256 == 0)
      budget.check();
    auto observed = instant(item, "observed_ms");
    if (observed > traffic.as_of || traffic.as_of - observed >= freshness_ms)
      throw Error("stale_traffic");
    traffic.oldest = std::min(traffic.oldest, observed);
    return g.find(input.id(input.get(item, "road")));
  };
  for (const auto& item : input.list(input.get(doc, "closures"), 0, g.roads.size())) {
    input.fields(item, {"road", "observed_ms"});
    auto id = read_road(item);
    input.require(!traffic.closed[id]);
    traffic.closed[id] = true;
  }
  // Silence or expiry of a previous report is not evidence that the road has reopened.
  std::vector<bool> reopened(g.roads.size());
  if (doc.HasMember("reopened")) {
    for (const auto& item : input.list(doc["reopened"], 0, g.roads.size())) {
      input.fields(item, {"road", "observed_ms"});
      auto id = read_road(item);
      input.require(!reopened[id] && !traffic.closed[id]);
      if (previous)
        input.require(previous->closed[id] && instant(item, "observed_ms") > previous->as_of);
      reopened[id] = true;
    }
  }
  if (previous)
    for (Id id = 0; id < g.roads.size(); ++id) {
      if (id % 4096 == 0)
        budget.check();
      if (previous->closed[id] && !traffic.closed[id] && !reopened[id])
        throw Error("unresolved_closure");
    }

  for (const auto& item : input.list(input.get(doc, "penalties"), 0, 500000)) {
    input.fields(item, {"road", "observed_ms", "from", "to", "penalty_ms", "reference_kph"});
    auto id = read_road(item);
    auto& parts = traffic.parts[id];
    const auto length = g.roads[id].length();
    auto offset = [&](const char* key) {
      return static_cast<uint32_t>(std::lround(length * input.real(input.get(item, key), 0, 1)));
    };
    auto begin = offset("from"), end = offset("to");
    input.require(!traffic.closed[id] && begin < end && parts.size() < 4096);
    auto ms = input.number(input.get(item, "penalty_ms"), 0, 7200000);
    input.require(parts.empty() || parts.back().end <= begin);
    Traffic::Part part{begin, end, 0, static_cast<uint32_t>(ms)};
    if (!parts.empty()) {
      const auto& last = parts.back();
      part.raw_total += last.raw_total;
      part.before_mm = last.before_mm + (last.end - last.start);
      part.cumulative_ms = last.cumulative_ms;
    }
    input.require(part.raw_total <= 7200000);
    auto speed = input.optional(item, "reference_kph", 1, g.roads[id].speed, 0);
    const auto mm = end - begin;
    const int64_t base = speed ? (int64_t(mm) * 36 + speed * 10 - 1) / (speed * 10) : 0;
    for (size_t i = 0; i < part.cumulative_ms.size(); ++i) {
      auto cost = static_cast<int64_t>(ms);
      if (speed) {
        auto free = motor_time(g, g.roads[id], static_cast<Mode>(i), mm);
        cost = std::max<int64_t>(0, cost - std::max<int64_t>(0, free - base));
      }
      part.cumulative_ms[i] += static_cast<uint32_t>(cost);
    }
    parts.push_back(part);
  }
  traffic.expires = traffic.oldest + freshness_ms;
  // At least one integer-second departure must fit before expiry.
  if ((traffic.as_of + 999) / 1000 * 1000 >= traffic.expires)
    throw Error("stale_traffic");
  budget.check();
  return result;
}

Traffic::Impact Traffic::impact(const Step& step, Mode mode) const {
  const auto slot = static_cast<size_t>(mode);
  const auto& row = parts[step.road];
  if (row.empty() || step.start == step.end || slot >= row.front().cumulative_ms.size())
    return {};
  // Subtract cumulative totals, so splitting at a stop neither adds nor loses a millisecond.
  auto prefix = [&](uint32_t offset) -> Impact {
    auto it = std::lower_bound(row.begin(), row.end(), offset,
                               [](const Part& part, uint32_t v) { return part.start < v; });
    if (it == row.begin())
      return {};
    const auto& part = *--it;
    int64_t covered = std::min(part.end, offset) - part.start;
    auto before = it == row.begin() ? 0 : (it - 1)->cumulative_ms[slot];
    auto penalty = part.cumulative_ms[slot] - before;
    return {before + covered * penalty / (part.end - part.start), part.before_mm + covered};
  };
  auto first = prefix(step.start), last = prefix(step.end);
  return {last.penalty - first.penalty, last.covered - first.covered};
}
} // namespace valhalla::georgia::detail
