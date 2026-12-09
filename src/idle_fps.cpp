#include "idle_fps.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <thread>
#include <vector>

#ifdef __ANDROID__
#include <android/binder_ibinder.h>
#include <android/binder_manager.h>
#include <android/binder_parcel.h>
#endif

#include "log.h"
#include "mi_thermald.h"
#include "sysfs.h"

namespace snowgraved::idle_fps {

namespace {

constexpr const char* kSfService = "SurfaceFlinger";
constexpr uint32_t kSfSetActiveConfig = 1035;

constexpr int32_t kModeActive120Hz = 0;
constexpr int32_t kMode90Hz = 1;
constexpr int32_t kModeIdle60Hz = 2;

constexpr uint64_t kDefaultIdleTimeoutMs = 1500;
constexpr uint64_t kGpuBusyThresholdPct = 45;

constexpr const char* kBacklightPath = "/sys/class/backlight/panel0-backlight/brightness";
constexpr const char* kScreenStatePath = "/sys/class/thermal/thermal_message/screen_state";
constexpr const char* kGpuBusyPath = "/sys/class/kgsl/kgsl-3d0/gpubusy";
constexpr const char* kInputDevicesPath = "/proc/bus/input/devices";
constexpr const char* kCosmicConfDir = "/data/vendor/snowgraved";
constexpr const char* kCosmicIdleFpsConf = "/data/vendor/snowgraved/idle_fps.conf";

std::string to_lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string trim(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    return s.substr(start, end - start);
}

bool path_exists(const std::string& path) {
    struct stat st {};
    return ::stat(path.c_str(), &st) == 0;
}

std::optional<int64_t> file_mtime_ns(const std::string& path) {
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0) return std::nullopt;
    return static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000LL +
           static_cast<int64_t>(st.st_mtim.tv_nsec);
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

int open_nonblock(const std::string& path) {
    return ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
}

bool drain_fd(int fd) {
    if (fd < 0) return false;
    uint8_t buf[512];
    bool saw = false;
    while (::read(fd, buf, sizeof(buf)) > 0) {
        saw = true;
    }
    return saw;
}

bool is_screen_on() {
    if (auto b = sysfs::read_i64_file(kBacklightPath)) {
        return *b > 0;
    }
    auto s = sysfs::read_text_file(kScreenStatePath);
    if (!s) return true;
    return trim(*s) == "1";
}

bool is_gpu_busy() {
    auto s = sysfs::read_text_file(kGpuBusyPath);
    if (!s) return false;
    auto pct = parse_gpu_busy_pct(*s);
    return pct.has_value() && *pct >= kGpuBusyThresholdPct;
}

std::optional<std::string> find_pwrkey_path() {
    auto text = sysfs::read_text_file(kInputDevicesPath);
    if (!text) return std::nullopt;
    auto ev = find_pwrkey_event(*text);
    if (!ev) return std::nullopt;
    std::string p = "/dev/input/" + *ev;
    return path_exists(p) ? std::optional<std::string>(p) : std::nullopt;
}

std::optional<std::string> wait_for_touch_device(const std::atomic<bool>& shutdown) {
    for (int attempt = 0; attempt < 30; ++attempt) {
        if (shutdown.load(std::memory_order_relaxed)) return std::nullopt;
        if (auto text = sysfs::read_text_file(kInputDevicesPath)) {
            if (auto ev = find_touch_event(*text)) {
                std::string p = "/dev/input/" + *ev;
                if (path_exists(p)) return p;
            }
        }
        if (attempt == 0) klog("idle-fps: waiting for touchscreen input device");
        std::this_thread::sleep_for(std::chrono::seconds(2));
    }
    klog("idle-fps: touchscreen input device not found, stopping");
    return std::nullopt;
}

void wait_while_screen_off(int pwrkey_fd, const std::atomic<bool>& shutdown) {
    if (pwrkey_fd >= 0) {
        struct pollfd pfd{pwrkey_fd, POLLIN, 0};
        int rc = ::poll(&pfd, 1, 5000);
        if (rc > 0 && (pfd.revents & POLLIN) != 0) {
            drain_fd(pwrkey_fd);
            for (int i = 0; i < 8; ++i) {
                if (shutdown.load(std::memory_order_relaxed) || is_screen_on()) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        }
    } else {
        std::this_thread::sleep_for(std::chrono::seconds(2));
    }
}

class SurfaceFlingerClient {
public:
    ~SurfaceFlingerClient() { release(); }

    bool set_mode(int32_t mode) {
#ifdef __ANDROID__
        if (!binder_) {
            binder_ = AServiceManager_checkService(kSfService);
            if (binder_ && !AIBinder_associateClass(binder_, sf_class())) {
                release();
                return false;
            }
        }
        if (!binder_) return false;

        AParcel* data = nullptr;
        if (AIBinder_prepareTransaction(binder_, &data) != STATUS_OK || !data) {
            release();
            return false;
        }
        if (AParcel_writeInt32(data, mode) != STATUS_OK) {
            AParcel_delete(data);
            return false;
        }
        AParcel* reply = nullptr;
        binder_status_t st = AIBinder_transact(binder_, kSfSetActiveConfig, &data, &reply, 0);
        if (reply) AParcel_delete(reply);
        if (st != STATUS_OK) {
            release();
            return false;
        }
        return true;
#else
        (void)mode;
        return false;
#endif
    }

private:
#ifdef __ANDROID__
    static void* on_create(void* args) { return args; }
    static void on_destroy(void* /*user_data*/) {}
    static binder_status_t on_transact(AIBinder* /*binder*/, transaction_code_t /*code*/,
                                       const AParcel* /*in*/, AParcel* /*out*/) {
        return STATUS_UNKNOWN_TRANSACTION;
    }
    static AIBinder_Class* sf_class() {
        static AIBinder_Class* cls =
            AIBinder_Class_define("android.ui.ISurfaceComposer", on_create, on_destroy, on_transact);
        return cls;
    }
#endif

    void release() {
#ifdef __ANDROID__
        if (binder_) {
            AIBinder_decStrong(binder_);
            binder_ = nullptr;
        }
#endif
    }

#ifdef __ANDROID__
    AIBinder* binder_ = nullptr;
#endif
};

class DisplaySettingsCache {
public:
    DisplaySettingsCache() {
        inotify_fd_ = mi_thermald::open_settings_inotify("/data/system/users/0");
        cosmic_inotify_fd_ = mi_thermald::open_settings_inotify(kCosmicConfDir);
    }

    ~DisplaySettingsCache() {
        if (inotify_fd_ >= 0) ::close(inotify_fd_);
        if (cosmic_inotify_fd_ >= 0) ::close(cosmic_inotify_fd_);
    }

    std::chrono::milliseconds effective_timeout(std::chrono::milliseconds def_timeout) const {
        return cosmic_timeout_ms_ ? std::chrono::milliseconds(*cosmic_timeout_ms_) : def_timeout;
    }

    std::optional<int32_t> locked_mode() {
        refresh();
        return cosmic_locked_mode_;
    }

    bool is_standard_60_only() {
        refresh();
        return refresh_rate_mode_ == "2" || low_power_ || cosmic_locked_mode_.has_value();
    }

    bool should_idle_drop() {
        refresh();
        // Run idle_fps only when ColorOS refresh rate is "Auto select" ("0").
        return cosmic_enabled_ && !cosmic_locked_mode_.has_value() &&
               !high_perf_ && !low_power_ && refresh_rate_mode_ == "0";
    }

    bool is_low_power() const { return low_power_; }
    const std::string& refresh_rate_mode() const { return refresh_rate_mode_; }

private:
    void refresh_cosmic() {
        if (cosmic_inotify_fd_ < 0 && path_exists(kCosmicConfDir)) {
            cosmic_inotify_fd_ = mi_thermald::open_settings_inotify(kCosmicConfDir);
        }
        if (initialized_ && cosmic_inotify_fd_ >= 0 && !mi_thermald::drain_inotify(cosmic_inotify_fd_)) {
            return;
        }
        if (auto mt = file_mtime_ns(kCosmicIdleFpsConf)) {
            if (last_cosmic_mtime_ != mt) {
                last_cosmic_mtime_ = mt;
                if (auto text = sysfs::read_text_file(kCosmicIdleFpsConf)) {
                    std::istringstream iss(*text);
                    std::string line;
                    while (std::getline(iss, line)) {
                        auto eq = line.find('=');
                        if (eq == std::string::npos) continue;
                        std::string k = trim(line.substr(0, eq));
                        std::string v = trim(line.substr(eq + 1));
                        if (k == "enabled") {
                            cosmic_enabled_ = (v != "0");
                        } else if (k == "timeout_ms") {
                            try {
                                uint64_t ms = std::stoull(v);
                                if (ms >= 500) cosmic_timeout_ms_ = ms;
                            } catch (...) {
                            }
                        } else if (k == "refresh_rate") {
                            if (v == "hz60") cosmic_locked_mode_ = kModeIdle60Hz;
                            else if (v == "hz90") cosmic_locked_mode_ = kMode90Hz;
                            else cosmic_locked_mode_.reset();
                        }
                    }
                }
            }
        }
    }

    void refresh() {
        refresh_cosmic();
        if (initialized_ && inotify_fd_ >= 0 && !mi_thermald::drain_inotify(inotify_fd_)) {
            return;
        }
        initialized_ = true;

        if (auto mt = file_mtime_ns("/data/system/users/0/settings_system.xml")) {
            if (last_system_mtime_ != mt) {
                last_system_mtime_ = mt;
                std::vector<uint8_t> bytes;
                if (read_file_bytes("/data/system/users/0/settings_system.xml", bytes)) {
                    bool hp = mi_thermald::abx_setting_value(bytes, "high_performance_mode_on") == "1";
                    bool gt = mi_thermald::abx_setting_value(bytes, "gt_mode_state_setting") == "1";
                    high_perf_ = hp || gt;
                }
            }
        }

        if (auto mt = file_mtime_ns("/data/system/users/0/settings_secure.xml")) {
            if (last_secure_mtime_ != mt) {
                last_secure_mtime_ = mt;
                std::vector<uint8_t> bytes;
                if (read_file_bytes("/data/system/users/0/settings_secure.xml", bytes)) {
                    refresh_rate_mode_ =
                        mi_thermald::abx_setting_value(bytes, "oplus_customize_screen_refresh_rate")
                            .value_or("");
                }
            }
        }

        if (auto mt = file_mtime_ns("/data/system/users/0/settings_global.xml")) {
            if (last_global_mtime_ != mt) {
                last_global_mtime_ = mt;
                std::vector<uint8_t> bytes;
                if (read_file_bytes("/data/system/users/0/settings_global.xml", bytes)) {
                    low_power_ = mi_thermald::abx_setting_value(bytes, "low_power") == "1";
                }
            }
        }
    }

    int inotify_fd_ = -1;
    int cosmic_inotify_fd_ = -1;
    bool initialized_ = false;
    std::optional<int64_t> last_system_mtime_;
    std::optional<int64_t> last_secure_mtime_;
    std::optional<int64_t> last_global_mtime_;
    std::optional<int64_t> last_cosmic_mtime_;
    bool high_perf_ = false;
    bool low_power_ = false;
    std::string refresh_rate_mode_;
    bool cosmic_enabled_ = true;
    std::optional<uint64_t> cosmic_timeout_ms_;
    std::optional<int32_t> cosmic_locked_mode_;
};

void run(const std::atomic<bool>& shutdown, std::chrono::milliseconds idle_timeout) {
    std::this_thread::sleep_for(std::chrono::seconds(3));

    auto touch_path = wait_for_touch_device(shutdown);
    if (!touch_path) return;

    int touch_fd = -1;
    int pwrkey_fd = -1;
    klog("idle-fps ready: touch_dev=" + *touch_path +
         " timeout=" + std::to_string(idle_timeout.count()) + "ms");

    enum class IdleStage { Active120, Step90, Idle60 };

    SurfaceFlingerClient sf;
    DisplaySettingsCache settings;
    IdleStage stage = IdleStage::Active120;
    bool ever_touched_sf = false;
    std::string last_rr_mode;
    bool last_low_power = false;
    std::optional<bool> last_want_idle;
    std::optional<int32_t> applied_locked_mode;
    bool was_screen_on = is_screen_on();
    auto last_touch = std::chrono::steady_clock::now();
    auto last_state_check = last_touch - std::chrono::seconds(10);

    while (!shutdown.load(std::memory_order_relaxed)) {
        auto now = std::chrono::steady_clock::now();
        if (now - last_state_check >= std::chrono::seconds(1)) {
            last_state_check = now;
            bool want_idle_drop = settings.should_idle_drop();
            auto locked_mode = settings.locked_mode();
            const std::string& cur_rr = settings.refresh_rate_mode();
            bool cur_low_power = settings.is_low_power();

            if (cur_rr != last_rr_mode || cur_low_power != last_low_power) {
                if (is_screen_on() && !locked_mode &&
                    ((!last_rr_mode.empty() && ever_touched_sf) || cur_low_power)) {
                    int32_t target =
                        (cur_low_power || cur_rr == "2") ? kModeIdle60Hz : kModeActive120Hz;
                    if (sf.set_mode(target)) {
                        ever_touched_sf = true;
                        stage = IdleStage::Active120;
                        last_touch = now;
                    }
                }
                last_rr_mode = cur_rr;
                last_low_power = cur_low_power;
                klog_debug("idle-fps: mode rr=" + cur_rr +
                           (cur_low_power ? " low_power=1" : "") +
                           (want_idle_drop ? " (active)" : " (paused)"));
            } else if (last_want_idle != want_idle_drop) {
                klog_debug(want_idle_drop
                               ? "idle-fps: active (rr=" + cur_rr + ")"
                               : "idle-fps: paused (rr=" + cur_rr + ")");
            }
            last_want_idle = want_idle_drop;

            if (!want_idle_drop && !locked_mode) {
                if (touch_fd >= 0) {
                    ::close(touch_fd);
                    touch_fd = -1;
                }
                if (pwrkey_fd >= 0) {
                    ::close(pwrkey_fd);
                    pwrkey_fd = -1;
                }
                if (stage != IdleStage::Active120 && ever_touched_sf && is_screen_on()) {
                    int32_t restore =
                        (cur_low_power || cur_rr == "2") ? kModeIdle60Hz : kModeActive120Hz;
                    (void)sf.set_mode(restore);
                    stage = IdleStage::Active120;
                }
                if (applied_locked_mode) {
                    applied_locked_mode.reset();
                }
                std::this_thread::sleep_for(std::chrono::seconds(1));
                continue;
            }

            if (!is_screen_on()) {
                was_screen_on = false;
                wait_while_screen_off(pwrkey_fd, shutdown);
                last_state_check = std::chrono::steady_clock::now() - std::chrono::seconds(10);
                continue;
            }

            if (want_idle_drop && touch_fd < 0) {
                touch_fd = open_nonblock(*touch_path);
                if (auto pk = find_pwrkey_path()) pwrkey_fd = open_nonblock(*pk);
            }

            if (!was_screen_on) {
                was_screen_on = true;
                stage = IdleStage::Active120;
                drain_fd(touch_fd);
                drain_fd(pwrkey_fd);
                if (locked_mode) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(120));
                    if (is_screen_on() && sf.set_mode(*locked_mode)) {
                        applied_locked_mode = locked_mode;
                        ever_touched_sf = true;
                    }
                } else if (!settings.is_standard_60_only()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(120));
                    if (is_screen_on() && sf.set_mode(kModeActive120Hz)) {
                        ever_touched_sf = true;
                    }
                }
                last_touch = std::chrono::steady_clock::now();
            }

            if (locked_mode) {
                if (touch_fd >= 0) {
                    ::close(touch_fd);
                    touch_fd = -1;
                }
                if (pwrkey_fd >= 0) {
                    ::close(pwrkey_fd);
                    pwrkey_fd = -1;
                }
                if (applied_locked_mode != locked_mode && is_screen_on()) {
                    if (sf.set_mode(*locked_mode)) {
                        applied_locked_mode = locked_mode;
                        ever_touched_sf = true;
                        stage = IdleStage::Active120;
                    }
                }
                std::this_thread::sleep_for(std::chrono::seconds(2));
                last_touch = std::chrono::steady_clock::now();
                last_state_check = last_touch - std::chrono::seconds(10);
                continue;
            } else if (applied_locked_mode) {
                if (is_screen_on()) (void)sf.set_mode(kModeActive120Hz);
                applied_locked_mode.reset();
            }
        }

