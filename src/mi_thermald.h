#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "sysfs.h"

namespace snowgraved::mi_thermald {

struct Options {
    std::string config_dir;
    std::optional<std::string> config;
    std::optional<std::string> map;
    std::optional<std::string> region_map;
    std::string devices;
    std::string sysfs_root;
    bool dry_run = false;
    bool once = false;
    bool verbose = false;
    std::shared_ptr<sysfs::RawCache> raw_cache;
    std::function<void(const std::array<int32_t, 6>&)> on_skin_thresholds;

    static Options from_env();
};

class Engine {
public:
    Engine() = default;
    ~Engine();
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    static std::unique_ptr<Engine> start(Options args, std::string& err);
    void stop();

private:
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

// Helpers shared with idle_fps and host tests.
int open_settings_inotify(const std::string& dir);
bool drain_inotify(int fd);
std::optional<std::string> abx_setting_value(const std::vector<uint8_t>& data,
                                             const std::string& key);
std::optional<std::string> mmkv_string_value(const std::vector<uint8_t>& data,
                                             const std::string& key);
std::optional<int> parse_oplus_game_perf_mode(const std::string& json);

// Parses a `persist.vendor.snowgraved.sconfig.*` override. Accepts decimal
// 0..0x800 with optional surrounding whitespace; anything else yields nullopt.
std::optional<int64_t> parse_sconfig_override(const std::optional<std::string>& raw);

}  // namespace snowgraved::mi_thermald
