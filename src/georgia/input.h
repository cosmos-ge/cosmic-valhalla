#ifndef VALHALLA_GEORGIA_INPUT_H_
#define VALHALLA_GEORGIA_INPUT_H_
#include "graph.h"

#include <rapidjson/document.h>

#include <algorithm>
#include <cmath>
#include <string_view>

namespace valhalla::georgia::detail {
using Json = rapidjson::Value;

struct Input {
  const char* code;
  void require(bool ok) const {
    if (!ok)
      throw Error(code);
  }

  rapidjson::Document read(std::string_view json, size_t limit) const {
    require(!json.empty() && json.size() <= limit && json.find('\0') == std::string_view::npos);
    rapidjson::Document doc;
    doc.Parse<rapidjson::kParseIterativeFlag | rapidjson::kParseValidateEncodingFlag |
              rapidjson::kParseFullPrecisionFlag>(json.data(), json.size());
    require(!doc.HasParseError());
    return doc;
  }

  void fields(const Json& j, std::initializer_list<std::string_view> keys) const {
    require(j.IsObject() && j.MemberCount() <= keys.size());
    uint64_t seen = 0;
    for (const auto& m : j.GetObject()) {
      auto name = std::string_view(m.name.GetString(), m.name.GetStringLength());
      auto it = std::find(keys.begin(), keys.end(), name);
      require(it != keys.end());
      uint64_t mask = uint64_t{1} << (it - keys.begin());
      require(!(seen & mask));
      seen |= mask;
    }
  }

  const Json& get(const Json& j, const char* key) const {
    require(j.IsObject() && j.HasMember(key));
    return j[key];
  }

  Json::ConstArray list(const Json& j, size_t low, size_t high) const {
    require(j.IsArray() && j.Size() >= low && j.Size() <= high);
    return j.GetArray();
  }

  std::string text(const Json& j, size_t limit = 128) const {
    require(j.IsString() && j.GetStringLength() && j.GetStringLength() <= limit);
    std::string s(j.GetString(), j.GetStringLength());
    require(std::none_of(s.begin(), s.end(), [](unsigned char c) { return c < 32 || c == 127; }));
    return s;
  }

  std::string id(const Json& j) const {
    std::string s = text(j, 80);
    require(
        s.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_:.") ==
        std::string::npos);
    return s;
  }

  uint64_t number(const Json& j, uint64_t low, uint64_t high) const {
    require(j.IsUint64() && j.GetUint64() >= low && j.GetUint64() <= high);
    return j.GetUint64();
  }

  uint32_t
  optional(const Json& j, const char* key, uint32_t low, uint32_t high, uint32_t fallback = 0) const {
    return j.HasMember(key) ? number(j[key], low, high) : fallback;
  }

  bool boolean(const Json& j, const char* key, bool fallback = false) const {
    if (!j.HasMember(key))
      return fallback;
    require(j[key].IsBool());
    return j[key].GetBool();
  }

  double real(const Json& j, double low, double high) const {
    require(j.IsNumber() && j.GetDouble() >= low && j.GetDouble() <= high);
    return j.GetDouble();
  }

  Point point(const Json& lon, const Json& lat) const {
    return {static_cast<int32_t>(std::lround(real(lon, -180, 180) * 1e6)),
            static_cast<int32_t>(std::lround(real(lat, -90, 90) * 1e6))};
  }

  int level(const Json& value) const {
    require(value.IsInt() && value.GetInt() >= -20 && value.GetInt() <= 20);
    return value.GetInt();
  }

  template <typename T, size_t N>
  T choice(const Json& j, const std::array<const char*, N>& values) const {
    auto s = text(j, 32);
    auto p = std::find(values.begin(), values.end(), s);
    require(p != values.end());
    return static_cast<T>(p - values.begin());
  }

  template <typename T, size_t N>
  uint16_t mask(const Json& j, const std::array<const char*, N>& values, size_t minimum = 1) const {
    uint16_t result = 0;
    for (const auto& v : list(j, minimum, N)) {
      auto flag = bit(choice<T>(v, values));
      require(!(result & flag));
      result |= flag;
    }
    return result;
  }

  Vehicle vehicle(const Json& j, bool required) const {
    fields(j, {"height_cm", "width_cm", "length_cm", "mass_kg", "axle_kg", "hazmat"});
    auto dimension = [&](const char* key, uint32_t upper) {
      if (required)
        get(j, key);
      return optional(j, key, 1, upper);
    };
    if (required)
      get(j, "hazmat");
    Vehicle v{dimension("height_cm", 1500),  dimension("width_cm", 1500),
              dimension("length_cm", 10000), dimension("mass_kg", 500000),
              dimension("axle_kg", 100000),  boolean(j, "hazmat", true)};
    require(!v.mass || v.axle <= v.mass);
    return v;
  }
};
} // namespace valhalla::georgia::detail
#endif
