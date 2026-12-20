#include "../../src/georgia/search.h"

#include <valhalla/georgia/offline.h>
#include <valhalla/georgia/router.h>

#include <array>
#include <cstring>
#include <fstream>
#include <future>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

namespace {
using Worker = std::unique_ptr<valhalla_georgia_worker, decltype(&valhalla_georgia_close)>;

void check(bool value) {
  if (!value)
    throw std::runtime_error("offline check failed");
}

constexpr char query[] =
    R"({"version":1,"generation":"vake-fixture-v1","mode":"taxi","departure":1767585600,)"
    R"("locations":[{"road":"avenue","along":0},{"road":"park","along":1}]})";

void closed_exit(const std::string& survey) {
  using namespace valhalla::georgia;
  Router router(survey, {"vake-fixture-v1", true});
  Permissions grant{true, false};
  std::string start =
      R"({"version":1,"generation":"vake-fixture-v1","mode":"taxi","departure":1767585600,)"
      R"("reroute":true,"locations":[{"road":"avenue","along":0.95,"lane":3},{"road":"park","along":1}])";
  auto clear = start + "}";
  router.prepare(clear, grant);
  const auto expected = router.route(clear, grant);
  for (unsigned i = 0; i < 32 && !router.stats().reused_destination; ++i)
    check(router.route(clear, grant) == expected);
  check(router.stats().reused_destination);
  const auto visits = router.stats().settled;
  try {
    router.route(start + R"(,"blocked":[{"road":"bus-turn"}]})", grant);
    check(false);
  } catch (const Error& error) { check(std::string_view(error.what()) == "no_route"); }
  check(router.stats().repaired);
  // The only two reachable states are the start and the closed exit.
  check(router.stats().settled <= visits + 2);
  check(router.route(clear, grant) == expected);
}

void saturated_sweep(const std::string& survey) {
  using namespace valhalla::georgia;
  using namespace valhalla::georgia::detail;
  auto graph = load(survey, {"vake-fixture-v1", true});
  const Interrupt interrupt;
  Budget budget{Clock::now(), interrupt};
  auto q =
      parse(*graph,
            R"({"version":1,"generation":"vake-fixture-v1","mode":"taxi","departure":1767585600,)"
            R"("reroute":true,"locations":[{"road":"feeder","along":0.1},{"road":"park","along":1}]})",
            {true, false}, budget);
  Tree tree;
  // One slot admits the park seed but cannot hold both incoming approaches.
  tree.accelerator = IndexedSearch(Hierarchy::build(*graph, q.policy, budget), 1);
  Stats stats;
  auto route = [&] {
    stats = {};
    return serialize(*graph, q, tree.solve(*graph, q, budget, stats), budget);
  };
  auto expected = route();
  check(stats.indexed && !stats.maintenance);
  check(route() == expected && stats.maintenance && !stats.reused_destination);
  for (int i = 0; i < 3; ++i)
    check(route() == expected && !stats.maintenance && !stats.reused_destination);

  auto feeder = graph->find("feeder");
  q.locations.back() = {feeder, graph->roads[feeder].length()};
  expected = route();
  for (int i = 0; i < 32 && !stats.reused_destination; ++i)
    check(route() == expected);
  check(stats.reused_destination);
}

void replay(Worker worker, unsigned index) {
  valhalla_georgia_error error{};
  size_t size = 0;
  auto cancel = [](void* context) { return --*static_cast<int*>(context) <= 0 ? 1 : 0; };
  for (unsigned i = 0; i < 256; ++i) {
    auto license = (i + index) % 4 < 2;
    auto grant = license ? VALHALLA_GEORGIA_TAXI_THROUGH : 0;
    if ((i % 8) == 0) {
      int budget = (i / 8) % 4 + 2;
      check(!valhalla_georgia_route(worker.get(), query, sizeof(query) - 1, grant, cancel, &budget,
                                    &size, &error));
      check(size == 0 && std::strcmp(error.code, "cancelled") == 0);
    }
    auto answer = valhalla_georgia_route(worker.get(), query, sizeof(query) - 1, grant, nullptr,
                                         nullptr, &size, &error);
    check(answer && error.code[0] == 0 && size == std::strlen(answer));
    check(std::strstr(answer, R"("tile_binding":"unbound")") != nullptr);
    check((std::strstr(answer, R"("road":"bus-turn")") != nullptr) == license);
    check((std::strstr(answer, R"("road":"loop")") != nullptr) == !license);
  }
}
} // namespace

int main(int argc, char** argv) {
  try {
    check(argc == 2);
    std::ifstream input(argv[1], std::ios::binary);
    std::string survey(std::istreambuf_iterator<char>(input), {});
    valhalla_georgia_error error{};
    auto pinned = [](const char* data, size_t bytes, void* context) {
      return *static_cast<std::string*>(context) == std::string_view(data, bytes) ? 1 : 0;
    };
    auto open = [&](const char* bytes, size_t length, int allow) {
      return Worker(valhalla_georgia_open(bytes, length, "vake-fixture-v1", allow, pinned, &survey,
                                          &error),
                    valhalla_georgia_close);
    };
    check(!open(survey.data(), survey.size(), 0) &&
          std::strcmp(error.code, "synthetic_disabled") == 0);
    check(!open(survey.data(), survey.size() - 1, 1) &&
          std::strcmp(error.code, "package_mismatch") == 0);
    auto parent = open(survey.data(), survey.size(), 1);
    check(parent && !error.code[0]);
    closed_exit(survey);
    saturated_sweep(survey);
    survey.clear();
    auto prepare = [&](unsigned grants, valhalla_georgia_cancelled cancelled = nullptr) {
      return valhalla_georgia_prepare(parent.get(), query, sizeof(query) - 1, grants, cancelled,
                                      nullptr, &error);
    };
    check(!prepare(16) && std::strcmp(error.code, "invalid_request") == 0);
    check(!prepare(0, [](void*) { return 1; }) && std::strcmp(error.code, "cancelled") == 0);
    check(prepare(VALHALLA_GEORGIA_TAXI_THROUGH) == 1 && !error.code[0]);
    size_t size = 123;
    check(!valhalla_georgia_route(parent.get(), query, sizeof(query), 0, nullptr, nullptr, &size,
                                  &error));
    check(size == 0 && std::strcmp(error.code, "invalid_request") == 0);
    check(!valhalla_georgia_route(parent.get(), query, sizeof(query) - 1, 16, nullptr, nullptr, &size,
                                  &error));
    check(!valhalla_georgia_fork(nullptr, nullptr));
    valhalla_georgia_close(nullptr);
    std::array<std::future<void>, 4> jobs;
    for (unsigned i = 0; i < jobs.size(); ++i) {
      Worker worker(valhalla_georgia_fork(parent.get(), &error), valhalla_georgia_close);
      check(worker && !error.code[0]);
      jobs[i] = std::async(std::launch::async, replay, std::move(worker), i);
    }
    parent.reset();
    for (auto& job : jobs)
      job.get();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
  return 0;
}
