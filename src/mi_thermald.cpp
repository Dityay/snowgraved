#include "mi_thermald.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <unordered_set>

#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

#include "algos.h"
#include "config.h"
#include "devices.h"
#include "log.h"
#include "thermal_sensors.h"

namespace snowgraved::mi_thermald {

namespace {

std::optional<std::string> env_str(const char* name) {
    const char* v = std::getenv(name);
    if (!v || !*v) return std::nullopt;
    return std::string(v);
}

bool env_flag(const char* name) {
    auto v = env_str(name);
    if (!v) return false;
    return *v == "1" || *v == "true" || *v == "yes" || *v == "on";
}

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

std::optional<int64_t> read_i64_trimmed(const std::string& path) {
    auto txt = sysfs::read_text_file(path);
    if (!txt) return std::nullopt;
    std::string s = trim(*txt);
    if (s.empty()) return std::nullopt;
    try {
        size_t pos = 0;
        long long v = std::stoll(s, &pos, 10);
        if (pos != s.size()) return std::nullopt;
        return static_cast<int64_t>(v);
    } catch (...) {
        return std::nullopt;
    }
}

std::optional<std::string> get_property(const char* name) {
#ifdef __ANDROID__
    char buf[PROP_VALUE_MAX] = {};
    int len = __system_property_get(name, buf);
    if (len > 0) return std::string(buf, static_cast<size_t>(len));
#else
    (void)name;
#endif
    return std::nullopt;
}

std::string default_config_dir() {
    if (path_exists("/odm/etc/thermal-gl-normal.conf") ||
        path_exists("/odm/etc/thermal-normal.conf")) {
        return "/odm/etc";
    }
    if (path_exists("/vendor/etc/thermal-gl-normal.conf") ||
        path_exists("/vendor/etc/thermal-normal.conf")) {
        return "/vendor/etc";
    }
    return "/vendor/etc";
}

std::optional<std::string> resolve_named_config(const Options& args, const std::string& name) {
    std::string candidates[] = {
        "/data/vendor/thermal/config/" + name,
        args.config_dir + "/" + name,
        "/odm/etc/" + name,
        "/vendor/etc/" + name,
    };
    for (const auto& c : candidates) {
        if (path_exists(c)) return c;
    }
    return std::nullopt;
}

std::optional<std::string> region_map_path(const Options& args) {
    std::vector<std::string> candidates;
    if (args.region_map) candidates.push_back(*args.region_map);
    candidates.push_back("/odm/etc/thermal-region-map.conf");
    candidates.push_back("/vendor/etc/thermal-region-map.conf");

    std::string map_path;
    for (const auto& c : candidates) {
        if (path_exists(c)) {
            map_path = c;
            break;
        }
    }
    if (map_path.empty()) return std::nullopt;

    std::string text;
    std::string err;
    if (!config::load_text(map_path, text, err)) return std::nullopt;

    std::string version =
        env_str("MI_THERMALD_HWVERSION").value_or(get_property("ro.boot.hwversion").value_or("unknown"));
    auto entries = config::parse_region_map(text);
    for (const auto& [prefix, name] : entries) {
        if (version.compare(0, prefix.size(), prefix) == 0) {
            return resolve_named_config(args, name);
        }
    }
    return std::nullopt;
}

std::optional<std::string> resolve_config_with_map(
    const Options& args,
    int64_t sconfig,
    const std::optional<std::string>& map_override,
    std::string& err) {
    std::vector<std::string> candidates;
    if (map_override) {
        candidates.push_back(*map_override);
    } else if (args.map) {
        candidates.push_back(*args.map);
    } else {
        candidates.push_back(args.config_dir + "/thermal-map-global.conf");
        candidates.push_back("/odm/etc/thermal-map-global.conf");
        candidates.push_back("/vendor/etc/thermal-map-global.conf");
        candidates.push_back(args.config_dir + "/thermal-map.conf");
        candidates.push_back("/odm/etc/thermal-map.conf");
        candidates.push_back("/vendor/etc/thermal-map.conf");
    }

    std::string map_path;
    for (const auto& c : candidates) {
        if (path_exists(c)) {
            map_path = c;
            break;
        }
    }
    if (map_path.empty()) return std::nullopt;

    std::string text;
    if (!config::load_text(map_path, text, err)) return std::nullopt;
    auto entries = config::parse_thermal_map(text);
    for (const auto& [index, name] : entries) {
        if (index == sconfig) {
            return resolve_named_config(args, name);
        }
    }
    return std::nullopt;
}

std::string initial_config_path(const Options& args) {
    if (args.config) return *args.config;

    std::string bootmode =
        env_str("MI_THERMALD_BOOTMODE").value_or(get_property("ro.bootmode").value_or("unknown"));
    if (bootmode == "charger") {
        bool vendor_normal = path_exists("/vendor/etc/thermal-normal.conf") ||
                             path_exists("/vendor/etc/thermal-gl-normal.conf");
        if (!vendor_normal) return "/odm/etc/thermal-chg-only.conf";
        int64_t index = read_i64_trimmed(
                            thermal_sensors::resolve_path(
                                args.sysfs_root, "sys/class/thermal/thermal_message/charger_only_index"))
                            .value_or(-1);
        std::string name = (index > 0)
                               ? ("thermal-chg-only-" + std::to_string(index) + ".conf")
                               : "thermal-chg-only.conf";
        return "/vendor/etc/" + name;
    }

    int64_t mode = read_i64_trimmed("/data/vendor/thermal/thermal-global-mode").value_or(10);
    if (mode == 0) mode = 10;
    std::string err;
    if (auto rmap = region_map_path(args)) {
        if (auto p = resolve_config_with_map(args, mode, rmap, err)) return *p;
    }
    if (auto p = resolve_config_with_map(args, mode, std::nullopt, err)) return *p;

    if (auto p = resolve_named_config(args, "thermal-gl-normal.conf")) return *p;
    if (auto p = resolve_named_config(args, "thermal-normal.conf")) return *p;
    return args.config_dir + "/thermal-gl-normal.conf";
}

struct Runtime {
    std::shared_ptr<thermal_sensors::SensorStore> sensors;
    std::shared_ptr<devices::DeviceStore> devices;
    std::vector<algos::Algo> algos;
    config::ThermalConfig raw_config;
};

std::vector<config::Section> extract_base_sensor_sections(const config::ThermalConfig& cfg) {
    std::vector<config::Section> out;
    for (const auto& s : cfg.sections) {
        auto algo = s.get("algo_type");
        if (algo && (*algo == "Virtual" || *algo == "simulated")) {
            out.push_back(s);
        }
    }
    return out;
}

bool build_runtime(const Options& args,
                   const std::string& config_path,
                   const std::vector<config::Section>& base_sections,
                   Runtime& out,
                   std::string& err) {
    std::string thermal_text;
    if (!config::load_text(config_path, thermal_text, err)) return false;
    config::ThermalConfig thermal = config::parse_thermal(thermal_text);

    std::vector<config::DeviceConfig> dev_configs;
    std::string dev_text;
    std::string dev_err;
    if (config::load_text(args.devices, dev_text, dev_err)) {
        dev_configs = config::parse_devices(dev_text);
    }

    auto raw_cache = args.raw_cache ? args.raw_cache : std::make_shared<sysfs::RawCache>();
    auto sensors =
        thermal_sensors::SensorStore::create(args.sysfs_root, thermal, raw_cache, base_sections);
    auto devices = devices::DeviceStore::create(args.sysfs_root, dev_configs);
    auto algos = algos::Algo::from_config(thermal);

    for (const auto& algo : algos) {
        for (const auto& dev : algo.devices) {
            if (devices::is_cpu_name(dev) || devices::is_hotplug_cpu_name(dev) ||
                dev == "boost_limit" || dev.compare(0, 14, "VIRTUAL-SENSOR") == 0) {
                devices->ensure(args.sysfs_root, dev);
            }
        }
    }

    size_t configured = algos.size();
    algos.erase(
        std::remove_if(algos.begin(), algos.end(),
                       [&](const algos::Algo& a) {
                           if (!sensors->contains(a.sensor)) return true;
                           for (const auto& d : a.devices) {
                               if (!devices->contains(d)) return true;
                           }
                           return false;
                       }),
        algos.end());

    if (args.verbose) {
        std::printf("config=%s sensors=%zu algos=%zu (skipped %zu)\n",
                    config_path.c_str(), sensors->names().size(), algos.size(),
                    configured - algos.size());
    }

    out.sensors = std::move(sensors);
    out.devices = std::move(devices);
    out.algos = std::move(algos);
    out.raw_config = std::move(thermal);
    return true;
}

std::array<int32_t, 6> derive_skin_thresholds(const config::ThermalConfig& cfg) {
    const config::Section* best = nullptr;
    for (const auto& s : cfg.sections) {
        auto sensor = s.get("sensor");
        auto algo = s.get("algo_type");
        if (!sensor || *sensor != "VIRTUAL-SENSOR" || !algo) continue;
        if (*algo == "ss") {
            if (s.name.find("SS-CPU0") != std::string::npos) {
                best = &s;
                break;
            }
            if (!best) best = &s;
        }
    }
    if (!best || best->ints("trig").empty()) {
        return {46000, 50000, 54000, 58000, 62000, 66000};
    }
    auto trigs = best->ints("trig");
    int32_t light = static_cast<int32_t>(std::clamp<int64_t>(trigs.front(), 25000, 52000));
    int32_t mod_trig = static_cast<int32_t>(
        trigs.size() > 1 ? trigs[trigs.size() / 2] : trigs.front() + 4000);
    int32_t sev_trig = static_cast<int32_t>(
        trigs.size() > 2 ? trigs.back() : trigs.front() + 8000);
    int32_t moderate = std::max(light + 3000, mod_trig);
    int32_t severe = std::max(moderate + 3000, sev_trig);
    int32_t critical = std::max(severe + 4000, 45000);
    int32_t emergency = std::max(critical + 5000, 55000);
    int32_t shutdown = std::max(emergency + 5000, 62000);
    return {light, moderate, severe, critical, emergency, shutdown};
}

void reset_cpu_limits(const std::string& sysfs_root) {
    std::string limits_path =
        thermal_sensors::resolve_path(sysfs_root, "sys/class/thermal/thermal_message/cpu_limits");
    if (!path_exists(limits_path)) return;

    std::vector<std::string> cpus;
    std::string cpufreq_dir =
        thermal_sensors::resolve_path(sysfs_root, "sys/devices/system/cpu/cpufreq");
    DIR* dir = ::opendir(cpufreq_dir.c_str());
    if (dir) {
        struct dirent* ent;
        while ((ent = ::readdir(dir)) != nullptr) {
            if (std::strncmp(ent->d_name, "policy", 6) == 0 &&
                std::isdigit(static_cast<unsigned char>(ent->d_name[6]))) {
                cpus.push_back(std::string("cpu") + (ent->d_name + 6));
            }
        }
        ::closedir(dir);
    }
    if (cpus.empty()) {
        cpus = {"cpu0", "cpu4"};
    }
    for (const auto& cpu : cpus) {
        (void)sysfs::write_text_file(limits_path, cpu + " 2147483647");
    }
}

enum class ColorOsPowerMode { PowerSaving, Balanced, HighPerformance, ProGamer };

const char* mode_sconfig_prop(ColorOsPowerMode mode) {
    switch (mode) {
        case ColorOsPowerMode::PowerSaving: return "persist.vendor.snowgraved.sconfig.powersave";
        case ColorOsPowerMode::Balanced: return "persist.vendor.snowgraved.sconfig.balanced";
        case ColorOsPowerMode::HighPerformance: return "persist.vendor.snowgraved.sconfig.high_perf";
        case ColorOsPowerMode::ProGamer: return "persist.vendor.snowgraved.sconfig.pro_gamer";
    }
    return "persist.vendor.snowgraved.sconfig.balanced";
}

int64_t mode_sconfig_default(ColorOsPowerMode mode) {
    switch (mode) {
        case ColorOsPowerMode::PowerSaving: return 5;       // thermal-gl-phone.conf
        case ColorOsPowerMode::Balanced: return 10;         // thermal-gl-navigation.conf
        case ColorOsPowerMode::HighPerformance: return 501; // thermal-gl-hp-mgame.conf
        case ColorOsPowerMode::ProGamer: return 6;          // thermal-gl-nolimits.conf
    }
    return 10;
}

// Per-mode sconfig override: persist.vendor.snowgraved.sconfig.<mode>,
// value 0..0x800. Unset/invalid falls back to the stock kunzite mapping.
int64_t mode_sconfig(ColorOsPowerMode mode) {
    if (auto v = parse_sconfig_override(get_property(mode_sconfig_prop(mode)))) {
        return *v;
    }
    return mode_sconfig_default(mode);
}

const char* mode_name(ColorOsPowerMode mode) {
    switch (mode) {
        case ColorOsPowerMode::PowerSaving: return "PowerSaving";
        case ColorOsPowerMode::Balanced: return "Balanced";
        case ColorOsPowerMode::HighPerformance: return "HighPerformance";
        case ColorOsPowerMode::ProGamer: return "ProGamer";
    }
    return "Balanced";
}

const char* mode_governor(ColorOsPowerMode mode) {
    switch (mode) {
        case ColorOsPowerMode::PowerSaving: return "powersave";
        case ColorOsPowerMode::Balanced: return "walt";
        case ColorOsPowerMode::HighPerformance:
        case ColorOsPowerMode::ProGamer: return "performance";
    }
    return "walt";
}

void set_cpu_governor(const std::string& sysfs_root, const std::string& governor) {
    std::string cpufreq_dir =
        thermal_sensors::resolve_path(sysfs_root, "sys/devices/system/cpu/cpufreq");
    std::vector<std::string> gov_paths;
    DIR* dir = ::opendir(cpufreq_dir.c_str());
    if (dir) {
        struct dirent* ent;
        while ((ent = ::readdir(dir)) != nullptr) {
            if (std::strncmp(ent->d_name, "policy", 6) == 0 &&
                std::isdigit(static_cast<unsigned char>(ent->d_name[6]))) {
                gov_paths.push_back(cpufreq_dir + "/" + ent->d_name + "/scaling_governor");
            }
        }
        ::closedir(dir);
    }
    if (gov_paths.empty()) {
        gov_paths = {
            cpufreq_dir + "/policy0/scaling_governor",
            cpufreq_dir + "/policy4/scaling_governor",
        };
    }
    bool changed = false;
    for (const auto& p : gov_paths) {
        auto cur = sysfs::read_text_file(p);
        if (cur && trim(*cur) == governor) continue;
        if (!sysfs::write_text_file(p, governor)) {
            (void)::chmod(p.c_str(), 0644);
            if (!sysfs::write_text_file(p, governor)) continue;
        }
        changed = true;
    }
    if (changed) {
        klog("set cpu governor=" + governor);
    }
}

bool read_file_bytes(const std::string& path, std::vector<uint8_t>& out) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs) return false;
    std::streamsize sz = ifs.tellg();
    ifs.seekg(0, std::ios::beg);
    out.resize(static_cast<size_t>(sz > 0 ? sz : 0));
    if (sz > 0 && !ifs.read(reinterpret_cast<char*>(out.data()), sz)) return false;
    return true;
}