        if (touch_fd < 0) {
            std::this_thread::sleep_for(std::chrono::seconds(2));
            continue;
        }

        auto base_timeout = settings.effective_timeout(idle_timeout);
        if (stage != IdleStage::Active120) {
            struct pollfd pfds[2] = {
                {touch_fd, POLLIN, 0},
                {pwrkey_fd, POLLIN, 0},
            };
            nfds_t nfds = (pwrkey_fd >= 0) ? 2 : 1;
            int poll_ms = (stage == IdleStage::Step90) ? 500 : 2000;
            int rc = ::poll(pfds, nfds, poll_ms);
            if (rc > 0) {
                bool touch_ev = (pfds[0].revents & POLLIN) != 0;
                bool pwr_ev = (nfds == 2) && (pfds[1].revents & POLLIN) != 0;
                if (touch_ev) drain_fd(touch_fd);
                if (pwr_ev) drain_fd(pwrkey_fd);
                if (touch_ev || pwr_ev) {
                    if (pwr_ev && !is_screen_on()) {
                        for (int i = 0; i < 8; ++i) {
                            if (shutdown.load(std::memory_order_relaxed) || is_screen_on()) break;
                            std::this_thread::sleep_for(std::chrono::milliseconds(50));
                        }
                    }
                    if (!is_screen_on()) {
                        was_screen_on = false;
                        last_state_check = std::chrono::steady_clock::now() - std::chrono::seconds(10);
                        continue;
                    }
                    last_touch = std::chrono::steady_clock::now();
                    if (sf.set_mode(kModeActive120Hz)) {
                        stage = IdleStage::Active120;
                        ever_touched_sf = true;
                        klog_debug("idle-fps: wake -> 120Hz");
                    } else {
                        klog("idle-fps: wake -> 120Hz failed");
                    }
                }
            } else if (stage == IdleStage::Step90 &&
                       std::chrono::steady_clock::now() - last_touch >= base_timeout * 2 &&
                       is_screen_on() && !is_gpu_busy()) {
                if (sf.set_mode(kModeIdle60Hz)) {
                    stage = IdleStage::Idle60;
                    ever_touched_sf = true;
                    klog_debug("idle-fps: drop -> 60Hz");
                } else {
                    klog("idle-fps: drop -> 60Hz failed");
                }
            }
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            bool saw_touch = drain_fd(touch_fd);
            bool saw_pwr = drain_fd(pwrkey_fd);
            if (saw_touch || saw_pwr) {
                last_touch = std::chrono::steady_clock::now();
            } else if (std::chrono::steady_clock::now() - last_touch >= base_timeout &&
                       is_screen_on() && !is_gpu_busy()) {
                if (sf.set_mode(kMode90Hz)) {
                    stage = IdleStage::Step90;
                    ever_touched_sf = true;
                    klog_debug("idle-fps: step -> 90Hz");
                } else {
                    klog("idle-fps: step -> 90Hz failed");
                }
            }
        }
    }

