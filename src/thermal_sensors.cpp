#include "thermal_sensors.h"

#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <thread>

namespace snowgraved::thermal_sensors {

namespace {

constexpr auto kRescanInterval = std::chrono::seconds(5);
constexpr auto kVirtualCacheTtl = std::chrono::milliseconds(800);

std::string trim(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    return s.substr(start, end - start);
}

std::unordered_map<std::string, SensorDef> scan_thermal_zones(const std::string& root) {
    std::unordered_map<std::string, SensorDef> defs;
    std::string thermal = resolve_path(root, "sys/class/thermal");
    DIR* dir = ::opendir(thermal.c_str());
    if (!dir) return defs;
    struct dirent* ent;
    while ((ent = ::readdir(dir)) != nullptr) {
        if (std::strncmp(ent->d_name, "thermal_zone", 12) != 0) continue;
        std::string zdir = thermal + "/" + ent->d_name;
        auto t = sysfs::read_text_file(zdir + "/type");
        if (!t) continue;
        std::string sensor_type = trim(*t);
        if (sensor_type.empty()) continue;
        SensorDef def;
        def.kind = SensorDef::Kind::Generic;
        def.path = zdir + "/temp";
        defs[sensor_type] = std::move(def);
    }
    ::closedir(dir);
    return defs;
}

}  // namespace

std::string resolve_path(const std::string& root, const std::string& path) {
    std::string clean_root = root.empty() ? "/" : root;
    std::string rel = path;
    if (!rel.empty() && rel[0] == '/') rel = rel.substr(1);
    if (clean_root == "/") return "/" + rel;
    if (clean_root.back() == '/') return clean_root + rel;
    return clean_root + "/" + rel;
}

void SensorStore::apply_section(const config::Section& section) {
    auto algo = section.get("algo_type");
    if (!algo) return;
    if (*algo == "simulated") {
        auto path = section.get("path");
        if (!path) return;
        SensorDef def;
        def.kind = SensorDef::Kind::Simulated;
        def.path = resolve_path(root_, *path);
        defs_[section.name] = std::move(def);
    } else if (*algo == "Virtual") {
        auto members = section.words("sensors");
        auto weights = section.ints("weight");
        int64_t computed_sum = 0;
        for (int64_t w : weights) computed_sum += w;
        int64_t weight_sum = section.int_val("weight_sum", computed_sum);
        int64_t compensation = section.int_val("compensation", 0);

        SensorDef def;
        def.kind = SensorDef::Kind::Virtual;
        def.weight_sum = weight_sum;
        def.compensation = compensation;
        for (size_t i = 0; i < members.size(); ++i) {
            int64_t w = (i < weights.size()) ? weights[i] : 0;
            def.members.emplace_back(members[i], w);
        }
        defs_[section.name] = std::move(def);
    }
}

std::shared_ptr<SensorStore> SensorStore::create(
    const std::string& root,
    const config::ThermalConfig& config,
    std::shared_ptr<sysfs::RawCache> raw_cache,
    const std::vector<config::Section>& base_sections) {
    if (!raw_cache) raw_cache = std::make_shared<sysfs::RawCache>();
    auto store = std::shared_ptr<SensorStore>(new SensorStore(root, std::move(raw_cache)));
    store->defs_ = scan_thermal_zones(root);

    // Seed base Virtual/simulated sensors first so profiles omitting them (e.g. cgame/nolimits)
    // still have VIRTUAL-SENSOR, BAT_SOC, TEMP_AWARE available, unless overridden by config.
    for (const auto& section : base_sections) {
        store->apply_section(section);
    }
    for (const auto& section : config.sections) {
        store->apply_section(section);
    }

    for (const auto& [name, def] : store->defs_) {
        if (def.kind == SensorDef::Kind::Generic || def.kind == SensorDef::Kind::Simulated) {
            store->file_locks_[name] = std::make_shared<std::mutex>();
            store->file_fds_[name] = -1;
        }
    }
    return store;
}

SensorStore::~SensorStore() {
    for (const auto& [_, fd] : file_fds_) {
        if (fd >= 0) ::close(fd);
    }
    if (board_comp_fd_ >= 0) ::close(board_comp_fd_);
}

void SensorStore::rescan_zones_if_needed() {
    {
        std::lock_guard<std::mutex> lock(rescan_mu_);
        auto now = std::chrono::steady_clock::now();
        if (last_rescan_ && (now - *last_rescan_) < kRescanInterval) return;
        last_rescan_ = now;
    }

    auto scanned = scan_thermal_zones(root_);
    std::lock_guard<std::mutex> dlock(defs_mu_);
    std::lock_guard<std::mutex> flock(files_mu_);
    for (auto& [name, def] : scanned) {
        if (defs_.find(name) == defs_.end()) {
            defs_[name] = std::move(def);
            if (file_locks_.find(name) == file_locks_.end()) {
                file_locks_[name] = std::make_shared<std::mutex>();
                file_fds_[name] = -1;
            }
        }
    }
}

void SensorStore::reset_rescan_timer_for_test() {
    std::lock_guard<std::mutex> lock(rescan_mu_);
    last_rescan_.reset();
}

std::optional<SensorDef> SensorStore::get_def(const std::string& name) {
    {
        std::lock_guard<std::mutex> lock(defs_mu_);
        auto it = defs_.find(name);
        if (it != defs_.end()) return it->second;
    }
    rescan_zones_if_needed();
    std::lock_guard<std::mutex> lock(defs_mu_);
    auto it = defs_.find(name);
    if (it != defs_.end()) return it->second;
    return std::nullopt;
}

bool SensorStore::contains(const std::string& name) {
    {
        std::lock_guard<std::mutex> lock(defs_mu_);
        if (defs_.find(name) != defs_.end()) return true;
    }
    rescan_zones_if_needed();
    std::lock_guard<std::mutex> lock(defs_mu_);
    return defs_.find(name) != defs_.end();
}

std::vector<std::string> SensorStore::names() const {
    std::lock_guard<std::mutex> lock(defs_mu_);
    std::vector<std::string> out;
    out.reserve(defs_.size());
    for (const auto& [name, _] : defs_) out.push_back(name);
    std::sort(out.begin(), out.end());
    return out;
}

void SensorStore::record_history(const std::string& name, int64_t value) {
    std::lock_guard<std::mutex> lock(history_mu_);
    auto it = history_.find(name);
    if (it == history_.end()) {
        history_[name] = SensorHistory{value, value, value};
    } else {
        it->second.last2 = it->second.last;
        it->second.last = it->second.current;
        it->second.current = value;
    }
}

void SensorStore::copy_state_from(const SensorStore& old) {
    std::lock_guard<std::mutex> old_lock(old.history_mu_);
    std::lock_guard<std::mutex> dlock(defs_mu_);
    std::lock_guard<std::mutex> hlock(history_mu_);
    for (const auto& [name, hist] : old.history_) {
        if (defs_.find(name) != defs_.end()) {
            history_[name] = hist;
        }
    }
}

std::pair<int64_t, int64_t> SensorStore::history(const std::string& name) const {
    std::lock_guard<std::mutex> lock(history_mu_);
    auto it = history_.find(name);
    if (it == history_.end()) return {0, 0};
    return {it->second.last, it->second.last2};
}

bool SensorStore::read(const std::string& name, int64_t& out, std::string& err) {
    return read_inner(name, 0, false, out, err);
}

std::optional<int64_t> SensorStore::cached_virtual(const std::string& name) {
    std::lock_guard<std::mutex> lock(virtual_cache_mu_);
    auto it = virtual_cache_.find(name);
    if (it == virtual_cache_.end()) return std::nullopt;
    if (std::chrono::steady_clock::now() - it->second.at >= kVirtualCacheTtl) {
        return std::nullopt;
    }
    return it->second.value;
}

bool SensorStore::read_inner(const std::string& name, size_t depth, bool bypass_cache,
                             int64_t& out, std::string& err) {
    if (depth > 8) {
        err = "virtual sensor recursion at " + name;
        return false;
    }
    auto def = get_def(name);
    if (!def) {
        err = "unknown sensor " + name;
        return false;
    }

    if (def->kind == SensorDef::Kind::Generic || def->kind == SensorDef::Kind::Simulated) {
        bool fresh = false;
        int64_t val = 0;
        if (bypass_cache) {
            raw_cache_->invalidate(def->path);
            if (!read_file_uncached(name, def->path, val, err)) return false;
            raw_cache_->put(def->path, val);
            fresh = true;
        } else if (auto cached = raw_cache_->get(def->path)) {
            val = *cached;
        } else {
            if (!read_file_uncached(name, def->path, val, err)) return false;
            raw_cache_->put(def->path, val);
            fresh = true;
        }
        if (fresh && depth == 0) {
            record_history(name, val);
        }
        out = val;
        return true;
    }

    // Virtual sensor
    if (!bypass_cache) {
        if (auto v = cached_virtual(name)) {
            out = *v;
            return true;
        }
    }

    std::lock_guard<std::mutex> vguard(virtual_lock_);
    if (!bypass_cache) {
        if (auto v = cached_virtual(name)) {
            out = *v;
            return true;
        }
    }

    int64_t last = 0;
    {
        std::lock_guard<std::mutex> hlock(history_mu_);
        auto it = history_.find(name);
        if (it != history_.end()) last = it->second.current;
    }

    int retries = 0;
    while (true) {
        int64_t sum = 0;
        for (const auto& [member, weight] : def->members) {
            int64_t mval = 0;
            std::string merr;
            if (!read_inner(member, depth + 1, bypass_cache, mval, merr)) {
                mval = 0;
            }
            if (mval == -40000 || mval == 125000 || mval == 0) {
                int64_t retry_val = 0;
                if (read_inner(member, depth + 1, true, retry_val, merr)) {
                    mval = retry_val;
                } else {
                    mval = 0;
                }
            }
            sum += mval * weight;
        }
        int64_t divisor = (def->weight_sum == 0) ? 1 : def->weight_sum;
        int64_t board_comp = read_board_comp();
        int64_t value = sum / divisor + def->compensation + board_comp;
        bool glitch = (last != 0) && (std::abs(value - last) > 10000);
        if (retries >= 3 || !glitch) {
            {
                std::lock_guard<std::mutex> clock(virtual_cache_mu_);
                virtual_cache_[name] = VirtualCache{value, std::chrono::steady_clock::now()};
            }
            record_history(name, value);
            out = value;
            return true;
        }
        ++retries;
        std::this_thread::sleep_for(std::chrono::seconds(1));
        raw_cache_->clear();
    }
}

bool SensorStore::read_file_uncached(const std::string& name, const std::string& path,
                                     int64_t& out, std::string& err) {
    std::shared_ptr<std::mutex> lock_ptr;
    {
        std::lock_guard<std::mutex> flock(files_mu_);
        auto it = file_locks_.find(name);
        if (it != file_locks_.end()) lock_ptr = it->second;
    }
    if (!lock_ptr) {
        auto v = sysfs::read_i64_file(path);
        if (!v) {
            err = path + ": read failed";
            return false;
        }
        out = *v;
        return true;
    }

    std::lock_guard<std::mutex> cell_lock(*lock_ptr);
    int fd = -1;
    {
        std::lock_guard<std::mutex> flock(files_mu_);
        fd = file_fds_[name];
    }
    if (fd < 0) {
        fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            err = path + ": open failed";
            return false;
        }
        std::lock_guard<std::mutex> flock(files_mu_);
        file_fds_[name] = fd;
    }
    auto v = sysfs::read_i64_fd(fd);
    if (!v) {
        err = path + ": read failed";
        return false;
    }
    out = *v;
    return true;
}

int64_t SensorStore::read_board_comp() {
    std::lock_guard<std::mutex> lock(board_comp_mu_);
    if (board_comp_fd_ < 0) {
        std::string p = resolve_path(root_, "sys/class/thermal/thermal_message/board_sensor_temp_comp");
        board_comp_fd_ = ::open(p.c_str(), O_RDONLY | O_CLOEXEC);
    }
    if (board_comp_fd_ < 0) return 0;
    return sysfs::read_i64_fd(board_comp_fd_).value_or(0);
}

}  // namespace snowgraved::thermal_sensors