std::optional<int64_t> file_mtime_ns(const std::string& path) {
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0) return std::nullopt;
    return static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000LL +
           static_cast<int64_t>(st.st_mtim.tv_nsec);
}

class ColorOsModeWatcher {
public:
    explicit ColorOsModeWatcher(const std::string& root) {
        std::string dir = thermal_sensors::resolve_path(root, "data/system/users/0");
        inotify_fd_ = open_settings_inotify(dir);
        system_xml_ = dir + "/settings_system.xml";
        global_xml_ = dir + "/settings_global.xml";

        std::string mmkv_dir = thermal_sensors::resolve_path(
            root, "data/data/com.oplus.games/files/mmkv");
        mmkv_inotify_fd_ = open_settings_inotify(mmkv_dir);
        perf_mmkv_ = mmkv_dir + "/setting_preferences";
    }

    ~ColorOsModeWatcher() {
        if (inotify_fd_ >= 0) ::close(inotify_fd_);
        if (mmkv_inotify_fd_ >= 0) ::close(mmkv_inotify_fd_);
    }

    std::optional<ColorOsPowerMode> poll() {
        bool initial = !last_mode_.has_value();
        bool settings_evt = (inotify_fd_ >= 0) ? drain_inotify(inotify_fd_) : true;
        bool mmkv_evt = (mmkv_inotify_fd_ >= 0) ? drain_inotify(mmkv_inotify_fd_) : true;
        if (!initial && !in_game_ && !settings_evt && !mmkv_evt) {
            return std::nullopt;
        }

        bool changed = false;
        bool game_context_changed = false;
        if (auto mt = file_mtime_ns(system_xml_)) {
            if (last_system_mtime_ != mt) {
                last_system_mtime_ = mt;
                std::vector<uint8_t> bytes;
                if (read_file_bytes(system_xml_, bytes)) {
                    high_perf_ = abx_setting_value(bytes, "high_performance_mode_on") == "1";
                    gt_mode_ = abx_setting_value(bytes, "gt_mode_state_setting") == "1";
                    changed = true;
                }
            }
        }

        if (auto mt = file_mtime_ns(global_xml_)) {
            if (last_global_mtime_ != mt) {
                last_global_mtime_ = mt;
                std::vector<uint8_t> bytes;
                if (read_file_bytes(global_xml_, bytes)) {
                    low_power_ = abx_setting_value(bytes, "low_power") == "1";
                    bool new_in_game = abx_setting_value(bytes, "debug_gamemode_value") == "1";
                    std::string new_pkg = abx_setting_value(bytes, "debug_gamemode_savegame")
                                              .value_or("");
                    if (new_in_game != in_game_ || new_pkg != game_pkg_) {
                        in_game_ = new_in_game;
                        game_pkg_ = std::move(new_pkg);
                        game_context_changed = true;
                    }
                    changed = true;
                }
            }
        }

        if (in_game_ && !game_pkg_.empty()) {
            std::vector<uint8_t> bytes;
            if (read_file_bytes(perf_mmkv_, bytes)) {
                auto json = mmkv_string_value(bytes, game_pkg_ + "_suffix_perf_mode");
                auto new_mode = json ? parse_oplus_game_perf_mode(*json) : std::nullopt;
                if (game_context_changed || new_mode != game_perf_mode_) {
                    game_perf_mode_ = new_mode;
                    changed = true;
                }
            }
        } else if (game_perf_mode_.has_value()) {
            game_perf_mode_.reset();
            changed = true;
        }

        if (!changed && last_mode_.has_value()) return std::nullopt;
        if (!last_system_mtime_ && !last_global_mtime_) return std::nullopt;

        ColorOsPowerMode mode = ColorOsPowerMode::Balanced;
        if (low_power_) mode = ColorOsPowerMode::PowerSaving;
        else if (gt_mode_) mode = ColorOsPowerMode::ProGamer;
        else if (in_game_ && game_perf_mode_.has_value()) {
            if (*game_perf_mode_ == 1) mode = ColorOsPowerMode::PowerSaving;
            else if (*game_perf_mode_ == 2 || *game_perf_mode_ == 3) mode = ColorOsPowerMode::ProGamer;
            else mode = ColorOsPowerMode::Balanced;
        } else if (high_perf_) mode = ColorOsPowerMode::HighPerformance;

        if (last_mode_ == mode) return std::nullopt;
        last_mode_ = mode;
        return mode;
    }

private:
    std::string system_xml_;
    std::string global_xml_;
    std::string perf_mmkv_;
    int inotify_fd_ = -1;
    int mmkv_inotify_fd_ = -1;
    std::optional<int64_t> last_system_mtime_;
    std::optional<int64_t> last_global_mtime_;
    std::optional<int64_t> last_mmkv_mtime_;
    bool high_perf_ = false;
    bool gt_mode_ = false;
    bool low_power_ = false;
    bool in_game_ = false;
    std::string game_pkg_;
    std::optional<int> game_perf_mode_;
    std::optional<ColorOsPowerMode> last_mode_;
};

