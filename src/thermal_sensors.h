#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "config.h"
#include "sysfs.h"

namespace snowgraved::thermal_sensors {

std::string resolve_path(const std::string& root, const std::string& path);

struct SensorDef {
    enum class Kind { Generic, Simulated, Virtual };
    Kind kind = Kind::Generic;
    std::string path;
    std::vector<std::pair<std::string, int64_t>> members;
    int64_t weight_sum = 1;
    int64_t compensation = 0;
};

class SensorStore {
public:
    static std::shared_ptr<SensorStore> create(
        const std::string& root,
        const config::ThermalConfig& config,
        std::shared_ptr<sysfs::RawCache> raw_cache,
        const std::vector<config::Section>& base_sections = {});

    ~SensorStore();

    bool read(const std::string& name, int64_t& out, std::string& err);
    void copy_state_from(const SensorStore& old);
    std::pair<int64_t, int64_t> history(const std::string& name) const;
    bool contains(const std::string& name);
    std::vector<std::string> names() const;

    // Exposed for unit testing late-zone rescanning.
    void reset_rescan_timer_for_test();

private:
    struct SensorHistory {
        int64_t current = 0;
        int64_t last = 0;
        int64_t last2 = 0;
    };

    struct VirtualCache {
        int64_t value = 0;
        std::chrono::steady_clock::time_point at;
    };

    SensorStore(std::string root, std::shared_ptr<sysfs::RawCache> raw_cache)
        : root_(std::move(root)), raw_cache_(std::move(raw_cache)) {}

    void apply_section(const config::Section& section);
    void rescan_zones_if_needed();
    std::optional<SensorDef> get_def(const std::string& name);
    bool read_inner(const std::string& name, size_t depth, bool bypass_cache,
                    int64_t& out, std::string& err);
    std::optional<int64_t> cached_virtual(const std::string& name);
    void record_history(const std::string& name, int64_t value);
    bool read_file_uncached(const std::string& name, const std::string& path,
                            int64_t& out, std::string& err);
    int64_t read_board_comp();

    std::string root_;
    std::shared_ptr<sysfs::RawCache> raw_cache_;

    mutable std::mutex defs_mu_;
    std::unordered_map<std::string, SensorDef> defs_;

    std::mutex files_mu_;
    std::unordered_map<std::string, std::shared_ptr<std::mutex>> file_locks_;
    std::unordered_map<std::string, int> file_fds_;

    std::mutex rescan_mu_;
    std::optional<std::chrono::steady_clock::time_point> last_rescan_;

    std::mutex board_comp_mu_;
    int board_comp_fd_ = -1;

    mutable std::mutex history_mu_;
    std::unordered_map<std::string, SensorHistory> history_;

    std::mutex virtual_lock_;
    std::mutex virtual_cache_mu_;
    std::unordered_map<std::string, VirtualCache> virtual_cache_;
};

}  // namespace snowgraved::thermal_sensors
