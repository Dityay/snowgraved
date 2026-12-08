#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace snowgraved::config {

struct Section {
    std::string name;
    std::unordered_map<std::string, std::string> values;

    std::optional<std::string> get(const std::string& key) const;
    std::vector<int64_t> ints(const std::string& key) const;
    int64_t int_val(const std::string& key, int64_t def) const;
    std::vector<std::string> words(const std::string& key) const;
    std::vector<std::string> plus_words(const std::string& key) const;
};

struct ThermalConfig {
    std::vector<Section> sections;
};

struct DeviceConfig {
    std::string name;
    std::optional<std::string> cooling_name;
    std::optional<std::string> path;
    int64_t def_target = 0;
    bool select_higher = true;
};

ThermalConfig parse_thermal(const std::string& text);
std::vector<std::pair<int64_t, std::string>> parse_thermal_map(const std::string& text);
std::vector<std::pair<std::string, std::string>> parse_region_map(const std::string& text);
std::vector<DeviceConfig> parse_devices(const std::string& text);

bool load_text(const std::string& path, std::string& out, std::string& err);

}  // namespace snowgraved::config