void watch_loop(Options args,
                Runtime runtime,
                std::vector<config::Section> base_sections,
                std::atomic<bool>& stop) {
    if (!args.dry_run) {
        reset_cpu_limits(args.sysfs_root);
    }

    auto sensors = std::move(runtime.sensors);
    auto devices = std::move(runtime.devices);
    auto group = algos::WorkerGroup::start(
        std::move(runtime.algos), sensors, devices, args.dry_run, args.verbose);

    std::string sconfig_path =
        thermal_sensors::resolve_path(args.sysfs_root, "sys/class/thermal/thermal_message/sconfig");
    if (!path_exists(sconfig_path)) {
        while (!stop.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        group->stop();
        return;
    }

    ColorOsModeWatcher mode_watcher(args.sysfs_root);
    auto initial_mode = mode_watcher.poll();
    ColorOsPowerMode active_mode = initial_mode.value_or(ColorOsPowerMode::Balanced);
    int64_t last_mode_target = mode_sconfig(active_mode);
    if (!args.dry_run && initial_mode) {
        set_cpu_governor(args.sysfs_root, mode_governor(*initial_mode));
        int64_t current = read_i64_trimmed(sconfig_path).value_or(-1);
        int64_t target = last_mode_target;
        if (current != target) {
            if (sysfs::write_text_file(sconfig_path, std::to_string(target) + "\n")) {
                klog("initialized sconfig=" + std::to_string(target) +
                     " (was " + std::to_string(current) + ")");
            } else {
                klog("failed to initialize sconfig=" + std::to_string(target));
                // Make the prop watcher retry on the next tick.
                last_mode_target = -1;
            }
        }
    }

    auto rmap = region_map_path(args);
    int64_t cur_sconfig = read_i64_trimmed(sconfig_path).value_or(-1);
    int64_t last = (cur_sconfig < 0) ? mode_sconfig(ColorOsPowerMode::Balanced) : cur_sconfig;

    while (!stop.load(std::memory_order_relaxed)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        if (stop.load(std::memory_order_relaxed)) break;

        if (!args.dry_run) {
            if (auto mode = mode_watcher.poll()) {
                active_mode = *mode;
                set_cpu_governor(args.sysfs_root, mode_governor(active_mode));
                int64_t target = mode_sconfig(active_mode);
                last_mode_target = target;
                int64_t cur = read_i64_trimmed(sconfig_path).value_or(-1);
                if (cur != target) {
                    if (sysfs::write_text_file(sconfig_path, std::to_string(target) + "\n")) {
                        klog(std::string("coloros mode ") + mode_name(active_mode) +
                             " -> sconfig=" + std::to_string(target));
                    } else {
                        klog(std::string("coloros mode ") + mode_name(active_mode) +
                             " -> sconfig=" + std::to_string(target) + " failed");
                    }
                }
            } else {
                int64_t prop_target = mode_sconfig(active_mode);
                if (prop_target != last_mode_target) {
                    last_mode_target = prop_target;
                    int64_t cur = read_i64_trimmed(sconfig_path).value_or(-1);
                    if (cur != prop_target) {
                        if (sysfs::write_text_file(sconfig_path,
                                                   std::to_string(prop_target) + "\n")) {
                            klog(std::string("prop override ") + mode_name(active_mode) +
                                 " -> sconfig=" + std::to_string(prop_target));
                        }
                    }
                }
            }
        }

        auto raw_val = read_i64_trimmed(sconfig_path);
        if (!raw_val) continue;
        int64_t value = (*raw_val < 0) ? 0 : *raw_val;
        if (value == last) continue;
        last = value;
        if (value < 0 || value > 0x800) continue;

        std::string err;
        std::optional<std::string> resolved;
        if (rmap) {
            resolved = resolve_config_with_map(args, value, rmap, err);
            if (!resolved && err.empty()) {
                resolved = resolve_config_with_map(args, value, std::nullopt, err);
            }
        } else {
            resolved = resolve_config_with_map(args, value, std::nullopt, err);
        }

        if (!err.empty()) {
            std::fprintf(stderr, "switch config sconfig=%lld: %s\n",
                         static_cast<long long>(value), err.c_str());
            continue;
        }
        if (!resolved) {
            if (args.verbose) {
                std::printf("switch config sconfig=%lld: no entry\n", static_cast<long long>(value));
            }
            continue;
        }

        Runtime next_rt;
        if (!build_runtime(args, *resolved, base_sections, next_rt, err)) {
            std::fprintf(stderr, "switch config %s: %s\n", resolved->c_str(), err.c_str());
            continue;
        }

        klog("switched thermal config sconfig=" + std::to_string(value) + " -> " + *resolved);
        if (args.on_skin_thresholds) {
            args.on_skin_thresholds(derive_skin_thresholds(next_rt.raw_config));
        }
        group->stop();

        std::unordered_set<std::string> active_devices;
        for (const auto& a : next_rt.algos) {
            if (a.disable) continue;
            for (const auto& d : a.devices) active_devices.insert(d);
        }
        next_rt.devices->reset_unused_from(*devices, active_devices, args.dry_run);
        if (!args.dry_run) reset_cpu_limits(args.sysfs_root);
        next_rt.sensors->copy_state_from(*sensors);

        sensors = std::move(next_rt.sensors);
        devices = std::move(next_rt.devices);
        group = algos::WorkerGroup::start(
            std::move(next_rt.algos), sensors, devices, args.dry_run, args.verbose);
    }

    group->stop();
}

}  // namespace