    if (stage != IdleStage::Active120 && is_screen_on()) {
        (void)sf.set_mode(kModeActive120Hz);
    }
    if (touch_fd >= 0) ::close(touch_fd);
    if (pwrkey_fd >= 0) ::close(pwrkey_fd);
}

}  // namespace

void spawn(const std::atomic<bool>& shutdown) {
    const char* env_en = std::getenv("SNOWGRAVED_IDLE_FPS");
    if (env_en) {
        std::string v(env_en);
        if (v == "0" || v == "false" || v == "no" || v == "off") {
            klog("idle-fps disabled via SNOWGRAVED_IDLE_FPS");
            return;
        }
    }
    uint64_t timeout_ms = kDefaultIdleTimeoutMs;
    if (const char* env_ms = std::getenv("SNOWGRAVED_IDLE_FPS_MS")) {
        try {
            uint64_t ms = std::stoull(env_ms);
            if (ms >= 500) timeout_ms = ms;
        } catch (...) {
        }
    }
    std::thread([&shutdown, timeout_ms]() {
        run(shutdown, std::chrono::milliseconds(timeout_ms));
    }).detach();
}

std::optional<std::string> find_touch_event(const std::string& proc_devices) {
    std::istringstream iss(proc_devices);
    std::string line;
    bool is_direct = false;
    bool is_touch = false;
    std::optional<std::string> event_name;

    auto flush_block = [&]() -> std::optional<std::string> {
        if ((is_direct || is_touch) && event_name) return event_name;
        is_direct = false;
        is_touch = false;
        event_name.reset();
        return std::nullopt;
    };

    while (std::getline(iss, line)) {
        if (trim(line).empty()) {
            if (auto found = flush_block()) return found;
            continue;
        }
        if (line.compare(0, 8, "N: Name=") == 0) {
            std::string lower = to_lower(line.substr(8));
            if (lower.find("goodix") != std::string::npos ||
                lower.find("fts") != std::string::npos ||
                lower.find("focaltech") != std::string::npos ||
                lower.find("touchscreen") != std::string::npos ||
                lower.find("nt36") != std::string::npos ||
                lower.find("sec_ts") != std::string::npos) {
                is_touch = true;
            }
        } else if (line.compare(0, 8, "B: PROP=") == 0) {
            try {
                uint64_t mask = std::stoull(trim(line.substr(8)), nullptr, 16);
                if ((mask & 0x2ULL) != 0) is_direct = true;
            } catch (...) {
            }
        } else if (line.compare(0, 12, "H: Handlers=") == 0) {
            std::istringstream hss(line.substr(12));
            std::string tok;
            while (hss >> tok) {
                if (tok.compare(0, 5, "event") == 0) event_name = tok;
            }
        }
    }
    return flush_block();
}

