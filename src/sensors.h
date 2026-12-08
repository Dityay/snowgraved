#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>

#include "sysfs.h"

namespace snowgraved::sensors {

struct Reading {
    int32_t virtual_temp = 25000;
    int32_t battery_temp = 25000;
};

// Matches kunzite stock VIRTUAL-SENSOR in thermal-gl-normal.conf.
struct Weights {
    int32_t charger_therm = 136;
    int32_t battery = 852;
    int32_t quiet_therm = -470;
    int32_t ap_therm = -52;
    int32_t pa1_therm = 436;
    int32_t weight_sum = 1000;
    int32_t compensation = 3281;
};

class SensorSet {
public:
    static SensorSet probe(std::shared_ptr<sysfs::RawCache> cache);

    bool all_present() const;
    Reading read_all(const Weights& w = Weights{});
    void log_missing();

private:
    explicit SensorSet(std::shared_ptr<sysfs::RawCache> cache) : cache_(std::move(cache)) {}

    void reprobe_missing();
    std::optional<int32_t> read_opt(std::optional<sysfs::SysfsNode>& node);
    int32_t read_or(std::optional<sysfs::SysfsNode>& node, int32_t fallback);

    std::shared_ptr<sysfs::RawCache> cache_;
    std::optional<sysfs::SysfsNode> charger_therm_;
    std::optional<sysfs::SysfsNode> battery_;
    std::optional<sysfs::SysfsNode> quiet_therm_;
    std::optional<sysfs::SysfsNode> ap_therm_;
    std::optional<sysfs::SysfsNode> pa1_therm_;
    std::optional<sysfs::SysfsNode> batt_temp_node_;
    std::optional<std::chrono::steady_clock::time_point> last_reprobe_;
};

}  // namespace snowgraved::sensors