std::optional<int64_t> parse_sconfig_override(const std::optional<std::string>& raw) {
    if (!raw) return std::nullopt;
    std::string s = trim(*raw);
    if (s.empty()) return std::nullopt;
    try {
        size_t pos = 0;
        long long v = std::stoll(s, &pos, 10);
        if (pos == s.size() && v >= 0 && v <= 0x800) {
            return static_cast<int64_t>(v);
        }
    } catch (...) {
    }
    return std::nullopt;
}

Options Options::from_env() {
    Options o;
    o.config_dir = env_str("MI_THERMALD_CONFIG_DIR").value_or(default_config_dir());
    o.config = env_str("MI_THERMALD_CONFIG");
    o.map = env_str("MI_THERMALD_MAP");
    o.region_map = env_str("MI_THERMALD_REGION_MAP");
    o.devices = env_str("MI_THERMALD_DEVICES").value_or("/vendor/etc/thermald-devices.conf");
    o.sysfs_root = env_str("MI_THERMALD_SYSFS_ROOT").value_or("/");
    o.dry_run = env_flag("MI_THERMALD_DRY_RUN");
#ifdef DEBUG_LOG
    o.verbose = true;
#else
    o.verbose = env_flag("MI_THERMALD_VERBOSE");
#endif
    return o;
}

