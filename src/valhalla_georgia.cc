#include <valhalla/georgia/router.h>

#ifdef GEORGIA_WITH_TILES
#include <valhalla/midgard/logging.h>
#include <valhalla/tyr/actor.h>

#include <boost/property_tree/json_parser.hpp>
#endif

#ifdef GEORGIA_OPENSSL
#include <openssl/evp.h>
#endif

#include <array>
#include <chrono>
#include <fstream>
#include <iostream>
#include <limits>
#include <string_view>

using namespace valhalla::georgia;
namespace {
std::string read_file(const char* path, bool traffic = false) {
  const auto* reason = traffic ? "invalid_traffic" : "invalid_survey";
  std::ifstream file(path, std::ios::binary | std::ios::ate);
  auto n = file.tellg();
  if (n <= 0 || n > ((traffic ? 64 : 256) << 20))
    throw Error(reason);
  std::string data(static_cast<size_t>(n), '\0');
  file.seekg(0);
  if (!file.read(data.data(), n))
    throw Error(reason);
  return data;
}

std::function<bool(std::string_view)> verifier(std::string_view expected) {
  if (expected.size() != 64 ||
      expected.find_first_not_of("0123456789abcdef") != std::string_view::npos)
    throw Error("bad_digest");
#ifdef GEORGIA_OPENSSL
  return [expected](std::string_view bytes) {
    std::array<unsigned char, 32> hash{};
    unsigned size = 0;
    if (EVP_Digest(bytes.data(), bytes.size(), hash.data(), &size, EVP_sha256(), nullptr) != 1 ||
        size != hash.size())
      return false;
    constexpr std::string_view hex = "0123456789abcdef";
    for (size_t i = 0; i < hash.size(); ++i)
      if (hex[hash[i] >> 4] != expected[i * 2] || hex[hash[i] & 15] != expected[i * 2 + 1])
        return false;
    return true;
  };
#else
  throw Error("digest_unavailable");
#endif
}

Router open_router(std::string_view json, const Settings& settings, const char* tiles) {
  if (!tiles)
    return Router(json, settings);
#ifdef GEORGIA_WITH_TILES
  boost::property_tree::ptree config;
  boost::property_tree::read_json(tiles, config);
  config.put("logging.type", "");
  valhalla::midgard::logging::ConfigureFromPtree(config);
  if (!config.get<std::string>("mjolnir.tile_url", "").empty())
    throw Error("remote_tiles_disabled");
  valhalla::tyr::actor_t actor(config, true);
  return actor.georgia_router(json, settings);
#else
  throw Error("native_tiles_unavailable");
#endif
}

int run(int argc, char** argv) {
  Permissions permissions{};
  Settings settings{};
  const char* tiles = nullptr;
  const char* traffic = nullptr;
  auto& release = settings.traffic_release;
  bool once = false;
  bool stats = false, check = false, manifest = false, prepare = false;
  if (argc < 2)
    throw Error("missing_survey");
  for (int i = 1; i < argc - 1; ++i) {
    std::string_view arg(argv[i]);
    if (arg == "--allow-synthetic")
      settings.allow_synthetic = true;
    else if (arg == "--taxi-through")
      permissions.taxi_through = true;
    else if (arg == "--two-wheels")
      permissions.two_wheels = true;
    else if (arg == "--generation" && i + 1 < argc - 1)
      settings.generation = argv[++i];
    else if (arg == "--tiles" && i + 1 < argc - 1)
      tiles = argv[++i];
    else if (arg == "--traffic" && !traffic && i + 1 < argc - 1)
      traffic = argv[++i];
    else if (arg == "--traffic-layout" && release.layout.empty() && i + 1 < argc - 1)
      release.layout = argv[++i];
    else if (arg == "--traffic-source-sha256" && release.source_sha256.empty() && i + 1 < argc - 1)
      release.source_sha256 = argv[++i];
    else if (arg == "--package-sha256" && !settings.verify_package && i + 1 < argc - 1) {
      release.package_sha256 = argv[++i];
      settings.verify_package = verifier(release.package_sha256);
    } else if (arg == "--tile-manifest")
      manifest = true;
    else if (arg == "--check")
      check = true;
    else if (arg == "--prepare-once")
      once = true;
    else if (arg == "--prepare")
      prepare = true;
    else if (arg == "--stats")
      stats = true;
    else
      throw Error("bad_option");
  }
  if (traffic &&
      (!settings.verify_package || release.layout.empty() || release.source_sha256.empty()))
    throw Error("traffic_release_required");
  if (!traffic && (!release.layout.empty() || !release.source_sha256.empty()))
    throw Error("bad_option");
  auto router = open_router(read_file(argv[argc - 1]), settings, tiles);
  if (traffic)
    router.set_traffic(read_file(traffic, true));
  if (manifest) {
    if (!tiles)
      throw Error("native_tiles_required");
    std::cout << router.tile_manifest() << '\n';
    return 0;
  }
  if (check)
    return 0;
  std::array<char, (64 << 10) + 2> buf;
  while (true) {
    std::cin.getline(buf.data(), buf.size());
    auto n = std::cin.gcount();
    if (!n && std::cin.eof())
      break;
    if (std::cin.bad())
      return 1;
    if (std::cin.fail()) {
      std::cin.clear();
      std::cin.ignore(std::numeric_limits<std::streamsize>::max(), '\n');
      std::cout << "{\"error\":\"invalid_request\"}" << std::endl;
      continue;
    }
    if (!std::cin.eof())
      --n;
    try {
      std::string_view request(buf.data(), n);
      if (prepare || once) {
        router.prepare(request, permissions);
        once = false;
      }
      using namespace std::chrono;
      auto start = stats ? steady_clock::now() : steady_clock::time_point{};
      auto reply = router.route(request, permissions);
      auto elapsed = stats ? steady_clock::now() - start : steady_clock::duration{};
      std::cout << reply << std::endl;
      if (stats) {
        const auto& s = router.stats();
        std::cerr << "settled=" << s.settled << " reused=" << s.reused_destination
                  << " core=" << s.core_searches << " maintenance=" << s.maintenance
                  << " overlay=" << s.overlay << " repair=" << s.repaired << " indexed=" << s.indexed
                  << " ns=" << duration_cast<nanoseconds>(elapsed).count()
                  << " scratch=" << s.peak_scratch_bytes << " scheduled=" << s.scheduled_search
                  << '\n';
      }
    } catch (const Error& e) { std::cout << "{\"error\":\"" << e.what() << "\"}" << std::endl; }
  }
  return 0;
}
} // namespace

int main(int argc, char** argv) {
  try {
    std::ios::sync_with_stdio(false);
    return run(argc, argv);
  } catch (const Error& e) { std::cerr << e.what() << '\n'; } catch (const std::exception&) {
    std::cerr << "router_failed\n";
  }
  return 1;
}
