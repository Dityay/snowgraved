#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <sys/prctl.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "hal.h"
#include "idle_fps.h"
#include "log.h"
#include "mi_thermald.h"
#include "sensors.h"
#include "sysfs.h"

namespace {

std::atomic<bool> g_shutdown{false};
constexpr uint64_t kTickMs = 1000;

void on_signal(int /*sig*/) {
    g_shutdown.store(true, std::memory_order_seq_cst);
}

void binder_thread(std::shared_ptr<snowgraved::hal::SharedState> shared) {
    ABinderProcess_setThreadPoolMaxThreadCount(4);

    auto service = ndk::SharedRefBase::make<snowgraved::hal::ThermalServiceImpl>(shared);
    ndk::SpAIBinder binder = service->asBinder();

    int attempt = 0;
    while (true) {
        binder_status_t st =
            AServiceManager_addService(binder.get(), snowgraved::hal::kInstanceName);
        if (st == STATUS_OK) {
            snowgraved::klog("IThermal/default registered");
            break;
        }
        ++attempt;
        if (attempt % 5 == 1) {
            snowgraved::klog("waiting for IThermal/default slot: status=" +
                               std::to_string(static_cast<int>(st)));
        }
        if (g_shutdown.load(std::memory_order_seq_cst) || attempt > 150) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::seconds(2));
    }

    ABinderProcess_joinThreadPool();
}

class PublishCache {
public:
    explicit PublishCache(std::shared_ptr<snowgraved::sysfs::RawCache> raw_cache)
        : raw_cache_(std::move(raw_cache)) {
        cooling_.reserve(6);
        cooling_.push_back(CdevEntry{"cpufreq-cpu0", "cpufreq-cpu0", "cpu-cluster0",
                                     open_cdev("cpufreq-cpu0", "cpu-cluster0")});
        cooling_.push_back(CdevEntry{"cpufreq-cpu4", "cpufreq-cpu4", "cpu-cluster1",
                                     open_cdev("cpufreq-cpu4", "cpu-cluster1")});
        cooling_.push_back(CdevEntry{"gpu", "gpu", nullptr, open_cdev("gpu", nullptr)});
        cooling_.push_back(CdevEntry{"battery", "battery", nullptr, open_cdev("battery", nullptr)});
        cooling_.push_back(CdevEntry{"panel0-backlight", "panel0-backlight", nullptr,
                                     open_cdev("panel0-backlight", nullptr)});
        cooling_.push_back(CdevEntry{"cdsp_hw", "cdsp_hw", nullptr, open_cdev("cdsp_hw", nullptr)});
    }

    std::optional<float> read_zone(const char* zone) {
        auto it = zones_.find(zone);
        if (it != zones_.end()) {
            if (!it->second) return std::nullopt;
            auto v = it->second->read_i32_cached(raw_cache_.get());
            return v ? std::optional<float>(static_cast<float>(*v)) : std::nullopt;
        }
        std::optional<snowgraved::sysfs::SysfsNode> node;
        if (auto p = snowgraved::sysfs::find_zone_by_type(zone)) {
            node = snowgraved::sysfs::SysfsNode::open(*p);
        }
        std::optional<float> val;
        if (node) {
            if (auto v = node->read_i32_cached(raw_cache_.get())) {
                val = static_cast<float>(*v);
            }
        }
        zones_.emplace(zone, std::move(node));
        return val;
    }

    std::vector<std::pair<const char*, int64_t>> cooling_states() {
        bool any_missing = false;
        for (const auto& c : cooling_) {
            if (!c.node) {
                any_missing = true;
                break;
            }
        }
        auto now = std::chrono::steady_clock::now();
        if (any_missing && (!last_reprobe_ || (now - *last_reprobe_) >= std::chrono::seconds(5))) {
            last_reprobe_ = now;
            for (auto& c : cooling_) {
                if (!c.node) c.node = open_cdev(c.kind, c.fallback_kind);
            }
        }
        std::vector<std::pair<const char*, int64_t>> states;
        states.reserve(cooling_.size());
        for (auto& c : cooling_) {
            int64_t val = c.node ? static_cast<int64_t>(c.node->read_i32().value_or(0)) : 0;
            states.emplace_back(c.name, val);
        }
        return states;
    }

private:
    struct CdevEntry {
        const char* name;
        const char* kind;
        const char* fallback_kind;
        std::optional<snowgraved::sysfs::SysfsNode> node;
    };

    static std::optional<snowgraved::sysfs::SysfsNode> open_cdev(
        const char* kind, const char* fallback_kind) {
        auto p = snowgraved::sysfs::find_cdev_by_type(kind);
        if (!p && fallback_kind) p = snowgraved::sysfs::find_cdev_by_type(fallback_kind);
        if (!p) return std::nullopt;
        return snowgraved::sysfs::SysfsNode::open(*p);
    }

    std::shared_ptr<snowgraved::sysfs::RawCache> raw_cache_;
    std::unordered_map<std::string, std::optional<snowgraved::sysfs::SysfsNode>> zones_;
    std::vector<CdevEntry> cooling_;
    std::optional<std::chrono::steady_clock::time_point> last_reprobe_;
};

void publish(const std::shared_ptr<snowgraved::hal::SharedState>& shared,
             snowgraved::sensors::SensorSet& sensors_set,
             PublishCache& cache) {
    auto reading = sensors_set.read_all();
    snowgraved::hal::update_from_reading(
        shared, reading, [&cache](const char* z) { return cache.read_zone(z); });
    auto states = cache.cooling_states();
    snowgraved::hal::refresh_cooling_devices(shared, states);
}

}  // namespace

int main() {
    std::signal(SIGTERM, on_signal);
    std::signal(SIGINT, on_signal);
    ::prctl(PR_SET_NAME, snowgraved::kProcessName, 0, 0, 0);

    snowgraved::klog("snowgraved mi_thermald bridge starting");

    auto shared = snowgraved::hal::SharedState::create();
    std::thread(binder_thread, shared).detach();

    auto raw_cache = std::make_shared<snowgraved::sysfs::RawCache>();
    auto sensors_set = snowgraved::sensors::SensorSet::probe(raw_cache);
    sensors_set.log_missing();
    PublishCache publish_cache(raw_cache);

    auto opts = snowgraved::mi_thermald::Options::from_env();
    opts.raw_cache = raw_cache;
    opts.on_skin_thresholds = [shared](const std::array<int32_t, 6>& hot_mc) {
        snowgraved::hal::update_skin_thresholds(shared, hot_mc);
    };
    std::string err;
    auto mi_engine = snowgraved::mi_thermald::Engine::start(std::move(opts), err);
    if (mi_engine) {
        snowgraved::klog("mi_thermald engine started");
    } else {
        snowgraved::klog("mi_thermald engine failed: " + err);
    }

    snowgraved::idle_fps::spawn(g_shutdown);

    while (!g_shutdown.load(std::memory_order_seq_cst)) {
        publish(shared, sensors_set, publish_cache);
        std::this_thread::sleep_for(std::chrono::milliseconds(kTickMs));
    }

    if (mi_engine) mi_engine->stop();
    snowgraved::klog("shutting down");
    return 0;
}