Engine::~Engine() {
    stop();
}

void Engine::stop() {
    stop_.store(true, std::memory_order_relaxed);
    if (thread_.joinable()) thread_.join();
}

std::unique_ptr<Engine> Engine::start(Options args, std::string& err) {
    auto engine = std::make_unique<Engine>();
    std::string config_path = initial_config_path(args);

    // Load base Virtual/simulated sections from normal config if initial config isn't normal,
    // or directly from the initial config when booting into normal.
    std::vector<config::Section> base_sections;
    if (auto normal_path = resolve_named_config(args, "thermal-gl-normal.conf")) {
        std::string normal_txt, nerr;
        if (config::load_text(*normal_path, normal_txt, nerr)) {
            base_sections = extract_base_sensor_sections(config::parse_thermal(normal_txt));
        }
    }

    Runtime rt;
    if (!build_runtime(args, config_path, base_sections, rt, err)) {
        return nullptr;
    }
    if (base_sections.empty()) {
        base_sections = extract_base_sensor_sections(rt.raw_config);
    }
    if (args.on_skin_thresholds) {
        args.on_skin_thresholds(derive_skin_thresholds(rt.raw_config));
    }

    if (args.once) {
        algos::run_once(rt.algos, *rt.sensors, *rt.devices, args.dry_run);
        return engine;
    }

    engine->thread_ = std::thread([args = std::move(args),
                                   rt = std::move(rt),
                                   base_sections = std::move(base_sections),
                                   e = engine.get()]() mutable {
        watch_loop(std::move(args), std::move(rt), std::move(base_sections), e->stop_);
    });
    return engine;
}

