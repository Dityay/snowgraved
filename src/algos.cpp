#include "algos.h"

#include <algorithm>
#include <chrono>
#include <climits>
#include <cstdio>
#include <sstream>

namespace snowgraved::algos {

namespace {

bool evaluate(const Algo& algo,
              AlgoState& state,
              thermal_sensors::SensorStore& sensors,
              devices::DeviceStore& devices,
              bool dry_run,
              uint32_t algo_id,
              bool report,
              EvalResult& out,
              std::string& err) {
    int64_t temp = 0;
    if (!sensors.read(algo.sensor, temp, err)) return false;

    size_t count = algo.count();
    int64_t level = -1;
    switch (algo.kind) {
        case AlgoKind::Monitor:
        case AlgoKind::Sic:
            level = monitor_level(algo, state.levels, temp, count);
            break;
        case AlgoKind::Ss:
            level = algo.clr.empty()
                        ? threshold_level(algo, temp, count)
                        : monitor_level(algo, state.levels, temp, count);
            break;
        case AlgoKind::Chrono:
            err = "chrono is not implemented yet";
            return false;
    }

    int64_t last_temp = 0;
    int64_t last2_temp = 0;
    if (algo.kind == AlgoKind::Sic) {
        auto h = sensors.history(algo.sensor);
        last_temp = h.first;
        last2_temp = h.second;
    }

    std::vector<int64_t> sic_max;
    std::vector<int64_t> sic_min;
    int64_t usb_online = 0;
    if (algo.kind == AlgoKind::Sic) {
        auto ct = devices.read_sysfs_i64("sys/class/thermal/thermal_message/charger_temp");
        int64_t charger_temp = (ct && *ct < 9) ? *ct : 0;
        int64_t screen_state =
            devices.read_sysfs_i64("sys/class/thermal/thermal_message/screen_state").value_or(-22);
        int64_t offset = (screen_state != 0) ? (algo.proportion * charger_temp * 1000 / 100)
                                             : (charger_temp * 1000);
        auto lim = sic_limits(algo, algo.devices.size(), offset);
        sic_max = std::move(lim.first);
        sic_min = std::move(lim.second);
        usb_online =
            devices.read_sysfs_i64("sys/class/thermal/thermal_message/usb_online").value_or(-22);
    }

    int64_t cpu_nolimit = INT64_MIN;
    if (algo.kind == AlgoKind::Ss) {
        cpu_nolimit =
            devices.read_sysfs_i64("sys/class/thermal/thermal_message/cpu_nolimit_temp").value_or(0);
    }

    out.temp = temp;
    out.level = level;
    out.writes.clear();

    for (size_t idx = 0; idx < algo.devices.size(); ++idx) {
        const std::string& dev_name = algo.devices[idx];
        bool use_default = (level < 0);
        if (!use_default && algo.kind == AlgoKind::Ss) {
            size_t lidx = static_cast<size_t>(level);
            int64_t trig_val = (lidx < algo.trig.size()) ? algo.trig[lidx] : INT64_MAX;
            if (trig_val <= cpu_nolimit) use_default = true;
        }

        int64_t target = 0;
        if (use_default) {
            target = devices.default_target(dev_name);
        } else {
            size_t lidx = static_cast<size_t>(level);
            if (lidx < algo.targets.size() && idx < algo.targets[lidx].size()) {
                target = algo.targets[lidx][idx];
            }
        }

        if (algo.kind == AlgoKind::Ss) {
            auto lvls = devices.levels(dev_name);
            target = ss_target(target, devices.default_target(dev_name), lvls, state.last_levels[idx]);
        } else if (algo.kind == AlgoKind::Monitor) {
            if (target == 0) {
                auto lvls = devices.levels(dev_name);
                target = lvls.empty() ? 0 : lvls.front();
            }
        } else if (algo.kind == AlgoKind::Sic) {
            if (level < 0 || usb_online == 0) {
                target = devices.default_target(dev_name);
            } else {
                size_t lidx = static_cast<size_t>(level);
                int64_t current = devices.read_target(dev_name);
                int64_t ks = (lidx < algo.ks.size()) ? algo.ks[lidx] : 0;
                int64_t ki = (lidx < algo.ki.size()) ? algo.ki[lidx] : 0;
                int64_t kc = (lidx < algo.kc.size()) ? algo.kc[lidx] : 0;
                int64_t mx = ((lidx < sic_max.size()) ? sic_max[lidx] : 0) * 1000;
                int64_t mn = ((lidx < sic_min.size()) ? sic_min[lidx] : 0) * 1000;
                target = sic_output(target, temp, last_temp, last2_temp, ks, ki, kc, current, mx, mn);
            }
        }

        uint32_t requester = algo_id * 1024u + static_cast<uint32_t>(idx);
        int64_t effective = 0;
        std::string werr;
        if (devices.set_target_for(requester, dev_name, target, dry_run, effective, werr)) {
            if (report) out.writes.emplace_back(dev_name, effective);
        } else {
            std::fprintf(stderr, "%s: %s\n", algo.name.c_str(), werr.c_str());
        }
    }
    return true;
}

}  // namespace

std::vector<Algo> Algo::from_config(const config::ThermalConfig& cfg) {
    std::vector<Algo> out;
    for (const auto& s : cfg.sections) {
        if (auto a = from_section(s)) out.push_back(std::move(*a));
    }
    return out;
}

std::optional<Algo> Algo::from_section(const config::Section& section) {
    auto kind_str = section.get("algo_type");
    if (!kind_str) return std::nullopt;
    AlgoKind kind;
    if (*kind_str == "monitor") kind = AlgoKind::Monitor;
    else if (*kind_str == "ss") kind = AlgoKind::Ss;
    else if (*kind_str == "sic") kind = AlgoKind::Sic;
    else if (*kind_str == "chrono") kind = AlgoKind::Chrono;
    else return std::nullopt;

    auto sensor = section.get("sensor");
    if (!sensor) return std::nullopt;
    auto devs = section.plus_words("device");
    if (devs.empty()) return std::nullopt;

    Algo a;
    a.name = section.name;
    a.kind = kind;
    a.sensor = *sensor;
    a.devices = std::move(devs);
    a.polling_ms = static_cast<uint64_t>(std::max<int64_t>(section.int_val("polling", 1000), 100));
    a.trig = section.ints("trig");
    a.clr = section.ints("clr");
    a.targets = parse_targets(section.get("target"));
    a.ks = section.ints("ks");
    a.ki = section.ints("ki");
    a.kc = section.ints("kc");
    a.max = section.ints("max");
    a.min = section.ints("min");
    a.proportion = section.int_val("proportion", 37);
    a.reverse = section.int_val("reverse", 0) != 0;
    a.disable = section.int_val("disable", 0) != 0;
    return a;
}

size_t Algo::count() const {
    switch (kind) {
        case AlgoKind::Monitor: return std::min(trig.size(), clr.size());
        case AlgoKind::Sic: return std::min({trig.size(), clr.size(), targets.size()});
        case AlgoKind::Ss:
            return clr.empty() ? trig.size() : std::min(trig.size(), clr.size());
        case AlgoKind::Chrono:
            return trig.size();
    }
    return 0;
}

WorkerGroup::~WorkerGroup() {
    stop();
}

void WorkerGroup::stop() {
    stop_.store(true, std::memory_order_relaxed);
    cv_.notify_all();
    for (auto& t : threads_) {
        if (t.joinable()) t.join();
    }
    threads_.clear();
}

std::unique_ptr<WorkerGroup> WorkerGroup::start(
    std::vector<Algo> algos,
    std::shared_ptr<thermal_sensors::SensorStore> sensors,
    std::shared_ptr<devices::DeviceStore> devices,
    bool dry_run,
    bool verbose) {
    auto group = std::make_unique<WorkerGroup>();
    for (size_t i = 0; i < algos.size(); ++i) {
        const Algo& algo = algos[i];
        if (algo.disable) continue;
        if (algo.kind != AlgoKind::Monitor && algo.kind != AlgoKind::Ss &&
            algo.kind != AlgoKind::Sic) {
            std::fprintf(stderr, "%s: unsupported algo_type, skipped\n", algo.name.c_str());
            continue;
        }
        uint32_t algo_id = static_cast<uint32_t>(i);
        group->threads_.emplace_back([algo, algo_id, sensors, devices, dry_run, verbose,
                                      g = group.get()]() {
            uint64_t polling = std::max<uint64_t>(algo.polling_ms, 100);
            uint64_t phase = (static_cast<uint64_t>(algo_id) * 97ULL) % polling;
            AlgoState state(algo.count(), algo.devices.size());
            bool first = true;
            while (!g->stop_.load(std::memory_order_relaxed)) {
                EvalResult res;
                std::string err;
                if (evaluate(algo, state, *sensors, *devices, dry_run, algo_id, verbose, res, err)) {
                    if (verbose) {
                        std::printf("%s sensor=%s temp=%lld level=%lld\n",
                                    algo.name.c_str(), algo.sensor.c_str(),
                                    static_cast<long long>(res.temp),
                                    static_cast<long long>(res.level));
                    }
                } else {
                    std::fprintf(stderr, "%s: %s\n", algo.name.c_str(), err.c_str());
                }
                uint64_t delay = first ? (polling + phase) : polling;
                first = false;
                std::unique_lock<std::mutex> lock(g->mu_);
                g->cv_.wait_for(lock, std::chrono::milliseconds(delay),
                                [g]() { return g->stop_.load(std::memory_order_relaxed); });
            }
        });
    }
    return group;
}

void run_once(const std::vector<Algo>& algos,
              thermal_sensors::SensorStore& sensors,
              devices::DeviceStore& devices,
              bool dry_run) {
    for (size_t i = 0; i < algos.size(); ++i) {
        const Algo& algo = algos[i];
        AlgoState state(algo.count(), algo.devices.size());
        EvalResult res;
        std::string err;
        if (evaluate(algo, state, sensors, devices, dry_run, static_cast<uint32_t>(i), true, res, err)) {
            std::printf("%s sensor=%s temp=%lld level=%lld\n",
                        algo.name.c_str(), algo.sensor.c_str(),
                        static_cast<long long>(res.temp),
                        static_cast<long long>(res.level));
        } else {
            std::printf("%s error=%s\n", algo.name.c_str(), err.c_str());
        }
    }
}

std::vector<std::vector<int64_t>> parse_targets(const std::optional<std::string>& value) {
    std::vector<std::vector<int64_t>> out;
    if (!value) return out;
    std::istringstream iss(*value);
    std::string row;
    while (iss >> row) {
        std::vector<int64_t> nums;
        std::stringstream rss(row);
        std::string part;
        while (std::getline(rss, part, '+')) {
            try {
                size_t pos = 0;
                long long v = std::stoll(part, &pos, 10);
                if (pos > 0) nums.push_back(static_cast<int64_t>(v));
            } catch (...) {
            }
        }
        out.push_back(std::move(nums));
    }
    return out;
}

int64_t monitor_level(const Algo& algo, std::vector<bool>& state, int64_t temp, size_t count) {
    if (algo.reverse) {
        for (size_t i = 0; i < count; ++i) {
            if (temp <= algo.trig[i]) state[i] = true;
            if (temp >= algo.clr[i]) state[i] = false;
        }
        for (size_t i = count; i > 0; --i) {
            if (!state[i - 1]) return static_cast<int64_t>(i);
        }
        return 0;
    }

    for (size_t i = count; i > 0; --i) {
        size_t idx = i - 1;
        if (temp >= algo.trig[idx]) state[idx] = true;
        if (temp <= algo.clr[idx]) state[idx] = false;
    }
    for (size_t i = 0; i < count; ++i) {
        if (!state[i]) return static_cast<int64_t>(i) - 1;
    }
    return static_cast<int64_t>(count) - 1;
}

int64_t threshold_level(const Algo& algo, int64_t temp, size_t count) {
    if (count == 0) return -1;
    if (algo.reverse) {
        for (size_t i = 0; i < count; ++i) {
            if (temp <= algo.trig[i]) return static_cast<int64_t>(i);
        }
        return -1;
    }
    for (size_t i = count; i > 0; --i) {
        if (algo.trig[i - 1] <= temp) return static_cast<int64_t>(i - 1);
    }
    return -1;
}

int64_t ss_target(int64_t target, int64_t def, const std::vector<int64_t>& levels, int64_t& last) {
    if (levels.empty()) return target;
    int64_t count = static_cast<int64_t>(levels.size());
    int64_t eff = (target == 0) ? levels[0] : target;
    int64_t index = last;
    if (index >= 0 && index < count) {
        int64_t lvl = levels[static_cast<size_t>(index)];
        if (eff < lvl) {
            ++index;
        } else if (eff > lvl) {
            --index;
        }
        last = index;
    }
    if (index < -1) {
        index = -1;
        last = -1;
    }
    if (index >= count) {
        index = count - 1;
        last = index;
    }
    if (index < 0) {
        last = 0;
        return def;
    }
    return levels[static_cast<size_t>(index)];
}

std::pair<std::vector<int64_t>, std::vector<int64_t>> sic_limits(
    const Algo& algo, size_t device_count, int64_t offset) {
    size_t groups = algo.targets.size();
    std::vector<int64_t> out_max(groups, 0);
    std::vector<int64_t> out_min(groups, 0);
    for (size_t g = 0; g < groups; ++g) {
        out_max[g] = (g < algo.max.size()) ? algo.max[g] : 0;
        out_min[g] = (g < algo.min.size()) ? algo.min[g] : 0;
    }

    std::vector<int64_t> first_target(device_count, 0);
    std::vector<int64_t> first_max(device_count, 0);
    for (size_t d = 0; d < device_count; ++d) {
        for (size_t g = 0; g < groups; ++g) {
            int64_t t = (d < algo.targets[g].size()) ? algo.targets[g][d] : 0;
            if (t != 0) {
                first_target[d] = t;
                first_max[d] = (g < algo.max.size()) ? algo.max[g] : 0;
                break;
            }
        }
    }

    for (size_t g = 1; g < groups; ++g) {
        for (size_t d = 0; d < device_count; ++d) {
            int64_t t = (d < algo.targets[g].size()) ? algo.targets[g][d] : 0;
            if (t == 0) continue;
            int64_t limit = first_target[d] + offset;
            if (t < limit) {
                out_max[g] = out_max[g - 1];
                out_min[g] = out_min[g - 1];
            } else {
                int64_t prev = (d < algo.targets[g - 1].size()) ? algo.targets[g - 1][d] : 0;
                if (prev != 0 && prev < limit) {
                    out_max[g] = first_max[d];
                }
            }
        }
    }
    return {out_max, out_min};
}

int64_t sic_output(int64_t target, int64_t temp, int64_t last_temp, int64_t last2_temp,
                   int64_t ks, int64_t ki, int64_t kc, int64_t current, int64_t max, int64_t min) {
    int64_t ek = target - temp;
    int64_t ek1 = target - last_temp;
    int64_t ek2 = target - last2_temp;
    int64_t pid = (ki * ek + ks * (ek - ek1) + kc * (ek - 2 * ek1 + ek2)) / 1000;
    int64_t output = current + pid;
    if (output >= max) output = max;
    if (output <= min) output = min;
    return output;
}

}  // namespace snowgraved::algos
