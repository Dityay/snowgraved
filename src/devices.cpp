#include "devices.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <sstream>

#include "log.h"
#include "sysfs.h"
#include "thermal_sensors.h"

namespace snowgraved::devices {

namespace {

constexpr const char* kCosmicChargingOverride = "/data/vendor/snowgraved/charging_override";
constexpr const char* kBatteryTempPath = "/sys/class/power_supply/battery/temp";
constexpr int32_t kBatterySafetyTempDecic = 445;  // 44.5 C

bool path_exists(const std::string& path) {
    struct stat st {};
    return ::stat(path.c_str(), &st) == 0;
}

std::string trim(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    return s.substr(start, end - start);
}

std::unordered_map<std::string, std::string> scan_cooling_devices(const std::string& root) {
    std::unordered_map<std::string, std::string> out;
    std::string thermal = thermal_sensors::resolve_path(root, "sys/class/thermal");
    DIR* dir = ::opendir(thermal.c_str());
    if (!dir) return out;
    struct dirent* ent;
    while ((ent = ::readdir(dir)) != nullptr) {
        if (std::strncmp(ent->d_name, "cooling_device", 14) != 0) continue;
        std::string cdir = thermal + "/" + ent->d_name;
        auto t = sysfs::read_text_file(cdir + "/type");
        if (!t) continue;
        std::string ctype = trim(*t);
        if (ctype.empty()) continue;
        if (out.find(ctype) == out.end()) {
            out[ctype] = cdir + "/cur_state";
        }
    }
    ::closedir(dir);
    return out;
}

std::vector<int64_t> read_cpu_levels(const std::string& root, const std::string& name) {
    std::string base = thermal_sensors::resolve_path(root, "sys/devices/system/cpu/" + name + "/cpufreq");
    std::vector<int64_t> levels;
    for (const char* file : {"scaling_available_frequencies", "scaling_boost_frequencies"}) {
        auto text = sysfs::read_text_file(base + "/" + file);
        if (!text) continue;
        std::istringstream iss(*text);
        int64_t v = 0;
        while (iss >> v) levels.push_back(v);
    }
    std::sort(levels.begin(), levels.end(), std::greater<int64_t>());
    return levels;
}

std::pair<std::optional<std::string>, std::optional<std::string>> resolve_device(
    const std::string& root,
    const config::DeviceConfig& cfg,
    const std::unordered_map<std::string, std::string>& cooling,
    bool& invert_online) {
    invert_online = false;
    if (cfg.path) {
        return {thermal_sensors::resolve_path(root, *cfg.path), std::nullopt};
    }
    if (is_cpu_name(cfg.name)) {
        std::string limits = thermal_sensors::resolve_path(root, "sys/class/thermal/thermal_message/cpu_limits");
        if (path_exists(limits)) {
            return {limits, cfg.name};
        }
        std::string max_freq = thermal_sensors::resolve_path(
            root, "sys/devices/system/cpu/" + cfg.name + "/cpufreq/scaling_max_freq");
        if (path_exists(max_freq)) {
            return {max_freq, std::nullopt};
        }
    }
    if (is_hotplug_cpu_name(cfg.name)) {
        auto it = cooling.find(cfg.name);
        if (it != cooling.end()) {
            return {it->second, std::nullopt};
        }
        std::string cpu_hotplug = "cpu-hotplug" + cfg.name.substr(11);  // "hotplug_cpu2" -> "cpu-hotplug2"
        auto hit = cooling.find(cpu_hotplug);
        if (hit != cooling.end()) {
            return {hit->second, std::nullopt};
        }
        std::string cpu_sub = cfg.name.substr(8);  // "hotplug_cpu1" -> "cpu1"
        std::string online = thermal_sensors::resolve_path(
            root, "sys/devices/system/cpu/" + cpu_sub + "/online");
        if (path_exists(online)) {
            invert_online = true;
            return {online, std::nullopt};
        }
    }
    if (cfg.name == "boost_limit") {
        auto it = cooling.find(cfg.name);
        if (it != cooling.end()) return {it->second, std::nullopt};
        std::string boost = thermal_sensors::resolve_path(root, "sys/class/thermal/thermal_message/boost");
        if (path_exists(boost)) return {boost, std::nullopt};
    }
    if (cfg.cooling_name) {
        auto it = cooling.find(*cfg.cooling_name);
        if (it != cooling.end()) return {it->second, std::nullopt};
    }
    auto it = cooling.find(cfg.name);
    if (it != cooling.end()) return {it->second, std::nullopt};
    return {std::nullopt, std::nullopt};
}

bool cosmic_charging_override_active() {
    auto s = sysfs::read_text_file(kCosmicChargingOverride);
    if (!s || trim(*s) != "1") return false;
    auto t = sysfs::read_i64_file(kBatteryTempPath);
    return t.value_or(0) < kBatterySafetyTempDecic;
}

std::string format_payload(const std::optional<std::string>& write_name,
                           int64_t applied,
                           bool invert_online) {
    int64_t out_val = invert_online ? (applied != 0 ? 0 : 1) : applied;
    if (write_name) {
        return *write_name + " " + std::to_string(out_val);
    }
    return std::to_string(out_val);
}

}  // namespace

bool is_cpu_name(const std::string& name) {
    if (name.size() <= 3 || name.compare(0, 3, "cpu") != 0) return false;
    for (size_t i = 3; i < name.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(name[i]))) return false;
    }
    return true;
}