int open_settings_inotify(const std::string& dir) {
    int fd = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd < 0) return -1;
    int wd = ::inotify_add_watch(fd, dir.c_str(), IN_MOVED_TO | IN_CLOSE_WRITE);
    if (wd < 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

bool drain_inotify(int fd) {
    uint8_t buf[512];
    bool saw_event = false;
    while (true) {
        ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n <= 0) break;
        saw_event = true;
    }
    return saw_event;
}

std::optional<std::string> abx_setting_value(const std::vector<uint8_t>& data,
                                             const std::string& key) {
    if (key.size() > 0xffffu) return std::nullopt;
    uint16_t klen = static_cast<uint16_t>(key.size());
    std::vector<uint8_t> needle(2 + key.size());
    needle[0] = static_cast<uint8_t>((klen >> 8) & 0xff);
    needle[1] = static_cast<uint8_t>(klen & 0xff);
    std::memcpy(needle.data() + 2, key.data(), key.size());

    size_t offset = 0;
    while (offset + needle.size() <= data.size()) {
        auto it = std::search(data.begin() + static_cast<std::ptrdiff_t>(offset),
                              data.end(), needle.begin(), needle.end());
        if (it == data.end()) break;
        size_t after = static_cast<size_t>(it - data.begin()) + needle.size();
        if (after < data.size() && data[after] == 0x2f) {
            size_t pos = after + 1;
            if (pos + 2 <= data.size()) {
                uint16_t id = static_cast<uint16_t>((data[pos] << 8) | data[pos + 1]);
                pos += 2;
                if (id == 0xffff) {
                    if (pos + 2 > data.size()) return std::nullopt;
                    uint16_t name_len = static_cast<uint16_t>((data[pos] << 8) | data[pos + 1]);
                    pos += 2 + name_len;
                }
                if (pos + 2 <= data.size()) {
                    uint16_t val_len = static_cast<uint16_t>((data[pos] << 8) | data[pos + 1]);
                    pos += 2;
                    if (pos + val_len <= data.size()) {
                        return std::string(
                            reinterpret_cast<const char*>(data.data() + pos), val_len);
                    }
                }
            }
        }
        offset = after;
    }

    // Fallback for plaintext XML settings files: <setting ... name="key" value="val" ... />
    std::string text(reinterpret_cast<const char*>(data.data()), data.size());
    std::string needle_xml = "name=\"" + key + "\"";
    size_t pos = text.find(needle_xml);
    while (pos != std::string::npos) {
        size_t tag_start = text.rfind('<', pos);
        size_t tag_end = text.find('>', pos);
        if (tag_start != std::string::npos && tag_end != std::string::npos) {
            std::string tag = text.substr(tag_start, tag_end - tag_start);
            size_t vpos = tag.find("value=\"");
            if (vpos != std::string::npos) {
                vpos += 7;
                size_t vend = tag.find('"', vpos);
                if (vend != std::string::npos) {
                    return tag.substr(vpos, vend - vpos);
                }
            }
        }
        pos = text.find(needle_xml, pos + needle_xml.size());
    }
    return std::nullopt;
}

