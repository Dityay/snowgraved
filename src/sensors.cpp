#include "sensors.h"

#include "log.h"

namespace snowgraved::sensors {

namespace {

constexpr auto kReprobeInterval = std::chrono::seconds(5);
constexpr const char* kBattTempPath = "/sys/class/power_supply/battery/temp";

std::optional<sysfs::SysfsNode> open_zone(const char* name) {
    auto p = sysfs::find_zone_by_type(name);
    if (!p) return std::nullopt;
    return sysfs::SysfsNode::open(*p);
}

}  // namespace

SensorSet SensorSet::probe(std::shared_ptr<sysfs::RawCache> cache) {
    SensorSet set(std::move(cache));
    set.charger_therm_ = open_zone("charger_therm");
    set.battery_ = open_zone("battery");
    set.quiet_therm_ = open_zone("quiet_therm");
    set.ap_therm_ = open_zone("ap_therm");
    set.pa1_therm_ = open_zone("pa1_therm");
    set.batt_temp_node_ = sysfs::SysfsNode::open(kBattTempPath);
    return set;
}

bool SensorSet::all_present() const {
    return charger_therm_.has_value() && battery_.has_value() &&
           quiet_therm_.has_value() && ap_therm_.has_value() &&
           pa1_therm_.has_value() && batt_temp_node_.has_value();
}

void SensorSet::reprobe_missing() {
    if (all_present()) return;
    auto now = std::chrono::steady_clock::now();
    if (last_reprobe_ && (now - *last_reprobe_) < kReprobeInterval) return;
    last_reprobe_ = now;

    if (!charger_therm_) charger_therm_ = open_zone("charger_therm");
    if (!battery_) {
        battery_ = open_zone("battery");
        if (battery_) klog("late-probed thermal zone: battery");
    }
    if (!quiet_therm_) quiet_therm_ = open_zone("quiet_therm");
    if (!ap_therm_) ap_therm_ = open_zone("ap_therm");
    if (!pa1_therm_) pa1_therm_ = open_zone("pa1_therm");
    if (!batt_temp_node_) {
        batt_temp_node_ = sysfs::SysfsNode::open(kBattTempPath);
        if (batt_temp_node_) klog("late-probed power_supply/battery/temp");
    }
}

std::optional<int32_t> SensorSet::read_opt(std::optional<sysfs::SysfsNode>& node) {
    if (!node) return std::nullopt;
    return node->read_i32_cached(cache_.get());
}

Reading SensorSet::read_all(const Weights& w) {
    reprobe_missing();

    std::optional<int32_t> batt_ps_mc;
    if (auto v = read_opt(batt_temp_node_)) {
        batt_ps_mc = (*v > -1000 && *v <= 1000) ? (*v * 100) : *v;
    }

    std::optional<int32_t> t_chg = read_opt(charger_therm_);
    std::optional<int32_t> t_batt = read_opt(battery_);
    std::optional<int32_t> t_quiet = read_opt(quiet_therm_);
    std::optional<int32_t> t_ap = read_opt(ap_therm_);
    std::optional<int32_t> t_pa1 = read_opt(pa1_therm_);

    int32_t battery_temp = batt_ps_mc.value_or(t_batt.value_or(25000));

    int32_t virtual_temp;
    if (t_chg && t_batt && t_quiet && t_ap && t_pa1) {
        int32_t divisor = (w.weight_sum == 0) ? 1 : w.weight_sum;
        int64_t weighted_sum = static_cast<int64_t>(w.charger_therm) * *t_chg +
                               static_cast<int64_t>(w.battery) * *t_batt +
                               static_cast<int64_t>(w.quiet_therm) * *t_quiet +
                               static_cast<int64_t>(w.ap_therm) * *t_ap +
                               static_cast<int64_t>(w.pa1_therm) * *t_pa1;
        virtual_temp = static_cast<int32_t>(weighted_sum / divisor) + w.compensation;
    } else {
        // Never fabricate 25 C for missing model inputs: that reports a far
        // cooler skin than reality and invents thermal headroom. Fall back to
        // the battery as a conservative body-temperature proxy instead.
        virtual_temp = battery_temp;
    }

    return Reading{virtual_temp, battery_temp};
}

void SensorSet::log_missing() {
    if (!all_present()) {
        klog("warning: some thermal zones missing; virtual skin falls back to battery proxy");
    }
}

}  // namespace snowgraved::sensors
