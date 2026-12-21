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
  check(router.stats().repaired && router.stats().peak_scratch_bytes > 0);
  // The only two reachable states are the start and the closed exit.
  check(router.stats().settled <= visits + 2);
  check(router.route(clear, grant) == expected);
}

void equal_estimates() {
  using namespace valhalla::georgia::detail;
  struct Label {
    Cost weight;
    Id slot = none;
  };
  std::array<Label, 3> labels;
  LaneQueue heap;
  const Cost estimate{100, order_limit};
  for (Id i = 0; i < labels.size(); ++i) {
    labels[i].weight = {10, 3 - i};
    heap.improve(labels, i, estimate);
  }
  labels[0].weight = {10, 0};
  heap.improve(labels, 0, estimate);
  for (Id id : {1u, 2u, 0u}) {
    check(std::get<3>(heap.pop(labels)) == id);
    check(labels[id].slot == none);
  }
  check(heap.empty());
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
  auto via = q;
  auto first = graph->find("feeder");
  via.locations.insert(via.locations.begin() + 1, {first, graph->roads[first].length() / 2});
  Stats visits{};
  Budget limited{budget.deadline, interrupt, SearchMemory{128}};
  try {
    tree.solve(*graph, via, limited, visits);
    check(false);
  } catch (const Error& error) { check(std::string_view(error.what()) == "search_limit"); }
  visits.settled = 500000;
  check(!tree.solve(*graph, via, budget, visits).steps.empty());
  check(visits.settled > 500000 && budget.memory.peak() > 128);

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

void traffic_replacement(valhalla_georgia_worker* parent) {
  valhalla_georgia_error error{};
  Worker worker(valhalla_georgia_fork(parent, &error), valhalla_georgia_close);
  check(worker != nullptr);
  constexpr auto grant = VALHALLA_GEORGIA_TAXI_THROUGH;
  check(valhalla_georgia_prepare(worker.get(), query, sizeof(query) - 1, grant, nullptr, nullptr,
                                 &error));
  std::string package(64, '1');
  auto snapshot = [&](unsigned age, const std::string& rows) {
    return R"({"version":1,"generation":"vake-fixture-v1","layout":"eyes1-0123456789abcdef","source_sha256":")" +
           std::string(64, '2') + R"(","package_sha256":")" + package + R"(","as_of_ms":)" +
           std::to_string(1767585600000LL - age) + "," + rows + "}";
  };
  auto publish = [&](const std::string& data, valhalla_georgia_cancelled cancel = nullptr) {
    return valhalla_georgia_set_traffic(worker.get(), data.data(), data.size(), cancel, nullptr,
                                        &error);
  };
  auto takes_lane = [&](valhalla_georgia_worker* who) {
    size_t size = 0;
    auto answer =
        valhalla_georgia_route(who, query, sizeof(query) - 1, grant, nullptr, nullptr, &size, &error);
    check(answer && size);
    return std::strstr(answer, R"("road":"bus-turn")") != nullptr;
  };
  auto clear = R"("closures":[],"penalties":[])";
  auto delay =
      R"("closures":[],"penalties":[{"road":"bus-turn","from":0,"to":1,"observed_ms":1767585599800,"penalty_ms":250000}])";
  auto closed = R"("closures":[{"road":"bus-turn","observed_ms":1767585599900}],"penalties":[])";
  auto reopened =
      R"("reopened":[{"road":"bus-turn","observed_ms":1767585600000}],"closures":[],"penalties":[])";
  check(takes_lane(worker.get()));
  check(publish(snapshot(200, delay)));
  for (int i = 0; i < 5; ++i)
    check(!takes_lane(worker.get()));
  Worker old(valhalla_georgia_fork(worker.get(), &error), valhalla_georgia_close);
  check(publish(snapshot(150, clear)));
  auto unsolicited =
      R"("reopened":[{"road":"bus-turn","observed_ms":1767585599875}],"closures":[],"penalties":[])";
  check(!publish(snapshot(125, unsolicited)) && std::strcmp(error.code, "invalid_traffic") == 0);
  check(takes_lane(worker.get()) && !takes_lane(old.get()));
  check(!publish(snapshot(200, delay)) && std::strcmp(error.code, "stale_traffic") == 0);
  check(!publish(snapshot(100, closed), [](void*) { return 1; }) &&
        std::strcmp(error.code, "cancelled") == 0);
  check(takes_lane(worker.get()));
  check(publish(snapshot(100, closed)));
  check(!takes_lane(worker.get()));
  check(!publish(snapshot(50, clear)) && std::strcmp(error.code, "unresolved_closure") == 0);
  check(!takes_lane(worker.get()));
  check(publish(snapshot(0, reopened)));
  check(takes_lane(worker.get()) && !takes_lane(old.get()));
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
    equal_estimates();
    closed_exit(survey);
    saturated_sweep(survey);
    std::string package(64, '1'), source(64, '2');
    valhalla_georgia_traffic_release pins{package.c_str(), source.c_str(), "eyes1-0123456789abcdef"};
    Worker traffic(valhalla_georgia_open_for_traffic(survey.data(), survey.size(), "vake-fixture-v1",
                                                     1, pinned, &survey, &pins, &error),
                   valhalla_georgia_close);
    check(traffic != nullptr);
    traffic_replacement(traffic.get());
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
