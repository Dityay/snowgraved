#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "config.h"

namespace snowgraved::devices {

bool is_cpu_name(const std::string& name);
bool is_hotplug_cpu_name(const std::string& name);

struct Device {
    std::optional<std::string> path;
    std::vector<int64_t> levels;
    int64_t def_target = 0;
    bool select_higher = true;
    bool invert_online = false;  // hotplug_cpuN via sysfs cpuN/online (target!=0 -> "0", 0 -> "1")
    std::optional<int64_t> limit;
    std::optional<int64_t> last;
    std::optional<int64_t> last_applied;
    std::optional<std::string> write_name;
    std::unordered_map<uint32_t, int64_t> requests;
    std::mutex mu;
};

class DeviceStore {
public:
    static std::shared_ptr<DeviceStore> create(const std::string& root,
                                               const std::vector<config::DeviceConfig>& configs);
    ~DeviceStore();

    void ensure(const std::string& root, const std::string& name);
    void reset_unused_from(const DeviceStore& old,
                           const std::unordered_set<std::string>& active_devices,
                           bool dry_run);

    bool contains(const std::string& name) const;
    int64_t default_target(const std::string& name) const;
    std::vector<int64_t> levels(const std::string& name) const;

    bool set_target(const std::string& name, int64_t target, bool dry_run,
                    int64_t& effective_out, std::string& err);
    bool set_target_for(uint32_t requester, const std::string& name, int64_t target,
                        bool dry_run, int64_t& effective_out, std::string& err);

    std::optional<int64_t> last(const std::string& name) const;
    int64_t read_target(const std::string& name);
    std::optional<int64_t> read_sysfs_i64(const std::string& rel_path);

private:
    explicit DeviceStore(std::string root) : root_(std::move(root)) {}

    int64_t apply_battery_scale(const std::string& name, int64_t target);
    std::optional<int64_t> read_cached_i64(const std::string& path);
    std::optional<int64_t> read_cached_last_i64(const std::string& path);
    int get_or_open_ro_fd(const std::string& path);

    std::string root_;
    std::unordered_map<std::string, std::shared_ptr<Device>> devices_;

    std::mutex sysfs_mu_;
    std::unordered_map<std::string, int> sysfs_fds_;
    std::unordered_map<std::string, std::shared_ptr<std::mutex>> sysfs_locks_;
};

}  // namespace snowgraved::devices
