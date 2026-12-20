#include <valhalla/midgard/logging.h>
#include <valhalla/tyr/actor.h>

#include <boost/property_tree/json_parser.hpp>

#include <chrono>
#include <fstream>
#include <iostream>

namespace {
template <class Route, class Receipt> void serve(Route route, Receipt receipt) {
  std::string request;
  while (std::getline(std::cin, request)) {
    using namespace std::chrono;
    auto begin = steady_clock::now();
    auto result = route(request);
    auto duration = duration_cast<nanoseconds>(steady_clock::now() - begin);
    std::cout << duration.count() << ' ';
    receipt();
    std::cout << result << std::endl;
  }
}
} // namespace

int main(int argc, [[maybe_unused]] char** argv) {
  try {
    using namespace std::chrono;
    auto start = steady_clock::now();
    boost::property_tree::ptree config;
    boost::property_tree::read_json("valhalla.json", config);
    valhalla::midgard::logging::ConfigureFromPtree(config);
    valhalla::tyr::actor_t actor(config, true);
#ifdef GEORGIA_CANDIDATE
    if (argc == 2 || argc == 3) {
      std::ifstream f(argv[1]);
      std::string survey(std::istreambuf_iterator<char>(f), {});
      auto router = actor.georgia_router(survey, {"benchmark-v1", true});
      std::cout << duration_cast<microseconds>(steady_clock::now() - start).count() << std::endl;
      if (argc == 3) {
        if (std::string_view(argv[2]) != "--prepare")
          return 1;
        std::string seed;
        if (!std::getline(std::cin, seed))
          return 1;
        start = steady_clock::now();
        router.prepare(seed);
        std::cout << duration_cast<microseconds>(steady_clock::now() - start).count() << std::endl;
      }
      serve([&](const std::string& request) { return router.route(request); },
            [&] {
              const auto& stats = router.stats();
              std::cout << stats.indexed << ' ' << stats.reused_destination << ' '
                        << stats.maintenance << ' ' << stats.settled << ' ' << stats.core_searches
                        << ' ';
            });
      return 0;
    }
#endif
    if (argc != 1)
      return 1;
    std::cout << duration_cast<microseconds>(steady_clock::now() - start).count() << std::endl;
    serve([&](const std::string& request) { return actor.route(request); }, [] {});
  } catch (const std::exception&) {
    std::cerr << "comparison failed\n";
    return 1;
  }
  return 0;
}