bool is_hotplug_cpu_name(const std::string& name) {
    if (name.size() <= 11 || name.compare(0, 11, "hotplug_cpu") != 0) return false;
    for (size_t i = 11; i < name.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(name[i]))) return false;
    }
    return true;
}

std::shared_ptr<DeviceStore> DeviceStore::create(const std::string& root,
                                                 const std::vector<config::DeviceConfig>& configs) {
    auto store = std::shared_ptr<DeviceStore>(new DeviceStore(root));
    auto cooling = scan_cooling_devices(root);

    for (const auto& cfg : configs) {
        bool invert_online = false;
        auto [path, write_name] = resolve_device(root, cfg, cooling, invert_online);
        auto dev = std::make_shared<Device>();
        dev->path = std::move(path);
        dev->write_name = std::move(write_name);
        dev->invert_online = invert_online;
        if (is_cpu_name(cfg.name)) {
            dev->levels = read_cpu_levels(root, cfg.name);
        }
        dev->def_target = cfg.def_target;
        dev->select_higher = cfg.select_higher;
        store->devices_[cfg.name] = std::move(dev);
    }
    return store;
}

DeviceStore::~DeviceStore() {
    for (const auto& [_, fd] : sysfs_fds_) {
        if (fd >= 0) ::close(fd);
    }
}

void DeviceStore::ensure(const std::string& root, const std::string& name) {
    if (devices_.find(name) != devices_.end()) return;
    auto cooling = scan_cooling_devices(root);
    config::DeviceConfig cfg;
    cfg.name = name;
    cfg.cooling_name = name;
    bool invert_online = false;
    auto [path, write_name] = resolve_device(root, cfg, cooling, invert_online);

    auto dev = std::make_shared<Device>();
    dev->path = std::move(path);
    dev->write_name = std::move(write_name);
    dev->invert_online = invert_online;

    bool cpu = is_cpu_name(name);
    if (cpu) {
        dev->levels = read_cpu_levels(root, name);
        std::string max_path = thermal_sensors::resolve_path(
            root, "sys/devices/system/cpu/" + name + "/cpufreq/scaling_max_freq");
        int64_t current = sysfs::read_i64_file(max_path).value_or(0);
        int64_t top = dev->levels.empty() ? 0 : dev->levels.front();
        dev->def_target = std::max(current, top);
        dev->select_higher = false;
    } else if (name.compare(0, 14, "VIRTUAL-SENSOR") == 0) {
        dev->def_target = 1000;
        dev->select_higher = true;
    } else {
        dev->def_target = 0;
        dev->select_higher = true;
    }
    devices_[name] = std::move(dev);
}

void DeviceStore::reset_unused_from(const DeviceStore& old,
                                      const std::unordered_set<std::string>& active_devices,
                                      bool dry_run) {
    for (const auto& [name, old_dev] : old.devices_) {
        if (active_devices.find(name) != active_devices.end()) continue;
        std::lock_guard<std::mutex> lock(old_dev->mu);
        if (!old_dev->last || *old_dev->last == old_dev->def_target) continue;
        int64_t applied = apply_battery_scale(name, old_dev->def_target);
        if (old_dev->last_applied == applied) continue;
        if (!dry_run && old_dev->path) {
            std::string payload = format_payload(old_dev->write_name, applied, old_dev->invert_online);
            (void)sysfs::write_text_file(*old_dev->path, payload);
        }
    }
}

bool DeviceStore::contains(const std::string& name) const {
    return devices_.find(name) != devices_.end();
}

int64_t DeviceStore::default_target(const std::string& name) const {
    auto it = devices_.find(name);
    if (it == devices_.end()) return 0;
    std::lock_guard<std::mutex> lock(it->second->mu);
    return it->second->def_target;
}

std::vector<int64_t> DeviceStore::levels(const std::string& name) const {
    auto it = devices_.find(name);
    if (it == devices_.end()) return {};
    std::lock_guard<std::mutex> lock(it->second->mu);
    return it->second->levels;
}

bool DeviceStore::set_target(const std::string& name, int64_t target, bool dry_run,
                             int64_t& effective_out, std::string& err) {
    return set_target_for(0, name, target, dry_run, effective_out, err);
}

