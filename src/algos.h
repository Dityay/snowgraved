#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "config.h"
#include "devices.h"
#include "thermal_sensors.h"

namespace snowgraved::algos {

enum class AlgoKind { Monitor, Ss, Sic, Chrono };

struct Algo {
    std::string name;
    AlgoKind kind = AlgoKind::Monitor;
    std::string sensor;
    std::vector<std::string> devices;
    uint64_t polling_ms = 1000;
    std::vector<int64_t> trig;
    std::vector<int64_t> clr;
    std::vector<std::vector<int64_t>> targets;
    std::vector<int64_t> ks;
    std::vector<int64_t> ki;
    std::vector<int64_t> kc;
    std::vector<int64_t> max;
    std::vector<int64_t> min;
    int64_t proportion = 37;
    bool reverse = false;
    bool disable = false;

    static std::vector<Algo> from_config(const config::ThermalConfig& cfg);
    static std::optional<Algo> from_section(const config::Section& section);
    size_t count() const;
};

struct AlgoState {
    std::vector<bool> levels;
    std::vector<int64_t> last_levels;

    AlgoState(size_t count, size_t device_count)
        : levels(count, false), last_levels(device_count > 0 ? device_count : 1, 0) {}
};

struct EvalResult {
    int64_t temp = 0;
    int64_t level = -1;
    std::vector<std::pair<std::string, int64_t>> writes;
};

class WorkerGroup {
public:
    WorkerGroup() = default;
    ~WorkerGroup();
    WorkerGroup(const WorkerGroup&) = delete;
    WorkerGroup& operator=(const WorkerGroup&) = delete;
    WorkerGroup(WorkerGroup&&) = delete;
    WorkerGroup& operator=(WorkerGroup&&) = delete;

    static std::unique_ptr<WorkerGroup> start(
        std::vector<Algo> algos,
        std::shared_ptr<thermal_sensors::SensorStore> sensors,
        std::shared_ptr<devices::DeviceStore> devices,
        bool dry_run,
        bool verbose);

    void stop();

private:
    std::atomic<bool> stop_{false};
    std::mutex mu_;
    std::condition_variable cv_;
    std::vector<std::thread> threads_;
};

void run_once(const std::vector<Algo>& algos,
              thermal_sensors::SensorStore& sensors,
              devices::DeviceStore& devices,
              bool dry_run);

// Exposed for host unit testing.
std::vector<std::vector<int64_t>> parse_targets(const std::optional<std::string>& value);
int64_t monitor_level(const Algo& algo, std::vector<bool>& state, int64_t temp, size_t count);
int64_t threshold_level(const Algo& algo, int64_t temp, size_t count);
int64_t ss_target(int64_t target, int64_t def, const std::vector<int64_t>& levels, int64_t& last);
std::pair<std::vector<int64_t>, std::vector<int64_t>> sic_limits(
    const Algo& algo, size_t device_count, int64_t offset);
int64_t sic_output(int64_t target, int64_t temp, int64_t last_temp, int64_t last2_temp,
                   int64_t ks, int64_t ki, int64_t kc, int64_t current, int64_t max, int64_t min);

}  // namespace snowgraved::algos
