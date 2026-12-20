#include "baldr/graphtileheader.h"
#include "mjolnir/util.h"

#include <filesystem>
#include <fstream>
#include <stdexcept>

namespace valhalla::mjolnir {

namespace {
// read a tile's header, let the callback mutate it, write it back
template <typename Fn> void update_tile_header(const std::filesystem::path& p, const Fn& mutate) {
  std::fstream file(p, std::ios::in | std::ios::out | std::ios::binary);
  if (!file.is_open()) {
    throw std::runtime_error("Failed to open file " + p.string());
  }
  baldr::GraphTileHeader header;
  file.read(reinterpret_cast<char*>(&header), sizeof(baldr::GraphTileHeader));
  mutate(header);
  file.seekp(0);
  file.write(reinterpret_cast<const char*>(&header), sizeof(baldr::GraphTileHeader));
  if (!file) {
    throw std::runtime_error("Failed to write to file " + p.string());
  }
}

// run a callback for every .gph tile under tile_dir
template <typename Fn> void for_each_tile(const std::string& tile_dir, const Fn& fn) {
  for (std::filesystem::recursive_directory_iterator it(tile_dir), end; it != end; ++it) {
    if (it->is_regular_file() && it->path().extension() == ".gph") {
      fn(it->path());
    }
  }
}
} // namespace

uint16_t compute_tileset_build_id(const std::string& tile_dir) {
  // sum the per-tile data hashes already stored in each header's low bits, no re-hashing needed.
  // addition is order independent, so the build id doesn't depend on the walk
  uint64_t build_id_acc = 0;
  for_each_tile(tile_dir, [&](const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    baldr::GraphTileHeader header;
    in.read(reinterpret_cast<char*>(&header), sizeof(baldr::GraphTileHeader));
    build_id_acc += header.tile_checksum();
  });

  // fold to 16 bits (enough for URL based deployments)
  return build_id_acc ^ (build_id_acc >> 16) ^ (build_id_acc >> 32) ^ (build_id_acc >> 48);
}

void set_tileset_build_id(const std::string& tile_dir) {
  // stamp the computed build id into every tile's high bits
  const uint64_t build_id_bits = static_cast<uint64_t>(compute_tileset_build_id(tile_dir))
                                 << baldr::kTileHashBits;
  for_each_tile(tile_dir, [&](const std::filesystem::path& p) {
    update_tile_header(p, [&](baldr::GraphTileHeader& h) {
      h.set_raw_checksum(h.tile_checksum() | build_id_bits);
    });
  });
}
} // namespace valhalla::mjolnir