bool DeviceStore::set_target_for(uint32_t requester, const std::string& name, int64_t target,
                                 bool dry_run, int64_t& effective_out, std::string& err) {
    auto it = devices_.find(name);
    if (it == devices_.end()) {
        err = "unknown device " + name;
        return false;
    }
    Device& dev = *it->second;
    std::lock_guard<std::mutex> lock(dev.mu);

    dev.requests[requester] = target;
    int64_t chosen = dev.def_target;
    for (const auto& [_, req] : dev.requests) {
        chosen = dev.select_higher ? std::max(chosen, req) : std::min(chosen, req);
    }
    if (dev.limit) {
        chosen = dev.select_higher ? std::min(chosen, *dev.limit) : std::max(chosen, *dev.limit);
    }

    int64_t effective = chosen;
    int64_t applied = apply_battery_scale(name, effective);

    bool is_charging_dev = (name == "battery") || (name.find("sic") != std::string::npos) ||
                           (dev.path &&
                            (dev.path->find("constant_charge_current") != std::string::npos ||
                             dev.path->find("charge_control_limit") != std::string::npos));
    if (!dry_run && is_charging_dev && cosmic_charging_override_active()) {
        if (dev.last && *dev.last != dev.def_target) {
            int64_t reset_applied = apply_battery_scale(name, dev.def_target);
            if (dev.path) {
                (void)sysfs::write_text_file(
                    *dev.path, format_payload(dev.write_name, reset_applied, dev.invert_online));
            }
            dev.last.reset();
            dev.last_applied.reset();
        }
        effective_out = 0;
        return true;
    }

    if (dev.last == effective && dev.last_applied == applied) {
        effective_out = applied;
        return true;
    }

    if (!dry_run && dev.path) {
        std::string payload = format_payload(dev.write_name, applied, dev.invert_online);
        if (!sysfs::write_text_file(*dev.path, payload)) {
            err = *dev.path + ": write failed";
            return false;
        }
    }

    std::string prev_str =
        dev.last_applied ? std::to_string(*dev.last_applied) : std::string("none");
    klog_debug("throttle: " + name + " " + prev_str + " -> " + std::to_string(applied));

    dev.last = effective;
    dev.last_applied = applied;
    effective_out = applied;
    return true;
}

std::optional<int64_t> DeviceStore::last(const std::string& name) const {
    auto it = devices_.find(name);
    if (it == devices_.end()) return std::nullopt;
    std::lock_guard<std::mutex> lock(it->second->mu);
    return it->second->last;
}

int64_t DeviceStore::read_target(const std::string& name) {
    auto it = devices_.find(name);
    if (it == devices_.end()) return 0;
    std::optional<std::string> p;
    {
        std::lock_guard<std::mutex> lock(it->second->mu);
        p = it->second->path;
    }
    if (!p) return 0;
    return read_cached_last_i64(*p).value_or(0);
}

std::optional<int64_t> DeviceStore::read_sysfs_i64(const std::string& rel_path) {
    return read_cached_i64(thermal_sensors::resolve_path(root_, rel_path));
}

int DeviceStore::get_or_open_ro_fd(const std::string& path) {
    std::shared_ptr<std::mutex> lock_ptr;
    {
        std::lock_guard<std::mutex> lock(sysfs_mu_);
        auto& lp = sysfs_locks_[path];
        if (!lp) lp = std::make_shared<std::mutex>();
        lock_ptr = lp;
        auto it = sysfs_fds_.find(path);
        if (it != sysfs_fds_.end() && it->second >= 0) return it->second;
    }
    std::lock_guard<std::mutex> flock(*lock_ptr);
    std::lock_guard<std::mutex> lock(sysfs_mu_);
    auto it = sysfs_fds_.find(path);
    if (it != sysfs_fds_.end() && it->second >= 0) return it->second;
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    sysfs_fds_[path] = fd;
    return fd;
}

std::optional<int64_t> DeviceStore::read_cached_i64(const std::string& path) {
    int fd = get_or_open_ro_fd(path);
    if (fd < 0) return std::nullopt;
    return sysfs::read_i64_fd(fd);
}

std::optional<int64_t> DeviceStore::read_cached_last_i64(const std::string& path) {
    int fd = get_or_open_ro_fd(path);
    if (fd < 0) return std::nullopt;
    return sysfs::read_last_i64_fd(fd);
}

int64_t DeviceStore::apply_battery_scale(const std::string& name, int64_t target) {
    if (target <= 99 ||
        (name != "battery" && name != "mag_wireless_charge" &&
         name != "wireless_charge" && name != "wls_limit")) {
        return target;
    }
    int64_t screen_state =
        read_sysfs_i64("sys/class/thermal/thermal_message/screen_state").value_or(-22);
    if (screen_state == 0) {
        return target % 100;
    }
    return target / 100;
}

}  // namespace snowgraved::devices