std::optional<std::string> mmkv_string_value(const std::vector<uint8_t>& data,
                                             const std::string& key) {
    if (data.size() < 8 || key.empty() || key.size() >= 128) return std::nullopt;
    uint32_t payload_len = static_cast<uint32_t>(data[0]) |
                           (static_cast<uint32_t>(data[1]) << 8) |
                           (static_cast<uint32_t>(data[2]) << 16) |
                           (static_cast<uint32_t>(data[3]) << 24);
    size_t end = std::min<size_t>(data.size(), 4 + static_cast<size_t>(payload_len));
    if (end <= 4 + key.size() + 1) return std::nullopt;

    auto read_varint = [&](size_t& pos, size_t limit, uint64_t& out) -> bool {
        out = 0;
        int shift = 0;
        while (pos < limit && shift < 64) {
            uint8_t b = data[pos++];
            out |= static_cast<uint64_t>(b & 0x7F) << shift;
            if ((b & 0x80) == 0) return true;
            shift += 7;
        }
        return false;
    };

    const uint8_t key_len = static_cast<uint8_t>(key.size());
    std::optional<std::string> result;
    for (size_t i = 4; i + 1 + key.size() < end; ++i) {
        if (data[i] != key_len) continue;
        if (std::memcmp(data.data() + i + 1, key.data(), key.size()) != 0) continue;
        size_t pos = i + 1 + key.size();
        uint64_t val_len = 0;
        if (!read_varint(pos, end, val_len) || val_len == 0 || pos + val_len > end) continue;
        size_t str_pos = pos;
        uint64_t str_len = 0;
        if (read_varint(str_pos, pos + static_cast<size_t>(val_len), str_len) &&
            str_pos + str_len <= pos + static_cast<size_t>(val_len)) {
            result = std::string(reinterpret_cast<const char*>(data.data() + str_pos),
                                 static_cast<size_t>(str_len));
        }
    }
    return result;
}

std::optional<int> parse_oplus_game_perf_mode(const std::string& json) {
    size_t applied = json.find("\"applied\":true");
    if (applied == std::string::npos) return std::nullopt;
    size_t mode_pos = json.find("\"mode\":", applied);
    if (mode_pos == std::string::npos) return std::nullopt;
    mode_pos += 7;
    while (mode_pos < json.size() && json[mode_pos] == ' ') ++mode_pos;
    if (mode_pos >= json.size() || !std::isdigit(static_cast<unsigned char>(json[mode_pos]))) {
        return std::nullopt;
    }
    int val = 0;
    while (mode_pos < json.size() && std::isdigit(static_cast<unsigned char>(json[mode_pos]))) {
        val = val * 10 + (json[mode_pos] - '0');
        ++mode_pos;
    }
    return val;
}

}  // namespace snowgraved::mi_thermald