std::optional<std::string> find_pwrkey_event(const std::string& proc_devices) {
    std::istringstream iss(proc_devices);
    std::string line;
    bool is_pwrkey = false;
    std::optional<std::string> event_name;

    auto flush_block = [&]() -> std::optional<std::string> {
        if (is_pwrkey && event_name) return event_name;
        is_pwrkey = false;
        event_name.reset();
        return std::nullopt;
    };

    while (std::getline(iss, line)) {
        if (trim(line).empty()) {
            if (auto found = flush_block()) return found;
            continue;
        }
        if (line.compare(0, 8, "N: Name=") == 0) {
            std::string lower = to_lower(line.substr(8));
            if (lower.find("pwrkey") != std::string::npos &&
                lower.find("bark") == std::string::npos &&
                lower.find("resin") == std::string::npos) {
                is_pwrkey = true;
            }
        } else if (line.compare(0, 12, "H: Handlers=") == 0) {
            std::istringstream hss(line.substr(12));
            std::string tok;
            while (hss >> tok) {
                if (tok.compare(0, 5, "event") == 0) event_name = tok;
            }
        }
    }
    return flush_block();
}

std::optional<uint64_t> parse_gpu_busy_pct(const std::string& raw) {
    std::istringstream iss(raw);
    uint64_t busy = 0;
    uint64_t total = 0;
    if (!(iss >> busy >> total)) return std::nullopt;
    if (total == 0) return 0;
    return (busy * 100ULL) / total;
}

}  // namespace snowgraved::idle_fps
