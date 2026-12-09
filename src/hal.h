#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <utility>
#include <vector>

#include <aidl/android/hardware/thermal/BnThermal.h>
#include <aidl/android/hardware/thermal/CoolingDevice.h>
#include <aidl/android/hardware/thermal/CoolingType.h>
#include <aidl/android/hardware/thermal/ICoolingDeviceChangedCallback.h>
#include <aidl/android/hardware/thermal/IThermalChangedCallback.h>
#include <aidl/android/hardware/thermal/Temperature.h>
#include <aidl/android/hardware/thermal/TemperatureThreshold.h>
#include <aidl/android/hardware/thermal/TemperatureType.h>
#include <aidl/android/hardware/thermal/ThrottlingSeverity.h>

#include "sensors.h"

namespace snowgraved::hal {

inline constexpr const char* kInstanceName = "android.hardware.thermal.IThermal/default";

struct SharedState {
    struct TempCallbackEntry {
        std::shared_ptr<aidl::android::hardware::thermal::IThermalChangedCallback> cb;
        std::optional<aidl::android::hardware::thermal::TemperatureType> filter;
    };
    struct CdevCallbackEntry {
        std::shared_ptr<aidl::android::hardware::thermal::ICoolingDeviceChangedCallback> cb;
        std::optional<aidl::android::hardware::thermal::CoolingType> filter;
    };

    mutable std::shared_mutex temps_mu;
    std::vector<aidl::android::hardware::thermal::Temperature> temperatures;

    mutable std::shared_mutex thresholds_mu;
    std::array<int32_t, 6> skin_hot_mc = {46000, 50000, 54000, 58000, 62000, 66000};
    std::vector<aidl::android::hardware::thermal::TemperatureThreshold> thresholds;

    mutable std::shared_mutex cdevs_mu;
    std::vector<aidl::android::hardware::thermal::CoolingDevice> cooling_devices;

    std::mutex temp_cbs_mu;
    std::vector<TempCallbackEntry> temp_callbacks;

    std::mutex cdev_cbs_mu;
    std::vector<CdevCallbackEntry> cdev_callbacks;

    static std::shared_ptr<SharedState> create();
};

void update_from_reading(
    const std::shared_ptr<SharedState>& shared,
    const sensors::Reading& r,
    const std::function<std::optional<float>(const char*)>& zone_reader);

void refresh_cooling_devices(
    const std::shared_ptr<SharedState>& shared,
    const std::vector<std::pair<const char*, int64_t>>& states);

void update_skin_thresholds(
    const std::shared_ptr<SharedState>& shared,
    const std::array<int32_t, 6>& hot_mc);

class ThermalServiceImpl : public aidl::android::hardware::thermal::BnThermal {
public:
    explicit ThermalServiceImpl(std::shared_ptr<SharedState> shared)
        : shared_(std::move(shared)) {}

    ndk::ScopedAStatus getCoolingDevices(
        std::vector<aidl::android::hardware::thermal::CoolingDevice>* _aidl_return) override;

    ndk::ScopedAStatus getCoolingDevicesWithType(
        aidl::android::hardware::thermal::CoolingType in_type,
        std::vector<aidl::android::hardware::thermal::CoolingDevice>* _aidl_return) override;

    ndk::ScopedAStatus getTemperatures(
        std::vector<aidl::android::hardware::thermal::Temperature>* _aidl_return) override;

    ndk::ScopedAStatus getTemperaturesWithType(
        aidl::android::hardware::thermal::TemperatureType in_type,
        std::vector<aidl::android::hardware::thermal::Temperature>* _aidl_return) override;

    ndk::ScopedAStatus getTemperatureThresholds(
        std::vector<aidl::android::hardware::thermal::TemperatureThreshold>* _aidl_return) override;

    ndk::ScopedAStatus getTemperatureThresholdsWithType(
        aidl::android::hardware::thermal::TemperatureType in_type,
        std::vector<aidl::android::hardware::thermal::TemperatureThreshold>* _aidl_return) override;

    ndk::ScopedAStatus registerThermalChangedCallback(
        const std::shared_ptr<aidl::android::hardware::thermal::IThermalChangedCallback>& in_callback)
        override;

    ndk::ScopedAStatus registerThermalChangedCallbackWithType(
        const std::shared_ptr<aidl::android::hardware::thermal::IThermalChangedCallback>& in_callback,
        aidl::android::hardware::thermal::TemperatureType in_type) override;

    ndk::ScopedAStatus unregisterThermalChangedCallback(
        const std::shared_ptr<aidl::android::hardware::thermal::IThermalChangedCallback>& in_callback)
        override;

    ndk::ScopedAStatus registerCoolingDeviceChangedCallbackWithType(
        const std::shared_ptr<aidl::android::hardware::thermal::ICoolingDeviceChangedCallback>&
            in_callback,
        aidl::android::hardware::thermal::CoolingType in_type) override;

    ndk::ScopedAStatus unregisterCoolingDeviceChangedCallback(
        const std::shared_ptr<aidl::android::hardware::thermal::ICoolingDeviceChangedCallback>&
            in_callback) override;

    ndk::ScopedAStatus forecastSkinTemperature(int32_t in_forecastSeconds,
                                               float* _aidl_return) override;

private:
    std::shared_ptr<SharedState> shared_;
};

}  // namespace snowgraved::hal
