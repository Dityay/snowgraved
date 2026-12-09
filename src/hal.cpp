#include "hal.h"
#include "log.h"

#include <algorithm>
#include <cmath>
#include <mutex>
#include <unordered_set>

#include "log.h"

namespace snowgraved::hal {

using ::aidl::android::hardware::thermal::CoolingDevice;
using ::aidl::android::hardware::thermal::CoolingType;
using ::aidl::android::hardware::thermal::ICoolingDeviceChangedCallback;
using ::aidl::android::hardware::thermal::IThermalChangedCallback;
using ::aidl::android::hardware::thermal::Temperature;
using ::aidl::android::hardware::thermal::TemperatureThreshold;
using ::aidl::android::hardware::thermal::TemperatureType;
using ::aidl::android::hardware::thermal::ThrottlingSeverity;

namespace {

enum class SensorKind { Zone, VirtualSkin, BatteryPs, Socd, Ibat };

struct SensorSpec {
    const char* name;
    TemperatureType ty;
    SensorKind kind;
    const char* zone_primary;
    const char* zone_fallback;
    std::array<int32_t, 6> hot;
};

const std::array<int32_t, 6> kCpuHot = {70000, 80000, 90000, 98000, 105000, 115000};
const std::array<int32_t, 6> kGpuHot = {60000, 70000, 80000, 90000, 100000, 110000};
const std::array<int32_t, 6> kNpuHot = {65000, 75000, 85000, 95000, 105000, 115000};
const std::array<int32_t, 6> kBattHot = {43000, 45000, 48000, 50000, 52000, 55000};
const std::array<int32_t, 6> kSkinHot = {46000, 50000, 54000, 58000, 62000, 66000};
const std::array<int32_t, 6> kIbatHot = {4000, 5000, 6000, 7000, 8000, 9000};
const std::array<int32_t, 6> kUsbHot = {55000, 60000, 65000, 70000, 75000, 80000};

// Kunzite (parrot 4+4 big.LITTLE) live thermal zones from sysfs.
const std::vector<SensorSpec>& specs() {
    static const std::vector<SensorSpec> kSpecs = {
        {"CPU0", TemperatureType::CPU, SensorKind::Zone, "cpu-0-0", "cpu-0-0-0", kCpuHot},
        {"CPU1", TemperatureType::CPU, SensorKind::Zone, "cpu-0-1", "cpu-0-1-0", kCpuHot},
        {"CPU2", TemperatureType::CPU, SensorKind::Zone, "cpu-0-2", "cpu-0-2-0", kCpuHot},
        {"CPU3", TemperatureType::CPU, SensorKind::Zone, "cpu-0-3", "cpu-0-3-0", kCpuHot},
        {"CPU4", TemperatureType::CPU, SensorKind::Zone, "cpu-1-0", "cpu-1-0-0", kCpuHot},
        {"CPU5", TemperatureType::CPU, SensorKind::Zone, "cpu-1-1", "cpu-1-1-0", kCpuHot},
        {"CPU6", TemperatureType::CPU, SensorKind::Zone, "cpu-1-2", "cpu-1-2-0", kCpuHot},
        {"CPU7", TemperatureType::CPU, SensorKind::Zone, "cpu-1-3", "cpu-1-3-0", kCpuHot},
        {"GPU0", TemperatureType::GPU, SensorKind::Zone, "gpuss-0", "gpuss-0-usr", kGpuHot},
        {"GPU1", TemperatureType::GPU, SensorKind::Zone, "gpuss-1", "gpuss-1-usr", kGpuHot},
        {"nsp0", TemperatureType::NPU, SensorKind::Zone, "nspss-0", nullptr, kNpuHot},
        {"nsp1", TemperatureType::NPU, SensorKind::Zone, "nspss-1", nullptr, kNpuHot},
        {"nsp2", TemperatureType::NPU, SensorKind::Zone, "nspss-2", nullptr, kNpuHot},
        {"battery", TemperatureType::BATTERY, SensorKind::BatteryPs, nullptr, nullptr, kBattHot},
        {"skin", TemperatureType::SKIN, SensorKind::VirtualSkin, nullptr, nullptr, kSkinHot},
        {"shell_skin", TemperatureType::SKIN, SensorKind::VirtualSkin, nullptr, nullptr, kSkinHot},
        {"socd", TemperatureType::BCL_PERCENTAGE, SensorKind::Socd, nullptr, nullptr, kNpuHot},
        {"ibat", TemperatureType::BCL_CURRENT, SensorKind::Ibat, "pm7250b-ibat-lvl0", "pm7250b-ibat-lvl1", kIbatHot},
        {"usb", TemperatureType::USB_PORT, SensorKind::Zone, "usb", nullptr, kUsbHot},
    };
    return kSpecs;
}

std::mutex g_missing_mu;
std::unordered_set<std::string> g_missing_logged;

void log_missing_once(const char* name) {
    std::lock_guard<std::mutex> lock(g_missing_mu);
    if (g_missing_logged.insert(name).second) {
        klog(std::string("warning: thermal zone unavailable, reporting NaN: ") + name);
    }
}

ThrottlingSeverity compute_severity(int32_t value_mc, const std::array<int32_t, 6>& hot) {
    int32_t s = 0;
    for (size_t i = 0; i < hot.size(); ++i) {
        if (value_mc >= hot[i]) s = static_cast<int32_t>(i) + 1;
    }
    switch (s) {
        case 1: return ThrottlingSeverity::LIGHT;
        case 2: return ThrottlingSeverity::MODERATE;
        case 3: return ThrottlingSeverity::SEVERE;
        case 4: return ThrottlingSeverity::CRITICAL;
        case 5: return ThrottlingSeverity::EMERGENCY;
        case 6: return ThrottlingSeverity::SHUTDOWN;
        default: return ThrottlingSeverity::NONE;
    }
}

std::vector<Temperature> build_temperatures() {
    std::vector<Temperature> out;
    out.reserve(specs().size());
    for (const auto& sp : specs()) {
        Temperature t;
        t.type = sp.ty;
        t.name = sp.name;
        t.value = 0.0f;
        t.throttlingStatus = ThrottlingSeverity::NONE;
        out.push_back(std::move(t));
    }
    return out;
}

std::vector<TemperatureThreshold> build_thresholds() {
    std::vector<TemperatureThreshold> out;
    out.reserve(specs().size());
    for (const auto& sp : specs()) {
        TemperatureThreshold th;
        th.type = sp.ty;
        th.name = sp.name;
        // AIDL requires one entry per ThrottlingSeverity value (NONE..SHUTDOWN).
        // Index 0 is NONE and has no threshold, so it stays NaN.
        th.hotThrottlingThresholds.reserve(7);
        th.hotThrottlingThresholds.push_back(NAN);
        for (int32_t v : sp.hot) {
            th.hotThrottlingThresholds.push_back(static_cast<float>(v) / 1000.0f);
        }
        out.push_back(std::move(th));
    }
    return out;
}

std::vector<CoolingDevice> build_cooling_devices() {
    auto make = [](CoolingType t, const char* name) {
        CoolingDevice c;
        c.type = t;
        c.name = name;
        c.value = 0;
        return c;
    };
    return {
        make(CoolingType::CPU, "cpufreq-cpu0"),
        make(CoolingType::CPU, "cpufreq-cpu4"),
        make(CoolingType::GPU, "gpu"),
        make(CoolingType::BATTERY, "battery"),
        make(CoolingType::DISPLAY, "panel0-backlight"),
        make(CoolingType::NPU, "cdsp_hw"),
    };
}

}  // namespace

std::shared_ptr<SharedState> SharedState::create() {
    auto s = std::make_shared<SharedState>();
    s->thresholds = build_thresholds();
    s->cooling_devices = build_cooling_devices();
    return s;
}

void update_from_reading(
    const std::shared_ptr<SharedState>& shared,
    const sensors::Reading& r,
    const std::function<std::optional<float>(const char*)>& zone_reader) {
    const auto& sp_list = specs();
    bool changed = false;

    std::array<int32_t, 6> skin_hot;
    {
        std::shared_lock<std::shared_mutex> tlock(shared->thresholds_mu);
        skin_hot = shared->skin_hot_mc;
    }

    {
        std::unique_lock<std::shared_mutex> lock(shared->temps_mu);
        if (shared->temperatures.size() != sp_list.size()) {
            shared->temperatures = build_temperatures();
            changed = true;
        }

        for (size_t i = 0; i < sp_list.size(); ++i) {
            const auto& sp = sp_list[i];
            auto& temp = shared->temperatures[i];
            int32_t raw_mc = 0;
            float value_f = NAN;
            bool valid = true;

            switch (sp.kind) {
                case SensorKind::Zone: {
                    std::optional<float> v;
                    if (sp.zone_primary) v = zone_reader(sp.zone_primary);
                    if (!v && sp.zone_fallback) v = zone_reader(sp.zone_fallback);
                    if (!v) {
                        // Some kunzite zones (cpu-1-*, gpuss-*) return ETIMEDOUT.
                        // Faking 25 C here invents tens of degrees of headroom for
                        // a sensor that is actually unreadable.
                        log_missing_once(sp.name);
                        valid = false;
                        break;
                    }
                    raw_mc = static_cast<int32_t>(*v);
                    value_f = *v / 1000.0f;
                    break;
                }
                case SensorKind::VirtualSkin:
                    raw_mc = r.virtual_temp;
                    value_f = static_cast<float>(r.virtual_temp) / 1000.0f;
                    break;
                case SensorKind::BatteryPs:
                    raw_mc = r.battery_temp;
                    value_f = static_cast<float>(r.battery_temp) / 1000.0f;
                    break;
                case SensorKind::Socd: {
                    int32_t v = static_cast<int32_t>(zone_reader("socd").value_or(25000.0f));
                    raw_mc = (v > 1000) ? v : (v * 1000);
                    value_f = static_cast<float>(raw_mc) / 1000.0f;
                    break;
                }
                case SensorKind::Ibat: {
                    std::optional<float> v;
                    if (sp.zone_primary) v = zone_reader(sp.zone_primary);
                    if (!v && sp.zone_fallback) v = zone_reader(sp.zone_fallback);
                    int32_t ma = static_cast<int32_t>(std::abs(v.value_or(0.0f)));
                    raw_mc = ma;
                    value_f = static_cast<float>(ma) / 1000.0f;
                    break;
                }
            }

            ThrottlingSeverity sev =
                valid ? compute_severity(raw_mc, (sp.kind == SensorKind::VirtualSkin) ? skin_hot : sp.hot)
                      : ThrottlingSeverity::NONE;
            if (temp.throttlingStatus != sev) {
                changed = true;
                klog_debug("hal throttle: " + temp.name + " " + std::to_string(value_f) +
                           "C sev=" + std::to_string(static_cast<int>(temp.throttlingStatus)) +
                           "->" + std::to_string(static_cast<int>(sev)));
            }
            temp.value = value_f;
            temp.throttlingStatus = sev;
        }
    }

    if (!changed) return;

    std::vector<Temperature> snapshot;
    {
        std::shared_lock<std::shared_mutex> lock(shared->temps_mu);
        snapshot = shared->temperatures;
    }

    std::lock_guard<std::mutex> lock(shared->temp_cbs_mu);
    auto& cbs = shared->temp_callbacks;
    cbs.erase(std::remove_if(cbs.begin(), cbs.end(),
                             [&](const SharedState::TempCallbackEntry& entry) {
                                 for (const auto& t : snapshot) {
                                     if (entry.filter && *entry.filter != t.type) continue;
                                     if (!entry.cb->notifyThrottling(t).isOk()) {
                                         return true;
                                     }
                                 }
                                 return false;
                             }),
              cbs.end());
}

void refresh_cooling_devices(
    const std::shared_ptr<SharedState>& shared,
    const std::vector<std::pair<const char*, int64_t>>& states) {
    std::vector<CoolingDevice> changed_cdevs;
    {
        std::unique_lock<std::shared_mutex> lock(shared->cdevs_mu);
        for (const auto& [name, val] : states) {
            for (auto& c : shared->cooling_devices) {
                if (c.name == name) {
                    if (c.value != val) {
                        c.value = val;
                        changed_cdevs.push_back(c);
                    }
                    break;
                }
            }
        }
    }

    if (changed_cdevs.empty()) return;

    std::lock_guard<std::mutex> lock(shared->cdev_cbs_mu);
    auto& cbs = shared->cdev_callbacks;
    cbs.erase(std::remove_if(cbs.begin(), cbs.end(),
                             [&](const SharedState::CdevCallbackEntry& entry) {
                                 for (const auto& c : changed_cdevs) {
                                     if (entry.filter && *entry.filter != c.type) continue;
                                     if (!entry.cb->notifyCoolingDeviceChanged(c).isOk()) {
                                         return true;
                                     }
                                 }
                                 return false;
                             }),
              cbs.end());
}

void update_skin_thresholds(
    const std::shared_ptr<SharedState>& shared,
    const std::array<int32_t, 6>& hot_mc) {
    if (!shared) return;
    std::vector<TemperatureThreshold> updated;
    {
        std::unique_lock<std::shared_mutex> lock(shared->thresholds_mu);
        if (shared->skin_hot_mc == hot_mc) return;
        shared->skin_hot_mc = hot_mc;
        for (auto& th : shared->thresholds) {
            if (th.type == TemperatureType::SKIN) {
                th.hotThrottlingThresholds.clear();
                for (int32_t v : hot_mc) {
                    th.hotThrottlingThresholds.push_back(static_cast<float>(v) / 1000.0f);
                }
                updated.push_back(th);
            }
        }
    }
    if (updated.empty()) return;

    std::lock_guard<std::mutex> lock(shared->temp_cbs_mu);
    auto& cbs = shared->temp_callbacks;
    cbs.erase(std::remove_if(cbs.begin(), cbs.end(),
                             [&](const SharedState::TempCallbackEntry& entry) {
                                 if (entry.filter && *entry.filter != TemperatureType::SKIN) {
                                     return false;
                                 }
                                 for (const auto& th : updated) {
                                     if (!entry.cb->notifyThresholdChanged(th).isOk()) {
                                         return true;
                                     }
                                 }
                                 return false;
                             }),
              cbs.end());
}

ndk::ScopedAStatus ThermalServiceImpl::getCoolingDevices(
    std::vector<CoolingDevice>* _aidl_return) {
    std::shared_lock<std::shared_mutex> lock(shared_->cdevs_mu);
    *_aidl_return = shared_->cooling_devices;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus ThermalServiceImpl::getCoolingDevicesWithType(
    CoolingType in_type,
    std::vector<CoolingDevice>* _aidl_return) {
    std::shared_lock<std::shared_mutex> lock(shared_->cdevs_mu);
    _aidl_return->clear();
    for (const auto& c : shared_->cooling_devices) {
        if (c.type == in_type) _aidl_return->push_back(c);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus ThermalServiceImpl::getTemperatures(
    std::vector<Temperature>* _aidl_return) {
    std::shared_lock<std::shared_mutex> lock(shared_->temps_mu);
    *_aidl_return = shared_->temperatures;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus ThermalServiceImpl::getTemperaturesWithType(
    TemperatureType in_type,
    std::vector<Temperature>* _aidl_return) {
    std::shared_lock<std::shared_mutex> lock(shared_->temps_mu);
    _aidl_return->clear();
    for (const auto& t : shared_->temperatures) {
        if (t.type == in_type) _aidl_return->push_back(t);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus ThermalServiceImpl::getTemperatureThresholds(
    std::vector<TemperatureThreshold>* _aidl_return) {
    std::shared_lock<std::shared_mutex> lock(shared_->thresholds_mu);
    *_aidl_return = shared_->thresholds;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus ThermalServiceImpl::getTemperatureThresholdsWithType(
    TemperatureType in_type,
    std::vector<TemperatureThreshold>* _aidl_return) {
    std::shared_lock<std::shared_mutex> lock(shared_->thresholds_mu);
    _aidl_return->clear();
    for (const auto& th : shared_->thresholds) {
        if (th.type == in_type) _aidl_return->push_back(th);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus ThermalServiceImpl::registerThermalChangedCallback(
    const std::shared_ptr<IThermalChangedCallback>& in_callback) {
    return registerThermalChangedCallbackWithType(in_callback, TemperatureType::UNKNOWN);
}

ndk::ScopedAStatus ThermalServiceImpl::registerThermalChangedCallbackWithType(
    const std::shared_ptr<IThermalChangedCallback>& in_callback,
    TemperatureType in_type) {
    if (!in_callback) {
        return ndk::ScopedAStatus::fromStatus(STATUS_BAD_VALUE);
    }
    std::lock_guard<std::mutex> lock(shared_->temp_cbs_mu);
    AIBinder* target = in_callback->asBinder().get();
    for (const auto& e : shared_->temp_callbacks) {
        if (e.cb->asBinder().get() == target) {
            return ndk::ScopedAStatus::fromStatus(STATUS_BAD_VALUE);
        }
    }
    std::optional<TemperatureType> filter;
    if (in_type != TemperatureType::UNKNOWN) filter = in_type;
    shared_->temp_callbacks.push_back(SharedState::TempCallbackEntry{in_callback, filter});
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus ThermalServiceImpl::unregisterThermalChangedCallback(
    const std::shared_ptr<IThermalChangedCallback>& in_callback) {
    if (!in_callback) return ndk::ScopedAStatus::ok();
    std::lock_guard<std::mutex> lock(shared_->temp_cbs_mu);
    AIBinder* target = in_callback->asBinder().get();
    auto& cbs = shared_->temp_callbacks;
    cbs.erase(std::remove_if(cbs.begin(), cbs.end(),
                             [target](const SharedState::TempCallbackEntry& e) {
                                 return e.cb->asBinder().get() == target;
                             }),
              cbs.end());
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus ThermalServiceImpl::registerCoolingDeviceChangedCallbackWithType(
    const std::shared_ptr<ICoolingDeviceChangedCallback>& in_callback,
    CoolingType in_type) {
    if (!in_callback) {
        return ndk::ScopedAStatus::fromStatus(STATUS_BAD_VALUE);
    }
    std::lock_guard<std::mutex> lock(shared_->cdev_cbs_mu);
    AIBinder* target = in_callback->asBinder().get();
    for (const auto& e : shared_->cdev_callbacks) {
        if (e.cb->asBinder().get() == target) {
            return ndk::ScopedAStatus::fromStatus(STATUS_BAD_VALUE);
        }
    }
    shared_->cdev_callbacks.push_back(SharedState::CdevCallbackEntry{in_callback, in_type});
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus ThermalServiceImpl::unregisterCoolingDeviceChangedCallback(
    const std::shared_ptr<ICoolingDeviceChangedCallback>& in_callback) {
    if (!in_callback) return ndk::ScopedAStatus::ok();
    std::lock_guard<std::mutex> lock(shared_->cdev_cbs_mu);
    AIBinder* target = in_callback->asBinder().get();
    auto& cbs = shared_->cdev_callbacks;
    cbs.erase(std::remove_if(cbs.begin(), cbs.end(),
                             [target](const SharedState::CdevCallbackEntry& e) {
                                 return e.cb->asBinder().get() == target;
                             }),
              cbs.end());
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus ThermalServiceImpl::forecastSkinTemperature(int32_t /*in_forecastSeconds*/,
                                                               float* _aidl_return) {
    std::shared_lock<std::shared_mutex> lock(shared_->temps_mu);
    for (const auto& t : shared_->temperatures) {
        if (t.name == "skin") {
            *_aidl_return = t.value;
            return ndk::ScopedAStatus::ok();
        }
    }
    *_aidl_return = NAN;
    return ndk::ScopedAStatus::ok();
}

}  // namespace snowgraved::hal
